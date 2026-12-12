#pragma once
#include "core/fileshare.h"
#include "core/crypto.h"
#include "core/channel.h"
#include "core/protocol.h"
#include "client/mesh.h"

#include <sodium.h>

#include <atomic>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace rtc {
class PeerConnection;
class DataChannel;
} // namespace rtc

struct ssl_ctx_st;
struct ssl_st;

namespace rw {

class HostedRoomClient;

struct ClientConfig {
    std::string bootstrapHost = "rosewire.network";
    uint16_t bootstrapPort = 9447;
    uint16_t bootstrapFallbackPort = 0;
    std::string shareDir;
    std::string downloadDir;
    std::string configDir;
    std::string accountId;         // v2 account binding (empty for legacy/headless)
    std::string accountDeviceId;
    std::string accountDeviceCert;
    std::string accountSigningKey; // control-service Ed25519 public key, hex
    std::string hostedRoomUrl = "wss://rosewire.network/v2/rooms";
    std::string nickname = "anonymous";
    uint16_t listenPort = 0;
    bool forceRelay = false;
    bool bootstrapTls = false;
    std::string bootstrapTlsCa;
    bool webrtcOnly = false;  // disable TCP direct links (useful for NAT tests)
    bool enableWebrtc = true; // false for TCP-only load tests
    std::string stunServer = "stun:stun.l.google.com:19302";
    std::string turnServer = "turn:turn.rosewire.network:3478";
    std::string turnUser;
    std::string turnPass;
    bool turnOnly = false; // force ICE relay (TURN) for NAT testing
    uint16_t rtcPortBegin = 0; // 0 = libdatachannel default
    uint16_t rtcPortEnd = 0;
    std::vector<std::string> noDirectNames; // disable direct links to these handles
    uint16_t meshEnter = 32;   // auto-switch to gossip above this many online peers
    uint16_t meshLeave = 24;   // switch back to pairwise below this many
    uint8_t meshDegree = 12;   // P2P neighbors in a mesh channel
    uint8_t meshFanout = 6;    // forwarding fanout
    uint8_t meshTtl = 8;       // mesh hop limit
    size_t maxPeerConnections = 32; // 0 = unlimited; auto-discovery picks this many
};

enum class RouteKind { Offline, Connecting, Direct, PeerRelay, BootstrapRelay };

const char* routeLabel(RouteKind k);

struct NetPeer {
    std::string id;
    std::string accountId;
    std::string nickname;
    std::string host;
    uint16_t port = 0;
    bool online = false;
    bool listed = false;
    bool relayCapable = true;
    bool noDirect = false;
    bool webrtc = false;
    RouteKind route = RouteKind::Offline;
    int pingMs = 0;
    std::vector<FileEntry> files;
    bool haveIndex = false;
    struct ChannelFiles {
        std::vector<FileEntry> files;
        std::vector<FileEntry> pendingFiles;
        bool haveIndex = false;
        bool indexing = false;
        bool haveSummary = false;
        bool stale = false;
        uint32_t count = 0;
        uint64_t bytes = 0;
        uint64_t version = 0;
        uint64_t indexVersion = 0;
        uint64_t indexingVersion = 0;
    };
    std::unordered_map<std::string, ChannelFiles> channelFiles;
    uint64_t lastSeen = 0;
    std::string color;
    std::string note;
    std::string signaling;
};

struct DirectMessage {
    std::string id;
    std::string peerId;
    std::string senderId;
    std::string senderName;
    std::string text;
    uint64_t ts = 0;
    bool outgoing = false;
};

struct ChatMessage {
    std::string id;
    std::string channelId;
    std::string senderId;
    std::string senderName;
    std::string text;
    std::string fileFolder;
    std::string fileName;
    std::string fileOwnerId;
    std::string fileOwnerName;
    std::string color;
    uint64_t ts = 0;
    bool system = false;
};

struct ChannelFileHit {
    std::string peerId;
    FileEntry file;
};

struct ChannelState {
    ChannelManifest manifest;
    ChannelRoster roster;       // private: signed; public: best-effort members
    bool joined = false;
    bool pending = false;       // private invite awaiting admin approval
    std::vector<uint8_t> joinToken; // code-based pending join token
    uint32_t unread = 0;
    uint64_t lastRead = 0;
    std::vector<ChatMessage> messages;
    bool meshActive = false;
    bool meshPaused = false;
    bool hostedActive = false;
    bool hostedConnecting = false;
    int hostedOnline = 0;
    uint64_t hostedSequence = 0;
    uint64_t hostedEpoch = 0;
    std::string hostedSalt;
    Key32 hostedKey{};
    bool hostedKeyValid = false;
    std::string hostedError;
    Key32 meshKey{};
    uint64_t meshEpoch = 0;
    bool meshKeyValid = false;
    Key32 meshKeySigner{};
    std::vector<uint8_t> meshKeySignature;
    std::vector<ChannelFileHit> fileSearchResults;
    std::string fileSearchQuery;
    uint64_t fileSearchId = 0;
    uint64_t fileSearchStarted = 0;
};

struct ChannelJoinRequestInfo {
    std::string channelId;
    std::string requesterId;
    std::vector<uint8_t> tokenHash;
    uint64_t receivedMs = 0;
};

struct NetTransfer {
    uint64_t id = 0;
    uint64_t wireId = 0;
    std::string fileName;
    std::string folder;
    std::string peerId;
    std::string peerName;
    std::string path;
    std::string channelId;
    Key32 fileId{};
    uint64_t size = 0;
    uint64_t received = 0;
    int sourceCount = 0;
    int sourceDone = 0;
    double speed = 0;
    bool outgoing = false;
    bool active = false;
    bool completed = false;
    bool failed = false;
    std::string error;
    std::string route;
    uint64_t startedMs = 0;
    uint64_t lastUpdateMs = 0;
    uint64_t lastBytes = 0;
};

struct NetState {
    std::string localId;
    std::string nickname;
    std::string shareDir;
    std::string downloadDir;
    std::string configDir;
    std::string bootstrapHost;
    uint16_t bootstrapPort = 0;
    std::string listenEndpoint;
    uint16_t listenPort = 0;
    bool bootstrapOnline = false;
    bool forceRelay = false;
    uint64_t startedMs = 0;
    size_t sharedCount = 0;
    uint64_t sharedBytes = 0;
    std::map<std::string, NetPeer> peers;
    std::vector<ChannelState> channels;
    std::vector<ChannelManifest> directory;
    std::vector<ChannelJoinRequestInfo> joinRequests;
    std::map<std::string, std::string> channelShareRoots;
    std::map<std::string, std::vector<FileEntry>> channelShareFiles;
    std::map<std::string, std::vector<DirectMessage>> directMessages;
    std::map<std::string, uint32_t> directUnread;
    uint64_t directNotifySeq = 0;
    std::string lastDirectPeer;
    std::map<std::string, size_t> meshPeerCounts;
    std::string lastInviteCode;
    std::string lastInviteChannel;
    std::vector<NetTransfer> transfers;
    size_t queuedDownloads = 0;
    std::deque<std::string> toasts;
    std::string lastError;
    int directCount = 0;
    int peerRelayCount = 0;
    int bootstrapRelayCount = 0;
};

class NetworkClient {
public:
    NetworkClient();
    ~NetworkClient();

    bool start(const ClientConfig& cfg, const Identity& identity, std::string& err);
    void stop();

    std::mutex& mutex() { return stateMu_; }
    const NetState& state() const { return state_; }
    NetState& state() { return state_; }

    // Channel operations
    void createChannel(const std::string& name, const std::string& topic, bool isPrivate);
    void joinPublicChannel(const std::string& channelIdHex);
    void leaveChannel(const std::string& channelIdHex);
    void activateChannel(const std::string& channelIdHex);
    void sendDirectMessage(const std::string& peerIdHex, const std::string& text);
    void sendChannelChat(const std::string& channelIdHex, const std::string& text,
                         const std::string& fileFolder = {}, const std::string& fileName = {},
                         const std::string& fileOwnerId = {},
                         const std::string& fileOwnerName = {});
    void inviteToChannel(const std::string& channelIdHex, const std::string& peerIdHex);
    void removeChannelMember(const std::string& channelIdHex, const std::string& peerIdHex);
    void rotateChannelKey(const std::string& channelIdHex);
    void generateInviteCode(const std::string& channelIdHex);
    void importInviteCode(const std::string& code);
    void approveJoin(const std::string& channelIdHex, const std::string& requesterIdHex);
    void rejectJoin(const std::string& channelIdHex, const std::string& requesterIdHex);
    void requestChannelDirectory();

    void requestFile(const std::string& peerId, const std::string& fileIdHex);
    void requestChannelFile(const std::string& peerId, const std::string& channelIdHex,
                            const std::string& fileIdHex);
    void requestChannelFolder(const std::string& peerId, const std::string& channelIdHex,
                              const std::string& folder);
    void resumeTransfer(uint64_t transferId);
    void resumeFailedDownloads();
    void requestChannelFiles(const std::string& channelIdHex);
    void searchChannelFiles(const std::string& channelIdHex, const std::string& query);
    void requestMeshPeers(const std::string& channelIdHex);
    void setChannelShare(const std::string& channelIdHex, const std::string& root);
    void rescanChannelShare(const std::string& channelIdHex);
    void setNickname(const std::string& nickname);
    void rescan();
    void setForceRelay(bool enabled);
    void reconnectBootstrap();
    void clearCompletedTransfers();
    void dismissPeer(const std::string& peerId);

    bool running() const { return running_.load(); }
    uint64_t bootstrapLastRecvMs() const {
        return lastBootstrapRecvMs_.load(std::memory_order_relaxed);
    }

private:
    // ---- transport structures -------------------------------------------
    struct Conn {
        int fd = -1;
        enum Kind { Bootstrap, DirectIn, DirectOut, PendingBootstrap, PendingDirect } kind = PendingDirect;
        FrameParser parser;
        std::vector<uint8_t> out;
        bool closing = false;
        ssl_st* tls = nullptr;
        uint64_t lastRecv = 0;
        uint64_t connectStart = 0;
        std::string host;
        uint16_t port = 0;
        std::string expectedPeer;
        uint64_t channelId = 0;
        bool registered = false;
        int attempts = 0;
        ~Conn();
    };

    struct Channel {
        uint64_t id = 0;
        bool direct = true;
        int carrierFd = -1;
        uint64_t circuit = 0;
        bool viaBootstrap = false;
        bool initiator = false;
        bool secure = false;
        bool haveLocal = false;
        bool isRoute = false;
        bool closing = false;
        bool webrtc = false;
        std::shared_ptr<SecureSession> sec;
        std::vector<uint8_t> localHello;
        std::string peerId;         // known once authenticated
        std::string accountId;
        std::string expectedPeer;   // for relay targets
        std::string nickname;
        int rank = 0;
        uint64_t created = 0;
        std::deque<std::vector<uint8_t>> pending;
    };

    struct Route {
        uint64_t channelId = 0;
        int rank = 0;
        bool ready = false;
    };

    struct PendingOpen {
        std::string targetId;
        bool viaBootstrap = false;
        int carrierFd = -1;
        uint64_t cid = 0;
        uint64_t created = 0;
    };

    struct Upload {
        std::string peerId;
        uint64_t channelId = 0;
        uint64_t wireId = 0;
        uint64_t uiId = 0;
        std::string path;
        uint64_t size = 0;
        uint64_t offset = 0;
        uint64_t end = 0;
        std::vector<uint8_t> wholeHash;
        bool hashing = false;
        crypto_generichash_state hash{};
        uint64_t lastUpdate = 0;
        uint64_t lastBytes = 0;
    };

    struct WebRtcLink {
        int id = 0;              // carrier id is -id
        std::string peerId;
        bool offerer = false;
        bool open = false;
        bool closed = false;
        bool remoteDescSet = false;
        uint64_t channelId = 0;
        uint64_t created = 0;
        std::shared_ptr<rtc::PeerConnection> pc;
        std::shared_ptr<rtc::DataChannel> dc;
        FrameParser parser;             // reassembles the framed WebRTC stream
        std::vector<uint8_t> out;       // framed bytes waiting to be sent
        size_t outBytes = 0;
        uint64_t rateWindowStart = 0;
        size_t rateBytes = 0;
        bool relayed = false;
    };

    struct RtcEvent {
        enum Type { LocalDesc, LocalCand, StateChanged, DataChannelReady, Opened, Message, Closed } type = LocalDesc;
        int linkId = 0;
        std::string sdp;
        std::string mid;
        std::string candidate;
        bool isOffer = false;
        int state = 0;
        std::shared_ptr<rtc::DataChannel> dc;
        std::vector<uint8_t> data;
    };

    struct ChannelShare {
        std::string root;
        SharedIndex index;
    };

    struct ChannelMesh {
        ChannelMesh(Key32 channelId, Key32 localId, MeshConfig config)
            : room(channelId, localId, config) {}
        MeshRoom room;
        bool active = false;
        uint64_t lastRefresh = 0;
        uint64_t lastAntiEntropy = 0;
    };

    struct DownloadSource {
        std::string peerId;
        uint64_t wireId = 0;
        uint64_t begin = 0;
        uint64_t end = 0;
        bool complete = false;
        bool failed = false;
    };

    struct Download {
        uint64_t transferId = 0;
        std::string path;
        std::string channelId;
        Key32 fileId{};
        uint64_t size = 0;
        uint64_t received = 0;
        uint64_t chunkSize = kChunkSize;
        std::vector<uint8_t> chunks;
        std::vector<DownloadSource> sources;
        Key32 expectedHash{};
        bool haveHash = false;
        bool failed = false;
    };

    // ---- thread ----------------------------------------------------------
    void run();
    void drainCommands();
    void tick(uint64_t now);

    // ---- socket plumbing -------------------------------------------------
    Conn* addConn(int fd, Conn::Kind kind);
    void requestCloseConn(int fd);
    void flushConn(Conn& c);
    void appendConn(Conn& c, const std::vector<uint8_t>& frame);
    bool sendPayload(Conn& c, const std::vector<uint8_t>& payload);
    void closeAll();
    void reapClosed();
    void dispatchCarrierPayload(int carrier, const std::vector<uint8_t>& payload);
    bool sendCarrierPayload(int carrier, const std::vector<uint8_t>& inner);
    uint64_t channelOnCarrier(int carrier);

    // ---- bootstrap -------------------------------------------------------
    void connectBootstrap(uint64_t now);
    bool finishBootstrapTls(Conn& c, std::string& err);
    void sendRegister();
    void handleBootstrap(Conn& c, const std::vector<uint8_t>& payload);
    void handlePeerList(Reader& r);

    // ---- direct peers ----------------------------------------------------
    void startDirectConnect(const std::string& peerId, const PeerInfo& info, uint64_t now);
    void finishPending(Conn& c);
    void handleDirect(Conn& c, const std::vector<uint8_t>& payload);
    void directSecured(uint64_t channelId);

    // ---- channels / handshake -------------------------------------------
    uint64_t makeDirectChannel(int fd, bool initiator, std::string expectedPeer);
    uint64_t makeWebRtcChannel(int linkId, bool initiator, std::string expectedPeer);
    uint64_t makeCircuitChannel(int carrierFd, uint64_t cid, bool initiator,
                                std::string peer, bool viaBootstrap);
    bool channelSendRaw(Channel& ch, const std::vector<uint8_t>& inner);
    void channelHandleHandshake(Channel& ch, uint16_t type, Reader& r);
    void channelSecured(Channel& ch);
    void channelFeed(Channel& ch, const std::vector<uint8_t>& inner);
    void sendToPeer(const std::string& peerId, const std::vector<uint8_t>& inner);
    bool sendOnChannel(Channel& ch, const std::vector<uint8_t>& inner);
    void flushPeerQueue(const std::string& peerId, Channel* preferred = nullptr);
    void flushPeerQueues();
    void installRoute(Channel& ch);
    void closeChannel(uint64_t id, bool notifyCarrier, const std::string& reason);
    Channel* channelById(uint64_t id);
    Conn* connByFd(int fd);
    bool channelForPeer(const std::string& peerId, Channel*& out);
    bool peerChannelActive(const std::string& peerId);

    // ---- relay -----------------------------------------------------------
    void openRelay(const std::string& peerId, uint64_t now);
    void handleRelayOpen(int carrier, Reader& r);
    void handleRelayData(int carrier, Reader& r);
    void handleRelayClose(int carrier, Reader& r);
    void handleRelayIncoming(int carrier, Reader& r);
    void handleRelayOk(int carrier, Reader& r);
    void handleRelayFail(int carrier, Reader& r);
    void sendRelayClosed(int carrier, uint64_t cid);

    // ---- application -----------------------------------------------------
    void handleApp(Channel& ch, const std::vector<uint8_t>& inner);
    void handleFileIndexBegin(Channel& ch);
    void handleFileIndex(Channel& ch, Reader& r);
    void handleFileIndexEnd(Channel& ch, Reader& r);
    void handleFileRequest(Channel& ch, Reader& r);
    void beginUpload(Channel& ch, uint64_t wireId, const FileEntry& entry,
                     const std::string& path, uint64_t offset = 0,
                     uint64_t length = 0);
    void handleFileBegin(Channel& ch, Reader& r);
    void handleFileChunk(Channel& ch, Reader& r);
    void handleFileEnd(Channel& ch, Reader& r);
    void handleFileError(Channel& ch, Reader& r);
    void handleChannelFileSummary(Channel& ch, Reader& r);
    void handleChannelFileIndexBegin(Channel& ch, Reader& r);
    void handleChannelFileIndex(Channel& ch, Reader& r);
    void handleChannelFileIndexEnd(Channel& ch, Reader& r);
    void handleChannelFileIndexReq(Channel& ch, Reader& r);
    void handleChannelFileSearchReq(Channel& ch, Reader& r);
    void handleChannelFileSearchRes(Channel& ch, Reader& r);
    void handleChannelFileRequest(Channel& ch, Reader& r);
    void handleMeshChat(Channel& ch, Reader& r);
    void handleMeshPeers(Reader& r);
    void sendMeshPresence(const std::string& channelIdHex);
    void sendChannelKey(const std::string& peerId, const std::string& channelIdHex);
    void requestChannelKey(const std::string& peerId, const std::string& channelIdHex);
    void syncChannelKeys(const std::string& peerId);
    void handleChannelKeyReq(Channel& ch, Reader& r);
    void handleChannelKey(Channel& ch, Reader& r);
    void handleMeshSearchForward(Reader& r);
    void handleMeshSearchResult(Reader& r);
    void updateMeshAntiEntropy(uint64_t now);
    void sendMeshDigest(const std::string& peerId, const std::string& channelIdHex);
    void sendMeshWant(const std::string& peerId, const std::string& channelIdHex,
                      const std::vector<Key32>& ids);
    void handleMeshDigest(Channel& ch, Reader& r);
    void handleMeshWant(Channel& ch, Reader& r);
    void deliverChannelChatBody(const Key32& id, const std::string& senderId, Reader& r);
    void handlePresence(Channel& ch, Reader& r);
    void sendFileIndex(const std::string& peerId);
    void sendChannelFileSummaries(const std::string& peerId);
    void sendChannelFileSummary(const std::string& peerId, const std::string& channelIdHex);
    void sendChannelFileIndex(const std::string& peerId, const std::string& channelIdHex);
    void sendPresence(const std::string& peerId);
    void pumpUploads(uint64_t now);
    void pumpPings(uint64_t now);
    void updateMeshModes(uint64_t now);
    void updateHostedModes(uint64_t now);
    void drainHostedEvents();
    void stopHostedRoom(const std::string& channelId, const std::string& reason, bool system);
    void addSystemMessage(const std::string& channelId, const std::string& text);

    // ---- channels --------------------------------------------------------
    void loadChannelStore();
    void saveChannelStore();
    void loadChannelShares();
    void saveChannelShares();
    void updateSharedTotals();
    void ensureBuiltinChannel();
    ChannelState* findChannelLocked(const std::string& idHex);
    bool isChannelAdminLocked(const ChannelState& ch) const;
    std::string selfIdHex() const;
    std::vector<std::string> channelMemberIdsLocked(const ChannelState& ch) const;
    void sendChannelMembers(const std::string& channelId, const std::string& peerId);
    void sendChannelPresence(const std::string& channelId, const std::string& peerId);
    void sendChannelRoster(const std::string& channelId, const std::string& peerId);
    void sendChannelSync(const std::string& peerId);
    void broadcastChannelRoster(const std::string& channelId);
    void maybeRetryPendingPublicCreates(uint64_t now);
    void handleChannelPublishOk(Reader& r);
    void handleChannelPublishFail(Reader& r);
    void handleChannelDirectory(Reader& r);
    void handleChannelAnnounce(Channel& conn, Reader& r);
    void handleChannelPresence(Channel& conn, Reader& r);
    void handleChannelMembers(Channel& conn, Reader& r);
    void handleChannelRoster(Channel& conn, Reader& r);
    void handleChannelInvite(Channel& conn, Reader& r);
    void handleChannelJoinRequest(Channel& conn, Reader& r);
    void handleChannelJoinReject(Channel& conn, Reader& r);
    void handleChannelChat(Channel& conn, Reader& r);
    void handleDirectChat(Channel& conn, Reader& r);
    void handleChannelLeave(Channel& conn, Reader& r);
    void handleChannelRemoved(Channel& conn, Reader& r);
    void doCreateChannel(const std::string& name, const std::string& topic, bool isPrivate);
    void doJoinPublic(const std::string& channelId);
    void doLeaveChannel(const std::string& channelId);
    void doSendChannelChat(const std::string& channelId, const std::string& text,
                           const std::string& fileFolder, const std::string& fileName,
                           const std::string& fileOwnerId, const std::string& fileOwnerName);
    void doInviteMember(const std::string& channelId, const std::string& peerId);
    void doRemoveMember(const std::string& channelId, const std::string& peerId);
    void doRotateChannelKey(const std::string& channelId);
    void doGenerateInvite(const std::string& channelId);
    void doImportInvite(const std::string& code);
    void doApproveJoin(const std::string& channelId, const std::string& requesterId);
    void doRejectJoin(const std::string& channelId, const std::string& requesterId);
    void doDirectoryRequest();
    Conn* bootstrapConn();
    bool publishChannelManifest(const ChannelManifest& manifest);
    void broadcastChannelJoinRequest(const Key32& channelId, const std::vector<uint8_t>& token);
    void broadcastChannelPresence(const Key32& channelId);
    void retryPendingChannelJoins(uint64_t now);

    // ---- WebRTC direct links (webrtc.cpp) --------------------------------
    void initWebRtc();
    void enqueueRtc(RtcEvent&& e);
    void drainRtcEvents();
    void handleRtcEvent(RtcEvent& e);
    void startRtcOffer(const std::string& peerId, uint64_t now);
    void maybeStartRtcOffer(const std::string& peerId, uint64_t now);
    void handleRtcSignal(const std::string& fromId, uint8_t kind, const std::string& mid,
                         const std::string& payload);
    void sendRtcSignal(const std::string& toId, uint8_t kind, const std::string& mid,
                       const std::string& payload);
    void attachRtcCallbacks(int linkId, std::shared_ptr<rtc::DataChannel> dc);
    int createWebRtcLink(const std::string& peerId, bool offerer);
    WebRtcLink* webrtcLink(int linkId);
    WebRtcLink* webrtcLinkForPeer(const std::string& peerId);
    void closeWebRtcLink(int linkId, const std::string& reason);
    void closeWebRtcForPeer(const std::string& peerId, const std::string& reason);
    void destroyWebRtcLink(int linkId);
    void closeAllWebRtc();
    void sweepWebRtc(uint64_t now);
    void flushWebRtc();
    bool carrierWritable(int carrier, size_t bytes);

    // ---- helpers ---------------------------------------------------------
    NetPeer& ensurePeerLocked(const std::string& id);
    void pushToast(const std::string& text);
    void updatePeerRoute(const std::string& peerId);
    void recomputeCounts();
    void updateTransferProgress(uint64_t uiId, uint64_t got, uint64_t total);
    void completeTransfer(uint64_t uiId);
    void failTransfer(uint64_t uiId, const std::string& why);

    // ---- data ------------------------------------------------------------
    ClientConfig cfg_;
    Identity identity_;
    SharedIndex shared_;
    std::map<std::string, ChannelShare> channelShares_;
    std::map<std::string, std::unique_ptr<ChannelMesh>> meshRooms_;
    std::map<std::string, std::unique_ptr<HostedRoomClient>> hostedRooms_;
    std::map<std::string, uint64_t> hostedRetryAt_;
    std::deque<std::string> activeMeshRooms_;
    std::unordered_map<std::string, std::vector<Key32>> meshPeers_;
    std::unordered_set<std::string> selectedPeers_;
    std::unordered_set<std::string> onDemandPeers_;
    uint64_t lastMeshPresence_ = 0;
    uint64_t lastMeshPeers_ = 0;
    std::string channelSharesPath_;
    NetState state_;
    std::mutex stateMu_;

    std::thread thread_;
    std::atomic<bool> running_{false};
    std::atomic<uint64_t> lastBootstrapRecvMs_{0};
    int wakePipe_[2] = {-1, -1};
    int listenFd_ = -1;

    std::unordered_map<int, std::unique_ptr<Conn>> conns_;
    std::unordered_map<uint64_t, std::unique_ptr<Channel>> channels_;
    std::map<std::pair<int, uint64_t>, uint64_t> circuitIndex_; // (carrier,cid) -> channel
    std::map<std::pair<int, uint64_t>, PendingOpen> pendingOpens_;
    std::map<std::pair<int, uint64_t>, int> relayMap_;          // acting as relay
    std::unordered_map<std::string, Route> routes_;
    std::unordered_map<std::string, std::deque<std::vector<uint8_t>>> peerQueue_;
    std::unordered_set<std::string> wanted_;
    std::unordered_map<std::string, std::unordered_set<int>> relayTried_;
    std::unordered_map<std::string, uint64_t> relayWaitStart_;
    std::unordered_map<std::string, uint64_t> relayFailTime_;
    std::unordered_map<std::string, uint64_t> relayForcePeerUntil_;
    std::unordered_map<std::string, int> relayFailCount_;
    std::unordered_set<std::string> seenChat_;
    std::unordered_set<std::string> noDirectIds_;
    struct PendingInviteToken {
        std::string channelId;
        Key32 tokenHash{};
        uint64_t expires = 0;
    };
    struct PendingPublicCreate {
        ChannelManifest manifest;
        uint64_t lastAttempt = 0;
    };
    std::vector<PendingInviteToken> pendingInviteTokens_;
    std::map<std::string, PendingPublicCreate> pendingPublicCreates_;
    std::unordered_map<std::string, uint64_t> channelJoinRetryAt_;
    std::string channelsPath_;
    ssl_ctx_st* tlsCtx_ = nullptr;

    struct FileHashCacheEntry {
        uint64_t size = 0;
        uint64_t mtime = 0;
        Key32 hash{};
    };
    std::map<std::string, FileHashCacheEntry> fileHashCache_;

    std::map<std::pair<std::string, uint64_t>, Upload> uploads_;
    std::unordered_map<uint64_t, std::shared_ptr<Download>> downloads_;
    std::unordered_map<uint64_t, std::shared_ptr<Download>> resumeDownloads_;
    struct QueuedDownload {
        std::string peerId;
        std::string channelId;
        FileEntry entry;
    };
    std::deque<QueuedDownload> downloadQueue_;
    void beginDownload(const std::string& peerId, const std::string& channelId,
                       const FileEntry& entry, uint64_t resumeUiId = 0,
                       bool announce = true);
    void processDownloadQueue();
    void startDownloadRange(const std::shared_ptr<Download>& download, const std::string& peerId,
                            const std::string& channelId, uint64_t begin, uint64_t end);
    void finalizeDownload(const std::shared_ptr<Download>& download);
    void failDownload(const std::shared_ptr<Download>& download, const std::string& reason,
                      bool removeFile = false);
    void removeDownloadWires(const std::shared_ptr<Download>& download);
    Key32 contentHash(const std::string& path, uint64_t size, std::string& err);

    std::unordered_map<int, std::unique_ptr<WebRtcLink>> rtcLinks_;
    int nextRtcLinkId_ = 1;
    std::mutex rtcMu_;
    std::deque<RtcEvent> rtcEvents_;
    std::unordered_map<std::string, uint64_t> rtcNextAttempt_;
    std::unordered_map<std::string, std::vector<std::pair<std::string, std::string>>>
        rtcPendingCandidates_;
    std::unordered_set<int> rtcSendFailed_;

    std::mutex cmdMu_;
    struct Command {
        enum Type {
            ChannelChat,
            DirectChat,
            CreateChannel,
            JoinPublic,
            LeaveChannel,
            ActivateChannel,
            InviteMember,
            RemoveMember,
            RotateChannelKey,
            GenerateInvite,
            ImportInvite,
            ApproveJoin,
            RejectJoin,
            Directory,
            RequestFile,
            RequestChannelFile,
            RequestChannelFolder,
            RequestChannelFiles,
            ResumeTransfer,
            ResumeFailed,
            SearchChannelFiles,
            SetChannelShare,
            RescanChannelShare,
            Nick,
            Rescan,
            ForceRelay,
            Reconnect,
            ClearDone,
            DismissPeer
        } type;
        std::string a, b, c, d, e, f;
        uint64_t offset = 0;
        bool flag = false;
    };
    std::deque<Command> commands_;

    uint64_t nextTransferId_ = 1;
    uint64_t nextChannelId_ = 1;
    uint64_t nextFileSearchId_ = 1;
    uint64_t bootstrapRetryAt_ = 0;
    int bootstrapAttempts_ = 0;
    bool usingBootstrapFallback_ = false;
    uint64_t lastPeerListRefresh_ = 0;
    uint64_t lastPing_ = 0;
    uint64_t lastStatePublish_ = 0;

    struct DiscoverState {
        uint64_t nextAttempt = 0;
        int attempts = 0;
        bool connecting = false;
        std::string lastFail;
    };
    std::unordered_map<std::string, DiscoverState> discovery_;
    std::map<std::string, std::pair<int, uint64_t>> relayAttempt_; // peer -> (carrier, cid)
};

} // namespace rw
