#include "client/mesh.h"
#include "core/protocol.h"
#include "core/util.h"

#include <sodium.h>

#include <algorithm>
#include <cstring>

namespace rw {
namespace {

constexpr uint16_t kMeshMagic = 0x524d; // "RM"
constexpr uint16_t kMeshVersion = 1;
constexpr size_t kMaxMeshCiphertext = 16 * 1024;
constexpr uint8_t kMaxMeshTtl = 16;

std::vector<uint8_t> signingBytes(const MeshMessage& msg) {
    Writer w;
    writeKey32(w, msg.channelId);
    writeKey32(w, msg.messageId);
    writeKey32(w, msg.sender);
    w.u64(msg.senderSeq);
    w.u64(msg.timestamp);
    w.bytes(msg.ciphertext);
    return w.take();
}

std::string keyHex(const Key32& key) { return hexEncode(key.data(), key.size()); }

uint64_t mix64(uint64_t x) {
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebull;
    x ^= x >> 31;
    return x;
}

} // namespace

std::vector<uint8_t> encodeMeshMessage(const MeshMessage& msg) {
    Writer w;
    w.u16(kMeshMagic);
    w.u16(kMeshVersion);
    writeKey32(w, msg.channelId);
    writeKey32(w, msg.messageId);
    writeKey32(w, msg.sender);
    w.u64(msg.senderSeq);
    w.u64(msg.timestamp);
    w.u8(msg.ttl);
    w.bytes(msg.ciphertext);
    w.bytes(msg.signature);
    return w.take();
}

std::optional<MeshMessage> decodeMeshMessage(const std::vector<uint8_t>& data) {
    if (data.size() > 64 * 1024) return std::nullopt;
    Reader r(data);
    uint16_t magic = r.u16();
    uint16_t version = r.u16();
    if (magic != kMeshMagic || version != kMeshVersion) return std::nullopt;
    MeshMessage msg;
    msg.channelId = readKey32(r);
    msg.messageId = readKey32(r);
    msg.sender = readKey32(r);
    msg.senderSeq = r.u64();
    msg.timestamp = r.u64();
    msg.ttl = r.u8();
    msg.ciphertext = r.bytes();
    msg.signature = r.bytes();
    if (!r.ok() || msg.ciphertext.size() > kMaxMeshCiphertext ||
        msg.signature.size() != crypto_sign_BYTES || msg.ttl > kMaxMeshTtl)
        return std::nullopt;
    return msg;
}

bool signMeshMessage(MeshMessage& msg, const Identity& signer) {
    msg.sender = signer.pk;
    msg.signature = signer.sign(signingBytes(msg));
    return msg.signature.size() == crypto_sign_BYTES;
}

bool verifyMeshMessage(const MeshMessage& msg) {
    if (msg.signature.size() != crypto_sign_BYTES) return false;
    return Identity::verify(msg.sender, signingBytes(msg), msg.signature);
}

MeshRoom::MeshRoom(Key32 channelId, Key32 localId, MeshConfig cfg)
    : channelId_(channelId), localId_(localId), cfg_(cfg) {}

void MeshRoom::setNeighbors(const std::vector<Key32>& neighbors) {
    neighbors_.clear();
    for (auto& n : neighbors) addNeighbor(n);
}

void MeshRoom::addNeighbor(const Key32& neighbor) {
    if (std::memcmp(neighbor.data(), localId_.data(), 32) == 0) return;
    neighbors_.insert(neighbor);
}

void MeshRoom::removeNeighbor(const Key32& neighbor) { neighbors_.erase(neighbor); }

std::vector<Key32> MeshRoom::selectNeighbors(const std::vector<Key32>& candidates,
                                             size_t count) const {
    std::vector<Key32> pool;
    pool.reserve(candidates.size());
    for (auto& c : candidates) {
        if (std::memcmp(c.data(), localId_.data(), 32) != 0) pool.push_back(c);
    }
    std::sort(pool.begin(), pool.end());
    pool.erase(std::unique(pool.begin(), pool.end()), pool.end());
    if (pool.size() <= count) return pool;

    uint64_t seed = 0x9e3779b97f4a7c15ull;
    for (auto& k : pool) {
        uint64_t v = 0;
        std::memcpy(&v, k.data(), sizeof v);
        seed ^= mix64(v + seed);
    }
    std::sort(pool.begin(), pool.end(), [seed](const Key32& a, const Key32& b) {
        uint64_t ha = 0, hb = 0;
        std::memcpy(&ha, a.data(), sizeof ha);
        std::memcpy(&hb, b.data(), sizeof hb);
        return mix64(ha ^ seed) < mix64(hb ^ seed);
    });
    pool.resize(count);
    return pool;
}

MeshMessage MeshRoom::createMessage(const Identity& sender,
                                    const std::vector<uint8_t>& ciphertext) {
    MeshMessage msg;
    msg.channelId = channelId_;
    auto id = randomBytes(32);
    std::memcpy(msg.messageId.data(), id.data(), 32);
    msg.sender = sender.pk;
    msg.senderSeq = ++senderSeq_;
    msg.timestamp = nowMs();
    msg.ttl = cfg_.ttl;
    msg.ciphertext = ciphertext;
    signMeshMessage(msg, sender);
    rememberMessage(msg);
    return msg;
}

MeshReceiveResult MeshRoom::receive(const MeshMessage& msg, const Key32& /*from*/) {
    MeshReceiveResult out;
    if (std::memcmp(msg.channelId.data(), channelId_.data(), 32) != 0) return out;
    if (msg.ttl > kMaxMeshTtl || !verifyMeshMessage(msg)) return out;
    if (hasSeen(msg.messageId)) return out;
    rememberMessage(msg);
    out.accepted = true;
    out.deliver = true;
    if (msg.ttl > 1 && cfg_.fanout > 0) {
        out.forward = msg;
        out.forward.ttl = uint8_t(msg.ttl - 1);
    }
    return out;
}

std::vector<Key32> MeshRoom::forwardTargets(const MeshMessage& msg,
                                            const Key32& from) const {
    std::vector<Key32> pool;
    for (auto& n : neighbors_) {
        if (std::memcmp(n.data(), from.data(), 32) != 0) pool.push_back(n);
    }
    if (pool.size() <= cfg_.fanout) return pool;

    uint64_t seed = 0;
    std::memcpy(&seed, msg.messageId.data(), sizeof seed);
    std::sort(pool.begin(), pool.end(), [seed](const Key32& a, const Key32& b) {
        uint64_t ha = 0, hb = 0;
        std::memcpy(&ha, a.data(), sizeof ha);
        std::memcpy(&hb, b.data(), sizeof hb);
        return mix64(ha ^ seed) < mix64(hb ^ seed);
    });
    pool.resize(cfg_.fanout);
    return pool;
}

bool MeshRoom::hasSeen(const Key32& messageId) const {
    return seen_.count(keyHex(messageId)) != 0;
}

std::vector<Key32> MeshRoom::recentIds(size_t max) const {
    std::vector<Key32> ids;
    ids.reserve(std::min(max, recentOrder_.size()));
    size_t start = recentOrder_.size() > max ? recentOrder_.size() - max : 0;
    for (size_t i = start; i < recentOrder_.size(); ++i) {
        auto it = recent_.find(recentOrder_[i]);
        if (it == recent_.end()) continue;
        ids.push_back(it->second.messageId);
    }
    return ids;
}

std::vector<Key32> MeshRoom::missingIds(const std::vector<Key32>& ids) const {
    std::vector<Key32> missing;
    for (auto& id : ids)
        if (!hasSeen(id) && missing.size() < 256) missing.push_back(id);
    return missing;
}

const MeshMessage* MeshRoom::findRecent(const Key32& messageId) const {
    auto it = recent_.find(keyHex(messageId));
    return it == recent_.end() ? nullptr : &it->second;
}

void MeshRoom::remember(const Key32& messageId) {
    std::string id = keyHex(messageId);
    if (!seen_.insert(id).second) return;
    seenOrder_.push_back(id);
    while (seenOrder_.size() > cfg_.seenLimit) {
        seen_.erase(seenOrder_.front());
        seenOrder_.pop_front();
    }
}

void MeshRoom::rememberMessage(const MeshMessage& msg) {
    remember(msg.messageId);
    std::string id = keyHex(msg.messageId);
    if (recent_.count(id)) return;
    recent_[id] = msg;
    recentOrder_.push_back(id);
    while (recentOrder_.size() > 1000) {
        recent_.erase(recentOrder_.front());
        recentOrder_.pop_front();
    }
}

} // namespace rw
