// Linux desktop host layer for BloodShot.
// Keeps app-specific pieces out of the vendored ui package:
//   * StatusNotifierItem tray icon + com.canonical.dbusmenu
//   * X11 global hotkey (XGrabKey) with live re-registration
//   * X11 screen grab + frozen-screen region selection overlay with selection memory
//   * Cairo markup flattening for saving annotated screenshots
//   * XDG autostart file management and xdg-open helper
#define _POSIX_C_SOURCE 200809L
#include <cairo/cairo.h>
#include "shot_dbus.h"
#include <errno.h>
#include <fcntl.h>
#include <fontconfig/fontconfig.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <xcb/randr.h>
#include <xcb/xcb.h>

#include "shot_host_icon.h"

// ui host ABI (defined in pkg/ui linux host object linked into the binary).
extern uint64_t blood_ui_image(uint64_t host, uint64_t image, const uint8_t *rgba, uint64_t rgba_len, uint64_t w, uint64_t h);
extern uint64_t blood_ui_image_release(uint64_t host, uint64_t image);
extern uint64_t blood_ui_set_visible(uint64_t host, uint64_t visible);
extern uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b);

#define SHOT_EV_NONE 0u
#define SHOT_EV_CAPTURE_REGION 1u
#define SHOT_EV_CAPTURE_FULL 2u
#define SHOT_EV_CAPTURE_REPEAT 3u
#define SHOT_EV_SHOW_SETTINGS 4u
#define SHOT_EV_SHOW_LAST 5u
#define SHOT_EV_SHOW_VIEWER 6u
#define SHOT_EV_CAPTURE_FAILED 7u
#define SHOT_EV_CAPTURE_CANCELLED 8u

#define SHOT_MODE_REGION 0u
#define SHOT_MODE_FULL 1u
#define SHOT_MODE_REPEAT 2u

#define SHOT_UI_QUIT 10u
#define SHOT_UI_QUIT_APP 1u

#define SHOT_SNI_PATH "/StatusNotifierItem"
#define SHOT_SNI_IFACE "org.kde.StatusNotifierItem"
#define SHOT_SNI_WATCHER "org.kde.StatusNotifierWatcher"
#define SHOT_MENU_PATH "/MenuBar"
#define SHOT_MENU_IFACE "com.canonical.dbusmenu"

typedef struct {
    uint64_t host;
    pthread_mutex_t mu;
    pthread_cond_t cond;
    bool initialized;
    bool shutdown;
    bool quit_requested;

    // configuration mirror
    char hotkey[64];
    uint64_t mode;
    bool auto_hide_on_capture;
    char runtime_dir[512];
    char save_dir[512];
    int last_x, last_y, last_w, last_h;
    bool last_valid;

    // capture thread
    int capture_req;       // 1 region, 2 full, 3 repeat (0 = none)
    bool capture_busy;
    bool capture_pending;  // raw file written, waiting for Blood ack
    int event_kind;
    int event_x, event_y, event_w, event_h;
    bool overlay_active;
    int ui_q[16];
    int ui_head, ui_tail;

    // threads
    pthread_t tray_thread, hotkey_thread, capture_thread, clipboard_thread;
    bool tray_started, hotkey_started, capture_started, clipboard_started;
    int wake_pipe[2];
    uint64_t hotkey_ver;
} ShotHost;

static int g_instance_lock_fd = -1;
static int g_instance_sock = -1;
static char g_instance_sock_path[600];
static pthread_t g_instance_thread;
static bool g_instance_thread_started;
static bool g_icon_set;

static ShotHost g = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .cond = PTHREAD_COND_INITIALIZER,
    .wake_pipe = { -1, -1 },
    .hotkey = "Ctrl+Alt+S",
    .mode = SHOT_MODE_REGION,
    .runtime_dir = "/tmp",
    .save_dir = "",
};

static bool own_window_viewable(void);
static void sleep_ms(int ms);
static xcb_atom_t intern_atom_c(xcb_connection_t *c, const char *name);

// ---------------------------------------------------------------- clipboard state

typedef struct {
    bool active;
    xcb_window_t requestor;
    xcb_atom_t property;
    xcb_atom_t type;
    size_t offset;
} ClipIncr;

static uint8_t *g_clip_data;
static size_t g_clip_len;
static uint64_t g_clip_gen;
// 1 = PNG image, 2 = UTF-8 text
static uint64_t g_clip_kind;

static void clip_notify(xcb_connection_t *c, const xcb_selection_request_event_t *e, xcb_atom_t property) {
    xcb_selection_notify_event_t n;
    memset(&n, 0, sizeof(n));
    n.response_type = XCB_SELECTION_NOTIFY;
    n.time = e->time;
    n.requestor = e->requestor;
    n.selection = e->selection;
    n.target = e->target;
    n.property = property;
    xcb_send_event(c, 0, e->requestor, XCB_EVENT_MASK_NO_EVENT, (const char *)&n);
}

static void clip_send_chunk(xcb_connection_t *c, const ClipIncr *inc, const uint8_t *data, size_t len) {
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, inc->requestor, inc->property, inc->type, 8, (uint32_t)len, data);
}

static void *clipboard_thread_main(void *arg) {
    (void)arg;
    uint64_t served_gen = 0u;
    xcb_connection_t *c = NULL;
    xcb_window_t win = 0u;
    xcb_atom_t a_clipboard = 0u, a_targets = 0u, a_png = 0u, a_incr = 0u;
    xcb_atom_t a_utf8 = 0u, a_string = 0u, a_text = 0u, a_text_plain = 0u, a_text_utf8 = 0u;
    uint8_t *data = NULL;
    size_t data_len = 0u;
    uint64_t data_kind = 0u;
    ClipIncr incr;
    memset(&incr, 0, sizeof(incr));

    for (;;) {
        uint8_t *next = NULL;
        size_t next_len = 0u;
        uint64_t next_kind = 0u;
        for (;;) {
            pthread_mutex_lock(&g.mu);
            bool stop = g.shutdown;
            if (!stop && g_clip_gen != served_gen && g_clip_data && g_clip_len > 0u) {
                served_gen = g_clip_gen;
                next_len = g_clip_len;
                next_kind = g_clip_kind;
                next = malloc(next_len);
                if (next) memcpy(next, g_clip_data, next_len);
            }
            pthread_mutex_unlock(&g.mu);
            if (stop) goto done;
            if (next) break;
            sleep_ms(20);
        }
        free(data);
        data = next;
        data_len = next_len;
        data_kind = next_kind;

        if (!c) {
            c = xcb_connect(NULL, NULL);
            if (!c || xcb_connection_has_error(c)) {
                if (c) xcb_disconnect(c);
                c = NULL;
                sleep_ms(100);
                continue;
            }
            xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(c));
            xcb_screen_t *scr = it.data;
            win = xcb_generate_id(c);
            xcb_create_window(c, XCB_COPY_FROM_PARENT, win, scr->root, 0, 0, 1, 1, 0,
                              XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT, 0, NULL);
            a_clipboard = intern_atom_c(c, "CLIPBOARD");
            a_targets = intern_atom_c(c, "TARGETS");
            a_png = intern_atom_c(c, "image/png");
            a_incr = intern_atom_c(c, "INCR");
            a_utf8 = intern_atom_c(c, "UTF8_STRING");
            a_string = intern_atom_c(c, "STRING");
            a_text = intern_atom_c(c, "TEXT");
            a_text_plain = intern_atom_c(c, "text/plain");
            a_text_utf8 = intern_atom_c(c, "text/plain;charset=utf-8");
        }
        xcb_set_selection_owner(c, win, a_clipboard, XCB_CURRENT_TIME);
        xcb_flush(c);
        memset(&incr, 0, sizeof(incr));

        bool own = true;
        while (own) {
            xcb_generic_event_t *ev;
            while ((ev = xcb_poll_for_event(c)) != NULL) {
                uint8_t kind = ev->response_type & 0x7fu;
                if (kind == XCB_SELECTION_REQUEST) {
                    xcb_selection_request_event_t *req = (xcb_selection_request_event_t *)ev;
                    xcb_atom_t prop = req->property != XCB_NONE ? req->property : req->target;
                    xcb_atom_t text_target = XCB_NONE;
                    if (req->target == a_utf8 || req->target == a_string || req->target == a_text ||
                        req->target == a_text_plain || req->target == a_text_utf8) {
                        text_target = req->target;
                    }
                    if (req->selection == a_clipboard && req->target == a_targets) {
                        if (data_kind == 2u) {
                            uint32_t atoms[6] = {
                                (uint32_t)a_targets, (uint32_t)a_utf8, (uint32_t)a_string,
                                (uint32_t)a_text_plain, (uint32_t)a_text_utf8, (uint32_t)a_text,
                            };
                            xcb_change_property(c, XCB_PROP_MODE_REPLACE, req->requestor, prop, XCB_ATOM_ATOM, 32, 6, atoms);
                        } else {
                            uint32_t atoms[2] = { (uint32_t)a_targets, (uint32_t)a_png };
                            xcb_change_property(c, XCB_PROP_MODE_REPLACE, req->requestor, prop, XCB_ATOM_ATOM, 32, 2, atoms);
                        }
                        clip_notify(c, req, prop);
                    } else if (req->selection == a_clipboard && data_kind == 1u && req->target == a_png) {
                        uint32_t max_req = xcb_get_maximum_request_length(c) * 4u;
                        size_t limit = max_req > 2048u ? (size_t)max_req - 1024u : 1024u;
                        if (data_len <= limit) {
                            xcb_change_property(c, XCB_PROP_MODE_REPLACE, req->requestor, prop, a_png, 8, (uint32_t)data_len, data);
                            clip_notify(c, req, prop);
                        } else {
                            uint32_t size32 = data_len > 0xffffffffu ? 0xffffffffu : (uint32_t)data_len;
                            xcb_change_property(c, XCB_PROP_MODE_REPLACE, req->requestor, prop, a_incr, 32, 1, &size32);
                            clip_notify(c, req, prop);
                            incr.active = true;
                            incr.requestor = req->requestor;
                            incr.property = prop;
                            incr.type = a_png;
                            incr.offset = 0u;
                        }
                    } else if (req->selection == a_clipboard && data_kind == 2u && text_target != XCB_NONE) {
                        uint32_t max_req = xcb_get_maximum_request_length(c) * 4u;
                        size_t limit = max_req > 2048u ? (size_t)max_req - 1024u : 1024u;
                        if (data_len <= limit) {
                            xcb_change_property(c, XCB_PROP_MODE_REPLACE, req->requestor, prop, text_target, 8, (uint32_t)data_len, data);
                            clip_notify(c, req, prop);
                        } else {
                            uint32_t size32 = data_len > 0xffffffffu ? 0xffffffffu : (uint32_t)data_len;
                            xcb_change_property(c, XCB_PROP_MODE_REPLACE, req->requestor, prop, a_incr, 32, 1, &size32);
                            clip_notify(c, req, prop);
                            incr.active = true;
                            incr.requestor = req->requestor;
                            incr.property = prop;
                            incr.type = text_target;
                            incr.offset = 0u;
                        }
                    } else {
                        clip_notify(c, req, XCB_NONE);
                    }
                    xcb_flush(c);
                } else if (kind == XCB_SELECTION_CLEAR) {
                    xcb_selection_clear_event_t *clr = (xcb_selection_clear_event_t *)ev;
                    if (clr->selection == a_clipboard) own = false;
                } else if (kind == XCB_PROPERTY_NOTIFY) {
                    xcb_property_notify_event_t *pn = (xcb_property_notify_event_t *)ev;
                    if (incr.active && pn->window == incr.requestor && pn->atom == incr.property &&
                        pn->state == XCB_PROPERTY_DELETE) {
                        if (incr.offset >= data_len) {
                            clip_send_chunk(c, &incr, data, 0u);
                            incr.active = false;
                        } else {
                            uint32_t max_req = xcb_get_maximum_request_length(c) * 4u;
                            size_t limit = max_req > 2048u ? (size_t)max_req - 1024u : 1024u;
                            size_t chunk = data_len - incr.offset;
                            if (chunk > limit) chunk = limit;
                            clip_send_chunk(c, &incr, data + incr.offset, chunk);
                            incr.offset += chunk;
                        }
                        xcb_flush(c);
                    }
                }
                free(ev);
            }
            pthread_mutex_lock(&g.mu);
            bool changed = g.shutdown || g_clip_gen != served_gen;
            pthread_mutex_unlock(&g.mu);
            if (changed) { own = false; break; }
            if (xcb_connection_has_error(c)) { own = false; break; }
            struct pollfd pfd;
            pfd.fd = xcb_get_file_descriptor(c);
            pfd.events = POLLIN;
            pfd.revents = 0;
            poll(&pfd, 1, 20);
        }
        if (c && xcb_connection_has_error(c)) {
            xcb_disconnect(c);
            c = NULL;
            win = 0u;
        }
    }

done:
    free(data);
    if (c) xcb_disconnect(c);
    return NULL;
}

static uint64_t clipboard_store(const uint8_t *data, size_t len, uint64_t kind) {
    if (!data || len == 0u) return 0u;
    uint8_t *copy = malloc(len);
    if (!copy) return 0u;
    memcpy(copy, data, len);
    pthread_mutex_lock(&g.mu);
    free(g_clip_data);
    g_clip_data = copy;
    g_clip_len = len;
    g_clip_kind = kind;
    g_clip_gen++;
    pthread_mutex_unlock(&g.mu);
    return 1u;
}

uint64_t bloodshot_host_clipboard_set(const uint8_t *png, size_t len) {
    return clipboard_store(png, len, 1u);
}

uint64_t bloodshot_host_clipboard_set_text(const uint8_t *text, size_t len) {
    return clipboard_store(text, len, 2u);
}

// ---------------------------------------------------------------- small helpers

static void copy_cstr(char *dst, size_t cap, const uint8_t *src, size_t len) {
    if (!dst || cap == 0u) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t n = len;
    const uint8_t *nul = n ? memchr(src, 0, n) : NULL;
    if (nul) n = (size_t)(nul - src);
    if (n >= cap) n = cap - 1u;
    if (n) memcpy(dst, src, n);
    dst[n] = '\0';
}

static char *slice_dup(const uint8_t *p, size_t n) {
    char *s = (char *)malloc(n + 1u);
    if (!s) return NULL;
    if (n && p) memcpy(s, p, n);
    s[n] = '\0';
    return s;
}

static int64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void sleep_ms(int ms) {
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static void ensure_dir_recursive(const char *path) {
    if (!path || !path[0]) return;
    char tmp[1024];
    size_t n = strlen(path);
    if (n >= sizeof(tmp)) return;
    memcpy(tmp, path, n + 1u);
    for (size_t i = 1u; i < n; i++) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            mkdir(tmp, 0755);
            tmp[i] = '/';
        }
    }
    mkdir(tmp, 0755);
}

static bool is_shutdown(void) {
    pthread_mutex_lock(&g.mu);
    bool s = g.shutdown;
    pthread_mutex_unlock(&g.mu);
    return s;
}

static void push_ui_event_locked(int kind) {
    int next = (g.ui_tail + 1) % 16;
    if (next == g.ui_head) return; // full
    g.ui_q[g.ui_tail] = kind;
    g.ui_tail = next;
}

static void push_ui_event(int kind) {
    pthread_mutex_lock(&g.mu);
    push_ui_event_locked(kind);
    pthread_mutex_unlock(&g.mu);
}

static void wake_hotkey_thread(void) {
    if (g.wake_pipe[1] >= 0) {
        uint8_t b = 1u;
        ssize_t r = write(g.wake_pipe[1], &b, 1u);
        (void)r;
    }
}

// ---------------------------------------------------------------- raw RGBA files
// Format: "BSRAW1\0\0" + u32le width + u32le height + tightly packed RGBA8 pixels.

static void put_u32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static uint32_t get_u32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool write_raw_rgba(const char *path, const uint8_t *rgba, int w, int h) {
    if (!path || !rgba || w <= 0 || h <= 0) return false;
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    uint8_t hdr[16];
    memcpy(hdr, "BSRAW1\0\0", 8u);
    put_u32le(hdr + 8u, (uint32_t)w);
    put_u32le(hdr + 12u, (uint32_t)h);
    bool ok = fwrite(hdr, 1u, 16u, f) == 16u;
    size_t bytes = (size_t)w * (size_t)h * 4u;
    if (ok) ok = fwrite(rgba, 1u, bytes, f) == bytes;
    ok = (fclose(f) == 0) && ok;
    return ok;
}

static uint8_t *read_raw_rgba(const char *path, int *w_out, int *h_out) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    uint8_t hdr[16];
    if (fread(hdr, 1u, 16u, f) != 16u || memcmp(hdr, "BSRAW1\0\0", 8u) != 0) { fclose(f); return NULL; }
    uint32_t w = get_u32le(hdr + 8u), h = get_u32le(hdr + 12u);
    if (w == 0u || h == 0u || w > 16384u || h > 16384u) { fclose(f); return NULL; }
    size_t bytes = (size_t)w * (size_t)h * 4u;
    uint8_t *px = (uint8_t *)malloc(bytes);
    if (!px) { fclose(f); return NULL; }
    if (fread(px, 1u, bytes, f) != bytes) { free(px); fclose(f); return NULL; }
    fclose(f);
    *w_out = (int)w;
    *h_out = (int)h;
    return px;
}

// ---------------------------------------------------------------- X11 screen capture

typedef struct {
    uint8_t *rgba;
    int w, h;
} Snapshot;

static void snapshot_free(Snapshot *s) {
    if (s && s->rgba) { free(s->rgba); s->rgba = NULL; }
    if (s) { s->w = 0; s->h = 0; }
}

static bool grab_screen(Snapshot *out) {
    memset(out, 0, sizeof(*out));
    const char *disp = getenv("DISPLAY");
    if (!disp || !disp[0]) return false;
    int scr_num = 0;
    xcb_connection_t *c = xcb_connect(disp, &scr_num);
    if (!c || xcb_connection_has_error(c)) { if (c) xcb_disconnect(c); return false; }
    xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(c));
    for (int i = 0; i < scr_num && it.rem; i++) xcb_screen_next(&it);
    xcb_screen_t *scr = it.data;
    if (!scr) { xcb_disconnect(c); return false; }
    uint16_t w = (uint16_t)scr->width_in_pixels, h = (uint16_t)scr->height_in_pixels;
    if (w == 0u || h == 0u) { xcb_disconnect(c); return false; }

    // Detect root bits-per-pixel.
    uint8_t bpp = 32u;
    xcb_format_iterator_t fit = xcb_setup_pixmap_formats_iterator(xcb_get_setup(c));
    while (fit.rem) {
        if (fit.data->depth == scr->root_depth) { bpp = fit.data->bits_per_pixel; break; }
        xcb_format_next(&fit);
    }
    if (bpp != 32u && bpp != 24u) { xcb_disconnect(c); return false; }

    xcb_get_image_reply_t *rep = xcb_get_image_reply(
        c, xcb_get_image(c, XCB_IMAGE_FORMAT_Z_PIXMAP, scr->root, 0, 0, w, h, ~0u), NULL);
    if (!rep) { xcb_disconnect(c); return false; }
    const uint8_t *src = xcb_get_image_data(rep);
    int len = xcb_get_image_data_length(rep);
    size_t stride = bpp == 32u ? (size_t)w * 4u : (((size_t)w * 3u + 3u) & ~(size_t)3u);
    if (len < (int)(stride * (size_t)h)) { free(rep); xcb_disconnect(c); return false; }

    uint8_t *rgba = (uint8_t *)malloc((size_t)w * (size_t)h * 4u);
    if (!rgba) { free(rep); xcb_disconnect(c); return false; }
    for (int y = 0; y < (int)h; y++) {
        const uint8_t *row = src + (size_t)y * stride;
        uint8_t *dst = rgba + (size_t)y * (size_t)w * 4u;
        if (bpp == 32u) {
            for (int x = 0; x < (int)w; x++) {
                dst[x * 4 + 0] = row[x * 4 + 2];
                dst[x * 4 + 1] = row[x * 4 + 1];
                dst[x * 4 + 2] = row[x * 4 + 0];
                dst[x * 4 + 3] = 255u;
            }
        } else {
            for (int x = 0; x < (int)w; x++) {
                dst[x * 4 + 0] = row[x * 3 + 2];
                dst[x * 4 + 1] = row[x * 3 + 1];
                dst[x * 4 + 2] = row[x * 3 + 0];
                dst[x * 4 + 3] = 255u;
            }
        }
    }
    free(rep);
    xcb_disconnect(c);
    out->rgba = rgba;
    out->w = (int)w;
    out->h = (int)h;
    return true;
}

static uint8_t *crop_rgba(const Snapshot *src, int x, int y, int w, int h) {
    if (!src || !src->rgba) return NULL;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > src->w) w = src->w - x;
    if (y + h > src->h) h = src->h - y;
    if (w <= 0 || h <= 0) return NULL;
    uint8_t *out = (uint8_t *)malloc((size_t)w * (size_t)h * 4u);
    if (!out) return NULL;
    for (int row = 0; row < h; row++) {
        memcpy(out + (size_t)row * (size_t)w * 4u,
               src->rgba + ((size_t)(y + row) * (size_t)src->w + (size_t)x) * 4u,
               (size_t)w * 4u);
    }
    return out;
}

// ---------------------------------------------------------------- keyboard helpers

static xcb_keycode_t keysym_to_keycode(xcb_connection_t *c, xcb_keysym_t target) {
    const xcb_setup_t *setup = xcb_get_setup(c);
    xcb_keycode_t min_kc = setup->min_keycode, max_kc = setup->max_keycode;
    xcb_get_keyboard_mapping_reply_t *rep = xcb_get_keyboard_mapping_reply(
        c, xcb_get_keyboard_mapping(c, min_kc, (uint8_t)(max_kc - min_kc + 1u)), NULL);
    if (!rep) return 0;
    int per = rep->keysyms_per_keycode;
    const xcb_keysym_t *syms = xcb_get_keyboard_mapping_keysyms(rep);
    xcb_keycode_t found = 0;
    int n = max_kc - min_kc + 1;
    for (int i = 0; i < n && !found; i++) {
        for (int j = 0; j < per; j++) {
            if (syms[i * per + j] == target) { found = (xcb_keycode_t)(min_kc + i); break; }
        }
    }
    free(rep);
    return found;
}

typedef struct {
    xcb_keycode_t min_kc, max_kc;
    uint8_t per;
    xcb_keysym_t *syms;
} KeyMap;

static bool keymap_load(xcb_connection_t *c, KeyMap *km) {
    const xcb_setup_t *setup = xcb_get_setup(c);
    km->min_kc = setup->min_keycode;
    km->max_kc = setup->max_keycode;
    xcb_get_keyboard_mapping_reply_t *rep = xcb_get_keyboard_mapping_reply(
        c, xcb_get_keyboard_mapping(c, km->min_kc, (uint8_t)(km->max_kc - km->min_kc + 1u)), NULL);
    if (!rep) return false;
    km->per = (uint8_t)rep->keysyms_per_keycode;
    size_t count = (size_t)(km->max_kc - km->min_kc + 1) * (size_t)km->per;
    km->syms = (xcb_keysym_t *)malloc(count * sizeof(xcb_keysym_t));
    if (!km->syms) { free(rep); return false; }
    memcpy(km->syms, xcb_get_keyboard_mapping_keysyms(rep), count * sizeof(xcb_keysym_t));
    free(rep);
    return true;
}

static void keymap_free(KeyMap *km) {
    free(km->syms);
    km->syms = NULL;
}

static xcb_keysym_t keymap_keysym(const KeyMap *km, xcb_keycode_t kc) {
    if (!km->syms || kc < km->min_kc || kc > km->max_kc) return 0;
    return km->syms[(size_t)(kc - km->min_kc) * (size_t)km->per];
}

static xcb_keysym_t token_to_keysym(const char *tok) {
    if (!tok || !tok[0]) return 0;
    if (strlen(tok) == 1u) {
        char c = tok[0];
        if (c >= 'A' && c <= 'Z') return (xcb_keysym_t)(c - 'A' + 'a');
        return (xcb_keysym_t)(unsigned char)c;
    }
    if ((tok[0] == 'F' || tok[0] == 'f') && tok[1] >= '1' && tok[1] <= '9') {
        int n = atoi(tok + 1);
        if (n >= 1 && n <= 12 && tok[2] == '\0') return (xcb_keysym_t)(0xFFBE + (n - 1));
    }
    struct { const char *name; xcb_keysym_t sym; } table[] = {
        { "Print", 0xFF61 }, { "PrintScreen", 0xFF61 }, { "Space", 0x20 }, { "space", 0x20 },
        { "Insert", 0xFF63 }, { "Delete", 0xFFFF }, { "Home", 0xFF50 }, { "End", 0xFF57 },
        { "PageUp", 0xFF55 }, { "PageDown", 0xFF56 }, { "Tab", 0xFF09 }, { "Return", 0xFF0D },
        { "Enter", 0xFF0D }, { "Escape", 0xFF1B }, { "Esc", 0xFF1B },
        { "minus", 0x2D }, { "equal", 0x3D }, { "comma", 0x2C }, { "period", 0x2E },
        { "slash", 0x2F }, { "backslash", 0x5C }, { "bracketleft", 0x5B }, { "bracketright", 0x5D },
        { "semicolon", 0x3B }, { "apostrophe", 0x27 }, { "grave", 0x60 },
    };
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
        if (strcmp(tok, table[i].name) == 0) return table[i].sym;
    }
    return 0;
}

static bool parse_hotkey(const char *spec, xcb_keycode_t *kc_out, uint16_t *mods_out) {
    char buf[64];
    if (!spec) return false;
    snprintf(buf, sizeof(buf), "%s", spec);
    uint16_t mods = 0;
    char *last = NULL;
    char *save = NULL;
    for (char *tok = strtok_r(buf, "+", &save); tok; tok = strtok_r(NULL, "+", &save)) {
        last = tok;
        if (strcasecmp(tok, "Ctrl") == 0 || strcasecmp(tok, "Control") == 0) mods |= XCB_MOD_MASK_CONTROL;
        else if (strcasecmp(tok, "Alt") == 0 || strcasecmp(tok, "Mod1") == 0) mods |= XCB_MOD_MASK_1;
        else if (strcasecmp(tok, "Shift") == 0) mods |= XCB_MOD_MASK_SHIFT;
        else if (strcasecmp(tok, "Super") == 0 || strcasecmp(tok, "Meta") == 0 || strcasecmp(tok, "Win") == 0) mods |= XCB_MOD_MASK_4;
    }
    if (!last) return false;
    xcb_keysym_t sym = token_to_keysym(last);
    if (!sym) return false;
    const char *disp = getenv("DISPLAY");
    if (!disp) return false;
    xcb_connection_t *c = xcb_connect(disp, NULL);
    if (!c || xcb_connection_has_error(c)) { if (c) xcb_disconnect(c); return false; }
    xcb_keycode_t kc = keysym_to_keycode(c, sym);
    xcb_disconnect(c);
    if (!kc) return false;
    *kc_out = kc;
    *mods_out = mods;
    return true;
}

// ---------------------------------------------------------------- region selection overlay

enum {
    OVL_DRAG_NONE = 0,
    OVL_DRAG_CREATE = 1,
    OVL_DRAG_MOVE = 2,
    OVL_DRAG_RESIZE = 3,
    OVL_DRAG_CAPTURE = 4,
    OVL_DRAG_CANCEL = 5,
    OVL_DRAG_FULL = 6
};

#define OVL_GLASS_PAD 12
#define OVL_SEL_MARGIN 12
#define OVL_HANDLE_RADIUS 5.5

typedef struct {
    xcb_connection_t *c;
    xcb_screen_t *scr;
    const Snapshot *snap;
    xcb_window_t win;
    xcb_pixmap_t dim_pm, bright_pm, frame_pm;
    xcb_gcontext_t gc;
    xcb_cursor_t cursor;
    int w, h;
    int hint_x, hint_w;
    bool painted;
    bool last_has;
    int last_sel_x, last_sel_y, last_sel_w, last_sel_h;
    int last_label_x, last_label_y, last_label_w, last_label_h;
    int last_tb_x, last_tb_y, last_tb_w, last_tb_h;
    int sel_x, sel_y, sel_w, sel_h;
    bool has_sel;
    int press_x, press_y;
    int drag_mode;
    int start_sel_x, start_sel_y, start_sel_w, start_sel_h;
    int fixed_x, fixed_y;
    bool prev_has;
    int prev_x, prev_y, prev_w, prev_h;
    bool prev_moved;
    bool moved;
    bool have_reminder;
    KeyMap km;
    bool have_km;
} Overlay;

static void overlay_rect_norm(Overlay *o, int x0, int y0, int x1, int y1, int *rx, int *ry, int *rw, int *rh) {
    if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
    if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > o->w - 1) x1 = o->w - 1;
    if (y1 > o->h - 1) y1 = o->h - 1;
    if (x1 < x0) x1 = x0;
    if (y1 < y0) y1 = y0;
    *rx = x0; *ry = y0; *rw = x1 - x0 + 1; *rh = y1 - y0 + 1;
}

// Center the hint bar on the monitor under the pointer (or the primary monitor)
// instead of the root midpoint, which can fall on the seam between monitors.
static void overlay_pick_monitor(Overlay *o) {
    o->hint_x = 0;
    o->hint_w = o->w;
    int ref_x = o->w / 2, ref_y = o->h / 2;
    xcb_query_pointer_reply_t *prep = xcb_query_pointer_reply(o->c, xcb_query_pointer(o->c, o->scr->root), NULL);
    if (prep) {
        if (prep->same_screen) { ref_x = prep->root_x; ref_y = prep->root_y; }
        free(prep);
    }
    xcb_randr_get_monitors_reply_t *mrep = xcb_randr_get_monitors_reply(
        o->c, xcb_randr_get_monitors(o->c, o->scr->root, 1u), NULL);
    if (!mrep) return;
    const xcb_randr_monitor_info_t *hit = NULL, *primary = NULL, *first = NULL;
    xcb_randr_monitor_info_iterator_t it = xcb_randr_get_monitors_monitors_iterator(mrep);
    while (it.rem) {
        const xcb_randr_monitor_info_t *mi = it.data;
        if (mi->width > 0u && mi->height > 0u) {
            if (!first) first = mi;
            if (mi->primary && !primary) primary = mi;
            int mx = (int)mi->x, my = (int)mi->y;
            if (ref_x >= mx && ref_x < mx + (int)mi->width && ref_y >= my && ref_y < my + (int)mi->height) hit = mi;
        }
        xcb_randr_monitor_info_next(&it);
    }
    const xcb_randr_monitor_info_t *chosen = hit ? hit : (primary ? primary : first);
    if (chosen) {
        o->hint_x = (int)chosen->x;
        o->hint_w = (int)chosen->width;
    }
    free(mrep);
}

// Upload an image in row bands below the X server's maximum request size; a single
// full-desktop PutImage exceeds BIG-REQUESTS on 4K and multi-monitor desktops.
static bool overlay_put_rgba_at(xcb_connection_t *c, xcb_pixmap_t pm, xcb_gcontext_t gc,
                                int at_x, int at_y, int w, int h, uint8_t depth, const uint8_t *data) {
    if (w <= 0 || h <= 0) return false;
    size_t row_bytes = (size_t)w * 4u;
    size_t max_bytes = (size_t)xcb_get_maximum_request_length(c) * 4u;
    size_t budget = max_bytes > 256u ? max_bytes - 256u : row_bytes;
    if (budget > 4u * 1024u * 1024u) budget = 4u * 1024u * 1024u;
    if (budget < row_bytes) budget = row_bytes;
    size_t band_rows = budget / row_bytes;
    if (band_rows == 0u) band_rows = 1u;
    if (band_rows > (size_t)h) band_rows = (size_t)h;
    for (int y = 0; y < h; ) {
        int band = (int)band_rows;
        if (y + band > h) band = h - y;
        uint32_t bytes = (uint32_t)((size_t)band * row_bytes);
        xcb_void_cookie_t ck = xcb_put_image_checked(c, XCB_IMAGE_FORMAT_Z_PIXMAP, pm, gc,
                                                     (uint16_t)w, (uint16_t)band,
                                                     (int16_t)at_x, (int16_t)(at_y + y),
                                                     0, depth, bytes, data + (size_t)y * row_bytes);
        xcb_generic_error_t *err = xcb_request_check(c, ck);
        if (err) {
            free(err);
            return false;
        }
        y += band;
    }
    return !xcb_connection_has_error(c);
}

static bool overlay_put_rgba(xcb_connection_t *c, xcb_pixmap_t pm, xcb_gcontext_t gc,
                             int w, int h, uint8_t depth, const uint8_t *data) {
    return overlay_put_rgba_at(c, pm, gc, 0, 0, w, h, depth, data);
}

static void overlay_set_gc(Overlay *o, uint32_t fg, uint32_t bg, uint32_t line_w) {
    uint32_t vals[3] = { fg, bg, line_w };
    xcb_change_gc(o->c, o->gc, XCB_GC_FOREGROUND | XCB_GC_BACKGROUND | XCB_GC_LINE_WIDTH, vals);
}

static const char OVERLAY_HINT[] =
    "Drag to select / move   |   Drag corners to resize   |   Enter: capture   |   Esc / right-click: cancel";

static const char OVERLAY_CAPTURE[] = "Capture";

static void overlay_font_apply(cairo_t *cr, double size, bool bold) {
    cairo_select_font_face(cr, "Blood Mono", CAIRO_FONT_SLANT_NORMAL,
                           bold ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, size);
}

static void overlay_text_size(const char *text, double size, bool bold, double *tw, double *th) {
    double w = 0.0, h = 0.0;
    cairo_surface_t *scratch = cairo_image_surface_create(CAIRO_FORMAT_A8, 1, 1);
    if (cairo_surface_status(scratch) == CAIRO_STATUS_SUCCESS) {
        cairo_t *cr = cairo_create(scratch);
        overlay_font_apply(cr, size, bold);
        cairo_text_extents_t te;
        cairo_font_extents_t fe;
        cairo_text_extents(cr, text, &te);
        cairo_font_extents(cr, &fe);
        if (cairo_status(cr) == CAIRO_STATUS_SUCCESS) {
            w = te.x_advance;
            h = fe.ascent + fe.descent;
        }
        cairo_destroy(cr);
    }
    cairo_surface_destroy(scratch);
    if (w <= 0.0) w = (double)strlen(text) * size * 0.62;
    if (h <= 0.0) h = size * 1.2;
    *tw = w;
    *th = h;
}

static void overlay_rounded_rect(cairo_t *cr, double x, double y, double w, double h, double r) {
    if (r > w * 0.5) r = w * 0.5;
    if (r > h * 0.5) r = h * 0.5;
    if (r < 0.0) r = 0.0;
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -1.5707963267948966, 0.0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0.0, 1.5707963267948966);
    cairo_arc(cr, x + r, y + h - r, r, 1.5707963267948966, 3.141592653589793);
    cairo_arc(cr, x + r, y + r, r, 3.141592653589793, 4.7123889803846899);
    cairo_close_path(cr);
}

static int overlay_clampi(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

// Separable box blur over opaque BGRA rows; two passes approximate frosted glass.
static void overlay_box_blur_bgra(uint8_t *px, int w, int h, int radius) {
    if (!px || radius <= 0 || w <= 0 || h <= 0) return;
    uint8_t *tmp = (uint8_t *)malloc((size_t)w * (size_t)h * 4u);
    if (!tmp) return;
    int win = radius * 2 + 1;
    for (int y = 0; y < h; y++) {
        const uint8_t *row = px + (size_t)y * (size_t)w * 4u;
        uint8_t *dst = tmp + (size_t)y * (size_t)w * 4u;
        int sum_b = 0, sum_g = 0, sum_r = 0;
        for (int i = -radius; i <= radius; i++) {
            int sx = overlay_clampi(i, 0, w - 1);
            sum_b += row[sx * 4 + 0];
            sum_g += row[sx * 4 + 1];
            sum_r += row[sx * 4 + 2];
        }
        for (int x = 0; x < w; x++) {
            dst[x * 4 + 0] = (uint8_t)(sum_b / win);
            dst[x * 4 + 1] = (uint8_t)(sum_g / win);
            dst[x * 4 + 2] = (uint8_t)(sum_r / win);
            dst[x * 4 + 3] = 255u;
            int ox = overlay_clampi(x - radius, 0, w - 1);
            int nx = overlay_clampi(x + radius + 1, 0, w - 1);
            sum_b += row[nx * 4 + 0] - row[ox * 4 + 0];
            sum_g += row[nx * 4 + 1] - row[ox * 4 + 1];
            sum_r += row[nx * 4 + 2] - row[ox * 4 + 2];
        }
    }
    for (int x = 0; x < w; x++) {
        int sum_b = 0, sum_g = 0, sum_r = 0;
        for (int i = -radius; i <= radius; i++) {
            int sy = overlay_clampi(i, 0, h - 1);
            const uint8_t *src = tmp + ((size_t)sy * (size_t)w + (size_t)x) * 4u;
            sum_b += src[0];
            sum_g += src[1];
            sum_r += src[2];
        }
        for (int y = 0; y < h; y++) {
            uint8_t *dst = px + ((size_t)y * (size_t)w + (size_t)x) * 4u;
            dst[0] = (uint8_t)(sum_b / win);
            dst[1] = (uint8_t)(sum_g / win);
            dst[2] = (uint8_t)(sum_r / win);
            dst[3] = 255u;
            int oy = overlay_clampi(y - radius, 0, h - 1);
            int ny = overlay_clampi(y + radius + 1, 0, h - 1);
            const uint8_t *old = tmp + ((size_t)oy * (size_t)w + (size_t)x) * 4u;
            const uint8_t *next = tmp + ((size_t)ny * (size_t)w + (size_t)x) * 4u;
            sum_b += next[0] - old[0];
            sum_g += next[1] - old[1];
            sum_r += next[2] - old[2];
        }
    }
    free(tmp);
}

typedef struct {
    int x0, y0, x1, y1;
} DamageRect;

static void damage_clear(DamageRect *d) {
    d->x0 = 1 << 30;
    d->y0 = 1 << 30;
    d->x1 = -(1 << 30);
    d->y1 = -(1 << 30);
}

static void damage_add(DamageRect *d, int x, int y, int w, int h) {
    if (w <= 0 || h <= 0) return;
    if (x < d->x0) d->x0 = x;
    if (y < d->y0) d->y0 = y;
    if (x + w > d->x1) d->x1 = x + w;
    if (y + h > d->y1) d->y1 = y + h;
}

static void damage_control(DamageRect *d, int x, int y, int w, int h) {
    damage_add(d, x - OVL_GLASS_PAD, y - OVL_GLASS_PAD,
               w + OVL_GLASS_PAD * 2, h + OVL_GLASS_PAD * 2);
}

static void overlay_hint_rect(const Overlay *o, int *bx, int *by, int *bw, int *bh) {
    double twd, thd;
    overlay_text_size(OVERLAY_HINT, 12.5, false, &twd, &thd);
    int tw = (int)ceil(twd) + 14 * 2 + 6 + 9;
    int th = 36;
    int area_x = o->hint_x, area_w = o->hint_w;
    if (area_w < tw + 12) { area_x = 0; area_w = o->w; }
    int x = area_x + (area_w - tw) / 2;
    if (x < area_x + 6) x = area_x + 6;
    if (x + tw > area_x + area_w - 6) x = area_x + area_w - tw - 6;
    int y = 14;
    if (x < 6) x = 6;
    *bx = x; *by = y; *bw = tw; *bh = th;
}

static bool overlay_point_in(int px, int py, int x, int y, int w, int h) {
    return px >= x && py >= y && px < x + w && py < y + h;
}

typedef struct {
    int tx, ty, tw, th;
    int cancel_ox, cancel_oy, cancel_w, cancel_h;
    int capture_ox, capture_oy, capture_w, capture_h;
    int full_ox, full_oy, full_w, full_h;
} OverlayToolbar;

// The floating toolbar is centered under the selection with enough clearance
// that its shadow never crosses the selection border.
static void overlay_toolbar_layout(const Overlay *o, int sx, int sy, int sw, int sh, OverlayToolbar *tb) {
    const int pad = 8, gap = 8, side_w = 58, btn_h = 46, center_w = 116;
    tb->tw = pad * 2 + side_w + gap + center_w + gap + side_w;
    tb->th = pad * 2 + btn_h;
    int x = sx + (sw - tb->tw) / 2;
    if (x < 6) x = 6;
    if (x + tb->tw > o->w - 6) x = o->w - tb->tw - 6;
    if (x < 6) x = 6;
    int y = sy + sh + 18;
    if (y + tb->th > o->h - 8) {
        int above = sy - tb->th - 18;
        if (above >= 8) {
            y = above;
        } else {
            int inside = sy + sh - tb->th - 18;
            if (inside < sy + 18) inside = sy + 18;
            if (inside + tb->th > o->h - 8) inside = o->h - tb->th - 8;
            if (inside < 6) inside = 6;
            y = inside;
        }
    }
    tb->tx = x; tb->ty = y;
    tb->cancel_ox = pad; tb->cancel_oy = pad; tb->cancel_w = side_w; tb->cancel_h = btn_h;
    tb->capture_ox = pad + side_w + gap; tb->capture_oy = pad; tb->capture_w = center_w; tb->capture_h = btn_h;
    tb->full_ox = pad + side_w + gap + center_w + gap; tb->full_oy = pad; tb->full_w = side_w; tb->full_h = btn_h;
}

// Return the corner under the pointer: 0 = top-left, 1 = top-right,
// 2 = bottom-left, 3 = bottom-right; -1 when outside every handle.
static int overlay_hit_handle(const Overlay *o, int px, int py) {
    if (!o->has_sel || o->sel_w <= 0 || o->sel_h <= 0) return -1;
    int xs[2] = { o->sel_x, o->sel_x + o->sel_w };
    int ys[2] = { o->sel_y, o->sel_y + o->sel_h };
    const int tol = 12;
    int best = -1;
    long best_d = (long)tol * (long)tol + 1;
    for (int ix = 0; ix < 2; ix++) {
        for (int iy = 0; iy < 2; iy++) {
            long dx = px - xs[ix], dy = py - ys[iy];
            long d = dx * dx + dy * dy;
            if (d <= (long)tol * (long)tol && d < best_d) {
                best_d = d;
                best = iy * 2 + ix;
            }
        }
    }
    return best;
}

static void overlay_label_for(const Overlay *o, int sx, int sy, int sw, int sh, bool moved,
                              char *lbl, size_t cap, int *lx, int *ly, int *lw, int *lh) {
    if (moved) snprintf(lbl, cap, "%d x %d px", sw, sh);
    else snprintf(lbl, cap, "%d x %d px  -  last selection (Enter to capture)", sw, sh);
    double twd, thd;
    overlay_text_size(lbl, 12.0, false, &twd, &thd);
    int tw = (int)ceil(twd) + 24;
    int th = 28;
    int x = sx;
    int y = (sy >= th + 16) ? sy - th - 16 : sy + 18;
    if (x + tw > o->w - 6) x = o->w - tw - 6;
    if (x < 6) x = 6;
    if (y < 6) y = 6;
    if (y + th > o->h - 6) y = o->h - th - 6;
    *lx = x; *ly = y; *lw = tw; *lh = th;
}

static void overlay_fill_background(const Overlay *o, int px0, int py0, int pw, int ph, uint8_t *out) {
    int sx0 = o->sel_x, sy0 = o->sel_y, sx1 = o->sel_x + o->sel_w, sy1 = o->sel_y + o->sel_h;
    bool have_bright = o->has_sel && o->sel_w > 0 && o->sel_h > 0;
    for (int row = 0; row < ph; row++) {
        int sy = py0 + row;
        for (int col = 0; col < pw; col++) {
            int sx = px0 + col;
            size_t idx = ((size_t)sy * (size_t)o->snap->w + (size_t)sx) * 4u;
            uint8_t r = o->snap->rgba[idx + 0];
            uint8_t g = o->snap->rgba[idx + 1];
            uint8_t b = o->snap->rgba[idx + 2];
            bool bright = have_bright && sx >= sx0 && sx < sx1 && sy >= sy0 && sy < sy1;
            if (!bright) {
                r = (uint8_t)((r * 78u) / 255u);
                g = (uint8_t)((g * 78u) / 255u);
                b = (uint8_t)((b * 78u) / 255u);
            }
            size_t at = ((size_t)row * (size_t)pw + (size_t)col) * 4u;
            out[at + 0] = b; out[at + 1] = g; out[at + 2] = r; out[at + 3] = 255u;
        }
    }
}

typedef void (*OverlayGlassBody)(cairo_t *cr, double lx, double ly, double lw, double lh, void *ctx);

// Compose a frosted, translucent glass panel over the frozen screen pixels. The
// backdrop under the control is blurred, tinted and clipped to a rounded rect so
// the overlay stays translucent without needing a compositing manager.
static void overlay_draw_glass_panel(Overlay *o, int x, int y, int w, int h, int radius,
                                     bool accent, OverlayGlassBody body, void *body_ctx) {
    if (!o->snap || !o->snap->rgba || w <= 0 || h <= 0) return;
    int px0 = x - OVL_GLASS_PAD, py0 = y - OVL_GLASS_PAD;
    int px1 = x + w + OVL_GLASS_PAD, py1 = y + h + OVL_GLASS_PAD;
    if (px0 < 0) px0 = 0;
    if (py0 < 0) py0 = 0;
    if (px1 > o->w) px1 = o->w;
    if (py1 > o->h) py1 = o->h;
    int pw = px1 - px0, ph = py1 - py0;
    if (pw <= 0 || ph <= 0) return;
    uint8_t *buf = (uint8_t *)malloc((size_t)pw * (size_t)ph * 4u);
    uint8_t *blur = (uint8_t *)malloc((size_t)pw * (size_t)ph * 4u);
    if (!buf || !blur) { free(buf); free(blur); return; }
    overlay_fill_background(o, px0, py0, pw, ph, buf);
    memcpy(blur, buf, (size_t)pw * (size_t)ph * 4u);
    overlay_box_blur_bgra(blur, pw, ph, 4);
    overlay_box_blur_bgra(blur, pw, ph, 4);

    cairo_surface_t *surf = cairo_image_surface_create_for_data(buf, CAIRO_FORMAT_ARGB32, pw, ph, pw * 4);
    cairo_surface_t *bgsurf = cairo_image_surface_create_for_data(blur, CAIRO_FORMAT_ARGB32, pw, ph, pw * 4);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS ||
        cairo_surface_status(bgsurf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surf);
        cairo_surface_destroy(bgsurf);
        free(buf);
        free(blur);
        return;
    }
    double lx = (double)(x - px0), ly = (double)(y - py0);
    double lw = (double)w, lh = (double)h;
    cairo_t *cr = cairo_create(surf);

    for (int layer = 5; layer >= 1; layer--) {
        double grow = (double)layer * 1.6;
        overlay_rounded_rect(cr, lx - grow, ly - grow + 2.0, lw + grow * 2.0, lh + grow * 2.0,
                             (double)radius + grow);
        cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.04);
        cairo_fill(cr);
    }

    cairo_save(cr);
    overlay_rounded_rect(cr, lx, ly, lw, lh, (double)radius);
    cairo_clip(cr);
    cairo_set_source_surface(cr, bgsurf, 0.0, 0.0);
    cairo_paint(cr);

    cairo_pattern_t *tint = cairo_pattern_create_linear(0.0, ly, 0.0, ly + lh);
    if (accent) {
        cairo_pattern_add_color_stop_rgba(tint, 0.0, 1.0, 0.36, 0.39, 0.86);
        cairo_pattern_add_color_stop_rgba(tint, 1.0, 0.68, 0.11, 0.17, 0.84);
    } else {
        cairo_pattern_add_color_stop_rgba(tint, 0.0, 0.15, 0.11, 0.13, 0.58);
        cairo_pattern_add_color_stop_rgba(tint, 1.0, 0.04, 0.03, 0.04, 0.72);
    }
    cairo_set_source(cr, tint);
    cairo_paint(cr);
    cairo_pattern_destroy(tint);

    cairo_pattern_t *sheen = cairo_pattern_create_linear(0.0, ly, 0.0, ly + lh * 0.58);
    cairo_pattern_add_color_stop_rgba(sheen, 0.0, 1.0, 1.0, 1.0, accent ? 0.24 : 0.15);
    cairo_pattern_add_color_stop_rgba(sheen, 1.0, 1.0, 1.0, 1.0, 0.0);
    cairo_set_source(cr, sheen);
    cairo_paint(cr);
    cairo_pattern_destroy(sheen);
    cairo_restore(cr);

    overlay_rounded_rect(cr, lx + 0.5, ly + 0.5, lw - 1.0, lh - 1.0, (double)radius - 0.5);
    cairo_set_line_width(cr, 1.0);
    cairo_pattern_t *rim = cairo_pattern_create_linear(0.0, ly, 0.0, ly + lh);
    if (accent) {
        cairo_pattern_add_color_stop_rgba(rim, 0.0, 1.0, 1.0, 1.0, 0.52);
        cairo_pattern_add_color_stop_rgba(rim, 1.0, 1.0, 1.0, 1.0, 0.16);
    } else {
        cairo_pattern_add_color_stop_rgba(rim, 0.0, 1.0, 1.0, 1.0, 0.34);
        cairo_pattern_add_color_stop_rgba(rim, 1.0, 1.0, 1.0, 1.0, 0.08);
    }
    cairo_set_source(cr, rim);
    cairo_stroke(cr);
    cairo_pattern_destroy(rim);

    if (body) body(cr, lx, ly, lw, lh, body_ctx);

    cairo_destroy(cr);
    cairo_surface_flush(surf);
    overlay_put_rgba_at(o->c, o->frame_pm, o->gc, px0, py0, pw, ph, o->scr->root_depth, buf);
    cairo_surface_destroy(surf);
    cairo_surface_destroy(bgsurf);
    free(buf);
    free(blur);
}

typedef struct {
    const char *text;
    double font_size;
    bool bold;
    int icon;
} OverlayGlassText;

static void overlay_glass_text_body(cairo_t *cr, double lx, double ly, double lw, double lh, void *ctx) {
    (void)lw;
    const OverlayGlassText *body = (const OverlayGlassText *)ctx;
    double text_x = lx + 12.0;
    double center_y = ly + lh * 0.5;
    if (body->icon == 1) {
        double dot_x = lx + 17.0;
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.18);
        cairo_arc(cr, dot_x, center_y, 4.6, 0.0, 6.283185307179586);
        cairo_fill(cr);
        cairo_set_source_rgba(cr, 1.0, 0.36, 0.39, 0.98);
        cairo_arc(cr, dot_x, center_y, 2.5, 0.0, 6.283185307179586);
        cairo_fill(cr);
        text_x = lx + 29.0;
    } else if (body->icon == 2) {
        double ring_x = lx + 20.0;
        cairo_set_line_width(cr, 1.6);
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.95);
        cairo_arc(cr, ring_x, center_y, 5.0, 0.0, 6.283185307179586);
        cairo_stroke(cr);
        cairo_arc(cr, ring_x, center_y, 2.0, 0.0, 6.283185307179586);
        cairo_fill(cr);
        text_x = lx + 34.0;
    }
    overlay_font_apply(cr, body->font_size, body->bold);
    cairo_font_extents_t fe;
    cairo_font_extents(cr, &fe);
    double baseline = ly + (lh - (fe.ascent + fe.descent)) * 0.5 + fe.ascent;
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.32);
    cairo_move_to(cr, text_x, baseline + 1.0);
    cairo_show_text(cr, body->text);
    cairo_set_source_rgba(cr, 0.96, 0.96, 0.98, 0.96);
    cairo_move_to(cr, text_x, baseline);
    cairo_show_text(cr, body->text);
}

static void overlay_draw_glass(Overlay *o, int x, int y, int w, int h, int radius,
                               bool accent, const char *text, double font_size,
                               bool bold, int icon) {
    OverlayGlassText body = { text, font_size, bold, icon };
    overlay_draw_glass_panel(o, x, y, w, h, radius, accent, overlay_glass_text_body, &body);
}

static void overlay_icon_close(cairo_t *cr, double cx, double cy) {
    cairo_new_path(cr);
    cairo_set_line_width(cr, 1.8);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.92);
    cairo_move_to(cr, cx - 5.0, cy - 5.0);
    cairo_line_to(cr, cx + 5.0, cy + 5.0);
    cairo_stroke(cr);
    cairo_move_to(cr, cx + 5.0, cy - 5.0);
    cairo_line_to(cr, cx - 5.0, cy + 5.0);
    cairo_stroke(cr);
}

static void overlay_icon_monitor(cairo_t *cr, double cx, double cy) {
    cairo_new_path(cr);
    cairo_set_line_width(cr, 1.5);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.92);
    overlay_rounded_rect(cr, cx - 8.0, cy - 7.0, 16.0, 11.0, 2.0);
    cairo_stroke(cr);
    cairo_move_to(cr, cx, cy + 4.0);
    cairo_line_to(cr, cx, cy + 7.0);
    cairo_stroke(cr);
    cairo_move_to(cr, cx - 4.0, cy + 7.0);
    cairo_line_to(cr, cx + 4.0, cy + 7.0);
    cairo_stroke(cr);
}

static void overlay_caption(cairo_t *cr, const char *text, double cx, double baseline, double size) {
    cairo_new_path(cr);
    overlay_font_apply(cr, size, false);
    cairo_text_extents_t te;
    cairo_text_extents(cr, text, &te);
    double x = cx - te.x_advance * 0.5;
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.28);
    cairo_move_to(cr, x, baseline + 1.0);
    cairo_show_text(cr, text);
    cairo_set_source_rgba(cr, 0.95, 0.95, 0.98, 0.86);
    cairo_move_to(cr, x, baseline);
    cairo_show_text(cr, text);
}

static void overlay_glass_toolbar_body(cairo_t *cr, double lx, double ly, double lw, double lh, void *ctx) {
    (void)lw;
    (void)lh;
    const OverlayToolbar *tb = (const OverlayToolbar *)ctx;

    const int side_ox[2] = { tb->cancel_ox, tb->full_ox };
    for (int i = 0; i < 2; i++) {
        double bx = lx + side_ox[i], by = ly + tb->cancel_oy;
        double bw = tb->cancel_w, bh = tb->cancel_h;
        overlay_rounded_rect(cr, bx, by, bw, bh, 13.0);
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.075);
        cairo_fill(cr);
        overlay_rounded_rect(cr, bx + 0.5, by + 0.5, bw - 1.0, bh - 1.0, 12.5);
        cairo_set_line_width(cr, 1.0);
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.16);
        cairo_stroke(cr);
    }

    double cx = lx + tb->capture_ox, cy = ly + tb->capture_oy;
    double cw = tb->capture_w, ch = tb->capture_h;
    overlay_rounded_rect(cr, cx, cy, cw, ch, 14.0);
    cairo_pattern_t *fill = cairo_pattern_create_linear(0.0, cy, 0.0, cy + ch);
    cairo_pattern_add_color_stop_rgba(fill, 0.0, 1.0, 0.36, 0.39, 0.88);
    cairo_pattern_add_color_stop_rgba(fill, 1.0, 0.68, 0.11, 0.17, 0.86);
    cairo_set_source(cr, fill);
    cairo_fill(cr);
    cairo_pattern_destroy(fill);

    cairo_save(cr);
    overlay_rounded_rect(cr, cx, cy, cw, ch, 14.0);
    cairo_clip(cr);
    cairo_pattern_t *gloss = cairo_pattern_create_linear(0.0, cy, 0.0, cy + ch * 0.58);
    cairo_pattern_add_color_stop_rgba(gloss, 0.0, 1.0, 1.0, 1.0, 0.24);
    cairo_pattern_add_color_stop_rgba(gloss, 1.0, 1.0, 1.0, 1.0, 0.0);
    cairo_set_source(cr, gloss);
    cairo_paint(cr);
    cairo_pattern_destroy(gloss);
    cairo_restore(cr);

    overlay_rounded_rect(cr, cx + 0.5, cy + 0.5, cw - 1.0, ch - 1.0, 13.5);
    cairo_set_line_width(cr, 1.0);
    cairo_pattern_t *rim = cairo_pattern_create_linear(0.0, cy, 0.0, cy + ch);
    cairo_pattern_add_color_stop_rgba(rim, 0.0, 1.0, 1.0, 1.0, 0.54);
    cairo_pattern_add_color_stop_rgba(rim, 1.0, 1.0, 1.0, 1.0, 0.18);
    cairo_set_source(cr, rim);
    cairo_stroke(cr);
    cairo_pattern_destroy(rim);

    double cancel_cx = lx + tb->cancel_ox + tb->cancel_w * 0.5;
    double full_cx = lx + tb->full_ox + tb->full_w * 0.5;
    overlay_icon_close(cr, cancel_cx, ly + tb->cancel_oy + 17.0);
    overlay_caption(cr, "Cancel", cancel_cx, ly + tb->cancel_oy + 39.0, 9.5);
    overlay_icon_monitor(cr, full_cx, ly + tb->full_oy + 17.0);
    overlay_caption(cr, "Full", full_cx, ly + tb->full_oy + 39.0, 9.5);

    overlay_font_apply(cr, 13.0, true);
    cairo_text_extents_t te;
    cairo_text_extents(cr, OVERLAY_CAPTURE, &te);
    cairo_font_extents_t fe;
    cairo_font_extents(cr, &fe);
    double icon_d = 11.0, gap = 7.0;
    double total = icon_d + gap + te.x_advance;
    double start = cx + (cw - total) * 0.5;
    double center_y = cy + ch * 0.5;
    double ring_x = start + icon_d * 0.5;
    cairo_new_path(cr);
    cairo_set_line_width(cr, 1.6);
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.95);
    cairo_arc(cr, ring_x, center_y, 5.0, 0.0, 6.283185307179586);
    cairo_stroke(cr);
    cairo_arc(cr, ring_x, center_y, 2.0, 0.0, 6.283185307179586);
    cairo_fill(cr);
    double text_x = start + icon_d + gap;
    double baseline = cy + (ch - (fe.ascent + fe.descent)) * 0.5 + fe.ascent;
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.32);
    cairo_move_to(cr, text_x, baseline + 1.0);
    cairo_show_text(cr, OVERLAY_CAPTURE);
    cairo_set_source_rgba(cr, 0.97, 0.97, 0.99, 0.97);
    cairo_move_to(cr, text_x, baseline);
    cairo_show_text(cr, OVERLAY_CAPTURE);
}

static void overlay_draw_toolbar(Overlay *o, const OverlayToolbar *tb) {
    overlay_draw_glass_panel(o, tb->tx, tb->ty, tb->tw, tb->th, 20, false,
                             overlay_glass_toolbar_body, (void *)tb);
}

static void overlay_draw_hint(Overlay *o) {
    int bx, by, tw, th;
    overlay_hint_rect(o, &bx, &by, &tw, &th);
    overlay_draw_glass(o, bx, by, tw, th, 18, false, OVERLAY_HINT, 12.5, false, 1);
}

static void overlay_draw_handle(Overlay *o, int cx, int cy) {
    if (!o->snap || !o->snap->rgba) return;
    int pad = 9;
    int reach = (int)ceil(OVL_HANDLE_RADIUS) + pad;
    int px0 = cx - reach, py0 = cy - reach;
    int px1 = cx + reach + 1, py1 = cy + reach + 1;
    if (px0 < 0) px0 = 0;
    if (py0 < 0) py0 = 0;
    if (px1 > o->w) px1 = o->w;
    if (py1 > o->h) py1 = o->h;
    int pw = px1 - px0, ph = py1 - py0;
    if (pw <= 0 || ph <= 0) return;
    uint8_t *buf = (uint8_t *)malloc((size_t)pw * (size_t)ph * 4u);
    if (!buf) return;
    overlay_fill_background(o, px0, py0, pw, ph, buf);
    cairo_surface_t *surf = cairo_image_surface_create_for_data(buf, CAIRO_FORMAT_ARGB32, pw, ph, pw * 4);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surf);
        free(buf);
        return;
    }
    cairo_t *cr = cairo_create(surf);
    double lx = (double)(cx - px0), ly = (double)(cy - py0);
    for (int layer = 4; layer >= 1; layer--) {
        cairo_arc(cr, lx, ly + 1.0, OVL_HANDLE_RADIUS + (double)layer * 1.15, 0.0, 6.283185307179586);
        cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.05);
        cairo_fill(cr);
    }
    cairo_pattern_t *fill = cairo_pattern_create_linear(0.0, ly - OVL_HANDLE_RADIUS, 0.0, ly + OVL_HANDLE_RADIUS);
    cairo_pattern_add_color_stop_rgba(fill, 0.0, 1.0, 1.0, 1.0, 1.0);
    cairo_pattern_add_color_stop_rgba(fill, 1.0, 0.86, 0.87, 0.91, 1.0);
    cairo_set_source(cr, fill);
    cairo_arc(cr, lx, ly, OVL_HANDLE_RADIUS, 0.0, 6.283185307179586);
    cairo_fill(cr);
    cairo_pattern_destroy(fill);
    cairo_set_line_width(cr, 1.0);
    cairo_set_source_rgba(cr, 0.08, 0.08, 0.10, 0.22);
    cairo_arc(cr, lx, ly, OVL_HANDLE_RADIUS - 0.35, 0.0, 6.283185307179586);
    cairo_stroke(cr);
    cairo_destroy(cr);
    cairo_surface_flush(surf);
    overlay_put_rgba_at(o->c, o->frame_pm, o->gc, px0, py0, pw, ph, o->scr->root_depth, buf);
    cairo_surface_destroy(surf);
    free(buf);
}

static void overlay_draw_selection_border(Overlay *o, int sx, int sy, int sw, int sh) {
    overlay_set_gc(o, 0xF2F3F7u, 0xF2F3F7u, 2u);
    xcb_rectangle_t border = { (int16_t)sx, (int16_t)sy, (uint16_t)sw, (uint16_t)sh };
    xcb_poly_rectangle(o->c, o->frame_pm, o->gc, 1, &border);
}

// Repaint only the region affected by the previous and current selection so a
// full-screen CopyArea is not sent for every pointer motion; the event loop
// coalesces events into at most one repaint per frame.
static void overlay_redraw(Overlay *o, bool full) {
    int sx = o->sel_x, sy = o->sel_y, sw = o->sel_w, sh = o->sel_h;
    bool have_sel = o->has_sel && sw > 0 && sh > 0;
    if (have_sel) {
        if (sx < 0) { sw += sx; sx = 0; }
        if (sy < 0) { sh += sy; sy = 0; }
        if (sx + sw > o->w) sw = o->w - sx;
        if (sy + sh > o->h) sh = o->h - sy;
        if (sw <= 0 || sh <= 0) have_sel = false;
    }
    char lbl[128];
    lbl[0] = '\0';
    int lx = 0, ly = 0, lw = 0, lh = 0;
    OverlayToolbar tb;
    memset(&tb, 0, sizeof(tb));
    if (have_sel) {
        overlay_label_for(o, sx, sy, sw, sh, o->moved, lbl, sizeof(lbl), &lx, &ly, &lw, &lh);
        overlay_toolbar_layout(o, sx, sy, sw, sh, &tb);
    }
    int hbx, hby, hbw, hbh;
    overlay_hint_rect(o, &hbx, &hby, &hbw, &hbh);

    DamageRect d;
    damage_clear(&d);
    if (full || !o->painted) {
        damage_add(&d, 0, 0, o->w, o->h);
    } else {
        if (o->last_has) {
            damage_add(&d, o->last_sel_x - OVL_SEL_MARGIN, o->last_sel_y - OVL_SEL_MARGIN,
                       o->last_sel_w + OVL_SEL_MARGIN * 2, o->last_sel_h + OVL_SEL_MARGIN * 2);
            damage_control(&d, o->last_label_x, o->last_label_y, o->last_label_w, o->last_label_h);
        }
        if (o->last_tb_w > 0) {
            damage_control(&d, o->last_tb_x, o->last_tb_y, o->last_tb_w, o->last_tb_h);
        }
        if (have_sel) {
            damage_add(&d, sx - OVL_SEL_MARGIN, sy - OVL_SEL_MARGIN,
                       sw + OVL_SEL_MARGIN * 2, sh + OVL_SEL_MARGIN * 2);
            damage_control(&d, lx, ly, lw, lh);
            damage_control(&d, tb.tx, tb.ty, tb.tw, tb.th);
        }
    }
    bool hint_touched = full || !o->painted ||
        (d.x0 < hbx + hbw + OVL_GLASS_PAD && d.x1 > hbx - OVL_GLASS_PAD &&
         d.y0 < hby + hbh + OVL_GLASS_PAD && d.y1 > hby - OVL_GLASS_PAD);
    if (hint_touched) damage_control(&d, hbx, hby, hbw, hbh);
    if (d.x0 < 0) d.x0 = 0;
    if (d.y0 < 0) d.y0 = 0;
    if (d.x1 > o->w) d.x1 = o->w;
    if (d.y1 > o->h) d.y1 = o->h;
    if (d.x1 <= d.x0 || d.y1 <= d.y0) return;

    int dw = d.x1 - d.x0, dh = d.y1 - d.y0;
    // Update the offscreen frame first, then publish the dirty rectangle to the
    // window in one CopyArea request so the compositor never samples a half-drawn frame.
    xcb_copy_area(o->c, o->dim_pm, o->frame_pm, o->gc,
                  (int16_t)d.x0, (int16_t)d.y0, (int16_t)d.x0, (int16_t)d.y0,
                  (uint16_t)dw, (uint16_t)dh);
    if (have_sel) {
        int ix0 = sx > d.x0 ? sx : d.x0;
        int iy0 = sy > d.y0 ? sy : d.y0;
        int ix1 = (sx + sw) < d.x1 ? (sx + sw) : d.x1;
        int iy1 = (sy + sh) < d.y1 ? (sy + sh) : d.y1;
        if (ix1 > ix0 && iy1 > iy0) {
            xcb_copy_area(o->c, o->bright_pm, o->frame_pm, o->gc,
                          (int16_t)ix0, (int16_t)iy0, (int16_t)ix0, (int16_t)iy0,
                          (uint16_t)(ix1 - ix0), (uint16_t)(iy1 - iy0));
        }
        overlay_draw_glass(o, lx, ly, lw, lh, 9, false, lbl, 12.0, false, 0);
        overlay_draw_toolbar(o, &tb);
        overlay_draw_handle(o, sx, sy);
        overlay_draw_handle(o, sx + sw, sy);
        overlay_draw_handle(o, sx, sy + sh);
        overlay_draw_handle(o, sx + sw, sy + sh);
    }
    if (hint_touched) overlay_draw_hint(o);
    if (have_sel) overlay_draw_selection_border(o, sx, sy, sw, sh);
    xcb_copy_area(o->c, o->frame_pm, o->win, o->gc,
                  (int16_t)d.x0, (int16_t)d.y0, (int16_t)d.x0, (int16_t)d.y0,
                  (uint16_t)dw, (uint16_t)dh);
    xcb_flush(o->c);

    o->painted = true;
    o->last_has = have_sel;
    if (have_sel) {
        o->last_sel_x = sx; o->last_sel_y = sy; o->last_sel_w = sw; o->last_sel_h = sh;
        o->last_label_x = lx; o->last_label_y = ly; o->last_label_w = lw; o->last_label_h = lh;
        o->last_tb_x = tb.tx; o->last_tb_y = tb.ty; o->last_tb_w = tb.tw; o->last_tb_h = tb.th;
    } else {
        o->last_label_w = 0; o->last_label_h = 0;
        o->last_tb_w = 0; o->last_tb_h = 0;
    }
}

static void overlay_cleanup(Overlay *o) {
    if (o->c) {
        if (o->win) xcb_destroy_window(o->c, o->win);
        if (o->frame_pm) xcb_free_pixmap(o->c, o->frame_pm);
        if (o->dim_pm) xcb_free_pixmap(o->c, o->dim_pm);
        if (o->bright_pm) xcb_free_pixmap(o->c, o->bright_pm);
        if (o->gc) xcb_free_gc(o->c, o->gc);
        if (o->cursor) xcb_free_cursor(o->c, o->cursor);
        xcb_flush(o->c);
        xcb_disconnect(o->c);
    }
    if (o->have_km) keymap_free(&o->km);
    memset(o, 0, sizeof(*o));
}

// Returns true when the user confirmed a selection; rect is filled in (clamped to screen).
static bool run_overlay(const Snapshot *snap, const int *last_rect, int *out_x, int *out_y, int *out_w, int *out_h, bool *out_full) {
    if (out_full) *out_full = false;
    Overlay o;
    memset(&o, 0, sizeof(o));
    o.snap = snap;
    o.w = snap->w;
    o.h = snap->h;
    const char *disp = getenv("DISPLAY");
    int scr_num = 0;
    o.c = xcb_connect(disp, &scr_num);
    if (!o.c || xcb_connection_has_error(o.c)) { overlay_cleanup(&o); return false; }
    xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(o.c));
    for (int i = 0; i < scr_num && it.rem; i++) xcb_screen_next(&it);
    o.scr = it.data;
    if (!o.scr) { overlay_cleanup(&o); return false; }

    o.dim_pm = xcb_generate_id(o.c);
    o.bright_pm = xcb_generate_id(o.c);
    o.frame_pm = xcb_generate_id(o.c);
    xcb_create_pixmap(o.c, o.scr->root_depth, o.dim_pm, o.scr->root, (uint16_t)o.w, (uint16_t)o.h);
    xcb_create_pixmap(o.c, o.scr->root_depth, o.bright_pm, o.scr->root, (uint16_t)o.w, (uint16_t)o.h);
    xcb_create_pixmap(o.c, o.scr->root_depth, o.frame_pm, o.scr->root, (uint16_t)o.w, (uint16_t)o.h);
    o.gc = xcb_generate_id(o.c);
    xcb_create_gc(o.c, o.gc, o.dim_pm, 0, NULL);

    size_t npix = (size_t)o.w * (size_t)o.h;
    uint8_t *dim = (uint8_t *)malloc(npix * 4u);
    uint8_t *bright = (uint8_t *)malloc(npix * 4u);
    if (!dim || !bright) { free(dim); free(bright); overlay_cleanup(&o); return false; }
    for (size_t i = 0; i < npix; i++) {
        uint8_t r = snap->rgba[i * 4 + 0], gg = snap->rgba[i * 4 + 1], b = snap->rgba[i * 4 + 2];
        bright[i * 4 + 0] = b; bright[i * 4 + 1] = gg; bright[i * 4 + 2] = r; bright[i * 4 + 3] = 255u;
        dim[i * 4 + 0] = (uint8_t)((b * 78u) / 255u);
        dim[i * 4 + 1] = (uint8_t)((gg * 78u) / 255u);
        dim[i * 4 + 2] = (uint8_t)((r * 78u) / 255u);
        dim[i * 4 + 3] = 255u;
    }
    bool uploaded = overlay_put_rgba(o.c, o.dim_pm, o.gc, o.w, o.h, o.scr->root_depth, dim) &&
                    overlay_put_rgba(o.c, o.bright_pm, o.gc, o.w, o.h, o.scr->root_depth, bright);
    free(dim); free(bright);
    if (!uploaded) { overlay_cleanup(&o); return false; }

    o.win = xcb_generate_id(o.c);
    uint32_t mask = XCB_CW_BACK_PIXEL | XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK;
    uint32_t vals[3] = { 0x140B0Eu, 1u,
        XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_KEY_PRESS | XCB_EVENT_MASK_BUTTON_PRESS |
        XCB_EVENT_MASK_BUTTON_RELEASE | XCB_EVENT_MASK_POINTER_MOTION | XCB_EVENT_MASK_STRUCTURE_NOTIFY };
    xcb_create_window(o.c, XCB_COPY_FROM_PARENT, o.win, o.scr->root, 0, 0, (uint16_t)o.w, (uint16_t)o.h, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, o.scr->root_visual, mask, vals);

    // Crosshair cursor from the core "cursor" font; optional if unavailable.
    xcb_font_t cfont = xcb_generate_id(o.c);
    xcb_open_font(o.c, cfont, strlen("cursor"), "cursor");
    o.cursor = xcb_generate_id(o.c);
    xcb_create_glyph_cursor(o.c, o.cursor, cfont, cfont, 34, 34, 0xffff, 0xffff, 0xffff, 0, 0, 0);
    xcb_close_font(o.c, cfont);
    xcb_change_window_attributes(o.c, o.win, XCB_CW_CURSOR, &o.cursor);

    // Start from the remembered selection, clamped to the current screen.
    if (last_rect && last_rect[2] > 0 && last_rect[3] > 0) {
        int x = last_rect[0], y = last_rect[1], w = last_rect[2], h = last_rect[3];
        if (x < 0) { w += x; x = 0; }
        if (y < 0) { h += y; y = 0; }
        if (x + w > o.w) w = o.w - x;
        if (y + h > o.h) h = o.h - y;
        if (w > 0 && h > 0) {
            o.sel_x = x; o.sel_y = y; o.sel_w = w; o.sel_h = h;
            o.has_sel = true;
            o.have_reminder = true;
        }
    }

    keymap_load(o.c, &o.km);
    o.have_km = o.km.syms != NULL;
    overlay_pick_monitor(&o);

    xcb_map_window(o.c, o.win);
    xcb_grab_keyboard(o.c, 0, o.win, XCB_CURRENT_TIME, XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC);
    xcb_set_input_focus(o.c, XCB_INPUT_FOCUS_POINTER_ROOT, o.win, XCB_CURRENT_TIME);
    xcb_flush(o.c);

    bool confirmed = false;
    bool full_choice = false;
    bool done = false;
    bool dirty = true;
    bool full_redraw = true;
    int64_t next_frame = 0;
    while (!done && !is_shutdown()) {
        int wait_ms = 80;
        if (dirty) {
            int64_t remain = next_frame - mono_ms();
            if (remain < 0) remain = 0;
            if (remain > 80) remain = 80;
            wait_ms = (int)remain;
        }
        struct pollfd pfd = { .fd = xcb_get_file_descriptor(o.c), .events = POLLIN };
        int pr = poll(&pfd, 1, wait_ms);
        if (pr > 0) {
            xcb_generic_event_t *ev;
            while ((ev = xcb_poll_for_event(o.c)) != NULL) {
                uint8_t type = ev->response_type & 0x7fu;
                if (type == XCB_EXPOSE) {
                    full_redraw = true;
                    dirty = true;
                } else if (type == XCB_MOTION_NOTIFY) {
                    xcb_motion_notify_event_t *m = (xcb_motion_notify_event_t *)ev;
                    int px = (int)m->event_x, py = (int)m->event_y;
                    if (o.drag_mode == OVL_DRAG_CREATE) {
                        int dx = px - o.press_x, dy = py - o.press_y;
                        if (!o.moved && (dx > 3 || dx < -3 || dy > 3 || dy < -3)) o.moved = true;
                        if (o.moved) {
                            int rx, ry, rw, rh;
                            overlay_rect_norm(&o, o.press_x, o.press_y, px, py, &rx, &ry, &rw, &rh);
                            if (rx != o.sel_x || ry != o.sel_y || rw != o.sel_w || rh != o.sel_h || !o.has_sel) {
                                o.sel_x = rx; o.sel_y = ry; o.sel_w = rw; o.sel_h = rh;
                                o.has_sel = true;
                                dirty = true;
                            }
                        }
                    } else if (o.drag_mode == OVL_DRAG_MOVE) {
                        int nx = o.start_sel_x + (px - o.press_x);
                        int ny = o.start_sel_y + (py - o.press_y);
                        int max_x = o.w - o.start_sel_w, max_y = o.h - o.start_sel_h;
                        if (max_x < 0) max_x = 0;
                        if (max_y < 0) max_y = 0;
                        if (nx < 0) nx = 0;
                        if (ny < 0) ny = 0;
                        if (nx > max_x) nx = max_x;
                        if (ny > max_y) ny = max_y;
                        if (nx != o.sel_x || ny != o.sel_y) {
                            o.sel_x = nx; o.sel_y = ny;
                            o.has_sel = true;
                            o.moved = true;
                            dirty = true;
                        }
                    } else if (o.drag_mode == OVL_DRAG_RESIZE) {
                        int rx, ry, rw, rh;
                        overlay_rect_norm(&o, px, py, o.fixed_x, o.fixed_y, &rx, &ry, &rw, &rh);
                        if (rx != o.sel_x || ry != o.sel_y || rw != o.sel_w || rh != o.sel_h) {
                            o.sel_x = rx; o.sel_y = ry; o.sel_w = rw; o.sel_h = rh;
                            o.has_sel = true;
                            o.moved = true;
                            dirty = true;
                        }
                    }
                } else if (type == XCB_BUTTON_PRESS) {
                    xcb_button_press_event_t *b = (xcb_button_press_event_t *)ev;
                    if (b->detail == 3u || b->detail == 2u) {
                        done = true;
                        free(ev);
                        break;
                    }
                    if (b->detail == 1u) {
                        int px = (int)b->event_x, py = (int)b->event_y;
                        o.press_x = px;
                        o.press_y = py;
                        o.moved = false;
                        o.drag_mode = OVL_DRAG_NONE;
                        int button_action = OVL_DRAG_NONE;
                        if (o.has_sel) {
                            OverlayToolbar tb;
                            overlay_toolbar_layout(&o, o.sel_x, o.sel_y, o.sel_w, o.sel_h, &tb);
                            if (overlay_point_in(px, py, tb.tx + tb.cancel_ox, tb.ty + tb.cancel_oy, tb.cancel_w, tb.cancel_h)) {
                                button_action = OVL_DRAG_CANCEL;
                            } else if (overlay_point_in(px, py, tb.tx + tb.capture_ox, tb.ty + tb.capture_oy, tb.capture_w, tb.capture_h)) {
                                button_action = OVL_DRAG_CAPTURE;
                            } else if (overlay_point_in(px, py, tb.tx + tb.full_ox, tb.ty + tb.full_oy, tb.full_w, tb.full_h)) {
                                button_action = OVL_DRAG_FULL;
                            }
                        }
                        if (button_action != OVL_DRAG_NONE) {
                            o.drag_mode = button_action;
                        } else if (o.has_sel && overlay_hit_handle(&o, px, py) >= 0) {
                            int corner = overlay_hit_handle(&o, px, py);
                            o.drag_mode = OVL_DRAG_RESIZE;
                            int x0 = o.sel_x, y0 = o.sel_y;
                            int x1 = o.sel_x + o.sel_w - 1;
                            int y1 = o.sel_y + o.sel_h - 1;
                            if (corner == 0) { o.fixed_x = x1; o.fixed_y = y1; }
                            else if (corner == 1) { o.fixed_x = x0; o.fixed_y = y1; }
                            else if (corner == 2) { o.fixed_x = x1; o.fixed_y = y0; }
                            else { o.fixed_x = x0; o.fixed_y = y0; }
                        } else if (o.has_sel && overlay_point_in(px, py, o.sel_x, o.sel_y, o.sel_w, o.sel_h)) {
                            o.drag_mode = OVL_DRAG_MOVE;
                            o.start_sel_x = o.sel_x;
                            o.start_sel_y = o.sel_y;
                            o.start_sel_w = o.sel_w;
                            o.start_sel_h = o.sel_h;
                        } else {
                            o.drag_mode = OVL_DRAG_CREATE;
                            o.prev_has = o.has_sel;
                            o.prev_x = o.sel_x;
                            o.prev_y = o.sel_y;
                            o.prev_w = o.sel_w;
                            o.prev_h = o.sel_h;
                            o.prev_moved = o.moved;
                        }
                    }
                } else if (type == XCB_BUTTON_RELEASE) {
                    xcb_button_release_event_t *b = (xcb_button_release_event_t *)ev;
                    if (b->detail == 1u && o.drag_mode != OVL_DRAG_NONE) {
                        int mode = o.drag_mode;
                        int px = (int)b->event_x, py = (int)b->event_y;
                        o.drag_mode = OVL_DRAG_NONE;
                        if (mode == OVL_DRAG_CREATE) {
                            int rx = o.sel_x, ry = o.sel_y, rw = o.sel_w, rh = o.sel_h;
                            if (o.moved) {
                                overlay_rect_norm(&o, o.press_x, o.press_y, px, py, &rx, &ry, &rw, &rh);
                            }
                            if (o.moved && rw >= 4 && rh >= 4) {
                                o.sel_x = rx; o.sel_y = ry; o.sel_w = rw; o.sel_h = rh;
                                o.has_sel = true;
                                o.moved = true;
                            } else {
                                o.has_sel = o.prev_has;
                                o.sel_x = o.prev_x; o.sel_y = o.prev_y;
                                o.sel_w = o.prev_w; o.sel_h = o.prev_h;
                                o.moved = o.prev_moved;
                            }
                            dirty = true;
                        } else if (mode == OVL_DRAG_MOVE) {
                            int nx = o.start_sel_x + (px - o.press_x);
                            int ny = o.start_sel_y + (py - o.press_y);
                            int max_x = o.w - o.start_sel_w, max_y = o.h - o.start_sel_h;
                            if (max_x < 0) max_x = 0;
                            if (max_y < 0) max_y = 0;
                            if (nx < 0) nx = 0;
                            if (ny < 0) ny = 0;
                            if (nx > max_x) nx = max_x;
                            if (ny > max_y) ny = max_y;
                            if (nx != o.sel_x || ny != o.sel_y) {
                                o.sel_x = nx; o.sel_y = ny;
                                o.moved = true;
                            }
                            dirty = true;
                        } else if (mode == OVL_DRAG_RESIZE) {
                            int rx, ry, rw, rh;
                            overlay_rect_norm(&o, px, py, o.fixed_x, o.fixed_y, &rx, &ry, &rw, &rh);
                            if (rx != o.sel_x || ry != o.sel_y || rw != o.sel_w || rh != o.sel_h) {
                                o.sel_x = rx; o.sel_y = ry; o.sel_w = rw; o.sel_h = rh;
                                o.moved = true;
                            }
                            dirty = true;
                        } else if (mode == OVL_DRAG_CAPTURE || mode == OVL_DRAG_CANCEL || mode == OVL_DRAG_FULL) {
                            OverlayToolbar tb;
                            overlay_toolbar_layout(&o, o.sel_x, o.sel_y, o.sel_w, o.sel_h, &tb);
                            if (mode == OVL_DRAG_CAPTURE &&
                                overlay_point_in(px, py, tb.tx + tb.capture_ox, tb.ty + tb.capture_oy, tb.capture_w, tb.capture_h)) {
                                confirmed = true;
                                done = true;
                                free(ev);
                                break;
                            }
                            if (mode == OVL_DRAG_FULL &&
                                overlay_point_in(px, py, tb.tx + tb.full_ox, tb.ty + tb.full_oy, tb.full_w, tb.full_h)) {
                                confirmed = true;
                                full_choice = true;
                                done = true;
                                free(ev);
                                break;
                            }
                            if (mode == OVL_DRAG_CANCEL &&
                                overlay_point_in(px, py, tb.tx + tb.cancel_ox, tb.ty + tb.cancel_oy, tb.cancel_w, tb.cancel_h)) {
                                done = true;
                                free(ev);
                                break;
                            }
                        }
                    }
                } else if (type == XCB_KEY_PRESS) {
                    xcb_key_press_event_t *k = (xcb_key_press_event_t *)ev;
                    xcb_keysym_t sym = o.have_km ? keymap_keysym(&o.km, k->detail) : 0;
                    if (sym == 0xFF1Bu) { // Escape
                        done = true;
                        free(ev);
                        break;
                    }
                    if ((sym == 0xFF0Du || sym == 0xFF8Du) && o.has_sel) { // Return / KP_Enter
                        confirmed = true;
                        done = true;
                        free(ev);
                        break;
                    }
                }
                free(ev);
            }
        }
        if (done) break;
        if (xcb_connection_has_error(o.c)) break;
        if (dirty) {
            int64_t now = mono_ms();
            if (full_redraw || now >= next_frame) {
                overlay_redraw(&o, full_redraw);
                dirty = false;
                full_redraw = false;
                next_frame = mono_ms() + 16;
            }
        }
    }

    if (confirmed && full_choice) {
        if (out_full) *out_full = true;
        *out_x = 0; *out_y = 0; *out_w = o.w; *out_h = o.h;
    } else if (confirmed) {
        int x = o.sel_x, y = o.sel_y, w = o.sel_w, h = o.sel_h;
        if (x < 0) { w += x; x = 0; }
        if (y < 0) { h += y; y = 0; }
        if (x + w > o.w) w = o.w - x;
        if (y + h > o.h) h = o.h - y;
        if (w > 0 && h > 0) {
            *out_x = x; *out_y = y; *out_w = w; *out_h = h;
        } else {
            confirmed = false;
        }
    }
    overlay_cleanup(&o);
    return confirmed;
}

// ---------------------------------------------------------------- capture thread

static void finish_capture_request(int event_kind, int x, int y, int w, int h, bool update_last) {
    pthread_mutex_lock(&g.mu);
    g.capture_busy = false;
    g.overlay_active = false;
    if (event_kind != 0) {
        g.event_kind = event_kind;
        g.event_x = x; g.event_y = y; g.event_w = w; g.event_h = h;
        g.capture_pending = true;
        if (update_last) {
            g.last_x = x; g.last_y = y; g.last_w = w; g.last_h = h;
            g.last_valid = w > 0 && h > 0;
        }
    }
    pthread_cond_broadcast(&g.cond);
    pthread_mutex_unlock(&g.mu);
}

static uint64_t request_capture_internal(uint64_t mode) {
    pthread_mutex_lock(&g.mu);
    if (g.shutdown || g.capture_busy || g.capture_pending || g.overlay_active || g.capture_req != 0) {
        pthread_mutex_unlock(&g.mu);
        return 0u;
    }
    if (mode > SHOT_MODE_REPEAT) mode = SHOT_MODE_REGION;
    g.capture_req = (int)mode + 1;
    pthread_cond_broadcast(&g.cond);
    pthread_mutex_unlock(&g.mu);
    return 1u;
}

static void *instance_thread_main(void *arg) {
    (void)arg;
    char buf[64];
    while (!is_shutdown()) {
        if (g_instance_sock < 0) break;
        struct pollfd pfd = { .fd = g_instance_sock, .events = POLLIN };
        int pr = poll(&pfd, 1, 120);
        if (pr <= 0) continue;
        ssize_t n = recv(g_instance_sock, buf, sizeof(buf) - 1u, 0);
        if (n <= 0) continue;
        buf[n] = '\0';
        while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) buf[--n] = '\0';
        if (strcmp(buf, "show") == 0) {
            push_ui_event((int)SHOT_EV_SHOW_VIEWER);
        } else if (strcmp(buf, "settings") == 0) {
            push_ui_event((int)SHOT_EV_SHOW_SETTINGS);
        } else if (strcmp(buf, "capture") == 0) {
            request_capture_internal(SHOT_MODE_REGION);
        } else if (strcmp(buf, "full") == 0) {
            request_capture_internal(SHOT_MODE_FULL);
        } else if (strcmp(buf, "repeat") == 0) {
            request_capture_internal(SHOT_MODE_REPEAT);
        }
    }
    return NULL;
}

static void *capture_thread_main(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g.mu);
        while (!g.shutdown && g.capture_req == 0) pthread_cond_wait(&g.cond, &g.mu);
        if (g.shutdown) { pthread_mutex_unlock(&g.mu); break; }
        int req = g.capture_req;
        g.capture_req = 0;
        g.capture_busy = true;
        char runtime[512];
        snprintf(runtime, sizeof(runtime), "%s", g.runtime_dir);
        pthread_mutex_unlock(&g.mu);

        uint64_t mode = (uint64_t)(req - 1);
        int lx = 0, ly = 0, lw = 0, lh = 0;
        bool lvalid = false;
        pthread_mutex_lock(&g.mu);
        lx = g.last_x; ly = g.last_y; lw = g.last_w; lh = g.last_h; lvalid = g.last_valid;
        pthread_mutex_unlock(&g.mu);

        // Optionally hide the app window before grabbing so it never appears in the
        // screenshot. Off by default: keep an open window visible for troubleshooting.
        bool was_visible = own_window_viewable();
        pthread_mutex_lock(&g.mu);
        bool auto_hide = g.auto_hide_on_capture;
        pthread_mutex_unlock(&g.mu);
        if (auto_hide) {
            if (g.host != 0u) blood_ui_set_visible(g.host, 0u);
            sleep_ms(90);
        }

        Snapshot snap;
        if (!grab_screen(&snap)) {
            finish_capture_request((int)SHOT_EV_CAPTURE_FAILED, 0, 0, 0, 0, false);
            continue;
        }
        char raw_path[640];
        snprintf(raw_path, sizeof(raw_path), "%s/capture.raw", runtime);
        ensure_dir_recursive(runtime);

        bool is_repeat = mode == SHOT_MODE_REPEAT;
        if (is_repeat && !lvalid) { mode = SHOT_MODE_REGION; is_repeat = false; }
        if (mode == SHOT_MODE_FULL) {
            int sw = snap.w, sh = snap.h;
            bool ok = write_raw_rgba(raw_path, snap.rgba, snap.w, snap.h);
            snapshot_free(&snap);
            finish_capture_request(ok ? (int)SHOT_EV_CAPTURE_FULL : (int)SHOT_EV_CAPTURE_FAILED, 0, 0, sw, sh, false);
        } else if (is_repeat) {
            int rx = lx, ry = ly, rw = lw, rh = lh;
            if (rx < 0) { rw += rx; rx = 0; }
            if (ry < 0) { rh += ry; ry = 0; }
            if (rx + rw > snap.w) rw = snap.w - rx;
            if (ry + rh > snap.h) rh = snap.h - ry;
            uint8_t *crop = (rw > 0 && rh > 0) ? crop_rgba(&snap, rx, ry, rw, rh) : NULL;
            int cw = rw, ch = rh;
            snapshot_free(&snap);
            bool ok = crop && write_raw_rgba(raw_path, crop, cw, ch);
            free(crop);
            finish_capture_request(ok ? (int)SHOT_EV_CAPTURE_REPEAT : (int)SHOT_EV_CAPTURE_FAILED, rx, ry, cw, ch, false);
        } else {
            pthread_mutex_lock(&g.mu);
            g.overlay_active = true;
            pthread_mutex_unlock(&g.mu);
            int last_rect[4] = { lx, ly, lw, lh };
            int rx = 0, ry = 0, rw = 0, rh = 0;
            bool full_choice = false;
            bool ok = run_overlay(&snap, lvalid ? last_rect : NULL, &rx, &ry, &rw, &rh, &full_choice);
            if (ok && full_choice) {
                int sw = snap.w, sh = snap.h;
                bool wrote = write_raw_rgba(raw_path, snap.rgba, sw, sh);
                snapshot_free(&snap);
                finish_capture_request(wrote ? (int)SHOT_EV_CAPTURE_FULL : (int)SHOT_EV_CAPTURE_FAILED, 0, 0, sw, sh, false);
            } else if (ok) {
                uint8_t *crop = crop_rgba(&snap, rx, ry, rw, rh);
                snapshot_free(&snap);
                bool wrote = crop && write_raw_rgba(raw_path, crop, rw, rh);
                free(crop);
                finish_capture_request(wrote ? (int)SHOT_EV_CAPTURE_REGION : (int)SHOT_EV_CAPTURE_FAILED, rx, ry, rw, rh, wrote);
            } else {
                snapshot_free(&snap);
                finish_capture_request(was_visible ? (int)SHOT_EV_CAPTURE_CANCELLED : 0, 0, 0, 0, 0, false);
            }
        }
    }
    return NULL;
}

// ---------------------------------------------------------------- hotkey thread

static void *hotkey_thread_main(void *arg) {
    (void)arg;
    const char *disp = getenv("DISPLAY");
    if (!disp || !disp[0]) return NULL;
    int scr_num = 0;
    xcb_connection_t *c = xcb_connect(disp, &scr_num);
    if (!c || xcb_connection_has_error(c)) { if (c) xcb_disconnect(c); return NULL; }
    xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(c));
    for (int i = 0; i < scr_num && it.rem; i++) xcb_screen_next(&it);
    xcb_screen_t *scr = it.data;
    if (!scr) { xcb_disconnect(c); return NULL; }
    xcb_window_t root = scr->root;
    uint64_t seen_ver = ~0ull;
    xcb_keycode_t grabbed_kc = 0;
    uint16_t grabbed_mods = 0;
    int xfd = xcb_get_file_descriptor(c);
    int64_t last_trigger = -100000;

    while (!is_shutdown()) {
        pthread_mutex_lock(&g.mu);
        uint64_t ver = g.hotkey_ver;
        char hk[64];
        snprintf(hk, sizeof(hk), "%s", g.hotkey);
        pthread_mutex_unlock(&g.mu);
        if (ver != seen_ver) {
            seen_ver = ver;
            xcb_keycode_t nkc = 0;
            uint16_t nmods = 0;
            bool ok = parse_hotkey(hk, &nkc, &nmods);
            if (grabbed_kc && nkc == grabbed_kc && nmods == grabbed_mods) {
                // unchanged
            } else {
                if (grabbed_kc) {
                    uint16_t extras[4] = { 0u, XCB_MOD_MASK_LOCK, XCB_MOD_MASK_2, XCB_MOD_MASK_LOCK | XCB_MOD_MASK_2 };
                    for (int i = 0; i < 4; i++) xcb_ungrab_key(c, grabbed_kc, root, (uint8_t)(grabbed_mods | extras[i]));
                }
                grabbed_kc = 0;
                if (ok) {
                    uint16_t extras[4] = { 0u, XCB_MOD_MASK_LOCK, XCB_MOD_MASK_2, XCB_MOD_MASK_LOCK | XCB_MOD_MASK_2 };
                    for (int i = 0; i < 4; i++) {
                        xcb_grab_key(c, 0, root, (uint8_t)(nmods | extras[i]), nkc, XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC);
                    }
                    grabbed_kc = nkc;
                    grabbed_mods = nmods;
                }
                xcb_flush(c);
            }
        }
        struct pollfd pfds[2];
        pfds[0].fd = xfd; pfds[0].events = POLLIN;
        pfds[1].fd = g.wake_pipe[0]; pfds[1].events = POLLIN;
        int pr = poll(pfds, 2, 120);
        if (pr > 0 && (pfds[1].revents & POLLIN)) {
            uint8_t buf[64];
            while (read(g.wake_pipe[0], buf, sizeof(buf)) > 0) {}
        }
        if (pr > 0 && (pfds[0].revents & POLLIN)) {
            xcb_generic_event_t *ev;
            while ((ev = xcb_poll_for_event(c)) != NULL) {
                uint8_t type = ev->response_type & 0x7fu;
                if (type == XCB_KEY_PRESS && grabbed_kc) {
                    xcb_key_press_event_t *k = (xcb_key_press_event_t *)ev;
                    uint16_t st = (uint16_t)(k->state & ~(uint16_t)(XCB_MOD_MASK_LOCK | XCB_MOD_MASK_2));
                    if (k->detail == grabbed_kc && st == grabbed_mods) {
                        int64_t now = mono_ms();
                        if (now - last_trigger >= 260) {
                            last_trigger = now;
                            uint64_t mode = 0;
                            pthread_mutex_lock(&g.mu);
                            mode = g.mode;
                            pthread_mutex_unlock(&g.mu);
                            request_capture_internal(mode);
                        }
                    }
                }
                free(ev);
            }
        }
    }
    if (grabbed_kc) {
        uint16_t extras[4] = { 0u, XCB_MOD_MASK_LOCK, XCB_MOD_MASK_2, XCB_MOD_MASK_LOCK | XCB_MOD_MASK_2 };
        for (int i = 0; i < 4; i++) xcb_ungrab_key(c, grabbed_kc, root, (uint8_t)(grabbed_mods | extras[i]));
        xcb_flush(c);
    }
    xcb_disconnect(c);
    return NULL;
}

// ---------------------------------------------------------------- tray (StatusNotifierItem + dbusmenu)

static uint8_t g_icon32[32u * 32u * 4u];
static uint8_t g_icon64[64u * 64u * 4u];

static void icon_to_network_bytes(const uint32_t *src, uint8_t *dst, int side) {
    size_t n = (size_t)side * (size_t)side;
    for (size_t i = 0; i < n; i++) {
        uint32_t p = src[i];
        dst[i * 4u + 0u] = (uint8_t)((p >> 24) & 0xffu);
        dst[i * 4u + 1u] = (uint8_t)((p >> 16) & 0xffu);
        dst[i * 4u + 2u] = (uint8_t)((p >> 8) & 0xffu);
        dst[i * 4u + 3u] = (uint8_t)(p & 0xffu);
    }
}

static void append_icon_pixmaps(DBusMessageIter *iter) {
    DBusMessageIter arr;
    dbus_message_iter_open_container(iter, DBUS_TYPE_ARRAY, "(iiay)", &arr);
    const struct { int side; const uint8_t *data; } icons[] = {
        { 64, g_icon64 }, { 32, g_icon32 },
    };
    for (size_t i = 0u; i < sizeof(icons) / sizeof(icons[0]); i++) {
        DBusMessageIter st;
        dbus_message_iter_open_container(&arr, DBUS_TYPE_STRUCT, NULL, &st);
        dbus_int32_t side = (dbus_int32_t)icons[i].side;
        dbus_message_iter_append_basic(&st, DBUS_TYPE_INT32, &side);
        dbus_message_iter_append_basic(&st, DBUS_TYPE_INT32, &side);
        DBusMessageIter bytes;
        dbus_message_iter_open_container(&st, DBUS_TYPE_ARRAY, "y", &bytes);
        const uint8_t *px = icons[i].data;
        int np = icons[i].side * icons[i].side * 4;
        for (int k = 0; k < np; k++) {
            dbus_message_iter_append_basic(&bytes, DBUS_TYPE_BYTE, &px[k]);
        }
        dbus_message_iter_close_container(&st, &bytes);
        dbus_message_iter_close_container(&arr, &st);
    }
    dbus_message_iter_close_container(iter, &arr);
}

static const char *const SNI_PROPERTIES[] = {
    "Category", "Id", "Title", "Status", "WindowId", "IconThemePath", "IconName",
    "IconPixmap", "OverlayIconName", "OverlayIconPixmap", "AttentionIconName",
    "AttentionIconPixmap", "AttentionMovieName", "ToolTip", "ItemIsMenu", "Menu",
};

static bool sniproperty_known(const char *name) {
    for (size_t i = 0u; i < sizeof(SNI_PROPERTIES) / sizeof(SNI_PROPERTIES[0]); i++) {
        if (strcmp(SNI_PROPERTIES[i], name) == 0) return true;
    }
    return false;
}

static void append_sni_string(DBusMessageIter *iter, const char *val) {
    DBusMessageIter v;
    dbus_message_iter_open_container(iter, DBUS_TYPE_VARIANT, "s", &v);
    dbus_message_iter_append_basic(&v, DBUS_TYPE_STRING, &val);
    dbus_message_iter_close_container(iter, &v);
}

static void append_sni_property(DBusMessageIter *iter, const char *name) {
    if (strcmp(name, "Category") == 0) { append_sni_string(iter, "ApplicationStatus"); return; }
    if (strcmp(name, "Id") == 0) { append_sni_string(iter, "bloodshot"); return; }
    if (strcmp(name, "Title") == 0) { append_sni_string(iter, "BloodShot"); return; }
    if (strcmp(name, "Status") == 0) { append_sni_string(iter, "Active"); return; }
    if (strcmp(name, "WindowId") == 0) {
        DBusMessageIter v; dbus_int32_t val = 0;
        dbus_message_iter_open_container(iter, DBUS_TYPE_VARIANT, "i", &v);
        dbus_message_iter_append_basic(&v, DBUS_TYPE_INT32, &val);
        dbus_message_iter_close_container(iter, &v);
        return;
    }
    if (strcmp(name, "IconThemePath") == 0) { append_sni_string(iter, ""); return; }
    if (strcmp(name, "IconName") == 0) { append_sni_string(iter, "bloodshot"); return; }
    if (strcmp(name, "IconPixmap") == 0) {
        DBusMessageIter v;
        dbus_message_iter_open_container(iter, DBUS_TYPE_VARIANT, "a(iiay)", &v);
        append_icon_pixmaps(&v);
        dbus_message_iter_close_container(iter, &v);
        return;
    }
    if (strcmp(name, "OverlayIconName") == 0 || strcmp(name, "AttentionIconName") == 0 || strcmp(name, "AttentionMovieName") == 0) {
        append_sni_string(iter, "");
        return;
    }
    if (strcmp(name, "OverlayIconPixmap") == 0 || strcmp(name, "AttentionIconPixmap") == 0) {
        DBusMessageIter v, arr;
        dbus_message_iter_open_container(iter, DBUS_TYPE_VARIANT, "a(iiay)", &v);
        dbus_message_iter_open_container(&v, DBUS_TYPE_ARRAY, "(iiay)", &arr);
        dbus_message_iter_close_container(&v, &arr);
        dbus_message_iter_close_container(iter, &v);
        return;
    }
    if (strcmp(name, "ToolTip") == 0) {
        pthread_mutex_lock(&g.mu);
        char desc[160];
        snprintf(desc, sizeof(desc), "Screenshot tool - hotkey %s", g.hotkey);
        pthread_mutex_unlock(&g.mu);
        DBusMessageIter v, st;
        dbus_message_iter_open_container(iter, DBUS_TYPE_VARIANT, "(sa(iiay)ss)", &v);
        dbus_message_iter_open_container(&v, DBUS_TYPE_STRUCT, NULL, &st);
        const char *empty = "";
        const char *title = "BloodShot";
        dbus_message_iter_append_basic(&st, DBUS_TYPE_STRING, &empty);
        append_icon_pixmaps(&st);
        dbus_message_iter_append_basic(&st, DBUS_TYPE_STRING, &title);
        const char *desc_ptr = desc;
        dbus_message_iter_append_basic(&st, DBUS_TYPE_STRING, &desc_ptr);
        dbus_message_iter_close_container(&v, &st);
        dbus_message_iter_close_container(iter, &v);
        return;
    }
    if (strcmp(name, "ItemIsMenu") == 0) {
        DBusMessageIter v; dbus_bool_t val = FALSE;
        dbus_message_iter_open_container(iter, DBUS_TYPE_VARIANT, "b", &v);
        dbus_message_iter_append_basic(&v, DBUS_TYPE_BOOLEAN, &val);
        dbus_message_iter_close_container(iter, &v);
        return;
    }
    if (strcmp(name, "Menu") == 0) {
        DBusMessageIter v; const char *val = SHOT_MENU_PATH;
        dbus_message_iter_open_container(iter, DBUS_TYPE_VARIANT, "o", &v);
        dbus_message_iter_append_basic(&v, DBUS_TYPE_OBJECT_PATH, &val);
        dbus_message_iter_close_container(iter, &v);
        return;
    }
}

static void send_reply(DBusConnection *conn, DBusMessage *reply) {
    if (!reply) return;
    dbus_connection_send(conn, reply, NULL);
    dbus_connection_flush(conn);
    dbus_message_unref(reply);
}

static void send_empty_reply(DBusConnection *conn, DBusMessage *msg) {
    send_reply(conn, dbus_message_new_method_return(msg));
}

static void handle_properties_get(DBusConnection *conn, DBusMessage *msg) {
    DBusMessageIter it;
    const char *iface = NULL, *prop = NULL;
    if (!dbus_message_iter_init(msg, &it) || dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_STRING) { send_empty_reply(conn, msg); return; }
    dbus_message_iter_get_basic(&it, &iface);
    if (!dbus_message_iter_next(&it) || dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_STRING) { send_empty_reply(conn, msg); return; }
    dbus_message_iter_get_basic(&it, &prop);
    if (!iface || !prop || (strcmp(iface, SHOT_SNI_IFACE) != 0 && strcmp(iface, SHOT_MENU_IFACE) != 0)) {
        send_reply(conn, dbus_message_new_error(msg, DBUS_ERROR_UNKNOWN_PROPERTY, "unknown property"));
        return;
    }
    DBusMessage *reply = dbus_message_new_method_return(msg);
    DBusMessageIter out, v;
    dbus_message_iter_init_append(reply, &out);
    if (strcmp(iface, SHOT_MENU_IFACE) == 0) {
        if (strcmp(prop, "Version") == 0) {
            dbus_message_iter_open_container(&out, DBUS_TYPE_VARIANT, "u", &v);
            dbus_uint32_t val = 3u;
            dbus_message_iter_append_basic(&v, DBUS_TYPE_UINT32, &val);
        } else if (strcmp(prop, "TextDirection") == 0) {
            dbus_message_iter_open_container(&out, DBUS_TYPE_VARIANT, "s", &v);
            const char *val = "ltr";
            dbus_message_iter_append_basic(&v, DBUS_TYPE_STRING, &val);
        } else if (strcmp(prop, "Status") == 0) {
            dbus_message_iter_open_container(&out, DBUS_TYPE_VARIANT, "s", &v);
            const char *val = "normal";
            dbus_message_iter_append_basic(&v, DBUS_TYPE_STRING, &val);
        } else if (strcmp(prop, "IconThemePath") == 0) {
            dbus_message_iter_open_container(&out, DBUS_TYPE_VARIANT, "as", &v);
            DBusMessageIter arr;
            dbus_message_iter_open_container(&v, DBUS_TYPE_ARRAY, "s", &arr);
            dbus_message_iter_close_container(&v, &arr);
        } else {
            send_reply(conn, dbus_message_new_error(msg, DBUS_ERROR_UNKNOWN_PROPERTY, "unknown property"));
            return;
        }
        dbus_message_iter_close_container(&out, &v);
        send_reply(conn, reply);
        return;
    }
    if (!sniproperty_known(prop)) {
        send_reply(conn, dbus_message_new_error(msg, DBUS_ERROR_UNKNOWN_PROPERTY, "unknown property"));
        return;
    }
    append_sni_property(&out, prop);
    send_reply(conn, reply);
}

static void handle_properties_get_all(DBusConnection *conn, DBusMessage *msg) {
    DBusMessageIter it;
    const char *iface = NULL;
    if (dbus_message_iter_init(msg, &it) && dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_STRING) dbus_message_iter_get_basic(&it, &iface);
    bool menu = iface && strcmp(iface, SHOT_MENU_IFACE) == 0;
    DBusMessage *reply = dbus_message_new_method_return(msg);
    DBusMessageIter out, dict;
    dbus_message_iter_init_append(reply, &out);
    dbus_message_iter_open_container(&out, DBUS_TYPE_ARRAY, "{sv}", &dict);
    if (menu) {
        DBusMessageIter entry, v, arr;
        dbus_message_iter_open_container(&dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry);
        const char *key = "Version"; dbus_uint32_t ver = 3u;
        dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
        dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "u", &v);
        dbus_message_iter_append_basic(&v, DBUS_TYPE_UINT32, &ver);
        dbus_message_iter_close_container(&entry, &v);
        dbus_message_iter_close_container(&dict, &entry);
        const char *keys[3] = { "TextDirection", "Status", "IconThemePath" };
        const char *vals[3] = { "ltr", "normal", "" };
        for (int i = 0; i < 3; i++) {
            dbus_message_iter_open_container(&dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry);
            dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &keys[i]);
            if (i < 2) {
                dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "s", &v);
                dbus_message_iter_append_basic(&v, DBUS_TYPE_STRING, &vals[i]);
            } else {
                dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "as", &v);
                dbus_message_iter_open_container(&v, DBUS_TYPE_ARRAY, "s", &arr);
                dbus_message_iter_close_container(&v, &arr);
            }
            dbus_message_iter_close_container(&entry, &v);
            dbus_message_iter_close_container(&dict, &entry);
        }
    } else {
        for (size_t i = 0u; i < sizeof(SNI_PROPERTIES) / sizeof(SNI_PROPERTIES[0]); i++) {
            DBusMessageIter entry;
            dbus_message_iter_open_container(&dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry);
            dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &SNI_PROPERTIES[i]);
            append_sni_property(&entry, SNI_PROPERTIES[i]);
            dbus_message_iter_close_container(&dict, &entry);
        }
    }
    dbus_message_iter_close_container(&out, &dict);
    send_reply(conn, reply);
}

// Menu IDs: 1 Take, 2 Full, 3 Repeat, 4 separator, 5 Open last, 6 Open folder, 7 Settings, 8 Quit.
static const struct { int id; const char *label; } MENU_ITEMS[] = {
    { 1, "Take screenshot" },
    { 2, "Capture full screen" },
    { 3, "Repeat last selection" },
    { 4, "" },
    { 5, "Open last screenshot" },
    { 6, "Open screenshots folder" },
    { 7, "Settings..." },
    { 8, "Quit BloodShot" },
};

static void append_menu_item_props(DBusMessageIter *props, int32_t id) {
    int32_t count = (int32_t)(sizeof(MENU_ITEMS) / sizeof(MENU_ITEMS[0]));
    const char *label = "";
    bool separator = id == 4;
    if (id >= 1 && id <= count) {
        label = MENU_ITEMS[id - 1].label;
        separator = id == 4;
    }
    if (!separator) {
        DBusMessageIter entry, v;
        const char *key = "label";
        dbus_message_iter_open_container(props, DBUS_TYPE_DICT_ENTRY, NULL, &entry);
        dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
        dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "s", &v);
        dbus_message_iter_append_basic(&v, DBUS_TYPE_STRING, &label);
        dbus_message_iter_close_container(&entry, &v);
        dbus_message_iter_close_container(props, &entry);
    } else {
        DBusMessageIter entry, v;
        const char *key = "type";
        const char *val = "separator";
        dbus_message_iter_open_container(props, DBUS_TYPE_DICT_ENTRY, NULL, &entry);
        dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
        dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "s", &v);
        dbus_message_iter_append_basic(&v, DBUS_TYPE_STRING, &val);
        dbus_message_iter_close_container(&entry, &v);
        dbus_message_iter_close_container(props, &entry);
    }
    const char *c_enabled = "enabled";
    dbus_bool_t yes = separator ? FALSE : TRUE;
    DBusMessageIter entry, v;
    dbus_message_iter_open_container(props, DBUS_TYPE_DICT_ENTRY, NULL, &entry);
    dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &c_enabled);
    dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "b", &v);
    dbus_message_iter_append_basic(&v, DBUS_TYPE_BOOLEAN, &yes);
    dbus_message_iter_close_container(&entry, &v);
    dbus_message_iter_close_container(props, &entry);
    const char *c_visible = "visible";
    yes = TRUE;
    dbus_message_iter_open_container(props, DBUS_TYPE_DICT_ENTRY, NULL, &entry);
    dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &c_visible);
    dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "b", &v);
    dbus_message_iter_append_basic(&v, DBUS_TYPE_BOOLEAN, &yes);
    dbus_message_iter_close_container(&entry, &v);
    dbus_message_iter_close_container(props, &entry);
    if (id == 0) {
        const char *display = "children-display";
        const char *submenu = "submenu";
        dbus_message_iter_open_container(props, DBUS_TYPE_DICT_ENTRY, NULL, &entry);
        dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &display);
        dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "s", &v);
        dbus_message_iter_append_basic(&v, DBUS_TYPE_STRING, &submenu);
        dbus_message_iter_close_container(&entry, &v);
        dbus_message_iter_close_container(props, &entry);
    }
}

static void fill_menu_item(DBusMessageIter *st, int32_t id, bool with_children) {
    DBusMessageIter props, children;
    dbus_message_iter_append_basic(st, DBUS_TYPE_INT32, &id);
    dbus_message_iter_open_container(st, DBUS_TYPE_ARRAY, "{sv}", &props);
    append_menu_item_props(&props, id);
    dbus_message_iter_close_container(st, &props);
    dbus_message_iter_open_container(st, DBUS_TYPE_ARRAY, "v", &children);
    if (with_children && id == 0) {
        int32_t count = (int32_t)(sizeof(MENU_ITEMS) / sizeof(MENU_ITEMS[0]));
        for (int32_t child = 1; child <= count; child++) {
            DBusMessageIter v, cst;
            dbus_message_iter_open_container(&children, DBUS_TYPE_VARIANT, "(ia{sv}av)", &v);
            dbus_message_iter_open_container(&v, DBUS_TYPE_STRUCT, NULL, &cst);
            fill_menu_item(&cst, child, false);
            dbus_message_iter_close_container(&v, &cst);
            dbus_message_iter_close_container(&children, &v);
        }
    }
    dbus_message_iter_close_container(st, &children);
}

static void handle_menu_layout(DBusConnection *conn, DBusMessage *msg) {
    DBusMessageIter it;
    int32_t parent = 0, depth = -1;
    if (dbus_message_iter_init(msg, &it) && dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_INT32) {
        dbus_message_iter_get_basic(&it, &parent);
        if (dbus_message_iter_next(&it) && dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_INT32) dbus_message_iter_get_basic(&it, &depth);
    }
    int32_t count = (int32_t)(sizeof(MENU_ITEMS) / sizeof(MENU_ITEMS[0]));
    if (parent != 0 && (parent < 1 || parent > count)) { send_empty_reply(conn, msg); return; }
    DBusMessage *reply = dbus_message_new_method_return(msg);
    DBusMessageIter out, root;
    dbus_message_iter_init_append(reply, &out);
    dbus_uint32_t revision = 1u;
    dbus_message_iter_append_basic(&out, DBUS_TYPE_UINT32, &revision);
    bool expanded = parent == 0 && depth != 0;
    // The standard DBusMenu GetLayout reply is (u(ia{sv}av)): one root tuple,
    // not an array of tuples. GNOME's AppIndicator extension requires this exact shape.
    dbus_message_iter_open_container(&out, DBUS_TYPE_STRUCT, NULL, &root);
    fill_menu_item(&root, parent, expanded);
    dbus_message_iter_close_container(&out, &root);
    send_reply(conn, reply);
}

static void handle_menu_group_properties(DBusConnection *conn, DBusMessage *msg) {
    DBusMessageIter it;
    DBusMessage *reply = dbus_message_new_method_return(msg);
    DBusMessageIter out, arr;
    dbus_message_iter_init_append(reply, &out);
    dbus_message_iter_open_container(&out, DBUS_TYPE_ARRAY, "(ia{sv})", &arr);
    int32_t count = (int32_t)(sizeof(MENU_ITEMS) / sizeof(MENU_ITEMS[0]));
    if (dbus_message_iter_init(msg, &it) && dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_ARRAY) {
        DBusMessageIter ids;
        dbus_message_iter_recurse(&it, &ids);
        while (dbus_message_iter_get_arg_type(&ids) == DBUS_TYPE_INT32) {
            int32_t id = 0;
            dbus_message_iter_get_basic(&ids, &id);
            if (id >= 0 && id <= count) {
                DBusMessageIter st, props;
                dbus_message_iter_open_container(&arr, DBUS_TYPE_STRUCT, NULL, &st);
                dbus_message_iter_append_basic(&st, DBUS_TYPE_INT32, &id);
                dbus_message_iter_open_container(&st, DBUS_TYPE_ARRAY, "{sv}", &props);
                append_menu_item_props(&props, id);
                dbus_message_iter_close_container(&st, &props);
                dbus_message_iter_close_container(&arr, &st);
            }
            dbus_message_iter_next(&ids);
        }
    }
    dbus_message_iter_close_container(&out, &arr);
    send_reply(conn, reply);
}

static void handle_menu_get_property(DBusConnection *conn, DBusMessage *msg) {
    DBusMessageIter it;
    int32_t id = 0;
    const char *prop = "";
    if (dbus_message_iter_init(msg, &it)) {
        dbus_message_iter_get_basic(&it, &id);
        if (dbus_message_iter_next(&it) && dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_STRING) dbus_message_iter_get_basic(&it, &prop);
    }
    DBusMessage *reply = dbus_message_new_method_return(msg);
    DBusMessageIter out, v;
    dbus_message_iter_init_append(reply, &out);
    int32_t count = (int32_t)(sizeof(MENU_ITEMS) / sizeof(MENU_ITEMS[0]));
    if (strcmp(prop, "label") == 0 && id >= 1 && id <= count && id != 4) {
        const char *text = MENU_ITEMS[id - 1].label;
        dbus_message_iter_open_container(&out, DBUS_TYPE_VARIANT, "s", &v);
        dbus_message_iter_append_basic(&v, DBUS_TYPE_STRING, &text);
    } else if (strcmp(prop, "enabled") == 0 || strcmp(prop, "visible") == 0) {
        dbus_bool_t yes = strcmp(prop, "enabled") == 0 && id == 4 ? FALSE : TRUE;
        dbus_message_iter_open_container(&out, DBUS_TYPE_VARIANT, "b", &v);
        dbus_message_iter_append_basic(&v, DBUS_TYPE_BOOLEAN, &yes);
    } else {
        dbus_message_iter_open_container(&out, DBUS_TYPE_VARIANT, "s", &v);
        const char *empty = "";
        dbus_message_iter_append_basic(&v, DBUS_TYPE_STRING, &empty);
    }
    dbus_message_iter_close_container(&out, &v);
    send_reply(conn, reply);
}

static void open_path_detached(const char *path) {
    if (!path || !path[0]) return;
    pid_t pid = fork();
    if (pid < 0) return;
    if (pid == 0) {
        setsid();
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, 0); dup2(devnull, 1); dup2(devnull, 2);
            if (devnull > 2) close(devnull);
        }
        execlp("xdg-open", "xdg-open", path, (char *)NULL);
        execlp("gio", "gio", "open", path, (char *)NULL);
        _exit(127);
    }
}

static void handle_menu_event(DBusConnection *conn, DBusMessage *msg) {
    DBusMessageIter it;
    int32_t id = 0;
    const char *event = "";
    if (dbus_message_iter_init(msg, &it)) {
        dbus_message_iter_get_basic(&it, &id);
        if (dbus_message_iter_next(&it) && dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_STRING) dbus_message_iter_get_basic(&it, &event);
    }
    if (strcmp(event, "clicked") == 0) {
        if (id == 1) {
            uint64_t mode = 0;
            pthread_mutex_lock(&g.mu); mode = g.mode; pthread_mutex_unlock(&g.mu);
            request_capture_internal(mode);
        } else if (id == 2) {
            request_capture_internal(SHOT_MODE_FULL);
        } else if (id == 3) {
            request_capture_internal(SHOT_MODE_REPEAT);
        } else if (id == 5) {
            push_ui_event((int)SHOT_EV_SHOW_LAST);
        } else if (id == 6) {
            char dir[512];
            pthread_mutex_lock(&g.mu); snprintf(dir, sizeof(dir), "%s", g.save_dir); pthread_mutex_unlock(&g.mu);
            if (dir[0]) {
                ensure_dir_recursive(dir);
                open_path_detached(dir);
            }
        } else if (id == 7) {
            push_ui_event((int)SHOT_EV_SHOW_SETTINGS);
        } else if (id == 8) {
            pthread_mutex_lock(&g.mu);
            g.quit_requested = true;
            pthread_mutex_unlock(&g.mu);
            if (g.host != 0u) blood_ui_post_event(g.host, SHOT_UI_QUIT, SHOT_UI_QUIT_APP, 0, 0);
        }
    }
    send_empty_reply(conn, msg);
}

static const char *INTROSPECT_SNI =
    "<node>"
    "<interface name='org.kde.StatusNotifierItem'>"
    "<method name='Activate'><arg direction='in' type='i' name='x'/><arg direction='in' type='i' name='y'/></method>"
    "<method name='SecondaryActivate'><arg direction='in' type='i' name='x'/><arg direction='in' type='i' name='y'/></method>"
    "<method name='ContextMenu'><arg direction='in' type='i' name='x'/><arg direction='in' type='i' name='y'/></method>"
    "<method name='Scroll'><arg direction='in' type='i' name='delta'/><arg direction='in' type='s' name='orientation'/></method>"
    "<property name='Category' type='s' access='read'/>"
    "<property name='Id' type='s' access='read'/>"
    "<property name='Title' type='s' access='read'/>"
    "<property name='Status' type='s' access='read'/>"
    "<property name='WindowId' type='i' access='read'/>"
    "<property name='IconThemePath' type='s' access='read'/>"
    "<property name='IconName' type='s' access='read'/>"
    "<property name='IconPixmap' type='a(iiay)' access='read'/>"
    "<property name='OverlayIconName' type='s' access='read'/>"
    "<property name='OverlayIconPixmap' type='a(iiay)' access='read'/>"
    "<property name='AttentionIconName' type='s' access='read'/>"
    "<property name='AttentionIconPixmap' type='a(iiay)' access='read'/>"
    "<property name='AttentionMovieName' type='s' access='read'/>"
    "<property name='ToolTip' type='(sa(iiay)ss)' access='read'/>"
    "<property name='ItemIsMenu' type='b' access='read'/>"
    "<property name='Menu' type='o' access='read'/>"
    "<signal name='NewIcon'/><signal name='NewStatus'><arg type='s'/></signal><signal name='NewToolTip'/>"
    "</interface>"
    "<interface name='org.freedesktop.DBus.Introspectable'><method name='Introspect'><arg direction='out' type='s'/></method></interface>"
    "<interface name='org.freedesktop.DBus.Properties'>"
    "<method name='Get'><arg direction='in' type='s'/><arg direction='in' type='s'/><arg direction='out' type='v'/></method>"
    "<method name='GetAll'><arg direction='in' type='s'/><arg direction='out' type='a{sv}'/></method>"
    "</interface>"
    "</node>";

static const char *INTROSPECT_MENU =
    "<node>"
    "<interface name='com.canonical.dbusmenu'>"
    "<method name='GetLayout'><arg direction='in' type='i' name='parentId'/><arg direction='in' type='i' name='recursionDepth'/><arg direction='in' type='as' name='propertyNames'/><arg direction='out' type='u' name='revision'/><arg direction='out' type='(ia{sv}av)' name='layout'/></method>"
    "<method name='GetGroupProperties'><arg direction='in' type='ai' name='ids'/><arg direction='in' type='as' name='propertyNames'/><arg direction='out' type='a(ia{sv})' name='properties'/></method>"
    "<method name='GetProperty'><arg direction='in' type='i' name='id'/><arg direction='in' type='s' name='name'/><arg direction='out' type='v' name='value'/></method>"
    "<method name='Event'><arg direction='in' type='i' name='id'/><arg direction='in' type='s' name='eventId'/><arg direction='in' type='v' name='data'/><arg direction='in' type='u' name='timestamp'/></method>"
    "<method name='AboutToShow'><arg direction='in' type='i' name='id'/><arg direction='out' type='b' name='needUpdate'/></method>"
    "<method name='AboutToShowGroup'><arg direction='in' type='ai' name='ids'/><arg direction='out' type='ai' name='updatesNeeded'/><arg direction='out' type='ai' name='idErrors'/></method>"
    "<signal name='LayoutUpdated'><arg type='u' name='revision'/><arg type='i' name='parent'/></signal>"
    "</interface>"
    "<interface name='org.freedesktop.DBus.Introspectable'><method name='Introspect'><arg direction='out' type='s'/></method></interface>"
    "<interface name='org.freedesktop.DBus.Properties'>"
    "<method name='Get'><arg direction='in' type='s'/><arg direction='in' type='s'/><arg direction='out' type='v'/></method>"
    "<method name='GetAll'><arg direction='in' type='s'/><arg direction='out' type='a{sv}'/></method>"
    "</interface>"
    "</node>";

static const char *INTROSPECT_ROOT = "<node><node name='StatusNotifierItem'/><node name='MenuBar'/></node>";

static void handle_dbus_message(DBusConnection *conn, DBusMessage *msg) {
    if (dbus_message_get_type(msg) != DBUS_MESSAGE_TYPE_METHOD_CALL) return;
    const char *path = dbus_message_get_path(msg);
    const char *iface = dbus_message_get_interface(msg);
    const char *member = dbus_message_get_member(msg);
    if (!path || !member) return;
    if (!iface) iface = "";
    if (strcmp(path, SHOT_SNI_PATH) == 0) {
        if (strcmp(iface, "org.freedesktop.DBus.Properties") == 0) {
            if (strcmp(member, "Get") == 0) handle_properties_get(conn, msg);
            else if (strcmp(member, "GetAll") == 0) handle_properties_get_all(conn, msg);
            else send_reply(conn, dbus_message_new_error(msg, DBUS_ERROR_UNKNOWN_METHOD, "unknown method"));
            return;
        }
        if (strcmp(iface, "org.freedesktop.DBus.Introspectable") == 0 && strcmp(member, "Introspect") == 0) {
            DBusMessage *reply = dbus_message_new_method_return(msg);
            const char *xml = INTROSPECT_SNI;
            dbus_message_append_args(reply, DBUS_TYPE_STRING, &xml, DBUS_TYPE_INVALID);
            send_reply(conn, reply);
            return;
        }
        if (strcmp(iface, SHOT_SNI_IFACE) == 0) {
            if (strcmp(member, "Activate") == 0) {
                push_ui_event((int)SHOT_EV_SHOW_VIEWER);
                send_empty_reply(conn, msg);
                return;
            }
            if (strcmp(member, "SecondaryActivate") == 0) {
                request_capture_internal(SHOT_MODE_REGION);
                send_empty_reply(conn, msg);
                return;
            }
            if (strcmp(member, "ContextMenu") == 0 || strcmp(member, "Scroll") == 0) {
                send_empty_reply(conn, msg);
                return;
            }
        }
        if (strcmp(iface, "org.freedesktop.DBus.Peer") == 0 && strcmp(member, "Ping") == 0) {
            send_empty_reply(conn, msg);
            return;
        }
    }
    if (strcmp(path, SHOT_MENU_PATH) == 0) {
        if (strcmp(iface, "org.freedesktop.DBus.Properties") == 0) {
            if (strcmp(member, "Get") == 0) handle_properties_get(conn, msg);
            else if (strcmp(member, "GetAll") == 0) handle_properties_get_all(conn, msg);
            else send_reply(conn, dbus_message_new_error(msg, DBUS_ERROR_UNKNOWN_METHOD, "unknown method"));
            return;
        }
        if (strcmp(iface, "org.freedesktop.DBus.Introspectable") == 0 && strcmp(member, "Introspect") == 0) {
            DBusMessage *reply = dbus_message_new_method_return(msg);
            const char *xml = INTROSPECT_MENU;
            dbus_message_append_args(reply, DBUS_TYPE_STRING, &xml, DBUS_TYPE_INVALID);
            send_reply(conn, reply);
            return;
        }
        if (strcmp(iface, SHOT_MENU_IFACE) == 0) {
            if (strcmp(member, "GetLayout") == 0) { handle_menu_layout(conn, msg); return; }
            if (strcmp(member, "GetGroupProperties") == 0) { handle_menu_group_properties(conn, msg); return; }
            if (strcmp(member, "GetProperty") == 0) { handle_menu_get_property(conn, msg); return; }
            if (strcmp(member, "Event") == 0) { handle_menu_event(conn, msg); return; }
            if (strcmp(member, "AboutToShow") == 0) {
                DBusMessage *reply = dbus_message_new_method_return(msg);
                dbus_bool_t no = FALSE;
                dbus_message_append_args(reply, DBUS_TYPE_BOOLEAN, &no, DBUS_TYPE_INVALID);
                send_reply(conn, reply);
                return;
            }
            if (strcmp(member, "AboutToShowGroup") == 0) {
                DBusMessage *reply = dbus_message_new_method_return(msg);
                DBusMessageIter out, a1, a2;
                dbus_message_iter_init_append(reply, &out);
                dbus_message_iter_open_container(&out, DBUS_TYPE_ARRAY, "i", &a1);
                dbus_message_iter_close_container(&out, &a1);
                dbus_message_iter_open_container(&out, DBUS_TYPE_ARRAY, "i", &a2);
                dbus_message_iter_close_container(&out, &a2);
                send_reply(conn, reply);
                return;
            }
        }
    }
    if (strcmp(path, "/") == 0 && strcmp(iface, "org.freedesktop.DBus.Introspectable") == 0 && strcmp(member, "Introspect") == 0) {
        DBusMessage *reply = dbus_message_new_method_return(msg);
        const char *xml = INTROSPECT_ROOT;
        dbus_message_append_args(reply, DBUS_TYPE_STRING, &xml, DBUS_TYPE_INVALID);
        send_reply(conn, reply);
        return;
    }
    send_reply(conn, dbus_message_new_error(msg, DBUS_ERROR_UNKNOWN_METHOD, "unknown method"));
}

static void emit_new_icon(DBusConnection *conn) {
    DBusMessage *sig = dbus_message_new_signal(SHOT_SNI_PATH, SHOT_SNI_IFACE, "NewIcon");
    if (sig) { dbus_connection_send(conn, sig, NULL); dbus_message_unref(sig); }
    sig = dbus_message_new_signal(SHOT_SNI_PATH, SHOT_SNI_IFACE, "NewStatus");
    if (sig) {
        const char *active = "Active";
        dbus_message_append_args(sig, DBUS_TYPE_STRING, &active, DBUS_TYPE_INVALID);
        dbus_connection_send(conn, sig, NULL);
        dbus_message_unref(sig);
    }
    sig = dbus_message_new_signal(SHOT_SNI_PATH, SHOT_SNI_IFACE, "NewToolTip");
    if (sig) { dbus_connection_send(conn, sig, NULL); dbus_message_unref(sig); }
    dbus_connection_flush(conn);
}

static bool register_with_watcher(DBusConnection *conn, const char *service) {
    DBusMessage *msg = dbus_message_new_method_call(
        SHOT_SNI_WATCHER, "/StatusNotifierWatcher", SHOT_SNI_WATCHER, "RegisterStatusNotifierItem");
    if (!msg) return false;
    if (!dbus_message_append_args(msg, DBUS_TYPE_STRING, &service, DBUS_TYPE_INVALID)) {
        dbus_message_unref(msg);
        return false;
    }
    DBusError err;
    dbus_error_init(&err);
    DBusMessage *reply = dbus_connection_send_with_reply_and_block(conn, msg, 1500, &err);
    bool ok = reply != NULL && !dbus_error_is_set(&err);
    if (reply) dbus_message_unref(reply);
    if (dbus_error_is_set(&err)) dbus_error_free(&err);
    dbus_message_unref(msg);
    return ok;
}

static void *tray_thread_main(void *arg) {
    (void)arg;
    DBusError err;
    dbus_error_init(&err);
    DBusConnection *conn = dbus_bus_get_private(DBUS_BUS_SESSION, &err);
    if (!conn) {
        if (dbus_error_is_set(&err)) dbus_error_free(&err);
        return NULL;
    }
    dbus_connection_set_exit_on_disconnect(conn, FALSE);
    char service[128];
    snprintf(service, sizeof(service), "org.kde.StatusNotifierItem-%ld-1", (long)getpid());
    int owned = dbus_bus_request_name(conn, service, DBUS_NAME_FLAG_REPLACE_EXISTING, &err);
    if (dbus_error_is_set(&err)) dbus_error_free(&err);
    if (owned != DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER) {
        dbus_connection_close(conn);
        dbus_connection_unref(conn);
        return NULL;
    }
    bool registered = false;
    time_t last_try = 0;
    while (!is_shutdown()) {
        if (!dbus_connection_read_write(conn, 100)) break;
        DBusMessage *msg;
        while ((msg = dbus_connection_pop_message(conn)) != NULL) {
            handle_dbus_message(conn, msg);
            dbus_message_unref(msg);
        }
        if (!registered) {
            time_t now = time(NULL);
            if (now != last_try) {
                last_try = now;
                if (register_with_watcher(conn, service)) {
                    registered = true;
                    emit_new_icon(conn);
                }
            }
        }
    }
    dbus_connection_close(conn);
    dbus_connection_unref(conn);
    return NULL;
}

// ---------------------------------------------------------------- markup flattening (Cairo)

static void cairo_apply_color(cairo_t *cr, int r, int g, int b, int a) {
    cairo_set_source_rgba(cr, r / 255.0, g / 255.0, b / 255.0, a / 255.0);
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static char *take_field(char **pp) {
    char *s = *pp;
    if (!s) return NULL;
    char *bar = strchr(s, '|');
    if (bar) { *bar = '\0'; *pp = bar + 1; } else { *pp = NULL; }
    return s;
}

static bool load_app_font(const char *font_path) {
    static char loaded[2][1024] = {{0}};
    if (!font_path || !font_path[0]) return false;
    for (int i = 0; i < 2; i++) {
        if (strcmp(loaded[i], font_path) == 0) return true;
    }
    FcInit();
    if (!FcConfigAppFontAddFile(NULL, (const FcChar8 *)font_path)) return false;
    for (int i = 0; i < 2; i++) {
        if (!loaded[i][0]) {
            snprintf(loaded[i], sizeof(loaded[i]), "%s", font_path);
            break;
        }
    }
    return true;
}

static void pixelate_rect(uint8_t *dst, int stride, int w, int h, double x1, double y1, double x2, double y2, int block) {
    if (block < 1) block = 1;
    if (block > 512) block = 512;
    double lx = x1 < x2 ? x1 : x2;
    double rx = x1 < x2 ? x2 : x1;
    double ty = y1 < y2 ? y1 : y2;
    double by = y1 < y2 ? y2 : y1;
    int rx0 = (int)floor(lx), ry0 = (int)floor(ty);
    int rx1 = (int)ceil(rx), ry1 = (int)ceil(by);
    if (rx0 < 0) rx0 = 0;
    if (ry0 < 0) ry0 = 0;
    if (rx1 > w) rx1 = w;
    if (ry1 > h) ry1 = h;
    if (rx1 <= rx0 || ry1 <= ry0) return;
    for (int cy = ry0; cy < ry1; cy += block) {
        int cy1 = cy + block;
        if (cy1 > ry1) cy1 = ry1;
        for (int cx = rx0; cx < rx1; cx += block) {
            int cx1 = cx + block;
            if (cx1 > rx1) cx1 = rx1;
            uint64_t sb = 0u, sg = 0u, sr = 0u, sa = 0u, n = 0u;
            for (int yy = cy; yy < cy1; yy++) {
                const uint8_t *row = dst + (size_t)yy * (size_t)stride;
                for (int xx = cx; xx < cx1; xx++) {
                    const uint8_t *p = row + (size_t)xx * 4u;
                    sb += p[0];
                    sg += p[1];
                    sr += p[2];
                    sa += p[3];
                    n++;
                }
            }
            if (n == 0u) continue;
            uint8_t ab = (uint8_t)((sb + n / 2u) / n);
            uint8_t ag = (uint8_t)((sg + n / 2u) / n);
            uint8_t ar = (uint8_t)((sr + n / 2u) / n);
            uint8_t aa = (uint8_t)((sa + n / 2u) / n);
            for (int yy = cy; yy < cy1; yy++) {
                uint8_t *row = dst + (size_t)yy * (size_t)stride;
                for (int xx = cx; xx < cx1; xx++) {
                    uint8_t *p = row + (size_t)xx * 4u;
                    p[0] = ab;
                    p[1] = ag;
                    p[2] = ar;
                    p[3] = aa;
                }
            }
        }
    }
}

static bool render_markup_internal(const char *base_path, const char *out_path, const char *script_path, const char *font_path, const char *openmono_font_path) {
    int w = 0, h = 0;
    uint8_t *base = read_raw_rgba(base_path, &w, &h);
    if (!base) return false;
    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) { free(base); cairo_surface_destroy(surf); return false; }
    int stride = cairo_image_surface_get_stride(surf);
    uint8_t *dst = cairo_image_surface_get_data(surf);
    for (int y = 0; y < h; y++) {
        const uint8_t *s = base + (size_t)y * (size_t)w * 4u;
        uint8_t *d = dst + (size_t)y * (size_t)stride;
        for (int x = 0; x < w; x++) {
            uint32_t a = s[x * 4 + 3];
            uint32_t r = s[x * 4 + 0], gg = s[x * 4 + 1], b = s[x * 4 + 2];
            d[x * 4 + 0] = (uint8_t)((b * a + 127u) / 255u);
            d[x * 4 + 1] = (uint8_t)((gg * a + 127u) / 255u);
            d[x * 4 + 2] = (uint8_t)((r * a + 127u) / 255u);
            d[x * 4 + 3] = (uint8_t)a;
        }
    }
    cairo_surface_mark_dirty(surf);

    FILE *f = fopen(script_path, "rb");
    char *script = NULL;
    size_t script_len = 0;
    if (f) {
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (sz > 0) {
            script = (char *)malloc((size_t)sz + 1u);
            if (script) {
                script_len = fread(script, 1u, (size_t)sz, f);
                script[script_len] = '\0';
            }
        }
        fclose(f);
    }
    if (!script) script = strdup("");
    if (!script) { free(base); cairo_surface_destroy(surf); return false; }
    if (font_path && font_path[0]) load_app_font(font_path);
    if (openmono_font_path && openmono_font_path[0]) load_app_font(openmono_font_path);

    cairo_t *cr = cairo_create(surf);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);

    char *p = script;
    while (p && *p) {
        char *eol = strchr(p, '\n');
        if (eol) *eol = '\0';
        char *line = strdup(p);
        if (!line) break;
        p = eol ? eol + 1 : NULL;
        if (line[0] == '\0') { free(line); continue; }
        char *cur = line;
        char *tag = take_field(&cur);
        if (!tag) { free(line); continue; }
        if (strcmp(tag, "STROKE") == 0) {
            char *fr = take_field(&cur), *fg = take_field(&cur), *fb = take_field(&cur), *fa = take_field(&cur);
            char *fw = take_field(&cur), *fk = take_field(&cur);
            if (!fw || !fk) { free(line); continue; }
            int r = fr ? atoi(fr) : 255, gg = fg ? atoi(fg) : 255, b = fb ? atoi(fb) : 255, a = fa ? atoi(fa) : 255;
            double width = atof(fw);
            int kind = atoi(fk);
            if (width < 0.5) width = 0.5;
            cairo_apply_color(cr, r, gg, b, a);
            cairo_set_line_width(cr, width);
            cairo_set_line_cap(cr, kind == 0 || kind == 5 ? CAIRO_LINE_CAP_ROUND : CAIRO_LINE_CAP_ROUND);
            if (kind == 0 || kind == 5) { // freehand polyline / highlighter
                char *fx = take_field(&cur);
                bool first = true;
                while (fx) {
                    char *fy = take_field(&cur);
                    if (!fy) break;
                    double x = atof(fx), y = atof(fy);
                    if (first) { cairo_move_to(cr, x, y); first = false; }
                    else cairo_line_to(cr, x, y);
                    fx = take_field(&cur);
                }
                if (!first) cairo_stroke(cr);
            } else {
                char *fx1 = take_field(&cur), *fy1 = take_field(&cur), *fx2 = take_field(&cur), *fy2 = take_field(&cur);
                if (fx1 && fy1 && fx2 && fy2) {
                    double x1 = atof(fx1), y1 = atof(fy1), x2 = atof(fx2), y2 = atof(fy2);
                    if (kind == 1) { // line
                        cairo_move_to(cr, x1, y1);
                        cairo_line_to(cr, x2, y2);
                        cairo_stroke(cr);
                    } else if (kind == 2) { // arrow
                        double dx = x2 - x1, dy = y2 - y1;
                        double len = hypot(dx, dy);
                        if (len > 1.0) {
                            double ux = dx / len, uy = dy / len;
                            double head = width * 4.2 + 6.0;
                            if (head > len * 0.55) head = len * 0.55;
                            if (head < 6.0) head = 6.0;
                            if (head > len) head = len;
                            double half = head * 0.52;
                            double bx = x2 - ux * head, by = y2 - uy * head;
                            cairo_move_to(cr, x1, y1);
                            cairo_line_to(cr, bx, by);
                            cairo_stroke(cr);
                            double px = -uy * half, py = ux * half;
                            cairo_move_to(cr, x2, y2);
                            cairo_line_to(cr, bx + px, by + py);
                            cairo_line_to(cr, bx - px, by - py);
                            cairo_close_path(cr);
                            cairo_fill(cr);
                        } else {
                            cairo_move_to(cr, x1, y1);
                            cairo_line_to(cr, x2, y2);
                            cairo_stroke(cr);
                        }
                    } else if (kind == 3) { // rectangle
                        double rx = x1 < x2 ? x1 : x2, ry = y1 < y2 ? y1 : y2;
                        double rw = fabs(x2 - x1), rh = fabs(y2 - y1);
                        cairo_rectangle(cr, rx, ry, rw, rh);
                        cairo_stroke(cr);
                    } else if (kind == 4) { // ellipse
                        double cx = (x1 + x2) * 0.5, cy = (y1 + y2) * 0.5;
                        double rx = fabs(x2 - x1) * 0.5, ry = fabs(y2 - y1) * 0.5;
                        if (rx > 0.01 && ry > 0.01) {
                            cairo_save(cr);
                            cairo_translate(cr, cx, cy);
                            cairo_scale(cr, rx, ry);
                            cairo_arc(cr, 0.0, 0.0, 1.0, 0.0, 6.283185307179586);
                            cairo_restore(cr);
                            cairo_stroke(cr);
                        }
                    }
                }
            }
        } else if (strcmp(tag, "TEXT") == 0) {
            char *fx = take_field(&cur), *fy = take_field(&cur), *fs = take_field(&cur);
            char *fr = take_field(&cur), *fg = take_field(&cur), *fb = take_field(&cur), *fa = take_field(&cur);
            char *ffont = take_field(&cur), *fhex = take_field(&cur);
            if (fx && fy && fs && fhex) {
                double x = atof(fx), y = atof(fy), size = atof(fs);
                int r = fr ? atoi(fr) : 255, gg = fg ? atoi(fg) : 255, b = fb ? atoi(fb) : 255, a = fa ? atoi(fa) : 255;
                int fk = ffont ? atoi(ffont) : 0;
                const char *family = "Blood Mono";
                if (fk == 1) family = "sans-serif";
                else if (fk == 2) family = "monospace";
                else if (fk == 3) family = "OpenMono";
                size_t hexlen = strlen(fhex);
                if (hexlen % 2u != 0u) hexlen--;
                char *text = (char *)malloc(hexlen / 2u + 1u);
                if (text) {
                    size_t outn = 0;
                    for (size_t i = 0; i + 1u < hexlen; i += 2u) {
                        int hi = hex_val(fhex[i]), lo = hex_val(fhex[i + 1u]);
                        if (hi < 0 || lo < 0) continue;
                        text[outn++] = (char)((hi << 4) | lo);
                    }
                    text[outn] = '\0';
                    if (size < 1.0) size = 1.0;
                    cairo_select_font_face(cr, family, CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
                    cairo_set_font_size(cr, size);
                    cairo_font_extents_t fe;
                    cairo_font_extents(cr, &fe);
                    cairo_apply_color(cr, r, gg, b, a);
                    double line_h = size * 1.25;
                    double baseline = y + fe.ascent;
                    char *line_text = text;
                    while (line_text) {
                        char *nl = strchr(line_text, '\n');
                        if (nl) *nl = '\0';
                        cairo_move_to(cr, x, baseline);
                        cairo_show_text(cr, line_text);
                        if (nl) { baseline += line_h; line_text = nl + 1; } else line_text = NULL;
                    }
                    free(text);
                }
            }
        } else if (strcmp(tag, "REDACT") == 0) {
            char *fx1 = take_field(&cur), *fy1 = take_field(&cur), *fx2 = take_field(&cur), *fy2 = take_field(&cur), *fblock = take_field(&cur);
            if (fx1 && fy1 && fx2 && fy2) {
                int block = fblock ? atoi(fblock) : 12;
                cairo_surface_flush(surf);
                pixelate_rect(dst, stride, w, h, atof(fx1), atof(fy1), atof(fx2), atof(fy2), block);
                cairo_surface_mark_dirty(surf);
            }
        }
        free(line);
    }

    cairo_destroy(cr);
    cairo_surface_flush(surf);

    uint8_t *out = (uint8_t *)malloc((size_t)w * (size_t)h * 4u);
    bool ok = out != NULL;
    if (out) {
        for (int y = 0; y < h; y++) {
            const uint8_t *s = dst + (size_t)y * (size_t)stride;
            uint8_t *d = out + (size_t)y * (size_t)w * 4u;
            for (int x = 0; x < w; x++) {
                uint32_t a = s[x * 4 + 3];
                uint32_t b = s[x * 4 + 0], gg = s[x * 4 + 1], r = s[x * 4 + 2];
                if (a == 0u) {
                    d[x * 4 + 0] = 0; d[x * 4 + 1] = 0; d[x * 4 + 2] = 0; d[x * 4 + 3] = 0;
                } else {
                    d[x * 4 + 0] = (uint8_t)((r * 255u + a / 2u) / a > 255u ? 255u : (r * 255u + a / 2u) / a);
                    d[x * 4 + 1] = (uint8_t)((gg * 255u + a / 2u) / a > 255u ? 255u : (gg * 255u + a / 2u) / a);
                    d[x * 4 + 2] = (uint8_t)((b * 255u + a / 2u) / a > 255u ? 255u : (b * 255u + a / 2u) / a);
                    d[x * 4 + 3] = (uint8_t)a;
                }
            }
        }
        ok = write_raw_rgba(out_path, out, w, h);
        free(out);
    }
    free(script);
    free(base);
    cairo_surface_destroy(surf);
    return ok;
}

// ---------------------------------------------------------------- window show/hide + activation

static xcb_atom_t intern_atom_c(xcb_connection_t *c, const char *name) {
    xcb_intern_atom_reply_t *reply = xcb_intern_atom_reply(c, xcb_intern_atom(c, 0u, (uint16_t)strlen(name), name), NULL);
    xcb_atom_t atom = reply ? reply->atom : XCB_ATOM_NONE;
    free(reply);
    return atom;
}

static bool window_has_pid_c(xcb_connection_t *c, xcb_window_t win, xcb_atom_t pid_atom) {
    xcb_get_property_reply_t *reply = xcb_get_property_reply(c, xcb_get_property(c, 0u, win, pid_atom, XCB_ATOM_CARDINAL, 0u, 1u), NULL);
    bool match = false;
    if (reply && reply->type == XCB_ATOM_CARDINAL && reply->format == 32 && reply->value_len >= 1u) {
        uint32_t pid = *(const uint32_t *)xcb_get_property_value(reply);
        match = pid == (uint32_t)getpid();
    }
    free(reply);
    return match;
}

static xcb_window_t find_own_window_rec(xcb_connection_t *c, xcb_window_t win, xcb_atom_t pid_atom, int depth) {
    if (window_has_pid_c(c, win, pid_atom)) return win;
    if (depth <= 0) return XCB_WINDOW_NONE;
    xcb_query_tree_reply_t *tree = xcb_query_tree_reply(c, xcb_query_tree(c, win), NULL);
    if (!tree) return XCB_WINDOW_NONE;
    xcb_window_t found = XCB_WINDOW_NONE;
    int n = xcb_query_tree_children_length(tree);
    xcb_window_t *children = xcb_query_tree_children(tree);
    for (int i = 0; i < n && found == XCB_WINDOW_NONE; i++) found = find_own_window_rec(c, children[i], pid_atom, depth - 1);
    free(tree);
    return found;
}

static bool own_window_viewable(void) {
    const char *disp = getenv("DISPLAY");
    if (!disp || !disp[0]) return false;
    xcb_connection_t *c = xcb_connect(disp, NULL);
    if (!c || xcb_connection_has_error(c)) { if (c) xcb_disconnect(c); return false; }
    xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(c));
    xcb_screen_t *screen = it.data;
    xcb_atom_t pid_atom = intern_atom_c(c, "_NET_WM_PID");
    bool viewable = false;
    if (screen && pid_atom != XCB_ATOM_NONE) {
        xcb_window_t win = find_own_window_rec(c, screen->root, pid_atom, 3);
        if (win != XCB_WINDOW_NONE) {
            xcb_get_window_attributes_reply_t *attr = xcb_get_window_attributes_reply(c, xcb_get_window_attributes(c, win), NULL);
            if (attr) viewable = attr->map_state == XCB_MAP_STATE_VIEWABLE;
            free(attr);
        }
    }
    xcb_disconnect(c);
    return viewable;
}

static void activate_own_window(void) {
    const char *disp = getenv("DISPLAY");
    if (!disp || !disp[0]) return;
    xcb_connection_t *c = xcb_connect(disp, NULL);
    if (!c || xcb_connection_has_error(c)) { if (c) xcb_disconnect(c); return; }
    xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(c));
    xcb_screen_t *screen = it.data;
    xcb_atom_t pid_atom = intern_atom_c(c, "_NET_WM_PID");
    xcb_window_t win = XCB_WINDOW_NONE;
    if (screen && pid_atom != XCB_ATOM_NONE) win = find_own_window_rec(c, screen->root, pid_atom, 3);
    if (win != XCB_WINDOW_NONE && screen) {
        xcb_atom_t active_atom = intern_atom_c(c, "_NET_ACTIVE_WINDOW");
        if (active_atom != XCB_ATOM_NONE) {
            xcb_client_message_event_t ev;
            memset(&ev, 0, sizeof(ev));
            ev.response_type = XCB_CLIENT_MESSAGE;
            ev.format = 32u;
            ev.window = win;
            ev.type = active_atom;
            ev.data.data32[0] = 2u;
            ev.data.data32[1] = XCB_CURRENT_TIME;
            xcb_send_event(c, 0, screen->root,
                           XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                           (const char *)&ev);
        }
        uint32_t stack = XCB_STACK_MODE_ABOVE;
        xcb_configure_window(c, win, XCB_CONFIG_WINDOW_STACK_MODE, &stack);
        xcb_circulate_window(c, XCB_CIRCULATE_RAISE_LOWEST, win);
        xcb_set_input_focus(c, XCB_INPUT_FOCUS_POINTER_ROOT, win, XCB_CURRENT_TIME);
        xcb_flush(c);
    }
    xcb_disconnect(c);
}

static bool set_x11_icon_once(void) {
    const char *disp = getenv("DISPLAY");
    if (!disp || !disp[0]) return false;
    xcb_connection_t *c = xcb_connect(disp, NULL);
    if (!c || xcb_connection_has_error(c)) { if (c) xcb_disconnect(c); return false; }
    xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(c));
    xcb_screen_t *screen = it.data;
    xcb_atom_t pid_atom = intern_atom_c(c, "_NET_WM_PID");
    xcb_window_t win = XCB_WINDOW_NONE;
    if (screen && pid_atom != XCB_ATOM_NONE) win = find_own_window_rec(c, screen->root, pid_atom, 3);
    xcb_atom_t icon_atom = intern_atom_c(c, "_NET_WM_ICON");
    if (win == XCB_WINDOW_NONE || icon_atom == XCB_ATOM_NONE) { xcb_disconnect(c); return false; }
    const struct { int side; const uint32_t *px; } icons[] = {
        { 16, SHOT_ICON_16_ARGB }, { 32, SHOT_ICON_32_ARGB },
        { 48, SHOT_ICON_48_ARGB }, { 64, SHOT_ICON_64_ARGB },
    };
    size_t words = 0u;
    for (size_t i = 0u; i < sizeof(icons) / sizeof(icons[0]); i++) {
        words += 2u + (size_t)icons[i].side * (size_t)icons[i].side;
    }
    uint32_t *data = (uint32_t *)malloc(words * sizeof(uint32_t));
    if (!data) { xcb_disconnect(c); return false; }
    size_t at = 0u;
    for (size_t i = 0u; i < sizeof(icons) / sizeof(icons[0]); i++) {
        int side = icons[i].side;
        data[at++] = (uint32_t)side;
        data[at++] = (uint32_t)side;
        memcpy(&data[at], icons[i].px, (size_t)side * (size_t)side * sizeof(uint32_t));
        at += (size_t)side * (size_t)side;
    }
    xcb_void_cookie_t ck = xcb_change_property_checked(c, XCB_PROP_MODE_REPLACE, win, icon_atom, XCB_ATOM_CARDINAL, 32u, (uint32_t)words, data);
    xcb_generic_error_t *err = xcb_request_check(c, ck);
    free(err);
    free(data);
    xcb_flush(c);
    xcb_disconnect(c);
    return true;
}

static void set_x11_icon(void) {
    for (int attempt = 0; attempt < 40; attempt++) {
        if (set_x11_icon_once()) { g_icon_set = true; return; }
        sleep_ms(10);
    }
}

// ---------------------------------------------------------------- autostart

static bool path_join(char *out, size_t cap, const char *a, const char *b) {
    if (!a || !b) return false;
    size_t na = strlen(a), nb = strlen(b);
    if (na + nb + 2u > cap) return false;
    memcpy(out, a, na);
    if (na > 0 && out[na - 1] != '/') out[na++] = '/';
    memcpy(out + na, b, nb + 1u);
    return true;
}

static void autostart_path(char *out, size_t cap) {
    const char *xdg = getenv("XDG_CONFIG_HOME");
    const char *home = getenv("HOME");
    if (xdg && xdg[0]) {
        char sub[600];
        if (path_join(sub, sizeof(sub), xdg, "autostart")) path_join(out, cap, sub, "bloodshot.desktop");
    } else if (home) {
        char sub[600];
        if (path_join(sub, sizeof(sub), home, ".config/autostart")) path_join(out, cap, sub, "bloodshot.desktop");
    } else out[0] = '\0';
}

uint64_t bloodshot_host_autostart_set(uint64_t enabled) {
    char path[1024];
    autostart_path(path, sizeof(path));
    if (!path[0]) return 0u;
    if (!enabled) {
        unlink(path);
        return 0u;
    }
    char exe[1024];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1u);
    if (n <= 0) return 0u;
    exe[n] = '\0';
    char dir[1024];
    snprintf(dir, sizeof(dir), "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash) { *slash = '\0'; ensure_dir_recursive(dir); }
    FILE *f = fopen(path, "wb");
    if (!f) return 0u;
    fprintf(f,
        "[Desktop Entry]\n"
        "Type=Application\n"
        "Version=1.0\n"
        "Name=BloodShot\n"
        "Comment=Screenshot tool with markup\n"
        "Exec=\"%s\" --tray\n"
        "TryExec=%s\n"
        "Icon=bloodshot\n"
        "Terminal=false\n"
        "Categories=Graphics;Utility;\n"
        "X-GNOME-Autostart-enabled=true\n"
        "StartupNotify=false\n", exe, exe);
    fclose(f);
    return 1u;
}

uint64_t bloodshot_host_autostart_enabled(void) {
    char path[1024];
    autostart_path(path, sizeof(path));
    return (path[0] && access(path, F_OK) == 0) ? 1u : 0u;
}

// ---------------------------------------------------------------- exported FFI

uint64_t bloodshot_host_acquire_instance(const uint8_t *runtime_dir, size_t runtime_len, const uint8_t *action, size_t action_len) {
    char dir[512];
    copy_cstr(dir, sizeof(dir), runtime_dir, runtime_len);
    if (dir[0] == '\0') snprintf(dir, sizeof(dir), "/tmp/bloodshot-%ld", (long)getuid());
    ensure_dir_recursive(dir);
    char lock_path[600];
    snprintf(lock_path, sizeof(lock_path), "%s/instance.lock", dir);
    int fd = open(lock_path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return 1u; // if the lock cannot be opened, fail open and let the app run
    if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
        g_instance_lock_fd = fd;
        if (ftruncate(fd, 0) == 0) {
            char pidbuf[32];
            int n = snprintf(pidbuf, sizeof(pidbuf), "%ld\n", (long)getpid());
            ssize_t w = write(fd, pidbuf, (size_t)n);
            (void)w;
        }
        char sock_path[600];
        snprintf(sock_path, sizeof(sock_path), "%s/instance.sock", dir);
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        if (strlen(sock_path) < sizeof(addr.sun_path)) {
            snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
            unlink(sock_path);
            int sock = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
            if (sock >= 0) {
                if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
                    fcntl(sock, F_SETFL, O_NONBLOCK);
                    g_instance_sock = sock;
                    snprintf(g_instance_sock_path, sizeof(g_instance_sock_path), "%s", sock_path);
                } else {
                    close(sock);
                }
            }
        }
        return 1u;
    }
    close(fd);
    // Another instance is running: forward the requested action to it over the Unix socket.
    char act[32];
    copy_cstr(act, sizeof(act), action, action_len);
    if (act[0] == '\0' || strcmp(act, "noop") == 0) return 0u;
    char sock_path[600];
    snprintf(sock_path, sizeof(sock_path), "%s/instance.sock", dir);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(sock_path) >= sizeof(addr.sun_path)) return 0u;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
    int sock = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (sock >= 0) {
        ssize_t r = sendto(sock, act, strlen(act), 0, (struct sockaddr *)&addr, sizeof(addr));
        (void)r;
        close(sock);
    }
    return 0u;
}

uint64_t bloodshot_host_quit_requested(void) {
    pthread_mutex_lock(&g.mu);
    uint64_t q = g.quit_requested ? 1u : 0u;
    pthread_mutex_unlock(&g.mu);
    return q;
}

uint64_t bloodshot_host_init(uint64_t host) {
    if (g.initialized) return 1u;
    g.host = host;
    g.initialized = true;
    g.shutdown = false;
    g.quit_requested = false;
    g.capture_req = 0;
    g.capture_busy = false;
    g.capture_pending = false;
    g.overlay_active = false;
    g.event_kind = 0;
    g.ui_head = g.ui_tail = 0;
    g.hotkey_ver++;
    g.wake_pipe[0] = g.wake_pipe[1] = -1;
    if (pipe(g.wake_pipe) == 0) {
        fcntl(g.wake_pipe[0], F_SETFL, O_NONBLOCK);
        fcntl(g.wake_pipe[1], F_SETFL, O_NONBLOCK);
    }
    icon_to_network_bytes(SHOT_ICON_32_ARGB, g_icon32, 32);
    icon_to_network_bytes(SHOT_ICON_64_ARGB, g_icon64, 64);
    g_icon_set = false;
    set_x11_icon();
    if (pthread_create(&g.tray_thread, NULL, tray_thread_main, NULL) == 0) g.tray_started = true;
    if (pthread_create(&g.capture_thread, NULL, capture_thread_main, NULL) == 0) g.capture_started = true;
    if (pthread_create(&g.hotkey_thread, NULL, hotkey_thread_main, NULL) == 0) g.hotkey_started = true;
    if (pthread_create(&g.clipboard_thread, NULL, clipboard_thread_main, NULL) == 0) g.clipboard_started = true;
    if (g_instance_sock >= 0 && !g_instance_thread_started) {
        if (pthread_create(&g_instance_thread, NULL, instance_thread_main, NULL) == 0) g_instance_thread_started = true;
    }
    return 1u;
}

void bloodshot_host_shutdown(void) {
    if (!g.initialized) return;
    pthread_mutex_lock(&g.mu);
    g.shutdown = true;
    g.capture_req = 0;
    pthread_cond_broadcast(&g.cond);
    pthread_mutex_unlock(&g.mu);
    wake_hotkey_thread();
    if (g.tray_started) { pthread_join(g.tray_thread, NULL); g.tray_started = false; }
    if (g.hotkey_started) { pthread_join(g.hotkey_thread, NULL); g.hotkey_started = false; }
    if (g.capture_started) { pthread_join(g.capture_thread, NULL); g.capture_started = false; }
    if (g.clipboard_started) { pthread_join(g.clipboard_thread, NULL); g.clipboard_started = false; }
    if (g_instance_thread_started) { pthread_join(g_instance_thread, NULL); g_instance_thread_started = false; }
    pthread_mutex_lock(&g.mu);
    free(g_clip_data);
    g_clip_data = NULL;
    g_clip_len = 0u;
    pthread_mutex_unlock(&g.mu);
    if (g_instance_sock >= 0) { close(g_instance_sock); g_instance_sock = -1; }
    if (g_instance_sock_path[0]) { unlink(g_instance_sock_path); g_instance_sock_path[0] = '\0'; }
    if (g_instance_lock_fd >= 0) { close(g_instance_lock_fd); g_instance_lock_fd = -1; }
    if (g.wake_pipe[0] >= 0) close(g.wake_pipe[0]);
    if (g.wake_pipe[1] >= 0) close(g.wake_pipe[1]);
    g.wake_pipe[0] = g.wake_pipe[1] = -1;
    g.initialized = false;
}

void bloodshot_host_configure(const uint8_t *hotkey, size_t hotkey_len, uint64_t mode,
                              const uint8_t *runtime_dir, size_t runtime_len,
                              const uint8_t *save_dir, size_t save_len,
                              int64_t lx, int64_t ly, int64_t lw, int64_t lh,
                              uint64_t auto_hide) {
    pthread_mutex_lock(&g.mu);
    char old_hk[64];
    snprintf(old_hk, sizeof(old_hk), "%s", g.hotkey);
    copy_cstr(g.hotkey, sizeof(g.hotkey), hotkey, hotkey_len);
    if (g.hotkey[0] == '\0') snprintf(g.hotkey, sizeof(g.hotkey), "Ctrl+Alt+S");
    g.mode = mode > 2u ? 0u : mode;
    g.auto_hide_on_capture = auto_hide != 0u;
    if (runtime_dir && runtime_len > 0u) copy_cstr(g.runtime_dir, sizeof(g.runtime_dir), runtime_dir, runtime_len);
    if (save_dir) copy_cstr(g.save_dir, sizeof(g.save_dir), save_dir, save_len);
    g.last_x = (int)lx; g.last_y = (int)ly; g.last_w = (int)lw; g.last_h = (int)lh;
    g.last_valid = lw > 0 && lh > 0;
    if (strcmp(old_hk, g.hotkey) != 0) g.hotkey_ver++;
    pthread_mutex_unlock(&g.mu);
    wake_hotkey_thread();
}

uint64_t bloodshot_host_poll_event(void) {
    pthread_mutex_lock(&g.mu);
    uint64_t k = SHOT_EV_NONE;
    if (g.event_kind != 0) {
        k = (uint64_t)g.event_kind;
        g.event_kind = 0;
    } else if (g.ui_head != g.ui_tail) {
        k = (uint64_t)g.ui_q[g.ui_head];
        g.ui_head = (g.ui_head + 1) % 16;
    }
    pthread_mutex_unlock(&g.mu);
    return k;
}

int64_t bloodshot_host_event_x(void) { pthread_mutex_lock(&g.mu); int64_t v = g.event_x; pthread_mutex_unlock(&g.mu); return v; }
int64_t bloodshot_host_event_y(void) { pthread_mutex_lock(&g.mu); int64_t v = g.event_y; pthread_mutex_unlock(&g.mu); return v; }
int64_t bloodshot_host_event_w(void) { pthread_mutex_lock(&g.mu); int64_t v = g.event_w; pthread_mutex_unlock(&g.mu); return v; }
int64_t bloodshot_host_event_h(void) { pthread_mutex_lock(&g.mu); int64_t v = g.event_h; pthread_mutex_unlock(&g.mu); return v; }

void bloodshot_host_event_done(void) {
    pthread_mutex_lock(&g.mu);
    g.capture_pending = false;
    pthread_cond_broadcast(&g.cond);
    pthread_mutex_unlock(&g.mu);
}

uint64_t bloodshot_host_request_capture(uint64_t mode) {
    return request_capture_internal(mode);
}

uint64_t bloodshot_host_ui_image(uint64_t image, const uint8_t *rgba, size_t rgba_len, uint64_t w, uint64_t h) {
    if (g.host == 0u || !rgba) return 0u;
    return blood_ui_image(g.host, image, rgba, (uint64_t)rgba_len, w, h);
}

uint64_t bloodshot_host_ui_image_release(uint64_t image) {
    if (g.host == 0u || image == 0u) return 0u;
    return blood_ui_image_release(g.host, image);
}

void bloodshot_host_show(uint64_t activate) {
    if (g.host == 0u) return;
    if (!g_icon_set) set_x11_icon();
    blood_ui_set_visible(g.host, 1u);
    if (activate) activate_own_window();
}

void bloodshot_host_hide(void) {
    if (g.host == 0u) return;
    blood_ui_set_visible(g.host, 0u);
}

uint64_t bloodshot_host_wifi_save(const uint8_t *ssid, size_t ssid_len, const uint8_t *password, size_t password_len, uint64_t auth, uint64_t hidden) {
    if (!ssid || ssid_len == 0u || memchr(ssid, 0, ssid_len) != NULL) return 1u;
    if (password && memchr(password, 0, password_len) != NULL) return 1u;
    char *s = slice_dup(ssid, ssid_len);
    char *p = slice_dup(password, password_len);
    if (!s || !p || !s[0]) {
        free(s);
        free(p);
        return 1u;
    }
    const char *argv[40];
    int n = 0;
    argv[n++] = "nmcli";
    argv[n++] = "--wait";
    argv[n++] = "15";
    argv[n++] = "connection";
    argv[n++] = "add";
    argv[n++] = "type";
    argv[n++] = "wifi";
    argv[n++] = "con-name";
    argv[n++] = s;
    argv[n++] = "ssid";
    argv[n++] = s;
    bool extra = false;
    if (auth == 1u) {
        argv[n++] = "--";
        argv[n++] = "wifi-sec.key-mgmt";
        argv[n++] = "none";
        argv[n++] = "wifi-sec.wep-key-type";
        size_t plen = strlen(p);
        bool looks_hex = (plen == 10u || plen == 26u) && strspn(p, "0123456789abcdefABCDEF") == plen;
        argv[n++] = looks_hex ? "1" : "2";
        argv[n++] = "wifi-sec.wep-key0";
        argv[n++] = p;
        extra = true;
    } else if (auth == 2u) {
        argv[n++] = "--";
        argv[n++] = "wifi-sec.key-mgmt";
        argv[n++] = "wpa-psk";
        argv[n++] = "wifi-sec.psk";
        argv[n++] = p;
        extra = true;
    } else if (auth == 3u) {
        argv[n++] = "--";
        argv[n++] = "wifi-sec.key-mgmt";
        argv[n++] = "sae";
        argv[n++] = "wifi-sec.psk";
        argv[n++] = p;
        extra = true;
    }
    if (hidden != 0u) {
        if (!extra) {
            argv[n++] = "--";
            extra = true;
        }
        argv[n++] = "802-11-wireless.hidden";
        argv[n++] = "yes";
    }
    argv[n] = NULL;

    pid_t pid = fork();
    if (pid < 0) {
        free(s);
        free(p);
        return 4u;
    }
    if (pid == 0) {
        setsid();
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, 0);
            dup2(devnull, 1);
            dup2(devnull, 2);
            if (devnull > 2) close(devnull);
        }
        execvp("nmcli", (char *const *)argv);
        _exit(127);
    }
    uint64_t result = 4u;
    for (int i = 0; i < 2000; i++) {
        int status = 0;
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
                result = 0u;
            } else if (WIFEXITED(status) && WEXITSTATUS(status) == 127) {
                result = 2u;
            } else {
                result = 3u;
            }
            break;
        }
        if (r < 0) {
            result = 4u;
            break;
        }
        sleep_ms(10);
        if (i == 1999) {
            kill(pid, SIGTERM);
            waitpid(pid, &status, 0);
            result = 4u;
        }
    }
    free(s);
    free(p);
    return result;
}

void bloodshot_host_open_url(const uint8_t *url, size_t len) {
    char *s = slice_dup(url, len);
    if (!s) return;
    if (strncmp(s, "https://", 8) == 0 || strncmp(s, "http://", 7) == 0 || strncmp(s, "mailto:", 7) == 0) {
        open_path_detached(s);
    }
    free(s);
}

void bloodshot_host_open_folder(const uint8_t *path, size_t len) {
    char *p = slice_dup(path, len);
    if (!p) return;
    // trim
    size_t n = strlen(p);
    while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\n' || p[n - 1] == '\r')) p[--n] = '\0';
    if (p[0]) { ensure_dir_recursive(p); open_path_detached(p); }
    free(p);
}

uint64_t bloodshot_host_render_markup(const uint8_t *base_raw, size_t base_len,
                                      const uint8_t *out_raw, size_t out_len,
                                      const uint8_t *script, size_t script_len,
                                      const uint8_t *font_path, size_t font_len,
                                      const uint8_t *openmono_font_path, size_t openmono_font_len) {
    char *bp = slice_dup(base_raw, base_len);
    char *op = slice_dup(out_raw, out_len);
    char *sp = slice_dup(script, script_len);
    char *fp = slice_dup(font_path, font_len);
    char *ofp = slice_dup(openmono_font_path, openmono_font_len);
    uint64_t ok = 0u;
    if (bp && op && sp && fp && ofp) ok = render_markup_internal(bp, op, sp, fp, ofp) ? 1u : 0u;
    free(bp); free(op); free(sp); free(fp); free(ofp);
    return ok;
}
