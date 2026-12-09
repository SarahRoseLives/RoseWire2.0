package api

import (
	"crypto/sha256"
	"encoding/binary"
	"math/bits"
)

// proofDigest hashes the server challenge with a client nonce. The client and
// server must use the same big-endian nonce encoding.
func proofDigest(challenge []byte, nonce uint64) [32]byte {
	var buf [8]byte
	binary.BigEndian.PutUint64(buf[:], nonce)
	h := sha256.New()
	_, _ = h.Write(challenge)
	_, _ = h.Write(buf[:])
	var out [32]byte
	copy(out[:], h.Sum(nil))
	return out
}

func leadingZeroBits(sum []byte) int {
	total := 0
	for _, b := range sum {
		if b == 0 {
			total += 8
			continue
		}
		total += bits.LeadingZeros8(b)
		break
	}
	return total
}

func verifyProof(challenge []byte, nonce uint64, difficulty int) bool {
	if difficulty <= 0 {
		return true
	}
	if difficulty > 256 {
		return false
	}
	sum := proofDigest(challenge, nonce)
	return leadingZeroBits(sum[:]) >= difficulty
}

func solveProof(challenge []byte, difficulty int) uint64 {
	for nonce := uint64(0); ; nonce++ {
		if verifyProof(challenge, nonce, difficulty) {
			return nonce
		}
	}
}
