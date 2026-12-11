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
PY="$(command -v python3 || echo /usr/bin/python3)"
APP="$HOME/Desktop/djAI.app"

# Icon source: prefer the high-res djAI sharkskin wallpaper for a crisp icon,
# fall back to the small app-icon png.
ICON_SRC=""
for c in "$REPO/installer/assets/djai_icon.png" \
         "$REPO/installer/payload/bg/djai_sharkskin_3d.jpg" \
         "$REPO/mods/mods/analog-menu/wallpapers/djai_sharkskin_3d.jpg" \
         "$REPO/installer/payload/bg/djai_sharkskin.jpg" \
         "$REPO/installer/assets/djai_icon.png"; do
    [ -f "$c" ] && { ICON_SRC="$c"; break; }
done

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
# NOTE: do NOT 'exec' python here. If we exec, this bundle executable is replaced
# by the python binary and macOS loses the djAI.app identity -- screen-recording
# then shows up as a bare "python3.12" (with a "?" icon) instead of "djAI". By
# staying alive as the bundle's main process, macOS attributes the app (and the
# screen cast's child processes) to djAI.
cat > "$APP/Contents/MacOS/djAI" <<LAUNCH
#!/bin/bash
cd "$REPO"
"$PY" "installer/djai_installer.py"
LAUNCH
chmod +x "$APP/Contents/MacOS/djAI"

# Icon: build a proper macOS squircle (rounded square with a safe-area margin)
# so it looks native in the Dock -- macOS does NOT round icons for you. Uses PIL
# + iconutil; falls back to a plain square via sips if PIL is unavailable.
ICNS="$APP/Contents/Resources/djAI.icns"
if [ -n "$ICON_SRC" ] && "$PY" -c "import PIL" >/dev/null 2>&1; then
  ICONSET="$(mktemp -d)/djAI.iconset"; mkdir -p "$ICONSET"
  "$PY" - "$ICON_SRC" "$ICONSET" <<'PYICON'
import sys
from PIL import Image, ImageDraw
src_path, iconset = sys.argv[1], sys.argv[2]
raw = Image.open(src_path)
SIZE = 1024
if raw.mode == "RGBA":                         # ready-made rounded icon: use as is,
    canvas = raw.resize((SIZE, SIZE), Image.LANCZOS)   # same picture as the running app
    for px in (16, 32, 128, 256, 512):
        canvas.resize((px, px), Image.LANCZOS).save(f"{iconset}/icon_{px}x{px}.png")
        canvas.resize((px*2, px*2), Image.LANCZOS).save(f"{iconset}/icon_{px}x{px}@2x.png")
    sys.exit(0)
im = raw.convert("RGB")
w, h = im.size
s = min(w, h)                                  # center square crop
im = im.crop(((w-s)//2, (h-s)//2, (w-s)//2+s, (h-s)//2+s))
SIZE, INSET, R = 1024, 100, 185                # macOS-ish safe area + squircle
content = SIZE - 2*INSET
im = im.resize((content, content), Image.LANCZOS)
mask = Image.new("L", (content, content), 0)
ImageDraw.Draw(mask).rounded_rectangle([0, 0, content-1, content-1], radius=R, fill=255)
canvas = Image.new("RGBA", (SIZE, SIZE), (0, 0, 0, 0))
canvas.paste(im, (INSET, INSET), mask)
for px in (16, 32, 128, 256, 512):
    canvas.resize((px, px), Image.LANCZOS).save(f"{iconset}/icon_{px}x{px}.png")
    canvas.resize((px*2, px*2), Image.LANCZOS).save(f"{iconset}/icon_{px}x{px}@2x.png")
PYICON
  iconutil -c icns "$ICONSET" -o "$ICNS" >/dev/null 2>&1 || true
  rm -rf "$(dirname "$ICONSET")"
fi
# Fallback (or if PIL route produced nothing): plain square icns.
[ -f "$ICNS" ] || { [ -n "$ICON_SRC" ] && sips -s format icns "$ICON_SRC" --out "$ICNS" >/dev/null 2>&1 || true; }

# Nudge Finder/LaunchServices to pick up the new bundle + icon.
touch "$APP"
/usr/bin/touch "$APP/Contents/Info.plist" 2>/dev/null || true

echo "Created: $APP"
echo "Double-click it on the Desktop to launch djAI."
echo "For the screen-cast feature, grant Screen Recording to \"djAI\" once in"
echo "System Settings > Privacy & Security > Screen Recording."
