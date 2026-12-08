ALTER TABLE accounts
    ADD COLUMN role text NOT NULL DEFAULT 'user'
    CHECK (role IN ('user', 'admin'));

CREATE INDEX accounts_role_idx ON accounts (role);
