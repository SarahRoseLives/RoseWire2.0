package roommanifest

import (
	"bytes"
	"crypto/ed25519"
	"encoding/binary"
	"encoding/hex"
	"testing"
)

func buildManifest(t *testing.T, pub ed25519.PublicKey, priv ed25519.PrivateKey, id []byte) []byte {
	body := &bytes.Buffer{}
	_ = binary.Write(body, binary.LittleEndian, uint16(1))
	body.Write(id)
	putStr := func(s string) {
		_ = binary.Write(body, binary.LittleEndian, uint32(len(s)))
		body.WriteString(s)
	}
	putStr("Test room")
	putStr("topic")
	body.WriteByte(0)
	body.Write(pub)
	_ = binary.Write(body, binary.LittleEndian, uint16(1))
	body.Write(pub)
	_ = binary.Write(body, binary.LittleEndian, uint64(123))
	msg := append([]byte(manifestDomain), body.Bytes()...)
	sig := ed25519.Sign(priv, msg)
	out := &bytes.Buffer{}
	_ = binary.Write(out, binary.LittleEndian, uint32(body.Len()))
	out.Write(body.Bytes())
	_ = binary.Write(out, binary.LittleEndian, uint32(len(sig)))
	out.Write(sig)
	return out.Bytes()
}

func TestParseAndVerify(t *testing.T) {
	pub, priv, err := ed25519.GenerateKey(nil)
	if err != nil {
		t.Fatal(err)
	}
	id := bytes.Repeat([]byte{0x42}, 32)
	m, err := Parse(buildManifest(t, pub, priv, id))
	if err != nil {
		t.Fatal(err)
	}
	if m.IDHex != hex.EncodeToString(id) || m.Name != "Test room" || !m.IsAdmin(pub) {
		t.Fatalf("unexpected manifest: %+v", m)
	}
	bad := buildManifest(t, pub, priv, id)
	bad[len(bad)-1] ^= 1
	if _, err := Parse(bad); err == nil {
		t.Fatal("tampered signature accepted")
	}
}
