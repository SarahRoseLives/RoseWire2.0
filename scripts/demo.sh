#!/usr/bin/env bash
# Launch a small two-peer RoseWire swarm for local testing.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PORT="${1:-9447}"
WORK="$(mktemp -d "${TMPDIR:-/tmp}/rosewire-demo.XXXXXX")"

if [[ ! -x "$ROOT/build/rosewire" || ! -x "$ROOT/build/rosewire-bootstrap" ]]; then
  echo "Build first: cmake -S . -B build -G Ninja && cmake --build build" >&2
  exit 1
fi

mkdir -p \
  "$WORK/alice/share/ambient_tapes" \
  "$WORK/alice/downloads" "$WORK/alice/config" \
  "$WORK/bob/share/breakbeats" \
  "$WORK/bob/downloads" "$WORK/bob/config"

printf 'field recording from alice\n' > "$WORK/alice/share/ambient_tapes/kyoto_rain.flac"
printf 'amen break from bob\n' > "$WORK/bob/share/breakbeats/amen_172.wav"

PIDS=()
cleanup() {
  for pid in "${PIDS[@]:-}"; do
    kill "$pid" 2>/dev/null || true
  done
  rm -rf "$WORK"
}
trap cleanup EXIT INT TERM

"$ROOT/build/rosewire-bootstrap" --port "$PORT" &
PIDS+=("$!")
sleep 0.4

"$ROOT/build/rosewire" \
  --bootstrap "127.0.0.1:$PORT" \
  --share "$WORK/alice/share" \
  --downloads "$WORK/alice/downloads" \
  --config "$WORK/alice/config" \
  --nick alice &
PIDS+=("$!")

sleep 0.6

"$ROOT/build/rosewire" \
  --bootstrap "127.0.0.1:$PORT" \
  --share "$WORK/bob/share" \
  --downloads "$WORK/bob/downloads" \
  --config "$WORK/bob/config" \
  --nick bob &
PIDS+=("$!")

echo "RoseWire demo on port $PORT (workspace: $WORK)"
echo "Close both client windows or press Ctrl+C here to stop."
wait
