# AGENTS.md

## Project

RoseWire 2.0 is a Linux-first, C++20 peer-to-peer chat and file-sharing client.
It uses a bootstrap server for discovery/signalling, direct WebRTC/TCP links,
peer/bootstrap relays, TURN support, pairwise E2E sessions, channel manifests,
and an auto gossip mesh for large public rooms.

Current state: **early alpha**. It is not ready for a public launch. A v2
identity/control plane is deployed for testing on `rosewire.network`:
no-email accounts, device-bound login, recovery codes, sessions, key-based
network admin, account-bound bootstrap admission, account-bound direct P2P HELLO,
proof-of-work registration, server-authoritative hosted rooms, durable room
membership/roles, and direct messages. Channels and mesh are still v1. The
latest local TCP-only load test passed with 100 concurrent clients and zero
missing messages. Local hosted-room load tests also passed with 100 clients and
500 messages; a separate 100-client run passed a control-service restart and
post-restart delivery. TCP and direct-WebRTC file-transfer load tests pass, but
high-concurrency TURN, private hosted rooms, broader abuse tooling, packaging,
and public operations are not finished.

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
libdatachannel >= 0.24, libcurl, OpenSSL, and for the GUI: GLFW 3 +
OpenGL 3.3.
The v2 control service needs Go >= 1.26 and PostgreSQL (Docker Compose is in
`deploy/compose.yaml`). It requires `ADMIN_TOKEN`, `SERVICE_TOKEN`, and a real
`RECOVERY_PEPPER` in production.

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

Current C++ suite (9 tests): `selftest`, `nettest`, `relaytest`, `channeltest`,
`bigfiletest`, `channelsharetest`, `meshtest`, `automeshtest`, `dmtest`.

Control-service tests:

```sh
cd services/control && go test ./...
```

`rosewire-accounttest` exercises the C++ account client and needs a running
service:

```sh
ROSEWIRE_ACCOUNT_URL=http://127.0.0.1:8080 ./build/rosewire-accounttest
ROSEWIRE_ACCOUNT_URL=https://rosewire.network ./build/rosewire-hostedroomtest
```

`rosewire-hostednettest` requires `ROOM_HOST_ENTER=1 ROOM_HOST_LEAVE=0` on the
control service plus a local account-bound bootstrap.

The auto-mesh test takes ~10 seconds because bootstrap presence refreshes on a
timer. `automeshtest` now creates a public room and exercises random channel
keys, bootstrap presence, mesh chat, and mesh search.

## Load test

```sh
./build/rosewire-loadtest --clients 100 --messages 5 --wait 90
./build/rosewire-loadtest --clients 50 --messages 1 --webrtc
./build/rosewire-loadtest --hosted --clients 100 --messages 5 --wait 120 \
  --account-url http://127.0.0.1:8080 \
  --hosted-url ws://127.0.0.1:8080/v2/rooms
./build/rosewire-loadtest --webrtc --clients 50 --messages 1 --wait 120
./build/rosewire-transferloadtest --clients 10 --file-size-mb 16 --transport webrtc
./build/rosewire-transferloadtest --clients 4 --file-size-mb 4 --transport turn \
  --turn "$ROSEWIRE_TURN_URL" --turn-user "$ROSEWIRE_TURN_USER" \
  --turn-pass "$ROSEWIRE_TURN_PASS"
```

Default is TCP-only for repeatable local results. The harness starts its own
bootstrap, joins the built-in channel, waits for readiness, sends messages, and
reports delivery, latency percentiles, and RSS. With `--hosted` it registers
one account per client and waits for hosted promotion. Add
`--restart-cmd 'systemctl restart rosewire-control'` to test reconnect and a
second delivery round against the new ephemeral room state. `transferloadtest`
creates a source file, has multiple clients download it concurrently, verifies
hashes, and accepts `--transport tcp|webrtc|turn`.

## Layout

- `src/core/` — framing, crypto, sockets, channel manifests/rosters, file index.
- `src/client/` — network engine, WebRTC/TURN, channels, mesh, hosted-room
  client, account client, auth UI, admin UI, transfers, UI.
- `src/server/` — v1 bootstrap directory, signalling, relay, active presence.
- `src/headless/` — headless peer CLI.
- `services/control/` — Go/PostgreSQL v2 account/session/ban API and hosted-room
  WebSocket hub.
- `deploy/` — development Docker Compose for PostgreSQL + control service.
- `docs/v2/` — v2 architecture decision records.
- `tests/` — integration, file, channel, gossip, account, and load tests.
- `scripts/` — demo, VPS build, coturn deployment.

## Important implementation notes

- **v2 accounts**: no email. Permanent, case-insensitive handles; a stable
  internal account ID; client-held Ed25519 device keys; server-signed device
  certificates; Argon2id passwords; opaque access/refresh tokens stored hashed;
  one-time recovery codes stored as HMAC hashes. The desktop client gates the
  network on account login. Admin endpoints are separate and must never be
  shipped in the client. See `docs/v2/ADR-001-identity.md`.
- **Bootstrap account admission**: when started with `--control-url` and
  `--service-token`, the bootstrap verifies a v2 device certificate plus a
  challenge signature through the control service. `--require-accounts` rejects
  legacy clients. Account handles replace claimed nicknames, and accounts are
  rechecked every 60 seconds so bans close connected clients.
- **P2P account binding**: v2 HELLO carries account ID and device certificate;
  peers verify the control-service signature and use the certified handle.
  Account-bound clients reject unbound peers. The bootstrap broadcasts an
  `AccountBan` notice after its 60-second recheck; connected clients close links
  to the banned peer. Direct links made entirely outside bootstrap can persist.
- **v1/v2 boundary**: channels and mesh still use raw v1 identities. Account
  bans are propagated to connected bootstrap links with an `AccountBan` notice;
  established P2P links not connected through bootstrap may persist.
- **Admin boundary**: network administration is account-key based. The service
  operator sets `ADMIN_KEY` to a device public key; only sessions authenticated
  with that device key get the `admin` capability and see network account
  controls. DB roles do not grant the client menu by themselves. The admin CLI
  still uses `ADMIN_TOKEN`. Never put the admin token in the desktop client.
  Room-owner moderation will use room-scoped roles on the same account model.
- **Ban scope**: banning an account revokes its sessions, blocks the account
  everywhere, and creates exact-IP bans for every IP recorded on its sessions.
  Unbanning removes IP bans sourced from that account. IP bans can affect other
  users behind the same NAT; use the audit log and unban path carefully.
- **Deployed test environment**: `rosewire.network` runs PostgreSQL, nginx/TLS,
  `rosewire-control`, an account-bound `rosewire-bootstrap`, and coturn. The
  control public API is `https://rosewire.network`; admin API is loopback
  `127.0.0.1:8081`. Secrets live in `/etc/rosewire-control.env` and
  `/etc/rosewire-bootstrap.env` on the server; never copy them into the repo.
  The deployed binaries were built from uncommitted local code and are not
  automatically updated by pushing to git.
- **Bootstrap**: the desktop client defaults to TLS at
  `rosewire.network:443`, using a custom ALPN routed by nginx to the bootstrap
  TLS listener; browsers keep using the same port for HTTPS. Direct TLS
  listeners remain on 9448 and 8443. The production bootstrap binds
  loopback-only, so plaintext 9447 is local/legacy only. nginx sends PROXY v1
  for the direct TLS listeners and the bootstrap runs with `--proxy-protocol`.
  Default limits are 2,000 global clients, 20 per IP, 120 attempts/IP/minute,
  and a 20-second registration timeout. The bootstrap
  sees identities, addresses, nicknames, channel metadata, and relay/signalling
  metadata. It must never receive chat/file plaintext.
- **Updates**: signed alpha manifests and raw client binaries are served from
  `https://rosewire.network/updates/alpha/`. The update private key must remain
  offline and must never be committed; its public half is embedded in
  `src/client/update_keys.h`. Use `scripts/release.sh` and follow the release
  section in `README.md`. Clients prompt before downloading and before restart.

- **Identity**: Ed25519 seed is stored in `<config>/identity.key`. Handle changes
  are not identity changes.
- **Sessions**: ephemeral X25519 + Ed25519-signed HELLO, per-direction
  XSalsa20-Poly1305 keys. Relays/TURN see ciphertext.
- **Direct messages**: clicking a peer switches the center chat to that DM and
  sends `DirectChat` over the same pairwise secure link. Incoming DMs increment
  an unread badge, show an in-app toast, and trigger a desktop notification and
  message sound when not actively viewing the conversation. DMs are session-only
  and separate from channel chat.
- **Channels**: signed manifests; public directory on bootstrap; private rooms
  use signed rosters and invite codes. `#RoseWire` is pinned but **not
  auto-joined**; it can be joined/left.
- **File shares**: one share root per channel is persisted in
  `<config>/channel_shares.conf`. Channel search and peer browsing are scoped to
  the selected channel. Account-bound v2 clients are channel-share only and do
  not expose the legacy global `--share` index. Transfers are direct P2P/TURN.
- **Account identity**: account-bound clients use the certified account handle;
  local nickname editing and re-registration are disabled. Duplicate Register
  messages are rejected without dropping an authenticated connection.
- **Hosted rooms**: account-bound public channels keep a lightweight room-control
  WebSocket at `/v2/rooms/{channelId}/ws` even while P2P. The server owns the
  mode and publishes versioned `room_state` (sequence, epoch, epoch salt,
  online count, active member snapshot). It promotes at `ROOM_HOST_ENTER=30`
  and demotes at `ROOM_HOST_LEAVE=24`; clients never choose transport mode
  locally. The hub verifies device certificate + challenge, enforces current
  membership on every hosted message, rechecks account/device/IP status every
  30 seconds, and fans out epoch-key-sealed ciphertext. Hosted rooms are
  ephemeral: state, sequence, and epoch salts live in memory only, messages are
  not persisted or replayed, and a room disappears when its last member leaves.
  Durable channel membership/roles stay in PostgreSQL. Room owners/moderators
  use Channel Settings in the C++ client to ban/unban members and change roles.
  Private channels remain P2P.
- **Mesh**: fallback/P2P mode above 32 online room members; 12 neighbors,
  fanout 6, TTL 8. Up to four active mesh rooms; a fifth pauses the oldest.
  Paused rooms require explicit activation. Auto-discovery is capped at 32
  outbound peers using a symmetric pair hash; explicit file requests add
  on-demand peers.
- **Mesh keys**: random creator/admin-signed channel keys distributed pairwise,
  with a channel-ID-derived fallback only for the built-in room. Keys/epochs
  persist in `channels.bin`; private removals/leaves rotate the key and notify
  remaining members, and reconnecting members always request the current key.
  Recovery when every key holder is offline is not automatic: an admin can
  rotate explicitly, which invalidates access to old history.
- **Mesh search**: encrypted query → bootstrap fan-out → encrypted results.
- **Anti-entropy**: recent-message digests every five seconds; missing messages
  are replayed by ID. Not yet tested under real packet loss.
- **Backups and health**: `scripts/backup-rosewire.sh` writes compressed
  `pg_dump` files under `/var/backups/rosewire`;
  `deploy/systemd/rosewire-backup.timer` runs it nightly.
  `deploy/systemd/rosewire-health.timer` runs `scripts/health-rosewire.sh`
  every five minutes. The loopback admin listener exposes `/metrics` with
  uptime and account counts. Keep backups and credentials out of the
  repository.
- **TURN**: production clients fetch time-limited credentials from
  `GET /v2/turn-credentials`; the control service derives them from
  `TURN_URL`/`TURN_SECRET` with coturn's HMAC-SHA1 REST scheme. Manual
  `--turn`/`--turn-user`/`--turn-pass`, env vars, and `<config>/turn.conf` remain
  for local/legacy tools. Relayed WebRTC is rate-limited to keep TURN/SCTP
  stable.

## Known gaps

- A Windows x86-64 cross-build exists and passes Wine
  bootstrap/headless/GUI/TLS smoke tests; physical Windows, installer, and code
  signing are not done.
- `rosewire-headless` is still v1 and cannot authenticate to an
  account-bound bootstrap.
- Hosted rooms are ephemeral and durable membership/roles are implemented, but
  active presence is still connection-based. Private hosted rooms, content
  moderation, donation privileges, ASN-level abuse controls, and broader
  automated signup tooling are not implemented yet.
- Inbound P2P connection budgeting is incomplete; bootstrap-side global/per-IP
  limits are in place.
- No 100-client WebRTC/TURN load test. TCP and direct-WebRTC concurrent
  transfers pass; high-concurrency TURN still shows relay/link failures in the
  single-process harness.
- No public-launch legal/privacy/abuse docs, packaging, code signing, or
  external alerting.
- No moderation beyond local block/mute; public rooms are cooperative.
- Old `README` may contain details that move to `docs/`; keep user-facing docs
  honest and current.
