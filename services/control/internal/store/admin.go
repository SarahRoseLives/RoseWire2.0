package store

import (
	"context"
	"time"

	"github.com/google/uuid"
)

type AdminDevice struct {
	ID         uuid.UUID  `json:"id"`
	Name       string     `json:"name"`
	Status     string     `json:"status"`
	PublicKey  string     `json:"public_key"`
	CreatedAt  time.Time  `json:"created_at"`
	LastSeenAt *time.Time `json:"last_seen_at,omitempty"`
}

type AdminSession struct {
	ID               uuid.UUID  `json:"id"`
	DeviceID         uuid.UUID  `json:"device_id"`
	CreatedAt        time.Time  `json:"created_at"`
	AccessExpiresAt  time.Time  `json:"access_expires_at"`
	RefreshExpiresAt time.Time  `json:"refresh_expires_at"`
	RevokedAt        *time.Time `json:"revoked_at,omitempty"`
	ClientIP         string     `json:"client_ip"`
	UserAgent        string     `json:"user_agent"`
}

type RecoveryStats struct {
	Total  int `json:"total"`
	Unused int `json:"unused"`
}

type AdminIPBan struct {
	IP              string     `json:"ip"`
	Reason          string     `json:"reason"`
	SourceAccountID *uuid.UUID `json:"source_account_id,omitempty"`
	CreatedBy       string     `json:"created_by"`
	CreatedAt       time.Time  `json:"created_at"`
	LegalHold       bool       `json:"legal_hold"`
}

type AdminRoom struct {
	ID             string     `json:"id"`
	Name           string     `json:"name"`
	Topic          string     `json:"topic"`
	OwnerAccountID *uuid.UUID `json:"owner_account_id,omitempty"`
	CreatedAt      time.Time  `json:"created_at"`
	UpdatedAt      time.Time  `json:"updated_at"`
	Members        int        `json:"members"`
	LegalHold      bool       `json:"legal_hold"`
}

func (s *Store) ListDevices(ctx context.Context, accountID uuid.UUID) ([]AdminDevice, error) {
	rows, err := s.pool.Query(ctx, `
		SELECT id, name, status, encode(ed25519_pub, 'hex'), created_at, last_seen_at
		FROM devices WHERE account_id=$1 ORDER BY created_at`, accountID)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []AdminDevice
	for rows.Next() {
		var d AdminDevice
		if err := rows.Scan(&d.ID, &d.Name, &d.Status, &d.PublicKey, &d.CreatedAt,
			&d.LastSeenAt); err != nil {
			return nil, err
		}
		out = append(out, d)
	}
	return out, rows.Err()
}

func (s *Store) ListSessions(ctx context.Context, accountID uuid.UUID) ([]AdminSession, error) {
	rows, err := s.pool.Query(ctx, `
		SELECT id, device_id, created_at, access_expires_at, refresh_expires_at,
		       revoked_at, client_ip, user_agent
		FROM sessions WHERE account_id=$1 ORDER BY created_at DESC`, accountID)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []AdminSession
	for rows.Next() {
		var x AdminSession
		if err := rows.Scan(&x.ID, &x.DeviceID, &x.CreatedAt, &x.AccessExpiresAt,
			&x.RefreshExpiresAt, &x.RevokedAt, &x.ClientIP, &x.UserAgent); err != nil {
			return nil, err
		}
		out = append(out, x)
	}
	return out, rows.Err()
}

func (s *Store) RecoveryStats(ctx context.Context, accountID uuid.UUID) (RecoveryStats, error) {
	var x RecoveryStats
	err := s.pool.QueryRow(ctx, `
		SELECT count(*), count(*) FILTER (WHERE used_at IS NULL)
		FROM recovery_codes WHERE account_id=$1`, accountID).Scan(&x.Total, &x.Unused)
	return x, err
}

func (s *Store) ListIPBans(ctx context.Context, limit int) ([]AdminIPBan, error) {
	if limit <= 0 || limit > 2000 {
		limit = 500
	}
	rows, err := s.pool.Query(ctx, `
		SELECT host(ip), reason, source_account_id, created_by, created_at, legal_hold
		FROM ip_bans ORDER BY created_at DESC LIMIT $1`, limit)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []AdminIPBan
	for rows.Next() {
		var x AdminIPBan
		if err := rows.Scan(&x.IP, &x.Reason, &x.SourceAccountID, &x.CreatedBy,
			&x.CreatedAt, &x.LegalHold); err != nil {
			return nil, err
		}
		out = append(out, x)
	}
	return out, rows.Err()
}

func (s *Store) UnbanIP(ctx context.Context, ip string) error {
	_, err := s.pool.Exec(ctx, `DELETE FROM ip_bans WHERE ip=$1::inet`, ip)
	return err
}

func (s *Store) SetAccountLegalHold(ctx context.Context, accountID uuid.UUID, hold bool) error {
	_, err := s.pool.Exec(ctx,
		`UPDATE accounts SET legal_hold=$2, updated_at=now() WHERE id=$1`, accountID, hold)
	return err
}

func (s *Store) SetIPBanLegalHold(ctx context.Context, ip string, hold bool) error {
	_, err := s.pool.Exec(ctx,
		`UPDATE ip_bans SET legal_hold=$2 WHERE ip=$1::inet`, ip, hold)
	return err
}

func (s *Store) ListRooms(ctx context.Context, limit int) ([]AdminRoom, error) {
	if limit <= 0 || limit > 2000 {
		limit = 500
	}
	rows, err := s.pool.Query(ctx, `
		SELECT r.room_id, r.name, r.topic, r.owner_account_id, r.created_at,
		       r.updated_at, count(m.account_id)::int, r.legal_hold
		FROM rooms r LEFT JOIN room_members m ON m.room_id=r.room_id
		GROUP BY r.room_id
		ORDER BY r.updated_at DESC LIMIT $1`, limit)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []AdminRoom
	for rows.Next() {
		var x AdminRoom
		if err := rows.Scan(&x.ID, &x.Name, &x.Topic, &x.OwnerAccountID,
			&x.CreatedAt, &x.UpdatedAt, &x.Members, &x.LegalHold); err != nil {
			return nil, err
		}
		out = append(out, x)
	}
	return out, rows.Err()
}

func (s *Store) SetRoomLegalHold(ctx context.Context, roomID string, hold bool) error {
	_, err := s.pool.Exec(ctx,
		`UPDATE rooms SET legal_hold=$2, updated_at=now() WHERE room_id=$1`, roomID, hold)
	return err
}

type AdminAccountRoom struct {
	ID       string    `json:"id"`
	Name     string    `json:"name"`
	Role     string    `json:"role"`
	Status   string    `json:"status"`
	JoinedAt time.Time `json:"joined_at"`
	LastSeen time.Time `json:"last_seen"`
}

func (s *Store) RoomsForAccount(ctx context.Context, accountID uuid.UUID) ([]AdminAccountRoom, error) {
	rows, err := s.pool.Query(ctx, `
		SELECT r.room_id, r.name, m.role, m.status, m.joined_at, m.last_seen
		FROM room_members m JOIN rooms r ON r.room_id=m.room_id
		WHERE m.account_id=$1 ORDER BY r.name`, accountID)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []AdminAccountRoom
	for rows.Next() {
		var x AdminAccountRoom
		if err := rows.Scan(&x.ID, &x.Name, &x.Role, &x.Status, &x.JoinedAt,
			&x.LastSeen); err != nil {
			return nil, err
		}
		out = append(out, x)
	}
	return out, rows.Err()
}
