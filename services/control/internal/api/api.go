package api

import (
	"bytes"
	"crypto/ed25519"
	"crypto/subtle"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"net"
	"net/http"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/google/uuid"

	"rosewire.network/control/internal/auth"
	"rosewire.network/control/internal/config"
	"rosewire.network/control/internal/hub"
	"rosewire.network/control/internal/roommanifest"
	"rosewire.network/control/internal/store"
)

type Server struct {
	cfg     config.Config
	store   *store.Store
	auth    *auth.Manager
	limiter *limiter
	hub     *hub.Server
	started time.Time
}

func New(cfg config.Config, st *store.Store, manager *auth.Manager) *Server {
	return &Server{
		cfg:     cfg,
		store:   st,
		auth:    manager,
		limiter: newLimiter(),
		hub: hub.New(st, manager, cfg.RoomHostEnter, cfg.RoomHostLeave,
			cfg.RoomMessagePerMinute, cfg.RoomMaxMembers, cfg.RoomConnsPerIP, cfg.RoomConnsPerAccount),
		started: time.Now(),
	}
}

func (s *Server) PublicHandler() http.Handler {
	mux := http.NewServeMux()
	mux.HandleFunc("GET /healthz", s.health)
	mux.HandleFunc("GET /v2/server", s.serverInfo)
	mux.HandleFunc("GET /v2/turn-credentials", s.turnCredentials)
	mux.HandleFunc("POST /v2/accounts/register/challenge", s.registrationChallenge)
	mux.HandleFunc("POST /v2/accounts/register", s.register)
	mux.HandleFunc("POST /v2/accounts/login/start", s.loginStart)
	mux.HandleFunc("POST /v2/accounts/login/finish", s.loginFinish)
	mux.HandleFunc("POST /v2/accounts/recover", s.recover)
	mux.HandleFunc("POST /v2/auth/refresh", s.refresh)
	mux.HandleFunc("POST /v2/auth/logout", s.logout)
	mux.HandleFunc("DELETE /v2/account", s.deleteAccount)
	mux.HandleFunc("GET /v2/me", s.me)
	mux.HandleFunc("GET /v2/manage/accounts", s.manageAccounts)
	mux.HandleFunc("POST /v2/manage/accounts/ban", s.manageBan)
	mux.HandleFunc("POST /v2/manage/accounts/unban", s.manageUnban)
	mux.HandleFunc("GET /v2/manage/audit", s.manageAudit)
	mux.HandleFunc("GET /v2/manage/accounts/{id}", s.manageAccountDetail)
	mux.HandleFunc("POST /v2/manage/accounts/{id}/hold", s.manageAccountHold)
	mux.HandleFunc("GET /v2/manage/ip-bans", s.manageIPBans)
	mux.HandleFunc("POST /v2/manage/ip-bans/unban", s.manageIPUnban)
	mux.HandleFunc("POST /v2/manage/ip-bans/hold", s.manageIPHold)
	mux.HandleFunc("GET /v2/manage/rooms", s.manageRooms)
	mux.HandleFunc("POST /v2/manage/rooms/{room}/hold", s.manageRoomHold)
	mux.HandleFunc("POST /v2/service/verify-device", s.serviceAuth(s.verifyDevice))
	mux.Handle("GET /v2/rooms/{room}/ws", s.hub)
	mux.HandleFunc("GET /v2/rooms/{room}/members", s.roomMembers)
	mux.HandleFunc("POST /v2/rooms/{room}/members/{account}/ban", s.roomBan)
	mux.HandleFunc("POST /v2/rooms/{room}/members/{account}/unban", s.roomUnban)
	mux.HandleFunc("POST /v2/rooms/{room}/members/{account}/role", s.roomRole)
	return withHeaders(s.ipBanMiddleware(mux))
}

func (s *Server) AdminHandler() http.Handler {
	mux := http.NewServeMux()
	mux.HandleFunc("POST /v2/admin/accounts/ban", s.adminBan)
	mux.HandleFunc("POST /v2/admin/accounts/unban", s.adminUnban)
	mux.HandleFunc("GET /v2/admin/accounts", s.adminAccounts)
	mux.HandleFunc("GET /v2/admin/audit", s.adminAudit)
	mux.HandleFunc("GET /metrics", s.metrics)
	return withHeaders(s.adminAuth(mux))
}

func withHeaders(next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("X-Content-Type-Options", "nosniff")
		w.Header().Set("Cache-Control", "no-store")
		next.ServeHTTP(w, r)
	})
}

func (s *Server) metrics(w http.ResponseWriter, r *http.Request) {
	stats, err := s.store.Stats(r.Context())
	if err != nil {
		http.Error(w, "database unavailable", http.StatusServiceUnavailable)
		return
	}
	w.Header().Set("Content-Type", "text/plain; version=0.0.4")
	fmt.Fprintf(w, "# HELP rosewire_up Control service process is running.\n")
	fmt.Fprintf(w, "# TYPE rosewire_up gauge\nrosewire_up 1\n")
	fmt.Fprintf(w, "# HELP rosewire_uptime_seconds Control service uptime.\n")
	fmt.Fprintf(w, "# TYPE rosewire_uptime_seconds gauge\nrosewire_uptime_seconds %.0f\n",
		time.Since(s.started).Seconds())
	fmt.Fprintf(w, "# HELP rosewire_accounts_total Accounts in the database.\n")
	fmt.Fprintf(w, "# TYPE rosewire_accounts_total gauge\nrosewire_accounts_total %d\n", stats.Total)
	fmt.Fprintf(w, "# HELP rosewire_accounts_active Active accounts.\n")
	fmt.Fprintf(w, "# TYPE rosewire_accounts_active gauge\nrosewire_accounts_active %d\n", stats.Active)
	fmt.Fprintf(w, "# HELP rosewire_accounts_banned Banned accounts.\n")
	fmt.Fprintf(w, "# TYPE rosewire_accounts_banned gauge\nrosewire_accounts_banned %d\n", stats.Banned)
}

func (s *Server) health(w http.ResponseWriter, r *http.Request) {
	if err := s.store.Ping(r.Context()); err != nil {
		writeError(w, http.StatusServiceUnavailable, "database_unavailable", "database unavailable")
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{"ok": true})
}

func (s *Server) serverInfo(w http.ResponseWriter, r *http.Request) {
	writeJSON(w, http.StatusOK, map[string]any{
		"protocol":          2,
		"signing_key":       s.auth.PublicKeyHex(),
		"recovery_auth":     "codes",
		"registration_mode": s.cfg.RegistrationMode,
		"registration_pow":  s.cfg.RegisterPowDifficulty,
	})
}

type accountResponse struct {
	ID              string     `json:"id"`
	Handle          string     `json:"handle"`
	Status          string     `json:"status"`
	Role            string     `json:"role"`
	Admin           bool       `json:"admin"`
	TrustLevel      int        `json:"trust_level"`
	CreatedAt       time.Time  `json:"created_at"`
	UpdatedAt       time.Time  `json:"updated_at"`
	BanReason       string     `json:"ban_reason,omitempty"`
	BannedAt        *time.Time `json:"banned_at,omitempty"`
	TermsVersion    string     `json:"terms_version,omitempty"`
	TermsAcceptedAt *time.Time `json:"terms_accepted_at,omitempty"`
	DeletedAt       *time.Time `json:"deleted_at,omitempty"`
	LegalHold       bool       `json:"legal_hold"`
}

type deviceResponse struct {
	ID        string    `json:"id"`
	Name      string    `json:"name"`
	Status    string    `json:"status"`
	CreatedAt time.Time `json:"created_at"`
}

type authResponse struct {
	Account          accountResponse `json:"account"`
	Device           deviceResponse  `json:"device"`
	DeviceCert       string          `json:"device_cert"`
	ServerSigningKey string          `json:"server_signing_key"`
	AccessToken      string          `json:"access_token"`
	RefreshToken     string          `json:"refresh_token"`
	RecoveryCodes    []string        `json:"recovery_codes,omitempty"`
}

func (s *Server) turnCredentials(w http.ResponseWriter, r *http.Request) {
	if s.cfg.TurnURL == "" || s.cfg.TurnSecret == "" {
		writeError(w, http.StatusNotFound, "turn_unavailable", "TURN credentials are not configured")
		return
	}
	session, ok := s.requireSession(w, r, false)
	if !ok {
		return
	}
	ip := clientIP(r)
	if !s.limiter.Allow("turn:"+ip, 120, time.Hour) {
		writeError(w, http.StatusTooManyRequests, "rate_limited", "too many TURN credential requests")
		return
	}
	expires := time.Now().Add(s.cfg.TurnTTL)
	username, password := turnCredentialAt(s.cfg.TurnSecret, session.AccountID.String(), expires)
	writeJSON(w, http.StatusOK, map[string]any{
		"url":         s.cfg.TurnURL,
		"username":    username,
		"password":    password,
		"expires_at":  expires,
		"ttl_seconds": int64(s.cfg.TurnTTL.Seconds()),
	})
}

type registerChallengeResponse struct {
	ChallengeID string    `json:"challenge_id"`
	Challenge   string    `json:"challenge"`
	Difficulty  int       `json:"difficulty"`
	ExpiresAt   time.Time `json:"expires_at"`
}

func (s *Server) registrationChallenge(w http.ResponseWriter, r *http.Request) {
	if s.cfg.RegistrationMode == "closed" {
		writeError(w, http.StatusForbidden, "registration_closed", "registration is closed")
		return
	}
	ip := clientIP(r)
	if !s.limiter.Allow("register-challenge:"+ip, s.cfg.RegisterChallengePerHour, time.Hour) {
		writeError(w, http.StatusTooManyRequests, "rate_limited", "too many registration challenge requests")
		return
	}
	challenge, err := auth.NewChallenge()
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not create challenge")
		return
	}
	challengeID := uuid.New()
	expires := time.Now().Add(s.cfg.RegisterChallengeTTL)
	err = s.store.CreateRegistrationChallenge(r.Context(), store.RegistrationChallenge{
		ID: challengeID, Challenge: challenge, Difficulty: s.cfg.RegisterPowDifficulty,
		ClientIP: ip, ExpiresAt: expires,
	})
	if err != nil {
		log.Printf("registration challenge: %v", err)
		writeError(w, http.StatusInternalServerError, "internal", "could not create challenge")
		return
	}
	_ = s.store.PruneRegistrationChallenges(r.Context(), time.Now().Add(-24*time.Hour))
	writeJSON(w, http.StatusOK, registerChallengeResponse{
		ChallengeID: challengeID.String(),
		Challenge:   hex.EncodeToString(challenge),
		Difficulty:  s.cfg.RegisterPowDifficulty,
		ExpiresAt:   expires,
	})
}

type registerRequest struct {
	Handle          string `json:"handle"`
	Password        string `json:"password"`
	DevicePublicKey string `json:"device_public_key"`
	DeviceName      string `json:"device_name"`
	ChallengeID     string `json:"challenge_id"`
	Nonce           uint64 `json:"nonce"`
	TermsVersion    string `json:"terms_version"`
}

func (s *Server) register(w http.ResponseWriter, r *http.Request) {
	if s.cfg.RegistrationMode == "closed" {
		writeError(w, http.StatusForbidden, "registration_closed", "registration is closed")
		return
	}
	ip := clientIP(r)
	if !s.limiter.Allow("register:"+ip, s.cfg.RegisterPerHour, time.Hour) {
		writeError(w, http.StatusTooManyRequests, "rate_limited", "too many registration attempts")
		return
	}
	if !s.limiter.Allow("register-day:"+ip, s.cfg.RegisterPerIPPerDay, 24*time.Hour) {
		writeError(w, http.StatusTooManyRequests, "rate_limited", "too many accounts from this network address today")
		return
	}
	count, err := s.store.CountAccountsFromIP(r.Context(), ip, time.Now().Add(-24*time.Hour))
	if err != nil {
		log.Printf("count registrations from IP: %v", err)
		writeError(w, http.StatusServiceUnavailable, "unavailable", "could not check registration limits")
		return
	}
	if count >= s.cfg.RegisterPerIPPerDay {
		writeError(w, http.StatusTooManyRequests, "rate_limited", "too many accounts from this network address today")
		return
	}
	var req registerRequest
	if !decodeJSON(w, r, &req) {
		return
	}
	challengeID, err := uuid.Parse(req.ChallengeID)
	if err != nil {
		writeError(w, http.StatusBadRequest, "invalid_challenge", "invalid registration challenge")
		return
	}
	challenge, err := s.store.ConsumeRegistrationChallenge(r.Context(), challengeID)
	if errors.Is(err, store.ErrNotFound) || errors.Is(err, store.ErrExpired) || errors.Is(err, store.ErrAlreadyUsed) {
		writeError(w, http.StatusUnauthorized, "invalid_challenge", "registration challenge is invalid or expired")
		return
	}
	if err != nil {
		log.Printf("consume registration challenge: %v", err)
		writeError(w, http.StatusInternalServerError, "internal", "could not verify registration challenge")
		return
	}
	if challenge.ClientIP != ip || !verifyProof(challenge.Challenge, req.Nonce, challenge.Difficulty) {
		writeError(w, http.StatusBadRequest, "invalid_proof", "registration proof is invalid")
		return
	}
	handle := strings.TrimSpace(req.Handle)
	if err := auth.ValidateHandle(handle); err != nil {
		writeError(w, http.StatusBadRequest, "invalid_handle", err.Error())
		return
	}
	if err := auth.ValidatePassword(req.Password); err != nil {
		writeError(w, http.StatusBadRequest, "weak_password", err.Error())
		return
	}
	devicePub, err := decodePublicKey(req.DevicePublicKey)
	if err != nil {
		writeError(w, http.StatusBadRequest, "invalid_device_key", "device public key must be 32-byte hex")
		return
	}
	deviceName := strings.TrimSpace(req.DeviceName)
	if len(deviceName) > 64 {
		deviceName = deviceName[:64]
	}
	if deviceName == "" {
		deviceName = "desktop"
	}
	handleKey := auth.NormalizeHandle(handle)
	if !s.limiter.Allow("register-handle:"+handleKey, 5, time.Hour) {
		writeError(w, http.StatusTooManyRequests, "rate_limited", "too many registration attempts for this handle")
		return
	}

	passwordHash, err := auth.HashPassword(req.Password)
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not create account")
		return
	}
	accountID := uuid.New()
	deviceID := uuid.New()
	sessionID := uuid.New()
	accessToken, accessHash, err := auth.NewToken()
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not create session")
		return
	}
	refreshToken, refreshHash, err := auth.NewToken()
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not create session")
		return
	}
	recoveryCodes, recoveryHashes, err := newRecoverySet(s.auth, 10)
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not create recovery codes")
		return
	}
	role := "user"
	if s.adminKeyMatches(hex.EncodeToString(devicePub)) {
		role = "admin"
	}
	termsVersion := strings.TrimSpace(req.TermsVersion)
	if termsVersion == "" {
		termsVersion = "1.0"
	}
	now := time.Now()
	err = s.store.Register(r.Context(), store.RegisterInput{
		AccountID:       accountID,
		Handle:          handle,
		HandleKey:       handleKey,
		PasswordHash:    passwordHash,
		Role:            role,
		DeviceID:        deviceID,
		DevicePub:       devicePub,
		DeviceName:      deviceName,
		RecoveryHashes:  recoveryHashes,
		SessionID:       sessionID,
		AccessHash:      accessHash,
		RefreshHash:     refreshHash,
		AccessExpiresAt: now.Add(s.cfg.AccessTTL),
		RefreshExpires:  now.Add(s.cfg.RefreshTTL),
		ClientIP:        ip,
		UserAgent:       r.UserAgent(),
		TermsVersion:    termsVersion,
	})
	if errors.Is(err, store.ErrDuplicate) {
		writeError(w, http.StatusConflict, "handle_taken", "handle or device key is already in use")
		return
	}
	if err != nil {
		log.Printf("register: %v", err)
		writeError(w, http.StatusInternalServerError, "internal", "could not create account")
		return
	}
	_ = s.store.AddAudit(r.Context(), "self", "account.register", accountID.String(),
		fmt.Sprintf(`{"handle":%q}`, handle), ip)
	cert := s.auth.IssueDeviceCert(accountID, deviceID, devicePub, 1, now,
		now.Add(s.cfg.DeviceCertTTL), handle)
	writeJSON(w, http.StatusCreated, authResponse{
		Account:    accountResponse{ID: accountID.String(), Handle: handle, Status: "active", Role: role, Admin: role == "admin", CreatedAt: now},
		Device:     deviceResponse{ID: deviceID.String(), Name: deviceName, Status: "active", CreatedAt: now},
		DeviceCert: cert, ServerSigningKey: s.auth.PublicKeyHex(),
		AccessToken: accessToken, RefreshToken: refreshToken,
		RecoveryCodes: recoveryCodes,
	})
}

type loginStartRequest struct {
	Handle          string `json:"handle"`
	Password        string `json:"password"`
	DevicePublicKey string `json:"device_public_key"`
}

type loginStartResponse struct {
	ChallengeID string    `json:"challenge_id"`
	Challenge   string    `json:"challenge"`
	ExpiresAt   time.Time `json:"expires_at"`
}

func (s *Server) loginStart(w http.ResponseWriter, r *http.Request) {
	ip := clientIP(r)
	if !s.limiter.Allow("login:"+ip, s.cfg.LoginPerHour, time.Hour) {
		writeError(w, http.StatusTooManyRequests, "rate_limited", "too many login attempts")
		return
	}
	var req loginStartRequest
	if !decodeJSON(w, r, &req) {
		return
	}
	handleKey := auth.NormalizeHandle(req.Handle)
	if !s.limiter.Allow("login-handle:"+handleKey, s.cfg.LoginPerHandlePerHour, time.Hour) {
		writeError(w, http.StatusTooManyRequests, "rate_limited", "too many login attempts for this handle")
		return
	}
	acct, err := s.store.FindAccountByHandle(r.Context(), handleKey)
	if errors.Is(err, store.ErrNotFound) || (err == nil && !auth.VerifyPassword(acct.PasswordHash, req.Password)) {
		writeError(w, http.StatusUnauthorized, "invalid_credentials", "invalid handle or password")
		return
	}
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not log in")
		return
	}
	if acct.Status != "active" {
		writeError(w, http.StatusForbidden, "account_unavailable", "account is not active")
		return
	}
	devicePub, err := decodePublicKey(req.DevicePublicKey)
	if err != nil {
		writeError(w, http.StatusBadRequest, "invalid_device_key", "device public key must be 32-byte hex")
		return
	}
	device, err := s.store.FindDeviceByPub(r.Context(), acct.ID, devicePub)
	if errors.Is(err, store.ErrNotFound) {
		writeError(w, http.StatusNotFound, "device_not_enrolled", "this device is not enrolled; use a recovery code")
		return
	}
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not log in")
		return
	}
	if device.Status != "active" {
		writeError(w, http.StatusForbidden, "device_unavailable", "this device is revoked")
		return
	}
	if s.adminKeyMatches(hex.EncodeToString(device.Ed25519Pub)) && acct.Role != "admin" {
		if err := s.store.SetRole(r.Context(), acct.ID, "admin"); err != nil {
			writeError(w, http.StatusInternalServerError, "internal", "could not update account role")
			return
		}
		acct.Role = "admin"
	}
	challenge, err := auth.NewChallenge()
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not create challenge")
		return
	}
	challengeID := uuid.New()
	expires := time.Now().Add(2 * time.Minute)
	if err := s.store.CreateChallenge(r.Context(), challengeID, acct.ID, device.ID, challenge, expires); err != nil {
		log.Printf("login challenge: %v", err)
		writeError(w, http.StatusInternalServerError, "internal", "could not create challenge")
		return
	}
	writeJSON(w, http.StatusOK, loginStartResponse{
		ChallengeID: challengeID.String(),
		Challenge:   hex.EncodeToString(challenge),
		ExpiresAt:   expires,
	})
}

type loginFinishRequest struct {
	ChallengeID string `json:"challenge_id"`
	Signature   string `json:"signature"`
}

func (s *Server) loginFinish(w http.ResponseWriter, r *http.Request) {
	var req loginFinishRequest
	if !decodeJSON(w, r, &req) {
		return
	}
	challengeID, err := uuid.Parse(req.ChallengeID)
	if err != nil {
		writeError(w, http.StatusBadRequest, "invalid_challenge", "invalid challenge ID")
		return
	}
	sig, err := hex.DecodeString(req.Signature)
	if err != nil || len(sig) != ed25519.SignatureSize {
		writeError(w, http.StatusBadRequest, "invalid_signature", "invalid signature")
		return
	}
	challenge, device, err := s.store.ConsumeChallenge(r.Context(), challengeID)
	if errors.Is(err, store.ErrNotFound) || errors.Is(err, store.ErrExpired) || errors.Is(err, store.ErrAlreadyUsed) {
		writeError(w, http.StatusUnauthorized, "invalid_challenge", "challenge is invalid or expired")
		return
	}
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not verify challenge")
		return
	}
	if device.Status != "active" || !ed25519.Verify(ed25519.PublicKey(device.Ed25519Pub), challenge.Challenge, sig) {
		writeError(w, http.StatusUnauthorized, "invalid_signature", "signature verification failed")
		return
	}
	acct, err := s.store.FindAccountByID(r.Context(), device.AccountID)
	if err != nil || acct.Status != "active" {
		writeError(w, http.StatusForbidden, "account_unavailable", "account is not active")
		return
	}
	if s.adminKeyMatches(hex.EncodeToString(device.Ed25519Pub)) && acct.Role != "admin" {
		if err := s.store.SetRole(r.Context(), acct.ID, "admin"); err != nil {
			writeError(w, http.StatusInternalServerError, "internal", "could not update account role")
			return
		}
		acct.Role = "admin"
	}
	accessToken, accessHash, err := auth.NewToken()
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not create session")
		return
	}
	refreshToken, refreshHash, err := auth.NewToken()
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not create session")
		return
	}
	now := time.Now()
	if err := s.store.CreateSession(r.Context(), store.SessionInput{
		SessionID: uuid.New(), AccountID: acct.ID, DeviceID: device.ID,
		AccessHash: accessHash, RefreshHash: refreshHash,
		AccessExpiresAt: now.Add(s.cfg.AccessTTL), RefreshExpires: now.Add(s.cfg.RefreshTTL),
		ClientIP: clientIP(r), UserAgent: r.UserAgent(),
	}); err != nil {
		log.Printf("create session: %v", err)
		writeError(w, http.StatusInternalServerError, "internal", "could not create session")
		return
	}
	writeJSON(w, http.StatusOK, authResponse{
		Account: s.accountResponse(acct, device.Ed25519Pub), Device: deviceResponseFrom(device),
		DeviceCert: s.auth.IssueDeviceCert(acct.ID, device.ID, device.Ed25519Pub, 1, now,
			now.Add(s.cfg.DeviceCertTTL), acct.Handle),
		ServerSigningKey: s.auth.PublicKeyHex(),
		AccessToken:      accessToken, RefreshToken: refreshToken,
	})
}

type recoverRequest struct {
	Handle          string `json:"handle"`
	RecoveryCode    string `json:"recovery_code"`
	NewPassword     string `json:"new_password"`
	DevicePublicKey string `json:"device_public_key"`
	DeviceName      string `json:"device_name"`
}

func (s *Server) recover(w http.ResponseWriter, r *http.Request) {
	ip := clientIP(r)
	if !s.limiter.Allow("recover:"+ip, 10, time.Hour) {
		writeError(w, http.StatusTooManyRequests, "rate_limited", "too many recovery attempts")
		return
	}
	var req recoverRequest
	if !decodeJSON(w, r, &req) {
		return
	}
	handleKey := auth.NormalizeHandle(req.Handle)
	acct, err := s.store.FindAccountByHandle(r.Context(), handleKey)
	if errors.Is(err, store.ErrNotFound) {
		writeError(w, http.StatusUnauthorized, "invalid_recovery", "invalid handle or recovery code")
		return
	}
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not recover account")
		return
	}
	if acct.Status != "active" {
		writeError(w, http.StatusForbidden, "account_unavailable", "account is not active")
		return
	}
	if err := auth.ValidatePassword(req.NewPassword); err != nil {
		writeError(w, http.StatusBadRequest, "weak_password", err.Error())
		return
	}
	devicePub, err := decodePublicKey(req.DevicePublicKey)
	if err != nil {
		writeError(w, http.StatusBadRequest, "invalid_device_key", "device public key must be 32-byte hex")
		return
	}
	deviceName := strings.TrimSpace(req.DeviceName)
	if deviceName == "" {
		deviceName = "desktop"
	}
	if len(deviceName) > 64 {
		deviceName = deviceName[:64]
	}
	passwordHash, err := auth.HashPassword(req.NewPassword)
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not recover account")
		return
	}
	accessToken, accessHash, err := auth.NewToken()
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not create session")
		return
	}
	refreshToken, refreshHash, err := auth.NewToken()
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not create session")
		return
	}
	codes, hashes, err := newRecoverySet(s.auth, 10)
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not create recovery codes")
		return
	}
	now := time.Now()
	deviceID := uuid.New()
	_, device, err := s.store.Recover(r.Context(), store.RecoverInput{
		AccountID: acct.ID, RecoveryHash: s.auth.HashRecoveryCode(req.RecoveryCode),
		PasswordHash: passwordHash, DeviceID: deviceID, DevicePub: devicePub,
		DeviceName: deviceName, RecoveryHashes: hashes,
		Session: store.SessionInput{
			SessionID: uuid.New(), AccountID: acct.ID, DeviceID: deviceID,
			AccessHash: accessHash, RefreshHash: refreshHash,
			AccessExpiresAt: now.Add(s.cfg.AccessTTL), RefreshExpires: now.Add(s.cfg.RefreshTTL),
			ClientIP: ip, UserAgent: r.UserAgent(),
		},
		ClientIP: ip, Actor: "self:" + acct.Handle,
	})
	if errors.Is(err, store.ErrNotFound) {
		writeError(w, http.StatusUnauthorized, "invalid_recovery", "invalid handle or recovery code")
		return
	}
	if errors.Is(err, store.ErrDeviceMismatch) {
		writeError(w, http.StatusConflict, "device_in_use", "this device key is already in use")
		return
	}
	if err != nil {
		log.Printf("recover: %v", err)
		writeError(w, http.StatusInternalServerError, "internal", "could not recover account")
		return
	}
	if s.adminKeyMatches(hex.EncodeToString(devicePub)) && acct.Role != "admin" {
		if err := s.store.SetRole(r.Context(), acct.ID, "admin"); err != nil {
			writeError(w, http.StatusInternalServerError, "internal", "could not update account role")
			return
		}
		acct.Role = "admin"
	}
	writeJSON(w, http.StatusOK, authResponse{
		Account: s.accountResponse(acct, device.Ed25519Pub), Device: deviceResponseFrom(device),
		DeviceCert: s.auth.IssueDeviceCert(acct.ID, device.ID, device.Ed25519Pub, 1, now,
			now.Add(s.cfg.DeviceCertTTL), acct.Handle),
		ServerSigningKey: s.auth.PublicKeyHex(),
		AccessToken:      accessToken, RefreshToken: refreshToken, RecoveryCodes: codes,
	})
}

type refreshRequest struct {
	RefreshToken string `json:"refresh_token"`
}

func (s *Server) refresh(w http.ResponseWriter, r *http.Request) {
	var req refreshRequest
	if !decodeJSON(w, r, &req) {
		return
	}
	hash := auth.HashToken(req.RefreshToken)
	session, err := s.store.FindSessionByRefreshHash(r.Context(), hash)
	if errors.Is(err, store.ErrNotFound) || (err == nil && (session.RevokedAt != nil || time.Now().After(session.RefreshExpires))) {
		writeError(w, http.StatusUnauthorized, "invalid_session", "session is invalid or expired")
		return
	}
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not refresh session")
		return
	}
	if session.AccountStatus != "active" {
		writeError(w, http.StatusForbidden, "account_unavailable", "account is not active")
		return
	}
	accessToken, accessHash, err := auth.NewToken()
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not refresh session")
		return
	}
	refreshToken, refreshHash, err := auth.NewToken()
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not refresh session")
		return
	}
	now := time.Now()
	if err := s.store.CreateSessionReplacing(r.Context(), session.SessionID, store.SessionInput{
		SessionID: uuid.New(), AccountID: session.AccountID, DeviceID: session.DeviceID,
		AccessHash: accessHash, RefreshHash: refreshHash,
		AccessExpiresAt: now.Add(s.cfg.AccessTTL), RefreshExpires: now.Add(s.cfg.RefreshTTL),
		ClientIP: clientIP(r), UserAgent: r.UserAgent(),
	}); err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not refresh session")
		return
	}
	acct, err := s.store.FindAccountByID(r.Context(), session.AccountID)
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not refresh session")
		return
	}
	device, err := s.store.DeviceByID(r.Context(), session.DeviceID)
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not refresh session")
		return
	}
	writeJSON(w, http.StatusOK, authResponse{
		Account: s.accountResponse(acct, device.Ed25519Pub), Device: deviceResponseFrom(device),
		DeviceCert: s.auth.IssueDeviceCert(acct.ID, device.ID, device.Ed25519Pub, 1, now,
			now.Add(s.cfg.DeviceCertTTL), acct.Handle),
		ServerSigningKey: s.auth.PublicKeyHex(),
		AccessToken:      accessToken, RefreshToken: refreshToken,
	})
}

func (s *Server) logout(w http.ResponseWriter, r *http.Request) {
	session, ok := s.requireSession(w, r, false)
	if !ok {
		return
	}
	if err := s.store.RevokeSession(r.Context(), session.SessionID); err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not log out")
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{"ok": true})
}

func (s *Server) me(w http.ResponseWriter, r *http.Request) {
	session, ok := s.requireSession(w, r, false)
	if !ok {
		return
	}
	acct, err := s.store.FindAccountByID(r.Context(), session.AccountID)
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not load account")
		return
	}
	device, err := s.store.DeviceByID(r.Context(), session.DeviceID)
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not load device")
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{
		"account": s.accountResponse(acct, device.Ed25519Pub),
		"device":  deviceResponseFrom(device),
	})
}

type serviceDeviceRequest struct {
	AccountID       string `json:"account_id"`
	DeviceID        string `json:"device_id"`
	DeviceCert      string `json:"device_cert"`
	DevicePublicKey string `json:"device_public_key"`
	ClientIP        string `json:"client_ip"`
	Challenge       string `json:"challenge"`
	Signature       string `json:"signature"`
}

func (s *Server) serviceAuth(next http.HandlerFunc) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		token := r.Header.Get("X-Service-Token")
		if token == "" || s.cfg.ServiceToken == "" ||
			subtle.ConstantTimeCompare([]byte(token), []byte(s.cfg.ServiceToken)) != 1 {
			writeError(w, http.StatusUnauthorized, "unauthorized", "service token required")
			return
		}
		next(w, r)
	}
}

func (s *Server) ipBanMiddleware(next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.URL.Path == "/healthz" {
			next.ServeHTTP(w, r)
			return
		}
		banned, err := s.store.IsIPBanned(r.Context(), clientIP(r))
		if err != nil {
			log.Printf("ip ban check: %v", err)
			writeError(w, http.StatusServiceUnavailable, "unavailable", "could not check access")
			return
		}
		if banned {
			writeError(w, http.StatusForbidden, "ip_banned", "this network address is banned")
			return
		}
		next.ServeHTTP(w, r)
	})
}

func (s *Server) verifyDevice(w http.ResponseWriter, r *http.Request) {
	var req serviceDeviceRequest
	if !decodeJSON(w, r, &req) {
		return
	}
	if req.ClientIP != "" {
		banned, err := s.store.IsIPBanned(r.Context(), req.ClientIP)
		if err != nil {
			writeError(w, http.StatusServiceUnavailable, "unavailable", "could not check access")
			return
		}
		if banned {
			writeError(w, http.StatusForbidden, "ip_banned", "this network address is banned")
			return
		}
	}
	accountID, err := uuid.Parse(req.AccountID)
	if err != nil {
		writeError(w, http.StatusBadRequest, "invalid_account", "invalid account ID")
		return
	}
	deviceID, err := uuid.Parse(req.DeviceID)
	if err != nil {
		writeError(w, http.StatusBadRequest, "invalid_device", "invalid device ID")
		return
	}
	devicePub, err := decodePublicKey(req.DevicePublicKey)
	if err != nil {
		writeError(w, http.StatusBadRequest, "invalid_device_key", "invalid device public key")
		return
	}
	cert, err := s.auth.VerifyDeviceCert(req.DeviceCert)
	if err != nil {
		writeError(w, http.StatusUnauthorized, "invalid_certificate", err.Error())
		return
	}
	if cert.AccountID != accountID || cert.DeviceID != deviceID || !bytes.Equal(cert.DevicePub, devicePub) {
		writeError(w, http.StatusUnauthorized, "certificate_mismatch", "device certificate does not match this device")
		return
	}
	if req.Challenge != "" || req.Signature != "" {
		challenge, err := hex.DecodeString(req.Challenge)
		if err != nil || len(challenge) != 32 {
			writeError(w, http.StatusBadRequest, "invalid_challenge", "invalid challenge")
			return
		}
		sig, err := hex.DecodeString(req.Signature)
		if err != nil || len(sig) != ed25519.SignatureSize {
			writeError(w, http.StatusBadRequest, "invalid_signature", "invalid signature")
			return
		}
		if !ed25519.Verify(ed25519.PublicKey(cert.DevicePub), challenge, sig) {
			writeError(w, http.StatusUnauthorized, "invalid_signature", "challenge signature verification failed")
			return
		}
	}
	acct, err := s.store.FindAccountByID(r.Context(), cert.AccountID)
	if errors.Is(err, store.ErrNotFound) {
		writeError(w, http.StatusUnauthorized, "invalid_account", "account not found")
		return
	}
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not check account")
		return
	}
	if acct.Status != "active" {
		writeError(w, http.StatusForbidden, "account_unavailable", "account is not active")
		return
	}
	device, err := s.store.DeviceByID(r.Context(), cert.DeviceID)
	if errors.Is(err, store.ErrNotFound) {
		writeError(w, http.StatusUnauthorized, "invalid_device", "device not found")
		return
	}
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not check device")
		return
	}
	if device.AccountID != acct.ID || device.Status != "active" || !bytes.Equal(device.Ed25519Pub, cert.DevicePub) {
		writeError(w, http.StatusForbidden, "device_unavailable", "device is not active")
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{
		"ok":         true,
		"account_id": acct.ID.String(),
		"handle":     acct.Handle,
		"device_id":  device.ID.String(),
		"status":     acct.Status,
	})
}

func (s *Server) roomContext(w http.ResponseWriter, r *http.Request, needMod bool) (store.AuthSession, uuid.UUID, string, bool) {
	session, ok := s.requireSession(w, r, false)
	if !ok {
		return store.AuthSession{}, uuid.Nil, "", false
	}
	roomID, err := roommanifest.NormalizeRoomID(r.PathValue("room"))
	if err != nil {
		writeError(w, http.StatusBadRequest, "invalid_room", "invalid room")
		return store.AuthSession{}, uuid.Nil, "", false
	}
	isNetworkAdmin := s.adminKeyMatches(hex.EncodeToString(session.DevicePub))
	if isNetworkAdmin {
		return session, uuid.Nil, roomID, true
	}
	role, status, err := s.store.RoomMembership(r.Context(), roomID, session.AccountID)
	if err != nil || status != "active" {
		writeError(w, http.StatusForbidden, "not_a_member", "active room membership required")
		return store.AuthSession{}, uuid.Nil, "", false
	}
	if needMod && role != "owner" && role != "moderator" {
		writeError(w, http.StatusForbidden, "forbidden", "room owner or moderator required")
		return store.AuthSession{}, uuid.Nil, "", false
	}
	return session, session.AccountID, roomID, true
}

func (s *Server) roomMembers(w http.ResponseWriter, r *http.Request) {
	session, _, roomID, ok := s.roomContext(w, r, false)
	if !ok {
		return
	}
	members, err := s.store.ListRoomMembers(r.Context(), roomID, 500)
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not list room members")
		return
	}
	role, _, _ := s.store.RoomMembership(r.Context(), roomID, session.AccountID)
	writeJSON(w, http.StatusOK, map[string]any{
		"room_id": roomID,
		"role":    role,
		"members": members,
	})
}

type roomModerationRequest struct {
	Reason string `json:"reason"`
	Role   string `json:"role"`
}

func (s *Server) roomBan(w http.ResponseWriter, r *http.Request) {
	session, _, roomID, ok := s.roomContext(w, r, true)
	if !ok {
		return
	}
	target, err := uuid.Parse(r.PathValue("account"))
	if err != nil {
		writeError(w, http.StatusBadRequest, "invalid_account", "invalid account")
		return
	}
	var req roomModerationRequest
	if !decodeJSON(w, r, &req) {
		return
	}
	if req.Reason == "" {
		req.Reason = "room moderator action"
	}
	if !s.adminKeyMatches(hex.EncodeToString(session.DevicePub)) {
		targetRole, _, _ := s.store.RoomMembership(r.Context(), roomID, target)
		if targetRole == "owner" {
			writeError(w, http.StatusForbidden, "forbidden", "cannot ban the room owner")
			return
		}
	}
	if err := s.store.BanRoomMember(r.Context(), roomID, target, session.AccountID, req.Reason); err != nil {
		if errors.Is(err, store.ErrNotFound) {
			writeError(w, http.StatusNotFound, "not_found", "account not found")
			return
		}
		writeError(w, http.StatusInternalServerError, "internal", "could not ban room member")
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{"ok": true})
}

func (s *Server) roomUnban(w http.ResponseWriter, r *http.Request) {
	session, _, roomID, ok := s.roomContext(w, r, true)
	if !ok {
		return
	}
	target, err := uuid.Parse(r.PathValue("account"))
	if err != nil {
		writeError(w, http.StatusBadRequest, "invalid_account", "invalid account")
		return
	}
	if err := s.store.UnbanRoomMember(r.Context(), roomID, target, session.AccountID); err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not unban room member")
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{"ok": true})
}

func (s *Server) roomRole(w http.ResponseWriter, r *http.Request) {
	session, _, roomID, ok := s.roomContext(w, r, true)
	if !ok {
		return
	}
	target, err := uuid.Parse(r.PathValue("account"))
	if err != nil {
		writeError(w, http.StatusBadRequest, "invalid_account", "invalid account")
		return
	}
	var req roomModerationRequest
	if !decodeJSON(w, r, &req) {
		return
	}
	isNetworkAdmin := s.adminKeyMatches(hex.EncodeToString(session.DevicePub))
	if req.Role == "owner" && !isNetworkAdmin {
		role, _, _ := s.store.RoomMembership(r.Context(), roomID, session.AccountID)
		if role != "owner" {
			writeError(w, http.StatusForbidden, "forbidden", "room owner required")
			return
		}
	}
	if !isNetworkAdmin {
		targetRole, _, _ := s.store.RoomMembership(r.Context(), roomID, target)
		if targetRole == "owner" {
			writeError(w, http.StatusForbidden, "forbidden", "cannot change the room owner role")
			return
		}
	}
	if err := s.store.SetRoomRole(r.Context(), roomID, target, session.AccountID, req.Role); err != nil {
		if errors.Is(err, store.ErrNotFound) {
			writeError(w, http.StatusNotFound, "not_found", "room member not found")
			return
		}
		writeError(w, http.StatusBadRequest, "invalid_role", "could not update room role")
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{"ok": true})
}

func (s *Server) adminKeyMatches(devicePubHex string) bool {
	if s.cfg.AdminKey == "" {
		return false
	}
	return subtle.ConstantTimeCompare([]byte(strings.ToLower(devicePubHex)), []byte(s.cfg.AdminKey)) == 1
}

func (s *Server) requireAdmin(w http.ResponseWriter, r *http.Request) (store.AuthSession, bool) {
	session, ok := s.requireSession(w, r, false)
	if !ok {
		return store.AuthSession{}, false
	}
	if s.cfg.AdminKey == "" || subtle.ConstantTimeCompare(
		[]byte(strings.ToLower(hex.EncodeToString(session.DevicePub))),
		[]byte(s.cfg.AdminKey)) != 1 {
		writeError(w, http.StatusForbidden, "forbidden", "network admin key required")
		return store.AuthSession{}, false
	}
	return session, true
}

func (s *Server) manageAccounts(w http.ResponseWriter, r *http.Request) {
	_, ok := s.requireAdmin(w, r)
	if !ok {
		return
	}
	limit, _ := strconv.Atoi(r.URL.Query().Get("limit"))
	accounts, err := s.store.ListAccounts(r.Context(), r.URL.Query().Get("q"), limit)
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not list accounts")
		return
	}
	out := make([]accountResponse, 0, len(accounts))
	for _, a := range accounts {
		r := accountResponseFrom(a)
		r.Admin = r.Role == "admin"
		out = append(out, r)
	}
	writeJSON(w, http.StatusOK, map[string]any{"accounts": out})
}

func (s *Server) manageBan(w http.ResponseWriter, r *http.Request) {
	session, ok := s.requireAdmin(w, r)
	if !ok {
		return
	}
	var req adminAccountRequest
	if !decodeJSON(w, r, &req) {
		return
	}
	acct, err := s.resolveAdminAccount(r, req)
	if errors.Is(err, store.ErrNotFound) {
		writeError(w, http.StatusNotFound, "not_found", "account not found")
		return
	}
	if err != nil {
		writeError(w, http.StatusBadRequest, "invalid_account", "invalid account")
		return
	}
	handle, err := s.store.BanAccount(r.Context(), acct.ID, req.Reason, "account:"+session.Handle, clientIP(r))
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not ban account")
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{"ok": true, "handle": handle, "account_id": acct.ID})
}

func (s *Server) manageUnban(w http.ResponseWriter, r *http.Request) {
	session, ok := s.requireAdmin(w, r)
	if !ok {
		return
	}
	var req adminAccountRequest
	if !decodeJSON(w, r, &req) {
		return
	}
	acct, err := s.resolveAdminAccount(r, req)
	if errors.Is(err, store.ErrNotFound) {
		writeError(w, http.StatusNotFound, "not_found", "account not found")
		return
	}
	if err != nil {
		writeError(w, http.StatusBadRequest, "invalid_account", "invalid account")
		return
	}
	handle, err := s.store.UnbanAccount(r.Context(), acct.ID, "account:"+session.Handle, clientIP(r))
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not unban account")
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{"ok": true, "handle": handle, "account_id": acct.ID})
}

func (s *Server) manageAccountDetail(w http.ResponseWriter, r *http.Request) {
	session, ok := s.requireAdmin(w, r)
	if !ok {
		return
	}
	id, err := uuid.Parse(r.PathValue("id"))
	if err != nil {
		writeError(w, http.StatusBadRequest, "invalid_account", "invalid account id")
		return
	}
	acct, err := s.store.FindAccountByID(r.Context(), id)
	if errors.Is(err, store.ErrNotFound) {
		writeError(w, http.StatusNotFound, "not_found", "account not found")
		return
	}
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not load account")
		return
	}
	devices, err := s.store.ListDevices(r.Context(), id)
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not load devices")
		return
	}
	sessions, err := s.store.ListSessions(r.Context(), id)
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not load sessions")
		return
	}
	recovery, err := s.store.RecoveryStats(r.Context(), id)
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not load recovery data")
		return
	}
	rooms, err := s.store.RoomsForAccount(r.Context(), id)
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not load rooms")
		return
	}
	_ = s.store.AddAudit(r.Context(), "account:"+session.Handle, "admin.account.view",
		id.String(), "{}", clientIP(r))
	writeJSON(w, http.StatusOK, map[string]any{
		"account": accountResponseFrom(acct), "devices": devices,
		"sessions": sessions, "recovery": recovery, "rooms": rooms,
	})
}

func (s *Server) manageAccountHold(w http.ResponseWriter, r *http.Request) {
	session, ok := s.requireAdmin(w, r)
	if !ok {
		return
	}
	id, err := uuid.Parse(r.PathValue("id"))
	if err != nil {
		writeError(w, http.StatusBadRequest, "invalid_account", "invalid account id")
		return
	}
	var req struct {
		Hold bool `json:"hold"`
	}
	if !decodeJSON(w, r, &req) {
		return
	}
	if err := s.store.SetAccountLegalHold(r.Context(), id, req.Hold); err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not update legal hold")
		return
	}
	_ = s.store.AddAudit(r.Context(), "account:"+session.Handle, "admin.account.legal_hold",
		id.String(), fmt.Sprintf(`{"hold":%t}`, req.Hold), clientIP(r))
	writeJSON(w, http.StatusOK, map[string]any{"ok": true})
}

func (s *Server) manageIPBans(w http.ResponseWriter, r *http.Request) {
	if _, ok := s.requireAdmin(w, r); !ok {
		return
	}
	bans, err := s.store.ListIPBans(r.Context(), 1000)
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not list IP bans")
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{"bans": bans})
}

func (s *Server) manageIPUnban(w http.ResponseWriter, r *http.Request) {
	session, ok := s.requireAdmin(w, r)
	if !ok {
		return
	}
	var req struct {
		IP string `json:"ip"`
	}
	if !decodeJSON(w, r, &req) {
		return
	}
	if err := s.store.UnbanIP(r.Context(), req.IP); err != nil {
		writeError(w, http.StatusBadRequest, "invalid_ip", "could not unban IP")
		return
	}
	_ = s.store.AddAudit(r.Context(), "account:"+session.Handle, "admin.ip.unban",
		req.IP, "{}", clientIP(r))
	writeJSON(w, http.StatusOK, map[string]any{"ok": true})
}

func (s *Server) manageIPHold(w http.ResponseWriter, r *http.Request) {
	session, ok := s.requireAdmin(w, r)
	if !ok {
		return
	}
	var req struct {
		IP   string `json:"ip"`
		Hold bool   `json:"hold"`
	}
	if !decodeJSON(w, r, &req) {
		return
	}
	if err := s.store.SetIPBanLegalHold(r.Context(), req.IP, req.Hold); err != nil {
		writeError(w, http.StatusBadRequest, "invalid_ip", "could not update IP hold")
		return
	}
	_ = s.store.AddAudit(r.Context(), "account:"+session.Handle, "admin.ip.legal_hold",
		req.IP, fmt.Sprintf(`{"hold":%t}`, req.Hold), clientIP(r))
	writeJSON(w, http.StatusOK, map[string]any{"ok": true})
}

func (s *Server) manageRooms(w http.ResponseWriter, r *http.Request) {
	if _, ok := s.requireAdmin(w, r); !ok {
		return
	}
	rooms, err := s.store.ListRooms(r.Context(), 1000)
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not list rooms")
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{"rooms": rooms})
}

func (s *Server) manageRoomHold(w http.ResponseWriter, r *http.Request) {
	session, ok := s.requireAdmin(w, r)
	if !ok {
		return
	}
	var req struct {
		Hold bool `json:"hold"`
	}
	if !decodeJSON(w, r, &req) {
		return
	}
	room := r.PathValue("room")
	if err := s.store.SetRoomLegalHold(r.Context(), room, req.Hold); err != nil {
		writeError(w, http.StatusBadRequest, "invalid_room", "could not update room hold")
		return
	}
	_ = s.store.AddAudit(r.Context(), "account:"+session.Handle, "admin.room.legal_hold",
		room, fmt.Sprintf(`{"hold":%t}`, req.Hold), clientIP(r))
	writeJSON(w, http.StatusOK, map[string]any{"ok": true})
}

func (s *Server) manageAudit(w http.ResponseWriter, r *http.Request) {
	if _, ok := s.requireAdmin(w, r); !ok {
		return
	}
	limit, _ := strconv.Atoi(r.URL.Query().Get("limit"))
	entries, err := s.store.Audit(r.Context(), limit)
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not list audit log")
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{"entries": entries})
}

func (s *Server) deleteAccount(w http.ResponseWriter, r *http.Request) {
	session, ok := s.requireSession(w, r, false)
	if !ok {
		return
	}
	if err := s.store.DeleteAccount(r.Context(), session.AccountID, "self:"+session.Handle, clientIP(r)); err != nil {
		if errors.Is(err, store.ErrLegalHold) {
			writeError(w, http.StatusConflict, "legal_hold", "account is under legal hold")
			return
		}
		log.Printf("delete account: %v", err)
		writeError(w, http.StatusInternalServerError, "internal", "could not delete account")
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{"ok": true})
}

func (s *Server) requireSession(w http.ResponseWriter, r *http.Request, allowBanned bool) (store.AuthSession, bool) {
	token := bearerToken(r)
	if token == "" {
		writeError(w, http.StatusUnauthorized, "unauthorized", "missing access token")
		return store.AuthSession{}, false
	}
	session, err := s.store.FindSessionByAccessHash(r.Context(), auth.HashToken(token))
	if errors.Is(err, store.ErrNotFound) {
		writeError(w, http.StatusUnauthorized, "unauthorized", "invalid access token")
		return store.AuthSession{}, false
	}
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not validate session")
		return store.AuthSession{}, false
	}
	if session.RevokedAt != nil || time.Now().After(session.AccessExpiresAt) {
		writeError(w, http.StatusUnauthorized, "unauthorized", "session is expired")
		return store.AuthSession{}, false
	}
	if !allowBanned && session.AccountStatus != "active" {
		writeError(w, http.StatusForbidden, "account_unavailable", "account is not active")
		return store.AuthSession{}, false
	}
	return session, true
}

func (s *Server) adminAuth(next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		token := bearerToken(r)
		if token == "" {
			token = r.Header.Get("X-Admin-Token")
		}
		if subtle.ConstantTimeCompare([]byte(token), []byte(s.cfg.AdminToken)) != 1 {
			writeError(w, http.StatusUnauthorized, "unauthorized", "admin token required")
			return
		}
		next.ServeHTTP(w, r)
	})
}

type adminAccountRequest struct {
	AccountID string `json:"account_id"`
	Handle    string `json:"handle"`
	Reason    string `json:"reason"`
}

func (s *Server) resolveAdminAccount(r *http.Request, req adminAccountRequest) (store.Account, error) {
	if req.AccountID != "" {
		id, err := uuid.Parse(req.AccountID)
		if err != nil {
			return store.Account{}, err
		}
		return s.store.FindAccountByID(r.Context(), id)
	}
	if req.Handle != "" {
		return s.store.FindAccountByHandle(r.Context(), auth.NormalizeHandle(req.Handle))
	}
	return store.Account{}, store.ErrNotFound
}

func (s *Server) adminBan(w http.ResponseWriter, r *http.Request) {
	var req adminAccountRequest
	if !decodeJSON(w, r, &req) {
		return
	}
	acct, err := s.resolveAdminAccount(r, req)
	if errors.Is(err, store.ErrNotFound) {
		writeError(w, http.StatusNotFound, "not_found", "account not found")
		return
	}
	if err != nil {
		writeError(w, http.StatusBadRequest, "invalid_account", "invalid account")
		return
	}
	handle, err := s.store.BanAccount(r.Context(), acct.ID, req.Reason, "admin", clientIP(r))
	if err != nil {
		log.Printf("admin ban: %v", err)
		writeError(w, http.StatusInternalServerError, "internal", "could not ban account")
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{"ok": true, "handle": handle, "account_id": acct.ID})
}

func (s *Server) adminUnban(w http.ResponseWriter, r *http.Request) {
	var req adminAccountRequest
	if !decodeJSON(w, r, &req) {
		return
	}
	acct, err := s.resolveAdminAccount(r, req)
	if errors.Is(err, store.ErrNotFound) {
		writeError(w, http.StatusNotFound, "not_found", "account not found")
		return
	}
	if err != nil {
		writeError(w, http.StatusBadRequest, "invalid_account", "invalid account")
		return
	}
	handle, err := s.store.UnbanAccount(r.Context(), acct.ID, "admin", clientIP(r))
	if err != nil {
		log.Printf("admin unban: %v", err)
		writeError(w, http.StatusInternalServerError, "internal", "could not unban account")
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{"ok": true, "handle": handle, "account_id": acct.ID})
}

func (s *Server) adminAccounts(w http.ResponseWriter, r *http.Request) {
	limit, _ := strconv.Atoi(r.URL.Query().Get("limit"))
	accounts, err := s.store.ListAccounts(r.Context(), r.URL.Query().Get("q"), limit)
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not list accounts")
		return
	}
	out := make([]accountResponse, 0, len(accounts))
	for _, a := range accounts {
		r := accountResponseFrom(a)
		r.Admin = r.Role == "admin"
		out = append(out, r)
	}
	writeJSON(w, http.StatusOK, map[string]any{"accounts": out})
}

func (s *Server) adminAudit(w http.ResponseWriter, r *http.Request) {
	limit, _ := strconv.Atoi(r.URL.Query().Get("limit"))
	entries, err := s.store.Audit(r.Context(), limit)
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal", "could not list audit log")
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{"entries": entries})
}

func accountResponseFrom(a store.Account) accountResponse {
	return accountResponse{ID: a.ID.String(), Handle: a.Handle, Status: a.Status,
		Role: a.Role, TrustLevel: a.TrustLevel, CreatedAt: a.CreatedAt,
		UpdatedAt: a.UpdatedAt, BanReason: a.BanReason, BannedAt: a.BannedAt,
		TermsVersion: a.TermsVersion, TermsAcceptedAt: a.TermsAcceptedAt,
		DeletedAt: a.DeletedAt, LegalHold: a.LegalHold}
}

func (s *Server) accountResponse(a store.Account, devicePub []byte) accountResponse {
	r := accountResponseFrom(a)
	r.Admin = s.adminKeyMatches(hex.EncodeToString(devicePub))
	if r.Admin {
		r.Role = "admin"
	}
	return r
}

func deviceResponseFrom(d store.Device) deviceResponse {
	return deviceResponse{ID: d.ID.String(), Name: d.Name, Status: d.Status, CreatedAt: d.CreatedAt}
}

func newRecoverySet(manager *auth.Manager, n int) ([]string, [][]byte, error) {
	codes, err := auth.NewRecoveryCodes(n)
	if err != nil {
		return nil, nil, err
	}
	hashes := make([][]byte, 0, n)
	for _, code := range codes {
		hashes = append(hashes, manager.HashRecoveryCode(code))
	}
	return codes, hashes, nil
}

func decodePublicKey(s string) ([]byte, error) {
	pub, err := hex.DecodeString(strings.TrimSpace(s))
	if err != nil || len(pub) != ed25519.PublicKeySize {
		return nil, errors.New("invalid device public key")
	}
	return pub, nil
}

func bearerToken(r *http.Request) string {
	h := r.Header.Get("Authorization")
	if strings.HasPrefix(h, "Bearer ") {
		return strings.TrimSpace(strings.TrimPrefix(h, "Bearer "))
	}
	return ""
}

func clientIP(r *http.Request) string {
	host, _, err := net.SplitHostPort(r.RemoteAddr)
	if err != nil {
		host = r.RemoteAddr
	}
	// Only trust forwarding headers from the local reverse proxy.
	if host == "127.0.0.1" || host == "::1" {
		if xff := r.Header.Get("X-Forwarded-For"); xff != "" {
			first := strings.TrimSpace(strings.Split(xff, ",")[0])
			if net.ParseIP(first) != nil {
				return first
			}
		}
		if xr := strings.TrimSpace(r.Header.Get("X-Real-IP")); net.ParseIP(xr) != nil {
			return xr
		}
	}
	return host
}

func decodeJSON(w http.ResponseWriter, r *http.Request, dst any) bool {
	r.Body = http.MaxBytesReader(w, r.Body, 1<<20)
	dec := json.NewDecoder(r.Body)
	if err := dec.Decode(dst); err != nil {
		writeError(w, http.StatusBadRequest, "invalid_json", "invalid JSON body")
		return false
	}
	if err := dec.Decode(&struct{}{}); err != io.EOF {
		writeError(w, http.StatusBadRequest, "invalid_json", "request body must contain one JSON object")
		return false
	}
	return true
}

func writeJSON(w http.ResponseWriter, status int, v any) {
	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(status)
	_ = json.NewEncoder(w).Encode(v)
}

func writeError(w http.ResponseWriter, status int, code, message string) {
	writeJSON(w, status, map[string]string{"error": message, "code": code})
}

type limiter struct {
	mu      sync.Mutex
	buckets map[string]*bucket
}

type bucket struct {
	count int
	reset time.Time
}

func newLimiter() *limiter { return &limiter{buckets: make(map[string]*bucket)} }

func (l *limiter) Allow(key string, max int, window time.Duration) bool {
	if max <= 0 {
		return true
	}
	now := time.Now()
	l.mu.Lock()
	defer l.mu.Unlock()
	if len(l.buckets) > 10000 {
		for k, b := range l.buckets {
			if now.After(b.reset) {
				delete(l.buckets, k)
			}
		}
	}
	b, ok := l.buckets[key]
	if !ok || now.After(b.reset) {
		l.buckets[key] = &bucket{count: 1, reset: now.Add(window)}
		return true
	}
	if b.count >= max {
		return false
	}
	b.count++
	return true
}
