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
export REGISTRATION_MODE=open
go run ./cmd/rosewire-control
```

## Registration controls

- `REGISTRATION_MODE=open|closed` defaults to `open`. `closed` is an operator
  kill switch.
- `POST /v2/accounts/register/challenge` issues a one-time proof-of-work
  challenge. The client submits the challenge ID and nonce with registration.
- `REGISTER_POW_DIFFICULTY` defaults to 20 leading zero bits; accepted values
  are 12–28.
- `REGISTER_PER_HOUR` (per IP, default 5), `REGISTER_PER_IP_PER_DAY` (default
  20), `REGISTER_CHALLENGE_PER_HOUR` (default 30), and
  `REGISTER_CHALLENGE_TTL` (default 10m) bound registration.
- `LOGIN_PER_HOUR` (per IP, default 120) and `LOGIN_PER_HANDLE_PER_HOUR`
  (default 20) bound login attempts.

## Admin CLI

```sh
ADMIN_TOKEN=... go run ./cmd/rosewire-admin ban --handle alice --reason spam
ADMIN_TOKEN=... go run ./cmd/rosewire-admin unban --handle alice
ADMIN_TOKEN=... go run ./cmd/rosewire-admin accounts --q ali
ADMIN_TOKEN=... go run ./cmd/rosewire-admin audit --limit 20
```

## TURN credentials

The control service can issue time-limited coturn REST credentials to
authenticated accounts:

```text
GET /v2/turn-credentials
Authorization: Bearer <access token>
```

Set `TURN_URL` and `TURN_SECRET` in the service environment. `TURN_TTL`
defaults to 24h. The response contains `url`, `username`, `password`, and
`expires_at`. The username/password are derived with coturn's standard
HMAC-SHA1 secret scheme, so the control service and coturn must share the same
secret. The client never receives the secret itself.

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
Hosted rooms are ephemeral: state, sequence, and epoch salts live in memory
only; messages are not persisted or replayed; and a room disappears when its
last member leaves. Durable channel membership and roles remain in PostgreSQL.
The server never receives the channel key or plaintext.

Room promotion/demotion thresholds use `ROOM_HOST_ENTER` (default 30) and
`ROOM_HOST_LEAVE` (default 24). Abuse quotas use `ROOM_MESSAGE_PER_MINUTE`
(default 30 per account), `ROOM_MAX_MEMBERS` (default 500),
`ROOM_CONNS_PER_IP` (default 20), and `ROOM_CONNS_PER_ACCOUNT` (default 3).

Room member APIs used by the C++ client:

```text
GET  /v2/rooms/{roomId}/members
POST /v2/rooms/{roomId}/members/{accountId}/ban
POST /v2/rooms/{roomId}/members/{accountId}/unban
POST /v2/rooms/{roomId}/members/{accountId}/role
```

In production nginx must proxy `/v2/rooms/` with WebSocket upgrade headers and
long read/send timeouts. The deployed edge also applies:

```nginx
limit_req_zone $binary_remote_addr zone=rw_api:10m rate=120r/m;
limit_conn_zone $binary_remote_addr zone=rw_rooms:10m;

location /v2/rooms/ {
    limit_conn rw_rooms 20;
    # proxy_pass and WebSocket headers...
}

location /v2/ {
    limit_req zone=rw_api burst=40 nodelay;
    # proxy_pass...
}
```

The control service remains the authoritative limiter; nginx adds an edge
backstop.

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
