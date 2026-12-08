package roommanifest

import (
	"bytes"
	"crypto/ed25519"
	"encoding/binary"
	"encoding/hex"
	"errors"
	"strings"
)

const manifestDomain = "RoseWire-channel-manifest-v1"

type Manifest struct {
	IDHex      string
	Name       string
	Topic      string
	CreatorPub []byte
	Admins     [][]byte
	CreatedAt  uint64
	Body       []byte
	Signature  []byte
}

func Parse(encoded []byte) (Manifest, error) {
	r := reader{data: encoded, ok: true}
	body := r.bytes()
	sig := r.bytes()
	if !r.ok || len(body) < 2 || len(sig) != ed25519.SignatureSize {
		return Manifest{}, errors.New("malformed channel manifest")
	}
	br := reader{data: body, ok: true}
	version := br.u16()
	id := br.raw(32)
	if id == nil || version != 1 {
		return Manifest{}, errors.New("unsupported channel manifest")
	}
	name := br.str()
	topic := br.str()
	private := br.u8() != 0
	creator := br.raw(32)
	adminCount := br.u16()
	admins := make([][]byte, 0, adminCount)
	for i := uint16(0); i < adminCount && br.ok; i++ {
		a := br.raw(32)
		if a == nil {
			break
		}
		admins = append(admins, append([]byte(nil), a...))
	}
	createdAt := br.u64()
	if !br.ok || len(creator) != 32 || private || len(name) == 0 || len(name) > 48 {
		return Manifest{}, errors.New("invalid channel manifest")
	}
	msg := append([]byte(manifestDomain), body...)
	if !ed25519.Verify(ed25519.PublicKey(creator), msg, sig) {
		return Manifest{}, errors.New("invalid channel manifest signature")
	}
	return Manifest{
		IDHex: hex.EncodeToString(id), Name: name, Topic: topic,
		CreatorPub: append([]byte(nil), creator...), Admins: admins,
		CreatedAt: createdAt, Body: append([]byte(nil), body...),
		Signature: append([]byte(nil), sig...),
	}, nil
}

func (m Manifest) IsAdmin(pub []byte) bool {
	if bytes.Equal(m.CreatorPub, pub) {
		return true
	}
	for _, a := range m.Admins {
		if bytes.Equal(a, pub) {
			return true
		}
	}
	return false
}

func NormalizeRoomID(raw string) (string, error) {
	id := strings.ToLower(strings.TrimSpace(raw))
	if len(id) != 64 {
		return "", errors.New("invalid room id")
	}
	if _, err := hex.DecodeString(id); err != nil {
		return "", errors.New("invalid room id")
	}
	return id, nil
}

type reader struct {
	data []byte
	off  int
	ok   bool
}

func (r *reader) need(n int) bool {
	if r.off+n > len(r.data) {
		r.ok = false
		return false
	}
	r.off += n
	return true
}

func (r *reader) u8() uint8 {
	if !r.need(1) {
		return 0
	}
	return r.data[r.off-1]
}

func (r *reader) u16() uint16 {
	if !r.need(2) {
		return 0
	}
	return binary.LittleEndian.Uint16(r.data[r.off-2:])
}

func (r *reader) u32() uint32 {
	if !r.need(4) {
		return 0
	}
	return binary.LittleEndian.Uint32(r.data[r.off-4:])
}

func (r *reader) u64() uint64 {
	if !r.need(8) {
		return 0
	}
	return binary.LittleEndian.Uint64(r.data[r.off-8:])
}

func (r *reader) raw(n int) []byte {
	if !r.need(n) {
		return nil
	}
	return r.data[r.off-n : r.off]
}

func (r *reader) bytes() []byte {
	n := r.u32()
	if !r.ok || n > 1<<20 {
		r.ok = false
		return nil
	}
	return r.raw(int(n))
}

func (r *reader) str() string {
	b := r.bytes()
	if !r.ok || !validUTF8(b) {
		r.ok = false
		return ""
	}
	return string(b)
}

func validUTF8(b []byte) bool {
	for len(b) > 0 {
		if b[0] < 0x80 {
			b = b[1:]
			continue
		}
		size := 0
		switch {
		case b[0]&0xe0 == 0xc0:
			size = 2
		case b[0]&0xf0 == 0xe0:
			size = 3
		case b[0]&0xf8 == 0xf0:
			size = 4
		default:
			return false
		}
		if len(b) < size {
			return false
		}
		b = b[size:]
	}
	return true
}
