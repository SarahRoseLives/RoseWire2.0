ALTER TABLE accounts ADD COLUMN IF NOT EXISTS legal_hold boolean NOT NULL DEFAULT false;
ALTER TABLE ip_bans ADD COLUMN IF NOT EXISTS legal_hold boolean NOT NULL DEFAULT false;
ALTER TABLE rooms ADD COLUMN IF NOT EXISTS legal_hold boolean NOT NULL DEFAULT false;
CREATE INDEX IF NOT EXISTS accounts_legal_hold_idx ON accounts(legal_hold) WHERE legal_hold;
CREATE INDEX IF NOT EXISTS ip_bans_legal_hold_idx ON ip_bans(legal_hold) WHERE legal_hold;
CREATE INDEX IF NOT EXISTS rooms_legal_hold_idx ON rooms(legal_hold) WHERE legal_hold;
