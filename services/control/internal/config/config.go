package config

import (
	"crypto/ed25519"
	"encoding/hex"
	"fmt"
	"os"
	"strconv"
	"strings"
	"time"
)

type Config struct {
	DatabaseURL              string
	HTTPAddr                 string
	AdminAddr                string
	AdminToken               string
	ServiceToken             string
	AdminKey                 string
	SigningKeyFile           string
	RecoveryPepper           string
	AccessTTL                time.Duration
	RefreshTTL               time.Duration
	DeviceCertTTL            time.Duration
	RegistrationMode         string
	RegisterPerHour          int
	RegisterPerIPPerDay      int
	RegisterChallengePerHour int
	RegisterPowDifficulty    int
	RegisterChallengeTTL     time.Duration
	LoginPerHour             int
	LoginPerHandlePerHour    int
	TurnURL                  string
	TurnSecret               string
	TurnTTL                  time.Duration
	RoomHostEnter            int
	RoomHostLeave            int
	RoomMessagePerMinute     int
	RoomMaxMembers           int
	RoomConnsPerIP           int
	RoomConnsPerAccount      int
}

func Load() (Config, error) {
	cfg := Config{
		DatabaseURL:              os.Getenv("DATABASE_URL"),
		HTTPAddr:                 env("HTTP_ADDR", "127.0.0.1:8080"),
		AdminAddr:                env("ADMIN_ADDR", "127.0.0.1:8081"),
		AdminToken:               os.Getenv("ADMIN_TOKEN"),
		ServiceToken:             env("SERVICE_TOKEN", os.Getenv("ADMIN_TOKEN")),
		AdminKey:                 strings.ToLower(strings.TrimSpace(os.Getenv("ADMIN_KEY"))),
		SigningKeyFile:           env("SIGNING_KEY_FILE", "./data/account_signing.key"),
		RecoveryPepper:           os.Getenv("RECOVERY_PEPPER"),
		AccessTTL:                durationEnv("ACCESS_TTL", 15*time.Minute),
		RefreshTTL:               durationEnv("REFRESH_TTL", 30*24*time.Hour),
		DeviceCertTTL:            durationEnv("DEVICE_CERT_TTL", 7*24*time.Hour),
		RegistrationMode:         strings.ToLower(env("REGISTRATION_MODE", "open")),
		RegisterPerHour:          intEnv("REGISTER_PER_HOUR", 5),
		RegisterPerIPPerDay:      intEnv("REGISTER_PER_IP_PER_DAY", 20),
		RegisterChallengePerHour: intEnv("REGISTER_CHALLENGE_PER_HOUR", 30),
		RegisterPowDifficulty:    intEnv("REGISTER_POW_DIFFICULTY", 20),
		RegisterChallengeTTL:     durationEnv("REGISTER_CHALLENGE_TTL", 10*time.Minute),
		LoginPerHour:             intEnv("LOGIN_PER_HOUR", 120),
		LoginPerHandlePerHour:    intEnv("LOGIN_PER_HANDLE_PER_HOUR", 20),
		TurnURL:                  strings.TrimSpace(os.Getenv("TURN_URL")),
		TurnSecret:               os.Getenv("TURN_SECRET"),
		TurnTTL:                  durationEnv("TURN_TTL", 24*time.Hour),
		RoomHostEnter:            intEnv("ROOM_HOST_ENTER", 30),
		RoomHostLeave:            nonNegativeIntEnv("ROOM_HOST_LEAVE", 24),
		RoomMessagePerMinute:     intEnv("ROOM_MESSAGE_PER_MINUTE", 30),
		RoomMaxMembers:           intEnv("ROOM_MAX_MEMBERS", 500),
		RoomConnsPerIP:           intEnv("ROOM_CONNS_PER_IP", 20),
		RoomConnsPerAccount:      intEnv("ROOM_CONNS_PER_ACCOUNT", 3),
	}
	if cfg.DatabaseURL == "" {
		return Config{}, fmt.Errorf("DATABASE_URL is required")
	}
	if cfg.AdminToken == "" {
		return Config{}, fmt.Errorf("ADMIN_TOKEN is required")
	}
	if cfg.ServiceToken == "" {
		return Config{}, fmt.Errorf("SERVICE_TOKEN is required")
	}
	if cfg.AdminKey != "" {
		key, err := hex.DecodeString(cfg.AdminKey)
		if err != nil || len(key) != ed25519.PublicKeySize {
			return Config{}, fmt.Errorf("ADMIN_KEY must be a 32-byte Ed25519 public key in hex")
		}
	}
	if cfg.AccessTTL <= 0 || cfg.RefreshTTL <= 0 || cfg.DeviceCertTTL <= 0 {
		return Config{}, fmt.Errorf("token and certificate TTLs must be positive")
	}
	switch cfg.RegistrationMode {
	case "open", "closed":
	default:
		return Config{}, fmt.Errorf("REGISTRATION_MODE must be open or closed")
	}
	if cfg.RegisterPowDifficulty < 12 || cfg.RegisterPowDifficulty > 28 {
		return Config{}, fmt.Errorf("REGISTER_POW_DIFFICULTY must be between 12 and 28")
	}
	if cfg.RegisterChallengeTTL <= 0 {
		return Config{}, fmt.Errorf("REGISTER_CHALLENGE_TTL must be positive")
	}
	if cfg.TurnSecret != "" && cfg.TurnURL == "" {
		return Config{}, fmt.Errorf("TURN_URL is required when TURN_SECRET is set")
	}
	if cfg.TurnTTL <= 0 {
		return Config{}, fmt.Errorf("TURN_TTL must be positive")
	}
	if cfg.RoomHostLeave >= cfg.RoomHostEnter {
		return Config{}, fmt.Errorf("ROOM_HOST_LEAVE must be below ROOM_HOST_ENTER")
	}
	return cfg, nil
}

func env(key, fallback string) string {
	if v := os.Getenv(key); v != "" {
		return v
	}
	return fallback
}

func durationEnv(key string, fallback time.Duration) time.Duration {
	v := os.Getenv(key)
	if v == "" {
		return fallback
	}
	d, err := time.ParseDuration(v)
	if err != nil {
		return fallback
	}
	return d
}

func intEnv(key string, fallback int) int {
	v := os.Getenv(key)
	if v == "" {
		return fallback
	}
	n, err := strconv.Atoi(v)
	if err != nil || n <= 0 {
		return fallback
	}
	return n
}

func nonNegativeIntEnv(key string, fallback int) int {
	v := os.Getenv(key)
	if v == "" {
		return fallback
	}
	n, err := strconv.Atoi(v)
	if err != nil || n < 0 {
		return fallback
	}
	return n
}
