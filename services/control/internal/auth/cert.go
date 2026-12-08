package auth

import (
	"bytes"
	"crypto/ed25519"
	"crypto/rand"
	"crypto/sha256"
	"encoding/base64"
	"encoding/binary"
	"encoding/hex"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"time"

	"github.com/google/uuid"
)

type Manager struct {
	signingKey     ed25519.PrivateKey
	recoveryPepper []byte
}

type DeviceCert struct {
	AccountID uuid.UUID
	DeviceID  uuid.UUID
	DevicePub []byte
	Status    byte
	Issued    time.Time
	Expires   time.Time
	Handle    string
}

func NewManager(signingKey ed25519.PrivateKey, pepper []byte) *Manager {
	if len(pepper) == 0 {
		seed := signingKey.Seed()
		sum := []byte("rosewire-recovery-pepper-v1")
		sum = append(sum, seed...)
		h := sha256Sum(sum)
		pepper = h
	} else {
		h := sha256Sum(pepper)
		pepper = h
	}
	return &Manager{signingKey: signingKey, recoveryPepper: pepper}
}

func sha256Sum(b []byte) []byte {
	h := sha256.Sum256(b)
	return h[:]
}

func randomRead(b []byte) error {
	_, err := rand.Read(b)
	return err
}

func LoadOrCreateSigningKey(path string) (ed25519.PrivateKey, error) {
	data, err := os.ReadFile(path)
	if err == nil {
		seed, decErr := hex.DecodeString(string(bytes.TrimSpace(data)))
		if decErr != nil || len(seed) != ed25519.SeedSize {
			return nil, fmt.Errorf("invalid signing key file %s", path)
		}
		return ed25519.NewKeyFromSeed(seed), nil
	}
	if !errors.Is(err, os.ErrNotExist) {
		return nil, err
	}
	seed := make([]byte, ed25519.SeedSize)
	if err := randomRead(seed); err != nil {
		return nil, err
	}
	if err := os.MkdirAll(filepath.Dir(path), 0700); err != nil {
		return nil, err
	}
	if err := os.WriteFile(path, []byte(hex.EncodeToString(seed)+"\n"), 0600); err != nil {
		return nil, err
	}
	return ed25519.NewKeyFromSeed(seed), nil
}

func (m *Manager) PublicKeyHex() string {
	pub := m.signingKey.Public().(ed25519.PublicKey)
	return hex.EncodeToString(pub)
}

func (m *Manager) IssueDeviceCert(accountID, deviceID uuid.UUID, devicePub []byte, status byte,
	issued, expires time.Time, handle string) string {
	var body bytes.Buffer
	body.WriteString("RWC2")
	body.Write(accountID[:])
	body.Write(deviceID[:])
	body.Write(devicePub)
	body.WriteByte(status)
	var ts [8]byte
	binary.BigEndian.PutUint64(ts[:], uint64(issued.Unix()))
	body.Write(ts[:])
	binary.BigEndian.PutUint64(ts[:], uint64(expires.Unix()))
	body.Write(ts[:])
	var handleLen [2]byte
	binary.BigEndian.PutUint16(handleLen[:], uint16(len(handle)))
	body.Write(handleLen[:])
	body.WriteString(handle)
	sig := ed25519.Sign(m.signingKey, body.Bytes())
	body.Write(sig)
	return base64.RawURLEncoding.EncodeToString(body.Bytes())
}

func (m *Manager) VerifyDeviceCert(encoded string) (DeviceCert, error) {
	raw, err := base64.RawURLEncoding.DecodeString(encoded)
	if err != nil || len(raw) < 87+ed25519.SignatureSize || string(raw[:4]) != "RWC2" {
		return DeviceCert{}, errors.New("invalid device certificate")
	}
	bodyLen := len(raw) - ed25519.SignatureSize
	body := raw[:bodyLen]
	sig := raw[bodyLen:]
	pub := m.signingKey.Public().(ed25519.PublicKey)
	if !ed25519.Verify(pub, body, sig) {
		return DeviceCert{}, errors.New("device certificate signature is invalid")
	}
	handleLen := int(binary.BigEndian.Uint16(raw[85:87]))
	if handleLen < 0 || 87+handleLen > bodyLen {
		return DeviceCert{}, errors.New("invalid device certificate handle")
	}
	var c DeviceCert
	copy(c.AccountID[:], raw[4:20])
	copy(c.DeviceID[:], raw[20:36])
	c.DevicePub = append([]byte(nil), raw[36:68]...)
	c.Status = raw[68]
	c.Issued = time.Unix(int64(binary.BigEndian.Uint64(raw[69:77])), 0)
	c.Expires = time.Unix(int64(binary.BigEndian.Uint64(raw[77:85])), 0)
	c.Handle = string(raw[87 : 87+handleLen])
	if c.Status != 1 {
		return DeviceCert{}, errors.New("device certificate is not active")
	}
	if time.Now().After(c.Expires) {
		return DeviceCert{}, errors.New("device certificate is expired")
	}
	return c, nil
}
