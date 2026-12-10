#!/usr/bin/env bash
# Build a manually-signed alpha update set and print the deployment commands.
#
# Usage:
#   scripts/release.sh <version> "<release notes>" [output-dir]
#
# Required environment:
#   UPDATE_PRIVATE_KEY  offline Ed25519 private key (64 bytes as hex)
#   UPDATE_PUBLIC_KEY   matching public key (32 bytes as hex)
#
# Optional:
#   LINUX_BIN  default build/rosewire
#   WIN_BIN    default build-windows/rosewire.exe
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
VERSION="${1:?usage: release.sh <version> <release notes> [output-dir]}"
NOTES="${2:?usage: release.sh <version> <release notes> [output-dir]}"
OUT="${3:-$ROOT/dist/updates/alpha}"
LINUX_BIN="${LINUX_BIN:-$ROOT/build/rosewire}"
WIN_BIN="${WIN_BIN:-$ROOT/build-windows/rosewire.exe}"
LINUX_HEADLESS="${LINUX_HEADLESS:-$ROOT/build/rosewire-headless}"
LINUX_BOOTSTRAP="${LINUX_BOOTSTRAP:-$ROOT/build/rosewire-bootstrap}"
WIN_HEADLESS="${WIN_HEADLESS:-$ROOT/build-windows/rosewire-headless.exe}"
WIN_BOOTSTRAP="${WIN_BOOTSTRAP:-$ROOT/build-windows/rosewire-bootstrap.exe}"
WIN_CACERT="${WIN_CACERT:-$ROOT/build-windows/cacert.pem}"
UPDATE_PRIVATE_KEY="${UPDATE_PRIVATE_KEY:-$HOME/.config/rosewire/update/private.key}"
UPDATE_PUBLIC_KEY="${UPDATE_PUBLIC_KEY:-$HOME/.config/rosewire/update/public.key}"
SIGN_TOOL="$ROOT/build/rosewire-update-sign"

[[ "$VERSION" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || {
  echo "version must look like 0.1.1" >&2
  exit 2
}
[[ -f "$LINUX_BIN" ]] || { echo "missing $LINUX_BIN" >&2; exit 1; }
[[ -f "$WIN_BIN" ]] || { echo "missing $WIN_BIN" >&2; exit 1; }
[[ -f "$UPDATE_PRIVATE_KEY" ]] || { echo "missing $UPDATE_PRIVATE_KEY" >&2; exit 1; }
[[ -f "$UPDATE_PUBLIC_KEY" ]] || { echo "missing $UPDATE_PUBLIC_KEY" >&2; exit 1; }

mkdir -p "$ROOT/build" "$OUT" "$ROOT/dist/tmp"
go build -o "$SIGN_TOOL" "$ROOT/tools/update-sign/main.go"

LINUX_RAW="$OUT/rosewire-$VERSION-linux-x86_64"
WIN_RAW="$OUT/rosewire-$VERSION-windows-x86_64.exe"
LINUX_TAR="$OUT/rosewire-$VERSION-linux-x86_64.tar.gz"
WIN_ZIP="$OUT/rosewire-$VERSION-windows-x86_64.zip"
MANIFEST="$OUT/manifest.json"
SIGNATURE="$OUT/manifest.json.sig"

install -m 0755 "$LINUX_BIN" "$LINUX_RAW"
install -m 0755 "$WIN_BIN" "$WIN_RAW"

# Human-facing Linux archive.
STAGE="$ROOT/dist/tmp/linux"
rm -rf "$STAGE"
mkdir -p "$STAGE"
cp "$LINUX_BIN" "$STAGE/rosewire"
[[ -f "$LINUX_HEADLESS" ]] && cp "$LINUX_HEADLESS" "$STAGE/rosewire-headless"
[[ -f "$LINUX_BOOTSTRAP" ]] && cp "$LINUX_BOOTSTRAP" "$STAGE/rosewire-bootstrap"
cat > "$STAGE/README.txt" <<TXT
RoseWire $VERSION (alpha)
This is an unsigned early-alpha Linux build. Run ./rosewire to start.
Keep the binaries in a user-writable directory if you want automatic updates.
TXT
tar -czf "$LINUX_TAR" -C "$STAGE" .

# Human-facing Windows archive.
STAGE="$ROOT/dist/tmp/windows"
rm -rf "$STAGE"
mkdir -p "$STAGE"
cp "$WIN_BIN" "$STAGE/rosewire.exe"
[[ -f "$WIN_HEADLESS" ]] && cp "$WIN_HEADLESS" "$STAGE/rosewire-headless.exe"
[[ -f "$WIN_BOOTSTRAP" ]] && cp "$WIN_BOOTSTRAP" "$STAGE/rosewire-bootstrap.exe"
[[ -f "$WIN_CACERT" ]] && cp "$WIN_CACERT" "$STAGE/cacert.pem"
cat > "$STAGE/README-WINDOWS.txt" <<TXT
RoseWire $VERSION (alpha)
This is an unsigned early-alpha Windows build. Run rosewire.exe to start.
Windows may show a SmartScreen warning. Keep the files together in a writable
folder if you want automatic updates.
TXT
python3 - "$STAGE" "$WIN_ZIP" <<'PY'
import os, sys, zipfile
stage, out = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(out, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    for name in sorted(os.listdir(stage)):
        path = os.path.join(stage, name)
        if os.path.isfile(path):
            z.write(path, arcname=name)
PY

python3 - "$VERSION" "$NOTES" "$LINUX_RAW" "$WIN_RAW" "$LINUX_TAR" "$WIN_ZIP" "$MANIFEST" <<'PY'
import hashlib, json, os, sys, datetime
version, notes, linux_raw, win_raw, linux_tar, win_zip, manifest_path = sys.argv[1:]
def info(path):
    data = open(path, "rb").read()
    return {"url": "https://rosewire.network/updates/alpha/" + os.path.basename(path),
            "sha256": hashlib.sha256(data).hexdigest(), "size": len(data)}
payload = {
    "channel": "alpha",
    "version": version,
    "published_at": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
    "notes": notes,
    "platforms": {
        "linux-x86_64": {**info(linux_raw), "archive_url": "https://rosewire.network/updates/alpha/" + os.path.basename(linux_tar)},
        "windows-x86_64": {**info(win_raw), "archive_url": "https://rosewire.network/updates/alpha/" + os.path.basename(win_zip)},
    },
}
with open(manifest_path, "w", encoding="utf-8") as f:
    json.dump(payload, f, indent=2, ensure_ascii=False)
    f.write("\n")
PY

"$SIGN_TOOL" sign "$MANIFEST" "$UPDATE_PRIVATE_KEY" "$SIGNATURE"
"$SIGN_TOOL" verify "$MANIFEST" "$SIGNATURE" "$UPDATE_PUBLIC_KEY"
rm -rf "$ROOT/dist/tmp"

echo
echo "Release files are in: $OUT"
ls -lh "$OUT"
echo
echo "Deploy with:"
echo "  sshm exec RoseWire 'install -d -m 0755 /var/www/rosewire/updates/alpha'"
echo "  sshm push '$OUT' RoseWire:/var/www/rosewire/updates/alpha"
echo "  curl -fsS https://rosewire.network/updates/alpha/manifest.json"
