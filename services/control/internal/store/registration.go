package store

import (
	"context"
	"errors"
	"time"

	"github.com/google/uuid"
	"github.com/jackc/pgx/v5"
)

type RegistrationChallenge struct {
	ID         uuid.UUID
	Challenge  []byte
	Difficulty int
	ClientIP   string
	ExpiresAt  time.Time
	UsedAt     *time.Time
}

func (s *Store) CreateRegistrationChallenge(ctx context.Context, in RegistrationChallenge) error {
	_, err := s.pool.Exec(ctx, `
		INSERT INTO registration_challenges(id, challenge, difficulty, client_ip, expires_at)
		VALUES($1,$2,$3,$4,$5)`,
		in.ID, in.Challenge, in.Difficulty, in.ClientIP, in.ExpiresAt)
	return err
}

func (s *Store) ConsumeRegistrationChallenge(ctx context.Context, id uuid.UUID) (RegistrationChallenge, error) {
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return RegistrationChallenge{}, err
	}
	defer tx.Rollback(ctx)
	var c RegistrationChallenge
	err = tx.QueryRow(ctx, `
		SELECT id, challenge, difficulty, client_ip, expires_at, used_at
		FROM registration_challenges WHERE id=$1 FOR UPDATE`, id).Scan(
		&c.ID, &c.Challenge, &c.Difficulty, &c.ClientIP, &c.ExpiresAt, &c.UsedAt)
	if errors.Is(err, pgx.ErrNoRows) {
		return RegistrationChallenge{}, ErrNotFound
	}
	if err != nil {
		return RegistrationChallenge{}, err
	}
	if c.UsedAt != nil {
		return RegistrationChallenge{}, ErrAlreadyUsed
	}
	if time.Now().After(c.ExpiresAt) {
		return RegistrationChallenge{}, ErrExpired
	}
	if _, err := tx.Exec(ctx,
		`UPDATE registration_challenges SET used_at=now() WHERE id=$1`, id); err != nil {
		return RegistrationChallenge{}, err
	}
	if err := tx.Commit(ctx); err != nil {
		return RegistrationChallenge{}, err
	}
	return c, nil
}

func (s *Store) CountAccountsFromIP(ctx context.Context, ip string, since time.Time) (int, error) {
	var count int
	err := s.pool.QueryRow(ctx, `
		SELECT count(DISTINCT account_id)
		FROM sessions WHERE client_ip=$1 AND created_at >= $2`, ip, since).Scan(&count)
	return count, err
}

func (s *Store) PruneRegistrationChallenges(ctx context.Context, before time.Time) error {
	_, err := s.pool.Exec(ctx,
		`DELETE FROM registration_challenges WHERE created_at < $1`, before)
	return err
}
