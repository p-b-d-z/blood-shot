# BloodShot

[![Written in Blood](https://shieldcn.dev/badge/written%20in-Blood-DC1F3A.svg?logo=blood&logoColor=fff&variant=branded)](https://blood-lang.org)

A tray-resident Linux screenshot tool with a built-in markup viewer, written in
[Blood](https://github.com/anomalyco/blood) 0.0.28. BloodShot takes the pain out of
desktop screenshots: one configurable global hotkey, selection memory, automatic
saving before the viewer opens, and fast markup with lines, arrows, shapes,
highlighter, text, and pixelating redaction - themed in Blood's dark palette with
[Blood Icons](https://bloodcode.dev/icons/), [Blood Mono](https://bloodcode.dev/mono/) and
[OpenMono](https://github.com/anomalyco/openmono).

![BloodShot viewer with markup](screenshots/viewer.png)

## Features

- **Lives in the system tray** - a StatusNotifierItem icon with a
  `com.canonical.dbusmenu` menu. Start hidden at login with `--tray` (the installer
  adds an XDG autostart entry) and left-click the tray icon to open the viewer.
- **Configurable global hotkey** - click the hotkey card in Settings, press the new
  shortcut, and it is re-registered immediately; no restart or config editing. Default:
  `Ctrl+Alt+S`. Supports Ctrl / Alt / Shift / Super with letters, digits, F1-F12 and
  named keys. Works with Caps Lock / Num Lock on.
- **Three capture modes** for the hotkey:
  - **Select region** - frozen-screen overlay, drag a rectangle to create or drag
    inside it to move; drag any corner handle to resize. Click the on-screen
    **Capture** button or press `Enter` to capture the selection.
  - **Full screen** - instant whole desktop capture.
  - **Repeat last** - re-capture the remembered region with no overlay; falls back to
    drag-to-select if nothing is remembered.
- **Selection memory** - the last rectangle is persisted in `config.json` and shown as
  the default selection on the next region capture. Forget it from Settings at any time.
- **Always saved to disk** - every capture is encoded and written atomically to the
  screenshots folder *before* the viewer opens. Default folder:
  `~/Pictures/BloodShot` (configurable, `~` expands). Closing or hiding the viewer
  auto-saves unsaved markup edits as well.
- **Clipboard copy on by default** - every capture is also placed on the X11
  clipboard as a PNG image, ready to paste. Toggle *Copy screenshots to clipboard*
  off in Settings to disable it.
- **Configurable media type and quality** - PNG (lossless), JPEG (quality 1-100,
  baseline 4:4:4) and WebP (lossless). Quality applies to JPEG.
- **Viewer and Edit tabs with recent captures** - opens the newest screenshot in the
  save folder on startup, shows the same recent-captures sidebar in both the Viewer and
  Edit tabs (newest first, with thumbnail previews and a refresh button), and keeps
  markup tools in the Edit tab. Both right-hand sidebars collapse to a slim rail with
  their toggle buttons pinned in place, and
  Recent screenshots auto-collapses whenever a picture is open so the canvas gets the
  space; it opens by default when there is no picture to load.
- **Viewer navigation** - in the Viewer tab, scroll down, `Down` or `Right` moves forward
  through the recent screenshots, while scroll up, `Up` or `Left` moves back.
- **QR detection in the Viewer** - every opened screenshot is scanned with a built-in
  pure-Blood QR decoder (including rotated and inverted codes). Link payloads appear as
  an embedded link card with the host name, full URL, **Open** and **Copy** actions;
  plain text payloads show a preview strip whose **Details** button opens a popout
  dialog with the full decoded text and a **Clipboard** button. Wi-Fi QR payloads
  (`WIFI:T:...;S:...;P:...;H:...;;`) show the SSID, security type and hidden flag with a
  **Save profile** action that adds the network to NetworkManager through `nmcli` (WPA/WPA2,
  WPA3/SAE, WEP and open networks, including escaped SSIDs/passwords). Multiple QR codes
  share one compact result card with previous/next arrows, so dense pages keep the
  screenshot visible. Status notices float at the bottom of the content area without
  reserving layout space. QR text is copied to the X11 clipboard as UTF-8 text,
  separate from screenshot image copies.
- **Edit tab** with Google-Photos-style markup tools and zoom controls (buttons,
  `Ctrl++`, `Ctrl+-`, `Ctrl+0` to fit, `Ctrl+wheel` to zoom, wheel or middle-drag to pan
  when zoomed):
  - Pen (freehand), Line, Arrow, Rectangle, Ellipse, Marker (translucent highlighter),
    Text, Redact (pixelates a dragged rectangle to hide sensitive details).
  - Redact block size slider (4-60 px), applied when the redaction is flattened or saved.
  - 8-color palette for strokes and text separately plus a custom-color wheel at the end
    (hue/saturation wheel, brightness bar, hex input), stroke-width slider (1-30 px),
    text size slider (12-120 px), four text fonts (Blood Mono, Sans, Mono, OpenMono).
    Stroke color (including a custom color), stroke width, text size, and redact block
    size are saved in `config.json` and restored on the next launch.
  - Shift card rotates the screenshot and its markup left 90 degrees, 180 degrees, or
    right 90 degrees; rotation joins the Undo/Redo history.
  - Live text preview on the image, Undo/Redo (60-step history), Clear, Save,
    Save copy (`_edited` suffix), Open folder, Hide to tray.
  - `Ctrl+S` save, `Ctrl+Z` undo, `Ctrl+Shift+Z` redo; `Enter` places text, `Esc`
    cancels text or hotkey recording.
- **Blood theming** - dark charcoal surfaces, blood-red accent, Blood Mono for all UI
  text, 38 rasterized Blood Icons in the sidebar, tool grid and settings, and a custom
  `scan-eye` hicolor icon theme (app, window and tray icons).

| Settings | Startup & tray |
|---|---|
| ![Settings](screenshots/settings.png) | ![Startup and tray](screenshots/settings-startup.png) |

| Empty viewer | Region overlay with remembered selection |
|---|---|
| ![Empty viewer](screenshots/viewer-empty.png) | ![Overlay with selection memory](screenshots/overlay-memory.png) |

The flattened image saved by the markup engine:

![Saved markup](screenshots/saved-markup.png)

## Build

Requirements (Linux x86-64 tested):

- Blood 0.0.28+: `curl -fsSL https://blood-lang.org/install.sh | sh` then
  `export PATH="$HOME/.blood/bin:$PATH"`
- Clang 19 or newer for the native UI package (`pkg/ui`)
- `wgpu-native` v29 headers and library (for example in
  `~/.local/opt/wgpu-29/{include,lib}` or `/usr/local`)
- Development packages for Blood's native UI: Wayland, XCB, xkbcommon, FreeType,
  HarfBuzz, Fontconfig
- Development headers for this app's host layer: XCB, Cairo, Fontconfig
  (`libxcb1-dev libcairo2-dev libfontconfig1-dev`); libdbus-1 is linked for the tray
  (the app ships a minimal ABI header, so `libdbus-1-dev` is optional)
- A Vulkan driver (Mesa lavapipe works for software rendering / Xephyr tests)
- Optional: DejaVu / system fonts for the Sans and Mono markup fonts

```sh
scripts/build.sh              # check + test + build -> dist/bloodshot
scripts/install.sh            # ~/.local/bin/bloodshot, assets, icons, launcher,
                              # and ~/.config/autostart/bloodshot.desktop (--tray)
scripts/install.sh --no-autostart
```

`scripts/blood-clang` is a local build wrapper: in this workspace it picks up the
prepared Clang/sysroot and wgpu-native under `/tmp/opencode` and
`~/.local/opt/wgpu-29`; on a normal machine it falls back to `clang` from `PATH`.
Set `BLOOD_CC=/path/to/wrapper-or-clang` to override.

Checks, tests and lint:

```sh
./scripts/verify.sh             # anti-slop lint + lint-rule tests + check + test + build
npm run blood:lint              # blood lint --dead for bloodshot + repository anti-slop rules
npm run lint                    # alias for blood:lint
npm run test:lint-rules         # linter unit tests
npm run blood:check             # bash scripts/blood.sh check
npm run blood:test              # bash scripts/blood.sh test
npm run check                   # lint + lint-rule tests + check + test + build
```

`blood-lint.json` enables the built-in Blood lexicon rules. `tools/blood-lint/` runs
`blood lint --dead --json bloodshot` and source-level anti-slop checks over owned files
(no typographic dashes, vague `shape`/`slop` symbols, debug printing in product code, or
unexplained `@overflow(wrap)`). Build outputs under `dist/`, local caches, and
dependencies are excluded from the source rules.

## Usage

```sh
bloodshot             # open the viewer window (tray icon is always active)
bloodshot --tray      # start hidden in the tray (used by autostart)
bloodshot --settings  # open the Settings page
bloodshot --capture   # take a region screenshot (uses the remembered selection)
bloodshot --full      # take a full-screen screenshot
bloodshot --repeat    # re-capture the last remembered region
```

Tray menu:

1. **Take screenshot** - current hotkey mode
2. **Capture full screen**
3. **Repeat last selection**
4. **Open last screenshot**
5. **Open screenshots folder**
6. **Settings…**
7. **Quit BloodShot**

Left-clicking the tray icon opens the viewer (or the last screenshot if the viewer is
empty); middle-click / `SecondaryActivate` takes a region screenshot.

BloodShot is single-instance: the first launch holds a `flock` lock and Unix datagram
socket in the runtime directory (`$XDG_RUNTIME_DIR/bloodshot`). A second launch
forwards its action (`--show`, `--settings`, `--capture`, `--full`, `--repeat`) to the
running instance and exits 0; a duplicate `--tray` autostart exits quietly.

### Hotkey recording

Open **Settings → Capture → Global hotkey**, click the hotkey card so it says
“Press keys…”, then press a chord such as `Ctrl+Alt+H` or `Super+Shift+4`. Press `Esc`
to cancel. The new shortcut is parsed, saved to `config.json`, and registered with
`XGrabKey` on the X11 root window immediately. A hotkey must include a modifier
unless it is an F-key.

### Selection memory

After a region capture the rectangle `(x, y, w, h)` is stored with the rest of the
settings. The next region overlay starts with that rectangle bright and the rest of
the screen dimmed:

- drag outside the selection → draw a new region
- drag inside the selection → move it without changing its size
- drag any corner handle → resize the selection from that corner
- click **Capture** or press `Enter` → capture the current selection
- `Esc` or right-click → cancel (the viewer is restored if it was open)

Repeat-last mode skips the overlay and captures the remembered rectangle immediately.

## Configuration

Stored at `${BLOODSHOT_HOME:-${XDG_CONFIG_HOME:-~/.config}/bloodshot}/config.json`.
Changes in the Settings page are saved automatically.

```json
{
  "version": 1,
  "hotkey": "Ctrl+Alt+S",
  "mode": "Region",
  "save_dir": "",
  "format": "Png",
  "quality": 90,
  "copy_clipboard": true,
  "auto_hide_on_capture": false,
  "last_selection": { "x": 0, "y": 0, "w": 0, "h": 0 },
  "last_path": "",
  "stroke_color": "#E5484D",
  "stroke_color_ix": 0,
  "stroke_width": 6,
  "text_size": 36,
  "redact_block": 12
}
```

- `mode`: `Region`, `FullScreen`, or `RepeatLast`
- `save_dir`: empty means `~/Pictures/BloodShot`; `~/…` paths are expanded
- `format`: `Png`, `Jpeg`, or `Webp`
- `quality`: 1-100 for JPEG; PNG and WebP are lossless
- `copy_clipboard`: copy every capture to the X11 clipboard as PNG (default `true`)
- `auto_hide_on_capture`: hide BloodShot's window before grabbing the screen
  (default `false`, so an open window stays visible in the capture)
- `last_path`: last saved screenshot, used by *Open last screenshot*
- `stroke_color` / `stroke_color_ix`: selected stroke color as `#RRGGBB` and its palette
  slot (`0`-`7`, or `8` for a custom color)
- `stroke_width`: stroke width in pixels (`1`-`30`, default `6`)
- `text_size`: text font size in pixels (`12`-`120`, default `36`)
- `redact_block`: redaction pixel block edge in pixels (`4`-`60`, default `12`)

Environment overrides useful for tests and portable installs:
`BLOODSHOT_HOME` (config + data root), `BLOODSHOT_RUNTIME_DIR` (raw capture/export
scratch), `BLOODSHOT_FONT` (Blood Mono TTF path), `BLOODSHOT_OPENMONO_FONT`
(OpenMono TTF path). The app copies bundled `assets/BloodMono.ttf` and
`assets/OpenMono-Regular.ttf` into its data directory when they are not already there.

## Architecture

- **Blood UI** (`main.blood`, `ui_app.blood`, `ui_draw.blood`, `icons.blood`):
  a single `ui.Window` opened with `start_hidden` when launched with `--tray`, driven
  by a small manual event loop (`Window.poll_window`, `Window.route_event_with`,
  `Scene.step_host_with`, `Window.present`). The manual loop lets the app intercept
  the window-close `EV_QUIT` and hide to the tray instead of exiting, while tray Quit
  posts `EV_QUIT` with the app-quit flag and a host-side quit flag that the loop checks
  every iteration. `App` holds settings, the current image, vector annotations,
  undo/redo history and UI state.
- **Pure Blood logic** (`model.blood`, `config.blood`, `markup.blood`, `capture.blood`,
  `qr.blood`, `util.blood`): JSON config, BSRAW1 raw-capture container, PNG/JPEG/WebP
  encoding via Blood's `image` package, the annotation export script, and QR detection
  (Otsu binarization, finder-pattern clustering, perspective sampling, format/mask
  decoding, Reed-Solomon error correction, and numeric/alphanumeric/byte segment
  parsing).
- **Lint and verification** (`blood-lint.json`, `tools/blood-lint/`, `tests/anti-slop.test.mjs`,
  `scripts/verify.sh`, `package.json`): Blood dead-code/lexicon lint plus repository anti-slop
  rules and their tests, wired into `npm run check` and `./scripts/verify.sh`.
- **Linux host layer** (`host/shot_host.c`, linked as the app's own FFI):
  - StatusNotifierItem + dbusmenu tray service (pixel icons generated from
    `assets/bloodshot.svg` by `tools/gen_icons.py` into `host/shot_host_icon.h`)
  - X11 global hotkey thread (`XGrabKey`, lock-modifier combinations, live re-grab)
  - X11 screen grab and frozen-screen selection overlay (XCB pixmaps, row-banded
    PutImage uploads below the X server request limit on 4K and multi-monitor
    desktops, double-buffered incremental repaints coalesced to 60 fps,
    monitor-aware hint bar, crosshair cursor, selection-memory highlight,
    corner resize handles, move-drag, on-screen Capture button, size label,
    Enter/Esc/right-click handling)
  - X11 CLIPBOARD owner thread serving captured PNGs (`image/png`) or QR text
    (`UTF8_STRING`, `STRING`, `text/plain`, `text/plain;charset=utf-8`, `TARGETS`,
    and `INCR` transfers for large payloads)
  - Cairo markup renderer that flattens the annotation script onto the original RGBA
    pixels; Blood then encodes and writes the result
  - XDG autostart file management, `xdg-open` folder and link helper, NetworkManager
    Wi-Fi profile creation through `nmcli`, window activation/raise
  - single-instance `flock` lock + Unix datagram action forwarding
  - image upload/visibility bridges into the linked `ui` host ABI
- **Tests** (`markup_tests.blood`, `model_tests.blood`, `capture_tests.blood`,
  `rotate_tests.blood`, `qr_tests.blood`): 37 Blood tests covering config round-trips,
  sanitization, path helpers, hotkey formatting, annotation scripts, raw capture parsing,
  PNG/JPEG/WebP encoding, rotation, and QR decoding (links, text, numeric payloads,
  Wi-Fi payloads and escapes, inverted images, quarter turns, and multiple codes).
  `tests/anti-slop.test.mjs` unit-tests the repository lint rules.

### Why a C host layer?

Blood's `pkg/ui` covers windows, controls, layout, canvas strokes, text and images.
Desktop-specific pieces that are not part of the toolkit - SNI tray icons, X11 global
grab, frozen-screen overlays, Cairo flattening for export, autostart files - live in
`host/shot_host.c`, keeping the vendored `ui` package untouched.

## Testing in Xephyr

The UI was built and validated inside a nested X server (`Xephyr :8 -screen 1400x900`)
with a private D-Bus session and an isolated `HOME`/`BLOODSHOT_HOME`, using synthetic
XTEST mouse/keyboard events and D-Bus calls to the tray service:

- viewer, empty state and settings page rendering
- QR detection in the Viewer: link embed card with clipboard copy, text preview strip
  and details dialog with clipboard copy, Wi-Fi card with profile saving through a stub
  `nmcli` (SSID, password, hidden and auth arguments verified), and `xdg-open` link
  launching
- global hotkey capture and reassignment (`Ctrl+Alt+S` → `Ctrl+Alt+H`), old hotkey
  rejection, Esc cancellation
- region drag capture, Enter reuse and click-inside reuse of the remembered selection
- full-screen mode, repeat-last mode, fallback to selection when nothing is remembered
- PNG, JPEG (quality 47) and WebP output written to default and custom folders
- all markup tools (pen, line, arrow, rectangle, ellipse, marker, text with font/size/
  color changes, redact with pixelation and block size), undo/redo, clear, save, save
  copy, and Cairo export matching the on-screen preview
- auto-save on window close, hide-to-tray, tray Activate / Open last / Settings /
  Repeat / Quit (including Quit while hidden), StatusNotifierItem registration with a
  mock watcher
- single-instance lock and action forwarding (second launch exits 0), `_NET_WM_ICON`
  from the generated `scan-eye` pixmaps
- autostart file creation/removal and "Use default" folder reset
- large-root overlays that exceed one X11 PutImage request (3840x2160 under
  Xephyr; 5120x1440 dual-monitor X11 desktop mapping and Escape cancel)
- incremental selection drag repainting (old selection/label erased cleanly, no
  full-screen CopyArea per motion event)

```sh
Xephyr :8 -screen 1400x900 -ac -noreset &
DISPLAY=:8 ./dist/bloodshot --settings
```

## Limitations

- **X11 / XWayland:** global hotkeys and screen capture use X11 (`XGrabKey` + root
  window pixmap). Under a Wayland session they work for XWayland windows when the
  compositor permits it, but native Wayland global shortcuts and compositor capture
  (xdg-desktop-portal / PipeWire) are not implemented. Use an X11 session (or
  XWayland) for full functionality.
- **Tray support:** the icon uses the StatusNotifierItem protocol, supported by KDE
  Plasma, XFCE, Cinnamon, LXQt, and GNOME with the AppIndicator extension. Legacy
  XEmbed-only trays are not supported.
- **Markup:** annotations are additive (move/resize of existing annotations and
  cropping are not implemented); undo/redo covers all edits.
- **Selection overlay** uses the frozen screen snapshot taken at trigger time, so it
  does not show live changes until the next capture.

## Licences

BloodShot is MIT licensed. Blood Icons and Blood Mono are MIT licensed by decocereus;
OpenMono is licensed under the SIL Open Font License 1.1 by Anomaly and contributors.
Their licence and notice files are in `assets/` and installed alongside the app.
Blood Icons includes drawings from Lucide (ISC / MIT); see
`assets/NOTICE-Blood-Icons.txt`.
