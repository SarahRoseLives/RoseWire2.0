CREATE TABLE hosted_rooms (
    room_id text PRIMARY KEY,
    mode text NOT NULL DEFAULT 'p2p' CHECK (mode IN ('p2p', 'hosted')),
    sequence bigint NOT NULL DEFAULT 1,
    epoch bigint NOT NULL DEFAULT 1,
    epoch_salt text NOT NULL,
    updated_at timestamptz NOT NULL DEFAULT now()
);

CREATE TABLE hosted_room_epochs (
    room_id text NOT NULL REFERENCES hosted_rooms(room_id) ON DELETE CASCADE,
    epoch bigint NOT NULL,
    salt text NOT NULL,
    created_at timestamptz NOT NULL DEFAULT now(),
    PRIMARY KEY (room_id, epoch)
);

CREATE TABLE hosted_room_messages (
    room_id text NOT NULL REFERENCES hosted_rooms(room_id) ON DELETE CASCADE,
    id text NOT NULL,
    sender_id text NOT NULL,
    sender text NOT NULL,
    cipher text NOT NULL,
    ts bigint NOT NULL,
    epoch bigint NOT NULL,
    salt text NOT NULL,
    sequence bigint NOT NULL,
    created_at timestamptz NOT NULL DEFAULT now(),
    PRIMARY KEY (room_id, id)
);

CREATE INDEX hosted_room_messages_room_seq_idx
    ON hosted_room_messages (room_id, sequence, created_at);
