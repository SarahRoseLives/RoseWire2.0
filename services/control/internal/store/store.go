package store

import (
	"context"
	"errors"
	"net/netip"
	"strings"
	"time"

	"github.com/google/uuid"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"
	"github.com/jackc/pgx/v5/pgxpool"
)

var (
	ErrNotFound       = errors.New("not found")
	ErrAlreadyUsed    = errors.New("already used")
	ErrExpired        = errors.New("expired")
	ErrDuplicate      = errors.New("duplicate")
	ErrDeviceMismatch = errors.New("device mismatch")
	ErrLegalHold      = errors.New("account is under legal hold")
)

type Account struct {
	ID              uuid.UUID
	Handle          string
	HandleKey       string
	PasswordHash    string
	Status          string
	Role            string
	TrustLevel      int
	BanReason       string
	BannedAt        *time.Time
	CreatedAt       time.Time
	UpdatedAt       time.Time
	TermsVersion    string
	TermsAcceptedAt *time.Time
	DeletedAt       *time.Time
	LegalHold       bool
}

type Device struct {
	ID         uuid.UUID
	AccountID  uuid.UUID
	Ed25519Pub []byte
	Name       string
	Status     string
	CreatedAt  time.Time
	LastSeenAt *time.Time
}

type RegisterInput struct {
	AccountID       uuid.UUID
	Handle          string
	HandleKey       string
	PasswordHash    string
	Role            string
	DeviceID        uuid.UUID
	DevicePub       []byte
	DeviceName      string
	RecoveryHashes  [][]byte
	SessionID       uuid.UUID
	AccessHash      []byte
	RefreshHash     []byte
	AccessExpiresAt time.Time
	RefreshExpires  time.Time
	ClientIP        string
	UserAgent       string
	TermsVersion    string
}

type SessionInput struct {
	SessionID       uuid.UUID
	AccountID       uuid.UUID
	DeviceID        uuid.UUID
	AccessHash      []byte
	RefreshHash     []byte
	AccessExpiresAt time.Time
	RefreshExpires  time.Time
	ClientIP        string
	UserAgent       string
}

type AuthSession struct {
	SessionID       uuid.UUID
	AccountID       uuid.UUID
	DeviceID        uuid.UUID
	AccessExpiresAt time.Time
	RefreshExpires  time.Time
	RevokedAt       *time.Time
	AccountStatus   string
	Role            string
	Handle          string
	DevicePub       []byte
}

type Challenge struct {
	AccountID uuid.UUID
	DeviceID  uuid.UUID
	Challenge []byte
	ExpiresAt time.Time
	UsedAt    *time.Time
}

type RecoverInput struct {
	AccountID      uuid.UUID
	RecoveryHash   []byte
	PasswordHash   string
	DeviceID       uuid.UUID
	DevicePub      []byte
	DeviceName     string
	RecoveryHashes [][]byte
	Session        SessionInput
	ClientIP       string
	Actor          string
}

type Store struct {
	pool *pgxpool.Pool
}

func Open(ctx context.Context, url string) (*Store, error) {
	cfg, err := pgxpool.ParseConfig(url)
	if err != nil {
		return nil, err
	}
	cfg.MaxConns = 16
	pool, err := pgxpool.NewWithConfig(ctx, cfg)
	if err != nil {
		return nil, err
	}
	if err := pool.Ping(ctx); err != nil {
		pool.Close()
		return nil, err
	}
	s := &Store{pool: pool}
	if err := Migrate(ctx, pool); err != nil {
		pool.Close()
		return nil, err
	}
	return s, nil
}

func (s *Store) Close() { s.pool.Close() }

func isUnique(err error) bool {
	var pgErr *pgconn.PgError
	return errors.As(err, &pgErr) && pgErr.Code == "23505"
}

func (s *Store) Register(ctx context.Context, in RegisterInput) error {
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return err
	}
	defer tx.Rollback(ctx)

	_, err = tx.Exec(ctx, `
		INSERT INTO accounts(id, handle, handle_key, password_hash, role,
			terms_version, terms_accepted_at)
		VALUES($1, $2, $3, $4, $5, $6, now())`,
		in.AccountID, in.Handle, in.HandleKey, in.PasswordHash, in.Role, in.TermsVersion)
	if err != nil {
		if isUnique(err) {
			return ErrDuplicate
		}
		return err
	}
	_, err = tx.Exec(ctx, `
		INSERT INTO devices(id, account_id, ed25519_pub, name)
		VALUES($1, $2, $3, $4)`,
		in.DeviceID, in.AccountID, in.DevicePub, in.DeviceName)
	if err != nil {
		if isUnique(err) {
			return ErrDuplicate
		}
		return err
	}
	for _, h := range in.RecoveryHashes {
		if _, err := tx.Exec(ctx,
			`INSERT INTO recovery_codes(account_id, code_hash) VALUES($1, $2)`,
			in.AccountID, h); err != nil {
			return err
		}
	}
	if _, err := tx.Exec(ctx, `
		INSERT INTO sessions(id, account_id, device_id, access_hash, refresh_hash,
			access_expires_at, refresh_expires_at, client_ip, user_agent)
		VALUES($1,$2,$3,$4,$5,$6,$7,$8,$9)`,
		in.SessionID, in.AccountID, in.DeviceID, in.AccessHash, in.RefreshHash,
		in.AccessExpiresAt, in.RefreshExpires, in.ClientIP, in.UserAgent); err != nil {
		return err
	}
	if _, err := tx.Exec(ctx, `UPDATE devices SET last_seen_at=now() WHERE id=$1`, in.DeviceID); err != nil {
		return err
	}
	return tx.Commit(ctx)
}

func (s *Store) DeleteAccount(ctx context.Context, accountID uuid.UUID, actor, ip string) error {
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return err
	}
	defer tx.Rollback(ctx)
	var onHold bool
	if err := tx.QueryRow(ctx, `SELECT legal_hold FROM accounts WHERE id=$1`, accountID).Scan(&onHold); err != nil {
		if errors.Is(err, pgx.ErrNoRows) {
			return ErrNotFound
		}
		return err
	}
	if onHold {
		return ErrLegalHold
	}

	// Retire the handle but keep a tombstone so it cannot be reused.
	if _, err := tx.Exec(ctx, `
		UPDATE accounts
		SET status='deleted', password_hash='', deleted_at=now(), updated_at=now()
		WHERE id=$1 AND status <> 'deleted'`, accountID); err != nil {
		return err
	}
	// Remove room ownership and membership, but leave shared room records.
	if _, err := tx.Exec(ctx, `UPDATE rooms SET owner_account_id=NULL, updated_at=now()
		WHERE owner_account_id=$1`, accountID); err != nil {
		return err
	}
	if _, err := tx.Exec(ctx, `DELETE FROM room_members WHERE account_id=$1`, accountID); err != nil {
		return err
	}
	if _, err := tx.Exec(ctx, `DELETE FROM room_bans WHERE account_id=$1 OR banned_by=$1`, accountID); err != nil {
		return err
	}
	if _, err := tx.Exec(ctx, `DELETE FROM sessions WHERE account_id=$1`, accountID); err != nil {
		return err
	}
	if _, err := tx.Exec(ctx, `DELETE FROM login_challenges WHERE account_id=$1`, accountID); err != nil {
		return err
	}
	if _, err := tx.Exec(ctx, `DELETE FROM recovery_codes WHERE account_id=$1`, accountID); err != nil {
		return err
	}
	if _, err := tx.Exec(ctx, `DELETE FROM devices WHERE account_id=$1`, accountID); err != nil {
		return err
	}
	if _, err := tx.Exec(ctx, `
		INSERT INTO audit_log(actor, action, target, metadata, source_ip)
		VALUES($1, 'account.delete', $2, '{}'::jsonb, $3)`,
		actor, accountID.String(), ip); err != nil {
		return err
	}
	return tx.Commit(ctx)
}

func (s *Store) FindAccountByHandle(ctx context.Context, key string) (Account, error) {
	var a Account
	err := s.pool.QueryRow(ctx, `
		SELECT id, handle, handle_key, password_hash, status, role, trust_level,
		       ban_reason, banned_at, created_at, updated_at, terms_version,
		       terms_accepted_at, deleted_at, legal_hold
		FROM accounts WHERE handle_key=$1`, key).Scan(
		&a.ID, &a.Handle, &a.HandleKey, &a.PasswordHash, &a.Status, &a.Role,
		&a.TrustLevel, &a.BanReason, &a.BannedAt, &a.CreatedAt, &a.UpdatedAt,
		&a.TermsVersion, &a.TermsAcceptedAt, &a.DeletedAt, &a.LegalHold)
	if errors.Is(err, pgx.ErrNoRows) {
		return Account{}, ErrNotFound
	}
	return a, err
}

func (s *Store) FindAccountByID(ctx context.Context, id uuid.UUID) (Account, error) {
	var a Account
	err := s.pool.QueryRow(ctx, `
		SELECT id, handle, handle_key, password_hash, status, role, trust_level,
		       ban_reason, banned_at, created_at, updated_at, terms_version,
		       terms_accepted_at, deleted_at, legal_hold
		FROM accounts WHERE id=$1`, id).Scan(
		&a.ID, &a.Handle, &a.HandleKey, &a.PasswordHash, &a.Status, &a.Role,
		&a.TrustLevel, &a.BanReason, &a.BannedAt, &a.CreatedAt, &a.UpdatedAt,
		&a.TermsVersion, &a.TermsAcceptedAt, &a.DeletedAt, &a.LegalHold)
	if errors.Is(err, pgx.ErrNoRows) {
		return Account{}, ErrNotFound
	}
	return a, err
}

func (s *Store) FindDeviceByPub(ctx context.Context, accountID uuid.UUID, pub []byte) (Device, error) {
	var d Device
	err := s.pool.QueryRow(ctx, `
		SELECT id, account_id, ed25519_pub, name, status, created_at, last_seen_at
		FROM devices WHERE account_id=$1 AND ed25519_pub=$2`, accountID, pub).Scan(
		&d.ID, &d.AccountID, &d.Ed25519Pub, &d.Name, &d.Status, &d.CreatedAt, &d.LastSeenAt)
	if errors.Is(err, pgx.ErrNoRows) {
		return Device{}, ErrNotFound
	}
	return d, err
}

func (s *Store) DeviceByID(ctx context.Context, id uuid.UUID) (Device, error) {
	var d Device
	err := s.pool.QueryRow(ctx, `
		SELECT id, account_id, ed25519_pub, name, status, created_at, last_seen_at
		FROM devices WHERE id=$1`, id).Scan(
		&d.ID, &d.AccountID, &d.Ed25519Pub, &d.Name, &d.Status, &d.CreatedAt, &d.LastSeenAt)
	if errors.Is(err, pgx.ErrNoRows) {
		return Device{}, ErrNotFound
	}
	return d, err
}

func (s *Store) CreateSession(ctx context.Context, in SessionInput) error {
	_, err := s.pool.Exec(ctx, `
		INSERT INTO sessions(id, account_id, device_id, access_hash, refresh_hash,
			access_expires_at, refresh_expires_at, client_ip, user_agent)
		VALUES($1,$2,$3,$4,$5,$6,$7,$8,$9)`,
		in.SessionID, in.AccountID, in.DeviceID, in.AccessHash, in.RefreshHash,
		in.AccessExpiresAt, in.RefreshExpires, in.ClientIP, in.UserAgent)
	if err != nil {
		return err
	}
	_, err = s.pool.Exec(ctx, `UPDATE devices SET last_seen_at=now() WHERE id=$1`, in.DeviceID)
	return err
}

func (s *Store) FindSessionByAccessHash(ctx context.Context, hash []byte) (AuthSession, error) {
	var x AuthSession
	err := s.pool.QueryRow(ctx, `
		SELECT s.id, s.account_id, s.device_id, s.access_expires_at,
		       s.refresh_expires_at, s.revoked_at, a.status, a.role, a.handle,
		       d.ed25519_pub
		FROM sessions s
		JOIN accounts a ON a.id=s.account_id
		JOIN devices d ON d.id=s.device_id
		WHERE s.access_hash=$1`, hash).Scan(
		&x.SessionID, &x.AccountID, &x.DeviceID, &x.AccessExpiresAt,
		&x.RefreshExpires, &x.RevokedAt, &x.AccountStatus, &x.Role, &x.Handle,
		&x.DevicePub)
	if errors.Is(err, pgx.ErrNoRows) {
		return AuthSession{}, ErrNotFound
	}
	return x, err
}

func (s *Store) FindSessionByRefreshHash(ctx context.Context, hash []byte) (AuthSession, error) {
	var x AuthSession
	err := s.pool.QueryRow(ctx, `
		SELECT s.id, s.account_id, s.device_id, s.access_expires_at,
		       s.refresh_expires_at, s.revoked_at, a.status, a.role, a.handle,
		       d.ed25519_pub
		FROM sessions s
		JOIN accounts a ON a.id=s.account_id
		JOIN devices d ON d.id=s.device_id
		WHERE s.refresh_hash=$1`, hash).Scan(
		&x.SessionID, &x.AccountID, &x.DeviceID, &x.AccessExpiresAt,
		&x.RefreshExpires, &x.RevokedAt, &x.AccountStatus, &x.Role, &x.Handle,
		&x.DevicePub)
	if errors.Is(err, pgx.ErrNoRows) {
		return AuthSession{}, ErrNotFound
	}
	return x, err
}

func (s *Store) RevokeSession(ctx context.Context, id uuid.UUID) error {
	_, err := s.pool.Exec(ctx,
		`UPDATE sessions SET revoked_at=now() WHERE id=$1 AND revoked_at IS NULL`, id)
	return err
}

func (s *Store) RevokeAllSessions(ctx context.Context, accountID uuid.UUID) error {
	_, err := s.pool.Exec(ctx,
		`UPDATE sessions SET revoked_at=now() WHERE account_id=$1 AND revoked_at IS NULL`, accountID)
	return err
}

func (s *Store) CreateSessionReplacing(ctx context.Context, oldID uuid.UUID, in SessionInput) error {
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return err
	}
	defer tx.Rollback(ctx)
	if _, err := tx.Exec(ctx,
		`UPDATE sessions SET revoked_at=now() WHERE id=$1 AND revoked_at IS NULL`, oldID); err != nil {
		return err
	}
	if _, err := tx.Exec(ctx, `
		INSERT INTO sessions(id, account_id, device_id, access_hash, refresh_hash,
			access_expires_at, refresh_expires_at, client_ip, user_agent)
		VALUES($1,$2,$3,$4,$5,$6,$7,$8,$9)`,
		in.SessionID, in.AccountID, in.DeviceID, in.AccessHash, in.RefreshHash,
		in.AccessExpiresAt, in.RefreshExpires, in.ClientIP, in.UserAgent); err != nil {
		return err
	}
	if _, err := tx.Exec(ctx, `UPDATE devices SET last_seen_at=now() WHERE id=$1`, in.DeviceID); err != nil {
		return err
	}
	return tx.Commit(ctx)
}

func (s *Store) CreateChallenge(ctx context.Context, id, accountID, deviceID uuid.UUID, challenge []byte, expires time.Time) error {
	_, err := s.pool.Exec(ctx, `
		INSERT INTO login_challenges(id, account_id, device_id, challenge, expires_at)
		VALUES($1,$2,$3,$4,$5)`, id, accountID, deviceID, challenge, expires)
	return err
}

func (s *Store) ConsumeChallenge(ctx context.Context, id uuid.UUID) (Challenge, Device, error) {
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return Challenge{}, Device{}, err
	}
	defer tx.Rollback(ctx)
	var c Challenge
	err = tx.QueryRow(ctx, `
		SELECT account_id, device_id, challenge, expires_at, used_at
		FROM login_challenges WHERE id=$1 FOR UPDATE`, id).Scan(
		&c.AccountID, &c.DeviceID, &c.Challenge, &c.ExpiresAt, &c.UsedAt)
	if errors.Is(err, pgx.ErrNoRows) {
		return Challenge{}, Device{}, ErrNotFound
	}
	if err != nil {
		return Challenge{}, Device{}, err
	}
	if c.UsedAt != nil {
		return Challenge{}, Device{}, ErrAlreadyUsed
	}
	if time.Now().After(c.ExpiresAt) {
		return Challenge{}, Device{}, ErrExpired
	}
	if _, err := tx.Exec(ctx,
		`UPDATE login_challenges SET used_at=now() WHERE id=$1`, id); err != nil {
		return Challenge{}, Device{}, err
	}
	var d Device
	err = tx.QueryRow(ctx, `
		SELECT id, account_id, ed25519_pub, name, status, created_at, last_seen_at
		FROM devices WHERE id=$1`, c.DeviceID).Scan(
		&d.ID, &d.AccountID, &d.Ed25519Pub, &d.Name, &d.Status, &d.CreatedAt, &d.LastSeenAt)
	if err != nil {
		return Challenge{}, Device{}, err
	}
	if err := tx.Commit(ctx); err != nil {
		return Challenge{}, Device{}, err
	}
	return c, d, nil
}

func (s *Store) Recover(ctx context.Context, in RecoverInput) (Account, Device, error) {
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return Account{}, Device{}, err
	}
	defer tx.Rollback(ctx)

	var a Account
	err = tx.QueryRow(ctx, `
		SELECT id, handle, handle_key, password_hash, status, role, trust_level,
		       ban_reason, banned_at, created_at, updated_at, terms_version,
		       terms_accepted_at, deleted_at, legal_hold
		FROM accounts WHERE id=$1 FOR UPDATE`, in.AccountID).Scan(
		&a.ID, &a.Handle, &a.HandleKey, &a.PasswordHash, &a.Status, &a.Role,
		&a.TrustLevel, &a.BanReason, &a.BannedAt, &a.CreatedAt, &a.UpdatedAt,
		&a.TermsVersion, &a.TermsAcceptedAt, &a.DeletedAt, &a.LegalHold)
	if errors.Is(err, pgx.ErrNoRows) {
		return Account{}, Device{}, ErrNotFound
	}
	if err != nil {
		return Account{}, Device{}, err
	}
	if a.Status != "active" {
		return Account{}, Device{}, errors.New("account is not active")
	}

	var codeID int64
	err = tx.QueryRow(ctx, `
		SELECT id FROM recovery_codes
		WHERE account_id=$1 AND code_hash=$2 AND used_at IS NULL
		FOR UPDATE`, in.AccountID, in.RecoveryHash).Scan(&codeID)
	if errors.Is(err, pgx.ErrNoRows) {
		return Account{}, Device{}, ErrNotFound
	}
	if err != nil {
		return Account{}, Device{}, err
	}
	if _, err := tx.Exec(ctx,
		`UPDATE recovery_codes SET used_at=now() WHERE id=$1`, codeID); err != nil {
		return Account{}, Device{}, err
	}
	if _, err := tx.Exec(ctx,
		`UPDATE recovery_codes SET used_at=now() WHERE account_id=$1 AND used_at IS NULL`, in.AccountID); err != nil {
		return Account{}, Device{}, err
	}
	if _, err := tx.Exec(ctx,
		`UPDATE accounts SET password_hash=$1, updated_at=now() WHERE id=$2`,
		in.PasswordHash, in.AccountID); err != nil {
		return Account{}, Device{}, err
	}
	if _, err := tx.Exec(ctx,
		`UPDATE sessions SET revoked_at=now() WHERE account_id=$1 AND revoked_at IS NULL`,
		in.AccountID); err != nil {
		return Account{}, Device{}, err
	}

	// Reuse this device key if it already belongs to the account; otherwise
	// revoke old devices and enroll the new one.
	var existingDeviceID, existingAccountID uuid.UUID
	err = tx.QueryRow(ctx,
		`SELECT id, account_id FROM devices WHERE ed25519_pub=$1`, in.DevicePub).Scan(&existingDeviceID, &existingAccountID)
	switch {
	case errors.Is(err, pgx.ErrNoRows):
		if _, err := tx.Exec(ctx,
			`UPDATE devices SET status='revoked' WHERE account_id=$1 AND status='active'`,
			in.AccountID); err != nil {
			return Account{}, Device{}, err
		}
		if _, err := tx.Exec(ctx, `
			INSERT INTO devices(id, account_id, ed25519_pub, name)
			VALUES($1,$2,$3,$4)`,
			in.DeviceID, in.AccountID, in.DevicePub, in.DeviceName); err != nil {
			if isUnique(err) {
				return Account{}, Device{}, ErrDuplicate
			}
			return Account{}, Device{}, err
		}
	case err != nil:
		return Account{}, Device{}, err
	default:
		if existingAccountID != in.AccountID {
			return Account{}, Device{}, ErrDeviceMismatch
		}
		if _, err := tx.Exec(ctx,
			`UPDATE devices SET status='revoked' WHERE account_id=$1 AND id<>$2`,
			in.AccountID, existingDeviceID); err != nil {
			return Account{}, Device{}, err
		}
		if _, err := tx.Exec(ctx, `
			UPDATE devices SET name=$1, status='active'
			WHERE id=$2`,
			in.DeviceName, existingDeviceID); err != nil {
			return Account{}, Device{}, err
		}
		in.DeviceID = existingDeviceID
	}

	for _, h := range in.RecoveryHashes {
		if _, err := tx.Exec(ctx,
			`INSERT INTO recovery_codes(account_id, code_hash) VALUES($1,$2)`,
			in.AccountID, h); err != nil {
			return Account{}, Device{}, err
		}
	}
	if _, err := tx.Exec(ctx, `
		INSERT INTO sessions(id, account_id, device_id, access_hash, refresh_hash,
			access_expires_at, refresh_expires_at, client_ip, user_agent)
		VALUES($1,$2,$3,$4,$5,$6,$7,$8,$9)`,
		in.Session.SessionID, in.AccountID, in.DeviceID, in.Session.AccessHash,
		in.Session.RefreshHash, in.Session.AccessExpiresAt, in.Session.RefreshExpires,
		in.Session.ClientIP, in.Session.UserAgent); err != nil {
		return Account{}, Device{}, err
	}
	if _, err := tx.Exec(ctx, `
		INSERT INTO audit_log(actor, action, target, metadata, source_ip)
		VALUES($1,'account.recover',$2,jsonb_build_object('handle',$3::text),$4)`,
		in.Actor, in.AccountID.String(), a.Handle, in.ClientIP); err != nil {
		return Account{}, Device{}, err
	}
	if err := tx.Commit(ctx); err != nil {
		return Account{}, Device{}, err
	}
	a.PasswordHash = in.PasswordHash
	d := Device{ID: in.DeviceID, AccountID: in.AccountID, Ed25519Pub: in.DevicePub, Name: in.DeviceName, Status: "active"}
	return a, d, nil
}

func normalizeIP(raw string) (string, bool) {
	addr, err := netip.ParseAddr(strings.TrimSpace(raw))
	if err != nil {
		return "", false
	}
	return addr.Unmap().String(), true
}

func (s *Store) BanAccount(ctx context.Context, accountID uuid.UUID, reason, actor, ip string) (string, error) {
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return "", err
	}
	defer tx.Rollback(ctx)
	var handle string
	err = tx.QueryRow(ctx, `
		UPDATE accounts SET status='banned', ban_reason=$2, banned_at=now(), updated_at=now()
		WHERE id=$1 RETURNING handle`, accountID, reason).Scan(&handle)
	if errors.Is(err, pgx.ErrNoRows) {
		return "", ErrNotFound
	}
	if err != nil {
		return "", err
	}
	if _, err := tx.Exec(ctx,
		`UPDATE sessions SET revoked_at=now() WHERE account_id=$1 AND revoked_at IS NULL`,
		accountID); err != nil {
		return "", err
	}
	// Ban every IP observed on this account's sessions. This can affect other
	// accounts behind the same NAT; the operator sees the ban in the audit log.
	rows, err := tx.Query(ctx,
		`SELECT DISTINCT client_ip FROM sessions WHERE account_id=$1 AND client_ip <> ''`,
		accountID)
	if err != nil {
		return "", err
	}
	var ips []string
	for rows.Next() {
		var raw string
		if err := rows.Scan(&raw); err != nil {
			rows.Close()
			return "", err
		}
		if normalized, ok := normalizeIP(raw); ok {
			ips = append(ips, normalized)
		}
	}
	rows.Close()
	if err := rows.Err(); err != nil {
		return "", err
	}
	for _, bannedIP := range ips {
		if _, err := tx.Exec(ctx, `
			INSERT INTO ip_bans(ip, reason, source_account_id, created_by)
			VALUES($1::inet, $2, $3, $4)
			ON CONFLICT (ip) DO UPDATE SET
				reason=EXCLUDED.reason,
				source_account_id=EXCLUDED.source_account_id,
				created_by=EXCLUDED.created_by,
				created_at=now()`,
			bannedIP, reason, accountID, actor); err != nil {
			return "", err
		}
	}
	if _, err := tx.Exec(ctx, `
		INSERT INTO audit_log(actor, action, target, metadata, source_ip)
		VALUES($1,'account.ban',$2,jsonb_build_object('handle',$3::text,'reason',$4::text,'banned_ips',$5::int),$6)`,
		actor, accountID.String(), handle, reason, len(ips), ip); err != nil {
		return "", err
	}
	return handle, tx.Commit(ctx)
}

func (s *Store) UnbanAccount(ctx context.Context, accountID uuid.UUID, actor, ip string) (string, error) {
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return "", err
	}
	defer tx.Rollback(ctx)
	var handle string
	err = tx.QueryRow(ctx, `
		UPDATE accounts SET status='active', ban_reason='', banned_at=NULL, updated_at=now()
		WHERE id=$1 RETURNING handle`, accountID).Scan(&handle)
	if errors.Is(err, pgx.ErrNoRows) {
		return "", ErrNotFound
	}
	if err != nil {
		return "", err
	}
	if _, err := tx.Exec(ctx,
		`DELETE FROM ip_bans WHERE source_account_id=$1`, accountID); err != nil {
		return "", err
	}
	if _, err := tx.Exec(ctx, `
		INSERT INTO audit_log(actor, action, target, metadata, source_ip)
		VALUES($1,'account.unban',$2,jsonb_build_object('handle',$3::text),$4)`,
		actor, accountID.String(), handle, ip); err != nil {
		return "", err
	}
	return handle, tx.Commit(ctx)
}

func (s *Store) ListAccounts(ctx context.Context, query string, limit int) ([]Account, error) {
	if limit <= 0 || limit > 200 {
		limit = 50
	}
	rows, err := s.pool.Query(ctx, `
		SELECT id, handle, handle_key, password_hash, status, role, trust_level,
		       ban_reason, banned_at, created_at, updated_at, terms_version,
		       terms_accepted_at, deleted_at, legal_hold
		FROM accounts
		WHERE $1='' OR handle_key LIKE '%' || lower($1) || '%'
		ORDER BY created_at DESC LIMIT $2`, query, limit)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []Account
	for rows.Next() {
		var a Account
		if err := rows.Scan(&a.ID, &a.Handle, &a.HandleKey, &a.PasswordHash,
			&a.Status, &a.Role, &a.TrustLevel, &a.BanReason, &a.BannedAt, &a.CreatedAt,
			&a.UpdatedAt, &a.TermsVersion, &a.TermsAcceptedAt, &a.DeletedAt, &a.LegalHold); err != nil {
			return nil, err
		}
		out = append(out, a)
	}
	return out, rows.Err()
}

func (s *Store) Audit(ctx context.Context, limit int) ([]AuditEntry, error) {
	if limit <= 0 || limit > 500 {
		limit = 50
	}
	rows, err := s.pool.Query(ctx, `
		SELECT actor, action, target, metadata::text, source_ip, created_at
		FROM audit_log ORDER BY created_at DESC LIMIT $1`, limit)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []AuditEntry
	for rows.Next() {
		var a AuditEntry
		if err := rows.Scan(&a.Actor, &a.Action, &a.Target, &a.Metadata, &a.SourceIP, &a.CreatedAt); err != nil {
			return nil, err
		}
		out = append(out, a)
	}
	return out, rows.Err()
}

type AuditEntry struct {
	Actor     string    `json:"actor"`
	Action    string    `json:"action"`
	Target    string    `json:"target"`
	Metadata  string    `json:"metadata"`
	SourceIP  string    `json:"source_ip"`
	CreatedAt time.Time `json:"created_at"`
}

func (s *Store) AddAudit(ctx context.Context, actor, action, target, metadata, ip string) error {
	_, err := s.pool.Exec(ctx, `
		INSERT INTO audit_log(actor, action, target, metadata, source_ip)
		VALUES($1,$2,$3,$4::jsonb,$5)`, actor, action, target, metadata, ip)
	return err
}

func (s *Store) IsIPBanned(ctx context.Context, raw string) (bool, error) {
	ip, ok := normalizeIP(raw)
	if !ok {
		return false, nil
	}
	var banned bool
	err := s.pool.QueryRow(ctx,
		`SELECT EXISTS(SELECT 1 FROM ip_bans WHERE ip=$1::inet)`, ip).Scan(&banned)
	return banned, err
}

func (s *Store) SetRole(ctx context.Context, accountID uuid.UUID, role string) error {
	if role != "user" && role != "admin" {
		return errors.New("invalid role")
	}
	_, err := s.pool.Exec(ctx,
		`UPDATE accounts SET role=$2, updated_at=now() WHERE id=$1`, accountID, role)
	return err
}

type Stats struct {
	Total  int
	Active int
	Banned int
}

func (s *Store) Stats(ctx context.Context) (Stats, error) {
	var st Stats
	err := s.pool.QueryRow(ctx, `
		SELECT count(*),
		       count(*) FILTER (WHERE status='active'),
		       count(*) FILTER (WHERE status='banned')
		FROM accounts`).Scan(&st.Total, &st.Active, &st.Banned)
	return st, err
}

func (s *Store) Ping(ctx context.Context) error { return s.pool.Ping(ctx) }
