#include "client/network.h"
#include "client/hosted_room.h"
#include "core/util.h"

#include <sodium.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>

namespace fs = std::filesystem;

namespace rw {
namespace {

constexpr uint32_t kStoreMagic = 0x43435752u; // "RWCC"
constexpr uint16_t kStoreVersion = 2;
constexpr const char* kInvitePrefix = "RWINV1:";

std::string b64Encode(const std::vector<uint8_t>& data) {
    size_t n = sodium_base64_encoded_len(data.size(), sodium_base64_VARIANT_URLSAFE_NO_PADDING);
    std::vector<char> out(n);
    sodium_bin2base64(out.data(), out.size(), data.data(), data.size(),
                      sodium_base64_VARIANT_URLSAFE_NO_PADDING);
    return std::string(out.data());
}

std::vector<uint8_t> b64Decode(const std::string& text) {
    std::vector<uint8_t> out(text.size());
    size_t len = 0;
    if (sodium_base642bin(out.data(), out.size(), text.c_str(), text.size(), nullptr, &len,
                          nullptr, sodium_base64_VARIANT_URLSAFE_NO_PADDING) != 0)
        return {};
    out.resize(len);
    return out;
}

std::vector<uint8_t> channelKeySigningBytes(const Key32& channelId, uint64_t epoch,
                                            const Key32& key) {
    static const char* domain = "RoseWire-channel-key-v1";
    Writer w;
    w.raw(domain, std::strlen(domain));
    writeKey32(w, channelId);
    w.u64(epoch);
    writeKey32(w, key);
    return w.take();
}

void rotateChannelKeyMaterial(ChannelState& ch, const Identity& signer) {
    auto raw = randomBytes(32);
    std::memcpy(ch.meshKey.data(), raw.data(), 32);
    uint64_t next = ch.meshKeyValid ? ch.meshEpoch + 1 : 1;
    if (next == 0) next = 1;
    ch.meshEpoch = next;
    ch.meshKeySigner = signer.pk;
    ch.meshKeyValid = true;
    ch.meshKeySignature = signer.sign(
        channelKeySigningBytes(ch.manifest.id, ch.meshEpoch, ch.meshKey));
}

void installRandomChannelKey(ChannelState& ch, const Identity& creator) {
    ch.meshKeyValid = false;
    ch.meshEpoch = 0;
    rotateChannelKeyMaterial(ch, creator);
}

std::string peerColorLocal(const std::string& id) {
    uint32_t h = 2166136261u;
    for (unsigned char c : id) { h ^= c; h *= 16777619u; }
    double hue = double(h % 360);
    double s = 0.52, v = 0.96;
    double c = v * s;
    double x = c * (1 - std::abs(std::fmod(hue / 60.0, 2.0) - 1));
    double m = v - c;
    double r = 0, g = 0, b = 0;
    if (hue < 60) { r = c; g = x; }
    else if (hue < 120) { r = x; g = c; }
    else if (hue < 180) { g = c; b = x; }
    else if (hue < 240) { g = x; b = c; }
    else if (hue < 300) { r = x; b = c; }
    else { r = c; b = x; }
    char buf[16];
    std::snprintf(buf, sizeof buf, "#%02x%02x%02x", int((r + m) * 255), int((g + m) * 255),
                  int((b + m) * 255));
    return buf;
}

std::string trimTo(const std::string& s, size_t maxLen) {
    std::string out = s;
    if (out.size() > maxLen) out.resize(maxLen);
    return out;
}

bool keyEqual(const Key32& a, const Key32& b) {
    return std::memcmp(a.data(), b.data(), 32) == 0;
}

void writeIdList(Writer& w, const std::vector<std::string>& ids) {
    w.u16(uint16_t(std::min<size_t>(ids.size(), 65535)));
    for (size_t i = 0; i < ids.size() && i < 65535; ++i) {
        Key32 key = channelKeyFromHex(ids[i]);
        w.raw(key.data(), key.size());
    }
}

std::vector<Key32> readIdList(Reader& r) {
    uint16_t count = r.u16();
    std::vector<Key32> out;
    for (uint16_t i = 0; i < count && r.ok(); ++i) {
        const uint8_t* p = r.takePtr(32);
        if (!p) break;
        Key32 key{};
        std::memcpy(key.data(), p, 32);
        out.push_back(key);
    }
    return out;
}

} // namespace

std::string NetworkClient::selfIdHex() const { return identity_.idHex(); }

NetworkClient::Conn* NetworkClient::bootstrapConn() {
    for (auto& [fd, c] : conns_) {
        if (c->kind == Conn::Bootstrap && c->registered && !c->closing) return c.get();
    }
    return nullptr;
}

ChannelState* NetworkClient::findChannelLocked(const std::string& idHex) {
    for (auto& ch : state_.channels) {
        if (channelIdHex(ch.manifest.id) == idHex) return &ch;
    }
    return nullptr;
}

bool NetworkClient::isChannelAdminLocked(const ChannelState& ch) const {
    return isChannelAdmin(ch.manifest, identity_.pk);
}

std::vector<std::string> NetworkClient::channelMemberIdsLocked(const ChannelState& ch) const {
    std::vector<std::string> ids;
    std::set<std::string> seen;
    for (auto& key : ch.roster.members) {
        std::string id = channelIdHex(key);
        if (id == selfIdHex()) continue;
        if (seen.insert(id).second) ids.push_back(id);
    }
    return ids;
}

// ---------------------------------------------------------------------------
// Persistence
// ---------------------------------------------------------------------------

void NetworkClient::loadChannelStore() {
    if (channelsPath_.empty()) return;
    std::ifstream in(channelsPath_, std::ios::binary);
    if (!in) return;
    std::vector<uint8_t> data((std::istreambuf_iterator<char>(in)),
                              std::istreambuf_iterator<char>());
    Reader r(data);
    uint32_t magic = r.u32();
    uint16_t version = r.u16();
    uint32_t count = r.u32();
    if (!r.ok() || magic != kStoreMagic || version < 1 || version > kStoreVersion) {
        logWarn("channel store %s is unreadable", channelsPath_.c_str());
        return;
    }
    state_.channels.clear();
    pendingInviteTokens_.clear();
    pendingPublicCreates_.clear();
    std::set<std::string> seenIds;

    for (uint32_t i = 0; i < count && r.ok(); ++i) {
        auto manifestBytes = r.bytes();
        bool joined = r.b();
        bool pending = r.b();
        uint64_t lastRead = r.u64();
        auto rosterBytes = r.bytes();
        auto joinToken = r.bytes();
        auto manifest = decodeChannelManifest(manifestBytes);
        if (!manifest || !verifyChannelManifest(*manifest)) continue;
        std::string id = channelIdHex(manifest->id);
        if (!seenIds.insert(id).second) continue;
        ChannelRoster roster;
        if (auto decoded = decodeChannelRoster(rosterBytes)) roster = *decoded;
        if (manifest->isPrivate) {
            if (!verifyChannelRoster(roster, *manifest)) continue;
        } else {
            if (std::memcmp(roster.channelId.data(), manifest->id.data(), 32) != 0) continue;
        }
        ChannelState ch;
        ch.manifest = *manifest;
        ch.roster = roster;
        ch.roster.channelId = manifest->id;
        ch.joined = joined;
        ch.pending = pending;
        ch.joinToken = joinToken;
        ch.lastRead = lastRead;
        if (version >= 2) {
            bool keyValid = r.b();
            if (!r.ok()) break;
            if (keyValid) {
                Key32 key = readKey32(r);
                uint64_t epoch = r.u64();
                Key32 signer = readKey32(r);
                auto sig = r.bytes();
                if (!r.ok()) break;
                bool builtin = isBuiltinChannel(manifest->id);
                if (!builtin && sig.size() == crypto_sign_BYTES &&
                    isChannelAdmin(*manifest, signer) &&
                    Identity::verify(signer, channelKeySigningBytes(manifest->id, epoch, key), sig)) {
                    ch.meshKey = key;
                    ch.meshEpoch = epoch;
                    ch.meshKeySigner = signer;
                    ch.meshKeySignature = sig;
                    ch.meshKeyValid = true;
                }
            }
        }
        if (ch.joined && !rosterHasMember(ch.roster, identity_.pk)) {
            if (ch.manifest.isPrivate)
                ch.joined = false;
            else
                ch.roster.members.push_back(identity_.pk);
        }
        state_.channels.push_back(std::move(ch));
    }

    uint32_t inviteCount = r.u32();
    for (uint32_t i = 0; i < inviteCount && r.ok(); ++i) {
        const uint8_t* idp = r.takePtr(32);
        auto hash = r.bytes();
        uint64_t expires = r.u64();
        if (!idp || hash.size() != 32) break;
        PendingInviteToken tok;
        std::memcpy(tok.tokenHash.data(), hash.data(), 32);
        Key32 cid{};
        std::memcpy(cid.data(), idp, 32);
        tok.channelId = channelIdHex(cid);
        tok.expires = expires;
        pendingInviteTokens_.push_back(tok);
    }

    uint32_t createCount = r.u32();
    for (uint32_t i = 0; i < createCount && r.ok(); ++i) {
        auto bytes = r.bytes();
        auto m = decodeChannelManifest(bytes);
        if (!m || m->isPrivate || !verifyChannelManifest(*m)) continue;
        PendingPublicCreate pc;
        pc.manifest = *m;
        pendingPublicCreates_[channelIdHex(m->id)] = pc;
    }
    logInfo("loaded %zu channel(s) from %s", state_.channels.size(), channelsPath_.c_str());
}

void NetworkClient::saveChannelStore() {
    if (channelsPath_.empty()) return;
    Writer w;
    w.u32(kStoreMagic);
    w.u16(kStoreVersion);
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        w.u32(uint32_t(state_.channels.size()));
        for (auto& ch : state_.channels) {
            w.bytes(encodeChannelManifest(ch.manifest));
            w.b(ch.joined);
            w.b(ch.pending);
            w.u64(ch.lastRead);
            w.bytes(encodeChannelRoster(ch.roster));
            w.bytes(ch.joinToken);
            w.b(ch.meshKeyValid);
            if (ch.meshKeyValid) {
                writeKey32(w, ch.meshKey);
                w.u64(ch.meshEpoch);
                writeKey32(w, ch.meshKeySigner);
                w.bytes(ch.meshKeySignature);
            }
        }
    }
    w.u32(uint32_t(pendingInviteTokens_.size()));
    for (auto& tok : pendingInviteTokens_) {
        Key32 cid = channelKeyFromHex(tok.channelId);
        w.raw(cid.data(), cid.size());
        w.bytes(std::vector<uint8_t>(tok.tokenHash.begin(), tok.tokenHash.end()));
        w.u64(tok.expires);
    }
    w.u32(uint32_t(pendingPublicCreates_.size()));
    for (auto& [id, pc] : pendingPublicCreates_) w.bytes(encodeChannelManifest(pc.manifest));

    try {
        fs::path path(channelsPath_);
        if (path.has_parent_path()) fs::create_directories(path.parent_path());
        std::string tmp = channelsPath_ + ".tmp";
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out) {
                logWarn("cannot write channel store %s", tmp.c_str());
                return;
            }
            const auto& d = w.data();
            out.write(reinterpret_cast<const char*>(d.data()), std::streamsize(d.size()));
        }
        fs::rename(tmp, path);
        fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write,
                        fs::perm_options::replace);
    } catch (const std::exception& e) {
        logWarn("channel store write failed: %s", e.what());
    }
}

void NetworkClient::loadChannelShares() {
    if (channelSharesPath_.empty()) return;
    std::ifstream in(channelSharesPath_);
    if (!in) return;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string id = line.substr(0, eq);
        std::string root = line.substr(eq + 1);
        if (id.empty() || root.empty()) continue;
        ChannelShare cs;
        cs.root = root;
        cs.index.scan(root);
        channelShares_[id] = std::move(cs);
    }
    std::lock_guard<std::mutex> lk(stateMu_);
    for (auto& [id, cs] : channelShares_) state_.channelShareRoots[id] = cs.root;
    logInfo("loaded %zu channel share(s)", channelShares_.size());
}

void NetworkClient::saveChannelShares() {
    if (channelSharesPath_.empty()) return;
    try {
        fs::path path(channelSharesPath_);
        if (path.has_parent_path()) fs::create_directories(path.parent_path());
        std::string tmp = channelSharesPath_ + ".tmp";
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out) return;
            for (auto& [id, cs] : channelShares_) out << id << "=" << cs.root << "\n";
        }
        fs::rename(tmp, path);
        fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write,
                        fs::perm_options::replace);
    } catch (const std::exception& e) {
        logWarn("channel share write failed: %s", e.what());
    }
}

void NetworkClient::ensureBuiltinChannel() {
    const ChannelManifest& manifest = builtinChannelManifest();
    std::string id = channelIdHex(manifest.id);
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        int existing = -1;
        for (size_t i = 0; i < state_.channels.size(); ++i) {
            if (channelIdHex(state_.channels[i].manifest.id) == id) {
                existing = int(i);
                break;
            }
        }
        if (existing < 0) {
            ChannelState state;
            state.manifest = manifest;
            state.roster.channelId = manifest.id;
            state.roster.members.push_back(identity_.pk);
            state.joined = false;
            state.pending = false;
            state.meshKey = deriveChannelKey(manifest.id);
            state.meshEpoch = 1;
            state.meshKeyValid = true;
            state_.channels.insert(state_.channels.begin(), std::move(state));
            changed = true;
        } else {
            ChannelState& ch = state_.channels[size_t(existing)];
            if (encodeChannelManifest(ch.manifest) != encodeChannelManifest(manifest)) {
                ch.manifest = manifest;
                changed = true;
            }
            if (!rosterHasMember(ch.roster, identity_.pk)) {
                ch.roster.members.push_back(identity_.pk);
                changed = true;
            }
            Key32 builtinKey = deriveChannelKey(ch.manifest.id);
            if (!ch.meshKeyValid ||
                std::memcmp(ch.meshKey.data(), builtinKey.data(), 32) != 0) {
                ch.meshKey = builtinKey;
                ch.meshEpoch = 1;
                ch.meshKeyValid = true;
                changed = true;
            }
            if (existing != 0) {
                ChannelState copy = std::move(ch);
                state_.channels.erase(state_.channels.begin() + existing);
                state_.channels.insert(state_.channels.begin(), std::move(copy));
                changed = true;
            }
        }
        bool inDirectory = false;
        for (auto& d : state_.directory) {
            if (channelIdHex(d.id) == id) {
                inDirectory = true;
                if (encodeChannelManifest(d) != encodeChannelManifest(manifest)) d = manifest;
                break;
            }
        }
        if (!inDirectory) {
            state_.directory.insert(state_.directory.begin(), manifest);
            changed = true;
        }
    }
    if (changed) saveChannelStore();
}

// ---------------------------------------------------------------------------
// Sending helpers
// ---------------------------------------------------------------------------

bool NetworkClient::publishChannelManifest(const ChannelManifest& manifest) {
    Conn* bc = bootstrapConn();
    if (!bc) return false;
    Writer w = message(Msg::ChannelPublish);
    w.bytes(encodeChannelManifest(manifest));
    sendPayload(*bc, w.take());
    return true;
}

void NetworkClient::doDirectoryRequest() {
    Conn* bc = bootstrapConn();
    if (!bc) return;
    Writer w = message(Msg::ChannelDirectoryRequest);
    sendPayload(*bc, w.take());
}

void NetworkClient::maybeRetryPendingPublicCreates(uint64_t now) {
    Conn* bc = bootstrapConn();
    if (!bc) return;
    for (auto& [id, pc] : pendingPublicCreates_) {
        if (now - pc.lastAttempt < 5000) continue;
        pc.lastAttempt = now;
        if (!publishChannelManifest(pc.manifest)) return;
    }
}

void NetworkClient::broadcastChannelJoinRequest(const Key32& channelId,
                                                const std::vector<uint8_t>& token) {
    std::vector<std::string> targets;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        std::string id = channelIdHex(channelId);
        auto* ch = findChannelLocked(id);
        if (ch && ch->manifest.isPrivate) {
            std::set<std::string> seen;
            std::string creator = channelIdHex(ch->manifest.creator);
            if (creator != selfIdHex() && seen.insert(creator).second) targets.push_back(creator);
            for (auto& admin : ch->manifest.admins) {
                std::string a = channelIdHex(admin);
                if (a != selfIdHex() && seen.insert(a).second) targets.push_back(a);
            }
        } else {
            std::set<std::string> seen;
            if (ch) {
                std::string creator = channelIdHex(ch->manifest.creator);
                if (creator != selfIdHex() && seen.insert(creator).second)
                    targets.push_back(creator);
                for (auto& admin : ch->manifest.admins) {
                    std::string a = channelIdHex(admin);
                    if (a != selfIdHex() && seen.insert(a).second) targets.push_back(a);
                }
            }
            for (auto& [pid, p] : state_.peers) {
                if (p.online || p.route != RouteKind::Offline) {
                    if (seen.insert(pid).second) targets.push_back(pid);
                }
            }
        }
    }
    Writer w = message(Msg::ChannelJoinRequest);
    writeKey32(w, channelId);
    writeKey32(w, identity_.pk);
    w.bytes(token);
    w.u64(nowMs());
    auto inner = w.take();
    for (auto& target : targets) sendToPeer(target, inner);
}

void NetworkClient::broadcastChannelPresence(const Key32& channelId) {
    std::vector<std::string> targets;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        std::string id = channelIdHex(channelId);
        auto* ch = findChannelLocked(id);
        if (ch && ch->manifest.isPrivate) {
            for (auto& key : ch->roster.members) {
                std::string pid = channelIdHex(key);
                if (pid != selfIdHex()) targets.push_back(pid);
            }
        } else {
            for (auto& [pid, p] : state_.peers) {
                if (p.online || p.route != RouteKind::Offline) targets.push_back(pid);
            }
        }
    }
    Writer w = message(Msg::ChannelPresence);
    writeKey32(w, channelId);
    writeKey32(w, identity_.pk);
    auto inner = w.take();
    for (auto& target : targets) sendToPeer(target, inner);
}

void NetworkClient::sendChannelMembers(const std::string& channelId,
                                       const std::string& peerId) {
    Writer w = message(Msg::ChannelMembers);
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto* ch = findChannelLocked(channelId);
        if (!ch) return;
        writeKey32(w, ch->manifest.id);
        std::vector<std::string> ids;
        for (auto& key : ch->roster.members) ids.push_back(channelIdHex(key));
        writeIdList(w, ids);
    }
    sendToPeer(peerId, w.take());
}

void NetworkClient::sendChannelPresence(const std::string& channelId,
                                        const std::string& peerId) {
    Writer w = message(Msg::ChannelPresence);
    Key32 id = channelKeyFromHex(channelId);
    writeKey32(w, id);
    writeKey32(w, identity_.pk);
    sendToPeer(peerId, w.take());
}

void NetworkClient::sendChannelRoster(const std::string& channelId,
                                      const std::string& peerId) {
    Writer w = message(Msg::ChannelRoster);
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto* ch = findChannelLocked(channelId);
        if (!ch || !ch->manifest.isPrivate) return;
        w.bytes(encodeChannelRoster(ch->roster));
    }
    sendToPeer(peerId, w.take());
}

void NetworkClient::broadcastChannelRoster(const std::string& channelId) {
    std::vector<std::string> targets;
    std::vector<uint8_t> rosterBytes;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto* ch = findChannelLocked(channelId);
        if (!ch || !ch->manifest.isPrivate) return;
        targets = channelMemberIdsLocked(*ch);
        rosterBytes = encodeChannelRoster(ch->roster);
    }
    Writer w = message(Msg::ChannelRoster);
    w.bytes(rosterBytes);
    auto inner = w.take();
    for (auto& target : targets) sendToPeer(target, inner);
}

void NetworkClient::sendChannelSync(const std::string& peerId) {
    Key32 peerKey = channelKeyFromHex(peerId);
    std::vector<std::vector<uint8_t>> messages;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        for (auto& ch : state_.channels) {
            std::string id = channelIdHex(ch.manifest.id);
            if (!ch.joined) {
                if (ch.pending && ch.manifest.isPrivate) {
                    bool isAdmin = isChannelAdmin(ch.manifest, peerKey);
                    if (isAdmin && !ch.joinToken.empty()) {
                        Writer w = message(Msg::ChannelJoinRequest);
                        writeKey32(w, ch.manifest.id);
                        writeKey32(w, identity_.pk);
                        w.bytes(ch.joinToken);
                        w.u64(nowMs());
                        messages.push_back(w.take());
                    }
                }
                continue;
            }
            if (ch.manifest.isPrivate) {
                if (!isChannelAdmin(ch.manifest, identity_.pk)) continue;
                if (!rosterHasMember(ch.roster, peerKey)) continue;
                Writer w = message(Msg::ChannelRoster);
                w.bytes(encodeChannelRoster(ch.roster));
                messages.push_back(w.take());
            } else {
                Writer w = message(Msg::ChannelMembers);
                writeKey32(w, ch.manifest.id);
                std::vector<std::string> ids;
                for (auto& key : ch.roster.members) ids.push_back(channelIdHex(key));
                writeIdList(w, ids);
                messages.push_back(w.take());

                Writer presence = message(Msg::ChannelPresence);
                writeKey32(presence, ch.manifest.id);
                writeKey32(presence, identity_.pk);
                messages.push_back(presence.take());
            }
        }
    }
    for (auto& msg : messages) sendToPeer(peerId, msg);
}

void NetworkClient::retryPendingChannelJoins(uint64_t now) {
    std::vector<std::pair<Key32, std::vector<uint8_t>>> pending;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        for (auto& ch : state_.channels) {
            if (!ch.pending || ch.joined || ch.joinToken.empty()) continue;
            std::string id = channelIdHex(ch.manifest.id);
            uint64_t& next = channelJoinRetryAt_[id];
            if (now < next) continue;
            next = now + 10000;
            pending.push_back({ch.manifest.id, ch.joinToken});
        }
    }
    for (auto& [id, token] : pending) broadcastChannelJoinRequest(id, token);
}

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------

void NetworkClient::sendChannelKey(const std::string& peerId,
                                   const std::string& channelIdHex) {
    Key32 id{};
    uint64_t epoch = 0;
    Key32 key{}, signer{};
    std::vector<uint8_t> sig;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto* ch = findChannelLocked(channelIdHex);
        if (!ch || !ch->joined || !ch->meshKeyValid) return;
        if (!rosterHasMember(ch->roster, channelKeyFromHex(peerId))) return;
        id = ch->manifest.id;
        epoch = ch->meshEpoch;
        key = ch->meshKey;
        signer = ch->meshKeySigner;
        sig = ch->meshKeySignature;
    }
    Writer w = message(Msg::ChannelKey);
    writeKey32(w, id);
    w.u64(epoch);
    writeKey32(w, key);
    writeKey32(w, signer);
    w.bytes(sig);
    sendToPeer(peerId, w.take());
}

void NetworkClient::requestChannelKey(const std::string& peerId,
                                      const std::string& channelIdHex) {
    Writer w = message(Msg::ChannelKeyReq);
    writeKey32(w, channelKeyFromHex(channelIdHex));
    sendToPeer(peerId, w.take());
}

void NetworkClient::syncChannelKeys(const std::string& peerId) {
    std::vector<std::string> sendIds;
    std::vector<std::string> requestIds;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        Key32 peer = channelKeyFromHex(peerId);
        for (auto& ch : state_.channels) {
            if (!ch.joined) continue;
            if (!rosterHasMember(ch.roster, peer)) continue;
            std::string id = channelIdHex(ch.manifest.id);
            if (ch.meshKeyValid) sendIds.push_back(id);
            // Always request so an offline member catches up after an epoch
            // rotation even if it still has a valid older key.
            requestIds.push_back(id);
        }
    }
    for (auto& id : sendIds) sendChannelKey(peerId, id);
    for (auto& id : requestIds) requestChannelKey(peerId, id);
}

void NetworkClient::handleChannelKeyReq(Channel& ch, Reader& r) {
    Key32 cid = readKey32(r);
    if (!r.ok()) return;
    std::string id = channelIdHex(cid);
    Key32 key{}, signer{};
    uint64_t epoch = 0;
    std::vector<uint8_t> sig;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto* channel = findChannelLocked(id);
        if (!channel || !channel->joined || !channel->meshKeyValid) return;
        if (!rosterHasMember(channel->roster, channelKeyFromHex(ch.peerId))) return;
        key = channel->meshKey;
        signer = channel->meshKeySigner;
        epoch = channel->meshEpoch;
        sig = channel->meshKeySignature;
    }
    Writer w = message(Msg::ChannelKey);
    writeKey32(w, cid);
    w.u64(epoch);
    writeKey32(w, key);
    writeKey32(w, signer);
    w.bytes(sig);
    sendOnChannel(ch, w.take());
}

void NetworkClient::handleChannelKey(Channel& ch, Reader& r) {
    Key32 cid = readKey32(r);
    uint64_t epoch = r.u64();
    Key32 key = readKey32(r);
    Key32 signer = readKey32(r);
    auto sig = r.bytes();
    if (!r.ok() || sig.size() != crypto_sign_BYTES) return;
    std::string id = channelIdHex(cid);
    bool builtin = isBuiltinChannel(cid);
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto* channel = findChannelLocked(id);
        if (!channel || !channel->joined) return;
        if (!rosterHasMember(channel->roster, channelKeyFromHex(ch.peerId))) return;
        if (builtin) {
            Key32 expected = deriveChannelKey(cid);
            if (std::memcmp(key.data(), expected.data(), 32) != 0) return;
        } else if (!isChannelAdmin(channel->manifest, signer) ||
                   !Identity::verify(signer, channelKeySigningBytes(cid, epoch, key), sig)) {
            return;
        }
        if (!builtin && epoch < channel->meshEpoch) return;
        if (!channel->meshKeyValid || channel->meshEpoch != epoch ||
            std::memcmp(channel->meshKey.data(), key.data(), 32) != 0) {
            channel->meshKey = key;
            channel->meshEpoch = epoch;
            channel->meshKeyValid = true;
            channel->meshKeySigner = signer;
            channel->meshKeySignature = sig;
            changed = true;
        }
    }
    if (changed) saveChannelStore();
}

void NetworkClient::doCreateChannel(const std::string& name, const std::string& topic,
                                    bool isPrivate) {
    std::string norm = normalizeChannelName(name);
    if (!validChannelName(norm)) {
        pushToast("Invalid channel name");
        return;
    }
    if (!isPrivate && norm == normalizeChannelName(builtinChannelName())) {
        pushToast("That name is reserved for the built-in RoseWire channel");
        return;
    }
    ChannelManifest manifest;
    manifest.version = 1;
    manifest.id = randomChannelId();
    manifest.name = norm;
    manifest.topic = trimTo(topic, 256);
    manifest.isPrivate = isPrivate;
    manifest.creator = identity_.pk;
    manifest.admins.push_back(identity_.pk);
    manifest.createdAt = nowMs();
    if (!signChannelManifest(manifest, identity_)) {
        pushToast("Could not sign channel manifest");
        return;
    }
    std::string idHex = channelIdHex(manifest.id);

    if (isPrivate) {
        ChannelRoster roster;
        roster.version = 1;
        roster.channelId = manifest.id;
        roster.members.push_back(identity_.pk);
        if (!signChannelRoster(roster, identity_, manifest)) {
            pushToast("Could not sign channel roster");
            return;
        }
        ChannelState ch;
        ch.manifest = manifest;
        ch.roster = roster;
        ch.joined = true;
        installRandomChannelKey(ch, identity_);
        {
            std::lock_guard<std::mutex> lk(stateMu_);
            state_.channels.push_back(std::move(ch));
        }
        saveChannelStore();
        pushToast("Private channel #" + norm + " created");
    } else {
        PendingPublicCreate pc;
        pc.manifest = manifest;
        pendingPublicCreates_[idHex] = pc;
        saveChannelStore();
        if (!publishChannelManifest(manifest))
            pushToast("Channel queued; will publish when the bootstrap is online");
        else
            pushToast("Publishing #" + norm + "...");
    }
}

void NetworkClient::doJoinPublic(const std::string& channelId) {
    ChannelManifest manifest;
    bool found = false;
    bool already = false;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        for (auto& m : state_.directory) {
            if (channelIdHex(m.id) == channelId) {
                manifest = m;
                found = true;
                break;
            }
        }
        auto* existing = findChannelLocked(channelId);
        if (existing && existing->joined) already = true;
    }
    if (!found && isBuiltinChannel(channelKeyFromHex(channelId))) {
        manifest = builtinChannelManifest();
        found = true;
    }
    if (!found) {
        pushToast("Public channel not found in the directory");
        return;
    }
    if (already) {
        pushToast("Already in that channel");
        return;
    }
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto* ch = findChannelLocked(channelId);
        if (!ch) {
            ChannelState state;
            state.manifest = manifest;
            state.roster.channelId = manifest.id;
            state.roster.members.push_back(identity_.pk);
            state.joined = true;
            state_.channels.push_back(std::move(state));
        } else {
            ch->manifest = manifest;
            ch->joined = true;
            ch->pending = false;
            ch->joinToken.clear();
            if (!rosterHasMember(ch->roster, identity_.pk))
                ch->roster.members.push_back(identity_.pk);
        }
    }
    saveChannelStore();
    broadcastChannelJoinRequest(manifest.id, {});
    broadcastChannelPresence(manifest.id);
    pushToast("Joined #" + manifest.name);
}

void NetworkClient::doLeaveChannel(const std::string& channelId) {
    Key32 id = channelKeyFromHex(channelId);
    bool builtin = isBuiltinChannel(id);
    std::vector<std::string> members;
    std::string name;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto* ch = findChannelLocked(channelId);
        if (!ch) return;
        name = ch->manifest.name;
        members = channelMemberIdsLocked(*ch);
        if (builtin) {
            ch->joined = false;
            ch->pending = false;
            ch->meshActive = false;
            ch->meshPaused = false;
            ch->messages.clear();
        } else {
            auto it = std::find_if(state_.channels.begin(), state_.channels.end(),
                                   [&](const ChannelState& c) {
                                       return channelIdHex(c.manifest.id) == channelId;
                                   });
            if (it != state_.channels.end()) state_.channels.erase(it);
        }
    }
    activeMeshRooms_.erase(std::remove(activeMeshRooms_.begin(), activeMeshRooms_.end(), channelId),
                           activeMeshRooms_.end());
    stopHostedRoom(channelId, "", false);
    saveChannelStore();
    Writer w = message(Msg::ChannelLeave);
    writeKey32(w, id);
    auto inner = w.take();
    for (auto& m : members) sendToPeer(m, inner);
    pushToast("Left #" + name);
}

void NetworkClient::doSendChannelChat(const std::string& channelId, const std::string& text,
                                      const std::string& fileFolder, const std::string& fileName,
                                      const std::string& fileOwnerId,
                                      const std::string& fileOwnerName) {
    if (text.empty() && fileName.empty()) return;
    Key32 id = channelKeyFromHex(channelId);
    ChatMessage m;
    m.id = randomHex(8);
    m.channelId = channelId;
    m.senderId = selfIdHex();
    m.senderName = cfg_.nickname;
    m.text = text.substr(0, 4096);
    m.fileFolder = fileFolder.substr(0, 256);
    m.fileName = fileName.substr(0, 256);
    m.fileOwnerId = fileOwnerId.empty() ? selfIdHex() : fileOwnerId;
    m.fileOwnerName = fileOwnerName.empty() ? cfg_.nickname : fileOwnerName;
    m.ts = nowMs();
    m.color = peerColorLocal(m.senderId);
    seenChat_.insert(m.id);

    std::vector<std::string> members;
    bool joined = false;
    bool paused = false;
    bool hosted = false;
    Key32 hostedKey{};
    uint64_t hostedEpoch = 0;
    std::string hostedSalt;
    Key32 channelKey = deriveChannelKey(id);
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto* ch = findChannelLocked(channelId);
        if (ch && ch->joined) {
            joined = true;
            paused = ch->meshPaused;
            if (ch->meshKeyValid) channelKey = ch->meshKey;
            hosted = ch->hostedActive && ch->hostedKeyValid;
            if (hosted) {
                hostedKey = ch->hostedKey;
                hostedEpoch = ch->hostedEpoch;
                hostedSalt = ch->hostedSalt;
            }
            members = channelMemberIdsLocked(*ch);
            if (!paused) {
                ch->messages.push_back(m);
                if (ch->messages.size() > 1000)
                    ch->messages.erase(ch->messages.begin(),
                                       ch->messages.begin() + (ch->messages.size() - 1000));
            }
        }
    }
    if (!joined) {
        pushToast("Join the channel before sending");
        return;
    }
    if (paused) {
        pushToast("Channel is paused; activate it before sending");
        return;
    }

    Writer w = message(Msg::ChannelChat);
    writeKey32(w, id);
    w.str(m.id);
    w.u64(m.ts);
    writeKey32(w, identity_.pk);
    w.str(m.senderName);
    w.str(m.text);
    w.str(m.fileFolder);
    w.str(m.fileName);
    writeKey32(w, channelKeyFromHex(m.fileOwnerId));
    w.str(m.fileOwnerName);
    auto inner = w.take();

    auto hit = hostedRooms_.find(channelId);
    if (hosted) {
        if (hit != hostedRooms_.end() && hit->second && hit->second->ready()) {
            auto sealed = sealChannelPayload(hostedKey, inner);
            if (sealed.empty()) return;
            if (hit->second->sendChat(m.id, m.ts, sealed, hostedEpoch, hostedSalt)) return;
        }
        pushToast("Hosted room is unavailable; message not sent");
        return;
    }

    auto mit = meshRooms_.find(channelId);
    if (mit != meshRooms_.end() && mit->second->active) {
        auto sealed = sealChannelPayload(channelKey, inner);
        if (sealed.empty()) return;
        MeshMessage meshMsg = mit->second->room.createMessage(identity_, sealed);
        auto encoded = encodeMeshMessage(meshMsg);
        Writer mw = message(Msg::MeshChat);
        mw.bytes(encoded);
        auto out = mw.take();
        auto targets = mit->second->room.forwardTargets(meshMsg, identity_.pk);
        if (!targets.empty()) {
            for (auto& target : targets)
                sendToPeer(hexEncode(target.data(), target.size()), out);
            return;
        }
    }

    for (auto& member : members) sendToPeer(member, inner);
}

void NetworkClient::doInviteMember(const std::string& channelId, const std::string& peerId) {
    if (peerId.empty() || peerId == selfIdHex()) return;
    Key32 peerKey = channelKeyFromHex(peerId);
    std::vector<uint8_t> manifestBytes;
    std::vector<uint8_t> rosterBytes;
    std::vector<std::string> existingMembers;
    std::string error;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto* ch = findChannelLocked(channelId);
        if (!ch || !ch->manifest.isPrivate || !isChannelAdminLocked(*ch)) {
            error = "Only admins can invite to a private channel";
        } else if (rosterHasMember(ch->roster, peerKey)) {
            error = "That peer is already a member";
        } else {
            ChannelRoster updated = ch->roster;
            updated.members.push_back(peerKey);
            updated.version++;
            updated.channelId = ch->manifest.id;
            if (!signChannelRoster(updated, identity_, ch->manifest)) {
                error = "Could not sign the updated roster";
            } else {
                ch->roster = updated;
                manifestBytes = encodeChannelManifest(ch->manifest);
                rosterBytes = encodeChannelRoster(ch->roster);
                existingMembers = channelMemberIdsLocked(*ch);
            }
        }
    }
    if (!error.empty()) {
        pushToast(error);
        return;
    }
    saveChannelStore();

    Writer inv = message(Msg::ChannelInvite);
    inv.bytes(manifestBytes);
    inv.bytes(rosterBytes);
    sendToPeer(peerId, inv.take());

    Writer ros = message(Msg::ChannelRoster);
    ros.bytes(rosterBytes);
    auto rosInner = ros.take();
    for (auto& member : existingMembers) sendToPeer(member, rosInner);
    sendChannelKey(peerId, channelId);
    pushToast("Invited peer to the channel");
}

void NetworkClient::doRemoveMember(const std::string& channelId, const std::string& peerId) {
    Key32 peerKey = channelKeyFromHex(peerId);
    std::vector<std::string> remaining;
    std::string name;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto* ch = findChannelLocked(channelId);
        if (!ch || !ch->manifest.isPrivate || !isChannelAdminLocked(*ch)) return;
        ChannelRoster updated = ch->roster;
        auto it = std::find_if(updated.members.begin(), updated.members.end(),
                               [&](const Key32& k) { return keyEqual(k, peerKey); });
        if (it == updated.members.end()) return;
        name = ch->manifest.name;
        updated.members.erase(it);
        updated.version++;
        if (!signChannelRoster(updated, identity_, ch->manifest)) return;
        ch->roster = updated;
        rotateChannelKeyMaterial(*ch, identity_);
        remaining = channelMemberIdsLocked(*ch);
        auto& reqs = state_.joinRequests;
        reqs.erase(std::remove_if(reqs.begin(), reqs.end(),
                                  [&](const ChannelJoinRequestInfo& r) {
                                      return r.channelId == channelId && r.requesterId == peerId;
                                  }),
                   reqs.end());
    }
    saveChannelStore();
    broadcastChannelRoster(channelId);
    Writer w = message(Msg::ChannelRemoved);
    writeKey32(w, channelKeyFromHex(channelId));
    sendToPeer(peerId, w.take());
    for (auto& member : remaining) sendChannelKey(member, channelId);
    pushToast("Removed member from #" + name);
}

void NetworkClient::doRotateChannelKey(const std::string& channelId) {
    std::vector<std::string> remaining;
    std::string name;
    bool allowed = false;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto* ch = findChannelLocked(channelId);
        if (!ch || !ch->joined || !ch->manifest.isPrivate || !isChannelAdminLocked(*ch)) return;
        rotateChannelKeyMaterial(*ch, identity_);
        remaining = channelMemberIdsLocked(*ch);
        name = ch->manifest.name;
        allowed = true;
    }
    if (!allowed) {
        pushToast("Only a private-channel admin can rotate the key");
        return;
    }
    saveChannelStore();
    for (auto& member : remaining) sendChannelKey(member, channelId);
    pushToast("Rotated channel key for #" + name);
}

void NetworkClient::doGenerateInvite(const std::string& channelId) {
    std::vector<uint8_t> manifestBytes;
    std::vector<uint8_t> rosterBytes;
    std::vector<uint8_t> token = randomBytes(16);
    bool allowed = false;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto* ch = findChannelLocked(channelId);
        if (ch && ch->manifest.isPrivate && isChannelAdminLocked(*ch)) {
            allowed = true;
            manifestBytes = encodeChannelManifest(ch->manifest);
            rosterBytes = encodeChannelRoster(ch->roster);
            auto hash = hashBlob(token.data(), token.size());
            PendingInviteToken rec;
            rec.channelId = channelId;
            std::memcpy(rec.tokenHash.data(), hash.data(), 32);
            rec.expires = nowMs() + 24ull * 3600 * 1000;
            pendingInviteTokens_.erase(
                std::remove_if(pendingInviteTokens_.begin(), pendingInviteTokens_.end(),
                               [](const PendingInviteToken& t) { return t.expires < nowMs(); }),
                pendingInviteTokens_.end());
            pendingInviteTokens_.push_back(rec);
            state_.lastInviteChannel = channelId;
        }
    }
    if (!allowed) {
        pushToast("Only admins can create invites");
        return;
    }
    saveChannelStore();

    Writer payload;
    payload.u16(1);
    payload.bytes(manifestBytes);
    payload.bytes(rosterBytes);
    payload.bytes(token);
    payload.raw(identity_.pk.data(), identity_.pk.size());
    std::string code = std::string(kInvitePrefix) + b64Encode(payload.take());
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        state_.lastInviteCode = code;
    }
    pushToast("Invite code ready");
}

void NetworkClient::doImportInvite(const std::string& code) {
    if (code.rfind(kInvitePrefix, 0) != 0) {
        pushToast("Invalid invite code");
        return;
    }
    auto raw = b64Decode(code.substr(std::strlen(kInvitePrefix)));
    if (raw.empty()) {
        pushToast("Invalid invite code");
        return;
    }
    Reader r(raw);
    uint16_t version = r.u16();
    auto manifestBytes = r.bytes();
    auto rosterBytes = r.bytes();
    auto token = r.bytes();
    const uint8_t* adminp = r.takePtr(32);
    if (!r.ok() || version != 1 || !adminp) {
        pushToast("Invalid invite code");
        return;
    }
    Key32 adminKey{};
    std::memcpy(adminKey.data(), adminp, 32);
    auto manifest = decodeChannelManifest(manifestBytes);
    auto roster = decodeChannelRoster(rosterBytes);
    if (!manifest || !manifest->isPrivate || !verifyChannelManifest(*manifest) || !roster ||
        !verifyChannelRoster(*roster, *manifest) || !keyEqual(roster->signer, adminKey)) {
        pushToast("Invalid invite code");
        return;
    }
    std::string id = channelIdHex(manifest->id);
    bool joined = rosterHasMember(*roster, identity_.pk);
    bool already = false;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto* ch = findChannelLocked(id);
        if (ch && ch->joined) {
            already = true;
        } else if (!ch) {
            ChannelState state;
            state.manifest = *manifest;
            state.roster = *roster;
            state.roster.channelId = manifest->id;
            state.joined = joined;
            state.pending = !joined;
            state.joinToken = token;
            state_.channels.push_back(std::move(state));
        } else {
            ch->manifest = *manifest;
            ch->roster = *roster;
            ch->joined = joined;
            ch->pending = !joined;
            ch->joinToken = token;
        }
    }
    if (already) {
        pushToast("Already a member of that channel");
        return;
    }
    saveChannelStore();
    if (joined) {
        broadcastChannelPresence(manifest->id);
        pushToast("Joined private channel #" + manifest->name);
    } else {
        broadcastChannelJoinRequest(manifest->id, token);
        pushToast("Join request sent; waiting for an admin to approve");
    }
}

void NetworkClient::doApproveJoin(const std::string& channelId,
                                  const std::string& requesterId) {
    Key32 requester = channelKeyFromHex(requesterId);
    std::vector<uint8_t> manifestBytes;
    std::vector<uint8_t> rosterBytes;
    std::vector<std::string> remaining;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto* ch = findChannelLocked(channelId);
        if (!ch || !ch->manifest.isPrivate || !isChannelAdminLocked(*ch)) return;
        auto rit = std::find_if(state_.joinRequests.begin(), state_.joinRequests.end(),
                                [&](const ChannelJoinRequestInfo& r) {
                                    return r.channelId == channelId &&
                                           r.requesterId == requesterId;
                                });
        if (rit == state_.joinRequests.end()) return;
        auto tokenHash = rit->tokenHash;
        ChannelRoster updated = ch->roster;
        if (!rosterHasMember(updated, requester)) {
            updated.members.push_back(requester);
            updated.version++;
        }
        if (!signChannelRoster(updated, identity_, ch->manifest)) return;
        state_.joinRequests.erase(rit);
        ch->roster = updated;
        manifestBytes = encodeChannelManifest(ch->manifest);
        rosterBytes = encodeChannelRoster(ch->roster);
        remaining = channelMemberIdsLocked(*ch);
        pendingInviteTokens_.erase(
            std::remove_if(pendingInviteTokens_.begin(), pendingInviteTokens_.end(),
                           [&](const PendingInviteToken& t) {
                               return t.channelId == channelId && !tokenHash.empty() &&
                                      std::memcmp(t.tokenHash.data(), tokenHash.data(), 32) == 0;
                           }),
            pendingInviteTokens_.end());
    }
    saveChannelStore();

    Writer inv = message(Msg::ChannelInvite);
    inv.bytes(manifestBytes);
    inv.bytes(rosterBytes);
    sendToPeer(requesterId, inv.take());

    Writer ros = message(Msg::ChannelRoster);
    ros.bytes(rosterBytes);
    auto rosInner = ros.take();
    for (auto& member : remaining) sendToPeer(member, rosInner);
    sendChannelKey(requesterId, channelId);
    pushToast("Join request approved");
}

void NetworkClient::doRejectJoin(const std::string& channelId,
                                 const std::string& requesterId) {
    std::vector<uint8_t> tokenHash;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto* ch = findChannelLocked(channelId);
        if (!ch || !ch->manifest.isPrivate || !isChannelAdminLocked(*ch)) return;
        auto rit = std::find_if(state_.joinRequests.begin(), state_.joinRequests.end(),
                                [&](const ChannelJoinRequestInfo& r) {
                                    return r.channelId == channelId &&
                                           r.requesterId == requesterId;
                                });
        if (rit == state_.joinRequests.end()) return;
        tokenHash = rit->tokenHash;
        state_.joinRequests.erase(rit);
        pendingInviteTokens_.erase(
            std::remove_if(pendingInviteTokens_.begin(), pendingInviteTokens_.end(),
                           [&](const PendingInviteToken& t) {
                               return t.channelId == channelId && !tokenHash.empty() &&
                                      std::memcmp(t.tokenHash.data(), tokenHash.data(), 32) == 0;
                           }),
            pendingInviteTokens_.end());
    }
    saveChannelStore();
    Writer w = message(Msg::ChannelJoinReject);
    writeKey32(w, channelKeyFromHex(channelId));
    w.str("request rejected");
    sendToPeer(requesterId, w.take());
    pushToast("Join request rejected");
}

// ---------------------------------------------------------------------------
// Bootstrap responses
// ---------------------------------------------------------------------------

void NetworkClient::handleChannelPublishOk(Reader& r) {
    auto bytes = r.bytes();
    if (!r.ok()) return;
    auto manifest = decodeChannelManifest(bytes);
    if (!manifest || !verifyChannelManifest(*manifest) || manifest->isPrivate) return;
    std::string id = channelIdHex(manifest->id);
    auto pit = pendingPublicCreates_.find(id);
    if (pit == pendingPublicCreates_.end()) return;
    pendingPublicCreates_.erase(pit);
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto* ch = findChannelLocked(id);
        if (!ch) {
            ChannelState state;
            state.manifest = *manifest;
            state.roster.channelId = manifest->id;
            state.roster.members.push_back(identity_.pk);
            state.joined = true;
            installRandomChannelKey(state, identity_);
            state_.channels.push_back(std::move(state));
        } else {
            ch->manifest = *manifest;
            ch->joined = true;
            if (!rosterHasMember(ch->roster, identity_.pk))
                ch->roster.members.push_back(identity_.pk);
            if (!ch->meshKeyValid) installRandomChannelKey(*ch, identity_);
        }
        bool inDir = false;
        for (auto& m : state_.directory) {
            if (channelIdHex(m.id) == id) {
                if (manifest->version >= m.version) m = *manifest;
                inDir = true;
                break;
            }
        }
        if (!inDir) state_.directory.push_back(*manifest);
        std::sort(state_.directory.begin(), state_.directory.end(),
                  [](const ChannelManifest& a, const ChannelManifest& b) {
                      return normalizeChannelName(a.name) < normalizeChannelName(b.name);
                  });
    }
    saveChannelStore();
    pushToast("Public channel #" + manifest->name + " published");
}

void NetworkClient::handleChannelPublishFail(Reader& r) {
    Key32 id = readKey32(r);
    std::string reason = r.str();
    if (!r.ok()) return;
    std::string idHex = channelIdHex(id);
    if (idHex == channelIdHex(Key32{})) {
        pendingPublicCreates_.clear();
    } else {
        pendingPublicCreates_.erase(idHex);
    }
    saveChannelStore();
    pushToast("Channel publish failed: " + reason);
}

void NetworkClient::handleChannelDirectory(Reader& r) {
    uint16_t count = r.u16();
    std::vector<ChannelManifest> incoming;
    for (uint16_t i = 0; i < count && r.ok(); ++i) {
        auto bytes = r.bytes();
        auto m = decodeChannelManifest(bytes);
        if (!m || m->isPrivate || !verifyChannelManifest(*m) || !validChannelName(m->name))
            continue;
        if (isBuiltinChannel(m->id)) *m = builtinChannelManifest();
        incoming.push_back(*m);
    }
    std::lock_guard<std::mutex> lk(stateMu_);
    for (auto& m : incoming) {
        std::string id = channelIdHex(m.id);
        bool found = false;
        for (auto& d : state_.directory) {
            if (channelIdHex(d.id) == id) {
                if (m.version >= d.version) d = m;
                found = true;
                break;
            }
        }
        if (!found && state_.directory.size() < 2000) state_.directory.push_back(m);
    }
    std::sort(state_.directory.begin(), state_.directory.end(),
              [](const ChannelManifest& a, const ChannelManifest& b) {
                  return normalizeChannelName(a.name) < normalizeChannelName(b.name);
              });
}

// ---------------------------------------------------------------------------
// Peer channel messages
// ---------------------------------------------------------------------------

void NetworkClient::handleChannelAnnounce(Channel& /*conn*/, Reader& r) {
    auto bytes = r.bytes();
    if (!r.ok()) return;
    auto m = decodeChannelManifest(bytes);
    if (!m || m->isPrivate || !verifyChannelManifest(*m)) return;
    if (isBuiltinChannel(m->id)) *m = builtinChannelManifest();
    std::lock_guard<std::mutex> lk(stateMu_);
    std::string id = channelIdHex(m->id);
    for (auto& d : state_.directory) {
        if (channelIdHex(d.id) == id) {
            if (m->version >= d.version) d = *m;
            return;
        }
    }
    if (state_.directory.size() < 2000) state_.directory.push_back(*m);
}

void NetworkClient::handleChannelPresence(Channel& conn, Reader& r) {
    Key32 id = readKey32(r);
    Key32 member = readKey32(r);
    if (!r.ok()) return;
    (void)member;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto* ch = findChannelLocked(channelIdHex(id));
        if (!ch || !ch->joined || ch->manifest.isPrivate) return;
        Key32 peer = channelKeyFromHex(conn.peerId);
        if (!rosterHasMember(ch->roster, peer)) {
            ch->roster.members.push_back(peer);
            changed = true;
        }
    }
    if (changed) {
        saveChannelStore();
        sendChannelFileSummaries(conn.peerId);
        syncChannelKeys(conn.peerId);
    }
}

void NetworkClient::handleChannelMembers(Channel& conn, Reader& r) {
    Key32 id = readKey32(r);
    auto keys = readIdList(r);
    if (!r.ok()) return;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto* ch = findChannelLocked(channelIdHex(id));
        if (!ch || !ch->joined || ch->manifest.isPrivate) return;
        for (auto& key : keys) {
            if (!rosterHasMember(ch->roster, key)) {
                ch->roster.members.push_back(key);
                changed = true;
            }
        }
        // A peer sending a public-channel member list is announcing that it is
        // in the channel too. Public membership is cooperative, and without
        // this a stale local roster can hide the peer's shared files forever.
        Key32 senderKey = channelKeyFromHex(conn.peerId);
        if (!rosterHasMember(ch->roster, senderKey)) {
            ch->roster.members.push_back(senderKey);
            changed = true;
        }
    }
    if (changed) {
        saveChannelStore();
        sendChannelFileSummaries(conn.peerId);
        syncChannelKeys(conn.peerId);
    }
}

void NetworkClient::handleChannelRoster(Channel& conn, Reader& r) {
    auto bytes = r.bytes();
    if (!r.ok()) return;
    auto roster = decodeChannelRoster(bytes);
    if (!roster) return;
    bool changed = false;
    bool removed = false;
    std::string name;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto* ch = findChannelLocked(channelIdHex(roster->channelId));
        if (!ch || !ch->manifest.isPrivate) return;
        if (!verifyChannelRoster(*roster, ch->manifest)) return;
        if (roster->version <= ch->roster.version) return;
        ch->roster = *roster;
        ch->roster.channelId = ch->manifest.id;
        ch->pending = false;
        ch->joinToken.clear();
        if (!rosterHasMember(ch->roster, identity_.pk)) {
            ch->joined = false;
            removed = true;
        } else {
            ch->joined = true;
        }
        name = ch->manifest.name;
        changed = true;
    }
    if (changed) {
        saveChannelStore();
        if (!removed) {
            sendChannelFileSummaries(conn.peerId);
            syncChannelKeys(conn.peerId);
        }
    }
    if (removed) pushToast("Removed from #" + name);
}

void NetworkClient::handleChannelInvite(Channel& /*conn*/, Reader& r) {
    auto manifestBytes = r.bytes();
    auto rosterBytes = r.bytes();
    if (!r.ok()) return;
    auto manifest = decodeChannelManifest(manifestBytes);
    auto roster = decodeChannelRoster(rosterBytes);
    if (!manifest || !manifest->isPrivate || !verifyChannelManifest(*manifest) || !roster ||
        !verifyChannelRoster(*roster, *manifest))
        return;
    std::string id = channelIdHex(manifest->id);
    bool joined = rosterHasMember(*roster, identity_.pk);
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto* ch = findChannelLocked(id);
        if (!ch) {
            ChannelState state;
            state.manifest = *manifest;
            state.roster = *roster;
            state.roster.channelId = manifest->id;
            state.joined = joined;
            state.pending = !joined;
            state_.channels.push_back(std::move(state));
        } else {
            ch->manifest = *manifest;
            if (roster->version >= ch->roster.version) {
                ch->roster = *roster;
                ch->roster.channelId = manifest->id;
                ch->joined = joined;
                ch->pending = !joined;
                ch->joinToken.clear();
            } else if (!ch->joined) {
                ch->joined = false;
                ch->pending = true;
            }
        }
    }
    saveChannelStore();
    if (joined) {
        broadcastChannelPresence(manifest->id);
        pushToast("Joined private channel #" + manifest->name);
    }
}

void NetworkClient::handleChannelJoinRequest(Channel& conn, Reader& r) {
    Key32 id = readKey32(r);
    Key32 requester = readKey32(r);
    auto token = r.bytes();
    uint64_t ts = r.u64();
    (void)ts;
    if (!r.ok()) return;
    std::string idHex = channelIdHex(id);
    std::string requesterId = channelIdHex(requester);
    if (requesterId == selfIdHex() || requesterId != conn.peerId) return;

    std::vector<uint8_t> response;
    std::string responsePeer;
    bool changed = false;
    bool queued = false;
    std::string name;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto* ch = findChannelLocked(idHex);
        if (!ch || !ch->joined) return;
        name = ch->manifest.name;
        if (!ch->manifest.isPrivate) {
            if (!rosterHasMember(ch->roster, requester)) {
                ch->roster.members.push_back(requester);
                changed = true;
            }
            Writer w = message(Msg::ChannelMembers);
            writeKey32(w, ch->manifest.id);
            std::vector<std::string> ids;
            for (auto& key : ch->roster.members) ids.push_back(channelIdHex(key));
            writeIdList(w, ids);
            response = w.take();
            responsePeer = requesterId;
        } else if (isChannelAdminLocked(*ch)) {
            if (rosterHasMember(ch->roster, requester)) {
                Writer w = message(Msg::ChannelInvite);
                w.bytes(encodeChannelManifest(ch->manifest));
                w.bytes(encodeChannelRoster(ch->roster));
                response = w.take();
                responsePeer = requesterId;
            } else if (!token.empty()) {
                auto hash = hashBlob(token.data(), token.size());
                bool tokenOk = false;
                for (auto& t : pendingInviteTokens_) {
                    if (t.channelId == idHex && t.expires >= nowMs() &&
                        std::memcmp(t.tokenHash.data(), hash.data(), 32) == 0) {
                        tokenOk = true;
                        break;
                    }
                }
                if (tokenOk) {
                    bool exists = false;
                    for (auto& req : state_.joinRequests) {
                        if (req.channelId == idHex && req.requesterId == requesterId) {
                            exists = true;
                            break;
                        }
                    }
                    if (!exists) {
                        ChannelJoinRequestInfo info;
                        info.channelId = idHex;
                        info.requesterId = requesterId;
                        info.tokenHash = hash;
                        info.receivedMs = nowMs();
                        state_.joinRequests.push_back(std::move(info));
                        queued = true;
                    }
                }
            }
        }
    }
    if (changed) saveChannelStore();
    if (!response.empty()) sendToPeer(responsePeer, response);
    if (queued) pushToast("Join request for #" + name + " is awaiting approval");
    (void)conn;
}

void NetworkClient::handleChannelJoinReject(Channel& /*conn*/, Reader& r) {
    Key32 id = readKey32(r);
    std::string reason = r.str();
    if (!r.ok()) return;
    if (isBuiltinChannel(id)) return;
    std::string idHex = channelIdHex(id);
    bool removed = false;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        for (auto it = state_.channels.begin(); it != state_.channels.end(); ++it) {
            if (channelIdHex(it->manifest.id) == idHex) {
                state_.channels.erase(it);
                removed = true;
                break;
            }
        }
    }
    if (removed) saveChannelStore();
    pushToast("Join request rejected: " + reason);
}

void NetworkClient::handleDirectChat(Channel& conn, Reader& r) {
    std::string id = r.str();
    uint64_t ts = r.u64();
    std::string text = r.str();
    if (!r.ok() || id.empty() || text.empty() || text.size() > 8192) return;
    std::lock_guard<std::mutex> lk(stateMu_);
    auto& list = state_.directMessages[conn.peerId];
    for (auto& m : list)
        if (m.id == id && m.senderId == conn.peerId) return;
    DirectMessage m;
    m.id = id;
    m.peerId = conn.peerId;
    m.senderId = conn.peerId;
    m.senderName = conn.nickname;
    m.text = text;
    m.ts = ts ? ts : nowMs();
    m.outgoing = false;
    list.push_back(std::move(m));
    if (list.size() > 1000) list.erase(list.begin(), list.begin() + (list.size() - 1000));
    state_.directUnread[conn.peerId]++;
    state_.directNotifySeq++;
    state_.lastDirectPeer = conn.peerId;
}

void NetworkClient::handleChannelChat(Channel& conn, Reader& r) {
    Key32 id = readKey32(r);
    if (!r.ok()) return;
    deliverChannelChatBody(id, conn.peerId, r);
}

void NetworkClient::deliverChannelChatBody(const Key32& id, const std::string& senderId,
                                           Reader& r) {
    std::string msgId = r.str();
    uint64_t ts = r.u64();
    Key32 sender = readKey32(r);
    std::string name = r.str();
    std::string text = r.str();
    std::string ff = r.str();
    std::string fn = r.str();
    Key32 owner = readKey32(r);
    std::string ownerName = r.str();
    if (!r.ok() || msgId.empty() || text.size() > 8192) return;
    if (channelIdHex(sender) != senderId) return;
    if (seenChat_.count(msgId)) return;
    seenChat_.insert(msgId);
    if (seenChat_.size() > 10000) seenChat_.clear();

    std::string idHex = channelIdHex(id);
    ChatMessage m;
    m.id = msgId;
    m.channelId = idHex;
    m.senderId = senderId;
    m.senderName = name.substr(0, 40);
    m.text = text;
    m.fileFolder = ff.substr(0, 256);
    m.fileName = fn.substr(0, 256);
    bool ownerZero = true;
    for (uint8_t b : owner) if (b) { ownerZero = false; break; }
    m.fileOwnerId = fn.empty() || ownerZero ? senderId : channelIdHex(owner);
    m.fileOwnerName = ownerName.empty() ? m.senderName : ownerName.substr(0, 40);
    m.ts = ts ? ts : nowMs();
    m.color = peerColorLocal(senderId);

    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto* ch = findChannelLocked(idHex);
        if (!ch || !ch->joined) return;
        Key32 senderKey = channelKeyFromHex(senderId);
        if (ch->manifest.isPrivate) {
            if (!rosterHasMember(ch->roster, senderKey)) return;
        } else if (!rosterHasMember(ch->roster, senderKey)) {
            ch->roster.members.push_back(senderKey);
            changed = true;
        }
        ch->messages.push_back(m);
        if (ch->messages.size() > 1000)
            ch->messages.erase(ch->messages.begin(),
                               ch->messages.begin() + (ch->messages.size() - 1000));
        ch->unread++;
        auto pit = state_.peers.find(senderId);
        if (pit != state_.peers.end()) {
            if (!m.senderName.empty()) pit->second.nickname = m.senderName;
            pit->second.online = true;
        }
    }
    if (changed) saveChannelStore();
}

void NetworkClient::handleMeshChat(Channel& ch, Reader& r) {
    auto bytes = r.bytes();
    if (!r.ok()) return;
    auto decoded = decodeMeshMessage(bytes);
    if (!decoded) return;
    std::string id = channelIdHex(decoded->channelId);
    auto mit = meshRooms_.find(id);
    if (mit == meshRooms_.end() || !mit->second->active) return;
    Key32 from = channelKeyFromHex(ch.peerId);
    auto result = mit->second->room.receive(*decoded, from);
    if (!result.deliver) return;

    Key32 channelKey = deriveChannelKey(decoded->channelId);
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto* channel = findChannelLocked(id);
        if (channel && channel->meshKeyValid) channelKey = channel->meshKey;
    }
    auto plain = openChannelPayload(channelKey, decoded->ciphertext);
    if (!plain) return;
    Reader body(*plain);
    uint16_t type = body.u16();
    if (type != uint16_t(Msg::ChannelChat)) return;
    Key32 cid = readKey32(body);
    if (!body.ok() || std::memcmp(cid.data(), decoded->channelId.data(), 32) != 0) return;
    deliverChannelChatBody(cid, hexEncode(decoded->sender.data(), decoded->sender.size()), body);

    if (result.forward.ttl == 0) return;
    auto enc = encodeMeshMessage(result.forward);
    Writer w = message(Msg::MeshChat);
    w.bytes(enc);
    auto out = w.take();
    for (auto& n : mit->second->room.forwardTargets(result.forward, from))
        sendToPeer(hexEncode(n.data(), n.size()), out);
}

void NetworkClient::handleChannelLeave(Channel& conn, Reader& r) {
    Key32 id = readKey32(r);
    if (!r.ok()) return;
    std::string idHex = channelIdHex(id);
    Key32 peer = channelKeyFromHex(conn.peerId);
    bool changed = false;
    bool broadcast = false;
    std::vector<std::string> remaining;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto* ch = findChannelLocked(idHex);
        if (!ch || !ch->joined) return;
        if (!ch->manifest.isPrivate) {
            auto it = std::find_if(ch->roster.members.begin(), ch->roster.members.end(),
                                   [&](const Key32& k) { return keyEqual(k, peer); });
            if (it != ch->roster.members.end()) {
                ch->roster.members.erase(it);
                changed = true;
            }
        } else if (isChannelAdminLocked(*ch)) {
            ChannelRoster updated = ch->roster;
            auto it = std::find_if(updated.members.begin(), updated.members.end(),
                                   [&](const Key32& k) { return keyEqual(k, peer); });
            if (it != updated.members.end()) {
                updated.members.erase(it);
                updated.version++;
                if (signChannelRoster(updated, identity_, ch->manifest)) {
                    ch->roster = updated;
                    rotateChannelKeyMaterial(*ch, identity_);
                    remaining = channelMemberIdsLocked(*ch);
                    changed = true;
                    broadcast = true;
                }
            }
        }
    }
    if (changed) saveChannelStore();
    if (broadcast) {
        broadcastChannelRoster(idHex);
        for (auto& member : remaining) sendChannelKey(member, idHex);
    }
}

void NetworkClient::handleChannelRemoved(Channel& /*conn*/, Reader& r) {
    Key32 id = readKey32(r);
    if (!r.ok()) return;
    if (isBuiltinChannel(id)) return;
    std::string idHex = channelIdHex(id);
    std::string name;
    bool removed = false;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        for (auto it = state_.channels.begin(); it != state_.channels.end(); ++it) {
            if (channelIdHex(it->manifest.id) == idHex) {
                name = it->manifest.name;
                state_.channels.erase(it);
                removed = true;
                break;
            }
        }
    }
    if (removed) saveChannelStore();
    if (removed) pushToast("Removed from #" + name);
}

} // namespace rw
