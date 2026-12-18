#!/bin/bash
# Build PIPLine and put it in the apps menu, for this user only.
# Run it again after moving this folder.
set -e
cd "$(dirname "$0")"
here="$(pwd)"
make
data="${XDG_DATA_HOME:-$HOME/.local/share}"
mkdir -p "$data/applications" "$data/icons/hicolor/512x512/apps"
cp pipline.png "$data/icons/hicolor/512x512/apps/org.rcbus.PIPLine.png"
new="$(mktemp)"
cat > "$new" <<END
[Desktop Entry]
Type=Application
Name=PIPLine
Comment=Copy files to and from a RomWBW CP/M machine
Exec="$here/pipline"
Icon=org.rcbus.PIPLine
Terminal=false
Categories=Utility;
Keywords=CP/M;RCBus;RomWBW;PIP;transfer;serial;
END
install -m 644 "$new" "$data/applications/org.rcbus.PIPLine.desktop"
rm -f "$new"
echo "PIPLine is in the apps menu. It starts $here/pipline"
