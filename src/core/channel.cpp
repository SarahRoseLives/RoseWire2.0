#include "core/channel.h"
#include "core/util.h"

#include <algorithm>
#include <cctype>
#include <cstring>

namespace rw {
namespace {

const char* kManifestDomain = "RoseWire-channel-manifest-v1";
const char* kRosterDomain = "RoseWire-channel-roster-v1";

std::vector<uint8_t> signingBytes(const char* domain, const std::vector<uint8_t>& body) {
    std::vector<uint8_t> out(domain, domain + std::strlen(domain));
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

} // namespace

Key32 randomChannelId() {
    auto bytes = randomBytes(32);
    Key32 id{};
    std::memcpy(id.data(), bytes.data(), id.size());
    return id;
}

std::string channelIdHex(const Key32& id) { return hexEncode(id.data(), id.size()); }
std::string channelKeyHex(const Key32& key) { return hexEncode(key.data(), key.size()); }

Key32 channelKeyFromHex(const std::string& hex) {
    Key32 key{};
    auto bytes = hexDecode(hex);
    std::memcpy(key.data(), bytes.data(), std::min<size_t>(bytes.size(), key.size()));
    return key;
}

std::string normalizeChannelName(const std::string& name) {
    std::string s = name;
    // Strip a leading hash if the user typed one.
    size_t first = 0;
    while (first < s.size() && std::isspace(static_cast<unsigned char>(s[first]))) ++first;
    if (first < s.size() && s[first] == '#') {
        s.erase(first, 1);
    }
    std::string out;
    out.reserve(s.size());
    bool pendingSpace = false;
    for (char c : s) {
        unsigned char u = static_cast<unsigned char>(c);
        if (std::isspace(u)) {
            if (!out.empty()) pendingSpace = true;
            continue;
        }
        if (pendingSpace) {
            out.push_back(' ');
            pendingSpace = false;
        }
        out.push_back(char(std::tolower(u)));
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

bool validChannelName(const std::string& name) {
    std::string n = normalizeChannelName(name);
    if (n.empty() || n.size() > 48) return false;
    for (unsigned char c : n) {
        if (std::isalnum(c) || c == ' ' || c == '-' || c == '_' || c == '.') continue;
        return false;
    }
    return true;
}

bool isChannelAdmin(const ChannelManifest& manifest, const Key32& key) {
    if (std::memcmp(manifest.creator.data(), key.data(), key.size()) == 0) return true;
    for (auto& a : manifest.admins) {
        if (std::memcmp(a.data(), key.data(), key.size()) == 0) return true;
    }
    return false;
}

std::vector<uint8_t> encodeChannelManifestBody(const ChannelManifest& m) {
    Writer w;
    w.u16(m.version);
    w.raw(m.id.data(), m.id.size());
    w.str(m.name);
    w.str(m.topic);
    w.b(m.isPrivate);
    w.raw(m.creator.data(), m.creator.size());
    w.u16(uint16_t(std::min<size_t>(m.admins.size(), 65535)));
    for (size_t i = 0; i < m.admins.size() && i < 65535; ++i)
        w.raw(m.admins[i].data(), m.admins[i].size());
    w.u64(m.createdAt);
    return w.take();
}

std::vector<uint8_t> encodeChannelManifest(const ChannelManifest& m) {
    Writer w;
    w.bytes(encodeChannelManifestBody(m));
    w.bytes(m.signature);
    return w.take();
}

std::optional<ChannelManifest> decodeChannelManifest(const std::vector<uint8_t>& data) {
    Reader r(data);
    auto body = r.bytes();
    auto sig = r.bytes();
    if (!r.ok() || body.empty()) return std::nullopt;
    Reader br(body);
    ChannelManifest m;
    m.version = br.u16();
    const uint8_t* id = br.takePtr(32);
    if (!id) return std::nullopt;
    std::memcpy(m.id.data(), id, 32);
    m.name = br.str();
    m.topic = br.str();
    m.isPrivate = br.b();
    const uint8_t* creator = br.takePtr(32);
    if (!creator) return std::nullopt;
    std::memcpy(m.creator.data(), creator, 32);
    uint16_t adminCount = br.u16();
    for (uint16_t i = 0; i < adminCount && br.ok(); ++i) {
        const uint8_t* p = br.takePtr(32);
        if (!p) return std::nullopt;
        Key32 a{};
        std::memcpy(a.data(), p, 32);
        m.admins.push_back(a);
    }
    m.createdAt = br.u64();
    if (!br.ok()) return std::nullopt;
    m.signature = sig;
    return m;
}

bool signChannelManifest(ChannelManifest& manifest, const Identity& signer) {
    auto body = encodeChannelManifestBody(manifest);
    auto msg = signingBytes(kManifestDomain, body);
    manifest.signature = signer.sign(msg);
    return manifest.signature.size() == 64;
}

bool verifyChannelManifest(const ChannelManifest& manifest) {
    if (manifest.signature.size() != 64) return false;
    auto body = encodeChannelManifestBody(manifest);
    auto msg = signingBytes(kManifestDomain, body);
    return Identity::verify(manifest.creator, msg, manifest.signature);
}

std::vector<uint8_t> encodeChannelRosterBody(const ChannelRoster& r) {
    Writer w;
    w.u64(r.version);
    w.raw(r.channelId.data(), r.channelId.size());
    w.u16(uint16_t(std::min<size_t>(r.members.size(), 65535)));
    for (size_t i = 0; i < r.members.size() && i < 65535; ++i)
        w.raw(r.members[i].data(), r.members[i].size());
    w.raw(r.signer.data(), r.signer.size());
    return w.take();
}

std::vector<uint8_t> encodeChannelRoster(const ChannelRoster& r) {
    Writer w;
    w.bytes(encodeChannelRosterBody(r));
    w.bytes(r.signature);
    return w.take();
}

std::optional<ChannelRoster> decodeChannelRoster(const std::vector<uint8_t>& data) {
    Reader r(data);
    auto body = r.bytes();
    auto sig = r.bytes();
    if (!r.ok() || body.empty()) return std::nullopt;
    Reader br(body);
    ChannelRoster roster;
    roster.version = br.u64();
    const uint8_t* id = br.takePtr(32);
    if (!id) return std::nullopt;
    std::memcpy(roster.channelId.data(), id, 32);
    uint16_t count = br.u16();
    for (uint16_t i = 0; i < count && br.ok(); ++i) {
        const uint8_t* p = br.takePtr(32);
        if (!p) return std::nullopt;
        Key32 m{};
        std::memcpy(m.data(), p, 32);
        roster.members.push_back(m);
    }
    const uint8_t* signer = br.takePtr(32);
    if (!signer) return std::nullopt;
    std::memcpy(roster.signer.data(), signer, 32);
    if (!br.ok()) return std::nullopt;
    roster.signature = sig;
    return roster;
}

bool signChannelRoster(ChannelRoster& roster, const Identity& signer,
                       const ChannelManifest& manifest) {
    if (!isChannelAdmin(manifest, signer.pk)) return false;
    roster.signer = signer.pk;
    auto body = encodeChannelRosterBody(roster);
    auto msg = signingBytes(kRosterDomain, body);
    roster.signature = signer.sign(msg);
    return roster.signature.size() == 64;
}

bool verifyChannelRoster(const ChannelRoster& roster, const ChannelManifest& manifest) {
    if (std::memcmp(roster.channelId.data(), manifest.id.data(), 32) != 0) return false;
    if (!isChannelAdmin(manifest, roster.signer)) return false;
    if (roster.signature.size() != 64) return false;
    auto body = encodeChannelRosterBody(roster);
    auto msg = signingBytes(kRosterDomain, body);
    return Identity::verify(roster.signer, msg, roster.signature);
}

bool rosterHasMember(const ChannelRoster& roster, const Key32& key) {
    for (auto& m : roster.members)
        if (std::memcmp(m.data(), key.data(), key.size()) == 0) return true;
    return false;
}

bool channelNameMatches(const ChannelManifest& manifest, const std::string& normalizedName) {
    return normalizeChannelName(manifest.name) == normalizedName;
}

namespace {
ChannelManifest makeBuiltinManifest() {
    // Public, deterministic built-in identity. This is not a secret; it only
    // signs the immutable RoseWire lobby manifest.
    std::string seedText = "RoseWire-builtin-channel-identity-v1";
    auto seedBytes = hashBlob(seedText.data(), seedText.size());
    Identity identity = Identity::fromSeed(seedBytes.data());
    identity.nickname = "RoseWire";

    std::string idText = "RoseWire-builtin-channel-id-v1";
    auto idBytes = hashBlob(idText.data(), idText.size());
    ChannelManifest manifest;
    manifest.version = 1;
    std::memcpy(manifest.id.data(), idBytes.data(), manifest.id.size());
    manifest.name = "RoseWire";
    manifest.topic = "The public RoseWire commons. End-to-end encrypted and pinned by the network.";
    manifest.isPrivate = false;
    manifest.creator = identity.pk;
    manifest.admins.push_back(identity.pk);
    manifest.createdAt = 1700000000000ull;
    signChannelManifest(manifest, identity);
    return manifest;
}
} // namespace

const ChannelManifest& builtinChannelManifest() {
    static const ChannelManifest manifest = makeBuiltinManifest();
    return manifest;
}

bool isBuiltinChannel(const Key32& id) {
    return std::memcmp(id.data(), builtinChannelManifest().id.data(), 32) == 0;
}

std::string builtinChannelName() { return builtinChannelManifest().name; }

} // namespace rw
