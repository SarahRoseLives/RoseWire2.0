CREATE TABLE rooms (
    room_id text PRIMARY KEY,
    name text NOT NULL,
    topic text NOT NULL DEFAULT '',
    creator_pub bytea NOT NULL CHECK (octet_length(creator_pub) = 32),
    owner_account_id uuid REFERENCES accounts(id) ON DELETE SET NULL,
    created_at timestamptz NOT NULL DEFAULT now(),
    updated_at timestamptz NOT NULL DEFAULT now()
);

CREATE TABLE room_members (
    room_id text NOT NULL REFERENCES rooms(room_id) ON DELETE CASCADE,
    account_id uuid NOT NULL REFERENCES accounts(id) ON DELETE CASCADE,
    role text NOT NULL DEFAULT 'member'
        CHECK (role IN ('owner', 'moderator', 'member')),
    status text NOT NULL DEFAULT 'active'
        CHECK (status IN ('active', 'banned', 'removed')),
    joined_at timestamptz NOT NULL DEFAULT now(),
    last_seen timestamptz NOT NULL DEFAULT now(),
    PRIMARY KEY (room_id, account_id)
);

CREATE INDEX room_members_account_idx ON room_members (account_id);

CREATE TABLE room_bans (
    room_id text NOT NULL REFERENCES rooms(room_id) ON DELETE CASCADE,
    account_id uuid NOT NULL REFERENCES accounts(id) ON DELETE CASCADE,
    banned_by uuid REFERENCES accounts(id) ON DELETE SET NULL,
    reason text NOT NULL DEFAULT '',
    created_at timestamptz NOT NULL DEFAULT now(),
    PRIMARY KEY (room_id, account_id)
);

CREATE INDEX room_bans_account_idx ON room_bans (account_id);
