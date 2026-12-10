ALTER TABLE accounts ADD COLUMN IF NOT EXISTS terms_version text NOT NULL DEFAULT '';
ALTER TABLE accounts ADD COLUMN IF NOT EXISTS terms_accepted_at timestamptz;
ALTER TABLE accounts ADD COLUMN IF NOT EXISTS deleted_at timestamptz;
