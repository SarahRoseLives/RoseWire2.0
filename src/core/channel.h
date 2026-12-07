#pragma once
#include "core/archive.h"
#include "core/crypto.h"

#include <optional>
#include <string>
#include <vector>

namespace rw {

// A channel is identified by a random key-sized id. The manifest is signed by
// its creator (who is always an admin). Private-channel manifests are never
// published; they travel inside pairwise-encrypted invites.
struct ChannelManifest {
    uint16_t version = 1;
    Key32 id{};
    std::string name;
    std::string topic;
    bool isPrivate = false;
    Key32 creator{};
    std::vector<Key32> admins;
    uint64_t createdAt = 0;
    std::vector<uint8_t> signature;
};

// Signed member list for private channels. For public channels the same
// structure carries the best-effort, self-declared member set (signature/signer
// unused).
struct ChannelRoster {
    uint64_t version = 0;
    Key32 channelId{};
    std::vector<Key32> members;
    Key32 signer{};
    std::vector<uint8_t> signature;
};

Key32 randomChannelId();
std::string channelIdHex(const Key32& id);
std::string channelKeyHex(const Key32& key);
Key32 channelKeyFromHex(const std::string& hex);

std::string normalizeChannelName(const std::string& name);
bool validChannelName(const std::string& name);
bool isChannelAdmin(const ChannelManifest& manifest, const Key32& key);

std::vector<uint8_t> encodeChannelManifestBody(const ChannelManifest& manifest);
std::vector<uint8_t> encodeChannelManifest(const ChannelManifest& manifest);
std::optional<ChannelManifest> decodeChannelManifest(const std::vector<uint8_t>& data);
bool signChannelManifest(ChannelManifest& manifest, const Identity& signer);
bool verifyChannelManifest(const ChannelManifest& manifest);

std::vector<uint8_t> encodeChannelRosterBody(const ChannelRoster& roster);
std::vector<uint8_t> encodeChannelRoster(const ChannelRoster& roster);
std::optional<ChannelRoster> decodeChannelRoster(const std::vector<uint8_t>& data);
bool signChannelRoster(ChannelRoster& roster, const Identity& signer,
                       const ChannelManifest& manifest);
bool verifyChannelRoster(const ChannelRoster& roster, const ChannelManifest& manifest);
bool rosterHasMember(const ChannelRoster& roster, const Key32& key);

bool channelNameMatches(const ChannelManifest& manifest, const std::string& normalizedName);

// The built-in public lobby. Deterministic across all RoseWire instances; the
// signing identity is intentionally public because this channel is an open,
// unmoderated commons. Bootstrap and clients treat its manifest as immutable.
const ChannelManifest& builtinChannelManifest();
bool isBuiltinChannel(const Key32& id);
std::string builtinChannelName();

} // namespace rw
