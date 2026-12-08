package auth

import (
	"errors"
	"regexp"
	"strings"
)

var handlePattern = regexp.MustCompile(`^[A-Za-z0-9][A-Za-z0-9_.-]{1,30}[A-Za-z0-9]$`)

func NormalizeHandle(handle string) string {
	return strings.ToLower(strings.TrimSpace(handle))
}

func ValidateHandle(handle string) error {
	h := strings.TrimSpace(handle)
	if !handlePattern.MatchString(h) {
		return errors.New("handle must be 3-32 characters and use letters, digits, dot, dash, or underscore")
	}
	return nil
}

func ValidatePassword(password string) error {
	if len(password) < 10 || len(password) > 256 {
		return ErrWeakPassword
	}
	return nil
}
