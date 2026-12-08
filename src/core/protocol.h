#pragma once
#include "core/archive.h"
#include "core/crypto.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace rw {

constexpr uint16_t kProtocolVersion = 2;
constexpr uint32_t kMaxFrame = 32u * 1024u * 1024u;
constexpr size_t kChunkSize = 32u * 1024u;

enum class Msg : uint16_t {
    Register = 1,
    RegisterOk = 2,
    PeerList = 3,
    Ping = 4,
    Pong = 5,
    Bye = 6,
    Error = 7,
    RegisterChallenge = 8,
    RegisterAuth = 9,

    RelayOpen = 20,
    RelayOpenOk = 21,
    RelayOpenFail = 22,
    RelayIncoming = 23,
    RelayData = 24,
    RelayClose = 25,

    Hello = 40,
    HelloAck = 41,

    Chat = 50,
    FileIndex = 51,
    FileIndexReq = 52,
    FileRequest = 53,
    FileBegin = 54,
    FileChunk = 55,
    FileEnd = 56,
    FileError = 57,
    Presence = 58,
    FileIndexBegin = 59,
    FileIndexEnd = 60,
    Secure = 61,
    PingSec = 62,
    PongSec = 63,

    // WebRTC signalling forwarded by the bootstrap (plaintext control).
    RtcSignal = 70,

    // Channel directory (bootstrap) and channel control/chat (peer-to-peer).
    ChannelPublish = 80,
    ChannelPublishOk = 81,
    ChannelPublishFail = 82,
    ChannelDirectoryRequest = 83,
    ChannelDirectory = 84,
    ChannelAnnounce = 85,
    ChannelPresence = 86,
    ChannelMembers = 87,
    ChannelRoster = 88,
    ChannelInvite = 89,
    ChannelJoinRequest = 90,
    ChannelJoinReject = 91,
    ChannelChat = 92,
    ChannelLeave = 93,
    ChannelRemoved = 94,

    // Channel-scoped file indexes and requests.
    ChannelFileIndexBegin = 100,
    ChannelFileIndex = 101,
    ChannelFileIndexEnd = 102,
    ChannelFileRequest = 103,
    ChannelFileSummary = 104,
    ChannelFileIndexReq = 105,
    ChannelFileSearchReq = 106,
    ChannelFileSearchRes = 107,

    // Direct peer-to-peer messages, carried over a secure pairwise link.
    DirectChat = 110,

    // Gossip mesh chat and bootstrap-assisted presence.
    MeshChat = 120,
    MeshPresence = 130,
    MeshPeersReq = 131,
    MeshPeers = 132,
    ChannelKeyReq = 133,
    ChannelKey = 134,
    MeshSearchReq = 140,
    MeshSearchForward = 141,
    MeshSearchRes = 142,
    MeshSearchResult = 143,
    MeshDigest = 150,
    MeshWant = 151,

    // Bootstrap notice that an account/device is no longer authorized.
    AccountBan = 160,
};

struct PeerInfo {
    std::string id;     // hex of Ed25519 public key
    std::string nickname;
    std::string host;   // observed public address
    uint16_t port = 0;  // advertised listening port
    bool relayCapable = false;
    bool online = false;
    uint64_t lastSeen = 0;
};

struct FileEntry {
    Key32 id{};
    std::string folder;
    std::string name;
    uint64_t size = 0;

    std::string relPath() const { return folder.empty() ? name : folder + "/" + name; }
};

std::vector<uint8_t> makeFrame(const std::vector<uint8_t>& payload);
Writer message(Msg type); // returns a Writer pre-loaded with the type

// Append one PeerInfo to a peer-list body and read it back.
void writePeer(Writer& w, const PeerInfo& p);
bool readPeer(Reader& r, PeerInfo& p);

void writeFileEntry(Writer& w, const FileEntry& f);
bool readFileEntry(Reader& r, FileEntry& f);

Key32 readKey32(Reader& r); // zero key on malformed input
void writeKey32(Writer& w, const Key32& k);

// Incremental length-prefixed frame decoder for a stream socket.
class FrameParser {
public:
    void append(const uint8_t* data, size_t n) { buf_.insert(buf_.end(), data, data + n); }
    // Returns one complete frame payload, or nullopt if more bytes are needed.
    // If the declared length is invalid the parser enters an error state.
    std::optional<std::vector<uint8_t>> next();
    bool error() const { return error_; }
    size_t buffered() const { return buf_.size() - offset_; }
    std::vector<uint8_t> peek(size_t n) const {
        n = std::min(n, buf_.size() - offset_);
        return std::vector<uint8_t>(buf_.begin() + offset_, buf_.begin() + offset_ + n);
    }

private:
    void maybeCompact();
    std::vector<uint8_t> buf_;
    size_t offset_ = 0;
    bool error_ = false;
};

} // namespace rw
