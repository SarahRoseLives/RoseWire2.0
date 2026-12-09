CREATE TABLE registration_challenges (
    id uuid PRIMARY KEY,
    challenge bytea NOT NULL CHECK (octet_length(challenge) = 32),
    difficulty integer NOT NULL CHECK (difficulty >= 1 AND difficulty <= 256),
    client_ip text NOT NULL DEFAULT '',
    expires_at timestamptz NOT NULL,
    used_at timestamptz,
    created_at timestamptz NOT NULL DEFAULT now()
);

CREATE INDEX registration_challenges_created_idx
    ON registration_challenges (created_at DESC);
