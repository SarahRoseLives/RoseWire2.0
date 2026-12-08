# RoseWire

RoseWire is a peer-to-peer chat and file-sharing network. A single bootstrap
server provides discovery, WebRTC signalling, and a last-resort relay. Chat and
file data are end-to-end encrypted between peers. Direct links are established
with WebRTC/ICE (STUN) so clients can traverse NAT; if that fails, traffic is
relayed through another peer, and only then through the bootstrap.

The desktop client is C++20 + Dear ImGui (docking). A headless peer is included
for servers, CI, and NAT testing.

![RoseWire screenshot](docs/screenshot.png)

## Features

- **Persistent Ed25519 identity** in the config directory. Handles are display
  names; the public key is the identity.
- **End-to-end encrypted sessions.** Peers exchange ephemeral X25519 keys signed
  with their Ed25519 identity and derive per-direction XSalsa20-Poly1305 keys.
  WebRTC adds DTLS/SCTP underneath, but the application layer authenticates
  peers independently, so relays still cannot read or forge content.
- **NAT traversal.** Direct links use libdatachannel (ICE/STUN) first, then
  plain TCP direct links on reachable endpoints. STUN can be a public server;
  TURN relay is supported through `--turn` for symmetric NAT/CGNAT.
- **Peer relay when needed.** If a direct link to a peer cannot be established,
  a directly-connected peer that can reach the target forwards opaque frames.
  Relays use either TCP or WebRTC carriers and can be upgraded automatically.
- **Bootstrap last.** Direct > WebRTC direct > peer relay > bootstrap relay.
  A bootstrap relay is only selected after peer relay carriers have had a
  chance to appear, and it is retried/upgraded when the topology changes.
- **Public and private channels**, pairwise end-to-end encrypted, with a
  bootstrap public directory, admin-approved private invites, a pinned built-in
  **#RoseWire** lobby, and per-channel member/roster management.
- **Owner-aware chat file links** and message deduplication.
- **File sharing** scoped per channel and per peer, with directory index
  exchange, chunked transfers, per-chunk BLAKE2b verification, and a
  whole-file hash check. A channel's Search Files tab only searches peers in
  that channel; the peer browser is channel-scoped too.
- **Docking UI** matching the RoseWire mock: channels/peers, chat/search, peer
  file browser, transfer queue, metrics, toasts, nickname editor, and two themes.
- **Headless peer** (`rosewire-headless`) for VPS/NAT testing without a display.

## Build

Dependencies:

- CMake ≥ 3.20, Ninja or Make, a C++20 compiler
- libsodium
- libdatachannel ≥ 0.24 (with libjuice/ICE support)
- GUI only: GLFW 3, OpenGL 3.3

Arch Linux:

```sh
sudo pacman -S --needed cmake ninja glfw libsodium libdatachannel
```

Debian 13 does not package libdatachannel; `scripts/vps-debian.sh` builds it
from source (data channels only) and then builds the bootstrap + headless peer.
See the script if you are packaging it yourself.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build
```


Headless/server build (no ImGui, GLFW, or OpenGL needed):

```sh
cmake -S . -B build -G Ninja -DROSEWIRE_BUILD_GUI=OFF -DCMAKE_BUILD_TYPE=Release
cmake --build build --target rosewire-bootstrap rosewire-headless
```

Binaries:

- `build/rosewire` — Dear ImGui desktop client
- `build/rosewire-bootstrap` — bootstrap/signalling/relay server
- `build/rosewire-headless` — headless peer
- `build/rosewire-selftest`, `rosewire-nettest`, `rosewire-relaytest`

## Run

Start the bootstrap somewhere reachable by all peers. Open **TCP 9447**; if you
run a peer on the same host, open its WebRTC UDP range as well.

```sh
./build/rosewire-bootstrap --port 9447
```

Start a client:

```sh
./build/rosewire \
  --bootstrap 127.0.0.1:9447 \
  --share ~/RoseWire/shared \
  --downloads ~/RoseWire/downloads \
  --nick velvet_static
```

Two clients on one machine work if they use different `--config`, `--share`, and
`--downloads` directories. `scripts/demo.sh` does this automatically.

## Channels

The built-in public **#RoseWire** lobby is pinned to the top of the channel list,
auto-joined by every client, and cannot be left or renamed. Its manifest is
deterministic and immutable (seeded by the bootstrap), and its messages use the
same pairwise end-to-end encryption as every other channel.

![Pinned RoseWire channel](docs/screenshot-channels.png)

Channels are public or private; both are encrypted:

- **Public**: discoverable in the bootstrap channel directory, unique names,
  open join. Members exchange best-effort membership and send chat only to known
  online members.
- **Private**: never published. An admin invites an online peer over pairwise
  E2E, or generates an invite code. Code-based requests require an admin to
  approve and sign the roster update. Rosters are versioned and admin-signed.

Create channels from the left panel or the **Channels** menu. Private admins can
manage members, generate invite codes, and approve pending join requests from
**Channel Settings**.

Messages are encrypted separately to each online member over that member's
pairwise session, so relays and non-members see ciphertext. v1 is online-only:
channel metadata and rosters persist, but message history is per-session.

### Client options

| Option | Meaning |
| --- | --- |
| `--bootstrap host:port` | Bootstrap/signalling server (default `rosewire.network:9447`) |
| `--port <n>` | TCP listening port for direct links (default: OS-assigned) |
| `--share <dir>` | Directory to index and share |
| `--downloads <dir>` | Download directory |
| `--config <dir>` | Identity/config/ImGui layout |
| `--nick <name>` | Local handle |
| `--stun <url\|none>` | STUN server for ICE (default public STUN) |
| `--turn <url>` | TURN server, e.g. `turn:turn.rosewire.network:3478` |
| `--turn-user <user>` | TURN credential username |
| `--turn-pass <pass>` | TURN credential password |
| `--turn-only` | Force WebRTC through TURN (NAT test mode; implies `--webrtc-only`) |
| `--rtc-ports <a-b>` | WebRTC UDP port range (for a firewalled public host) |
| `--webrtc-only` | Disable TCP direct links; use ICE for direct links |
| `--relay-only` | Disable all direct links |
| `--no-direct <handle>` | Never link directly to this handle (repeatable) |
| `--windowed` | Do not start maximized |
| `--classic` | Start with the classic ImGui blue theme |
| `--reset-layout` | Rebuild the docking layout |

Bootstrap: `--host`, `--port`, `--data-dir`, `--no-relay`, `--quiet`. The
directory of public channels is stored under `--data-dir`.

Headless peer:

```sh
./build/rosewire-headless --bootstrap VPS:9447 --nick node \
  --share ~/shared --downloads ~/dl --config ~/.config/rosewire-node \
  --webrtc-only --rtc-ports 50000-50100 --seconds 120 \
  [--create-public lounge] [--create-private crew] \
  [--join-public CHANNEL_ID] [--import-code RWINV1:...] \
  [--invite NICK] [--say "hello"] \
  [--get-peer other --get-file somefile.bin]
```

`--say` targets the first joined channel; with no channel options that is the
built-in **#RoseWire** lobby.

It prints `STATUS`, `SENT_CHAT`, `RECV_CHAT`, `FINAL`, and `RESULT` lines, plus
a JSON summary with `--json`.

## NAT traversal / VPS test

The bootstrap is the signalling server. It forwards WebRTC offer/answer/ICE
candidate messages between registered peers (it cannot read session keys), and
it relays opaque frames only as a fallback.

1. On the VPS, build and run the bootstrap. Open **TCP 9447**. If a peer runs on
   the VPS, open the configured UDP range too (we use `50000-50100/udp`).
2. Use a public STUN server (default), or run TURN with
   `scripts/turn-debian.sh` and pass `--turn` plus credentials. TURN is required
   for peers behind symmetric NAT/CGNAT when direct ICE fails.
3. Run one client on each network (for example home Wi-Fi and a phone hotspot;
   different NATs matter):
   ```sh
   ./build/rosewire --bootstrap VPS:9447 --nick home --webrtc-only
   ./build/rosewire --bootstrap VPS:9447 --nick hotspot --webrtc-only
   ```
4. The peer browser should show `Direct P2P · RTC` once ICE succeeds. If the
   NATs are symmetric/CGNAT and ICE fails, RoseWire falls back to peer relay
   (when a third peer is available) or the bootstrap relay.

A NATed client ↔ public VPS peer transfer is also useful as a first check:

```sh
# on the VPS (headless public peer)
./rosewire-headless --bootstrap 127.0.0.1:9447 --nick vpspeer \
  --share /srv/rosewire/share --downloads /srv/rosewire/dl \
  --config /srv/rosewire/cfg --stun none --rtc-ports 50000-50100 \
  --webrtc-only --seconds 300

# on the NATed client
./rosewire-headless --bootstrap VPS:9447 --nick localpeer \
  --config /tmp/rwlocal/cfg --share /tmp/rwlocal/share --downloads /tmp/rwlocal/dl \
  --webrtc-only --say "hello from behind NAT" \
  --get-peer vpspeer --get-file hello-vps.txt --seconds 90
```

`FINAL ... vpspeer=Direct P2P/RTC` and a successful download mean the direct
path worked.

### TURN relay

`scripts/turn-debian.sh` installs coturn and writes `/etc/turnserver.conf`. It
opens `3478/tcp+udp`, `5349/tcp+udp` when a certificate exists, and the relay
UDP range. Run it as root on the VPS:

```sh
TURN_USER=rosewire TURN_PASS='replace-with-a-long-random-password' \
  ./scripts/turn-debian.sh
```

Then point clients at it:

```sh
ROSEWIRE_TURN_USER=rosewire \
ROSEWIRE_TURN_PASS='...' \
./build/rosewire --bootstrap VPS:9447 \
  --turn turn:turn.rosewire.network:3478
```

For a forced TURN test (no direct candidates):

```sh
./build/rosewire-headless --bootstrap VPS:9447 --nick a \
  --stun none --turn turn:turn.rosewire.network:3478 \
  --turn-user rosewire --turn-pass '...' --turn-only --seconds 90
```

`--turn-only` implies `--webrtc-only`; both peers should connect through the
TURN relay. TURN-relayed WebRTC is rate-limited to roughly 640 KiB/s to keep
SCTP/TURN buffers stable; direct paths use the higher direct rate. The
deployment script also prints the generated password if `TURN_PASS` is omitted.

Credentials can also be supplied as `ROSEWIRE_TURN_URL`,
`ROSEWIRE_TURN_USER`, and `ROSEWIRE_TURN_PASS`.

For desktop launches, persist the same values in
`~/.config/rosewire/turn.conf`:

```ini
url=turn:turn.rosewire.network:3478
user=rosewire
pass=replace-with-the-turn-password
```

Keep this file `0600`; it is a credential.

### Testing two NATs from one machine

If you only have one local uplink, you can still test NAT-to-NAT traversal by
creating a second NAT on the VPS (network namespace + MASQUERADE) and running a
headless peer inside it. The local peer then traverses its own NAT and the
VPS-side NAT; the bootstrap only carries signalling.

```sh
# on the VPS (root)
ip netns add rwb
ip link add veth-rwb type veth peer name veth-rwb-ns
ip link set veth-rwb-ns netns rwb
ip addr add 10.200.0.1/24 dev veth-rwb && ip link set veth-rwb up
ip netns exec rwb ip link set lo up
ip netns exec rwb ip addr add 10.200.0.2/24 dev veth-rwb-ns
ip netns exec rwb ip link set veth-rwb-ns up
ip netns exec rwb ip route add default via 10.200.0.1
sysctl -w net.ipv4.ip_forward=1
iptables -t nat -A POSTROUTING -s 10.200.0.0/24 -o enp1s0 -j MASQUERADE
ufw route allow in on veth-rwb out on enp1s0
ufw route allow in on enp1s0 out on veth-rwb
ufw allow in on veth-rwb

mkdir -p /srv/rw-ns/{share,dl,cfg}
printf 'hello from the VPS NAT\n' > /srv/rw-ns/share/hello-ns.txt
ip netns exec rwb ./rosewire-headless --bootstrap 10.200.0.1:9447 --nick nspeer \
  --share /srv/rw-ns/share --downloads /srv/rw-ns/dl --config /srv/rw-ns/cfg \
  --stun stun:stun.l.google.com:19302 --webrtc-only --seconds 300
```

Then run the local peer normally against `VPS:9447`. A result of
`Direct P2P/RTC` means ICE traversed both NATs.

Cleanup on the VPS:

```sh
ip netns del rwb; ip link del veth-rwb 2>/dev/null || true
iptables -t nat -D POSTROUTING -s 10.200.0.0/24 -o enp1s0 -j MASQUERADE
ufw delete route allow in on veth-rwb out on enp1s0
ufw delete route allow in on enp1s0 out on veth-rwb
ufw delete allow in on veth-rwb
sysctl -w net.ipv4.ip_forward=0
```

### Channel file shares

Each channel can point at its own share folder from **Channels → Settings**;
use **Browse...** to open RoseWire’s in-app folder browser, navigate to a folder, and click **Use This Folder** (or type the path and click **Set share**). The
channel's **Search Files** tab searches only peers in that channel, and the Peer
Browser shows only that peer's files for the selected channel. Clearing a share
removes the remote channel index. Channel share paths persist across restarts
in `<config>/channel_shares.conf`.

Peers exchange small channel file summaries first. **Search Files** sends a
debounced, channel-scoped query to online members; each peer searches only its
channel share and returns matches (25 per peer, 200 aggregate). Leaving the
query empty lists the first visible channel files, so the tab is useful before
typing. Type to narrow the results. The Peer Browser
fetches a peer's full channel index only when opened. Joining a channel does not
eagerly transfer every file catalog. Pagination of very large per-peer indexes
is the next step.

## Architecture

```
src/
  core/       protocol, crypto, sockets, file index
  server/     bootstrap (directory, WebRTC signalling, relay)
  client/     network engine, WebRTC manager, transfer engine, Dear ImGui UI
  headless/   headless peer
tests/        self-test, two-peer test, three-peer peer-relay test
```

### Wire protocol

Every TCP frame is `u32 length` followed by a payload beginning with a `u16`
message type. Control messages (`Register`, `PeerList`, `RelayOpen`,
`RtcSignal`, ...) are plaintext. Application messages are sealed with the peer
session and wrapped in a `Secure` envelope on direct links, or in `RelayData`
on relayed circuits. Relays never decrypt the inner payload.

WebRTC data channels carry the same inner payloads as a direct TCP link:
handshake frames, `Secure` envelopes, and plaintext relay control frames. A
single carrier abstraction (`int`: positive TCP fd or negative WebRTC link id)
lets the relay layer run over either transport.

### Channels

- A channel manifest is Ed25519-signed and contains the random channel id,
  display name, topic, visibility, creator, admins, and version.
- Public manifests live in the bootstrap's channel directory (persisted under
  `--data-dir`) and are gossiped as announcements. Names are unique
  (case-insensitive); channel ids remain the real identity.
- Private manifests never reach the bootstrap. They travel in pairwise-encrypted
  invites or invite codes. Invite codes contain the manifest, the current signed
  roster, and a single-use approval token.
- Private rosters are versioned and signed by an admin. Invites and removals
  broadcast the new roster; members resync on reconnect and accept the highest
  valid version.
- Chat is pairwise fan-out to online members. No channel key is required and the
  existing relay layer carries the ciphertext unchanged.
- The built-in **#RoseWire** manifest is deterministic and immutable. The
  bootstrap seeds it, clients canonicalize it, auto-join it at startup, pin it
  first, and refuse to leave or rename it. Its signing identity is public
  because the channel is an open, unmoderated commons.

### Direct links

1. The bootstrap distributes peer identities and endpoints.
2. The lexicographically lower identity creates a WebRTC offer; the higher one
   answers. Offer, answer, and trickled ICE candidates are forwarded by the
   bootstrap as `RtcSignal` messages.
3. Once the data channel opens, a RoseWire handshake runs over it. Both sides
   exchange Ed25519-signed ephemeral X25519 keys.
4. In parallel, peers try plain TCP direct links for LAN/public reachability.
5. Rank order is: WebRTC direct, TCP direct, peer relay, bootstrap relay. When a
   better link appears the old link is left alive until in-flight frames drain,
   then it is no longer selected.

### Relays

- A peer relay is chosen from the sender's direct neighbours. The relay must
  have a direct link to the target. It forwards `RelayData` without decrypting.
- If no peer relay is available, the bootstrap relays between the two peers.
- The bootstrap is not raced to: peer-relay failures are retried after a short
  backoff, and a bootstrap-relayed route is periodically upgraded if a peer
  relay becomes possible.
- Relayed circuits use a random 64-bit id per carrier and are closed explicitly
  (`RelayClose`); carrier loss notifies the other side.

### Sessions

The initiator sends `Hello` with its Ed25519 public key, a fresh ephemeral
X25519 key, and a signature over the ephemeral key and nickname. The acceptor
verifies, derives the shared secret, replies with its own `Hello`, and both
derive independent send/receive keys bound to both identities and both
ephemeral keys. Chunk and whole-file hashes use libsodium BLAKE2b.

## Security model

- The bootstrap sees identities, nicknames, addresses, and signalling/relay
  metadata, but not chat text or file contents.
- Peer relays see the same metadata and can drop/delay traffic (DoS), but cannot
  read or forge the E2E payloads. WebRTC DTLS adds a second encrypted layer.
- STUN servers observe public endpoint mappings, as with any WebRTC deployment.
- There is no PKI/directory signature: the bootstrap's peer list is for
  discovery; the session handshake authenticates the peer keys.
- Sessions use ephemeral keys per connection. There is no long-term ratchet,
  offline queue, or metadata anonymity in v0.1.

## Tests

```sh
ctest --test-dir build --output-on-failure
```

- `selftest` — archive, framing, handshake, file indexing
- `nettest` — two peers: direct WebRTC/TCP chat, file transfer, bootstrap relay
- `relaytest` — three peers, WebRTC-only direct links, chat + file transfer over
  a peer relay
- `channeltest` — public/private channels, unique names, private invite code +
  admin approval, removal, and the pinned built-in **#RoseWire** lobby
- `bigfiletest` — 4 MiB WebRTC transfer exercising framed streaming,
  SCTP message fragmentation, backpressure, and whole-file verification
- `channelsharetest` — per-channel share roots, channel-scoped indexes, remote
  clearing, and channel-scoped file transfer
- `meshtest` — 100-node signed gossip simulation with TTL, fanout, dedup, and
  tamper rejection
- `automeshtest` — live 3-client auto-switch to gossip, bootstrap-assisted
  presence discovery, encrypted mesh chat, and delivery through forwarding

## Load test

`rosewire-loadtest` starts a local bootstrap and N full clients, auto-joins the
built-in channel, waits for mesh readiness, has each client send messages, and
reports readiness, delivery, missing messages, latency percentiles, and RSS.

```sh
./build/rosewire-loadtest --clients 100 --messages 5 --wait 90
```

`--webrtc` enables WebRTC; the default is TCP-only for repeatable local load
tests.

Measured on this 4-core development machine (TCP-only, scoped mesh):

| Clients | Messages/client | Missing | p50 | p95 | Peak RSS |
|---:|---:|---:|---:|---:|---:|
| 30 | 1 | 0 | 89 ms | 241 ms | 18 MB |
| 50 | 1 | 0 | 59 ms | 228 ms | 41 MB |
| 100 | 1 | 0 | 694 ms | 706 ms | 100 MB |
| 100 | 5 | 0 | 298 ms | 620 ms | 186 MB |

These are local TCP-only results, not WebRTC/TURN/file-transfer benchmarks.
Latency varies between runs; repeated 100-client/5-message passes ranged from
p95 ~620 ms to ~1.05 s with zero missing messages.

## Gossip mesh status

Auto gossip is now wired into live channel chat: at more than 32 online room
members the client selects 12 neighbors and gossips encrypted messages with
fanout 6 and TTL 8; it returns to pairwise chat below 24 online members. The
bootstrap tracks active channel presence and returns room peers on request.
Automatic discovery is capped at 32 outbound peer connections, selected by a
symmetric pair hash so both ends agree on the edge; mesh neighbors are selected
from the connected subset. Explicit file requests add that peer to an on-demand
connection set, so a transfer can target a peer outside the auto-selected
subset. Channel search in a mesh room uses an encrypted bootstrap fan-out to
active room peers; they return encrypted matches without exposing plaintext
queries to the bootstrap.

`#RoseWire` is pinned but no longer auto-joined. Up to four mesh rooms can be
active at once; opening a fifth pauses the oldest active room. Paused rooms do
not auto-resume and must be explicitly activated. New channels receive a
random creator-signed mesh key, distributed pairwise; built-in/legacy rooms
fall back to the channel-ID-derived key. The signed envelope, neighbor selection, dedup, and 100-node
simulation are covered by `meshtest`; live auto-switching, presence, scoped
connections, and forwarding are covered by `automeshtest`.

Current mesh caveats:
- Random channel keys are creator-signed and distributed pairwise, but epoch
  persistence/rotation and recovery when every key holder is offline are still
  pending. Built-in/legacy rooms still use the channel-ID-derived fallback.
- Inbound connections are not yet symmetrically budgeted; clients can still
  receive more links than the outgoing cap.
- Anti-entropy runs every five seconds against a mesh neighbor and replays
  missing recent messages, but has not been tested under live packet loss.
- No live 100-client WebRTC/TURN or concurrent file-transfer load test yet.

## Limitations / roadmap

- TURN is supported, but credentials are currently static (coturn long-term
  credentials). There is no bootstrap-issued time-limited TURN credential flow
  yet, so treat TURN credentials as rotatable secrets and keep them out of the
  repo.
- No custom UDP reliability layer: WebRTC/SCTP provides the reliable transport.
- No persistent message history, offline delivery, or resume-after-restart.
- Channel chat is pairwise fan-out: O(members) sends per message, and public
  membership convergence is best-effort.
- Private removal stops future sends but does not cryptographically rekey/erase
  past access (no group key/epoch ratchet yet).
- Multiple channel admins are supported by the manifest/roster, but the UI does
  not yet expose promoting a channel member to admin.
- A peer relay needs direct links to both ends.
- The bootstrap is a single discovery point (not a content point); a future
  version could gossip the directory and persist known peers.
