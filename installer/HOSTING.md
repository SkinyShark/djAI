# Hosting the helper binaries (maintainer runbook)

The djAI app ships only itself + a Python runtime. The helper binaries
(`adb`, `ffmpeg`, optional `ffplay`, `toolya`) are downloaded + SHA-256-verified
on first use into a per-user bin dir (see `installer/deps.py`). `adb` comes from
Google's official platform-tools (already pinned). The rest are hosted as release
assets on `SkinyShark/djAI` so we control the version and the hash.

Target for v1: **macOS arm64** (Apple Silicon).

## 1. toolya — publish the AGPL source first (required)

`toolya` is grom-labs' code (`github.com/grom-labs/toolya`, **AGPL-3.0**) with a
local `autoroot` commit. Distributing the binary obliges us to publish the
*corresponding source*. Before hosting the binary:

1. Create **`SkinyShark/toolya`** (public) from the local source, keeping
   grom-labs' copyright + `LICENSE`, adding the autoroot commit on top. Rewrite
   authorship to `SkinyShark`, `TZ=UTC`, scrub personal paths/names (same
   anonymity bar as the fork).
2. The clean binary is built with path remapping so no username is embedded:
   ```
   RUSTFLAGS="--remap-path-prefix=$HOME=/build --remap-path-prefix=<src>=/src/toolya -C strip=symbols" \
     cargo build --release
   ```
   Verify no home path leaked: `strings -a toolya | grep -iE '/Users/[^/]+|/home/[^/]+|"$(whoami)"'` → 0.
   It lives at `tools/bin/toolya` (gitignored).

## 2. Stage the binaries (arm64)

Put these into a staging dir (any that apply):

| file                 | source                                                    |
|----------------------|-----------------------------------------------------------|
| `toolya`             | `tools/bin/toolya` (clean rebuild, §1)                    |
| `ffmpeg`             | **not hosted by us any more** — `installer/deps.py` pins the ffmpeg-static project's release `b6.1.1` (macOS arm64/x64, Windows x64) by SHA-256 and the app downloads it from there on first use |
| `ffplay` (optional)  | static arm64 w/ SDL — only if you want the native window; else the app uses the browser viewer |
| `libusb-1.0.0.dylib` (optional) | normally bundled in the app with pyusb; host only if needed |

Ad-hoc sign each Mach-O: `codesign -s - --force <file>`.

## 3. Publish + pin

```
tools/host_deps.sh <staging-dir>            # asks before publishing; SkinyShark only
```
It computes each sha256, creates/updates the `deps-macos-arm64-v1` release,
uploads the assets, and prints the `url`/`sha256` lines. Paste them into the
matching entries of `DEPS[('darwin','arm64')]` in `installer/deps.py`, then
commit. `can_install()` turns `True` for those components and the app starts
downloading them automatically.

## 4. Verify end-to-end

On a clean machine (nothing on PATH):
```
python installer/deps.py check     # required: adb/ffmpeg/toolya -> get
python installer/deps.py get       # downloads + verifies all required
python installer/deps.py check     # -> ok
```

## Later: the app itself

PyInstaller → `djAI.app` → `.dmg`, published as a GitHub Release on
`SkinyShark/djAI` (then a Windows build). Those steps are tracked separately.
