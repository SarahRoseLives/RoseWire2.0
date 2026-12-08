# AGENTS.md

## Project

RoseWire 2.0 is a Linux-first, C++20 peer-to-peer chat and file-sharing client.
It uses a bootstrap server for discovery/signalling, direct WebRTC/TCP links,
peer/bootstrap relays, TURN support, pairwise E2E sessions, channel manifests,
and an auto gossip mesh for large public rooms.

Current state: **early alpha**. It is not ready for a public launch. The latest
local TCP-only load test passed with 100 concurrent clients and zero missing
messages, but WebRTC/TURN, file-transfer load, abuse controls, packaging, and
public operations are not finished.

## Ground rules

- Keep the old `github.com/SarahRoseLives/RoseWire` repository untouched. This
  project pushes only to the private `RoseWire2.0` repository via the
  `rosewire2` remote.
- Never commit build output, local launch scripts, configs, identities, TURN
  credentials, `.github/` leftovers, or other secrets.
- Run the full test suite after protocol/networking changes.
- Prefer existing patterns and dependencies. Keep changes focused.
- Protocol message changes affect both client and bootstrap. Update tests and
  document compatibility implications.
- Preserve application-layer E2E: relays/bootstrap/TURN must not receive
  plaintext chat or file payloads.

## Build

Linux dependencies: CMake >= 3.20, Ninja/Make, C++20 compiler, libsodium,
libdatachannel >= 0.24, and for the GUI: GLFW 3 + OpenGL 3.3.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build
```

Headless/server only:

```sh
cmake -S . -B build -G Ninja -DROSEWIRE_BUILD_GUI=OFF -DCMAKE_BUILD_TYPE=Release
cmake --build build --target rosewire-bootstrap rosewire-headless
```

## Test

```sh
ctest --test-dir build --output-on-failure
```

Current suite (8 tests): `selftest`, `nettest`, `relaytest`, `channeltest`,
`bigfiletest`, `channelsharetest`, `meshtest`, `automeshtest`.

The auto-mesh test takes ~10 seconds because bootstrap presence refreshes on a
timer. `automeshtest` now creates a public room and exercises random channel
keys, bootstrap presence, mesh chat, and mesh search.

## Load test

```sh
./build/rosewire-loadtest --clients 100 --messages 5 --wait 90
./build/rosewire-loadtest --clients 50 --messages 1 --webrtc
```

Default is TCP-only for repeatable local results. The harness starts its own
bootstrap, joins the built-in channel, waits for readiness, sends messages, and
reports delivery, latency percentiles, and RSS.

## Layout

- `src/core/` — framing, crypto, sockets, channel manifests/rosters, file index.
- `src/client/` — network engine, WebRTC/TURN, channels, mesh, transfers, UI.
- `src/server/` — bootstrap directory, signalling, relay, active presence.
- `src/headless/` — headless peer CLI.
- `tests/` — integration, file, channel, gossip, and load tests.
- `scripts/` — demo, VPS build, coturn deployment.

## Important implementation notes

- **Bootstrap** is a single TCP server at `rosewire.network:9447` by default. It
  sees identities, addresses, nicknames, channel metadata, and relay/signalling
  metadata. It must never receive chat/file plaintext.
- **Identity**: Ed25519 seed is stored in `<config>/identity.key`. Handle changes
  are not identity changes.
- **Sessions**: ephemeral X25519 + Ed25519-signed HELLO, per-direction
  XSalsa20-Poly1305 keys. Relays/TURN see ciphertext.
- **Channels**: signed manifests; public directory on bootstrap; private rooms
  use signed rosters and invite codes. `#RoseWire` is pinned but **not
  auto-joined**; it can be joined/left.
- **File shares**: one share root per channel is persisted in
  `<config>/channel_shares.conf`. Channel search and peer browsing are scoped to
  the selected channel. Transfers are direct P2P/TURN.
- **Mesh**: auto-switches above 32 online room members; 12 neighbors, fanout 6,
  TTL 8. Up to four active mesh rooms; a fifth pauses the oldest. Paused rooms
  require explicit activation. Auto-discovery is capped at 32 outbound peers
  using a symmetric pair hash; explicit file requests add on-demand peers.
- **Mesh keys**: random creator-signed channel keys distributed pairwise, with
  a channel-ID-derived fallback for built-in/legacy rooms. Epoch persistence,
  rotation, and recovery when all key holders are offline are unfinished.
- **Mesh search**: encrypted query → bootstrap fan-out → encrypted results.
- **Anti-entropy**: recent-message digests every five seconds; missing messages
  are replayed by ID. Not yet tested under real packet loss.
- **TURN**: `--turn`, `--turn-user`, `--turn-pass`; env vars and
  `<config>/turn.conf` are supported. Relayed WebRTC is rate-limited to keep
  TURN/SCTP stable.

## Known gaps

- No Windows client/build yet.
- Inbound connection budget is incomplete.
- No live WebRTC/TURN 100-client load test or concurrent file-transfer load test.
- No public-launch legal/privacy/abuse docs, packaging, code signing, TLS
  bootstrap, or operational monitoring.
- No moderation beyond local block/mute; public rooms are cooperative.
- Old `README` may contain details that move to `docs/`; keep user-facing docs
  honest and current.
