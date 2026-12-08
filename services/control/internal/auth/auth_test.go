package auth

import (
	"bytes"
	"crypto/ed25519"
	"encoding/base64"
	"encoding/binary"
	"testing"
	"time"

	"github.com/google/uuid"
)

func TestPasswordHashAndVerify(t *testing.T) {
	hash, err := HashPassword("correct horse battery staple")
	if err != nil {
		t.Fatal(err)
	}
	if !VerifyPassword(hash, "correct horse battery staple") {
		t.Fatal("valid password rejected")
	}
	if VerifyPassword(hash, "wrong password") {
		t.Fatal("wrong password accepted")
	}
	if VerifyPassword("garbage", "anything") {
		t.Fatal("garbage hash accepted")
	}
}

func TestRecoveryCodes(t *testing.T) {
	codes, err := NewRecoveryCodes(10)
	if err != nil {
		t.Fatal(err)
	}
	if len(codes) != 10 {
		t.Fatalf("got %d codes", len(codes))
	}
	seen := map[string]bool{}
	for _, code := range codes {
		if seen[code] {
			t.Fatalf("duplicate recovery code %q", code)
		}
		seen[code] = true
	}
	_, priv, err := ed25519.GenerateKey(nil)
	if err != nil {
		t.Fatal(err)
	}
	m := NewManager(priv, nil)
	if !bytes.Equal(m.HashRecoveryCode(codes[0]), m.HashRecoveryCode(" "+codes[0]+" ")) {
		t.Fatal("normalization mismatch")
	}
	if bytes.Equal(m.HashRecoveryCode(codes[0]), m.HashRecoveryCode(codes[1])) {
		t.Fatal("different codes hashed the same")
	}
}

func TestHandleValidation(t *testing.T) {
	valid := []string{"abc", "Alice_1", "a.b-c", "a" + string(bytes.Repeat([]byte("b"), 31))}
	for _, h := range valid {
		if err := ValidateHandle(h); err != nil {
			t.Errorf("%q should be valid: %v", h, err)
		}
	}
	for _, h := range []string{"", "a", "ab", "_abc", "abc_", "a b", "abc!", "a" + string(bytes.Repeat([]byte("b"), 32))} {
		if err := ValidateHandle(h); err == nil {
			t.Errorf("%q should be invalid", h)
		}
	}
}

func TestDeviceCertificate(t *testing.T) {
	pub, priv, err := ed25519.GenerateKey(nil)
	if err != nil {
		t.Fatal(err)
	}
	m := NewManager(priv, []byte("test-pepper"))
	accountID := uuid.New()
	deviceID := uuid.New()
	devicePub := make([]byte, ed25519.PublicKeySize)
	copy(devicePub, pub)
	issued := time.Now().Truncate(time.Second)
	expires := issued.Add(7 * 24 * time.Hour)
	handle := "test_handle"
	cert, err := base64.RawURLEncoding.DecodeString(
		m.IssueDeviceCert(accountID, deviceID, devicePub, 1, issued, expires, handle))
	if err != nil {
		t.Fatal(err)
	}
	bodyLen := len(cert) - ed25519.SignatureSize
	if string(cert[:4]) != "RWC2" {
		t.Fatal("bad magic")
	}
	if !bytes.Equal(cert[4:20], accountID[:]) || !bytes.Equal(cert[20:36], deviceID[:]) {
		t.Fatal("bad IDs")
	}
	if !bytes.Equal(cert[36:68], devicePub) || cert[68] != 1 {
		t.Fatal("bad device fields")
	}
	if binary.BigEndian.Uint64(cert[69:77]) != uint64(issued.Unix()) {
		t.Fatal("bad issued time")
	}
	if binary.BigEndian.Uint64(cert[77:85]) != uint64(expires.Unix()) {
		t.Fatal("bad expiry")
	}
	if !ed25519.Verify(pub, cert[:bodyLen], cert[bodyLen:]) {
		t.Fatal("certificate signature does not verify")
	}
	if string(cert[87:bodyLen]) != handle {
		t.Fatal("bad handle")
	}
	parsed, err := m.VerifyDeviceCert(base64.RawURLEncoding.EncodeToString(cert))
	if err != nil {
		t.Fatalf("verify cert: %v", err)
	}
	if parsed.AccountID != accountID || parsed.DeviceID != deviceID ||
		!bytes.Equal(parsed.DevicePub, devicePub) || parsed.Status != 1 ||
		parsed.Handle != handle {
		t.Fatal("parsed certificate fields mismatch")
	}
}

func TestTokensAreHashed(t *testing.T) {
	token, hash, err := NewToken()
	if err != nil {
		t.Fatal(err)
	}
	if token == "" || len(hash) != 32 {
		t.Fatal("bad token")
	}
	if !bytes.Equal(hash, HashToken(token)) {
		t.Fatal("token hash mismatch")
	}
	token2, _, err := NewToken()
	if err != nil {
		t.Fatal(err)
	}
	if token == token2 {
		t.Fatal("duplicate token")
	}
}
