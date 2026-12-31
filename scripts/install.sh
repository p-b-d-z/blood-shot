#!/bin/sh
# Install BloodShot for the current user:
#   ~/.local/bin/bloodshot, Blood Mono + OpenMono + licenses, hicolor icons, launcher,
#   and an XDG autostart entry that starts hidden in the system tray (--tray).
# Usage: scripts/install.sh [--no-autostart]
set -eu
cd "$(dirname "$0")/.."

want_autostart=1
for arg in "$@"; do
    case "$arg" in
        --no-autostart) want_autostart=0 ;;
        *) echo "usage: scripts/install.sh [--no-autostart]" >&2; exit 2 ;;
    esac
done

if [ ! -x dist/bloodshot ]; then
    echo "dist/bloodshot is missing; running scripts/build.sh first"
    sh scripts/build.sh
fi

BIN="${HOME}/.local/bin"
DATA="${XDG_DATA_HOME:-$HOME/.local/share}/bloodshot"
mkdir -p "$BIN" "$DATA/assets"
# Replace atomically so an already-running instance keeps its old inode instead of
# failing the copy with ETXTBSY.
cp dist/bloodshot "$BIN/.bloodshot.new.$$"
chmod 755 "$BIN/.bloodshot.new.$$"
mv -f "$BIN/.bloodshot.new.$$" "$BIN/bloodshot"
cp assets/BloodMono.ttf assets/OpenMono-Regular.ttf assets/LICENSE-Blood-Mono.txt assets/LICENSE-OpenMono.txt assets/LICENSE-Blood-Icons.txt assets/NOTICE-Blood-Icons.txt "$DATA/assets/"
sh scripts/install-desktop.sh "$BIN/bloodshot"

if [ "$want_autostart" -eq 1 ]; then
    cfg="${XDG_CONFIG_HOME:-$HOME/.config}"
    mkdir -p "$cfg/autostart"
    autostart="$cfg/autostart/bloodshot.desktop"
    cat > "$autostart" <<EOF
[Desktop Entry]
Type=Application
Version=1.0
Name=BloodShot
Comment=Screenshot tool with markup
Exec="$BIN/bloodshot" --tray
TryExec=$BIN/bloodshot
Icon=bloodshot
Terminal=false
Categories=Graphics;Utility;
X-GNOME-Autostart-enabled=true
StartupNotify=false
EOF
    chmod 644 "$autostart"
    echo "installed autostart entry $autostart"
fi

echo "installed $BIN/bloodshot"
echo "Blood Mono, OpenMono and licenses copied to $DATA/assets"
echo "Run '$BIN/bloodshot' to open the viewer, or '$BIN/bloodshot --tray' to start hidden in the tray."
