# RoseWire 2.0

RoseWire is a peer-to-peer chat and file-sharing network. A bootstrap server
provides discovery, WebRTC signalling, and a last-resort relay. Chat and file
data are end-to-end encrypted between peers. Direct connections use
WebRTC/ICE, TCP, or TURN; relays only see ciphertext.

The desktop client is C++20 + Dear ImGui. A headless peer is included for
servers, testing, and NAT/load experiments.

> **Status: early alpha.** Linux only. Local TCP-only tests reach 100 concurrent
> clients with zero missing messages, but this is not yet validated over public
> WebRTC/TURN paths, at 100-client file-transfer load, or under real packet loss.
> Do not treat this as a public-launch-ready network yet.

![RoseWire](docs/screenshot.png)

## What works

- Ed25519 identities and X25519/XSalsa20-Poly1305 session encryption.
- WebRTC/ICE direct links, TCP direct links, TURN relay, peer relay, and
  bootstrap relay fallback.
- Public and private channels with signed manifests, private invite codes, and
  admin-approved rosters.
- Pinned `#RoseWire` channel: **not auto-joined**; join and leave explicitly.
- Per-channel file shares, on-demand channel indexes, channel-scoped search and
  peer browsing, chunk/whole-file BLAKE2b verification.
- Automatic gossip mesh above 32 online room members: 12 neighbors, fanout 6,
  TTL 8, deduplication, random creator-signed channel keys, bootstrap-assisted
  search, and anti-entropy replay.
- Four active mesh rooms; opening a fifth pauses the oldest. Paused rooms need
  explicit reactivation.
- Headless peer and a 100-client TCP load-test harness.

## Build

Dependencies:

- CMake >= 3.20, Ninja/Make, C++20 compiler
- libsodium
- libdatachannel >= 0.24
- GUI only: GLFW 3, OpenGL 3.3

Arch Linux:

```sh
sudo pacman -S --needed cmake ninja glfw libsodium libdatachannel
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
and the test/load executables.

## Quick start

The client defaults to `rosewire.network:9447`. For a local test, start a local
bootstrap and point both clients at it:

```sh
./build/rosewire-bootstrap --port 9447

./build/rosewire --bootstrap 127.0.0.1:9447 --nick alice \
  --share ~/RoseWire/shared --downloads ~/RoseWire/downloads

./build/rosewire --bootstrap 127.0.0.1:9447 --nick bob \
  --share ~/RoseWire/shared-bob --downloads ~/RoseWire/downloads-bob \
  --config ~/.config/rosewire-bob
```

Use different `--config`, `--share`, and `--downloads` paths for clients on the
same machine. `scripts/demo.sh` launches a local pair.

Headless example:

```sh
./build/rosewire-headless --bootstrap rosewire.network:9447 --nick node \
  --share ~/shared --downloads ~/dl --config ~/.config/rosewire-node \
  --seconds 120 --say "hello"
```

Use `--help` for all client and headless options.

## Channels and files

`#RoseWire` is pinned at the top but is not auto-joined. Public channels are
discoverable through the bootstrap; private channels use admin invites or
invite codes.

Channel files are scoped per channel and per user. Open **Channel Settings** to
choose a share folder for the current channel, then use the channel's
**Search Files** tab or the peer browser. Channel share paths persist in
`<config>/channel_shares.conf`.

In large rooms the client automatically switches to mesh chat. The four most
recent active mesh rooms stay live; older rooms pause and show **Activate**.

## TURN

`scripts/turn-debian.sh` installs and configures coturn on a Debian VPS. Clients
accept `--turn`, `--turn-user`, and `--turn-pass`, or the persistent
`<config>/turn.conf`:

```ini
url=turn:turn.rosewire.network:3478
user=rosewire
pass=replace-with-the-password
```

TURN credentials are static today. Keep the config `0600`; do not commit it.
Relayed WebRTC is rate-limited to roughly 640 KiB/s for stability.

## Testing and load

```sh
ctest --test-dir build --output-on-failure

./build/rosewire-loadtest --clients 100 --messages 5 --wait 90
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

## Security model, briefly

- The bootstrap sees identities, addresses, nicknames, channel metadata, and
  signalling/relay metadata, but not application plaintext.
- Relays and TURN see ciphertext.
- Public rooms are open; shared file names/transfers are visible to members.
- Mesh keys are random and creator-signed, but epoch persistence/rotation and
  recovery when every key holder is offline are incomplete.
- No network-wide moderation. Block/mute is local; public rooms are cooperative.

## Known gaps

- Windows build/package and code signing are not done.
- No public-launch privacy/terms/abuse/security docs or operator tooling.
- Bootstrap transport is plaintext; TLS and stronger rate limits are pending.
- Inbound connection budgeting is incomplete.
- No live 100-client WebRTC/TURN or concurrent file-transfer load test.
- Anti-entropy replay is implemented but not yet tested under real packet loss.

## Repository notes

- Build directory and local launch scripts are not committed.
- The private repository is `SarahRoseLives/RoseWire2.0`, remote `rosewire2`.
- Agent/developer instructions are in `AGENTS.md`.
