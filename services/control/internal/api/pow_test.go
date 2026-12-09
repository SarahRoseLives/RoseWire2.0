package api

import "testing"

func TestProofOfWork(t *testing.T) {
	challenge := []byte("0123456789abcdef0123456789abcdef")
	nonce := solveProof(challenge, 16)
	if !verifyProof(challenge, nonce, 16) {
		t.Fatal("solved proof did not verify")
	}
	if verifyProof(challenge, nonce, 32) {
		t.Fatal("proof unexpectedly satisfied higher difficulty")
	}
	if verifyProof(challenge, nonce+1, 16) && verifyProof(challenge, nonce, 16) {
		// A collision at this difficulty is unlikely; this only guards against a
		// verifier that ignores the nonce.
		t.Fatal("different nonces produced the same result")
	}
}

func TestLeadingZeroBits(t *testing.T) {
	cases := []struct {
		b    byte
		want int
	}{
		{0x00, 8},
		{0x01, 7},
		{0x02, 6},
		{0x80, 0},
	}
	for _, tc := range cases {
		if got := leadingZeroBits([]byte{tc.b}); got != tc.want {
			t.Fatalf("leadingZeroBits(%#x)=%d want %d", tc.b, got, tc.want)
		}
	}
}
