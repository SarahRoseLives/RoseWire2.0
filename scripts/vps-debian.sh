#!/usr/bin/env bash
# Build RoseWire's headless peer + bootstrap on Debian 13 (trixie).
# Run as root. Usage: ./scripts/vps-debian.sh [/path/to/rosewire-src]
set -euo pipefail

if [[ "$(id -u)" -ne 0 ]]; then
  echo "run as root" >&2
  exit 1
fi

SRC="${1:-/root/rosewire}"
LDC_VERSION="${LDC_VERSION:-v0.24.0}"
LDC_DIR="/opt/libdatachannel"

echo "== installing build dependencies =="
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq git cmake ninja-build build-essential pkg-config \
  libssl-dev libsodium-dev libcurl4-openssl-dev

echo "== ensuring swap (small VPS) =="
if ! swapon --show | grep -q .; then
  if [[ ! -f /swapfile ]]; then
    fallocate -l 2G /swapfile
    chmod 600 /swapfile
    mkswap /swapfile >/dev/null
  fi
  swapon /swapfile
  echo "swap enabled"
fi

if ! ldconfig -p | grep -q 'libdatachannel\.so'; then
  echo "== building libdatachannel $LDC_VERSION (data channels only) =="
  rm -rf "$LDC_DIR"
  git clone --depth 1 --recursive --shallow-submodules --branch "$LDC_VERSION" \
    https://github.com/paullouisageneau/libdatachannel.git "$LDC_DIR"
  cmake -S "$LDC_DIR" -B "$LDC_DIR/build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_SHARED_LIBS=ON \
    -DNO_MEDIA=ON -DNO_WEBSOCKET=ON -DNO_EXAMPLES=ON -DNO_TESTS=ON \
    -DUSE_GNUTLS=OFF -DUSE_NICE=OFF
  cmake --build "$LDC_DIR/build" -j1
  cmake --install "$LDC_DIR/build"
  ldconfig
else
  echo "== libdatachannel already installed =="
fi

echo "== building RoseWire (no GUI) =="
cmake -S "$SRC" -B "$SRC/build" -G Ninja \
  -DROSEWIRE_BUILD_GUI=OFF -DCMAKE_BUILD_TYPE=Release
cmake --build "$SRC/build" --target rosewire-bootstrap rosewire-headless -j1

cat <<EOF

Built:
  $SRC/build/rosewire-bootstrap
  $SRC/build/rosewire-headless

Suggested firewall for the bootstrap + a public test peer:
  ufw allow 9447/tcp
  ufw allow 50000:50100/udp

Run the bootstrap (account service optional for legacy clients):
  $SRC/build/rosewire-bootstrap --port 9447

To enforce v2 accounts, add:
  --control-url http://127.0.0.1:8080 --service-token '\$SERVICE_TOKEN' --require-accounts

Optional public test peer (shares /srv/rosewire/share):
  $SRC/build/rosewire-headless --bootstrap 127.0.0.1:9447 --nick vpspeer \\
    --share /srv/rosewire/share --downloads /srv/rosewire/dl \\
    --config /srv/rosewire/cfg --stun none --rtc-ports 50000-50100 \\
    --webrtc-only --seconds 3600
EOF
