package auth

import (
	"crypto/hmac"
	"crypto/rand"
	"crypto/sha256"
	"encoding/base32"
	"strings"
)

func NewRecoveryCodes(n int) ([]string, error) {
	enc := base32.StdEncoding.WithPadding(base32.NoPadding)
	out := make([]string, 0, n)
	for i := 0; i < n; i++ {
		raw := make([]byte, 12)
		if _, err := rand.Read(raw); err != nil {
			return nil, err
		}
		code := enc.EncodeToString(raw)
		var grouped strings.Builder
		for j, r := range code {
			if j > 0 && j%4 == 0 {
				grouped.WriteByte('-')
			}
			grouped.WriteRune(r)
		}
		out = append(out, grouped.String())
	}
	return out, nil
}

func NormalizeRecoveryCode(code string) string {
	code = strings.ToUpper(strings.TrimSpace(code))
	code = strings.ReplaceAll(code, "-", "")
	code = strings.ReplaceAll(code, " ", "")
	return code
}

func (m *Manager) HashRecoveryCode(code string) []byte {
	normalized := NormalizeRecoveryCode(code)
	mac := hmac.New(sha256.New, m.recoveryPepper)
	mac.Write([]byte(normalized))
	return mac.Sum(nil)
}
