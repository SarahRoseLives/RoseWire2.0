# ADR-001: Operator-controlled identity and no-email accounts

Status: accepted for v2 implementation.

## Context

RoseWire v1 identities are self-generated Ed25519 keys. The bootstrap accepts any
key, public channels are client-published, and there is no way for an operator to
suspend an account. That is sufficient for a cooperative alpha but cannot support
a public network with large hosted rooms.

We are moving to a hybrid model:

- Operator-controlled accounts and room directory.
- Hosted rooms for large public chat.
- Pairwise E2E for small chats and P2P file transfers.
- Privileged administration outside the desktop client.

This ADR covers the first milestone only: account/device identity and ban
enforcement. Hosted rooms, group keys, the admin web panel, and donations are
separate work.

## Decisions

### No email

Account creation and recovery use no email and no SMTP. A user claims a unique
handle with a password. Recovery uses one-time recovery codes generated at
registration.

### Stable account IDs; permanent handles

Each account has an internal UUID that never changes. The handle is a display
name, but handles are case-insensitively unique and are never recycled, even if
an account is later deleted. This prevents impersonation through handle reuse.

### Client-held device keys

The operator controls authorization, not users' private keys.

- The existing client Ed25519 key in `<config>/identity.key` is the device key.
- The server stores only the public key.
- The server signs a device certificate binding account ID, device ID, device
  public key, status, and expiry.
- The client keeps the private key locally.

Initially one device per account is supported. Recovery enrolls a new device.
Multi-device enrollment can be added later with the same certificate format.

### Device-bound login

A stolen password alone must not allow login from an arbitrary new device.

1. Client sends handle, password, and device public key.
2. Server verifies the password and that the device is enrolled.
3. Server returns a random challenge.
4. Client signs the challenge with its Ed25519 device key.
5. Server verifies the signature and issues a session.

An unknown device must use a recovery code to enroll.

### Sessions and revocation

- Access tokens: opaque random values, ~15 minute lifetime.
- Refresh tokens: opaque random values, ~30 day lifetime, rotated on use.
- Only SHA-256 token hashes are stored in PostgreSQL.
- A ban marks the account banned, revokes all sessions, and is checked on every
  authenticated request.
- Recovery revokes all existing sessions.

No JWTs in v1 of this service. Opaque tokens make revocation straightforward.

### Recovery codes

- Generate ten single-use recovery codes at registration.
- Show them exactly once in the client.
- Store only a keyed hash (HMAC-SHA256 with a server pepper).
- Format: 12 random bytes encoded as base32, grouped in fours.
- Using a code resets the password, revokes all sessions, enrolls the supplied
  device, invalidates all remaining old codes, and issues a fresh set.

There is no recovery without a code. This is the tradeoff for no email.

### Passwords

- Argon2id hashing.
- Minimum 10 characters, maximum 256.
- Passwords and recovery codes are never logged or returned by list APIs.

### Open signup

Registration supports `open` and `closed` modes:

- The default open mode requires a server-issued proof-of-work challenge.
- `closed` is an operator kill switch.
- Per-IP, per-handle, and accounts-per-IP-per-day limits apply.
- Account age/trust level is stored for future room-creation quotas.
- ASN-level controls, reports, and broader abuse tooling are still required
  before broad public exposure.

### Direct P2P account binding

The v2 HELLO includes the account ID and device certificate. These fields are
covered by the device-key handshake signature. A peer verifies the certificate
against the pinned control-service key, checks the account ID and device key,
and uses the certificate's handle. If a client has an account binding, it
rejects peers without one.

This authenticates the account binding. The bootstrap rechecks accounts every
60 seconds and broadcasts an `AccountBan` notice to connected peers, which close
their direct links. A direct link made entirely outside bootstrap can outlive a
ban until it reconnects. Hosted rooms enforce status through the hub.

### Bootstrap admission

The bootstrap can verify a device without receiving tokens:

1. Client sends account ID, device ID, and device certificate during Register.
2. Bootstrap sends a random challenge.
3. Client signs it with its device key.
4. Bootstrap calls the control service's service-token-protected
   `verify-device` endpoint, which validates the certificate, account status,
   device status, and challenge signature.
5. Verified account handles replace claimed nicknames.
6. The bootstrap rechecks connected accounts every 60 seconds so bans close
   existing connections.

This endpoint is protected by a separate `SERVICE_TOKEN`, not the admin token.
Legacy clients can be rejected with `--require-accounts`.

Direct P2P HELLO messages do not yet carry or verify device certificates.

### Administration

Network administration is key-based. `ADMIN_KEY` contains the operator's
device Ed25519 public key. The server exposes an `admin` capability only for
sessions authenticated with that exact device key; other devices on the same
account do not get it, and stored account roles alone do not grant the client
menu. The separate admin CLI still uses `ADMIN_TOKEN`.

Admin controls in the client use the normal account access token. The admin
token is never shipped in the client. Room-owner moderation will use
room-scoped roles on the same account model.

- Admin listener binds to loopback by default.
- Requires a separate admin token.
- Supports ban, unban, account lookup, and audit listing.
- Every action is written to an audit log.

The desktop client never contains admin endpoints or credentials.

## Device certificate format

Base64url of:

```text
magic "RWC2"          4 bytes
account UUID         16 bytes
device UUID          16 bytes
Ed25519 device key   32 bytes
status                1 byte (1 active, 2 banned)
issued unix seconds   8 bytes, big-endian
expires unix seconds  8 bytes, big-endian
handle length         2 bytes, big-endian
handle                N bytes
Ed25519 signature    64 bytes
```

The signature covers all preceding bytes. The server public key is exposed from
`GET /v2/server` and included in auth responses as `server_signing_key`.
Clients store it and use it to verify peers.

## API

```text
POST /v2/accounts/register
POST /v2/accounts/login/start
POST /v2/accounts/login/finish
POST /v2/accounts/recover
POST /v2/auth/refresh
POST /v2/auth/logout
GET  /v2/me
GET  /v2/manage/accounts
POST /v2/manage/accounts/ban
POST /v2/manage/accounts/unban
GET  /v2/manage/audit
GET  /v2/server
GET  /healthz
POST /v2/service/verify-device   (X-Service-Token)

POST /v2/admin/accounts/ban      (ADMIN_TOKEN, CLI only)
POST /v2/admin/accounts/unban
GET  /v2/admin/accounts
GET  /v2/admin/audit
```

## PostgreSQL schema

- `accounts`: account ID, handle, lowercased lookup key, password hash, status,
  trust level, ban reason, timestamps.
- `devices`: device ID, account ID, Ed25519 public key, name, status.
- `recovery_codes`: account ID, HMAC hash, used timestamp.
- `sessions`: account/device IDs, access and refresh token hashes, expiries,
  revocation timestamp, client metadata.
- `login_challenges`: short-lived device login challenges.
- `audit_log`: admin actor, action, target, metadata, source IP, timestamp.
- `device_cert`: server-signed binary certificate binding account, device,
  status, and expiry.

## Threat model and limitations

- Server compromise can ban accounts and impersonate the control plane, but does
  not expose device private keys or room plaintext.
- A stolen password cannot log in from an unknown device without a recovery
  code.
- A stolen device key plus password can authenticate; device revocation is a
  future endpoint.
- Open signup without email remains susceptible to Sybil and ban evasion.
  Proof-of-work and basic quotas are implemented; ASN-level controls, stronger
  trust levels, and room-creation quotas are still required before public use.
- Bans stop access to operator infrastructure. They cannot stop two peers who
  already know each other from communicating directly.
- The bootstrap checks bans every 60 seconds; direct P2P links established before
  a ban are not torn down until the P2P handshake carries account status.
- Account recovery is impossible without a recovery code. The client must warn
  the user clearly.

## Out of scope

- Hosted rooms and server fan-out.
- Group E2E keys/MLS.
- Donations/privileges.
- Live account-status propagation when both peers are disconnected from
  bootstrap.
- Account deletion and multi-device management.
