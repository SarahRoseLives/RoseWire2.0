package hub

import (
	"context"
	"testing"
	"time"

	"github.com/google/uuid"
)

func TestConnectionLimits(t *testing.T) {
	s := New(nil, nil, 30, 24, 2, 10, 1, 1)
	account := uuid.New()
	if !s.reserveConnection("203.0.113.1", account) {
		t.Fatal("first connection rejected")
	}
	if s.reserveConnection("203.0.113.1", uuid.New()) {
		t.Fatal("per-IP connection cap was not enforced")
	}
	s.releaseConnection("203.0.113.1", account)
	if !s.reserveConnection("203.0.113.1", uuid.New()) {
		t.Fatal("released connection was not reusable")
	}
}

func TestMessageRateLimit(t *testing.T) {
	s := New(nil, nil, 30, 24, 2, 10, 2, 1)
	account := uuid.New()
	if !s.allowMessage(account) || !s.allowMessage(account) {
		t.Fatal("burst messages rejected")
	}
	if s.allowMessage(account) {
		t.Fatal("message cap was not enforced")
	}
	s.rateMu.Lock()
	s.messageWindows[account].reset = time.Now().Add(-time.Second)
	s.rateMu.Unlock()
	if !s.allowMessage(account) {
		t.Fatal("message window did not reset")
	}
}

func TestRoomsAreEphemeral(t *testing.T) {
	s := New(nil, nil, 30, 24, 2, 10, 2, 1)
	rm, err := s.room(context.Background(), "0011223344556677")
	if err != nil {
		t.Fatal(err)
	}
	if rm.mode != "p2p" || rm.seq == 0 || rm.epoch != 1 || rm.salt == "" {
		t.Fatalf("unexpected new room state: %+v", rm)
	}
	if rm.epochs[1] != rm.salt {
		t.Fatal("initial epoch salt was not registered")
	}
}
