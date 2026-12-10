#!/usr/bin/env bash
set -euo pipefail
ENV_FILE="${ENV_FILE:-/etc/rosewire-control.env}"
RETENTION_DAYS="${RETENTION_DAYS:-90}"
if [[ -z "${DATABASE_URL:-}" ]]; then
  [[ -r "$ENV_FILE" ]] || { echo "cannot read $ENV_FILE" >&2; exit 1; }
  set -a
  # shellcheck disable=SC1090
  source "$ENV_FILE"
  set +a
fi
[[ -n "${DATABASE_URL:-}" ]] || { echo "DATABASE_URL is not set" >&2; exit 1; }
psql "$DATABASE_URL" -v ON_ERROR_STOP=1 -c \
  "DELETE FROM audit_log WHERE created_at < now() - interval '${RETENTION_DAYS} days' AND target NOT IN (SELECT id::text FROM accounts WHERE legal_hold);"
