#!/usr/bin/env bash
# Back up the RoseWire control database. Intended for the production host.
#
# Environment:
#   BACKUP_DIR       default /var/backups/rosewire
#   RETENTION_DAYS   default 14
#   ENV_FILE         default /etc/rosewire-control.env
set -euo pipefail

ENV_FILE="${ENV_FILE:-/etc/rosewire-control.env}"
BACKUP_DIR="${BACKUP_DIR:-/var/backups/rosewire}"
RETENTION_DAYS="${RETENTION_DAYS:-14}"

if [[ ! -r "$ENV_FILE" ]]; then
  echo "cannot read $ENV_FILE" >&2
  exit 1
fi
set -a
# shellcheck disable=SC1090
source "$ENV_FILE"
set +a

if [[ -z "${DATABASE_URL:-}" ]]; then
  echo "DATABASE_URL is not set in $ENV_FILE" >&2
  exit 1
fi

install -d -m 0700 -o root -g root "$BACKUP_DIR"
stamp="$(date -u +%Y%m%dT%H%M%SZ)"
out="$BACKUP_DIR/rosewire-control-$stamp.dump"
tmp="$out.tmp"
umask 077
pg_dump --format=custom --no-owner --no-privileges --file="$tmp" "$DATABASE_URL"
mv "$tmp" "$out"
chmod 0600 "$out"
find "$BACKUP_DIR" -type f -name 'rosewire-control-*.dump' -mtime "+$RETENTION_DAYS" -delete
echo "backup: $out"
