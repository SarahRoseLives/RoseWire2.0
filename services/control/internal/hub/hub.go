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
	store          *store.Store
	auth           *auth.Manager
	enterThreshold int
	leaveThreshold int
	historyDays    int
	historyMax     int
	mu             sync.Mutex
	rooms          map[string]*room
}

type room struct {
	mu        sync.Mutex
	clients   map[*client]struct{}
	mode      string
	seq       uint64
	epoch     uint64
	salt      string
	epochs    map[uint64]string
	history   []chatMessage
	modeGrace time.Time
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

func New(st *store.Store, manager *auth.Manager, enter, leave, historyDays, historyMax int) *Server {
	if enter <= 0 {
		enter = 30
	}
	if leave < 0 || leave >= enter {
		leave = 24
	}
	if historyDays <= 0 {
		historyDays = 7
	}
	if historyMax <= 0 {
		historyMax = 1000
	}
	return &Server{
		store: st, auth: manager,
		enterThreshold: enter, leaveThreshold: leave,
		historyDays: historyDays, historyMax: historyMax,
		rooms: make(map[string]*room),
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

	rm, err := s.room(r.Context(), channelID)
	if err != nil {
		_ = writeJSON(conn, errorMessage{Type: "auth_error", Error: "room unavailable"})
		return
	}
	state, history := s.join(channelID, rm, c)
	defer s.leave(channelID, rm, c)
	if err := c.send(state); err != nil {
		return
	}
	for _, msg := range history {
		_ = c.send(msg)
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
		rm.mu.Lock()
		rm.history = append(rm.history, msg)
		if len(rm.history) > s.historyMax {
			rm.history = rm.history[len(rm.history)-s.historyMax:]
		}
		seq := rm.seq
		rm.mu.Unlock()
		if err := s.store.AppendHostedMessage(context.Background(), channelID, store.HostedMessage{
			ID: msg.ID, SenderID: msg.SenderID, Sender: msg.Sender, Cipher: msg.Cipher,
			TS: msg.TS, Epoch: msg.Epoch, Salt: msg.Salt, Sequence: seq,
		}); err != nil {
			log.Printf("append hosted message %s: %v", channelID, err)
		}
		_ = s.store.PruneHostedMessages(context.Background(), channelID,
			time.Now().Add(-time.Duration(s.historyDays)*24*time.Hour), s.historyMax)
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

func (s *Server) join(channelID string, rm *room, c *client) (roomStateMessage, []chatMessage) {
	rm.mu.Lock()
	rm.clients[c] = struct{}{}
	rm.seq++
	rm.epoch++
	rm.salt = newSalt()
	rm.epochs[rm.epoch] = rm.salt
	s.updateModeLocked(rm)
	state := rm.stateLocked(channelID)
	var history []chatMessage
	if rm.mode == "hosted" {
		history = append(history, rm.history...)
	}
	stateToSave := store.HostedRoom{RoomID: channelID, Mode: rm.mode, Sequence: rm.seq,
		Epoch: rm.epoch, Salt: rm.salt}
	rm.mu.Unlock()
	if err := s.store.SaveHostedRoomState(context.Background(), stateToSave); err != nil {
		log.Printf("save hosted room %s: %v", channelID, err)
	}
	if err := s.store.AddHostedEpoch(context.Background(), channelID, stateToSave.Epoch, stateToSave.Salt); err != nil {
		log.Printf("save hosted epoch %s: %v", channelID, err)
	}
	s.broadcastState(channelID, rm)
	return state, history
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
	stateToSave := store.HostedRoom{RoomID: channelID, Mode: rm.mode, Sequence: rm.seq,
		Epoch: rm.epoch, Salt: rm.salt}
	rm.mu.Unlock()
	if err := s.store.SaveHostedRoomState(context.Background(), stateToSave); err != nil {
		log.Printf("save hosted room %s: %v", channelID, err)
	}
	if err := s.store.AddHostedEpoch(context.Background(), channelID, stateToSave.Epoch, stateToSave.Salt); err != nil {
		log.Printf("save hosted epoch %s: %v", channelID, err)
	}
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
	} else if rm.mode == "hosted" && online <= s.leaveThreshold &&
		time.Now().After(rm.modeGrace) {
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
	stored, err := s.store.LoadHostedRoom(ctx, id)
	if err != nil {
		return nil, err
	}
	epochs, err := s.store.LoadHostedEpochs(ctx, id)
	if err != nil {
		return nil, err
	}
	history, err := s.store.HostedHistory(ctx, id, s.historyMax,
		time.Now().Add(-time.Duration(s.historyDays)*24*time.Hour))
	if err != nil {
		return nil, err
	}
	rm := &room{
		clients: make(map[*client]struct{}),
		mode:    stored.Mode,
		seq:     stored.Sequence,
		epoch:   stored.Epoch,
		salt:    stored.Salt,
		epochs:  make(map[uint64]string, len(epochs)),
	}
	for _, e := range epochs {
		rm.epochs[e.Epoch] = e.Salt
	}
	rm.epochs[rm.epoch] = rm.salt
	if rm.mode == "hosted" {
		// Give reconnect storms time to restore the active membership count
		// before the persisted hosted mode can be demoted.
		rm.modeGrace = time.Now().Add(30 * time.Second)
	}
	for _, m := range history {
		rm.history = append(rm.history, chatMessage{
			Type: "chat", ID: m.ID, SenderID: m.SenderID, Sender: m.Sender,
			Cipher: m.Cipher, TS: m.TS, Epoch: m.Epoch, Salt: m.Salt,
		})
	}
	s.rooms[id] = rm
	return rm, nil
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
