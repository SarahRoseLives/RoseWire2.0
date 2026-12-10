# RoseWire 2.0

RoseWire is a peer-to-peer chat and file-sharing network. A bootstrap server
provides discovery, WebRTC signalling, and a last-resort relay. Chat and file
data are end-to-end encrypted between peers. Direct connections use
WebRTC/ICE, TCP, or TURN; relays only see ciphertext.

The desktop client is C++20 + Dear ImGui. A headless peer is included for
servers, testing, and NAT/load experiments.

> **Status: early alpha.** Linux first; a Windows x86-64 cross-build is now
> tested under Wine. A v2 identity/control plane is deployed
> for testing at `https://rosewire.network`: no-email accounts, device-bound
> login, recovery codes, sessions, bans, account-bound bootstrap/P2P admission,
> and key-identified in-client admin. Account-bound public channels
> automatically promote to hosted WebSocket rooms above 30 active users and
> return to P2P below 24. Hosted rooms are live-only: they relay encrypted chat
> while members are present and do not keep message history. Durable room
> membership/roles and Room Owner controls are in the C++ client. Registration
> has proof-of-work, open/closed registration modes, and per-IP/account quotas.
> Channels and mesh are otherwise still v1. Private hosted rooms,
> high-concurrency TURN, and broader abuse tooling are unfinished. Do not treat
> this as public-launch ready.

![RoseWire](docs/screenshot.png)

## What works

- Operator-controlled v2 accounts: permanent handles, device-bound login,
  one-time recovery codes, revocable sessions, and server-enforced account + IP
  bans.
- Account-bound bootstrap admission using signed device certificates and a
  60-second ban recheck. Legacy clients can be rejected.
- Account handles are fixed for v2 sessions; local nickname editing is disabled.
- Account-bound clients use channel/room share roots only and ignore the legacy
  global `--share` index.
- Direct P2P handshakes carry and verify account/device certificates and the
  server-verified handle. Account-bound clients reject unbound peers.
- Key-identified network administration: the operator's device key is configured
  on the server, and the client surfaces account/ban/audit controls only for
  that account. Room owners/moderators use the same account-role model.
- Abuse-resistant registration: server-issued proof-of-work challenge,
  open/closed registration modes, per-IP and per-handle limits, and an
  accounts-per-IP daily cap.
- Ed25519 identities and X25519/XSalsa20-Poly1305 session encryption.
- WebRTC/ICE direct links, TCP direct links, TURN relay, peer relay, and
  bootstrap relay fallback.
- Public and private channels with signed manifests, private invite codes, and
  admin-approved rosters.
- Pinned `#RoseWire` channel: **not auto-joined**; join and leave explicitly.
- Per-channel file shares, on-demand channel indexes, channel-scoped search and
  peer browsing, chunk/whole-file BLAKE2b verification.
- Direct peer messages from the peer list, carried over the existing pairwise
  E2E secure link. New DMs show an in-app unread badge, toast, desktop
  notification, and message sound.
- Server-authoritative hosted-room promotion for account-bound public channels
  at 30 active users, with versioned room state, membership snapshots, epoch
  key rotation, WebSocket ciphertext fan-out, and visible transition messages.
  Hosted chat is ephemeral: no message history is stored or replayed.
- Automatic gossip mesh above 32 online room members: 12 neighbors, fanout 6,
  TTL 8, deduplication, random creator-signed channel keys, bootstrap-assisted
  search, and anti-entropy replay. Mesh remains as P2P fallback where hosted
  rooms are unavailable.
- Channel keys persist in the protected client channel store, rotate when a
  private-room member is removed or leaves, and are re-requested on reconnect
  so offline members catch up. Private admins can also rotate a key explicitly.
- Four active mesh rooms; opening a fifth pauses the oldest. Paused rooms need
  explicit reactivation.
- Headless peer and a 100-client TCP load-test harness.

## Build

Dependencies:

- CMake >= 3.20, Ninja/Make, C++20 compiler
- libsodium
- libdatachannel >= 0.24
- libcurl
- OpenSSL development headers
- GUI only: GLFW 3, OpenGL 3.3
- Go 1.26+ and Docker/PostgreSQL for the account service

Arch Linux:

```sh
sudo pacman -S --needed cmake ninja glfw libsodium libdatachannel curl go docker
```

Debian does not package libdatachannel; `scripts/vps-debian.sh` builds it from
source and then builds the bootstrap/headless peer.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build
ctest --test-dir build --output-on-failure
```

Headless/server build:

```sh
cmake -S . -B build -G Ninja -DROSEWIRE_BUILD_GUI=OFF -DCMAKE_BUILD_TYPE=Release
cmake --build build --target rosewire-bootstrap rosewire-headless
```

Binaries: `build/rosewire` (GUI), `rosewire-bootstrap`, `rosewire-headless`,
`rosewire-accounttest`, and the test/load executables.

## v2 account service

The desktop client now opens an account gate before starting the P2P network.
It defaults to `https://rosewire.network`. For local development, start
PostgreSQL and the control service and pass `--account-server
http://127.0.0.1:8080`:

```sh
cd deploy
ADMIN_TOKEN=dev-admin-token-change-me docker compose up --build
```

This exposes the public API on `127.0.0.1:8080` and the admin API on
`127.0.0.1:8081`. To enable in-client network administration, register the
operator account, use **Network → Copy Device Public Key** in the client, and
set `ADMIN_KEY` to that 64-character hex key before restarting the control
service and signing in again. Admin capability is tied to the current device
key, so only sessions authenticated with that key see **Admin → Network
Admin...**; other accounts and other devices do not. See
`services/control/README.md` for direct Go/PostgreSQL setup.

Account registration, login, recovery, and bans are handled by this service.
There is no email. Recovery codes are shown once and must be saved by the user.
Registration solves a short server-issued proof-of-work challenge and is subject
to per-IP, per-handle, and daily account limits. Operators can run with
`REGISTRATION_MODE=open` or `closed`. `closed` is an operator kill switch. See `services/control/README.md` for all tuning variables.

To make the bootstrap enforce account status, start it with the control service
token:

```sh
./build/rosewire-bootstrap --port 9447 \
  --control-url http://127.0.0.1:8080 \
  --service-token dev-service-token-change-me \
  --require-accounts
```

The bootstrap verifies the device certificate and challenge signature, replaces
the claimed nickname with the verified account handle, and rechecks accounts
every minute so bans close connected clients. `ROSEWIRE_CONTROL_URL` and
`ROSEWIRE_SERVICE_TOKEN` can replace the flags.

The desktop client uses TLS bootstrap on port 443 first. nginx routes the
`rosewire-bootstrap` ALPN to a loopback TLS listener; ordinary HTTPS and hosted
WebSocket traffic continues to the website backend. Direct TLS listeners remain
on 9448 and 8443 for networks that allow those ports. The production bootstrap
binds loopback-only and runs with `--proxy-protocol`. Defaults are 2,000 global
clients, 20 clients per IP, 120 connection attempts per IP per minute, and a
20-second registration timeout.
Override with `--max-clients`, `--max-per-ip`, `--conns-per-minute`, and
`--register-timeout`.

## Quick start

The client defaults to the deployed test service over TLS
(`rosewire.network:443`):

```sh
./build/rosewire
```

Use `--bootstrap rosewire.network:443 --bootstrap-tls` explicitly in scripts,
or set `ROSEWIRE_BOOTSTRAP_TLS=0` to use a legacy plaintext bootstrap. The
client falls back to `rosewire.network:9448` if 443 fails.

Register a handle and save the recovery codes. Network admin capability is tied
to the operator's configured `ADMIN_KEY`; ordinary accounts do not see admin
controls.

For an isolated local test, start a local account service and bootstrap:

```sh
cd deploy && ADMIN_TOKEN=dev-admin-token-change-me docker compose up -d --build && cd ..

./build/rosewire-bootstrap --port 9447 \
  --control-url http://127.0.0.1:8080 \
  --service-token dev-service-token-change-me \
  --require-accounts

./build/rosewire --bootstrap 127.0.0.1:9447 --no-bootstrap-tls \
  --account-server http://127.0.0.1:8080 --nick alice \
  --share ~/RoseWire/shared --downloads ~/RoseWire/downloads

./build/rosewire --bootstrap 127.0.0.1:9447 --no-bootstrap-tls \
  --account-server http://127.0.0.1:8080 --nick bob \
  --share ~/RoseWire/shared-bob --downloads ~/RoseWire/downloads-bob \
  --config ~/.config/rosewire-bob
```

Use different `--config`, `--share`, and `--downloads` paths for clients on the
same machine. `--account-server` can also be set with `ROSEWIRE_ACCOUNT_URL`.
For local hosted-room testing, pass `--hosted-url ws://127.0.0.1:8080/v2/rooms`
(or set `ROSEWIRE_HOSTED_URL`).
`scripts/demo.sh` still launches only the legacy P2P pair and does not create
accounts, so the GUI account gate must be completed against a running control
service.

The deployed bootstrap requires accounts. Use a local bootstrap without
`--require-accounts` for legacy/headless tests.

Headless example (legacy local bootstrap only):

```sh
./build/rosewire-bootstrap --port 9447
./build/rosewire-headless --bootstrap 127.0.0.1:9447 --nick node \
  --share ~/shared --downloads ~/dl --config ~/.config/rosewire-node \
  --seconds 120 --say "hello"
```

`rosewire-headless` does not yet present a v2 account certificate, so it cannot
join the account-bound production bootstrap. Use the local bootstrap with
account enforcement disabled for headless testing.

Use `--help` for all client and headless options.

## Channels and files

`#RoseWire` is pinned at the top but is not auto-joined. Public channels are
discoverable through the bootstrap; private channels use admin invites or
invite codes.

Clicking a peer in the peer list switches the center chat to a direct message
with that peer. Use **Back to channel** or click a channel to return. Incoming
DMs are marked unread and produce a visible and audible notification. Direct
messages use the pairwise E2E link and are separate from channel chat.

Channel files are scoped per channel and per user. Open **Channel Settings** to
choose a share folder for the current channel, then use the channel's
**Search Files** tab or the peer browser. Channel share paths persist in
`<config>/channel_shares.conf`.

Account-bound public channels maintain a room-control WebSocket even while P2P.
The control service owns the transport mode and publishes `room_state`:
sequence, current epoch, epoch salt, mode, online count, and the active member
snapshot. It promotes at 30 active members and demotes at 24. Clients obey the
server state; they do not independently choose a mode. The channel header shows
**hosted (N)** and the chat timeline gets promotion/demotion messages. Hosted
chat exists only while members are connected; messages are not persisted or
replayed to late joiners. Private channels stay P2P.

Legacy/mesh behavior still exists: above 32 online members, non-account or
fallback rooms switch to gossip mesh. The four most recent active mesh rooms stay
live; older rooms pause and show **Activate**.

## TURN

`scripts/turn-debian.sh` installs coturn in TURN REST secret mode on a Debian
VPS. Put the generated secret in the control service environment:

```sh
TURN_URL=turn:turn.rosewire.network:3478
TURN_SECRET=<shared coturn secret>
TURN_TTL=24h
```

The C++ client fetches a short-lived username/password from
`GET /v2/turn-credentials` after login; the secret never reaches the client.
Manual `--turn`, `--turn-user`, and `--turn-pass` or `<config>/turn.conf` remain
available for a separate local/static TURN server and legacy tools. The
production coturn deployment uses secret mode and will reject static
credentials. Keep manual credentials `0600`; do not commit them. Relayed WebRTC is rate-limited to roughly 320 KiB/s
per link for stability.

### Windows cross-build

The Windows x86-64 build uses MinGW-w64 and vcpkg-provided static dependencies
(libsodium, OpenSSL, curl, GLFW, libdatachannel). On Arch Linux:

```sh
git clone https://github.com/microsoft/vcpkg ~/.cache/vcpkg
~/.cache/vcpkg/bootstrap-vcpkg.sh
~/.cache/vcpkg/vcpkg install --triplet x64-mingw-static \
  libsodium openssl curl glfw3 libdatachannel

cmake -S . -B build-windows -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DROSEWIRE_BUILD_TESTS=OFF \
  -DCMAKE_PREFIX_PATH=$HOME/.cache/vcpkg/installed/x64-mingw-static \
  -DOPENSSL_ROOT_DIR=$HOME/.cache/vcpkg/installed/x64-mingw-static \
  -DCMAKE_TOOLCHAIN_FILE=$HOME/.cache/vcpkg/scripts/buildsystems/vcpkg.cmake \
  -DVCPKG_TARGET_TRIPLET=x64-mingw-static \
  -DVCPKG_CHAINLOAD_TOOLCHAIN_FILE=$PWD/cmake/toolchains/windows-mingw.cmake \
  -DVCPKG_MANIFEST_MODE=OFF
cmake --build build-windows
```

This produces `rosewire.exe`, `rosewire-headless.exe`, and
`rosewire-bootstrap.exe`. The public CA roots are embedded in the Windows
client, with a copy of `cacert.pem` included for reference and optional
`--bootstrap-ca` use. The executables link runtime and dependency code
statically. The Windows client uses TLS bootstrap on 443 with ALPN routing and
automatically falls back to 9448 after repeated failures. Wine testing covers Windows bootstrap/headless networking, TLS headless
connections, HTTPS account access, and desktop startup. Physical Windows,
installer, and signing testing are still pending.

### Native Windows build (MSYS2/MinGW-w64)

MSYS2 supplies OpenSSL, curl, GLFW, and libsodium but does not package
libdatachannel, so build it from source once. From an MSYS2 **MINGW64** shell:

```sh
pacman -S --needed mingw-w64-x86_64-toolchain mingw-w64-x86_64-cmake \
  mingw-w64-x86_64-ninja mingw-w64-x86_64-openssl mingw-w64-x86_64-curl \
  mingw-w64-x86_64-glfw mingw-w64-x86_64-libsodium mingw-w64-x86_64-pkgconf

git clone --depth 1 --branch v0.24.9 --recurse-submodules \
  https://github.com/paullouisageneau/libdatachannel.git
cmake -S libdatachannel -B libdatachannel/build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF \
  -DNO_EXAMPLES=ON -DNO_TESTS=ON -DNO_MEDIA=ON \
  -DCMAKE_INSTALL_PREFIX=$HOME/libdatachannel-prefix
cmake --build libdatachannel/build -j
cmake --install libdatachannel/build

cmake -S . -B build-windows -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DROSEWIRE_BUILD_TESTS=OFF \
  -DCMAKE_PREFIX_PATH=$HOME/libdatachannel-prefix
cmake --build build-windows -j
```

The CMake Windows branch prefers the vcpkg `unofficial-sodium` package and
falls back to pkg-config's libsodium, so both vcpkg and MSYS2/MinGW trees
configure. Native builds link the MSYS2 DLLs dynamically: copy the transitive
MinGW runtime and dependency DLLs next to the executables (or run them from an
MSYS2 MINGW64 shell) for a standalone build. The integration tests use POSIX
`fork`/`sys/wait.h`, so keep `ROSEWIRE_BUILD_TESTS=OFF` on Windows.

The client waits for actual TCP writability (`select`) before starting the
bootstrap TLS handshake. Real Windows requires this: after a non-blocking
`connect`, `SO_ERROR` and `getpeername` both report success before the handshake
completes, and an early `SSL_connect` fails with `WSAENOTCONN` (10057). Wine did
not expose this.

## Updates and releases

RoseWire uses a manually deployed, signed alpha update feed on
`rosewire.network`. Clients check `updates/alpha/manifest.json` and its detached
Ed25519 signature, verify the platform artifact hash, and then prompt before
downloading or restarting. Auto-update replaces only the client executable;
user data and config are untouched.

The update key is deliberately separate from the account signing key. Keep the
private key offline and never commit it. The public key is embedded in
`src/client/update_keys.h`.

Generate the keypair once with the offline signing tool:

```sh
go build -o build/rosewire-update-sign tools/update-sign/main.go
./build/rosewire-update-sign keygen /secure/offline/update-private.key   /secure/offline/update-public.key
```

Put the public key in `src/client/update_keys.h`. Back up the private key
securely; losing it prevents existing clients from trusting future releases.

To make a release:

1. Bump `VERSION`.
2. Rebuild the Linux and Windows clients.
3. Run the release script with the offline key:

```sh
UPDATE_PRIVATE_KEY=/secure/offline/update-private.key UPDATE_PUBLIC_KEY=/secure/offline/update-public.key ./scripts/release.sh 0.1.2 "Short user-facing release notes"
```

The script writes raw update executables, human-facing `.tar.gz`/`.zip`
archives, a signed manifest, and `manifest.json.sig` under
`dist/updates/alpha/`. It also verifies the signature before finishing.

Deploy the whole directory to the static site:

```sh
sshm exec RoseWire 'install -d -m 0755 /var/www/rosewire/updates/alpha'
sshm push dist/updates/alpha RoseWire:/var/www/rosewire/updates/alpha
curl -fsS https://rosewire.network/updates/alpha/manifest.json
```

The client checks the feed once at startup and then once per day. The update
dialog always asks before downloading and before restarting. Windows uses the
same executable in a temporary helper mode because Windows cannot replace a
running `.exe`; Linux stages the replacement and applies it atomically.

## Testing and load

```sh
ctest --test-dir build --output-on-failure

cd services/control && go test ./...
ROSEWIRE_ACCOUNT_URL=http://127.0.0.1:8080 ./build/rosewire-accounttest

./build/rosewire-loadtest --clients 100 --messages 5 --wait 90
./build/rosewire-loadtest --hosted --clients 100 --messages 5 --wait 120 \
  --account-url http://127.0.0.1:8080 \
  --hosted-url ws://127.0.0.1:8080/v2/rooms
./build/rosewire-loadtest --webrtc --clients 50 --messages 1 --wait 120

./build/rosewire-transferloadtest --clients 10 --file-size-mb 16 --transport tcp
./build/rosewire-transferloadtest --clients 10 --file-size-mb 8 --transport webrtc
./build/rosewire-transferloadtest --clients 4 --file-size-mb 4 --transport turn \
  --turn "$ROSEWIRE_TURN_URL" --turn-user "$ROSEWIRE_TURN_USER" \
  --turn-pass "$ROSEWIRE_TURN_PASS"
```

For hosted runs the harness registers one account per client, joins the
built-in public channel, waits for server promotion, sends through the hosted
hub, and reports fan-out delivery. Add `--restart-cmd 'systemctl restart
rosewire-control'` to run a second delivery round after a control-service
restart. The restart test also confirms clients accept the new ephemeral room
state and epoch.

For local 100-client hosted runs, raise the local limits, for example:

```sh
REGISTRATION_MODE=open REGISTER_POW_DIFFICULTY=12 \
REGISTER_PER_HOUR=1000 REGISTER_PER_IP_PER_DAY=1000 \
REGISTER_CHALLENGE_PER_HOUR=1000 LOGIN_PER_HOUR=1000 \
LOGIN_PER_HANDLE_PER_HOUR=1000 ROOM_CONNS_PER_IP=1000 \
ROOM_CONNS_PER_ACCOUNT=200 ./rosewire-control
```

Recent local TCP-only results:

| Clients | Messages/client | Missing | p95 | Peak RSS |
|---:|---:|---:|---:|---:|
| 30 | 1 | 0 | 241 ms | 18 MB |
| 50 | 1 | 0 | 228 ms | 41 MB |
| 100 | 1 | 0 | 706 ms | 100 MB |
| 100 | 5 | 0 | ~620 ms | ~180 MB |

`--webrtc` enables WebRTC in the load harness. These are local results, not
public-internet or file-transfer benchmarks.

Recent local hosted-room results:

| Clients | Messages/client | Missing | Ready | Delivery p95 | Peak RSS |
|---:|---:|---:|---:|---:|---:|
| 30 | 1 | 0 | 520 ms | 52 ms | 30 MB |
| 100 | 1 | 0 | 10.2 s | 99 ms | 184 MB |
| 100 | 5 | 0 | 8.8 s | 81 ms | 172 MB |
| 100 + restart | 1 | 0 | 8.8 s reconnect | 551 ms post-restart | 177 MB |

Registration time is included in readiness; delivery latency starts after all
clients are promoted.

Recent local file-transfer results:

| Transport | Clients | File size | Transfers | Missing/failed | Throughput |
|---|---:|---:|---:|---:|---:|
| TCP | 10 | 16 MiB | 9 | 0 | 98.6 MiB/s |
| WebRTC | 10 | 8 MiB | 9 | 0 | 20.6 MiB/s |
| WebRTC | 10 | 16 MiB | 9 | 0 | 20.8 MiB/s |
| TURN | 10 | 2 MiB | 9 | 0 | 1.9–2.1 MiB/s |
| TURN | 4 | 4 MiB | 3 | 0 | 0.9 MiB/s |

The transfer harness creates one source file, hashes it, downloads it from the
source to every other client, verifies every downloaded hash, and reports
throughput and RSS. Direct WebRTC and TCP are stable at these sizes. TURN is
stable for small concurrent runs; larger TURN runs (for example 10 clients ×
8 MiB) still show relay/link failures in a single harness process and need a
separate-process test or more relay capacity.

A 50-client WebRTC chat run delivered 2,500/2,500 messages with p95 125 ms and
~100 MB RSS.

Account/hosted integration tests, requiring a running control service:

```sh
ROSEWIRE_ACCOUNT_URL=https://rosewire.network ./build/rosewire-accounttest
ROSEWIRE_ACCOUNT_URL=https://rosewire.network ./build/rosewire-hostedroomtest
```

`rosewire-hostednettest` needs a control service configured with
`ROOM_HOST_ENTER=1 ROOM_HOST_LEAVE=0` and a local account-bound bootstrap.

## Production operations

The control database is backed up nightly by `rosewire-backup.timer` using
`scripts/backup-rosewire.sh`. It writes compressed custom-format dumps to
`/var/backups/rosewire`, keeps 14 days by default, and is safe to inspect with:

```sh
pg_restore --list /var/backups/rosewire/rosewire-control-<timestamp>.dump
```

Install the unit files from `deploy/systemd/` on the host and enable
`rosewire-backup.timer`. Bootstrap TLS is terminated by nginx and proxied to the loopback bootstrap on
9447. Port 443 uses ALPN routing so browsers and normal HTTPS traffic share it;
direct bootstrap listeners remain on 9448 and 8443. Install
`libnginx-mod-stream`, copy `deploy/nginx-stream-bootstrap.conf` to
`/etc/nginx/streams-enabled/`, and keep the bootstrap loopback-only. Plaintext
9447 is therefore local/legacy only. `rosewire-health.timer` runs
`scripts/health-rosewire.sh` every five minutes and checks control health,
required systemd units, backup freshness, and root disk usage.

The loopback admin listener exposes Prometheus-style `/metrics` (admin token
required) with process uptime and account counts. TURN uses a shared REST secret
(`TURN_SECRET`) between coturn and the control service; clients fetch
per-account, time-limited credentials through `/v2/turn-credentials`. Backups
and TURN credentials must not be committed to the repository.

## Security model, briefly

- The bootstrap sees identities, addresses, nicknames, channel metadata, and
  signalling/relay metadata, but not application plaintext.
- Relays and TURN see ciphertext.
- Public rooms are open; shared file names/transfers are visible to members.
- v2 accounts are operator-issued and direct P2P handshakes verify the account
  binding. Bootstrap-connected peers receive an `AccountBan` notice after the
  60-second account recheck and close links to the banned peer. A direct link
  between peers that are both disconnected from bootstrap can persist. Account
  bans also ban IPs observed on that account's sessions, which can affect users
  behind the same NAT. Channels and mesh still use raw Ed25519 identities.
- The hosted-room hub sees account/room metadata and encrypted chat payloads,
  not plaintext. It enforces active room membership on hosted messages and
  rechecks account/device/IP status periodically. Hosted messages are relayed
  in memory only and are not stored in PostgreSQL.
- Hosted chat rotates a server-versioned epoch salt. Clients derive the epoch
  key from the channel key and salt; the server never gets the channel key.
  P2P links also receive bootstrap `AccountBan` notices after account rechecks.
- Mesh/room keys are random and creator/admin-signed. The current key and epoch
  persist in the protected client channel store; private-channel removals rotate
  the key and remaining online members receive it immediately. Reconnecting
  members request the current key even if they still hold an older one. If every
  key holder is offline and no member saved the key, the key cannot be recovered;
  an admin can explicitly rotate to a new epoch, but old history stays
  unreadable.
- Network admins can ban accounts; room owners/moderators can remove/ban room
  members. There is no content moderation because hosted content is encrypted.
  Block/mute stays local.

## Known gaps

- A Windows x86-64 cross-build exists and passes Wine bootstrap/headless/GUI
  smoke tests. A native MSYS2/MinGW-w64 build also runs on real Windows and now
  completes the TLS bootstrap handshake; packaging, installer, broader
  physical-Windows testing, and code signing are not done.
- Room-owner moderation is available from the C++ client's Channel Settings for
  account-bound public rooms. Basic proof-of-work registration and per-IP/room
  quotas exist; ASN-level controls, reports, and broader automated abuse
  tooling are not implemented yet.
- Hosted room state, sequence, and epoch salts are in memory only; rooms
  disappear when the last member leaves. Durable room membership and roles remain
  in PostgreSQL. Active presence is connection-based. Hosted chat has no history
  by design; private hosted rooms are future work.
- Hosted rooms are public-only; private room membership/key escrow is future
  work. P2P key recovery when every key holder is offline requires an explicit
  admin rotation and loses access to old history. Transition message gaps are still possible during a mode change.
- Live ban propagation to P2P depends on the 60-second bootstrap recheck; a
  direct link made entirely outside bootstrap can persist.
- No public-launch privacy/terms/abuse/security docs or operator tooling.
- Plaintext bootstrap remains available on loopback for local/legacy tools only.
  nginx stream connection caps and bootstrap per-IP limits are in place; adaptive
  and ASN-level abuse controls are still pending.
- Inbound P2P connection budgeting is incomplete; bootstrap-side limits are in
  place.
- No 100-client WebRTC/TURN load test. Concurrent file-transfer tests pass for
  TCP and direct WebRTC; high-concurrency TURN still shows relay/link failures.
- Anti-entropy replay is implemented but not yet tested under real packet loss.

## Repository notes

- Build directory and local launch scripts are not committed.
- The private repository is `SarahRoseLives/RoseWire2.0`, remote `rosewire2`.
- Agent/developer instructions are in `AGENTS.md`.
