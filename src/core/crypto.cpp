#include "core/crypto.h"
#include "core/archive.h"
#include "core/util.h"

#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sodium.h>

namespace rw {

void cryptoInit() {
    static bool done = false;
    if (!done) {
        if (sodium_init() < 0) {
            logError("libsodium initialisation failed");
        }
        done = true;
    }
}

static void appendString(std::vector<uint8_t>& out, const std::string& s) {
    uint32_t n = uint32_t(s.size());
    for (int i = 0; i < 4; ++i) out.push_back(uint8_t((n >> (8 * i)) & 0xff));
    out.insert(out.end(), s.begin(), s.end());
}

static std::vector<uint8_t> signMessage(const Key32& /*id*/, const Key32& ephPk,
                                        const std::string& nickname,
                                        const std::string& accountId,
                                        const std::string& deviceCert) {
    static const char* domain = "RoseWire-handshake-v2";
    std::vector<uint8_t> msg(domain, domain + std::strlen(domain));
    msg.insert(msg.end(), ephPk.begin(), ephPk.end());
    appendString(msg, nickname);
    appendString(msg, accountId);
    appendString(msg, deviceCert);
    return msg;
}

Identity Identity::generate() {
    cryptoInit();
    Identity id;
    crypto_sign_keypair(id.pk.data(), id.sk.data());
    return id;
}

Identity Identity::fromSeed(const uint8_t seed[32]) {
    cryptoInit();
    Identity id;
    crypto_sign_seed_keypair(id.pk.data(), id.sk.data(), seed);
    return id;
}

Identity Identity::loadOrCreate(const std::string& path) {
    cryptoInit();
    std::ifstream in(path, std::ios::binary);
    if (in) {
        std::string hex((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        while (!hex.empty() && (hex.back() == '\n' || hex.back() == '\r' || hex.back() == ' '))
            hex.pop_back();
        auto seed = hexDecode(hex);
        if (seed.size() >= 32) {
            return fromSeed(seed.data());
        }
        logWarn("identity file %s is malformed, generating new identity", path.c_str());
    }

    Identity id = generate();
    id.save(path);
    return id;
}

bool Identity::save(const std::string& path) const {
    try {
        std::filesystem::path p(path);
        if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path());
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        // We store the 32-byte seed (first half of the secret key) so the
        // identity can be reconstructed deterministically.
        out << hexEncode(sk.data(), 32) << "\n";
        out.close();
        std::filesystem::permissions(p,
            std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
            std::filesystem::perm_options::replace);
        return true;
    } catch (...) {
        return false;
    }
}

std::string Identity::idHex() const { return hexEncode(pk.data(), pk.size()); }

std::vector<uint8_t> Identity::sign(const std::vector<uint8_t>& msg) const {
    std::vector<uint8_t> sig(crypto_sign_BYTES);
    unsigned long long siglen = 0;
    crypto_sign_detached(sig.data(), &siglen, msg.data(), msg.size(), sk.data());
    sig.resize(size_t(siglen));
    return sig;
}

bool Identity::verify(const Key32& pk, const std::vector<uint8_t>& msg,
                      const std::vector<uint8_t>& sig) {
    if (sig.size() != crypto_sign_BYTES) return false;
    return crypto_sign_verify_detached(sig.data(), msg.data(), msg.size(), pk.data()) == 0;
}

namespace {
std::string uuidFromBytes(const uint8_t* p) {
    char out[37];
    std::snprintf(out, sizeof out,
                  "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                  p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7],
                  p[8], p[9], p[10], p[11], p[12], p[13], p[14], p[15]);
    return out;
}

uint64_t readU64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= uint64_t(p[i]) << (8 * (7 - i));
    return v;
}
} // namespace

std::optional<DeviceCertificate> verifyDeviceCertificate(const std::string& encoded,
                                                         const Key32& signingKey) {
    cryptoInit();
    std::vector<uint8_t> raw(encoded.size());
    size_t rawLen = 0;
    if (sodium_base642bin(raw.data(), raw.size(), encoded.c_str(), encoded.size(),
                          nullptr, &rawLen, nullptr,
                          sodium_base64_VARIANT_URLSAFE_NO_PADDING) != 0) {
        return std::nullopt;
    }
    raw.resize(rawLen);
    if (raw.size() < 87 + crypto_sign_BYTES || std::memcmp(raw.data(), "RWC2", 4) != 0)
        return std::nullopt;
    size_t bodyLen = raw.size() - crypto_sign_BYTES;
    std::vector<uint8_t> body(raw.begin(), raw.begin() + bodyLen);
    std::vector<uint8_t> sig(raw.begin() + bodyLen, raw.end());
    if (!Identity::verify(signingKey, body, sig)) return std::nullopt;

    uint16_t handleLen = uint16_t(raw[85] << 8) | uint16_t(raw[86]);
    if (handleLen > 64 || 87 + size_t(handleLen) != bodyLen) return std::nullopt;
    DeviceCertificate cert;
    cert.accountId = uuidFromBytes(raw.data() + 4);
    cert.deviceId = uuidFromBytes(raw.data() + 20);
    std::memcpy(cert.devicePub.data(), raw.data() + 36, 32);
    cert.status = raw[68];
    cert.issued = readU64(raw.data() + 69);
    cert.expires = readU64(raw.data() + 77);
    cert.handle.assign(reinterpret_cast<const char*>(raw.data() + 87), handleLen);
    if (cert.status != 1) return std::nullopt;
    uint64_t now = uint64_t(std::time(nullptr));
    if (now > cert.expires) return std::nullopt;
    return cert;
}

std::optional<PeerAccount> verifyPeerAccount(const HandshakeHello& hello,
                                              const Key32& signingKey) {
    if (hello.accountId.empty() || hello.deviceCert.empty()) return std::nullopt;
    auto cert = verifyDeviceCertificate(hello.deviceCert, signingKey);
    if (!cert) return std::nullopt;
    if (cert->accountId != hello.accountId) return std::nullopt;
    if (std::memcmp(cert->devicePub.data(), hello.idPk.data(), 32) != 0) return std::nullopt;
    PeerAccount out;
    out.accountId = cert->accountId;
    out.handle = cert->handle;
    return out;
}

std::vector<uint8_t> randomBytes(size_t n) {
    cryptoInit();
    std::vector<uint8_t> v(n);
    randombytes_buf(v.data(), n);
    return v;
}

std::vector<uint8_t> hashBlob(const void* data, size_t n) {
    cryptoInit();
    std::vector<uint8_t> out(crypto_generichash_BYTES);
    crypto_generichash(out.data(), out.size(),
                       static_cast<const unsigned char*>(data), n, nullptr, 0);
    return out;
}

std::vector<uint8_t> hashBlob(const std::vector<uint8_t>& data) {
    return hashBlob(data.data(), data.size());
}

Key32 deriveChannelKey(const Key32& channelId) {
    static const char* domain = "RoseWire-channel-mesh-key-v1";
    std::vector<uint8_t> input(domain, domain + std::strlen(domain));
    input.insert(input.end(), channelId.begin(), channelId.end());
    auto h = hashBlob(input.data(), input.size());
    Key32 key{};
    std::memcpy(key.data(), h.data(), key.size());
    return key;
}

Key32 deriveHostedEpochKey(const Key32& channelKey, uint64_t epoch,
                           const std::string& saltHex) {
    static const char* domain = "RoseWire-hosted-room-key-v1";
    std::vector<uint8_t> input(domain, domain + std::strlen(domain));
    input.insert(input.end(), channelKey.begin(), channelKey.end());
    uint64_t e = epoch;
    for (int i = 0; i < 8; ++i) input.push_back(uint8_t((e >> (8 * (7 - i))) & 0xff));
    auto salt = hexDecode(saltHex);
    input.insert(input.end(), salt.begin(), salt.end());
    auto h = hashBlob(input.data(), input.size());
    Key32 key{};
    std::memcpy(key.data(), h.data(), key.size());
    return key;
}

std::vector<uint8_t> sealChannelPayload(const Key32& key,
                                        const std::vector<uint8_t>& plaintext) {
    std::array<uint8_t, crypto_secretbox_NONCEBYTES> nonce{};
    randombytes_buf(nonce.data(), nonce.size());
    std::vector<uint8_t> cipher(plaintext.size() + crypto_secretbox_MACBYTES);
    if (crypto_secretbox_easy(cipher.data(), plaintext.data(), plaintext.size(),
                              nonce.data(), key.data()) != 0)
        return {};
    std::vector<uint8_t> out(nonce.size() + cipher.size());
    std::memcpy(out.data(), nonce.data(), nonce.size());
    std::memcpy(out.data() + nonce.size(), cipher.data(), cipher.size());
    return out;
}

std::optional<std::vector<uint8_t>> openChannelPayload(const Key32& key,
                                                       const std::vector<uint8_t>& blob) {
    if (blob.size() < crypto_secretbox_NONCEBYTES + crypto_secretbox_MACBYTES)
        return std::nullopt;
    const uint8_t* nonce = blob.data();
    const uint8_t* cipher = blob.data() + crypto_secretbox_NONCEBYTES;
    size_t cipherLen = blob.size() - crypto_secretbox_NONCEBYTES;
    std::vector<uint8_t> plain(cipherLen - crypto_secretbox_MACBYTES);
    if (crypto_secretbox_open_easy(plain.data(), cipher, cipherLen, nonce, key.data()) != 0)
        return std::nullopt;
    return plain;
}

// ---------------------------------------------------------------------------
// HandshakeHello
// ---------------------------------------------------------------------------

std::vector<uint8_t> HandshakeHello::encode() const {
    Writer w;
    w.raw(idPk.data(), idPk.size());
    w.raw(ephPk.data(), ephPk.size());
    w.bytes(sig);
    w.str(nickname);
    w.str(accountId);
    w.str(deviceCert);
    return w.take();
}

std::optional<HandshakeHello> HandshakeHello::decode(const std::vector<uint8_t>& data) {
    Reader r(data);
    HandshakeHello h;
    const uint8_t* p1 = r.takePtr(32);
    const uint8_t* p2 = r.takePtr(32);
    if (!p1 || !p2) return std::nullopt;
    std::memcpy(h.idPk.data(), p1, 32);
    std::memcpy(h.ephPk.data(), p2, 32);
    h.sig = r.bytes();
    h.nickname = r.str();
    h.accountId = r.str();
    h.deviceCert = r.str();
    if (!r.ok() || h.sig.size() != crypto_sign_BYTES) return std::nullopt;
    if (h.nickname.size() > 64) h.nickname.resize(64);
    return h;
}

// ---------------------------------------------------------------------------
// SecureSession
// ---------------------------------------------------------------------------

static Key32 kdf(const Key32& base, const char* label) {
    std::vector<uint8_t> input(base.begin(), base.end());
    input.insert(input.end(), label, label + std::strlen(label));
    auto h = hashBlob(input.data(), input.size());
    Key32 out{};
    std::memcpy(out.data(), h.data(), out.size());
    return out;
}

HandshakeHello SecureSession::makeHello(const Identity& id, const std::string& accountId,
                                        const std::string& deviceCert) {
    cryptoInit();
    localId_ = id.pk;
    crypto_box_keypair(localEphPk_.data(), localEphSk_.data());
    haveLocal_ = true;

    HandshakeHello h;
    h.idPk = id.pk;
    h.ephPk = localEphPk_;
    h.nickname = id.nickname;
    h.accountId = accountId;
    h.deviceCert = deviceCert;
    h.sig = id.sign(signMessage(id.pk, localEphPk_, h.nickname, h.accountId, h.deviceCert));
    return h;
}

bool SecureSession::acceptHello(const HandshakeHello& hello) {
    if (!haveLocal_) {
        logWarn("acceptHello called before makeHello");
        return false;
    }
    if (!Identity::verify(hello.idPk, signMessage(hello.idPk, hello.ephPk, hello.nickname,
                                                  hello.accountId, hello.deviceCert),
                          hello.sig)) {
        logWarn("peer handshake signature verification failed");
        return false;
    }

    std::array<uint8_t, 32> shared{};
    if (crypto_scalarmult(shared.data(), localEphSk_.data(), hello.ephPk.data()) != 0) {
        logWarn("peer sent a low-order handshake key");
        return false;
    }

    peerId_ = hello.idPk;
    peerEphPk_ = hello.ephPk;

    const bool localIsLow = std::memcmp(localId_.data(), peerId_.data(), 32) < 0;
    const Key32& lowId = localIsLow ? localId_ : peerId_;
    const Key32& highId = localIsLow ? peerId_ : localId_;
    const Key32& lowEph = localIsLow ? localEphPk_ : peerEphPk_;
    const Key32& highEph = localIsLow ? peerEphPk_ : localEphPk_;

    std::vector<uint8_t> material;
    material.insert(material.end(), shared.begin(), shared.end());
    material.insert(material.end(), lowId.begin(), lowId.end());
    material.insert(material.end(), highId.begin(), highId.end());
    material.insert(material.end(), lowEph.begin(), lowEph.end());
    material.insert(material.end(), highEph.begin(), highEph.end());

    auto sessionHash = hashBlob(material.data(), material.size());
    Key32 session{};
    std::memcpy(session.data(), sessionHash.data(), 32);

    sendKey_ = kdf(session, localIsLow ? "rw-ab-v1" : "rw-ba-v1");
    recvKey_ = kdf(session, localIsLow ? "rw-ba-v1" : "rw-ab-v1");
    ready_ = true;
    return true;
}

std::string SecureSession::peerIdHex() const { return hexEncode(peerId_.data(), peerId_.size()); }

std::vector<uint8_t> SecureSession::seal(const std::vector<uint8_t>& plaintext) {
    if (!ready_) return {};
    std::array<uint8_t, crypto_secretbox_NONCEBYTES> nonce{};
    randombytes_buf(nonce.data(), nonce.size());
    std::vector<uint8_t> cipher(plaintext.size() + crypto_secretbox_MACBYTES);
    crypto_secretbox_easy(cipher.data(), plaintext.data(), plaintext.size(),
                          nonce.data(), sendKey_.data());
    std::vector<uint8_t> out(nonce.size() + cipher.size());
    std::memcpy(out.data(), nonce.data(), nonce.size());
    std::memcpy(out.data() + nonce.size(), cipher.data(), cipher.size());
    return out;
}

std::optional<std::vector<uint8_t>> SecureSession::open(const std::vector<uint8_t>& blob) {
    if (!ready_) return std::nullopt;
    if (blob.size() < crypto_secretbox_NONCEBYTES + crypto_secretbox_MACBYTES) return std::nullopt;
    const uint8_t* nonce = blob.data();
    const uint8_t* cipher = blob.data() + crypto_secretbox_NONCEBYTES;
    size_t cipherLen = blob.size() - crypto_secretbox_NONCEBYTES;
    std::vector<uint8_t> plain(cipherLen - crypto_secretbox_MACBYTES);
    if (crypto_secretbox_open_easy(plain.data(), cipher, cipherLen, nonce, recvKey_.data()) != 0)
        return std::nullopt;
    return plain;
}

} // namespace rw
