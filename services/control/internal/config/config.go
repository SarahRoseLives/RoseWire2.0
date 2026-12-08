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
	DatabaseURL     string
	HTTPAddr        string
	AdminAddr       string
	AdminToken      string
	ServiceToken    string
	AdminKey        string
	SigningKeyFile  string
	RecoveryPepper  string
	AccessTTL       time.Duration
	RefreshTTL      time.Duration
	DeviceCertTTL   time.Duration
	RegisterPerHour int
	LoginPerHour    int
	RoomHostEnter   int
	RoomHostLeave   int
	RoomHistoryDays int
	RoomHistoryMax  int
}

func Load() (Config, error) {
	cfg := Config{
		DatabaseURL:     os.Getenv("DATABASE_URL"),
		HTTPAddr:        env("HTTP_ADDR", "127.0.0.1:8080"),
		AdminAddr:       env("ADMIN_ADDR", "127.0.0.1:8081"),
		AdminToken:      os.Getenv("ADMIN_TOKEN"),
		ServiceToken:    env("SERVICE_TOKEN", os.Getenv("ADMIN_TOKEN")),
		AdminKey:        strings.ToLower(strings.TrimSpace(os.Getenv("ADMIN_KEY"))),
		SigningKeyFile:  env("SIGNING_KEY_FILE", "./data/account_signing.key"),
		RecoveryPepper:  os.Getenv("RECOVERY_PEPPER"),
		AccessTTL:       durationEnv("ACCESS_TTL", 15*time.Minute),
		RefreshTTL:      durationEnv("REFRESH_TTL", 30*24*time.Hour),
		DeviceCertTTL:   durationEnv("DEVICE_CERT_TTL", 7*24*time.Hour),
		RegisterPerHour: intEnv("REGISTER_PER_HOUR", 20),
		LoginPerHour:    intEnv("LOGIN_PER_HOUR", 120),
		RoomHostEnter:   intEnv("ROOM_HOST_ENTER", 30),
		RoomHostLeave:   nonNegativeIntEnv("ROOM_HOST_LEAVE", 24),
		RoomHistoryDays: intEnv("ROOM_HISTORY_DAYS", 7),
		RoomHistoryMax:  intEnv("ROOM_HISTORY_MAX", 1000),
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
	if cfg.RoomHostLeave >= cfg.RoomHostEnter {
		return Config{}, fmt.Errorf("ROOM_HOST_LEAVE must be below ROOM_HOST_ENTER")
	}
	if cfg.RoomHistoryDays <= 0 || cfg.RoomHistoryMax <= 0 {
		return Config{}, fmt.Errorf("room history limits must be positive")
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
