#!/bin/sh
# Install the BloodShot desktop launcher and hicolor icon theme for this user.
# Usage: scripts/install-desktop.sh [path-to-bloodshot]
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
data="${XDG_DATA_HOME:-$HOME/.local/share}"
exe="${1:-$root/dist/bloodshot}"

case "$exe" in
    /*) ;;
    *) exe="$(CDPATH= cd -- "$(dirname -- "$exe")" && pwd)/$(basename -- "$exe")" ;;
esac

if [ ! -x "$exe" ]; then
    echo "error: executable not found: $exe (build with scripts/build.sh first)" >&2
    exit 1
fi

mkdir -p "$data/icons/hicolor" "$data/applications"
icons_changed=0
for rel in $(cd "$root/assets/icons/hicolor" && find . -type f | sort); do
    if ! cmp -s "$root/assets/icons/hicolor/$rel" "$data/icons/hicolor/$rel"; then
        icons_changed=1
        break
    fi
done
if [ ! -f "$data/applications/bloodshot.desktop" ]; then
    icons_changed=1
fi
cp -R "$root/assets/icons/hicolor/." "$data/icons/hicolor/"

escaped=$(printf '%s' "$exe" | sed 's/\\/\\\\/g; s/"/\\"/g')
desktop="$data/applications/bloodshot.desktop"
cat > "$desktop" <<EOF
[Desktop Entry]
Type=Application
Version=1.0
Name=BloodShot
Comment=Screenshot tool with markup
Exec="$escaped"
TryExec=$exe
Icon=bloodshot
Terminal=false
Categories=Graphics;Utility;
StartupNotify=true
StartupWMClass=Bloodshot
Actions=Capture;FullScreen;Settings;
[Desktop Action Capture]
Name=Take screenshot
Exec="$escaped" --capture
[Desktop Action FullScreen]
Name=Capture full screen
Exec="$escaped" --full
[Desktop Action Settings]
Name=Settings
Exec="$escaped" --settings
EOF
chmod 644 "$desktop"

if command -v update-desktop-database >/dev/null 2>&1; then
    update-desktop-database "$data/applications" >/dev/null 2>&1 || true
fi
if [ -f "$data/icons/hicolor/index.theme" ] && command -v gtk-update-icon-cache >/dev/null 2>&1; then
    gtk-update-icon-cache -q -t "$data/icons/hicolor" >/dev/null 2>&1 || true
fi

if command -v gio >/dev/null 2>&1; then
    icon_uri="file://$data/icons/hicolor/256x256/apps/bloodshot.png"
    gio set "$exe" metadata::custom-icon "$icon_uri" >/dev/null 2>&1 || true
fi

# GNOME Shell keeps its own icon-theme listing in memory; toggle it briefly so
# a newly installed icon appears without logging out.
refresh_shell_icon_theme() {
    command -v gsettings >/dev/null 2>&1 || return 0
    pgrep -x gnome-shell >/dev/null 2>&1 || return 0
    current=$(gsettings get org.gnome.desktop.interface icon-theme 2>/dev/null | sed "s/^'//; s/'$//")
    [ -n "$current" ] || return 0
    alternate=Adwaita
    if [ "$current" = "Adwaita" ]; then
        alternate=HighContrast
    fi
    gsettings set org.gnome.desktop.interface icon-theme "$alternate" >/dev/null 2>&1 || return 0
    sleep 0.2
    gsettings set org.gnome.desktop.interface icon-theme "$current" >/dev/null 2>&1 || true
}
if [ "$icons_changed" -eq 1 ]; then
    refresh_shell_icon_theme
fi

echo "installed $desktop"
echo "installed icons in $data/icons/hicolor"
