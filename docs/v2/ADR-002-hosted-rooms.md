# ADR-002: Automatic hosted rooms for large public channels

Status: accepted; updated to make hosted chat ephemeral.

## Context

RoseWire channels use pairwise E2E delivery below the mesh threshold and gossip
mesh above it. Mesh is a P2P fallback, but it has a practical fan-out and
reliability ceiling. Public rooms also need a clear transition when they become
busy enough that peer fan-out stops being the best transport.

The desired behavior is:

- Keep P2P for normal channels.
- Automatically use a hosted room when an account-bound public channel has more
  than 30 active users.
- Return to P2P when active use falls below the hysteresis threshold.
- Tell users when the channel was promoted or demoted.

## Decision

Account-bound public channels keep a room-control WebSocket open even while
P2P. The control service counts connected members and owns the transport mode:
it promotes at `ROOM_HOST_ENTER=30` and demotes at `ROOM_HOST_LEAVE=24`. It
publishes a versioned `room_state` containing mode, sequence, epoch, epoch salt,
online count, and the active-member snapshot. Clients obey the server state and
never choose a transport mode independently. Private channels stay P2P.

The hosted data path is a WebSocket endpoint in the control service:

```text
wss://rosewire.network/v2/rooms/{channelId}/ws
```

Nginx proxies the WebSocket upgrade with TLS. The bootstrap remains responsible
for discovery, signalling, presence, and relay metadata.

## E2E model

The hosted hub does not receive plaintext chat.

- Clients seal the same `ChannelChat` inner payload with the existing channel
  mesh key.
- The hub receives and fans out ciphertext only.
- The hub authenticates the sender's account/device certificate and adds the
  authenticated sender ID and handle to the outer envelope.
- Hosted rooms are ephemeral. State, sequence, and epoch salts live in memory
  only; the hub does not persist or replay chat messages. A room disappears when
  its last member leaves. Durable channel membership and owner/moderator roles
  remain in PostgreSQL.
- No raw room key is sent to the hub. The server publishes a rotating epoch
  salt; clients derive the hosted epoch key from the channel key and salt.
  Server-driven epoch rotation revokes future hosted ciphertext from a removed
  member unless a remaining member leaks the salt/key. P2P key recovery and
  private-room key escrow are still future work.

The client verifies the WSS server through TLS. The hub verifies the connecting
device certificate, active account/device status, IP-ban status, and a challenge
signature.

## Client transition behavior

- Every joined account-bound public channel keeps a room-control connection.
- The server promotes at 30 active members and demotes at 24, broadcasting a new
  sequence/epoch and membership snapshot.
- While hosted, mesh activation is disabled and chat goes through the hub.
- The client shows `hosted (N)` and server-authored promotion/demotion system
  messages.
- If the hub fails or is unavailable, the client falls back to P2P/mesh and
  retries after a delay.

## Limitations

- Hosted state is ephemeral; a control-service restart creates a new room state,
  sequence, and epoch. A transition still creates a brief message gap for
  in-flight P2P/hosted messages.
- Durable room membership and owner/moderator roles are persisted. Active
  presence is still the set of authenticated control connections. Private
  hosted rooms and content moderation are future work.
- Hosted chat has no history by design; reconnect or late join does not replay
  missed messages.
- Late joiners need to observe the room size before switching to hosted mode.
- Hosted rooms have no durable search, history, or server-side content
  moderation because the payload is encrypted.
- The single-node hub and the current 1 GB test VPS are not a production-scale
  capacity model.

These limitations are acceptable for the current alpha and are tracked in the
project README/AGENTS notes.
