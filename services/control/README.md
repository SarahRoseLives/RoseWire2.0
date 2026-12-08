# RoseWire control service

First v2 identity service: no-email accounts, device-bound login, recovery
codes, sessions, bans, and audit logging.

## Run with Docker

```sh
cd deploy
ADMIN_TOKEN=dev-admin-token-change-me \
  SERVICE_TOKEN=dev-service-token-change-me \
  docker compose up --build
```

The public API listens on `127.0.0.1:8080`; the admin API listens on
`127.0.0.1:8081`. Set `ADMIN_KEY` to the operator device public key to give that
account the `admin` role; the desktop client then exposes **Network Admin**.
Set real `ADMIN_TOKEN`, `SERVICE_TOKEN`, `RECOVERY_PEPPER`, and
`POSTGRES_PASSWORD` values outside local development.

## Run directly

```sh
export DATABASE_URL='postgres://rosewire:devpass-change-me@127.0.0.1:5432/rosewire?sslmode=disable'
export ADMIN_TOKEN='dev-admin-token-change-me'
export SERVICE_TOKEN='dev-service-token-change-me'
go run ./cmd/rosewire-control
```

## Admin CLI

```sh
ADMIN_TOKEN=... go run ./cmd/rosewire-admin ban --handle alice --reason spam
ADMIN_TOKEN=... go run ./cmd/rosewire-admin unban --handle alice
ADMIN_TOKEN=... go run ./cmd/rosewire-admin accounts --q ali
ADMIN_TOKEN=... go run ./cmd/rosewire-admin audit --limit 20
```

## Hosted room hub

The control service also hosts the WebSocket room hub:

```text
GET /v2/rooms/{channelId}/ws
```

Clients authenticate with a device-certificate challenge and keep a control
connection even while the room is P2P. The server owns the transport mode and
publishes versioned room state, the active-member snapshot, and a rotating epoch
salt. Hosted chat is accepted only from current members, rechecked periodically
for account/device/IP status, and fanned out as epoch-key-sealed ciphertext.
Room state, epoch salts, and history are persisted in PostgreSQL. The server
never receives the channel key or plaintext.

Room promotion/demotion thresholds use `ROOM_HOST_ENTER` (default 30) and
`ROOM_HOST_LEAVE` (default 24). Hosted room state, epoch salts, ciphertext
history, durable membership, and roles are persisted in PostgreSQL.
`ROOM_HISTORY_DAYS` defaults to 7 and `ROOM_HISTORY_MAX` to 1,000 messages/room.

Room member APIs used by the C++ client:

```text
GET  /v2/rooms/{roomId}/members
POST /v2/rooms/{roomId}/members/{accountId}/ban
POST /v2/rooms/{roomId}/members/{accountId}/unban
POST /v2/rooms/{roomId}/members/{accountId}/role
```

In production nginx must proxy `/v2/rooms/` with WebSocket upgrade headers and
long read/send timeouts.

## Notes

- No email is stored or sent.
- Handles are lowercase-unique and never recycled.
- Passwords use Argon2id; recovery codes and refresh tokens are stored hashed.
- The admin listener is loopback-only in the development compose file. Do not
  expose it publicly without TLS and network access control.
- `ADMIN_KEY` is a 64-character hex Ed25519 device public key. Only sessions
  authenticated with that exact device key receive the `admin` capability and
  client controls; other accounts/devices do not. The admin token remains for
  CLI/bootstrap operations.
- The bootstrap server can verify device certificates through the
  `X-Service-Token`-protected `/v2/service/verify-device` endpoint. Start it with
  `--control-url` and `--service-token`, and use `--require-accounts` to reject
  unverified clients.
