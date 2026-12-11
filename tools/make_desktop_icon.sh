#!/bin/bash
# Put a double-clickable "djAI.app" on the Desktop (macOS) that opens the djAI
# installer GUI with the djAI icon. Re-runnable: it overwrites the previous one.
#
# The app bundle it creates holds this machine's repo path and python; nothing
# machine-specific is stored in the repo. Run it again after moving the repo.
#
# First screen-cast use: grant Screen Recording to "djAI" in
#   System Settings > Privacy & Security > Screen Recording.
set -eu

REPO="$(cd "$(dirname "$0")/.." && pwd)"
GUI="$REPO/installer/djai_installer.py"
ICON_SRC="$REPO/installer/assets/djai_icon.png"
PY="$(command -v python3 || echo /usr/bin/python3)"
APP="$HOME/Desktop/djAI.app"

[ -f "$GUI" ] || { echo "error: $GUI not found — run this from inside the repo." >&2; exit 1; }

rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"

cat > "$APP/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>CFBundleName</key><string>djAI</string>
  <key>CFBundleDisplayName</key><string>djAI</string>
  <key>CFBundleIdentifier</key><string>com.djai.installer</string>
  <key>CFBundleVersion</key><string>1.0</string>
  <key>CFBundleShortVersionString</key><string>1.0</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleExecutable</key><string>djAI</string>
  <key>CFBundleIconFile</key><string>djAI</string>
  <key>NSHighResolutionCapable</key><true/>
  <key>LSMinimumSystemVersion</key><string>10.13</string>
</dict></plist>
PLIST

# Launcher: cd into the repo and run the GUI with this machine's python.
cat > "$APP/Contents/MacOS/djAI" <<LAUNCH
#!/bin/bash
cd "$REPO"
exec "$PY" "installer/djai_installer.py"
LAUNCH
chmod +x "$APP/Contents/MacOS/djAI"

# Icon (png -> icns). Non-fatal if it fails; the app still runs.
if [ -f "$ICON_SRC" ]; then
  sips -s format icns "$ICON_SRC" --out "$APP/Contents/Resources/djAI.icns" >/dev/null 2>&1 || true
fi

# Nudge Finder/LaunchServices to pick up the new bundle + icon.
touch "$APP"
/usr/bin/touch "$APP/Contents/Info.plist" 2>/dev/null || true

echo "Created: $APP"
echo "Double-click it on the Desktop to launch djAI."
echo "For the screen-cast feature, grant Screen Recording to \"djAI\" once in"
echo "System Settings > Privacy & Security > Screen Recording."
