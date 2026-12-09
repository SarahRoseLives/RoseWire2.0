package hub

import (
	"context"
	"crypto/ed25519"
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"errors"
	"log"
	"net"
	"net/http"
	"sort"
	"strings"
	"sync"
	"time"

	"github.com/coder/websocket"
	"github.com/google/uuid"

	"rosewire.network/control/internal/auth"
	"rosewire.network/control/internal/roommanifest"
	"rosewire.network/control/internal/store"
)

type Server struct {
	store            *store.Store
	auth             *auth.Manager
	enterThreshold   int
	leaveThreshold   int
	messagePerMinute int
	maxMembers       int
	connsPerIP       int
	connsPerAccount  int
	mu               sync.Mutex
	rooms            map[string]*room
	connMu           sync.Mutex
	ipConns          map[string]int
	accountConns     map[uuid.UUID]int
	rateMu           sync.Mutex
	messageWindows   map[uuid.UUID]*messageWindow
}

type room struct {
	mu      sync.Mutex
	clients map[*client]struct{}
	mode    string
	seq     uint64
	epoch   uint64
	salt    string
	epochs  map[uint64]string
}

type messageWindow struct {
	count int
	reset time.Time
}

type client struct {
	conn      *websocket.Conn
	writeMu   sync.Mutex
	accountID uuid.UUID
	deviceID  uuid.UUID
	handle    string
	senderID  string
	roomID    string
	roomRole  string
	ip        string
	lastCheck time.Time
}

type memberInfo struct {
	AccountID string `json:"account_id"`
	DeviceID  string `json:"device_id"`
	Handle    string `json:"handle"`
	SenderID  string `json:"sender_id"`
	Role      string `json:"role"`
}

type roomStateMessage struct {
	Type     string       `json:"type"`
	Room     string       `json:"room"`
	Mode     string       `json:"mode"`
	Sequence uint64       `json:"sequence"`
	Epoch    uint64       `json:"epoch"`
	Salt     string       `json:"salt"`
	Online   int          `json:"online"`
	Members  []memberInfo `json:"members"`
}

type chatMessage struct {
	Type     string `json:"type"`
	ID       string `json:"id"`
	SenderID string `json:"sender_id"`
	Sender   string `json:"sender"`
	Cipher   string `json:"cipher"`
	TS       uint64 `json:"ts"`
	Epoch    uint64 `json:"epoch"`
	Salt     string `json:"salt"`
}

type challengeMessage struct {
	Type      string `json:"type"`
	Challenge string `json:"challenge"`
}

type errorMessage struct {
	Type  string `json:"type"`
	Error string `json:"error"`
}

type authMessage struct {
	Type            string `json:"type"`
	AccountID       string `json:"account_id"`
	DeviceID        string `json:"device_id"`
	DeviceCert      string `json:"device_cert"`
	DevicePublicKey string `json:"device_public_key"`
	Manifest        string `json:"manifest"`
	Signature       string `json:"signature"`
}

type clientMessage struct {
	Type   string `json:"type"`
	ID     string `json:"id"`
	Cipher string `json:"cipher"`
	TS     uint64 `json:"ts"`
	Epoch  uint64 `json:"epoch"`
	Salt   string `json:"salt"`
}

func New(st *store.Store, manager *auth.Manager, enter, leave, messagePerMinute,
	maxMembers, connsPerIP, connsPerAccount int) *Server {
	if enter <= 0 {
		enter = 30
	}
	if leave < 0 || leave >= enter {
		leave = 24
	}
	if messagePerMinute <= 0 {
		messagePerMinute = 30
	}
	if maxMembers <= 0 {
		maxMembers = 500
	}
	if connsPerIP <= 0 {
		connsPerIP = 20
	}
	if connsPerAccount <= 0 {
		connsPerAccount = 3
	}
	return &Server{
		store: st, auth: manager,
		enterThreshold: enter, leaveThreshold: leave,
		messagePerMinute: messagePerMinute, maxMembers: maxMembers,
		connsPerIP: connsPerIP, connsPerAccount: connsPerAccount,
		rooms:          make(map[string]*room),
		ipConns:        make(map[string]int),
		accountConns:   make(map[uuid.UUID]int),
		messageWindows: make(map[uuid.UUID]*messageWindow),
	}
}

func (s *Server) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	channelID := r.PathValue("room")
	if !validRoomID(channelID) {
		http.Error(w, "invalid room", http.StatusBadRequest)
		return
	}
	ip := requestIP(r)
	if banned, err := s.store.IsIPBanned(r.Context(), ip); err == nil && banned {
		http.Error(w, "network address banned", http.StatusForbidden)
		return
	}

	conn, err := websocket.Accept(w, r, &websocket.AcceptOptions{InsecureSkipVerify: true})
	if err != nil {
		return
	}
	defer conn.CloseNow()
	conn.SetReadLimit(512 * 1024)

	challenge, err := auth.NewChallenge()
	if err != nil {
		return
	}
	if err := writeJSON(conn, challengeMessage{Type: "challenge", Challenge: hex.EncodeToString(challenge)}); err != nil {
		return
	}
	ctx, cancel := context.WithTimeout(r.Context(), 10*time.Second)
	_, data, err := conn.Read(ctx)
	cancel()
	if err != nil {
		return
	}
	var am authMessage
	if err := json.Unmarshal(data, &am); err != nil || am.Type != "auth" {
		_ = writeJSON(conn, errorMessage{Type: "auth_error", Error: "authentication required"})
		return
	}
	c, err := s.authenticate(r.Context(), r, am, challenge, channelID)
	if err != nil {
		_ = writeJSON(conn, errorMessage{Type: "auth_error", Error: err.Error()})
		return
	}
	c.conn = conn
	c.ip = ip

	if !s.reserveConnection(ip, c.accountID) {
		_ = writeJSON(conn, errorMessage{Type: "auth_error", Error: "connection limit reached"})
		return
	}
	defer s.releaseConnection(ip, c.accountID)

	rm, err := s.room(r.Context(), channelID)
	if err != nil {
		_ = writeJSON(conn, errorMessage{Type: "auth_error", Error: "room unavailable"})
		return
	}
	state, err := s.join(channelID, rm, c)
	if err != nil {
		_ = writeJSON(conn, errorMessage{Type: "auth_error", Error: err.Error()})
		return
	}
	defer s.leave(channelID, rm, c)
	if err := c.send(state); err != nil {
		return
	}

	done := make(chan struct{})
	defer close(done)
	go func() {
		ticker := time.NewTicker(30 * time.Second)
		defer ticker.Stop()
		for {
			select {
			case <-done:
				return
			case <-ticker.C:
				if err := s.validateCurrent(c); err != nil {
					log.Printf("hosted membership revoked for %s: %v", c.senderID, err)
					_ = c.conn.Close(websocket.StatusPolicyViolation, "membership revoked")
					return
				}
			}
		}
	}()

	for {
		_, data, err := conn.Read(context.Background())
		if err != nil {
			return
		}
		var cm clientMessage
		if err := json.Unmarshal(data, &cm); err != nil || cm.Type != "chat" {
			continue
		}
		if !validChat(cm) {
			continue
		}
		rm.mu.Lock()
		if rm.mode != "hosted" {
			rm.mu.Unlock()
			continue
		}
		if _, member := rm.clients[c]; !member {
			rm.mu.Unlock()
			continue
		}
		if err := s.validateRoom(c); err != nil {
			rm.mu.Unlock()
			return
		}
		if !s.allowMessage(c.accountID) {
			rm.mu.Unlock()
			_ = c.send(errorMessage{Type: "error", Error: "message rate limit reached"})
			continue
		}
		epoch, salt := cm.Epoch, cm.Salt
		if salt == "" || rm.epochs[epoch] != salt {
			rm.mu.Unlock()
			continue
		}
		rm.mu.Unlock()
		if time.Since(c.lastCheck) > 30*time.Second {
			if err := s.validateCurrent(c); err != nil {
				log.Printf("hosted membership revoked for %s: %v", c.senderID, err)
				return
			}
			c.lastCheck = time.Now()
		}
		msg := chatMessage{
			Type: "chat", ID: cm.ID, SenderID: c.senderID, Sender: c.handle,
			Cipher: cm.Cipher, TS: cm.TS, Epoch: epoch, Salt: salt,
		}
		s.broadcast(channelID, rm, msg)
	}
}

func (s *Server) authenticate(ctx context.Context, r *http.Request, am authMessage,
	challenge []byte, channelID string) (*client, error) {
	accountID, err := uuid.Parse(am.AccountID)
	if err != nil {
		return nil, errors.New("invalid account")
	}
	deviceID, err := uuid.Parse(am.DeviceID)
	if err != nil {
		return nil, errors.New("invalid device")
	}
	devicePub, err := hex.DecodeString(am.DevicePublicKey)
	if err != nil || len(devicePub) != ed25519.PublicKeySize {
		return nil, errors.New("invalid device key")
	}
	cert, err := s.auth.VerifyDeviceCert(am.DeviceCert)
	if err != nil {
		return nil, err
	}
	if cert.AccountID != accountID || cert.DeviceID != deviceID ||
		!bytesEqual(cert.DevicePub, devicePub) {
		return nil, errors.New("certificate does not match device")
	}
	sig, err := hex.DecodeString(am.Signature)
	if err != nil || !ed25519.Verify(ed25519.PublicKey(cert.DevicePub), challenge, sig) {
		return nil, errors.New("signature verification failed")
	}
	acct, err := s.store.FindAccountByID(ctx, accountID)
	if err != nil || acct.Status != "active" {
		return nil, errors.New("account is not active")
	}
	device, err := s.store.DeviceByID(ctx, deviceID)
	if err != nil || device.Status != "active" || device.AccountID != accountID ||
		!bytesEqual(device.Ed25519Pub, cert.DevicePub) {
		return nil, errors.New("device is not active")
	}
	if banned, err := s.store.IsIPBanned(ctx, requestIP(r)); err == nil && banned {
		return nil, errors.New("network address is banned")
	}
	manifestBytes, err := hex.DecodeString(am.Manifest)
	if err != nil {
		return nil, errors.New("invalid room manifest")
	}
	manifest, err := roommanifest.Parse(manifestBytes)
	if err != nil {
		return nil, err
	}
	if manifest.IDHex != channelID {
		return nil, errors.New("room manifest does not match room")
	}
	var ownerID *uuid.UUID
	if creator, err := s.store.FindAccountByDevicePub(ctx, manifest.CreatorPub); err == nil {
		ownerID = &creator.ID
	}
	if _, err := s.store.EnsureRoom(ctx, channelID, manifest.Name, manifest.Topic,
		manifest.CreatorPub, ownerID); err != nil {
		return nil, errors.New("room metadata rejected")
	}
	role, err := s.store.JoinRoom(ctx, channelID, accountID)
	if err != nil {
		if errors.Is(err, store.ErrRoomBanned) {
			return nil, errors.New("you are banned from this room")
		}
		return nil, err
	}
	return &client{
		accountID: accountID, deviceID: deviceID, handle: acct.Handle,
		senderID: hex.EncodeToString(cert.DevicePub), roomID: channelID,
		roomRole: role, lastCheck: time.Now(),
	}, nil
}

func (s *Server) validateCurrent(c *client) error {
	acct, err := s.store.FindAccountByID(context.Background(), c.accountID)
	if err != nil || acct.Status != "active" {
		return errors.New("account is not active")
	}
	device, err := s.store.DeviceByID(context.Background(), c.deviceID)
	if err != nil || device.Status != "active" || device.AccountID != c.accountID {
		return errors.New("device is not active")
	}
	if banned, err := s.store.IsIPBanned(context.Background(), c.ip); err == nil && banned {
		return errors.New("network address is banned")
	}
	if err := s.validateRoom(c); err != nil {
		return err
	}
	return nil
}

func (s *Server) validateRoom(c *client) error {
	role, status, err := s.store.RoomMembership(context.Background(), c.roomID, c.accountID)
	if err != nil || status != "active" {
		return errors.New("room membership is not active")
	}
	banned, err := s.store.IsRoomBanned(context.Background(), c.roomID, c.accountID)
	if err != nil || banned {
		return errors.New("room membership is banned")
	}
	c.roomRole = role
	return nil
}

func (s *Server) join(channelID string, rm *room, c *client) (roomStateMessage, error) {
	rm.mu.Lock()
	if len(rm.clients) >= s.maxMembers {
		rm.mu.Unlock()
		return roomStateMessage{}, errors.New("room is full")
	}
	rm.clients[c] = struct{}{}
	rm.seq++
	rm.epoch++
	rm.salt = newSalt()
	rm.epochs[rm.epoch] = rm.salt
	s.updateModeLocked(rm)
	state := rm.stateLocked(channelID)
	rm.mu.Unlock()
	s.broadcastState(channelID, rm)
	return state, nil
}

func (s *Server) leave(channelID string, rm *room, c *client) {
	rm.mu.Lock()
	if _, ok := rm.clients[c]; !ok {
		rm.mu.Unlock()
		return
	}
	delete(rm.clients, c)
	rm.seq++
	rm.epoch++
	rm.salt = newSalt()
	rm.epochs[rm.epoch] = rm.salt
	online := len(rm.clients)
	empty := online == 0
	s.updateModeLocked(rm)
	rm.mu.Unlock()
	_ = c.conn.Close(websocket.StatusNormalClosure, "left")
	if empty {
		s.mu.Lock()
		if s.rooms[channelID] == rm {
			delete(s.rooms, channelID)
		}
		s.mu.Unlock()
		return
	}
	s.broadcastState(channelID, rm)
}

func (s *Server) updateModeLocked(rm *room) {
	if rm.mode == "" {
		rm.mode = "p2p"
	}
	online := len(rm.clients)
	if online == 0 {
		return
	}
	if rm.mode == "p2p" && online >= s.enterThreshold {
		rm.mode = "hosted"
	} else if rm.mode == "hosted" && online <= s.leaveThreshold {
		rm.mode = "p2p"
	}
}

func (rm *room) stateLocked(channelID string) roomStateMessage {
	members := make([]memberInfo, 0, len(rm.clients))
	for c := range rm.clients {
		members = append(members, memberInfo{
			AccountID: c.accountID.String(), DeviceID: c.deviceID.String(),
			Handle: c.handle, SenderID: c.senderID, Role: c.roomRole,
		})
	}
	sort.Slice(members, func(i, j int) bool { return members[i].Handle < members[j].Handle })
	return roomStateMessage{
		Type: "room_state", Room: channelID, Mode: rm.mode,
		Sequence: rm.seq, Epoch: rm.epoch, Salt: rm.salt,
		Online: len(rm.clients), Members: members,
	}
}

func (s *Server) broadcastState(channelID string, rm *room) {
	rm.mu.Lock()
	state := rm.stateLocked(channelID)
	clients := make([]*client, 0, len(rm.clients))
	for c := range rm.clients {
		clients = append(clients, c)
	}
	rm.mu.Unlock()
	for _, c := range clients {
		_ = c.send(state)
	}
}

func (s *Server) room(ctx context.Context, id string) (*room, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if rm := s.rooms[id]; rm != nil {
		return rm, nil
	}
	salt := newSalt()
	if salt == "" {
		return nil, errors.New("could not create room salt")
	}
	rm := &room{
		clients: make(map[*client]struct{}),
		mode:    "p2p",
		// State is ephemeral. Seed the sequence from wall time so clients
		// accept the new state after a control-service restart.
		seq:    uint64(time.Now().UnixNano()),
		epoch:  1,
		salt:   salt,
		epochs: map[uint64]string{1: salt},
	}
	s.rooms[id] = rm
	return rm, nil
}

func (s *Server) reserveConnection(ip string, accountID uuid.UUID) bool {
	s.connMu.Lock()
	defer s.connMu.Unlock()
	if s.ipConns[ip] >= s.connsPerIP || s.accountConns[accountID] >= s.connsPerAccount {
		return false
	}
	s.ipConns[ip]++
	s.accountConns[accountID]++
	return true
}

func (s *Server) releaseConnection(ip string, accountID uuid.UUID) {
	s.connMu.Lock()
	defer s.connMu.Unlock()
	if s.ipConns[ip] <= 1 {
		delete(s.ipConns, ip)
	} else {
		s.ipConns[ip]--
	}
	if s.accountConns[accountID] <= 1 {
		delete(s.accountConns, accountID)
	} else {
		s.accountConns[accountID]--
	}
}

func (s *Server) allowMessage(accountID uuid.UUID) bool {
	now := time.Now()
	s.rateMu.Lock()
	defer s.rateMu.Unlock()
	if len(s.messageWindows) > 10000 {
		for id, w := range s.messageWindows {
			if now.After(w.reset) {
				delete(s.messageWindows, id)
			}
		}
	}
	w := s.messageWindows[accountID]
	if w == nil || now.After(w.reset) {
		s.messageWindows[accountID] = &messageWindow{count: 1, reset: now.Add(time.Minute)}
		return true
	}
	if w.count >= s.messagePerMinute {
		return false
	}
	w.count++
	return true
}

func (s *Server) broadcast(channelID string, rm *room, msg any) {
	data, err := json.Marshal(msg)
	if err != nil {
		return
	}
	rm.mu.Lock()
	clients := make([]*client, 0, len(rm.clients))
	for c := range rm.clients {
		clients = append(clients, c)
	}
	rm.mu.Unlock()
	for _, c := range clients {
		if err := c.sendRaw(data); err != nil {
			log.Printf("hub write %s: %v", channelID, err)
		}
	}
}

func (c *client) send(v any) error {
	data, err := json.Marshal(v)
	if err != nil {
		return err
	}
	return c.sendRaw(data)
}

func (c *client) sendRaw(data []byte) error {
	c.writeMu.Lock()
	defer c.writeMu.Unlock()
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	return c.conn.Write(ctx, websocket.MessageText, data)
}

func writeJSON(conn *websocket.Conn, v any) error {
	data, err := json.Marshal(v)
	if err != nil {
		return err
	}
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	return conn.Write(ctx, websocket.MessageText, data)
}

func newSalt() string {
	raw := make([]byte, 32)
	if _, err := rand.Read(raw); err != nil {
		return ""
	}
	return hex.EncodeToString(raw)
}

func validRoomID(id string) bool {
	if len(id) < 8 || len(id) > 128 {
		return false
	}
	_, err := hex.DecodeString(id)
	return err == nil
}

func validChat(m clientMessage) bool {
	if m.ID == "" || len(m.ID) > 128 || m.Cipher == "" || len(m.Cipher) > 256*1024 {
		return false
	}
	_, err := hex.DecodeString(m.Cipher)
	return err == nil
}

func bytesEqual(a, b []byte) bool {
	if len(a) != len(b) {
		return false
	}
	var v byte
	for i := range a {
		v |= a[i] ^ b[i]
	}
	return v == 0
}

func requestIP(r *http.Request) string {
	host, _, err := net.SplitHostPort(r.RemoteAddr)
	if err != nil {
		host = r.RemoteAddr
	}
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
