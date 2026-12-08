# ADR-002: Automatic hosted rooms for large public channels

Status: accepted for the first hosted-room implementation.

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

Account-bound public channels auto-promote at `hostedEnter = 30` active users
and demote at `hostedLeave = 24`. The client counts itself plus online channel
members. Private channels stay P2P.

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
- The hub keeps the last 200 encrypted messages in memory and replays them to
  new connections.
- No room key is sent to the hub. Channel key rotation/recovery limitations from
  the mesh design still apply.

The client verifies the WSS server through TLS. The hub verifies the connecting
device certificate, active account/device status, IP-ban status, and a challenge
signature.

## Client transition behavior

- At or above 30 active users, an account-bound public channel starts a hosted
  connection.
- While hosted is connecting or active, mesh activation is disabled for that
  channel.
- Once authenticated, the channel shows `hosted (N)` and a system message in the
  chat timeline.
- If active users drop to 24 or fewer, the client closes the hosted connection
  and returns to P2P with a demotion system message.
- If the hub fails or is unavailable, the client falls back to P2P/mesh and
  retries after a delay.

## Limitations

- Promotion/demotion is client-coordinated rather than a globally ordered room
  mode. A message gap can occur during a transition.
- The hub's history is in-memory only. Restarting the control service clears it.
- The hub does not validate channel membership; it currently accepts any active
  account joining a room ID. Room-scoped authorization is future work.
- Late joiners need to observe the room size before switching to hosted mode.
- Hosted rooms have no durable search or server-side content moderation because
  the payload is encrypted.
- The single-node hub and the current 1 GB test VPS are not a production-scale
  capacity model.

These limitations are acceptable for the current alpha and are tracked in the
project README/AGENTS notes.
