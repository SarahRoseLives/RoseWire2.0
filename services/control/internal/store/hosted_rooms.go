package store

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"errors"
	"time"
)

type HostedRoom struct {
	RoomID   string
	Mode     string
	Sequence uint64
	Epoch    uint64
	Salt     string
}

type HostedEpoch struct {
	Epoch uint64
	Salt  string
}

type HostedMessage struct {
	ID       string
	SenderID string
	Sender   string
	Cipher   string
	TS       uint64
	Epoch    uint64
	Salt     string
	Sequence uint64
	Created  time.Time
}

func NewRoomSalt() string {
	raw := make([]byte, 32)
	if _, err := rand.Read(raw); err != nil {
		return ""
	}
	return hex.EncodeToString(raw)
}

func (s *Store) LoadHostedRoom(ctx context.Context, roomID string) (HostedRoom, error) {
	if roomID == "" {
		return HostedRoom{}, errors.New("empty room")
	}
	salt := NewRoomSalt()
	if salt == "" {
		return HostedRoom{}, errors.New("could not create room salt")
	}
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return HostedRoom{}, err
	}
	defer tx.Rollback(ctx)
	if _, err := tx.Exec(ctx, `
		INSERT INTO hosted_rooms(room_id, mode, sequence, epoch, epoch_salt)
		VALUES($1, 'p2p', 1, 1, $2)
		ON CONFLICT (room_id) DO NOTHING`, roomID, salt); err != nil {
		return HostedRoom{}, err
	}
	var r HostedRoom
	var seq, epoch int64
	if err := tx.QueryRow(ctx, `
		SELECT room_id, mode, sequence, epoch, epoch_salt
		FROM hosted_rooms WHERE room_id=$1`, roomID).Scan(
		&r.RoomID, &r.Mode, &seq, &epoch, &r.Salt); err != nil {
		return HostedRoom{}, err
	}
	r.Sequence = uint64(seq)
	r.Epoch = uint64(epoch)
	if _, err := tx.Exec(ctx, `
		INSERT INTO hosted_room_epochs(room_id, epoch, salt)
		VALUES($1, $2, $3)
		ON CONFLICT (room_id, epoch) DO NOTHING`, roomID, epoch, r.Salt); err != nil {
		return HostedRoom{}, err
	}
	if err := tx.Commit(ctx); err != nil {
		return HostedRoom{}, err
	}
	return r, nil
}

func (s *Store) LoadHostedEpochs(ctx context.Context, roomID string) ([]HostedEpoch, error) {
	rows, err := s.pool.Query(ctx, `
		SELECT epoch, salt FROM hosted_room_epochs
		WHERE room_id=$1 ORDER BY epoch ASC`, roomID)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []HostedEpoch
	for rows.Next() {
		var e HostedEpoch
		var epoch int64
		if err := rows.Scan(&epoch, &e.Salt); err != nil {
			return nil, err
		}
		e.Epoch = uint64(epoch)
		out = append(out, e)
	}
	return out, rows.Err()
}

func (s *Store) SaveHostedRoomState(ctx context.Context, r HostedRoom) error {
	_, err := s.pool.Exec(ctx, `
		UPDATE hosted_rooms
		SET mode=$2, sequence=$3, epoch=$4, epoch_salt=$5, updated_at=now()
		WHERE room_id=$1`,
		r.RoomID, r.Mode, int64(r.Sequence), int64(r.Epoch), r.Salt)
	return err
}

func (s *Store) AddHostedEpoch(ctx context.Context, roomID string, epoch uint64, salt string) error {
	_, err := s.pool.Exec(ctx, `
		INSERT INTO hosted_room_epochs(room_id, epoch, salt)
		VALUES($1, $2, $3)
		ON CONFLICT (room_id, epoch) DO UPDATE SET salt=EXCLUDED.salt`,
		roomID, int64(epoch), salt)
	return err
}

func (s *Store) HostedHistory(ctx context.Context, roomID string, limit int, since time.Time) ([]HostedMessage, error) {
	if limit <= 0 {
		limit = 1000
	}
	rows, err := s.pool.Query(ctx, `
		SELECT id, sender_id, sender, cipher, ts, epoch, salt, sequence, created_at
		FROM (
			SELECT id, sender_id, sender, cipher, ts, epoch, salt, sequence, created_at
			FROM hosted_room_messages
			WHERE room_id=$1 AND created_at >= $2
			ORDER BY sequence DESC, created_at DESC
			LIMIT $3
		) latest
		ORDER BY sequence ASC, created_at ASC`, roomID, since, limit)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []HostedMessage
	for rows.Next() {
		var m HostedMessage
		var ts, epoch, seq int64
		if err := rows.Scan(&m.ID, &m.SenderID, &m.Sender, &m.Cipher, &ts,
			&epoch, &m.Salt, &seq, &m.Created); err != nil {
			return nil, err
		}
		m.TS = uint64(ts)
		m.Epoch = uint64(epoch)
		m.Sequence = uint64(seq)
		out = append(out, m)
	}
	return out, rows.Err()
}

func (s *Store) AppendHostedMessage(ctx context.Context, roomID string, m HostedMessage) error {
	if _, err := s.pool.Exec(ctx, `
		INSERT INTO hosted_room_messages
			(room_id, id, sender_id, sender, cipher, ts, epoch, salt, sequence)
		VALUES($1,$2,$3,$4,$5,$6,$7,$8,$9)
		ON CONFLICT (room_id, id) DO NOTHING`,
		roomID, m.ID, m.SenderID, m.Sender, m.Cipher, int64(m.TS),
		int64(m.Epoch), m.Salt, int64(m.Sequence)); err != nil {
		return err
	}
	return nil
}

func (s *Store) PruneHostedMessages(ctx context.Context, roomID string, before time.Time, max int) error {
	if _, err := s.pool.Exec(ctx, `
		DELETE FROM hosted_room_messages WHERE room_id=$1 AND created_at < $2`,
		roomID, before); err != nil {
		return err
	}
	if max <= 0 {
		return nil
	}
	_, err := s.pool.Exec(ctx, `
		DELETE FROM hosted_room_messages
		WHERE room_id=$1 AND id IN (
			SELECT id FROM hosted_room_messages
			WHERE room_id=$1
			ORDER BY created_at ASC, sequence ASC
			OFFSET $2
		)`, roomID, max)
	return err
}
