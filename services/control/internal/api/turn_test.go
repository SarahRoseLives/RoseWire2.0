package api

import (
	"testing"
	"time"
)

func TestTurnCredentialFormat(t *testing.T) {
	expires := time.Unix(1700000000, 0).UTC()
	user, pass := turnCredentialAt("secret", "account-id", expires)
	if user != "1700000000:account-id" {
		t.Fatalf("unexpected username: %s", user)
	}
	if pass != "TY/HgcqZ0sXvPi0sqzmkk1jpThU=" {
		t.Fatalf("unexpected password: %s", pass)
	}
}
