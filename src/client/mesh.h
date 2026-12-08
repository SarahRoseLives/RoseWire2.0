#pragma once
#include "core/archive.h"
#include "core/crypto.h"

#include <cstdint>
#include <deque>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace rw {

struct MeshConfig {
    uint8_t ttl = 4;
    uint8_t fanout = 4;
    size_t seenLimit = 10000;
};

struct MeshMessage {
    Key32 channelId{};
    Key32 messageId{};
    Key32 sender{};
    uint64_t senderSeq = 0;
    uint64_t timestamp = 0;
    uint8_t ttl = 0;
    std::vector<uint8_t> ciphertext;
    std::vector<uint8_t> signature;
};

std::vector<uint8_t> encodeMeshMessage(const MeshMessage& msg);
std::optional<MeshMessage> decodeMeshMessage(const std::vector<uint8_t>& data);
bool signMeshMessage(MeshMessage& msg, const Identity& signer);
bool verifyMeshMessage(const MeshMessage& msg);

struct MeshReceiveResult {
    bool accepted = false;
    bool deliver = false;
    MeshMessage forward;
};

class MeshRoom {
public:
    MeshRoom(Key32 channelId, Key32 localId, MeshConfig cfg = {});

    const Key32& channelId() const { return channelId_; }
    const Key32& localId() const { return localId_; }

    void setNeighbors(const std::vector<Key32>& neighbors);
    void addNeighbor(const Key32& neighbor);
    void removeNeighbor(const Key32& neighbor);
    const std::set<Key32>& neighbors() const { return neighbors_; }

    // Pick up to `count` distinct peers from candidates, excluding self.
    std::vector<Key32> selectNeighbors(const std::vector<Key32>& candidates,
                                       size_t count) const;

    MeshMessage createMessage(const Identity& sender,
                              const std::vector<uint8_t>& ciphertext);

    // Validate, deduplicate, and decide whether to deliver/forward.
    MeshReceiveResult receive(const MeshMessage& msg, const Key32& from);

    // Neighbors to forward an accepted message to (excluding the sender).
    std::vector<Key32> forwardTargets(const MeshMessage& msg, const Key32& from) const;

    bool hasSeen(const Key32& messageId) const;
    std::vector<Key32> recentIds(size_t max) const;
    std::vector<Key32> missingIds(const std::vector<Key32>& ids) const;
    const MeshMessage* findRecent(const Key32& messageId) const;

private:
    void remember(const Key32& messageId);
    void rememberMessage(const MeshMessage& msg);

    Key32 channelId_{};
    Key32 localId_{};
    MeshConfig cfg_;
    std::set<Key32> neighbors_;
    std::unordered_set<std::string> seen_;
    std::deque<std::string> seenOrder_;
    std::unordered_map<std::string, MeshMessage> recent_;
    std::deque<std::string> recentOrder_;
    uint64_t senderSeq_ = 0;
};

} // namespace rw
