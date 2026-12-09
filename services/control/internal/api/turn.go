package api

import (
	"crypto/hmac"
	"crypto/sha1"
	"encoding/base64"
	"fmt"
	"time"
)

func turnCredentialAt(secret, accountID string, expires time.Time) (username, password string) {
	username = fmt.Sprintf("%d:%s", expires.Unix(), accountID)
	mac := hmac.New(sha1.New, []byte(secret))
	_, _ = mac.Write([]byte(username))
	password = base64.StdEncoding.EncodeToString(mac.Sum(nil))
	return username, password
}
