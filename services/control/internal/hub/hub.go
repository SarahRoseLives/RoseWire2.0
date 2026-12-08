package hub

import (
	"context"
	"crypto/ed25519"
	"encoding/hex"
	"encoding/json"
	"errors"
	"log"
	"net"
	"net/http"
	"strings"
	"sync"
	"time"

	"github.com/coder/websocket"
	"github.com/google/uuid"

	"rosewire.network/control/internal/auth"
	"rosewire.network/control/internal/store"
)

type Server struct {
	store *store.Store
	auth  *auth.Manager
	mu    sync.Mutex
	rooms map[string]*room
}

type room struct {
	mu      sync.Mutex
	clients map[*client]struct{}
	history []chatMessage
}

type client struct {
	conn      *websocket.Conn
	writeMu   sync.Mutex
	accountID uuid.UUID
	deviceID  uuid.UUID
	handle    string
	senderID  string
}

type chatMessage struct {
	Type     string `json:"type"`
	ID       string `json:"id"`
	SenderID string `json:"sender_id"`
	Sender   string `json:"sender"`
	Cipher   string `json:"cipher"`
	TS       uint64 `json:"ts"`
}

type challengeMessage struct {
	Type      string `json:"type"`
	Challenge string `json:"challenge"`
}

type readyMessage struct {
	Type   string `json:"type"`
	Room   string `json:"room"`
	Online int    `json:"online"`
}

type presenceMessage struct {
	Type   string `json:"type"`
	Online int    `json:"online"`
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
	Signature       string `json:"signature"`
}

type clientMessage struct {
	Type   string `json:"type"`
	ID     string `json:"id"`
	Cipher string `json:"cipher"`
	TS     uint64 `json:"ts"`
}

func New(st *store.Store, manager *auth.Manager) *Server {
	return &Server{store: st, auth: manager, rooms: make(map[string]*room)}
}

func (s *Server) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	channelID := r.PathValue("room")
	if !validRoomID(channelID) {
		http.Error(w, "invalid room", http.StatusBadRequest)
		return
	}
	if banned, err := s.store.IsIPBanned(r.Context(), requestIP(r)); err == nil && banned {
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
	c, err := s.authenticate(r.Context(), r, am, challenge)
	if err != nil {
		_ = writeJSON(conn, errorMessage{Type: "auth_error", Error: err.Error()})
		return
	}
	c.conn = conn

	rm := s.room(channelID)
	rm.mu.Lock()
	rm.clients[c] = struct{}{}
	online := len(rm.clients)
	history := append([]chatMessage(nil), rm.history...)
	rm.mu.Unlock()

	if err := c.send(readyMessage{Type: "ready", Room: channelID, Online: online}); err != nil {
		s.leave(channelID, rm, c)
		return
	}
	for _, msg := range history {
		_ = c.send(msg)
	}
	s.broadcast(channelID, rm, presenceMessage{Type: "presence", Online: online})

	defer func() {
		s.leave(channelID, rm, c)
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
		msg := chatMessage{
			Type: "chat", ID: cm.ID, SenderID: c.senderID, Sender: c.handle,
			Cipher: cm.Cipher, TS: cm.TS,
		}
		rm.mu.Lock()
		rm.history = append(rm.history, msg)
		if len(rm.history) > 200 {
			rm.history = rm.history[len(rm.history)-200:]
		}
		rm.mu.Unlock()
		s.broadcast(channelID, rm, msg)
	}
}

func (s *Server) authenticate(ctx context.Context, r *http.Request, am authMessage,
	challenge []byte) (*client, error) {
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
	return &client{
		accountID: accountID, deviceID: deviceID, handle: acct.Handle,
		senderID: hex.EncodeToString(cert.DevicePub),
	}, nil
}

func (s *Server) room(id string) *room {
	s.mu.Lock()
	defer s.mu.Unlock()
	rm := s.rooms[id]
	if rm == nil {
		rm = &room{clients: make(map[*client]struct{})}
		s.rooms[id] = rm
	}
	return rm
}

func (s *Server) leave(channelID string, rm *room, c *client) {
	rm.mu.Lock()
	if _, ok := rm.clients[c]; !ok {
		rm.mu.Unlock()
		return
	}
	delete(rm.clients, c)
	online := len(rm.clients)
	empty := online == 0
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
	s.broadcast(channelID, rm, presenceMessage{Type: "presence", Online: online})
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
