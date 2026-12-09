#!/usr/bin/env bash
# Local production health check. Runs from rosewire-health.timer and logs to
# the journal. External alerting should watch the timer/service state.
set -uo pipefail

fail=0
say() { printf '%s\n' "$*"; }
bad() { printf 'FAIL: %s\n' "$*" >&2; fail=1; }

for unit in rosewire-control rosewire-bootstrap coturn nginx rosewire-backup.timer; do
  if systemctl is-active --quiet "$unit"; then
    say "ok: $unit"
  else
    bad "$unit is not active"
  fi
done

if curl -fsS --max-time 8 https://rosewire.network/healthz | grep -q '"ok":true'; then
  say "ok: control health"
else
  bad "control health endpoint failed"
fi

for port in 9448 8443; do
  if timeout 8 openssl s_client -connect "rosewire.network:$port" -servername rosewire.network \
      </dev/null 2>/dev/null | grep -q 'Verify return code: 0'; then
    say "ok: bootstrap TLS $port"
  else
    bad "bootstrap TLS handshake failed on $port"
  fi
done
if timeout 8 openssl s_client -connect rosewire.network:443 -servername rosewire.network \
    -alpn rosewire-bootstrap </dev/null 2>/dev/null | grep -q 'Verify return code: 0'; then
  say "ok: bootstrap TLS 443 ALPN"
else
  bad "bootstrap TLS 443 ALPN handshake failed"
fi

if find /var/backups/rosewire -maxdepth 1 -type f -name 'rosewire-control-*.dump' \
    -mtime -2 2>/dev/null | grep -q .; then
  say "ok: recent database backup"
else
  bad "no database backup from the last 2 days"
fi

used="$(df -P / | awk 'NR==2 {gsub(/%/,"",$5); print $5}')"
if [[ "$used" =~ ^[0-9]+$ ]] && (( used < 90 )); then
  say "ok: root disk ${used}% used"
else
  bad "root disk usage is ${used:-unknown}%"
fi

if (( fail == 0 )); then
  say "RoseWire health check OK"
fi
exit "$fail"
