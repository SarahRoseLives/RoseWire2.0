CREATE TABLE ip_bans (
    ip inet PRIMARY KEY,
    reason text NOT NULL DEFAULT '',
    source_account_id uuid REFERENCES accounts(id) ON DELETE SET NULL,
    created_by text NOT NULL DEFAULT '',
    created_at timestamptz NOT NULL DEFAULT now()
);

CREATE INDEX ip_bans_source_account_idx ON ip_bans (source_account_id);
