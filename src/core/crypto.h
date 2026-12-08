#pragma once
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace rw {

using Key32 = std::array<uint8_t, 32>;

void cryptoInit();

struct Identity {
    Key32 pk{};       // Ed25519 public key
    std::array<uint8_t, 64> sk{}; // Ed25519 secret key
    std::string nickname = "anonymous";

    static Identity generate();
    static Identity fromSeed(const uint8_t seed[32]);
    static Identity loadOrCreate(const std::string& path);
    bool save(const std::string& path) const;

    std::string idHex() const;
    std::vector<uint8_t> sign(const std::vector<uint8_t>& msg) const;
    static bool verify(const Key32& pk, const std::vector<uint8_t>& msg,
                       const std::vector<uint8_t>& sig);
};

struct DeviceCertificate {
    std::string accountId;
    std::string deviceId;
    std::string handle;
    Key32 devicePub{};
    uint8_t status = 0;
    uint64_t issued = 0;
    uint64_t expires = 0;
};

// Verify a server-issued v2 device certificate. This checks the Ed25519
// signature, status, and expiry; callers still need to compare the account ID
// and device key with the identity being authenticated.
std::optional<DeviceCertificate> verifyDeviceCertificate(const std::string& encoded,
                                                         const Key32& signingKey);

struct PeerAccount {
    std::string accountId;
    std::string handle;
};

std::vector<uint8_t> randomBytes(size_t n);
std::vector<uint8_t> hashBlob(const void* data, size_t n);
std::vector<uint8_t> hashBlob(const std::vector<uint8_t>& data);

// Derive a channel-wide mesh key and seal/open a mesh payload with it.
Key32 deriveChannelKey(const Key32& channelId);

// Derive the server-versioned hosted-room epoch key from the channel key and
// the server-provided epoch salt. The server never receives the channel key.
Key32 deriveHostedEpochKey(const Key32& channelKey, uint64_t epoch,
                           const std::string& saltHex);
std::vector<uint8_t> sealChannelPayload(const Key32& key,
                                        const std::vector<uint8_t>& plaintext);
std::optional<std::vector<uint8_t>> openChannelPayload(const Key32& key,
                                                       const std::vector<uint8_t>& blob);

// Authenticated ephemeral X25519 handshake that yields per-direction
// XSalsa20-Poly1305 keys. Both peers exchange a HELLO containing their
// long-term Ed25519 key, an ephemeral X25519 key, and a signature over the
// ephemeral key. Relays only ever see opaque ciphertext.
struct HandshakeHello {
    Key32 idPk{};
    Key32 ephPk{};
    std::vector<uint8_t> sig;
    std::string nickname;
    std::string accountId;
    std::string deviceCert;

    std::vector<uint8_t> encode() const;
    static std::optional<HandshakeHello> decode(const std::vector<uint8_t>& data);
};

// Validate a peer's account binding against a pinned control-service key.
std::optional<PeerAccount> verifyPeerAccount(const HandshakeHello& hello,
                                              const Key32& signingKey);

class SecureSession {
public:
    // Build our outbound HELLO. Call once per session. accountId/deviceCert
    // may be empty for legacy/headless peers.
    HandshakeHello makeHello(const Identity& id, const std::string& accountId = {},
                             const std::string& deviceCert = {});

    // Verify the peer's HELLO and derive the session keys. Returns false on
    // signature/validation failure.
    bool acceptHello(const HandshakeHello& hello);

    bool ready() const { return ready_; }
    Key32 peerId() const { return peerId_; }
    std::string peerIdHex() const;

    std::vector<uint8_t> seal(const std::vector<uint8_t>& plaintext);
    std::optional<std::vector<uint8_t>> open(const std::vector<uint8_t>& blob);

private:
    Key32 localId_{};
    Key32 localEphPk_{};
    std::array<uint8_t, 32> localEphSk_{};
    Key32 peerId_{};
    Key32 peerEphPk_{};
    Key32 sendKey_{};
    Key32 recvKey_{};
    bool ready_ = false;
    bool haveLocal_ = false;
};

} // namespace rw
