#!/usr/bin/env bash
# Install and configure coturn for RoseWire WebRTC data channels.
#
# Run as root on the bootstrap/TURN VPS after DNS for turn.<realm> points here.
#
# Optional:
#   TURN_SECRET        shared secret for time-limited TURN REST credentials;
#                      generated and printed if omitted
#   TURN_REALM         default: rosewire.network
#   TURN_EXTERNAL_IP   public IPv4 (auto-detected if omitted)
#   TURN_MIN_PORT      default: 49152
#   TURN_MAX_PORT      default: 65535
#
# Put the same TURN_SECRET in /etc/rosewire-control.env. Clients fetch a
# time-limited username/password from the authenticated control API.
set -euo pipefail

if [[ "$(id -u)" -ne 0 ]]; then
  echo "run as root" >&2
  exit 1
fi

TURN_REALM="${TURN_REALM:-rosewire.network}"
TURN_USER_QUOTA="${TURN_USER_QUOTA:-1500}"
TURN_SECRET="${TURN_SECRET:-}"
TURN_EXTERNAL_IP="${TURN_EXTERNAL_IP:-}"
TURN_MIN_PORT="${TURN_MIN_PORT:-49152}"
TURN_MAX_PORT="${TURN_MAX_PORT:-65535}"
GENERATED_SECRET=0

if [[ -z "$TURN_SECRET" ]]; then
  TURN_SECRET="$(openssl rand -hex 32)"
  GENERATED_SECRET=1
fi

if [[ -z "$TURN_EXTERNAL_IP" ]]; then
  TURN_EXTERNAL_IP="$(curl -fsS4 https://api.ipify.org 2>/dev/null || true)"
fi
if [[ -z "$TURN_EXTERNAL_IP" ]]; then
  echo "could not determine public IPv4; set TURN_EXTERNAL_IP" >&2
  exit 1
fi

echo "== installing coturn =="
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq coturn curl openssl

CONF=/etc/turnserver.conf
echo "== writing $CONF =="
cat > "$CONF" <<EOF
# Managed by rosewire scripts/turn-debian.sh
listening-port=3478
tls-listening-port=5349
fingerprint
use-auth-secret
static-auth-secret=$TURN_SECRET
realm=$TURN_REALM
server-name=turn.$TURN_REALM
external-ip=$TURN_EXTERNAL_IP
min-port=$TURN_MIN_PORT
max-port=$TURN_MAX_PORT
no-cli
no-multicast-peers
stale-nonce=600
channel-lifetime=600
permission-lifetime=300
total-quota=2000
user-quota=$TURN_USER_QUOTA

# Do not let TURN be used to probe private/internal networks.
denied-peer-ip=10.0.0.0-10.255.255.255
denied-peer-ip=172.16.0.0-172.31.255.255
denied-peer-ip=192.168.0.0-192.168.255.255
denied-peer-ip=127.0.0.0-127.255.255.255
denied-peer-ip=169.254.0.0-169.254.255.255
denied-peer-ip=::1
denied-peer-ip=fc00::/7
denied-peer-ip=fe80::/10
EOF

CERT="/etc/letsencrypt/live/turn.$TURN_REALM/fullchain.pem"
KEY="/etc/letsencrypt/live/turn.$TURN_REALM/privkey.pem"
if [[ -f "$CERT" && -f "$KEY" ]]; then
  cat >> "$CONF" <<EOF
cert=$CERT
pkey=$KEY
no-tlsv1
no-tlsv1_1
EOF
  echo "TLS certificate found; turns:// enabled on 5349"
else
  echo "no Let's Encrypt certificate at $CERT; UDP/TCP turn:// only"
fi
# The coturn systemd unit runs as the unprivileged turnserver user, so the
# config must be readable by that group.
chown root:turnserver "$CONF"
chmod 640 "$CONF"

# Debian ships coturn disabled by default.
if [[ -f /etc/default/coturn ]]; then
  sed -i 's/^#\?TURNSERVER_ENABLED=.*/TURNSERVER_ENABLED=1/' /etc/default/coturn
fi

echo "== firewall =="
if command -v ufw >/dev/null 2>&1 && ufw status | grep -q 'Status: active'; then
  ufw allow 3478/tcp
  ufw allow 3478/udp
  ufw allow 5349/tcp
  ufw allow 5349/udp
  ufw allow "$TURN_MIN_PORT:$TURN_MAX_PORT/udp"
  ufw reload
else
  echo "ufw is not active; open 3478/tcp+udp, 5349/tcp+udp, $TURN_MIN_PORT:$TURN_MAX_PORT/udp"
fi

echo "== starting coturn =="
systemctl enable coturn
systemctl restart coturn
sleep 1
systemctl --no-pager --lines=8 status coturn || true

echo
echo "TURN endpoint: turn:$TURN_REALM:3478"
if [[ "$GENERATED_SECRET" -eq 1 ]]; then
  echo "TURN secret:   $TURN_SECRET"
  echo "Store this now; it is not recoverable from the config later."
else
  echo "TURN secret:   (provided via TURN_SECRET)"
fi
echo
echo "Add to /etc/rosewire-control.env:"
echo "  TURN_URL=turn:$TURN_REALM:3478"
echo "  TURN_SECRET=<the secret above>"
echo "  TURN_TTL=24h"
echo "Then restart rosewire-control."
