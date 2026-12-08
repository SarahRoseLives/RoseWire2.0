package store

import (
	"context"
	"errors"
	"time"

	"github.com/google/uuid"
	"github.com/jackc/pgx/v5"
)

var (
	ErrRoomBanned   = errors.New("room membership is banned")
	ErrRoomMismatch = errors.New("room metadata mismatch")
)

type Room struct {
	ID             string
	Name           string
	Topic          string
	CreatorPub     []byte
	OwnerAccountID *uuid.UUID
	CreatedAt      time.Time
}

type RoomMember struct {
	AccountID string    `json:"account_id"`
	Handle    string    `json:"handle"`
	Role      string    `json:"role"`
	Status    string    `json:"status"`
	JoinedAt  time.Time `json:"joined_at"`
	LastSeen  time.Time `json:"last_seen"`
}

func (s *Store) FindAccountByDevicePub(ctx context.Context, pub []byte) (Account, error) {
	var a Account
	err := s.pool.QueryRow(ctx, `
		SELECT a.id, a.handle, a.handle_key, a.password_hash, a.status, a.role,
		       a.trust_level, a.ban_reason, a.banned_at, a.created_at
		FROM accounts a JOIN devices d ON d.account_id=a.id
		WHERE d.ed25519_pub=$1`, pub).Scan(
		&a.ID, &a.Handle, &a.HandleKey, &a.PasswordHash, &a.Status, &a.Role,
		&a.TrustLevel, &a.BanReason, &a.BannedAt, &a.CreatedAt)
	if errors.Is(err, pgx.ErrNoRows) {
		return Account{}, ErrNotFound
	}
	return a, err
}

func (s *Store) EnsureRoom(ctx context.Context, roomID, name, topic string, creatorPub []byte, ownerAccountID *uuid.UUID) (Room, error) {
	if _, err := s.pool.Exec(ctx, `
		INSERT INTO rooms(room_id, name, topic, creator_pub, owner_account_id)
		VALUES($1,$2,$3,$4,$5)
		ON CONFLICT (room_id) DO NOTHING`,
		roomID, name, topic, creatorPub, ownerAccountID); err != nil {
		return Room{}, err
	}
	var r Room
	err := s.pool.QueryRow(ctx, `
		SELECT room_id, name, topic, creator_pub, owner_account_id, created_at
		FROM rooms WHERE room_id=$1`, roomID).Scan(
		&r.ID, &r.Name, &r.Topic, &r.CreatorPub, &r.OwnerAccountID, &r.CreatedAt)
	if errors.Is(err, pgx.ErrNoRows) {
		return Room{}, ErrNotFound
	}
	if err != nil {
		return Room{}, err
	}
	if string(r.CreatorPub) != string(creatorPub) {
		return Room{}, ErrRoomMismatch
	}
	if ownerAccountID != nil && r.OwnerAccountID != nil && *r.OwnerAccountID != *ownerAccountID {
		return Room{}, ErrRoomMismatch
	}
	if ownerAccountID != nil && r.OwnerAccountID == nil {
		if _, err := s.pool.Exec(ctx,
			`UPDATE rooms SET owner_account_id=$2, updated_at=now() WHERE room_id=$1`,
			roomID, *ownerAccountID); err != nil {
			return Room{}, err
		}
		r.OwnerAccountID = ownerAccountID
	}
	return r, nil
}

func (s *Store) JoinRoom(ctx context.Context, roomID string, accountID uuid.UUID) (string, error) {
	var banned bool
	if err := s.pool.QueryRow(ctx, `
		SELECT EXISTS(SELECT 1 FROM room_bans WHERE room_id=$1 AND account_id=$2)`,
		roomID, accountID).Scan(&banned); err != nil {
		return "", err
	}
	if banned {
		return "", ErrRoomBanned
	}
	var role, status string
	err := s.pool.QueryRow(ctx, `
		SELECT role, status FROM room_members WHERE room_id=$1 AND account_id=$2`,
		roomID, accountID).Scan(&role, &status)
	if err == nil {
		if status != "active" {
			return "", ErrRoomBanned
		}
		_, _ = s.pool.Exec(ctx,
			`UPDATE room_members SET last_seen=now() WHERE room_id=$1 AND account_id=$2`,
			roomID, accountID)
		return role, nil
	}
	if !errors.Is(err, pgx.ErrNoRows) {
		return "", err
	}
	var owner *uuid.UUID
	if err := s.pool.QueryRow(ctx,
		`SELECT owner_account_id FROM rooms WHERE room_id=$1`, roomID).Scan(&owner); err != nil {
		if errors.Is(err, pgx.ErrNoRows) {
			return "", ErrNotFound
		}
		return "", err
	}
	role = "member"
	if owner != nil && *owner == accountID {
		role = "owner"
	}
	if _, err := s.pool.Exec(ctx, `
		INSERT INTO room_members(room_id, account_id, role, status)
		VALUES($1,$2,$3,'active')
		ON CONFLICT (room_id, account_id) DO NOTHING`, roomID, accountID, role); err != nil {
		return "", err
	}
	return role, nil
}

func (s *Store) RoomMembership(ctx context.Context, roomID string, accountID uuid.UUID) (string, string, error) {
	var role, status string
	err := s.pool.QueryRow(ctx, `
		SELECT role, status FROM room_members WHERE room_id=$1 AND account_id=$2`,
		roomID, accountID).Scan(&role, &status)
	if errors.Is(err, pgx.ErrNoRows) {
		return "", "", ErrNotFound
	}
	return role, status, err
}

func (s *Store) ListRoomMembers(ctx context.Context, roomID string, limit int) ([]RoomMember, error) {
	if limit <= 0 || limit > 500 {
		limit = 100
	}
	rows, err := s.pool.Query(ctx, `
		SELECT m.account_id, a.handle, m.role, m.status, m.joined_at, m.last_seen
		FROM room_members m JOIN accounts a ON a.id=m.account_id
		WHERE m.room_id=$1
		ORDER BY CASE m.role WHEN 'owner' THEN 0 WHEN 'moderator' THEN 1 ELSE 2 END,
		         a.handle ASC
		LIMIT $2`, roomID, limit)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []RoomMember
	for rows.Next() {
		var m RoomMember
		if err := rows.Scan(&m.AccountID, &m.Handle, &m.Role, &m.Status,
			&m.JoinedAt, &m.LastSeen); err != nil {
			return nil, err
		}
		out = append(out, m)
	}
	return out, rows.Err()
}

func (s *Store) BanRoomMember(ctx context.Context, roomID string, target, by uuid.UUID, reason string) error {
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return err
	}
	defer tx.Rollback(ctx)
	if _, err := tx.Exec(ctx, `
		INSERT INTO room_bans(room_id, account_id, banned_by, reason)
		VALUES($1,$2,$3,$4)
		ON CONFLICT (room_id, account_id) DO UPDATE SET
			banned_by=EXCLUDED.banned_by, reason=EXCLUDED.reason, created_at=now()`,
		roomID, target, by, reason); err != nil {
		return err
	}
	if _, err := tx.Exec(ctx, `
		UPDATE room_members SET status='banned'
		WHERE room_id=$1 AND account_id=$2`, roomID, target); err != nil {
		return err
	}
	if _, err := tx.Exec(ctx, `
		INSERT INTO audit_log(actor, action, target, metadata, source_ip)
		VALUES($1,'room.ban',$2,jsonb_build_object('room',$3::text,'target',$4::text),'')`,
		"account:"+by.String(), target.String(), roomID, target.String()); err != nil {
		return err
	}
	return tx.Commit(ctx)
}

func (s *Store) UnbanRoomMember(ctx context.Context, roomID string, target, by uuid.UUID) error {
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return err
	}
	defer tx.Rollback(ctx)
	if _, err := tx.Exec(ctx,
		`DELETE FROM room_bans WHERE room_id=$1 AND account_id=$2`, roomID, target); err != nil {
		return err
	}
	if _, err := tx.Exec(ctx, `
		UPDATE room_members SET status='active' WHERE room_id=$1 AND account_id=$2`,
		roomID, target); err != nil {
		return err
	}
	if _, err := tx.Exec(ctx, `
		INSERT INTO audit_log(actor, action, target, metadata, source_ip)
		VALUES($1,'room.unban',$2,jsonb_build_object('room',$3::text,'target',$4::text),'')`,
		"account:"+by.String(), target.String(), roomID, target.String()); err != nil {
		return err
	}
	return tx.Commit(ctx)
}

func (s *Store) SetRoomRole(ctx context.Context, roomID string, target, by uuid.UUID, role string) error {
	if role != "member" && role != "moderator" && role != "owner" {
		return errors.New("invalid role")
	}
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return err
	}
	defer tx.Rollback(ctx)
	if role == "owner" {
		if _, err := tx.Exec(ctx, `
			UPDATE room_members SET role='moderator'
			WHERE room_id=$1 AND role='owner' AND account_id<>$2`, roomID, target); err != nil {
			return err
		}
		if _, err := tx.Exec(ctx, `
			UPDATE rooms SET owner_account_id=$2, updated_at=now() WHERE room_id=$1`,
			roomID, target); err != nil {
			return err
		}
	}
	tag, err := tx.Exec(ctx, `
		UPDATE room_members SET role=$3 WHERE room_id=$1 AND account_id=$2`,
		roomID, target, role)
	if err != nil {
		return err
	}
	if tag.RowsAffected() == 0 {
		return ErrNotFound
	}
	if _, err := tx.Exec(ctx, `
		INSERT INTO audit_log(actor, action, target, metadata, source_ip)
		VALUES($1,'room.role',$2,jsonb_build_object('room',$3::text,'target',$4::text,'role',$5::text),'')`,
		"account:"+by.String(), target.String(), roomID, target.String(), role); err != nil {
		return err
	}
	return tx.Commit(ctx)
}

func (s *Store) IsRoomBanned(ctx context.Context, roomID string, accountID uuid.UUID) (bool, error) {
	var banned bool
	err := s.pool.QueryRow(ctx,
		`SELECT EXISTS(SELECT 1 FROM room_bans WHERE room_id=$1 AND account_id=$2)`,
		roomID, accountID).Scan(&banned)
	return banned, err
}
