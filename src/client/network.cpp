#include "client/network.h"
#include "client/hosted_room.h"
#include "client/ca_bundle.h"
#include "core/net.h"
#include "core/util.h"

#include <algorithm>
#include <cerrno>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <wincrypt.h>
#else
#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#ifndef _WIN32
#include <csignal>
#include <fcntl.h>
#endif

namespace fs = std::filesystem;

namespace rw {

static bool containsCaseInsensitive(const std::string& hay, const std::string& needle) {
    if (needle.empty()) return true;
    auto it = std::search(hay.begin(), hay.end(), needle.begin(), needle.end(),
                          [](char a, char b) {
                              return std::tolower(static_cast<unsigned char>(a)) ==
                                     std::tolower(static_cast<unsigned char>(b));
                          });
    return it != hay.end();
}

const char* routeLabel(RouteKind k) {
    switch (k) {
    case RouteKind::Direct: return "Direct P2P";
    case RouteKind::PeerRelay: return "Peer relay";
    case RouteKind::BootstrapRelay: return "Bootstrap relay";
    case RouteKind::Connecting: return "Connecting";
    case RouteKind::Offline: return "Offline";
    }
    return "Offline";
}

namespace {

Key32 keyFromHex(const std::string& hex) {
    Key32 k{};
    auto v = hexDecode(hex);
    std::memcpy(k.data(), v.data(), std::min<size_t>(v.size(), 32));
    return k;
}

std::string idHexOf(const Key32& k) { return hexEncode(k.data(), k.size()); }

uint64_t randomU64() {
    auto b = randomBytes(8);
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= uint64_t(b[size_t(i)]) << (8 * i);
    return v ? v : 1;
}

std::string peerColor(const std::string& id) {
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

bool nameInList(const std::vector<std::string>& list, const std::string& name) {
    if (name.empty()) return false;
    return std::find(list.begin(), list.end(), name) != list.end();
}

} // namespace

NetworkClient::NetworkClient() = default;
NetworkClient::~NetworkClient() { stop(); }

NetworkClient::Conn::~Conn() {
    if (tls) SSL_free(tls);
}

bool NetworkClient::start(const ClientConfig& cfg, const Identity& identity, std::string& err) {
    // A peer/bootstrap restart can make an in-flight write hit a closed socket.
    // Never let SIGPIPE terminate the desktop client.
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
#endif
    cryptoInit();
    initWebRtc();
    cfg_ = cfg;
    if (cfg_.bootstrapTls) {
        tlsCtx_ = SSL_CTX_new(TLS_client_method());
        if (!tlsCtx_) {
            err = "could not initialize TLS";
            return false;
        }
        SSL_CTX_set_min_proto_version(tlsCtx_, TLS1_2_VERSION);
        SSL_CTX_set_verify(tlsCtx_, SSL_VERIFY_PEER, nullptr);
        static const unsigned char bootstrapAlpn[] = {
            18, 'r','o','s','e','w','i','r','e','-','b','o','o','t','s','t','r','a','p'
        };
        SSL_CTX_set_alpn_protos(tlsCtx_, bootstrapAlpn, sizeof bootstrapAlpn);
#ifdef _WIN32
        // OpenSSL on Windows does not read the Windows root store through its
        // default verify paths. Import the machine/user root certificates.
        if (HCERTSTORE store = CertOpenSystemStoreW(0, L"ROOT")) {
            X509_STORE* xs = SSL_CTX_get_cert_store(tlsCtx_);
            PCCERT_CONTEXT cert = nullptr;
            while ((cert = CertEnumCertificatesInStore(store, cert)) != nullptr) {
                const unsigned char* p = cert->pbCertEncoded;
                if (X509* x = d2i_X509(nullptr, &p, cert->cbCertEncoded)) {
                    X509_STORE_add_cert(xs, x);
                    X509_free(x);
                }
            }
            CertCloseStore(store, 0);
        }
#endif
        if (!cfg_.bootstrapTlsCa.empty()) {
            if (SSL_CTX_load_verify_locations(tlsCtx_, cfg_.bootstrapTlsCa.c_str(), nullptr) != 1) {
                err = "could not load bootstrap TLS CA";
                SSL_CTX_free(tlsCtx_);
                tlsCtx_ = nullptr;
                return false;
            }
        } else {
#ifdef _WIN32
            BIO* bio = BIO_new_mem_buf(embeddedCaBundlePem(), -1);
            if (bio) {
                X509_STORE* store = SSL_CTX_get_cert_store(tlsCtx_);
                X509* cert = nullptr;
                while ((cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr)) != nullptr) {
                    X509_STORE_add_cert(store, cert);
                    X509_free(cert);
                }
                BIO_free(bio);
            }
#else
            SSL_CTX_set_default_verify_paths(tlsCtx_);
#endif
        }
    }

    // Optional persistent TURN settings: <configDir>/turn.conf with
    //   url=turn:turn.rosewire.network:3478
    //   user=rosewire
    //   pass=...
    // Command-line/env values win; the file only fills missing fields.
    if (cfg_.turnUser.empty() || cfg_.turnPass.empty()) {
        std::ifstream tf(cfg_.configDir + "/turn.conf");
        std::string line;
        while (std::getline(tf, line)) {
            if (line.empty() || line[0] == '#') continue;
            auto eq = line.find('=');
            if (eq == std::string::npos) continue;
            auto key = line.substr(0, eq);
            auto val = line.substr(eq + 1);
            while (!key.empty() && std::isspace(static_cast<unsigned char>(key.back()))) key.pop_back();
            while (!val.empty() && std::isspace(static_cast<unsigned char>(val.front()))) val.erase(val.begin());
            while (!val.empty() && std::isspace(static_cast<unsigned char>(val.back()))) val.pop_back();
            if (key == "url") cfg_.turnServer = val;
            else if (key == "user" && cfg_.turnUser.empty()) cfg_.turnUser = val;
            else if (key == "pass" && cfg_.turnPass.empty()) cfg_.turnPass = val;
        }
    }

    if (cfg_.nickname.size() > 40) cfg_.nickname.resize(40);
    identity_ = identity;
    identity_.nickname = cfg_.nickname;

    state_ = NetState{};
    state_.localId = identity_.idHex();
    state_.nickname = cfg.nickname;
    state_.shareDir = cfg.shareDir;
    state_.downloadDir = cfg.downloadDir;
    state_.configDir = cfg.configDir;
    state_.bootstrapHost = cfg.bootstrapHost;
    state_.bootstrapPort = cfg.bootstrapPort;
    state_.forceRelay = cfg.forceRelay;
    state_.startedMs = nowMs();

    std::error_code ec;
    fs::create_directories(cfg.shareDir, ec);
    fs::create_directories(cfg.downloadDir, ec);
    ensureDirectory(cfg.downloadDir);

    if (cfg_.accountId.empty()) {
        // Legacy/headless clients still use the single global share. v2
        // account-bound clients are channel-share only.
        shared_.scan(cfg.shareDir);
        state_.sharedCount = shared_.files.size();
        state_.sharedBytes = shared_.totalBytes;
    }

    channelsPath_ = cfg.configDir + "/channels.bin";
    channelSharesPath_ = cfg.configDir + "/channel_shares.conf";
    loadChannelStore();
    loadChannelShares();
    updateSharedTotals();
    ensureBuiltinChannel();
    pushToast("RoseWire ready. Connecting to bootstrap " + cfg.bootstrapHost + ":" +
              std::to_string(cfg.bootstrapPort) + "...");

    listenFd_ = createListener("", cfg.listenPort, err);
    if (listenFd_ < 0) {
        err = "failed to open listening socket: " + err;
        return false;
    }
    uint16_t actualPort = localPort(listenFd_);
    cfg_.listenPort = actualPort;
    state_.listenPort = actualPort;

    if (createWakePair(wakePipe_) != 0) {
        err = "failed to create wake pair";
        closeSocket(listenFd_);
        listenFd_ = -1;
        return false;
    }

    running_.store(true);
    thread_ = std::thread([this] {
        try {
            run();
        } catch (const std::exception& e) {
            logError("network thread stopped: %s", e.what());
            running_.store(false);
        } catch (...) {
            logError("network thread stopped: unknown exception");
            running_.store(false);
        }
    });
    return true;
}

void NetworkClient::stop() {
    bool wasRunning = running_.exchange(false);
    if (wasRunning && wakePipe_[1] >= 0) wakeSignal(wakePipe_[1]);
    if (thread_.joinable()) thread_.join();
    for (auto& [id, room] : hostedRooms_) if (room) room->stop();
    hostedRooms_.clear();
    downloadQueue_.clear();
    downloads_.clear();
    resumeDownloads_.clear();
    uploads_.clear();
    if (tlsCtx_) {
        SSL_CTX_free(tlsCtx_);
        tlsCtx_ = nullptr;
    }
    closeWakePair(wakePipe_);
    if (listenFd_ >= 0) closeSocket(listenFd_);
    listenFd_ = -1;
}

// ---------------------------------------------------------------------------
// Public command API (called from the UI thread)
// ---------------------------------------------------------------------------

void NetworkClient::createChannel(const std::string& name, const std::string& topic,
                                  bool isPrivate) {
    std::lock_guard<std::mutex> lk(cmdMu_);
    Command c;
    c.type = Command::CreateChannel;
    c.a = name;
    c.b = topic;
    c.flag = isPrivate;
    commands_.push_back(std::move(c));
    wakeSignal(wakePipe_[1]);
}
void NetworkClient::joinPublicChannel(const std::string& channelIdHex) {
    std::lock_guard<std::mutex> lk(cmdMu_);
    Command c;
    c.type = Command::JoinPublic;
    c.a = channelIdHex;
    commands_.push_back(std::move(c));
    wakeSignal(wakePipe_[1]);
}
void NetworkClient::leaveChannel(const std::string& channelIdHex) {
    std::lock_guard<std::mutex> lk(cmdMu_);
    Command c;
    c.type = Command::LeaveChannel;
    c.a = channelIdHex;
    commands_.push_back(std::move(c));
    wakeSignal(wakePipe_[1]);
}
void NetworkClient::activateChannel(const std::string& channelIdHex) {
    std::lock_guard<std::mutex> lk(cmdMu_);
    Command c;
    c.type = Command::ActivateChannel;
    c.a = channelIdHex;
    commands_.push_back(std::move(c));
    wakeSignal(wakePipe_[1]);
}

void NetworkClient::sendDirectMessage(const std::string& peerIdHex, const std::string& text) {
    std::lock_guard<std::mutex> lk(cmdMu_);
    Command c;
    c.type = Command::DirectChat;
    c.a = peerIdHex;
    c.b = text;
    commands_.push_back(std::move(c));
    wakeSignal(wakePipe_[1]);
}

void NetworkClient::sendChannelChat(const std::string& channelIdHex, const std::string& text,
                                    const std::string& fileFolder, const std::string& fileName,
                                    const std::string& fileOwnerId,
                                    const std::string& fileOwnerName) {
    std::lock_guard<std::mutex> lk(cmdMu_);
    Command c;
    c.type = Command::ChannelChat;
    c.a = channelIdHex;
    c.b = text;
    c.c = fileFolder;
    c.d = fileName;
    c.e = fileOwnerId;
    c.f = fileOwnerName;
    commands_.push_back(std::move(c));
    wakeSignal(wakePipe_[1]);
}
void NetworkClient::inviteToChannel(const std::string& channelIdHex, const std::string& peerIdHex) {
    std::lock_guard<std::mutex> lk(cmdMu_);
    Command c;
    c.type = Command::InviteMember;
    c.a = channelIdHex;
    c.b = peerIdHex;
    commands_.push_back(std::move(c));
    wakeSignal(wakePipe_[1]);
}
void NetworkClient::removeChannelMember(const std::string& channelIdHex,
                                        const std::string& peerIdHex) {
    std::lock_guard<std::mutex> lk(cmdMu_);
    Command c;
    c.type = Command::RemoveMember;
    c.a = channelIdHex;
    c.b = peerIdHex;
    commands_.push_back(std::move(c));
    wakeSignal(wakePipe_[1]);
}
void NetworkClient::rotateChannelKey(const std::string& channelIdHex) {
    std::lock_guard<std::mutex> lk(cmdMu_);
    Command c;
    c.type = Command::RotateChannelKey;
    c.a = channelIdHex;
    commands_.push_back(std::move(c));
    wakeSignal(wakePipe_[1]);
}
void NetworkClient::generateInviteCode(const std::string& channelIdHex) {
    std::lock_guard<std::mutex> lk(cmdMu_);
    Command c;
    c.type = Command::GenerateInvite;
    c.a = channelIdHex;
    commands_.push_back(std::move(c));
    wakeSignal(wakePipe_[1]);
}
void NetworkClient::importInviteCode(const std::string& code) {
    std::lock_guard<std::mutex> lk(cmdMu_);
    Command c;
    c.type = Command::ImportInvite;
    c.a = code;
    commands_.push_back(std::move(c));
    wakeSignal(wakePipe_[1]);
}
void NetworkClient::approveJoin(const std::string& channelIdHex,
                                const std::string& requesterIdHex) {
    std::lock_guard<std::mutex> lk(cmdMu_);
    Command c;
    c.type = Command::ApproveJoin;
    c.a = channelIdHex;
    c.b = requesterIdHex;
    commands_.push_back(std::move(c));
    wakeSignal(wakePipe_[1]);
}
void NetworkClient::rejectJoin(const std::string& channelIdHex,
                               const std::string& requesterIdHex) {
    std::lock_guard<std::mutex> lk(cmdMu_);
    Command c;
    c.type = Command::RejectJoin;
    c.a = channelIdHex;
    c.b = requesterIdHex;
    commands_.push_back(std::move(c));
    wakeSignal(wakePipe_[1]);
}
void NetworkClient::requestChannelDirectory() {
    std::lock_guard<std::mutex> lk(cmdMu_);
    Command c;
    c.type = Command::Directory;
    commands_.push_back(std::move(c));
    wakeSignal(wakePipe_[1]);
}

void NetworkClient::requestFile(const std::string& peerId, const std::string& fileIdHex) {
    std::lock_guard<std::mutex> lk(cmdMu_);
    Command c;
    c.type = Command::RequestFile;
    c.a = peerId;
    c.b = fileIdHex;
    commands_.push_back(std::move(c));
    wakeSignal(wakePipe_[1]);
}

void NetworkClient::requestChannelFile(const std::string& peerId,
                                      const std::string& channelIdHex,
                                      const std::string& fileIdHex) {
    std::lock_guard<std::mutex> lk(cmdMu_);
    Command c;
    c.type = Command::RequestChannelFile;
    c.a = peerId;
    c.b = channelIdHex;
    c.c = fileIdHex;
    commands_.push_back(std::move(c));
    wakeSignal(wakePipe_[1]);
}

void NetworkClient::requestChannelFolder(const std::string& peerId,
                                         const std::string& channelIdHex,
                                         const std::string& folder) {
    std::lock_guard<std::mutex> lk(cmdMu_);
    Command c;
    c.type = Command::RequestChannelFolder;
    c.a = peerId;
    c.b = channelIdHex;
    c.c = folder;
    commands_.push_back(std::move(c));
    wakeSignal(wakePipe_[1]);
}

void NetworkClient::resumeTransfer(uint64_t transferId) {
    std::lock_guard<std::mutex> lk(cmdMu_);
    Command c;
    c.type = Command::ResumeTransfer;
    c.a = std::to_string(transferId);
    commands_.push_back(std::move(c));
    wakeSignal(wakePipe_[1]);
}

void NetworkClient::resumeFailedDownloads() {
    std::lock_guard<std::mutex> lk(cmdMu_);
    Command c;
    c.type = Command::ResumeFailed;
    commands_.push_back(std::move(c));
    wakeSignal(wakePipe_[1]);
}

void NetworkClient::requestChannelFiles(const std::string& channelIdHex) {
    std::lock_guard<std::mutex> lk(cmdMu_);
    Command c;
    c.type = Command::RequestChannelFiles;
    c.a = channelIdHex;
    commands_.push_back(std::move(c));
    wakeSignal(wakePipe_[1]);
}

void NetworkClient::searchChannelFiles(const std::string& channelIdHex,
                                       const std::string& query) {
    std::lock_guard<std::mutex> lk(cmdMu_);
    Command c;
    c.type = Command::SearchChannelFiles;
    c.a = channelIdHex;
    c.b = query.substr(0, 128);
    commands_.push_back(std::move(c));
    wakeSignal(wakePipe_[1]);
}

void NetworkClient::requestMeshPeers(const std::string& channelIdHex) {
    Conn* bc = nullptr;
    for (auto& [fd, conn] : conns_)
        if (conn->kind == Conn::Bootstrap && conn->registered) bc = conn.get();
    if (!bc || !bc->registered) return;
    Writer w = message(Msg::MeshPeersReq);
    writeKey32(w, channelKeyFromHex(channelIdHex));
    sendPayload(*bc, w.take());
}

void NetworkClient::setChannelShare(const std::string& channelIdHex,
                                    const std::string& root) {
    std::lock_guard<std::mutex> lk(cmdMu_);
    Command c;
    c.type = Command::SetChannelShare;
    c.a = channelIdHex;
    c.b = root;
    commands_.push_back(std::move(c));
    wakeSignal(wakePipe_[1]);
}

void NetworkClient::rescanChannelShare(const std::string& channelIdHex) {
    std::lock_guard<std::mutex> lk(cmdMu_);
    Command c;
    c.type = Command::RescanChannelShare;
    c.a = channelIdHex;
    commands_.push_back(std::move(c));
    wakeSignal(wakePipe_[1]);
}

void NetworkClient::setNickname(const std::string& nickname) {
    std::lock_guard<std::mutex> lk(cmdMu_);
    Command c;
    c.type = Command::Nick;
    c.a = nickname;
    commands_.push_back(std::move(c));
    wakeSignal(wakePipe_[1]);
}

void NetworkClient::rescan() {
    std::lock_guard<std::mutex> lk(cmdMu_);
    Command c;
    c.type = Command::Rescan;
    commands_.push_back(std::move(c));
    wakeSignal(wakePipe_[1]);
}

void NetworkClient::setForceRelay(bool enabled) {
    std::lock_guard<std::mutex> lk(cmdMu_);
    Command c;
    c.type = Command::ForceRelay;
    c.flag = enabled;
    commands_.push_back(std::move(c));
    wakeSignal(wakePipe_[1]);
}

void NetworkClient::reconnectBootstrap() {
    std::lock_guard<std::mutex> lk(cmdMu_);
    Command c;
    c.type = Command::Reconnect;
    commands_.push_back(std::move(c));
    wakeSignal(wakePipe_[1]);
}

void NetworkClient::clearCompletedTransfers() {
    std::lock_guard<std::mutex> lk(cmdMu_);
    Command c;
    c.type = Command::ClearDone;
    commands_.push_back(std::move(c));
    wakeSignal(wakePipe_[1]);
}

void NetworkClient::dismissPeer(const std::string& peerId) {
    std::lock_guard<std::mutex> lk(cmdMu_);
    Command c;
    c.type = Command::DismissPeer;
    c.a = peerId;
    commands_.push_back(std::move(c));
    wakeSignal(wakePipe_[1]);
}

// ---------------------------------------------------------------------------
// Main loop
// ---------------------------------------------------------------------------

void NetworkClient::run() {
    uint64_t lastPublish = 0;
    while (running_.load(std::memory_order_relaxed)) {
        std::vector<struct pollfd> pfds;
        std::vector<int> tags; // -2 listener, -1 wake, >=0 conn fd
        if (listenFd_ >= 0) {
            pfds.push_back({(SOCKET)listenFd_, POLLIN, 0});
            tags.push_back(-2);
        }
        pfds.push_back({(SOCKET)wakePipe_[0], POLLIN, 0});
        tags.push_back(-1);
        for (auto& [fd, c] : conns_) {
            if (c->closing) continue;
            short ev = POLLIN;
            if (c->kind == Conn::PendingBootstrap || c->kind == Conn::PendingDirect)
                ev = POLLOUT;
            else if (!c->out.empty())
                ev |= POLLOUT;
            pfds.push_back({(SOCKET)fd, ev, 0});
            tags.push_back(fd);
        }

        int pr = poll(pfds.data(), pfds.size(), 20);
        if (pr < 0) {
            if (socketInterrupted(socketLastError())) continue;
            logError("client poll: %s", lastSocketError().c_str());
            break;
        }

        for (size_t i = 0; i < pfds.size(); ++i) {
            int tag = tags[i];
            if (tag == -2) {
                if (pfds[i].revents & POLLIN) {
                    for (;;) {
                        std::string ip;
                        uint16_t port = 0;
                        int fd = acceptConn(listenFd_, ip, port);
                        if (fd < 0) break;
                        if (conns_.size() > 512) { closeSocket(fd); continue; }
                        Conn* c = addConn(fd, Conn::DirectIn);
                        uint64_t ch = makeDirectChannel(fd, false, {});
                        c->channelId = ch;
                        logInfo("inbound peer connection from %s:%u", ip.c_str(), unsigned(port));
                    }
                }
                continue;
            }
            if (tag == -1) {
                char buf[64];
                (void)buf;
                drainWake(wakePipe_[0]);
                continue;
            }
            auto it = conns_.find(tag);
            if (it == conns_.end()) continue;
            Conn& c = *it->second;
            if (pfds[i].revents & (POLLERR | POLLHUP)) {
                c.closing = true;
                continue;
            }
            if (c.kind == Conn::PendingBootstrap || c.kind == Conn::PendingDirect) {
                if (pfds[i].revents & (POLLOUT | POLLIN)) finishPending(c);
                continue;
            }
            if (pfds[i].revents & POLLIN) {
                uint8_t buf[65536];
                for (;;) {
                    ssize_t n = -1;
                    if (c.tls) {
                        int got = SSL_read(c.tls, buf, sizeof buf);
                        if (got > 0) {
                            n = got;
                        } else {
                            int e = SSL_get_error(c.tls, got);
                            if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) break;
                            c.closing = true;
                            break;
                        }
                    } else {
                        n = recv((SOCKET)c.fd, (char*)buf, sizeof buf, 0);
                        if (n < 0 && socketWouldBlock(socketLastError())) break;
                        if (n < 0) {
                            c.closing = true;
                            break;
                        }
                    }
                    if (n > 0) {
                        c.lastRecv = nowMs();
                        if (c.kind == Conn::Bootstrap)
                            lastBootstrapRecvMs_.store(c.lastRecv, std::memory_order_relaxed);
                        c.parser.append(buf, size_t(n));
                        while (auto payload = c.parser.next()) {
                            if (c.kind == Conn::Bootstrap) handleBootstrap(c, *payload);
                            else handleDirect(c, *payload);
                            if (c.closing) break;
                        }
                        if (c.parser.error()) c.closing = true;
                        if (c.closing) break;
                        continue;
                    }
                    c.closing = true;
                    break;
                }
            }
            if (!c.closing && (pfds[i].revents & POLLOUT)) flushConn(c);
        }

        drainCommands();
        drainRtcEvents();
        uint64_t now = nowMs();
        tick(now);
        flushWebRtc();
        reapClosed();
        for (auto& [fd, c] : conns_) {
            if (!c->closing && !c->out.empty() &&
                c->kind != Conn::PendingBootstrap && c->kind != Conn::PendingDirect)
                flushConn(*c);
        }
        if (now - lastPublish > 1000) {
            lastPublish = now;
            recomputeCounts();
        }
    }

    closeAllWebRtc();
    for (auto& [fd, c] : conns_) if (fd >= 0) closeSocket(fd);
    conns_.clear();
    channels_.clear();
}

void NetworkClient::removeDownloadWires(const std::shared_ptr<Download>& download) {
    for (auto it = downloads_.begin(); it != downloads_.end();) {
        if (it->second == download)
            it = downloads_.erase(it);
        else
            ++it;
    }
}

void NetworkClient::failDownload(const std::shared_ptr<Download>& download,
                                 const std::string& reason, bool removeFile) {
    if (!download || download->failed) return;
    download->failed = true;
    removeDownloadWires(download);
    std::error_code ec;
    if (removeFile) {
        fs::remove(download->path, ec);
        resumeDownloads_.erase(download->transferId);
    } else if (download->received > 0) {
        for (auto& s : download->sources) s.failed = true;
        resumeDownloads_[download->transferId] = download;
    } else {
        fs::remove(download->path, ec);
        resumeDownloads_.erase(download->transferId);
    }
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        for (auto& t : state_.transfers) {
            if (t.id != download->transferId) continue;
            t.active = false;
            t.failed = true;
            t.completed = false;
            t.speed = 0;
            t.error = reason;
            t.received = download->received;
            break;
        }
    }
}

void NetworkClient::finalizeDownload(const std::shared_ptr<Download>& download) {
    if (!download || download->failed) return;
    if (!download->haveHash || download->received != download->size) return;
    std::string err;
    auto raw = hashFile(download->path, err);
    if (raw.size() != 32 ||
        std::memcmp(raw.data(), download->expectedHash.data(), 32) != 0) {
        failDownload(download, "whole-file hash mismatch", true);
        return;
    }
    removeDownloadWires(download);
    resumeDownloads_.erase(download->transferId);
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        for (auto& t : state_.transfers) {
            if (t.id != download->transferId) continue;
            t.received = t.size;
            t.active = false;
            t.completed = true;
            t.failed = false;
            t.speed = 0;
            t.sourceDone = t.sourceCount;
            if (t.sourceCount > 1) t.route = "swarm";
            break;
        }
    }
    pushToast("Downloaded " + fs::path(download->path).filename().string());
}

void NetworkClient::startDownloadRange(const std::shared_ptr<Download>& download,
                                       const std::string& peerId,
                                       const std::string& channelId, uint64_t begin,
                                       uint64_t end) {
    if (!download || download->failed) return;
    if (begin > end || (begin == end && download->size != 0)) return;
    uint64_t wireId = nextTransferId_++;
    DownloadSource source;
    source.peerId = peerId;
    source.wireId = wireId;
    source.begin = begin;
    source.end = end;
    download->sources.push_back(source);
    downloads_[wireId] = download;

    Writer w = message(channelId.empty() ? Msg::FileRequest : Msg::ChannelFileRequest);
    w.u64(wireId);
    if (!channelId.empty()) writeKey32(w, channelKeyFromHex(channelId));
    writeKey32(w, download->fileId);
    w.u64(begin);
    bool full = begin == 0 && end == download->size;
    w.u64(full ? 0 : end - begin);
    sendToPeer(peerId, w.take());
    wanted_.insert(peerId);

    std::set<std::string> peers;
    for (auto& s : download->sources) peers.insert(s.peerId);
    std::lock_guard<std::mutex> lk(stateMu_);
    for (auto& t : state_.transfers) {
        if (t.id != download->transferId) continue;
        t.sourceCount = int(peers.size());
        t.sourceDone = 0;
        if (t.wireId == 0) t.wireId = wireId;
        break;
    }
}

void NetworkClient::beginDownload(const std::string& peerId, const std::string& channelId,
                                  const FileEntry& entry, uint64_t resumeUiId, bool announce) {
    std::shared_ptr<Download> download;
    std::string path;
    uint64_t uiId = resumeUiId;
    uint64_t priorReceived = 0;
    bool priorRow = false;

    bool haveResumeState = false;
    if (resumeUiId != 0) {
        auto rit = resumeDownloads_.find(resumeUiId);
        if (rit != resumeDownloads_.end()) {
            download = rit->second;
            if (download->fileId != entry.id || download->size != entry.size ||
                download->channelId != channelId) {
                download.reset();
                resumeDownloads_.erase(rit);
            } else {
                haveResumeState = true;
            }
        }
        std::lock_guard<std::mutex> lk(stateMu_);
        for (auto& t : state_.transfers) {
            if (t.id != resumeUiId) continue;
            priorRow = true;
            path = t.path;
            priorReceived = t.received;
            break;
        }
    }

    std::vector<std::string> sourcePeers;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        std::set<std::string> seen;
        auto addPeer = [&](const std::string& id) {
            if (id.empty() || id == identity_.idHex()) return;
            if (!seen.insert(id).second) return;
            auto pit = state_.peers.find(id);
            if (pit == state_.peers.end()) return;
            if (!pit->second.online && pit->second.route == RouteKind::Offline) return;
            if (!channelId.empty()) {
                auto cit = pit->second.channelFiles.find(channelId);
                if (cit == pit->second.channelFiles.end()) return;
                bool found = false;
                for (auto& f : cit->second.files)
                    if (f.size == entry.size &&
                        std::memcmp(f.id.data(), entry.id.data(), 32) == 0) {
                        found = true;
                        break;
                    }
                if (!found) return;
            }
            sourcePeers.push_back(id);
            if (sourcePeers.size() >= 4) return;
        };
        addPeer(peerId);
        if (!channelId.empty()) {
            std::vector<std::string> others;
            for (auto& [id, p] : state_.peers) {
                if (id == peerId) continue;
                if (!p.online && p.route == RouteKind::Offline) continue;
                auto cit = p.channelFiles.find(channelId);
                if (cit == p.channelFiles.end()) continue;
                for (auto& f : cit->second.files)
                    if (f.size == entry.size &&
                        std::memcmp(f.id.data(), entry.id.data(), 32) == 0) {
                        others.push_back(id);
                        break;
                    }
            }
            std::sort(others.begin(), others.end(), [&](const std::string& a, const std::string& b) {
                auto pa = state_.peers.find(a);
                auto pb = state_.peers.find(b);
                auto rank = [](RouteKind r) {
                    switch (r) {
                    case RouteKind::Direct: return 0;
                    case RouteKind::PeerRelay: return 1;
                    case RouteKind::BootstrapRelay: return 2;
                    case RouteKind::Connecting: return 3;
                    case RouteKind::Offline: return 4;
                    }
                    return 4;
                };
                if (pa == state_.peers.end() || pb == state_.peers.end()) return a < b;
                int ra = rank(pa->second.route);
                int rb = rank(pb->second.route);
                if (ra != rb) return ra < rb;
                return a < b;
            });
            for (auto& id : others) {
                if (sourcePeers.size() >= 4) break;
                addPeer(id);
            }
        }
    }
    if (sourcePeers.empty()) {
        if (announce) pushToast("No online peer currently has that file");
        return;
    }
    if (haveResumeState) resumeDownloads_.erase(download->transferId);

    if (!download) {
        download = std::make_shared<Download>();
        download->transferId = resumeUiId ? resumeUiId : nextTransferId_++;
        download->path = path;
        download->channelId = channelId;
        download->fileId = entry.id;
        download->size = entry.size;
        download->chunkSize = kChunkSize;
        uint64_t count = (entry.size + kChunkSize - 1) / kChunkSize;
        download->chunks.assign(size_t(count), 0);
        std::error_code ec;
        if (!download->path.empty() && fs::is_regular_file(download->path, ec)) {
            uint64_t have = uint64_t(fs::file_size(download->path, ec));
            if (ec || have > entry.size) {
                have = 0;
                fs::remove(download->path, ec);
            }
            for (uint64_t i = 0; i < count; ++i) {
                uint64_t start = i * kChunkSize;
                uint64_t end = std::min<uint64_t>(entry.size, start + kChunkSize);
                if (end <= have) {
                    download->chunks[size_t(i)] = 1;
                    download->received += end - start;
                }
            }
        }
        if (download->path.empty() || !fs::is_regular_file(download->path, ec)) {
            download->path = uniqueDownloadPath(cfg_.downloadDir, sanitizeFilename(entry.name));
            std::error_code cec;
            std::ofstream out(download->path, std::ios::binary | std::ios::trunc);
            if (!out) {
                if (announce) pushToast("Cannot create download file");
                return;
            }
            out.close();
            if (entry.size > 0) fs::resize_file(download->path, entry.size, cec);
        }
    } else {
        std::error_code ec;
        if (!fs::is_regular_file(download->path, ec)) {
            std::ofstream out(download->path, std::ios::binary | std::ios::trunc);
            if (!out) {
                if (announce) pushToast("Cannot create download file");
                return;
            }
            out.close();
            fs::resize_file(download->path, download->size, ec);
        }
        if (download->chunks.size() !=
            size_t((download->size + download->chunkSize - 1) / download->chunkSize))
            download->chunks.assign(size_t((download->size + download->chunkSize - 1) /
                                           download->chunkSize),
                                    0);
    }
    uiId = download->transferId;
    download->sources.clear();
    download->failed = false;

    if (uiId == 0) uiId = download->transferId;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        NetTransfer* row = nullptr;
        for (auto& t : state_.transfers)
            if (t.id == uiId) { row = &t; break; }
        if (!row) {
            NetTransfer t;
            t.id = uiId;
            t.fileName = entry.name;
            t.folder = entry.folder;
            t.peerId = peerId;
            t.peerName = state_.peers.count(peerId) ? state_.peers[peerId].nickname
                                                    : shortId(peerId);
            t.path = download->path;
            t.channelId = channelId;
            t.fileId = entry.id;
            t.size = entry.size;
            t.received = download->received;
            t.active = true;
            t.startedMs = nowMs();
            t.lastUpdateMs = t.startedMs;
            t.route = "swarm";
            state_.transfers.insert(state_.transfers.begin(), t);
            row = &state_.transfers.front();
        }
        row->path = download->path;
        row->channelId = channelId;
        row->fileId = entry.id;
        row->size = entry.size;
        row->received = download->received;
        row->active = true;
        row->failed = false;
        row->completed = false;
        row->speed = 0;
        row->error.clear();
        row->startedMs = nowMs();
        row->lastUpdateMs = row->startedMs;
        row->route = sourcePeers.size() > 1 ? "swarm" : row->route;
        row->sourceCount = 0;
        row->sourceDone = 0;
    }

    std::vector<std::pair<uint64_t, uint64_t>> missing;
    uint64_t count = (download->size + download->chunkSize - 1) / download->chunkSize;
    for (uint64_t i = 0; i < count;) {
        if (download->chunks[size_t(i)]) { ++i; continue; }
        uint64_t start = i;
        while (i < count && !download->chunks[size_t(i)]) ++i;
        missing.push_back({start * download->chunkSize,
                           std::min<uint64_t>(download->size, i * download->chunkSize)});
    }
    if (missing.empty()) {
        if (download->haveHash) finalizeDownload(download);
        else failDownload(download, "no source hash available", false);
        return;
    }

    size_t sourceCount = sourcePeers.size();
    if (missing.size() == 1 && sourceCount > 1) {
        uint64_t begin = missing[0].first;
        uint64_t end = missing[0].second;
        uint64_t totalChunks = (end - begin + kChunkSize - 1) / kChunkSize;
        uint64_t base = totalChunks / sourceCount;
        uint64_t extra = totalChunks % sourceCount;
        uint64_t cursor = begin;
        for (size_t i = 0; i < sourceCount; ++i) {
            uint64_t takeChunks = base + (i < extra ? 1 : 0);
            uint64_t next = std::min<uint64_t>(end, cursor + takeChunks * kChunkSize);
            if (next > cursor)
                startDownloadRange(download, sourcePeers[i], channelId, cursor, next);
            cursor = next;
        }
    } else {
        for (size_t i = 0; i < missing.size(); ++i)
            startDownloadRange(download, sourcePeers[i % sourcePeers.size()], channelId,
                               missing[i].first, missing[i].second);
    }

    (void)priorReceived;
    (void)priorRow;
    if (announce) {
        std::string msg = download->received > 0 ? "Resuming " : "Queued ";
        msg += "\"" + entry.name + "\" from ";
        if (sourcePeers.size() > 1)
            msg += std::to_string(sourcePeers.size()) + " peers";
        else
            msg += "@" + shortId(peerId, 4, 4);
        pushToast(msg);
    }
}

void NetworkClient::processDownloadQueue() {
    auto activeFiles = [&]() {
        std::set<uint64_t> ids;
        for (auto& [wire, d] : downloads_) ids.insert(d->transferId);
        return ids.size();
    };
    while (activeFiles() < 3 && !downloadQueue_.empty()) {
        QueuedDownload q = downloadQueue_.front();
        bool online = false;
        {
            std::lock_guard<std::mutex> lk(stateMu_);
            auto pit = state_.peers.find(q.peerId);
            online = pit != state_.peers.end() &&
                     (pit->second.online || pit->second.route != RouteKind::Offline);
        }
        if (!online) break;
        downloadQueue_.pop_front();
        beginDownload(q.peerId, q.channelId, q.entry, 0, false);
    }
    std::lock_guard<std::mutex> lk(stateMu_);
    state_.queuedDownloads = downloadQueue_.size();
}

void NetworkClient::drainCommands() {
    std::deque<Command> local;
    {
        std::lock_guard<std::mutex> lk(cmdMu_);
        local.swap(commands_);
    }
    for (auto& cmd : local) {
        switch (cmd.type) {
        case Command::ChannelChat:
            doSendChannelChat(cmd.a, cmd.b, cmd.c, cmd.d, cmd.e, cmd.f);
            break;
        case Command::DirectChat: {
            std::string text = cmd.b.substr(0, 4096);
            if (text.empty() || cmd.a == identity_.idHex()) break;
            DirectMessage m;
            m.id = randomHex(8);
            m.peerId = cmd.a;
            m.senderId = identity_.idHex();
            m.senderName = cfg_.nickname;
            m.text = text;
            m.ts = nowMs();
            m.outgoing = true;
            {
                std::lock_guard<std::mutex> lk(stateMu_);
                auto& list = state_.directMessages[cmd.a];
                list.push_back(m);
                if (list.size() > 1000) list.erase(list.begin(), list.begin() + (list.size() - 1000));
            }
            Writer w = message(Msg::DirectChat);
            w.str(m.id);
            w.u64(m.ts);
            w.str(m.text);
            sendToPeer(cmd.a, w.take());
            break;
        }
        case Command::CreateChannel:
            doCreateChannel(cmd.a, cmd.b, cmd.flag);
            break;
        case Command::JoinPublic:
            doJoinPublic(cmd.a);
            break;
        case Command::LeaveChannel:
            doLeaveChannel(cmd.a);
            break;
        case Command::ActivateChannel: {
            std::lock_guard<std::mutex> lk(stateMu_);
            auto* ch = findChannelLocked(cmd.a);
            if (ch && ch->joined) ch->meshPaused = false;
            break;
        }
        case Command::InviteMember:
            doInviteMember(cmd.a, cmd.b);
            break;
        case Command::RemoveMember:
            doRemoveMember(cmd.a, cmd.b);
            break;
        case Command::RotateChannelKey:
            doRotateChannelKey(cmd.a);
            break;
        case Command::GenerateInvite:
            doGenerateInvite(cmd.a);
            break;
        case Command::ImportInvite:
            doImportInvite(cmd.a);
            break;
        case Command::ApproveJoin:
            doApproveJoin(cmd.a, cmd.b);
            break;
        case Command::RejectJoin:
            doRejectJoin(cmd.a, cmd.b);
            break;
        case Command::Directory:
            doDirectoryRequest();
            break;
        case Command::RequestFile: {
            std::string peerId = cmd.a;
            std::string fileId = cmd.b;
            FileEntry entry;
            bool found = false;
            {
                std::lock_guard<std::mutex> lk(stateMu_);
                auto pit = state_.peers.find(peerId);
                if (pit != state_.peers.end()) {
                    for (auto& f : pit->second.files) {
                        if (hexEncode(f.id.data(), 32) == fileId) {
                            entry = f;
                            found = true;
                            break;
                        }
                    }
                }
            }
            if (!found) {
                pushToast("File is no longer in that peer's index");
                break;
            }
            beginDownload(peerId, "", entry);
            break;
        }
        case Command::RequestChannelFile: {
            const std::string peerId = cmd.a;
            const std::string channelId = cmd.b;
            const std::string fileId = cmd.c;
            FileEntry entry;
            bool found = false;
            {
                std::lock_guard<std::mutex> lk(stateMu_);
                auto pit = state_.peers.find(peerId);
                if (pit != state_.peers.end()) {
                    auto cit = pit->second.channelFiles.find(channelId);
                    if (cit != pit->second.channelFiles.end()) {
                        for (auto& f : cit->second.files) {
                            if (hexEncode(f.id.data(), 32) == fileId) {
                                entry = f;
                                found = true;
                                break;
                            }
                        }
                    }
                }
            }
            if (!found) {
                pushToast("File is no longer shared in that channel");
                break;
            }
            beginDownload(peerId, channelId, entry);
            break;
        }
        case Command::RequestChannelFolder: {
            const std::string peerId = cmd.a;
            const std::string channelId = cmd.b;
            const std::string folder = cmd.c;
            std::vector<FileEntry> entries;
            std::unordered_set<std::string> busy;
            {
                std::lock_guard<std::mutex> lk(stateMu_);
                for (auto& t : state_.transfers) {
                    if (t.active && !t.outgoing && t.peerId == peerId &&
                        t.channelId == channelId)
                        busy.insert(hexEncode(t.fileId.data(), 32));
                }
                for (auto& q : downloadQueue_) {
                    if (q.peerId == peerId && q.channelId == channelId)
                        busy.insert(hexEncode(q.entry.id.data(), 32));
                }
                auto pit = state_.peers.find(peerId);
                if (pit != state_.peers.end()) {
                    auto cit = pit->second.channelFiles.find(channelId);
                    if (cit != pit->second.channelFiles.end()) {
                        for (auto& f : cit->second.files) {
                            bool match = folder.empty() || f.folder == folder ||
                                         f.folder.rfind(folder + "/", 0) == 0;
                            if (!match) continue;
                            if (busy.count(hexEncode(f.id.data(), 32))) continue;
                            entries.push_back(f);
                        }
                    }
                }
            }
            if (entries.empty()) {
                pushToast("No files to download in that folder");
                break;
            }
            for (auto& e : entries) downloadQueue_.push_back({peerId, channelId, e});
            {
                std::lock_guard<std::mutex> lk(stateMu_);
                state_.queuedDownloads = downloadQueue_.size();
            }
            pushToast("Queued " + std::to_string(entries.size()) + " files from folder");
            processDownloadQueue();
            break;
        }
        case Command::ResumeTransfer: {
            uint64_t id = 0;
            try { id = std::stoull(cmd.a); } catch (...) { break; }
            std::string peerId, channelId, fileId;
            Key32 wantedFileId{};
            bool found = false;
            {
                std::lock_guard<std::mutex> lk(stateMu_);
                for (auto& t : state_.transfers) {
                    if (t.id != id || !t.failed || t.outgoing) continue;
                    peerId = t.peerId;
                    channelId = t.channelId;
                    wantedFileId = t.fileId;
                    found = true;
                    break;
                }
            }
            if (!found) break;
            FileEntry entry;
            bool haveEntry = false;
            {
                std::lock_guard<std::mutex> lk(stateMu_);
                auto pit = state_.peers.find(peerId);
                if (pit != state_.peers.end()) {
                    if (channelId.empty()) {
                        for (auto& f : pit->second.files)
                            if (std::memcmp(f.id.data(), wantedFileId.data(), 32) == 0) {
                                entry = f;
                                haveEntry = true;
                                break;
                            }
                    } else {
                        auto cit = pit->second.channelFiles.find(channelId);
                        if (cit != pit->second.channelFiles.end()) {
                            for (auto& f : cit->second.files)
                                if (std::memcmp(f.id.data(), wantedFileId.data(), 32) == 0) {
                                    entry = f;
                                    haveEntry = true;
                                    break;
                                }
                        }
                    }
                }
            }
            if (!haveEntry) {
                pushToast("File is no longer available from that peer");
                break;
            }
            beginDownload(peerId, channelId, entry, id);
            break;
        }
        case Command::ResumeFailed: {
            std::vector<uint64_t> ids;
            {
                std::lock_guard<std::mutex> lk(stateMu_);
                for (auto& t : state_.transfers)
                    if (t.failed && !t.outgoing) ids.push_back(t.id);
            }
            int started = 0;
            for (uint64_t id : ids) {
                std::set<uint64_t> activeIds;
                for (auto& [wire, d] : downloads_) activeIds.insert(d->transferId);
                if (activeIds.size() >= 3) break;
                std::string peerId, channelId;
                Key32 fileId{};
                {
                    std::lock_guard<std::mutex> lk(stateMu_);
                    for (auto& t : state_.transfers)
                        if (t.id == id) {
                            peerId = t.peerId;
                            channelId = t.channelId;
                            fileId = t.fileId;
                            break;
                        }
                }
                if (peerId.empty()) continue;
                FileEntry entry;
                bool haveEntry = false;
                {
                    std::lock_guard<std::mutex> lk(stateMu_);
                    auto pit = state_.peers.find(peerId);
                    if (pit != state_.peers.end()) {
                        if (channelId.empty()) {
                            for (auto& f : pit->second.files)
                                if (std::memcmp(f.id.data(), fileId.data(), 32) == 0) {
                                    entry = f; haveEntry = true; break;
                                }
                        } else {
                            auto cit = pit->second.channelFiles.find(channelId);
                            if (cit != pit->second.channelFiles.end())
                                for (auto& f : cit->second.files)
                                    if (std::memcmp(f.id.data(), fileId.data(), 32) == 0) {
                                        entry = f; haveEntry = true; break;
                                    }
                        }
                    }
                }
                if (haveEntry) {
                    beginDownload(peerId, channelId, entry, id);
                    ++started;
                }
            }
            if (started == 0) pushToast("No failed downloads can be resumed right now");
            break;
        }
        case Command::RequestChannelFiles: {
            std::vector<std::string> targets;
            {
                std::lock_guard<std::mutex> lk(stateMu_);
                auto* ch = findChannelLocked(cmd.a);
                if (ch && ch->joined) {
                    auto addTarget = [&](const std::string& pid) {
                        if (pid == selfIdHex()) return;
                        auto pit = state_.peers.find(pid);
                        if (pit == state_.peers.end()) return;
                        auto cit = pit->second.channelFiles.find(cmd.a);
                        // Only ask peers that reported files and still need
                        // their full index. Re-asking peers with no files (or
                        // an already loaded index) resets the display and
                        // makes file lists flicker.
                        if (cit == pit->second.channelFiles.end() ||
                            !cit->second.haveSummary)
                            return;
                        if (!cit->second.stale &&
                            (cit->second.haveIndex || cit->second.count == 0))
                            return;
                        if (std::find(targets.begin(), targets.end(), pid) == targets.end())
                            targets.push_back(pid);
                    };
                    for (auto& key : ch->roster.members)
                        addTarget(channelIdHex(key));
                    // Public-channel rosters can be stale. Ask every connected
                    // peer that reported files; they still verify membership.
                    if (!ch->manifest.isPrivate) {
                        for (auto& [pid, peer] : state_.peers) {
                            if (peer.online || peer.route != RouteKind::Offline)
                                addTarget(pid);
                        }
                    }
                }
            }
            Writer w = message(Msg::ChannelFileIndexReq);
            writeKey32(w, channelKeyFromHex(cmd.a));
            auto inner = w.take();
            for (auto& pid : targets) sendToPeer(pid, inner);
            break;
        }
        case Command::SearchChannelFiles: {
            std::vector<std::string> targets;
            uint64_t searchId = 0;
            bool meshSearch = false;
            Key32 meshKey{};
            {
                std::lock_guard<std::mutex> lk(stateMu_);
                auto* ch = findChannelLocked(cmd.a);
                if (ch && ch->joined) {
                    ch->fileSearchQuery = cmd.b;
                    ch->fileSearchResults.clear();
                    ch->fileSearchStarted = nowMs();
                    searchId = nextFileSearchId_++;
                    ch->fileSearchId = searchId;
                    auto mit = meshRooms_.find(cmd.a);
                    bool keyReady = ch->meshKeyValid || isBuiltinChannel(ch->manifest.id);
                    meshSearch = keyReady && mit != meshRooms_.end() && mit->second->active;
                    if (keyReady)
                        meshKey = ch->meshKeyValid ? ch->meshKey : deriveChannelKey(ch->manifest.id);
                    if (!meshSearch) {
                        for (auto& key : ch->roster.members) {
                            std::string pid = channelIdHex(key);
                            if (pid == selfIdHex()) continue;
                            auto pit = state_.peers.find(pid);
                            if (pit != state_.peers.end() &&
                                (pit->second.online || pit->second.route != RouteKind::Offline))
                                targets.push_back(pid);
                        }
                    }
                }
            }
            if (searchId == 0) break;
            if (meshSearch) {
                Writer q;
                q.str(cmd.b);
                auto cipher = sealChannelPayload(meshKey, q.take());
                if (cipher.empty()) break;
                Conn* bc = nullptr;
                for (auto& [fd, conn] : conns_)
                    if (conn->kind == Conn::Bootstrap && conn->registered) bc = conn.get();
                if (!bc) break;
                Writer w = message(Msg::MeshSearchReq);
                writeKey32(w, channelKeyFromHex(cmd.a));
                w.u64(searchId);
                w.bytes(cipher);
                sendPayload(*bc, w.take());
                break;
            }
            Writer w = message(Msg::ChannelFileSearchReq);
            writeKey32(w, channelKeyFromHex(cmd.a));
            w.u64(searchId);
            w.str(cmd.b);
            auto inner = w.take();
            for (auto& pid : targets) sendToPeer(pid, inner);
            break;
        }
        case Command::SetChannelShare: {
            const std::string channelId = cmd.a;
            if (cmd.b.empty()) {
                channelShares_.erase(channelId);
            } else {
                ChannelShare cs;
                cs.root = cmd.b;
                cs.index.scan(cs.root);
                channelShares_[channelId] = std::move(cs);
            }
            saveChannelShares();
            updateSharedTotals();
            {
                std::lock_guard<std::mutex> lk(stateMu_);
                if (cmd.b.empty()) state_.channelShareRoots.erase(channelId);
                else state_.channelShareRoots[channelId] = cmd.b;
            }
            std::vector<std::string> targets;
            {
                std::lock_guard<std::mutex> lk(stateMu_);
                for (auto& [pid, p] : state_.peers)
                    if (p.online || p.route != RouteKind::Offline) targets.push_back(pid);
            }
            for (auto& pid : targets) {
                if (cmd.b.empty()) sendChannelFileSummary(pid, channelId);
                else sendChannelFileSummaries(pid);
            }
            pushToast(cmd.b.empty() ? "Channel share cleared" : "Channel share updated");
            break;
        }
        case Command::RescanChannelShare: {
            auto it = channelShares_.find(cmd.a);
            if (it != channelShares_.end()) {
                it->second.index.scan(it->second.root);
                std::vector<std::string> targets;
                {
                    std::lock_guard<std::mutex> lk(stateMu_);
                    for (auto& [pid, p] : state_.peers)
                        if (p.online || p.route != RouteKind::Offline) targets.push_back(pid);
                }
                for (auto& pid : targets) sendChannelFileSummaries(pid);
                updateSharedTotals();
                pushToast("Rescanned channel share (" +
                          std::to_string(it->second.index.files.size()) + " files)");
            }
            break;
        }
        case Command::Nick: {
            if (!cfg_.accountId.empty()) {
                pushToast("Account handles are fixed; local nickname changes are disabled.");
                break;
            }
            std::string nick = cmd.a.substr(0, 40);
            if (nick.empty()) break;
            cfg_.nickname = nick;
            identity_.nickname = nick;
            {
                std::lock_guard<std::mutex> lk(stateMu_);
                state_.nickname = nick;
            }
            for (auto& [id, r] : routes_) {
                if (r.ready) sendPresence(id);
            }
            // Persist the nickname next to the identity.
            if (!cfg_.configDir.empty()) {
                std::string path = cfg_.configDir + "/nickname";
                FILE* f = fopen(path.c_str(), "w");
                if (f) { fprintf(f, "%s\n", nick.c_str()); fclose(f); }
            }
            sendRegister();
            pushToast("Nickname changed to @" + nick);
            break;
        }
        case Command::Rescan: {
            if (!cfg_.accountId.empty()) {
                size_t total = 0;
                for (auto& [id, share] : channelShares_) {
                    share.index.scan(share.root);
                    total += share.index.files.size();
                }
                updateSharedTotals();
                std::vector<std::string> targets;
                {
                    std::lock_guard<std::mutex> lk(stateMu_);
                    for (auto& [pid, p] : state_.peers)
                        if (p.online || p.route != RouteKind::Offline) targets.push_back(pid);
                }
                for (auto& pid : targets) sendChannelFileSummaries(pid);
                pushToast("Rescanned channel shares (" + std::to_string(total) + " files)");
                break;
            }
            shared_.scan(cfg_.shareDir);
            {
                std::lock_guard<std::mutex> lk(stateMu_);
                state_.sharedCount = shared_.files.size();
                state_.sharedBytes = shared_.totalBytes;
            }
            for (auto& [id, r] : routes_) if (r.ready) sendFileIndex(id);
            pushToast("Rescanned " + cfg_.shareDir + " (" +
                      std::to_string(shared_.files.size()) + " files)");
            break;
        }
        case Command::ForceRelay: {
            cfg_.forceRelay = cmd.flag;
            {
                std::lock_guard<std::mutex> lk(stateMu_);
                state_.forceRelay = cmd.flag;
            }
            relayTried_.clear();
            relayAttempt_.clear();
            pushToast(cmd.flag ? "Relay-only mode enabled" : "Direct P2P enabled");
            if (cmd.flag) {
                for (auto& [id, p] : state_.peers) {
                    if (p.listed) wanted_.insert(id);
                }
                // Drop direct links when forcing relays.
                std::vector<uint64_t> toClose;
                for (auto& [id, ch] : channels_)
                    if (ch->direct && ch->secure) toClose.push_back(id);
                for (uint64_t id : toClose) closeChannel(id, true, "relay-only mode");
            }
            break;
        }
        case Command::Reconnect: {
            std::vector<int> boot;
            for (auto& [fd, c] : conns_)
                if (c->kind == Conn::Bootstrap) boot.push_back(fd);
            for (int fd : boot) requestCloseConn(fd);
            bootstrapAttempts_ = 0;
            bootstrapRetryAt_ = nowMs();
            pushToast("Reconnecting to bootstrap...");
            break;
        }
        case Command::ClearDone: {
            std::vector<uint64_t> removed;
            {
                std::lock_guard<std::mutex> lk(stateMu_);
                for (auto& t : state_.transfers)
                    if (!t.active) removed.push_back(t.id);
                state_.transfers.erase(
                    std::remove_if(state_.transfers.begin(), state_.transfers.end(),
                                   [](const NetTransfer& t) { return !t.active; }),
                    state_.transfers.end());
            }
            for (uint64_t id : removed) resumeDownloads_.erase(id);
            break;
        }
        case Command::DismissPeer: {
            std::lock_guard<std::mutex> lk(stateMu_);
            state_.peers.erase(cmd.a);
            break;
        }
        }
    }
}

void NetworkClient::tick(uint64_t now) {
    // Bootstrap reconnection.
    if (bootstrapRetryAt_ <= now) {
        bool haveBootstrap = false;
        for (auto& [fd, c] : conns_)
            if ((c->kind == Conn::Bootstrap || c->kind == Conn::PendingBootstrap) && !c->closing)
                haveBootstrap = true;
        if (!haveBootstrap) connectBootstrap(now);
    }

    // Connection timeouts.
    for (auto& [fd, c] : conns_) {
        if (c->closing) continue;
        if ((c->kind == Conn::PendingDirect || c->kind == Conn::PendingBootstrap) &&
            now > c->connectStart && now - c->connectStart > 5000) {
            logWarn("connect timeout to %s:%u", c->host.c_str(), unsigned(c->port));
            c->closing = true;
        }
        if ((c->kind == Conn::DirectIn || c->kind == Conn::DirectOut) &&
            now - c->lastRecv > 180000) {
            c->closing = true;
        }
        // The bootstrap sends a ping and peer list regularly. If that stops,
        // force a fresh TLS connection rather than trusting a stale socket.
        if (c->kind == Conn::Bootstrap && c->registered &&
            now - c->lastRecv > 45000) {
            logWarn("bootstrap idle timeout");
            c->closing = true;
        }
    }

    // Handshake timeouts.
    {
        std::vector<uint64_t> dead;
        for (auto& [id, ch] : channels_)
            if (!ch->secure && now - ch->created > 12000) dead.push_back(id);
        for (uint64_t id : dead) closeChannel(id, true, "handshake timeout");
    }

    // Relay open timeouts.
    {
        std::vector<std::pair<int, uint64_t>> expired;
        for (auto& [k, p] : pendingOpens_)
            if (now - p.created > 9000) expired.push_back(k);
        for (auto& k : expired) {
            auto it = pendingOpens_.find(k);
            if (it == pendingOpens_.end()) continue;
            std::string target = it->second.targetId;
            pendingOpens_.erase(it);
            relayAttempt_.erase(target);
            pushToast("Relay to " + shortId(target, 4, 4) + " failed, retrying...");
            wanted_.insert(target);
        }
    }

    // Try to satisfy peers we owe traffic to.
    std::vector<std::string> wanted(wanted_.begin(), wanted_.end());
    for (auto& id : wanted) {
        if (id == identity_.idHex()) { wanted_.erase(id); continue; }
        if (!selectedPeers_.count(id) && !onDemandPeers_.count(id)) {
            wanted_.erase(id);
            continue;
        }
        if (routes_.count(id)) { wanted_.erase(id); continue; }
        auto pit = state_.peers.find(id);
        if (pit == state_.peers.end()) { wanted_.erase(id); continue; }
        const PeerInfo info = [&] {
            PeerInfo p;
            p.id = pit->second.id;
            p.nickname = pit->second.nickname;
            p.host = pit->second.host;
            p.port = pit->second.port;
            p.relayCapable = pit->second.relayCapable;
            return p;
        }();

        auto& disc = discovery_[id];
        if (!cfg_.forceRelay && !disc.connecting) {
            startDirectConnect(id, info, now);
        }
        bool relayTime =
            (cfg_.forceRelay ||
             (noDirectIds_.count(id) && now >= disc.nextAttempt) ||
             (disc.attempts >= 1 && !disc.connecting && now >= disc.nextAttempt)) &&
            !peerChannelActive(id);
        if (relayTime) {
            bool opening = false;
            for (auto& [k, p] : pendingOpens_)
                if (p.targetId == id) opening = true;
            if (opening) continue;
            openRelay(id, now);
        }
    }

    {
        std::vector<std::string> offerPeers;
        {
            std::lock_guard<std::mutex> lk(stateMu_);
            for (auto& [id, p] : state_.peers) {
                if (p.listed && id != identity_.idHex()) offerPeers.push_back(id);
            }
        }
        for (auto& id : offerPeers) maybeStartRtcOffer(id, now);
    }
    sweepWebRtc(now);

    maybeRetryPendingPublicCreates(now);
    retryPendingChannelJoins(now);

    if (now - lastMeshPresence_ > 5000) {
        lastMeshPresence_ = now;
        std::vector<std::string> ids;
        {
            std::lock_guard<std::mutex> lk(stateMu_);
            for (auto& ch : state_.channels)
                if (ch.joined) ids.push_back(channelIdHex(ch.manifest.id));
        }
        for (auto& id : ids) sendMeshPresence(id);
    }
    if (now - lastMeshPeers_ > 10000) {
        lastMeshPeers_ = now;
        std::vector<std::string> ids;
        {
            std::lock_guard<std::mutex> lk(stateMu_);
            for (auto& ch : state_.channels)
                if (ch.joined) ids.push_back(channelIdHex(ch.manifest.id));
        }
        for (auto& id : ids) requestMeshPeers(id);
    }

    pumpUploads(now);
    processDownloadQueue();
    flushPeerQueues();
    pumpPings(now);
    drainHostedEvents();
    updateHostedModes(now);
    updateMeshModes(now);
    updateMeshAntiEntropy(now);

    // Mark offline peers that are no longer in the directory and have no route.
    if (now - lastPeerListRefresh_ > 5000) {
        lastPeerListRefresh_ = now;
        std::lock_guard<std::mutex> lk(stateMu_);
        for (auto& [id, p] : state_.peers) {
            if (!p.listed && !routes_.count(id)) {
                p.online = false;
                p.route = RouteKind::Offline;
            }
        }
    }
}

void NetworkClient::updateMeshModes(uint64_t now) {
    MeshConfig mc;
    mc.ttl = cfg_.meshTtl;
    mc.fanout = cfg_.meshFanout;

    struct Decision {
        std::string id;
        std::vector<Key32> neighbors;
    };
    std::vector<Decision> decisions;

    {
        std::lock_guard<std::mutex> lk(stateMu_);
        std::string self = identity_.idHex();

        auto pauseRoom = [&](const std::string& roomId) {
            for (auto& c : state_.channels) {
                if (channelIdHex(c.manifest.id) != roomId) continue;
                c.meshActive = false;
                c.meshPaused = true;
                break;
            }
            auto mit = meshRooms_.find(roomId);
            if (mit != meshRooms_.end()) {
                mit->second->active = false;
                mit->second->room.setNeighbors({});
            }
        };

        for (auto& ch : state_.channels) {
            if (!ch.joined) continue;
            std::string id = channelIdHex(ch.manifest.id);
            std::vector<Key32> onlineMembers;
            for (auto& key : ch.roster.members) {
                std::string pid = channelIdHex(key);
                if (pid == self) continue;
                auto pit = state_.peers.find(pid);
                if (pit != state_.peers.end() &&
                    (pit->second.online || pit->second.route != RouteKind::Offline))
                    onlineMembers.push_back(key);
            }
            auto mpIt = meshPeers_.find(id);
            if (mpIt != meshPeers_.end()) {
                for (auto& key : mpIt->second) {
                    if (std::memcmp(key.data(), identity_.pk.data(), 32) == 0) continue;
                    if (std::find_if(onlineMembers.begin(), onlineMembers.end(), [&](const Key32& k) {
                            return std::memcmp(k.data(), key.data(), 32) == 0;
                        }) != onlineMembers.end()) continue;
                    std::string pid = channelIdHex(key);
                    auto pit = state_.peers.find(pid);
                    if (pit != state_.peers.end() &&
                        (pit->second.online || pit->second.route != RouteKind::Offline))
                        onlineMembers.push_back(key);
                }
            }

            if (hostedRooms_.count(id) || ch.hostedConnecting) {
                ch.meshActive = false;
                ch.meshPaused = false;
                auto oit = std::find(activeMeshRooms_.begin(), activeMeshRooms_.end(), id);
                if (oit != activeMeshRooms_.end()) activeMeshRooms_.erase(oit);
                auto mit = meshRooms_.find(id);
                if (mit != meshRooms_.end()) {
                    mit->second->active = false;
                    mit->second->room.setNeighbors({});
                }
                continue;
            }
            bool keyReady = ch.meshKeyValid || isBuiltinChannel(ch.manifest.id);
            bool eligible = keyReady && onlineMembers.size() >= cfg_.meshEnter;
            bool below = onlineMembers.size() <= cfg_.meshLeave;
            bool inOrder = std::find(activeMeshRooms_.begin(), activeMeshRooms_.end(), id) !=
                           activeMeshRooms_.end();

            if (ch.meshActive && below) {
                ch.meshActive = false;
                ch.meshPaused = false;
                auto oit = std::find(activeMeshRooms_.begin(), activeMeshRooms_.end(), id);
                if (oit != activeMeshRooms_.end()) activeMeshRooms_.erase(oit);
                auto mit = meshRooms_.find(id);
                if (mit != meshRooms_.end()) {
                    mit->second->active = false;
                    mit->second->room.setNeighbors({});
                }
                inOrder = false;
            } else if (!ch.meshActive && below) {
                ch.meshPaused = false;
            }

            // Auto-activate an eligible room unless it was explicitly paused.
            if (!ch.meshActive && eligible && !ch.meshPaused) {
                ch.meshActive = true;
                if (!inOrder) activeMeshRooms_.push_back(id);
                while (activeMeshRooms_.size() > 4) {
                    std::string oldest = activeMeshRooms_.front();
                    activeMeshRooms_.pop_front();
                    if (oldest != id) pauseRoom(oldest);
                }
                inOrder = true;
            } else if (ch.meshActive && !inOrder) {
                activeMeshRooms_.push_back(id);
            }

            if (!ch.meshActive) continue;

            std::vector<Key32> candidates;
            for (auto& key : onlineMembers) {
                if (selectedPeers_.count(channelIdHex(key))) candidates.push_back(key);
            }
            auto mit = meshRooms_.find(id);
            if (mit == meshRooms_.end()) {
                auto cm = std::make_unique<ChannelMesh>(ch.manifest.id, identity_.pk, mc);
                mit = meshRooms_.emplace(id, std::move(cm)).first;
            }
            auto& cm = *mit->second;
            if (!cm.active) {
                cm.active = true;
                cm.lastRefresh = 0;
            }
            bool refresh = now - cm.lastRefresh > 10000 || cm.room.neighbors().empty();
            if (refresh) {
                cm.lastRefresh = now;
                decisions.push_back({id, cm.room.selectNeighbors(candidates, cfg_.meshDegree)});
            }
            if (ch.meshPaused) ch.meshPaused = false;
        }
    }

    for (auto& d : decisions) {
        auto mit = meshRooms_.find(d.id);
        if (mit == meshRooms_.end()) continue;
        mit->second->room.setNeighbors(d.neighbors);
        for (auto& n : d.neighbors) wanted_.insert(channelIdHex(n));
    }
}


void NetworkClient::addSystemMessage(const std::string& channelId, const std::string& text) {
    std::lock_guard<std::mutex> lk(stateMu_);
    auto* ch = findChannelLocked(channelId);
    if (!ch || !ch->joined) return;
    ChatMessage m;
    m.id = randomHex(8);
    m.channelId = channelId;
    m.senderName = "system";
    m.text = text;
    m.ts = nowMs();
    m.system = true;
    ch->messages.push_back(std::move(m));
    if (ch->messages.size() > 1000)
        ch->messages.erase(ch->messages.begin(), ch->messages.begin() + (ch->messages.size() - 1000));
}

void NetworkClient::stopHostedRoom(const std::string& channelId, const std::string& reason,
                                   bool system) {
    std::unique_ptr<HostedRoomClient> doomed;
    bool wasActive = false;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto hit = hostedRooms_.find(channelId);
        if (hit != hostedRooms_.end()) {
            doomed = std::move(hit->second);
            hostedRooms_.erase(hit);
        }
        if (auto* ch = findChannelLocked(channelId)) {
            wasActive = ch->hostedActive;
            ch->hostedActive = false;
            ch->hostedConnecting = false;
            ch->hostedOnline = 0;
            if (!reason.empty()) ch->hostedError = reason;
        }
    }
    if (doomed) doomed->stop();
    if (system && wasActive)
        addSystemMessage(channelId, reason.empty() ? "Returned to P2P." : reason);
}

void NetworkClient::updateHostedModes(uint64_t now) {
    if (cfg_.accountId.empty() || cfg_.hostedRoomUrl.empty()) return;
    struct Start {
        std::string channelId;
    };
    std::vector<Start> starts;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        for (auto& ch : state_.channels) {
            if (!ch.joined || ch.manifest.isPrivate) continue;
            std::string id = channelIdHex(ch.manifest.id);
            if (hostedRooms_.count(id)) continue;
            auto rit = hostedRetryAt_.find(id);
            if (rit != hostedRetryAt_.end() && now < rit->second) continue;
            // The hub owns transport mode. We keep a lightweight control/data
            // connection for every account-bound public room, even while P2P.
            if (!ch.meshKeyValid && !isBuiltinChannel(ch.manifest.id)) continue;
            starts.push_back({id});
        }
    }
    for (auto& s : starts) {
        std::string err;
        std::string manifestHex;
        {
            std::lock_guard<std::mutex> lk(stateMu_);
            if (auto* ch = findChannelLocked(s.channelId))
                manifestHex = hexEncode(encodeChannelManifest(ch->manifest));
        }
        auto room = std::make_unique<HostedRoomClient>(
            cfg_.hostedRoomUrl, s.channelId, identity_, cfg_.accountId,
            cfg_.accountDeviceId, cfg_.accountDeviceCert, manifestHex);
        if (!room->start(err)) {
            std::lock_guard<std::mutex> lk(stateMu_);
            if (auto* ch = findChannelLocked(s.channelId)) ch->hostedError = err;
            hostedRetryAt_[s.channelId] = now + 3000;
            continue;
        }
        {
            std::lock_guard<std::mutex> lk(stateMu_);
            if (auto* ch = findChannelLocked(s.channelId)) {
                ch->hostedConnecting = true;
                ch->hostedError.clear();
            }
            hostedRooms_[s.channelId] = std::move(room);
            hostedRetryAt_.erase(s.channelId);
        }
    }
}

void NetworkClient::drainHostedEvents() {
    if (hostedRooms_.empty()) return;
    struct Incoming {
        std::string channelId;
        HostedRoomClient::Event event;
    };
    std::vector<Incoming> events;
    for (auto& [id, room] : hostedRooms_) {
        for (auto& ev : room->drainEvents()) events.push_back({id, std::move(ev)});
    }
    for (auto& in : events) {
        auto& ev = in.event;
        if (ev.type == HostedRoomClient::EventType::State) {
            bool wasActive = false;
            bool promoted = false;
            bool demoted = false;
            int online = ev.online;
            {
                std::lock_guard<std::mutex> lk(stateMu_);
                auto* ch = findChannelLocked(in.channelId);
                if (!ch) continue;
                if (ev.sequence < ch->hostedSequence) continue;
                wasActive = ch->hostedActive;
                Key32 base = ch->meshKeyValid ? ch->meshKey : deriveChannelKey(ch->manifest.id);
                ch->hostedConnecting = false;
                ch->hostedOnline = ev.online;
                ch->hostedSequence = ev.sequence;
                ch->hostedEpoch = ev.epoch;
                ch->hostedSalt = ev.salt;
                ch->hostedActive = ev.mode == "hosted";
                ch->hostedKeyValid = false;
                if (ch->hostedActive && !ev.salt.empty()) {
                    ch->hostedKey = deriveHostedEpochKey(base, ev.epoch, ev.salt);
                    ch->hostedKeyValid = true;
                }
                ch->hostedError.clear();
                promoted = ch->hostedActive && !wasActive;
                demoted = !ch->hostedActive && wasActive;
            }
            if (promoted)
                addSystemMessage(in.channelId, "Promoted to a hosted room (" +
                                                   std::to_string(online) + " online).");
            else if (demoted)
                addSystemMessage(in.channelId, "Returned to P2P.");
        } else if (ev.type == HostedRoomClient::EventType::Chat) {
            Key32 base{};
            {
                std::lock_guard<std::mutex> lk(stateMu_);
                auto* ch = findChannelLocked(in.channelId);
                if (!ch) continue;
                base = ch->meshKeyValid ? ch->meshKey : deriveChannelKey(ch->manifest.id);
            }
            Key32 key = deriveHostedEpochKey(base, ev.chatEpoch, ev.chatSalt);
            auto plain = openChannelPayload(key, ev.sealed);
            if (!plain) continue;
            Reader r(*plain);
            if (r.u16() != uint16_t(Msg::ChannelChat)) continue;
            Key32 cid = readKey32(r);
            if (!r.ok() || channelIdHex(cid) != in.channelId) continue;
            deliverChannelChatBody(cid, ev.senderId, r);
        } else if (ev.type == HostedRoomClient::EventType::Closed ||
                   ev.type == HostedRoomClient::EventType::Error) {
            std::string reason = ev.error.empty() ? "Room control closed; using P2P."
                                                  : ev.error + " (using P2P)";
            stopHostedRoom(in.channelId, reason, true);
            hostedRetryAt_[in.channelId] = nowMs() + 3000;
        }
    }
}

void NetworkClient::updateMeshAntiEntropy(uint64_t now) {
    struct Work {
        std::string peerId;
        std::string channelId;
    };
    std::vector<Work> work;
    for (auto& [id, cm] : meshRooms_) {
        if (!cm->active) continue;
        if (now - cm->lastAntiEntropy < 5000) continue;
        if (cm->room.neighbors().empty()) continue;
        cm->lastAntiEntropy = now;
        const Key32& peer = *cm->room.neighbors().begin();
        work.push_back({hexEncode(peer.data(), peer.size()), id});
    }
    for (auto& w : work) sendMeshDigest(w.peerId, w.channelId);
}

void NetworkClient::sendMeshDigest(const std::string& peerId,
                                   const std::string& channelIdHex) {
    auto it = meshRooms_.find(channelIdHex);
    if (it == meshRooms_.end() || !it->second->active) return;
    auto ids = it->second->room.recentIds(128);
    if (ids.empty()) return;
    Writer w = message(Msg::MeshDigest);
    writeKey32(w, channelKeyFromHex(channelIdHex));
    w.u16(uint16_t(ids.size()));
    for (auto& id : ids) writeKey32(w, id);
    sendToPeer(peerId, w.take());
}

void NetworkClient::sendMeshWant(const std::string& peerId, const std::string& channelIdHex,
                                 const std::vector<Key32>& ids) {
    if (ids.empty()) return;
    Writer w = message(Msg::MeshWant);
    writeKey32(w, channelKeyFromHex(channelIdHex));
    w.u16(uint16_t(ids.size()));
    for (auto& id : ids) writeKey32(w, id);
    sendToPeer(peerId, w.take());
}

void NetworkClient::handleMeshDigest(Channel& ch, Reader& r) {
    Key32 cid = readKey32(r);
    uint16_t count = r.u16();
    std::vector<Key32> ids;
    ids.reserve(count);
    for (uint16_t i = 0; i < count; ++i) ids.push_back(readKey32(r));
    if (!r.ok()) return;
    std::string id = idHexOf(cid);
    auto it = meshRooms_.find(id);
    if (it == meshRooms_.end() || !it->second->active) return;
    auto missing = it->second->room.missingIds(ids);
    sendMeshWant(ch.peerId, id, missing);
}

void NetworkClient::handleMeshWant(Channel& ch, Reader& r) {
    Key32 cid = readKey32(r);
    uint16_t count = r.u16();
    std::vector<Key32> ids;
    ids.reserve(count);
    for (uint16_t i = 0; i < count; ++i) ids.push_back(readKey32(r));
    if (!r.ok()) return;
    std::string id = idHexOf(cid);
    auto it = meshRooms_.find(id);
    if (it == meshRooms_.end() || !it->second->active) return;
    for (auto& mid : ids) {
        const MeshMessage* msg = it->second->room.findRecent(mid);
        if (!msg) continue;
        MeshMessage copy = *msg;
        copy.ttl = 0;
        auto encoded = encodeMeshMessage(copy);
        Writer w = message(Msg::MeshChat);
        w.bytes(encoded);
        sendToPeer(ch.peerId, w.take());
    }
}

void NetworkClient::pumpPings(uint64_t now) {
    if (now - lastPing_ < 3000) return;
    lastPing_ = now;
    for (auto& [id, r] : routes_) {
        if (!r.ready) continue;
        Writer w = message(Msg::PingSec);
        w.u64(now);
        sendToPeer(id, w.take());
    }
}

// ---------------------------------------------------------------------------
// Socket plumbing
// ---------------------------------------------------------------------------

NetworkClient::Conn* NetworkClient::addConn(int fd, Conn::Kind kind) {
    auto c = std::make_unique<Conn>();
    c->fd = fd;
    c->kind = kind;
    c->lastRecv = nowMs();
    c->connectStart = nowMs();
    Conn* p = c.get();
    conns_[fd] = std::move(c);
    return p;
}

NetworkClient::Conn* NetworkClient::connByFd(int fd) {
    auto it = conns_.find(fd);
    return it == conns_.end() ? nullptr : it->second.get();
}

NetworkClient::Channel* NetworkClient::channelById(uint64_t id) {
    auto it = channels_.find(id);
    return it == channels_.end() ? nullptr : it->second.get();
}

void NetworkClient::requestCloseConn(int fd) {
    auto it = conns_.find(fd);
    if (it != conns_.end()) it->second->closing = true;
}

void NetworkClient::appendConn(Conn& c, const std::vector<uint8_t>& frame) {
    if (c.closing) return;
    if (c.out.size() + frame.size() > 256ull * 1024 * 1024) {
        logWarn("outbound queue overflow, closing connection");
        c.closing = true;
        return;
    }
    c.out.insert(c.out.end(), frame.begin(), frame.end());
}

bool NetworkClient::sendPayload(Conn& c, const std::vector<uint8_t>& payload) {
    if (c.closing) return false;
    appendConn(c, makeFrame(payload));
    return !c.closing;
}

void NetworkClient::flushConn(Conn& c) {
    while (!c.out.empty()) {
        ssize_t n = -1;
        if (c.tls) {
            int wrote = SSL_write(c.tls, c.out.data(), int(std::min<size_t>(c.out.size(), 1u << 20)));
            if (wrote > 0) {
                n = wrote;
            } else {
                int e = SSL_get_error(c.tls, wrote);
                if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) return;
                c.closing = true;
                return;
            }
        } else {
            n = send((SOCKET)c.fd, (const char*)c.out.data(), int(c.out.size()), 0);
            if (n < 0 && socketWouldBlock(socketLastError())) return;
            if (n <= 0) {
                c.closing = true;
                return;
            }
        }
        if (n > 0) c.out.erase(c.out.begin(), c.out.begin() + n);
    }
}

void NetworkClient::reapClosed() {
    std::vector<int> dead;
    for (auto& [fd, c] : conns_)
        if (c->closing) dead.push_back(fd);

    for (int fd : dead) {
        auto it = conns_.find(fd);
        if (it == conns_.end()) continue;
        Conn& c = *it->second;

        // Circuits carried by this connection.
        std::vector<uint64_t> circuits;
        for (auto& [k, chId] : circuitIndex_)
            if (k.first == fd) circuits.push_back(chId);
        for (uint64_t chId : circuits) closeChannel(chId, false, "carrier closed");

        // Pending opens on this carrier.
        for (auto pit = pendingOpens_.begin(); pit != pendingOpens_.end();) {
            if (pit->first.first == fd) pit = pendingOpens_.erase(pit);
            else ++pit;
        }

        // If we were relaying for someone, tell the other side.
        std::vector<std::pair<int, uint64_t>> relayKeys;
        for (auto& [k, other] : relayMap_)
            if (k.first == fd) relayKeys.push_back(k);
        for (auto& k : relayKeys) {
            auto mit = relayMap_.find(k);
            if (mit == relayMap_.end()) continue;
            int other = mit->second;
            relayMap_.erase(mit);
            relayMap_.erase({other, k.second});
            Conn* oc = connByFd(other);
            if (oc) sendRelayClosed(other, k.second);
        }

        if (c.channelId) closeChannel(c.channelId, false, "connection closed");

        bool wasBootstrap = c.kind == Conn::Bootstrap;
        if (wasBootstrap) {
            std::lock_guard<std::mutex> lk(stateMu_);
            state_.bootstrapOnline = false;
        }
        if (c.kind == Conn::PendingBootstrap) {
            bootstrapAttempts_++;
            uint64_t backoff = std::min<uint64_t>(5000, 500ull << std::min(bootstrapAttempts_, 4));
            bootstrapRetryAt_ = nowMs() + backoff;
        }
        if (c.kind == Conn::PendingDirect) {
            auto& d = discovery_[c.expectedPeer];
            d.connecting = false;
            d.attempts++;
            uint64_t backoff = std::min<uint64_t>(20000, 1000ull << std::min(d.attempts, 4));
            d.nextAttempt = nowMs() + backoff;
            if (d.attempts >= 2) wanted_.insert(c.expectedPeer);
            std::lock_guard<std::mutex> lk(stateMu_);
            auto pit = state_.peers.find(c.expectedPeer);
            if (pit != state_.peers.end() && !routes_.count(c.expectedPeer)) {
                pit->second.route = RouteKind::Connecting;
            }
        }
        closeSocket(fd);
        conns_.erase(it);
        if (wasBootstrap) pushToast("Disconnected from bootstrap.");
    }
}

void NetworkClient::closeAll() {
    for (auto& [fd, c] : conns_) if (fd >= 0) closeSocket(fd);
    conns_.clear();
}

// ---------------------------------------------------------------------------
// Bootstrap link
// ---------------------------------------------------------------------------

bool NetworkClient::finishBootstrapTls(Conn& c, std::string& err) {
    if (!tlsCtx_) {
        err = "TLS context is not initialized";
        return false;
    }
    SSL* ssl = SSL_new(tlsCtx_);
    if (!ssl) {
        err = "could not create TLS session";
        return false;
    }
    if (SSL_set_fd(ssl, c.fd) != 1) {
        SSL_free(ssl);
        err = "could not attach TLS to bootstrap socket";
        return false;
    }
    SSL_set_tlsext_host_name(ssl, cfg_.bootstrapHost.c_str());
    in_addr v4{};
    in6_addr v6{};
    if (inet_pton(AF_INET, cfg_.bootstrapHost.c_str(), &v4) == 1 ||
        inet_pton(AF_INET6, cfg_.bootstrapHost.c_str(), &v6) == 1) {
        X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl), cfg_.bootstrapHost.c_str());
    } else {
        X509_VERIFY_PARAM_set1_host(SSL_get0_param(ssl), cfg_.bootstrapHost.c_str(), 0);
    }

    setBlocking(c.fd);
#ifdef _WIN32
    DWORD timeout = 10000;
    setsockopt((SOCKET)c.fd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof timeout);
    setsockopt((SOCKET)c.fd, SOL_SOCKET, SO_SNDTIMEO, (const char*)&timeout, sizeof timeout);
#else
    struct timeval tv {};
    tv.tv_sec = 10;
    setsockopt(c.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(c.fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
#endif
#ifdef _WIN32
    WSASetLastError(0);
#else
    errno = 0;
#endif
    int rc = SSL_connect(ssl);
    int sslErr = SSL_get_error(ssl, rc);
#ifdef _WIN32
    int sockErr = WSAGetLastError();
#else
    int sockErr = errno;
#endif
    setNonBlocking(c.fd);
#ifdef _WIN32
    timeout = 0;
    setsockopt((SOCKET)c.fd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof timeout);
    setsockopt((SOCKET)c.fd, SOL_SOCKET, SO_SNDTIMEO, (const char*)&timeout, sizeof timeout);
#else
    tv = {};
    setsockopt(c.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(c.fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
#endif
    if (rc != 1) {
        unsigned long code = ERR_get_error();
        char buf[256] = {0};
        if (code) ERR_error_string_n(code, buf, sizeof buf);
        long verify = SSL_get_verify_result(ssl);
        err = std::string("bootstrap TLS handshake failed");
        if (verify != X509_V_OK) {
            err += std::string(": certificate verify: ") +
                   X509_verify_cert_error_string(verify);
        } else if (buf[0]) {
            err += std::string(": ") + buf;
        } else {
            err += " (SSL error " + std::to_string(sslErr);
            if (sslErr == SSL_ERROR_SYSCALL && sockErr != 0) {
                err += ", socket error " + std::to_string(sockErr);
            } else if (sslErr == SSL_ERROR_SYSCALL) {
                err += ", unexpected EOF";
            }
            err += ")";
        }
        SSL_free(ssl);
        return false;
    }
    c.tls = ssl;
    return true;
}

void NetworkClient::connectBootstrap(uint64_t now) {
    std::string err;
    uint16_t port = cfg_.bootstrapPort;
    if (cfg_.bootstrapFallbackPort && !usingBootstrapFallback_ && bootstrapAttempts_ >= 3) {
        usingBootstrapFallback_ = true;
        logWarn("bootstrap port %u unavailable; trying fallback port %u",
                unsigned(cfg_.bootstrapPort), unsigned(cfg_.bootstrapFallbackPort));
    }
    if (usingBootstrapFallback_) port = cfg_.bootstrapFallbackPort;
    int fd = startConnect(cfg_.bootstrapHost, port, err);
    if (fd < 0) {
        bootstrapAttempts_++;
        uint64_t backoff = std::min<uint64_t>(5000, 500ull << std::min(bootstrapAttempts_, 4));
        bootstrapRetryAt_ = now + backoff;
        std::lock_guard<std::mutex> lk(stateMu_);
        state_.lastError = "bootstrap: " + err;
        return;
    }
    Conn* c = addConn(fd, Conn::PendingBootstrap);
    c->host = cfg_.bootstrapHost;
    c->port = port;
    c->attempts = bootstrapAttempts_;
    if (finishConnect(fd) == 1) {
        if (cfg_.bootstrapTls && !finishBootstrapTls(*c, err)) {
            logWarn("%s", err.c_str());
            c->closing = true;
            return;
        }
        c->kind = Conn::Bootstrap;
        sendRegister();
    }
}

void NetworkClient::sendRegister() {
    Conn* c = nullptr;
    for (auto& [fd, conn] : conns_)
        if (conn->kind == Conn::Bootstrap) c = conn.get();
    if (!c) return;
    Writer w = message(Msg::Register);
    writeKey32(w, identity_.pk);
    w.str(cfg_.nickname);
    w.u16(cfg_.listenPort);
    w.b(true);
    if (!cfg_.accountId.empty()) {
        w.str(cfg_.accountId);
        w.str(cfg_.accountDeviceId);
        w.str(cfg_.accountDeviceCert);
    }
    sendPayload(*c, w.take());
}

void NetworkClient::sendMeshPresence(const std::string& channelIdHex) {
    Conn* bc = nullptr;
    for (auto& [fd, conn] : conns_)
        if (conn->kind == Conn::Bootstrap && conn->registered) bc = conn.get();
    if (!bc) return;
    Writer w = message(Msg::MeshPresence);
    writeKey32(w, channelKeyFromHex(channelIdHex));
    w.u8(0);
    sendPayload(*bc, w.take());
}

void NetworkClient::handleMeshPeers(Reader& r) {
    Key32 channel = readKey32(r);
    uint16_t count = r.u16();
    if (!r.ok()) return;
    std::string id = idHexOf(channel);
    std::vector<Key32> peers;
    peers.reserve(count);
    for (uint16_t i = 0; i < count; ++i) {
        PeerInfo p;
        if (!readPeer(r, p)) break;
        Key32 key{};
        auto raw = hexDecode(p.id);
        std::memcpy(key.data(), raw.data(), std::min<size_t>(raw.size(), 32));
        peers.push_back(key);
        std::lock_guard<std::mutex> lk(stateMu_);
        NetPeer& np = ensurePeerLocked(p.id);
        np.nickname = p.nickname.empty() ? shortId(p.id) : p.nickname;
        np.host = p.host;
        np.port = p.port;
        np.relayCapable = p.relayCapable;
        np.listed = true;
        np.online = true;
        np.lastSeen = p.lastSeen;
        if (np.color.empty()) np.color = peerColor(p.id);
    }
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        state_.meshPeerCounts[id] = peers.size();
    }
    meshPeers_[id] = std::move(peers);
}

void NetworkClient::handleMeshSearchForward(Reader& r) {
    Key32 cid = readKey32(r);
    uint64_t searchId = r.u64();
    Key32 requester = readKey32(r);
    auto cipher = r.bytes();
    if (!r.ok() || cipher.empty()) return;
    std::string id = idHexOf(cid);
    Key32 key{};
    bool keyValid = false;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto* ch = findChannelLocked(id);
        if (!ch || !ch->joined) return;
        if (ch->meshKeyValid) {
            key = ch->meshKey;
            keyValid = true;
        } else if (isBuiltinChannel(cid)) {
            key = deriveChannelKey(cid);
            keyValid = true;
        }
    }
    if (!keyValid) return;
    auto plain = openChannelPayload(key, cipher);
    if (!plain) return;
    Reader qr(*plain);
    std::string query = qr.str();
    if (!qr.ok()) return;

    std::vector<FileEntry> hits;
    auto sit = channelShares_.find(id);
    if (sit != channelShares_.end()) {
        for (auto& f : sit->second.index.files) {
            std::string hay = f.name + " " + f.folder;
            if (!containsCaseInsensitive(hay, query)) continue;
            hits.push_back(f);
            if (hits.size() >= 2000) break;
        }
    }
    Writer body;
    body.u16(uint16_t(hits.size()));
    for (auto& f : hits) writeFileEntry(body, f);
    auto response = sealChannelPayload(key, body.take());
    if (response.empty()) return;
    Conn* bc = nullptr;
    for (auto& [fd, conn] : conns_)
        if (conn->kind == Conn::Bootstrap && conn->registered) bc = conn.get();
    if (!bc) return;
    Writer w = message(Msg::MeshSearchRes);
    writeKey32(w, cid);
    w.u64(searchId);
    writeKey32(w, requester);
    w.bytes(response);
    sendPayload(*bc, w.take());
}

void NetworkClient::handleMeshSearchResult(Reader& r) {
    Key32 cid = readKey32(r);
    uint64_t searchId = r.u64();
    Key32 responder = readKey32(r);
    auto cipher = r.bytes();
    if (!r.ok() || cipher.empty()) return;
    std::string id = idHexOf(cid);
    Key32 key{};
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto* ch = findChannelLocked(id);
        if (!ch || ch->fileSearchId != searchId) return;
        if (ch->meshKeyValid) {
            key = ch->meshKey;
        } else if (isBuiltinChannel(cid)) {
            key = deriveChannelKey(cid);
        } else {
            return;
        }
    }
    auto plain = openChannelPayload(key, cipher);
    if (!plain) return;
    Reader br(*plain);
    uint16_t count = br.u16();
    std::vector<FileEntry> hits;
    hits.reserve(count);
    for (uint16_t i = 0; i < count; ++i) {
        FileEntry f;
        if (!readFileEntry(br, f)) break;
        hits.push_back(std::move(f));
    }
    if (!br.ok()) return;
    std::lock_guard<std::mutex> lk(stateMu_);
    auto* ch = findChannelLocked(id);
    if (!ch || ch->fileSearchId != searchId) return;
    for (auto& f : hits) {
        if (ch->fileSearchResults.size() >= 2000) break;
        ChannelFileHit hit;
        hit.peerId = idHexOf(responder);
        hit.file = std::move(f);
        ch->fileSearchResults.push_back(std::move(hit));
    }
}

void NetworkClient::handleBootstrap(Conn& c, const std::vector<uint8_t>& payload) {
    Reader r(payload);
    uint16_t type = r.u16();
    if (!r.ok()) return;
    switch (Msg(type)) {
    case Msg::RegisterChallenge: {
        auto challenge = r.bytes();
        if (!r.ok() || challenge.empty()) break;
        Writer w = message(Msg::RegisterAuth);
        w.bytes(identity_.sign(challenge));
        sendPayload(c, w.take());
        break;
    }
    case Msg::RegisterOk: {
        c.registered = true;
        bootstrapAttempts_ = 0;
        {
            std::lock_guard<std::mutex> lk(stateMu_);
            state_.bootstrapOnline = true;
        }
        pushToast("Connected to bootstrap.");
        doDirectoryRequest();
        maybeRetryPendingPublicCreates(nowMs());
        break;
    }
    case Msg::PeerList: handlePeerList(r); break;
    case Msg::Ping: {
        Writer w = message(Msg::Pong);
        w.u64(nowMs());
        sendPayload(c, w.take());
        break;
    }
    case Msg::Pong: break;
    case Msg::AccountBan: {
        Key32 key = readKey32(r);
        if (!r.ok()) break;
        std::string peerId = idHexOf(key);
        std::vector<uint64_t> closeIds;
        for (auto& [id, ch] : channels_)
            if (ch->peerId == peerId) closeIds.push_back(id);
        for (uint64_t id : closeIds) closeChannel(id, true, "account revoked");
        routes_.erase(peerId);
        wanted_.erase(peerId);
        discovery_.erase(peerId);
        {
            std::lock_guard<std::mutex> lk(stateMu_);
            state_.peers.erase(peerId);
        }
        pushToast("Peer " + shortId(peerId, 4, 4) + " was banned by the network.");
        break;
    }
    case Msg::Error: {
        std::string reason = r.str();
        {
            std::lock_guard<std::mutex> lk(stateMu_);
            state_.lastError = "bootstrap: " + reason;
        }
        pushToast("Bootstrap error: " + reason);
        break;
    }
    case Msg::RelayOpenOk: handleRelayOk(c.fd, r); break;
    case Msg::RelayOpenFail: handleRelayFail(c.fd, r); break;
    case Msg::RelayIncoming: handleRelayIncoming(c.fd, r); break;
    case Msg::RelayData: handleRelayData(c.fd, r); break;
    case Msg::RelayClose: handleRelayClose(c.fd, r); break;
    case Msg::RtcSignal: {
        Key32 from = readKey32(r);
        Key32 to = readKey32(r);
        uint8_t kind = r.u8();
        std::string mid = r.str();
        std::string payload = r.str();
        if (r.ok() && idHexOf(to) == identity_.idHex())
            handleRtcSignal(idHexOf(from), kind, mid, payload);
        break;
    }
    case Msg::ChannelPublishOk: handleChannelPublishOk(r); break;
    case Msg::ChannelPublishFail: handleChannelPublishFail(r); break;
    case Msg::ChannelDirectory: handleChannelDirectory(r); break;
    case Msg::MeshPeers: handleMeshPeers(r); break;
    case Msg::MeshSearchForward: handleMeshSearchForward(r); break;
    case Msg::MeshSearchResult: handleMeshSearchResult(r); break;
    case Msg::Bye: c.closing = true; break;
    default: break;
    }
}

void NetworkClient::handlePeerList(Reader& r) {
    uint16_t count = r.u16();
    std::set<std::string> listed;
    std::string self = identity_.idHex();
    std::vector<PeerInfo> peers;
    peers.reserve(count);

    for (uint16_t i = 0; i < count && r.ok(); ++i) {
        PeerInfo p;
        if (!readPeer(r, p)) break;
        listed.insert(p.id);
        if (p.id == self) {
            std::lock_guard<std::mutex> lk(stateMu_);
            state_.listenEndpoint = p.host + ":" + std::to_string(p.port);
            continue;
        }
        bool noDirect = nameInList(cfg_.noDirectNames, p.nickname);
        if (noDirect) noDirectIds_.insert(p.id);
        {
            std::lock_guard<std::mutex> lk(stateMu_);
            NetPeer& np = ensurePeerLocked(p.id);
            np.nickname = p.nickname.empty() ? shortId(p.id) : p.nickname;
            np.host = p.host;
            np.port = p.port;
            np.relayCapable = p.relayCapable;
            np.noDirect = noDirect;
            np.listed = true;
            np.online = true;
            np.lastSeen = p.lastSeen;
            np.signaling = p.host + ":" + std::to_string(p.port);
            if (np.note.empty()) np.note = noDirect ? "relay path" : "discovered";
            if (np.color.empty()) np.color = peerColor(p.id);
        }
        peers.push_back(p);
    }

    // Scope automatic connections: a full mesh is useful for small rooms but
    // does not scale. Deterministic hashing gives every client a different
    // connected subset while keeping selection stable across peer-list refreshes.
    if (cfg_.maxPeerConnections > 0 && peers.size() > cfg_.maxPeerConnections) {
        std::string selfId = identity_.idHex();
        uint32_t threshold = uint32_t((uint64_t(cfg_.maxPeerConnections) * 100u) /
                                      std::max<size_t>(peers.size(), 1));
        std::vector<PeerInfo> selected;
        selected.reserve(cfg_.maxPeerConnections + 4);
        std::pair<uint32_t, const PeerInfo*> fallback{0xffffffffu, nullptr};
        for (auto& p : peers) {
            std::string a = selfId;
            std::string b = p.id;
            if (b < a) std::swap(a, b);
            auto h = hashBlob(reinterpret_cast<const uint8_t*>((a + "|" + b).data()),
                              a.size() + 1 + b.size());
            uint32_t score = uint32_t(h[0]) | (uint32_t(h[1]) << 8) |
                             (uint32_t(h[2]) << 16) | (uint32_t(h[3]) << 24);
            if (score < fallback.first) fallback = {score, &p};
            if ((score % 100u) < threshold) selected.push_back(p);
        }
        if (selected.empty() && fallback.second) selected.push_back(*fallback.second);
        peers = std::move(selected);
    }

    selectedPeers_.clear();
    for (auto& p : peers) selectedPeers_.insert(p.id);
    for (auto& p : peers) {
        wanted_.insert(p.id);
        bool noDirect = noDirectIds_.count(p.id) > 0;
        if (noDirect) {
            auto rit = routes_.find(p.id);
            if (rit != routes_.end()) {
                Channel* tch = channelById(rit->second.channelId);
                if (tch && tch->direct) closeChannel(tch->id, true, "direct link disabled");
            }
        }
        auto& disc = discovery_[p.id];
        if (noDirect && disc.nextAttempt == 0) disc.nextAttempt = nowMs() + 6000;
        if (!cfg_.forceRelay && !noDirect && !disc.connecting && !routes_.count(p.id) &&
            nowMs() >= disc.nextAttempt) {
            startDirectConnect(p.id, p, nowMs());
        }
    }

    {
        std::lock_guard<std::mutex> lk(stateMu_);
        for (auto& [id, p] : state_.peers) {
            if (listed.count(id)) continue;
            p.listed = false;
            if (!routes_.count(id)) {
                p.online = false;
                p.route = RouteKind::Offline;
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Direct connections
// ---------------------------------------------------------------------------

void NetworkClient::startDirectConnect(const std::string& peerId, const PeerInfo& info,
                                       uint64_t now) {
    if (cfg_.forceRelay) return;
    if (cfg_.webrtcOnly) return;
    if (peerId == identity_.idHex()) return;
    if (routes_.count(peerId)) return;
    if (noDirectIds_.count(peerId)) return;
    if (peerChannelActive(peerId)) return;
    auto& d = discovery_[peerId];
    if (d.connecting || now < d.nextAttempt) return;
    if (info.host.empty() || info.port == 0) return;

    std::string err;
    int fd = startConnect(info.host, info.port, err);
    d.attempts++;
    if (fd < 0) {
        d.nextAttempt = now + std::min<uint64_t>(20000, 1000ull << std::min(d.attempts, 4));
        d.lastFail = err;
        if (d.attempts >= 2) wanted_.insert(peerId);
        return;
    }
    Conn* c = addConn(fd, Conn::PendingDirect);
    c->host = info.host;
    c->port = info.port;
    c->expectedPeer = peerId;
    c->attempts = d.attempts;
    d.connecting = true;
    if (finishConnect(fd) == 1) finishPending(*c);
}

void NetworkClient::finishPending(Conn& c) {
    int r = finishConnect(c.fd);
    if (r < 0) {
        c.closing = true;
        return;
    }
    if (r == 0) return;

    if (c.kind == Conn::PendingBootstrap) {
        if (cfg_.bootstrapTls) {
            std::string err;
            if (!finishBootstrapTls(c, err)) {
                logWarn("%s", err.c_str());
                c.closing = true;
                return;
            }
        }
        c.kind = Conn::Bootstrap;
        c.lastRecv = nowMs();
        sendRegister();
        return;
    }
    if (c.kind == Conn::PendingDirect) {
        c.kind = Conn::DirectOut;
        c.lastRecv = nowMs();
        auto& d = discovery_[c.expectedPeer];
        d.connecting = false;
        uint64_t ch = makeDirectChannel(c.fd, true, c.expectedPeer);
        c.channelId = ch;
    }
}

void NetworkClient::handleDirect(Conn& c, const std::vector<uint8_t>& payload) {
    dispatchCarrierPayload(c.fd, payload);
}

void NetworkClient::dispatchCarrierPayload(int carrier, const std::vector<uint8_t>& payload) {
    Reader r(payload);
    uint16_t type = r.u16();
    if (!r.ok()) return;
    switch (Msg(type)) {
    case Msg::Hello:
    case Msg::HelloAck:
    case Msg::Secure: {
        uint64_t chId = channelOnCarrier(carrier);
        if (chId) {
            Channel* ch = channelById(chId);
            if (ch) channelFeed(*ch, payload);
        }
        break;
    }
    case Msg::RelayOpen: handleRelayOpen(carrier, r); break;
    case Msg::RelayData: handleRelayData(carrier, r); break;
    case Msg::RelayClose: handleRelayClose(carrier, r); break;
    case Msg::RelayIncoming: handleRelayIncoming(carrier, r); break;
    case Msg::RelayOpenOk: handleRelayOk(carrier, r); break;
    case Msg::RelayOpenFail: handleRelayFail(carrier, r); break;
    case Msg::Ping: {
        Writer w = message(Msg::Pong);
        w.u64(nowMs());
        sendCarrierPayload(carrier, w.take());
        break;
    }
    case Msg::Pong: break;
    case Msg::Bye:
        if (carrier > 0) requestCloseConn(carrier);
        else closeWebRtcLink(-carrier, "peer closed");
        break;
    default: break;
    }
}

void NetworkClient::directSecured(uint64_t channelId) {
    Channel* ch = channelById(channelId);
    if (!ch) return;
    auto& d = discovery_[ch->peerId];
    d.connecting = false;
    d.attempts = 0;
    d.nextAttempt = 0;
}

// ---------------------------------------------------------------------------
// Channels and handshakes
// ---------------------------------------------------------------------------

uint64_t NetworkClient::makeDirectChannel(int fd, bool initiator, std::string expectedPeer) {
    auto ch = std::make_unique<Channel>();
    ch->id = nextChannelId_++;
    ch->direct = true;
    ch->carrierFd = fd;
    ch->initiator = initiator;
    ch->expectedPeer = std::move(expectedPeer);
    ch->created = nowMs();
    ch->sec = std::make_shared<SecureSession>();
    auto hello = ch->sec->makeHello(identity_, cfg_.accountId, cfg_.accountDeviceCert);
    ch->haveLocal = true;
    Writer hw = message(Msg::Hello);
    hw.bytes(hello.encode());
    ch->localHello = hw.take();

    uint64_t id = ch->id;
    Channel* ptr = ch.get();
    channels_[id] = std::move(ch);
    if (initiator) {
        channelSendRaw(*ptr, ptr->localHello);
    }
    return id;
}

uint64_t NetworkClient::makeWebRtcChannel(int linkId, bool initiator, std::string expectedPeer) {
    auto ch = std::make_unique<Channel>();
    ch->id = nextChannelId_++;
    ch->direct = true;
    ch->webrtc = true;
    ch->carrierFd = -linkId;
    ch->initiator = initiator;
    ch->expectedPeer = std::move(expectedPeer);
    ch->created = nowMs();
    ch->sec = std::make_shared<SecureSession>();
    auto hello = ch->sec->makeHello(identity_, cfg_.accountId, cfg_.accountDeviceCert);
    ch->haveLocal = true;
    Writer hw = message(Msg::Hello);
    hw.bytes(hello.encode());
    ch->localHello = hw.take();

    uint64_t id = ch->id;
    Channel* ptr = ch.get();
    channels_[id] = std::move(ch);
    if (initiator) channelSendRaw(*ptr, ptr->localHello);
    return id;
}

uint64_t NetworkClient::makeCircuitChannel(int carrierFd, uint64_t cid, bool initiator,
                                           std::string peer, bool viaBootstrap) {
    auto ch = std::make_unique<Channel>();
    ch->id = nextChannelId_++;
    ch->direct = false;
    ch->carrierFd = carrierFd;
    ch->circuit = cid;
    ch->viaBootstrap = viaBootstrap;
    ch->initiator = initiator;
    ch->expectedPeer = std::move(peer);
    ch->created = nowMs();
    ch->sec = std::make_shared<SecureSession>();
    auto hello = ch->sec->makeHello(identity_, cfg_.accountId, cfg_.accountDeviceCert);
    ch->haveLocal = true;
    Writer hw = message(initiator ? Msg::Hello : Msg::HelloAck);
    hw.bytes(hello.encode());
    ch->localHello = hw.take();

    uint64_t id = ch->id;
    Channel* ptr = ch.get();
    channels_[id] = std::move(ch);
    circuitIndex_[{carrierFd, cid}] = id;
    if (initiator) channelSendRaw(*ptr, ptr->localHello);
    return id;
}

bool NetworkClient::channelSendRaw(Channel& ch, const std::vector<uint8_t>& inner) {
    if (ch.circuit) {
        Writer w = message(Msg::RelayData);
        w.u64(ch.circuit);
        w.bytes(inner);
        return sendCarrierPayload(ch.carrierFd, w.take());
    }
    return sendCarrierPayload(ch.carrierFd, inner);
}

void NetworkClient::channelFeed(Channel& ch, const std::vector<uint8_t>& inner) {
    Reader r(inner);
    uint16_t type = r.u16();
    if (!r.ok()) return;

    if (type == uint16_t(Msg::Hello) || type == uint16_t(Msg::HelloAck)) {
        channelHandleHandshake(ch, type, r);
        return;
    }
    if (!ch.secure) return;
    if (type != uint16_t(Msg::Secure)) {
        return;
    }
    auto blob = r.bytes();
    if (!r.ok()) return;
    auto plain = ch.sec->open(blob);
    if (!plain) {
        pushToast("Dropping peer with a bad encrypted frame");
        closeChannel(ch.id, true, "decrypt failure");
        return;
    }
    handleApp(ch, *plain);
}

void NetworkClient::channelHandleHandshake(Channel& ch, uint16_t type, Reader& r) {
    if (ch.secure) return;
    auto bytes = r.bytes();
    if (!r.ok()) return;
    auto hello = HandshakeHello::decode(bytes);
    if (!hello) {
        closeChannel(ch.id, true, "bad handshake");
        return;
    }
    std::string id = idHexOf(hello->idPk);
    if (!ch.expectedPeer.empty() && id != ch.expectedPeer) {
        logWarn("handshake identity mismatch: expected %s got %s", ch.expectedPeer.c_str(),
                id.c_str());
        closeChannel(ch.id, true, "identity mismatch");
        return;
    }
    if (!ch.haveLocal) {
        auto mine = ch.sec->makeHello(identity_, cfg_.accountId, cfg_.accountDeviceCert);
        ch.haveLocal = true;
        Writer hw = message(Msg::HelloAck);
        hw.bytes(mine.encode());
        ch.localHello = hw.take();
    }
    if (!ch.sec->acceptHello(*hello)) {
        closeChannel(ch.id, true, "signature verification failed");
        return;
    }
    ch.peerId = ch.sec->peerIdHex();
    ch.nickname = hello->nickname.empty() ? shortId(ch.peerId, 4, 4) : hello->nickname;
    ch.accountId.clear();
    if (!hello->accountId.empty() || !hello->deviceCert.empty()) {
        Key32 serverKey{};
        auto rawKey = hexDecode(cfg_.accountSigningKey);
        if (rawKey.size() == 32) std::memcpy(serverKey.data(), rawKey.data(), 32);
        auto account = verifyPeerAccount(*hello, serverKey);
        if (!account) {
            closeChannel(ch.id, true, "account certificate verification failed");
            return;
        }
        ch.accountId = account->accountId;
        if (!account->handle.empty()) ch.nickname = account->handle;
    } else if (!cfg_.accountId.empty()) {
        closeChannel(ch.id, true, "peer has no account binding");
        return;
    }

    if (!ch.initiator) {
        channelSendRaw(ch, ch.localHello);
    }
    ch.secure = true;
    (void)type;
    channelSecured(ch);
}

void NetworkClient::channelSecured(Channel& ch) {
    if (ch.direct &&
        (cfg_.forceRelay || (cfg_.webrtcOnly && !ch.webrtc) ||
         noDirectIds_.count(ch.peerId) || nameInList(cfg_.noDirectNames, ch.nickname))) {
        noDirectIds_.insert(ch.peerId);
        {
            std::lock_guard<std::mutex> lk(stateMu_);
            NetPeer& p = ensurePeerLocked(ch.peerId);
            p.noDirect = true;
        }
        closeChannel(ch.id, true, "direct link disabled");
        return;
    }
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        NetPeer& p = ensurePeerLocked(ch.peerId);
        p.accountId = ch.accountId;
        if (p.nickname.empty() || p.nickname == shortId(ch.peerId, 4, 4))
            p.nickname = ch.nickname;
    }
    directSecured(ch.id);
    installRoute(ch);

    // If we already have a better route, close this now-redundant channel.
    auto rit = routes_.find(ch.peerId);
    if (rit != routes_.end() && rit->second.ready && rit->second.channelId != ch.id) {
        closeChannel(ch.id, true, "duplicate link");
        return;
    }

    // Flush app messages that were queued while handshaking.
    for (auto& msg : ch.pending) sendOnChannel(ch, msg);
    ch.pending.clear();
}

void NetworkClient::installRoute(Channel& ch) {
    // Both sides must agree on which physical link wins, otherwise they can
    // close each other's chosen route. Prefer the link initiated by the
    // lexicographically lower identity, with direct > peer-relay > bootstrap.
    bool localLow = identity_.idHex() < ch.peerId;
    bool preferred = (ch.initiator == localLow);
    int base;
    if (ch.webrtc) base = 0;             // ICE/STUN direct link is best
    else if (ch.direct) base = 1;        // plain TCP direct
    else base = ch.viaBootstrap ? 6 : 4; // relays
    int rank = ch.webrtc ? 0 : base + (preferred ? 0 : 1);
    ch.rank = rank;

    auto it = routes_.find(ch.peerId);
    bool better = it == routes_.end() || !it->second.ready || rank < it->second.rank;
    if (!better) {
        updatePeerRoute(ch.peerId);
        return;
    }

    uint64_t oldId = (it != routes_.end()) ? it->second.channelId : 0;
    routes_[ch.peerId] = Route{ch.id, rank, true};
    ch.isRoute = true;

    if (oldId && oldId != ch.id) {
        // Keep the previous link alive so frames already in flight are not
        // dropped during a route upgrade (e.g. TCP -> WebRTC). It is simply
        // no longer selected for new traffic.
        Channel* old = channelById(oldId);
        if (old) old->isRoute = false;
    }

    updatePeerRoute(ch.peerId);
    sendPresence(ch.peerId);
    sendFileIndex(ch.peerId);
    sendChannelFileSummaries(ch.peerId);
    sendChannelSync(ch.peerId);
    syncChannelKeys(ch.peerId);

    flushPeerQueue(ch.peerId, &ch);
    wanted_.erase(ch.peerId);
    discovery_[ch.peerId].attempts = 0;
    discovery_[ch.peerId].nextAttempt = 0;
    relayTried_.erase(ch.peerId);
    relayAttempt_.erase(ch.peerId);
    relayWaitStart_.erase(ch.peerId);
    relayFailTime_.erase(ch.peerId);
    relayForcePeerUntil_.erase(ch.peerId);
    relayFailCount_.erase(ch.peerId);
}

void NetworkClient::closeChannel(uint64_t id, bool notifyCarrier, const std::string& reason) {
    auto it = channels_.find(id);
    if (it == channels_.end()) return;
    Channel& ch = *it->second;
    if (ch.closing) return;
    const bool wasRoute = ch.isRoute;
    ch.closing = true;

    if (!ch.direct) {
        circuitIndex_.erase({ch.carrierFd, ch.circuit});
        if (notifyCarrier) sendRelayClosed(ch.carrierFd, ch.circuit);
    }
    if (ch.isRoute) {
        auto rit = routes_.find(ch.peerId);
        if (rit != routes_.end() && rit->second.channelId == ch.id) routes_.erase(rit);
        ch.isRoute = false;
    }

    bool wasWebRtc = ch.webrtc;
    int rtcLinkId = -ch.carrierFd;
    if (wasWebRtc) {
        if (WebRtcLink* l = webrtcLink(rtcLinkId)) l->channelId = 0;
    } else if (ch.direct && notifyCarrier) {
        requestCloseConn(ch.carrierFd);
    }

    Conn* c = connByFd(ch.carrierFd);
    if (c && c->channelId == ch.id) c->channelId = 0;

    std::string peer = ch.peerId;
    channels_.erase(it);

    if (!peer.empty()) {
        if (wasRoute || !routes_.count(peer)) {
            std::set<std::shared_ptr<Download>> affected;
            for (auto& [wire, d] : downloads_) {
                for (auto& source : d->sources)
                    if (source.peerId == peer) {
                        affected.insert(d);
                        break;
                    }
            }
            for (auto& d : affected) failDownload(d, "link lost: " + reason, false);
        }
        for (auto uit = uploads_.begin(); uit != uploads_.end();) {
            if (uit->second.peerId == peer) {
                failTransfer(uit->second.uiId, "link lost: " + reason);
                uit = uploads_.erase(uit);
            } else {
                ++uit;
            }
        }
        if (!routes_.count(peer)) {
            discovery_[peer].nextAttempt = nowMs() + 700;
            wanted_.insert(peer);
        }
        updatePeerRoute(peer);
    }
    if (wasWebRtc) destroyWebRtcLink(rtcLinkId);
}

void NetworkClient::sendToPeer(const std::string& peerId, const std::vector<uint8_t>& inner) {
    if (peerId == identity_.idHex()) return;
    auto rit = routes_.find(peerId);
    if (rit != routes_.end() && rit->second.ready) {
        Channel* ch = channelById(rit->second.channelId);
        if (ch && ch->secure && sendOnChannel(*ch, inner)) return;
    }
    auto& q = peerQueue_[peerId];
    if (q.size() < 4096) q.push_back(inner);
    wanted_.insert(peerId);
    if (!cfg_.forceRelay) {
        Channel* a = nullptr;
        if (channelForPeer(peerId, a)) return;
        auto pit = state_.peers.find(peerId);
        if (pit != state_.peers.end()) {
            PeerInfo info;
            info.id = pit->second.id;
            info.nickname = pit->second.nickname;
            info.host = pit->second.host;
            info.port = pit->second.port;
            startDirectConnect(peerId, info, nowMs());
        }
    }
}

void NetworkClient::flushPeerQueue(const std::string& peerId, Channel* preferred) {
    Channel* ch = preferred;
    if (!ch || !ch->secure) ch = nullptr;
    if (!ch && !channelForPeer(peerId, ch)) return;
    auto it = peerQueue_.find(peerId);
    if (it == peerQueue_.end()) return;
    auto& q = it->second;
    while (!q.empty()) {
        if (!sendOnChannel(*ch, q.front())) break;
        q.pop_front();
    }
    if (q.empty()) peerQueue_.erase(it);
}

void NetworkClient::flushPeerQueues() {
    std::vector<std::string> peers;
    peers.reserve(peerQueue_.size());
    for (auto& [peerId, q] : peerQueue_) {
        if (!q.empty()) peers.push_back(peerId);
    }
    for (auto& peerId : peers) flushPeerQueue(peerId);
}

bool NetworkClient::sendOnChannel(Channel& ch, const std::vector<uint8_t>& inner) {
    if (!ch.secure) {
        ch.pending.push_back(inner);
        return true;
    }
    // Check space before sealing/sending so a full WebRTC queue cannot make
    // the caller advance its stream offset past an unsent frame.
    if (!carrierWritable(ch.carrierFd, inner.size() + 512)) return false;
    auto sealed = ch.sec->seal(inner);
    if (sealed.empty()) return false;
    Writer w = message(Msg::Secure);
    w.bytes(sealed);
    return channelSendRaw(ch, w.take());
}

bool NetworkClient::peerChannelActive(const std::string& peerId) {
    for (auto& [id, ch] : channels_) {
        if (ch->closing) continue;
        if (ch->peerId == peerId) return true;
        if (ch->peerId.empty() && ch->expectedPeer == peerId) return true;
    }
    return false;
}

bool NetworkClient::channelForPeer(const std::string& peerId, Channel*& out) {
    auto it = routes_.find(peerId);
    if (it == routes_.end() || !it->second.ready) return false;
    Channel* ch = channelById(it->second.channelId);
    if (!ch || !ch->secure) return false;
    out = ch;
    return true;
}

// ---------------------------------------------------------------------------
// Relay
// ---------------------------------------------------------------------------

void NetworkClient::openRelay(const std::string& peerId, uint64_t now) {
    if (peerChannelActive(peerId)) return;
    auto& tried = relayTried_[peerId];
    auto failIt = relayFailTime_.find(peerId);
    if (failIt != relayFailTime_.end() && now - failIt->second > 3500) {
        // Topology changes: retry peers that previously could not relay.
        tried.clear();
        relayFailTime_.erase(failIt);
    }
    int carrier = 0;
    bool viaBootstrap = false;

    // Prefer another peer that we're directly linked to.
    for (auto& [id, route] : routes_) {
        if (id == peerId || !route.ready) continue;
        Channel* ch = channelById(route.channelId);
        if (!ch || !ch->direct || !ch->secure) continue;
        if (tried.count(ch->carrierFd)) continue;
        auto pit = state_.peers.find(id);
        if (pit != state_.peers.end() && !pit->second.relayCapable) continue;
        carrier = ch->carrierFd;
        break;
    }
    if (carrier == 0) {
        auto force = relayForcePeerUntil_.find(peerId);
        if (force != relayForcePeerUntil_.end() && now < force->second &&
            relayFailCount_[peerId] < 2) {
            return;
        }
        // Don't race to the bootstrap: give another peer a chance to become a
        // relay carrier first. This is what keeps the bootstrap as a last resort.
        bool awaitingPeer = false;
        for (auto& [id, p] : state_.peers) {
            if (id == peerId || id == identity_.idHex() || !p.listed) continue;
            if (!routes_.count(id)) { awaitingPeer = true; break; }
        }
        if (awaitingPeer) {
            uint64_t& waitStart = relayWaitStart_[peerId];
            if (waitStart == 0) waitStart = now;
            if (now - waitStart < 10000) return;
        }
        for (auto& [fd, c] : conns_) {
            if (c->kind == Conn::Bootstrap && c->registered && !c->closing) {
                if (!tried.count(fd)) {
                    carrier = fd;
                    viaBootstrap = true;
                }
                break;
            }
        }
    }
    if (carrier == 0) return;

    uint64_t cid = randomU64();
    PendingOpen po;
    po.targetId = peerId;
    po.viaBootstrap = viaBootstrap;
    po.carrierFd = carrier;
    po.cid = cid;
    po.created = now;
    pendingOpens_[{carrier, cid}] = po;
    relayAttempt_[peerId] = {carrier, cid};
    tried.insert(carrier);

    Writer w = message(Msg::RelayOpen);
    writeKey32(w, keyFromHex(peerId));
    w.u64(cid);
    sendCarrierPayload(carrier, w.take());
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto pit = state_.peers.find(peerId);
        if (pit != state_.peers.end() && !routes_.count(peerId)) {
            pit->second.route = RouteKind::Connecting;
        }
    }
}

void NetworkClient::handleRelayOk(int carrier, Reader& r) {
    uint64_t cid = r.u64();
    if (!r.ok()) return;
    auto it = pendingOpens_.find({carrier, cid});
    if (it == pendingOpens_.end()) return;
    PendingOpen po = it->second;
    pendingOpens_.erase(it);
    relayAttempt_.erase(po.targetId);
    makeCircuitChannel(carrier, cid, true, po.targetId, po.viaBootstrap);
}

void NetworkClient::handleRelayFail(int carrier, Reader& r) {
    uint64_t cid = r.u64();
    std::string reason = r.str();
    auto it = pendingOpens_.find({carrier, cid});
    if (it == pendingOpens_.end()) return;
    std::string target = it->second.targetId;
    pendingOpens_.erase(it);
    relayAttempt_.erase(target);
    relayTried_[target].insert(carrier); // do not retry this carrier immediately
    relayFailTime_[target] = nowMs();
    relayFailCount_[target]++;
    relayForcePeerUntil_[target] = nowMs() + 8000;
    wanted_.insert(target);
    logInfo("relay via %d to %s failed: %s", carrier, shortId(target, 4, 4).c_str(),
            reason.c_str());
}

void NetworkClient::handleRelayIncoming(int carrier, Reader& r) {
    uint64_t cid = r.u64();
    Key32 origin = readKey32(r);
    bool viaBootstrap = r.b();
    if (!r.ok()) return;
    std::string originId = idHexOf(origin);
    if (circuitIndex_.count({carrier, cid})) return;
    makeCircuitChannel(carrier, cid, false, originId, viaBootstrap);
    logInfo("incoming relay circuit from %s via %s", shortId(originId, 4, 4).c_str(),
            viaBootstrap ? "bootstrap" : "peer");
}

void NetworkClient::handleRelayData(int carrier, Reader& r) {
    uint64_t cid = r.u64();
    auto inner = r.bytes();
    if (!r.ok()) return;

    // If we are acting as a relay for this circuit, forward it blindly.
    auto rl = relayMap_.find({carrier, cid});
    if (rl != relayMap_.end()) {
        Writer w = message(Msg::RelayData);
        w.u64(cid);
        w.bytes(inner);
        sendCarrierPayload(rl->second, w.take());
        return;
    }

    auto it = circuitIndex_.find({carrier, cid});
    if (it == circuitIndex_.end()) return;
    Channel* ch = channelById(it->second);
    if (!ch) return;
    channelFeed(*ch, inner);
}

void NetworkClient::handleRelayClose(int carrier, Reader& r) {
    uint64_t cid = r.u64();

    // Relay role: tear down the mapping and notify the other side.
    auto rl = relayMap_.find({carrier, cid});
    if (rl != relayMap_.end()) {
        int other = rl->second;
        relayMap_.erase(rl);
        relayMap_.erase({other, cid});
        Writer w = message(Msg::RelayClose);
        w.u64(cid);
        sendCarrierPayload(other, w.take());
        return;
    }

    auto it = circuitIndex_.find({carrier, cid});
    if (it != circuitIndex_.end()) {
        uint64_t chId = it->second;
        closeChannel(chId, false, "relay closed");
    }
}

void NetworkClient::sendRelayClosed(int carrier, uint64_t cid) {
    Writer w = message(Msg::RelayClose);
    w.u64(cid);
    sendCarrierPayload(carrier, w.take());
}

void NetworkClient::handleRelayOpen(int carrier, Reader& r) {
    // We are being asked to act as a relay between the sender and a target we
    // must have a direct link to.
    Key32 target = readKey32(r);
    uint64_t cid = r.u64();
    if (!r.ok()) return;
    std::string targetId = idHexOf(target);

    auto fail = [&](const std::string& why) {
        Writer w = message(Msg::RelayOpenFail);
        w.u64(cid);
        w.str(why);
        sendCarrierPayload(carrier, w.take());
    };

    uint64_t selfChId = channelOnCarrier(carrier);
    if (!selfChId) { fail("not authenticated"); return; }
    Channel* self = channelById(selfChId);
    if (!self || !self->secure) { fail("not authenticated"); return; }

    auto rit = routes_.find(targetId);
    if (rit == routes_.end() || !rit->second.ready) { fail("no direct link to target"); return; }
    Channel* tch = channelById(rit->second.channelId);
    if (!tch || !tch->direct || !tch->secure) { fail("target not direct"); return; }

    int targetCarrier = tch->carrierFd;
    if (relayMap_.count({carrier, cid}) || relayMap_.count({targetCarrier, cid})) {
        fail("circuit id collision");
        return;
    }
    relayMap_[{carrier, cid}] = targetCarrier;
    relayMap_[{targetCarrier, cid}] = carrier;

    Writer inc = message(Msg::RelayIncoming);
    inc.u64(cid);
    writeKey32(inc, keyFromHex(self->peerId));
    inc.b(false);
    sendCarrierPayload(targetCarrier, inc.take());

    Writer ok = message(Msg::RelayOpenOk);
    ok.u64(cid);
    sendCarrierPayload(carrier, ok.take());
}

// ---------------------------------------------------------------------------
// Application messages
// ---------------------------------------------------------------------------

void NetworkClient::handleApp(Channel& ch, const std::vector<uint8_t>& plain) {
    Reader r(plain);
    uint16_t type = r.u16();
    if (!r.ok()) return;
    switch (Msg(type)) {
    case Msg::ChannelChat: handleChannelChat(ch, r); break;
    case Msg::DirectChat: handleDirectChat(ch, r); break;
    case Msg::ChannelPresence: handleChannelPresence(ch, r); break;
    case Msg::ChannelMembers: handleChannelMembers(ch, r); break;
    case Msg::ChannelRoster: handleChannelRoster(ch, r); break;
    case Msg::ChannelInvite: handleChannelInvite(ch, r); break;
    case Msg::ChannelJoinRequest: handleChannelJoinRequest(ch, r); break;
    case Msg::ChannelJoinReject: handleChannelJoinReject(ch, r); break;
    case Msg::ChannelAnnounce: handleChannelAnnounce(ch, r); break;
    case Msg::ChannelLeave: handleChannelLeave(ch, r); break;
    case Msg::ChannelRemoved: handleChannelRemoved(ch, r); break;
    case Msg::FileIndexBegin: handleFileIndexBegin(ch); break;
    case Msg::FileIndex: handleFileIndex(ch, r); break;
    case Msg::FileIndexEnd: handleFileIndexEnd(ch, r); break;
    case Msg::ChannelFileSummary: handleChannelFileSummary(ch, r); break;
    case Msg::ChannelFileIndexReq: handleChannelFileIndexReq(ch, r); break;
    case Msg::ChannelFileSearchReq: handleChannelFileSearchReq(ch, r); break;
    case Msg::ChannelFileSearchRes: handleChannelFileSearchRes(ch, r); break;
    case Msg::MeshChat: handleMeshChat(ch, r); break;
    case Msg::ChannelKeyReq: handleChannelKeyReq(ch, r); break;
    case Msg::ChannelKey: handleChannelKey(ch, r); break;
    case Msg::MeshDigest: handleMeshDigest(ch, r); break;
    case Msg::MeshWant: handleMeshWant(ch, r); break;
    case Msg::ChannelFileIndexBegin: handleChannelFileIndexBegin(ch, r); break;
    case Msg::ChannelFileIndex: handleChannelFileIndex(ch, r); break;
    case Msg::ChannelFileIndexEnd: handleChannelFileIndexEnd(ch, r); break;
    case Msg::FileRequest: handleFileRequest(ch, r); break;
    case Msg::ChannelFileRequest: handleChannelFileRequest(ch, r); break;
    case Msg::FileBegin: handleFileBegin(ch, r); break;
    case Msg::FileChunk: handleFileChunk(ch, r); break;
    case Msg::FileEnd: handleFileEnd(ch, r); break;
    case Msg::FileError: handleFileError(ch, r); break;
    case Msg::Presence: handlePresence(ch, r); break;
    case Msg::PingSec: {
        uint64_t ts = r.u64();
        Writer w = message(Msg::PongSec);
        w.u64(ts);
        sendOnChannel(ch, w.take());
        break;
    }
    case Msg::PongSec: {
        uint64_t ts = r.u64();
        int rtt = int(nowMs() > ts ? nowMs() - ts : 0);
        std::lock_guard<std::mutex> lk(stateMu_);
        auto pit = state_.peers.find(ch.peerId);
        if (pit != state_.peers.end()) pit->second.pingMs = rtt;
        break;
    }
    default: break;
    }
}


void NetworkClient::handlePresence(Channel& ch, Reader& r) {
    std::string nick = r.str();
    if (!r.ok()) return;
    std::lock_guard<std::mutex> lk(stateMu_);
    NetPeer& p = ensurePeerLocked(ch.peerId);
    if (!nick.empty()) p.nickname = nick.substr(0, 40);
    p.online = true;
}

void NetworkClient::handleFileIndexBegin(Channel& ch) {
    std::lock_guard<std::mutex> lk(stateMu_);
    NetPeer& p = ensurePeerLocked(ch.peerId);
    p.files.clear();
    p.haveIndex = false;
}

void NetworkClient::handleFileIndex(Channel& ch, Reader& r) {
    uint16_t count = r.u16();
    std::vector<FileEntry> add;
    add.reserve(count);
    for (uint16_t i = 0; i < count; ++i) {
        FileEntry f;
        if (!readFileEntry(r, f)) break;
        add.push_back(std::move(f));
    }
    std::lock_guard<std::mutex> lk(stateMu_);
    NetPeer& p = ensurePeerLocked(ch.peerId);
    for (auto& f : add) {
        if (p.files.size() >= 200000) break;
        p.files.push_back(std::move(f));
    }
    p.note = std::to_string(p.files.size()) + " files";
}

void NetworkClient::handleFileIndexEnd(Channel& ch, Reader& r) {
    uint32_t total = r.u32();
    std::lock_guard<std::mutex> lk(stateMu_);
    NetPeer& p = ensurePeerLocked(ch.peerId);
    p.haveIndex = true;
    p.note = std::to_string(p.files.size()) + " files";
    (void)total;
}

void NetworkClient::handleChannelFileSummary(Channel& ch, Reader& r) {
    Key32 cid = readKey32(r);
    uint32_t count = r.u32();
    uint64_t bytes = r.u64();
    uint64_t version = r.u64();
    if (!r.ok()) return;
    std::string id = idHexOf(cid);
    std::lock_guard<std::mutex> lk(stateMu_);
    NetPeer& p = ensurePeerLocked(ch.peerId);
    auto& cf = p.channelFiles[id];
    cf.haveSummary = true;
    cf.count = count;
    cf.bytes = bytes;
    cf.version = version;
    if (!cf.haveIndex)
        cf.stale = true;
    else
        cf.stale = cf.version != cf.indexVersion || cf.count != cf.files.size();
}

void NetworkClient::handleChannelFileIndexReq(Channel& ch, Reader& r) {
    Key32 cid = readKey32(r);
    if (!r.ok()) return;
    std::string id = idHexOf(cid);
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto* channel = findChannelLocked(id);
        if (!channel || !channel->joined || !rosterHasMember(channel->roster,
                                                             channelKeyFromHex(ch.peerId)))
            return;
    }
    // sendChannelFileIndex sends an empty index when the share is gone, which
    // lets a peer clear a stale file list instead of leaving it on screen.
    sendChannelFileIndex(ch.peerId, id);
}

void NetworkClient::handleChannelFileSearchReq(Channel& ch, Reader& r) {
    Key32 cid = readKey32(r);
    uint64_t searchId = r.u64();
    std::string query = r.str();
    if (!r.ok() || query.size() > 128) return;
    std::string id = idHexOf(cid);
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto* channel = findChannelLocked(id);
        if (!channel || !channel->joined ||
            !rosterHasMember(channel->roster, channelKeyFromHex(ch.peerId)))
            return;
    }
    auto sit = channelShares_.find(id);
    std::vector<FileEntry> hits;
    if (sit != channelShares_.end()) {
        for (auto& f : sit->second.index.files) {
            std::string hay = f.name + " " + f.folder;
            if (!containsCaseInsensitive(hay, query)) continue;
            hits.push_back(f);
            if (hits.size() >= 25) break;
        }
    }
    Writer w = message(Msg::ChannelFileSearchRes);
    writeKey32(w, cid);
    w.u64(searchId);
    w.u16(uint16_t(hits.size()));
    for (auto& f : hits) writeFileEntry(w, f);
    sendOnChannel(ch, w.take());
}

void NetworkClient::handleChannelFileSearchRes(Channel& ch, Reader& r) {
    Key32 cid = readKey32(r);
    uint64_t searchId = r.u64();
    uint16_t count = r.u16();
    std::string id = idHexOf(cid);
    std::vector<FileEntry> hits;
    hits.reserve(count);
    for (uint16_t i = 0; i < count; ++i) {
        FileEntry f;
        if (!readFileEntry(r, f)) break;
        hits.push_back(std::move(f));
    }
    if (!r.ok()) return;
    std::lock_guard<std::mutex> lk(stateMu_);
    auto* channel = findChannelLocked(id);
    if (!channel || channel->fileSearchId != searchId) return;
    for (auto& f : hits) {
        if (channel->fileSearchResults.size() >= 200) break;
        ChannelFileHit hit;
        hit.peerId = ch.peerId;
        hit.file = std::move(f);
        channel->fileSearchResults.push_back(std::move(hit));
    }
}

void NetworkClient::handleChannelFileIndexBegin(Channel& ch, Reader& r) {
    Key32 cid = readKey32(r);
    if (!r.ok()) return;
    std::string id = idHexOf(cid);
    std::lock_guard<std::mutex> lk(stateMu_);
    NetPeer& p = ensurePeerLocked(ch.peerId);
    auto& cf = p.channelFiles[id];
    // Keep the last complete list visible while a replacement streams in.
    // Clearing here makes repeated index requests flicker the file browser.
    cf.pendingFiles.clear();
    cf.indexing = true;
    cf.indexingVersion = cf.version;
}

void NetworkClient::handleChannelFileIndex(Channel& ch, Reader& r) {
    Key32 cid = readKey32(r);
    uint16_t count = r.u16();
    std::string id = idHexOf(cid);
    std::vector<FileEntry> add;
    add.reserve(count);
    for (uint16_t i = 0; i < count; ++i) {
        FileEntry f;
        if (!readFileEntry(r, f)) break;
        add.push_back(std::move(f));
    }
    std::lock_guard<std::mutex> lk(stateMu_);
    NetPeer& p = ensurePeerLocked(ch.peerId);
    auto& cf = p.channelFiles[id];
    auto& target = cf.indexing ? cf.pendingFiles : cf.files;
    for (auto& f : add) {
        if (target.size() >= 200000) break;
        target.push_back(std::move(f));
    }
}

void NetworkClient::handleChannelFileIndexEnd(Channel& ch, Reader& r) {
    Key32 cid = readKey32(r);
    if (!r.ok()) return;
    std::string id = idHexOf(cid);
    std::lock_guard<std::mutex> lk(stateMu_);
    NetPeer& p = ensurePeerLocked(ch.peerId);
    auto& cf = p.channelFiles[id];
    if (cf.indexing) {
        cf.files = std::move(cf.pendingFiles);
        cf.pendingFiles.clear();
        cf.indexing = false;
    }
    cf.haveIndex = true;
    cf.indexVersion = cf.indexingVersion;
    cf.stale = cf.haveSummary &&
               (cf.version != cf.indexVersion || cf.count != cf.files.size());
}

void NetworkClient::sendPresence(const std::string& peerId) {
    Writer w = message(Msg::Presence);
    w.str(cfg_.nickname);
    sendToPeer(peerId, w.take());
}

void NetworkClient::updateSharedTotals() {
    if (cfg_.accountId.empty()) return;
    size_t count = 0;
    uint64_t bytes = 0;
    for (auto& [id, share] : channelShares_) {
        count += share.index.files.size();
        bytes += share.index.totalBytes;
    }
    std::lock_guard<std::mutex> lk(stateMu_);
    state_.sharedCount = count;
    state_.sharedBytes = bytes;
    state_.channelShareFiles.clear();
    for (const auto& [id, share] : channelShares_)
        state_.channelShareFiles[id] = share.index.files;
}

void NetworkClient::sendFileIndex(const std::string& peerId) {
    // Account-bound v2 clients use channel shares only. Once channel-scoped
    // sharing is configured, do not leak the legacy global share either.
    if (!cfg_.accountId.empty() || !channelShares_.empty()) return;
    Channel* ch = nullptr;
    if (!channelForPeer(peerId, ch)) return;
    const std::vector<FileEntry>& entries = shared_.files;

    Writer begin = message(Msg::FileIndexBegin);
    begin.u32(uint32_t(entries.size()));
    sendOnChannel(*ch, begin.take());

    size_t offset = 0;
    constexpr size_t kBatch = 300;
    while (offset < entries.size()) {
        size_t n = std::min(kBatch, entries.size() - offset);
        Writer batch = message(Msg::FileIndex);
        batch.u16(uint16_t(n));
        for (size_t i = 0; i < n; ++i) writeFileEntry(batch, entries[offset + i]);
        sendOnChannel(*ch, batch.take());
        offset += n;
    }

    Writer end = message(Msg::FileIndexEnd);
    end.u32(uint32_t(entries.size()));
    sendOnChannel(*ch, end.take());
}

void NetworkClient::sendChannelFileSummaries(const std::string& peerId) {
    std::vector<std::string> ids;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        for (auto& [id, ch] : channelShares_) {
            for (auto& c : state_.channels) {
                if (!c.joined || channelIdHex(c.manifest.id) != id) continue;
                if (rosterHasMember(c.roster, channelKeyFromHex(peerId))) ids.push_back(id);
                break;
            }
        }
    }
    for (auto& id : ids) sendChannelFileSummary(peerId, id);
}

void NetworkClient::sendChannelFileSummary(const std::string& peerId,
                                           const std::string& channelIdHex) {
    Channel* ch = nullptr;
    if (!channelForPeer(peerId, ch)) return;
    auto sit = channelShares_.find(channelIdHex);
    uint32_t count = sit == channelShares_.end() ? 0 : uint32_t(sit->second.index.files.size());
    uint64_t bytes = sit == channelShares_.end() ? 0 : sit->second.index.totalBytes;
    uint64_t version = sit == channelShares_.end() ? nowMs() : sit->second.index.lastScanMs;
    Writer w = message(Msg::ChannelFileSummary);
    writeKey32(w, channelKeyFromHex(channelIdHex));
    w.u32(count);
    w.u64(bytes);
    w.u64(version);
    sendOnChannel(*ch, w.take());
}

void NetworkClient::sendChannelFileIndex(const std::string& peerId,
                                         const std::string& channelIdHex) {
    Key32 cid = channelKeyFromHex(channelIdHex);
    auto sit = channelShares_.find(channelIdHex);
    if (sit == channelShares_.end()) {
        Writer begin = message(Msg::ChannelFileIndexBegin);
        writeKey32(begin, cid);
        begin.u32(0);
        sendToPeer(peerId, begin.take());
        Writer end = message(Msg::ChannelFileIndexEnd);
        writeKey32(end, cid);
        end.u32(0);
        sendToPeer(peerId, end.take());
        return;
    }
    const auto& entries = sit->second.index.files;

    Writer begin = message(Msg::ChannelFileIndexBegin);
    writeKey32(begin, cid);
    begin.u32(uint32_t(entries.size()));
    sendToPeer(peerId, begin.take());

    constexpr size_t kBatch = 300;
    size_t offset = 0;
    while (offset < entries.size()) {
        size_t n = std::min(kBatch, entries.size() - offset);
        Writer batch = message(Msg::ChannelFileIndex);
        writeKey32(batch, cid);
        batch.u16(uint16_t(n));
        for (size_t i = 0; i < n; ++i) writeFileEntry(batch, entries[offset + i]);
        sendToPeer(peerId, batch.take());
        offset += n;
    }

    Writer end = message(Msg::ChannelFileIndexEnd);
    writeKey32(end, cid);
    end.u32(uint32_t(entries.size()));
    sendToPeer(peerId, end.take());
}

void NetworkClient::handleFileRequest(Channel& ch, Reader& r) {
    uint64_t wireId = r.u64();
    Key32 fileId = readKey32(r);
    uint64_t offset = r.remaining() >= 8 ? r.u64() : 0;
    uint64_t length = r.remaining() >= 8 ? r.u64() : 0;
    if (!r.ok()) return;
    std::string idHex = idHexOf(fileId);
    const FileEntry* entry = shared_.find(idHex);
    if (!entry) {
        Writer w = message(Msg::FileError);
        w.u64(wireId);
        w.str("file not found in shared index");
        sendOnChannel(ch, w.take());
        return;
    }
    beginUpload(ch, wireId, *entry, shared_.pathOf(*entry).string(), offset, length);
}

Key32 NetworkClient::contentHash(const std::string& path, uint64_t size, std::string& err) {
    std::error_code ec;
    uint64_t mtime = 0;
    auto ft = fs::last_write_time(path, ec);
    if (!ec) mtime = uint64_t(ft.time_since_epoch().count());
    auto it = fileHashCache_.find(path);
    if (it != fileHashCache_.end() && it->second.size == size && it->second.mtime == mtime)
        return it->second.hash;
    auto raw = hashFile(path, err);
    if (raw.size() != 32) return Key32{};
    Key32 hash{};
    std::memcpy(hash.data(), raw.data(), 32);
    fileHashCache_[path] = FileHashCacheEntry{size, mtime, hash};
    return hash;
}

void NetworkClient::beginUpload(Channel& ch, uint64_t wireId, const FileEntry& entry,
                                const std::string& path, uint64_t offset, uint64_t length) {
    if (offset > entry.size) offset = 0;
    uint64_t end = entry.size;
    if (length > 0 && offset + length < end) end = offset + length;
    if (end < offset) end = offset;
    Upload up;
    up.peerId = ch.peerId;
    up.channelId = ch.id;
    up.wireId = wireId;
    up.uiId = nextTransferId_++;
    up.path = path;
    up.size = entry.size;
    up.offset = offset;
    up.end = end;
    crypto_generichash_init(&up.hash, nullptr, 0, crypto_generichash_BYTES);
    if (end == entry.size) {
        // The sender streams through EOF, so the whole-file hash can be built
        // while sending (including the prefix on a resumed transfer).
        up.hashing = true;
        for (uint64_t pos = 0; pos < offset;) {
            size_t want = size_t(std::min<uint64_t>(uint64_t(kChunkSize), offset - pos));
            std::vector<uint8_t> data;
            std::string err;
            if (!readFileChunk(path, pos, want, data, err) || data.empty()) {
                Writer w = message(Msg::FileError);
                w.u64(wireId);
                w.str(err.empty() ? "cannot read file for resume" : err);
                sendOnChannel(ch, w.take());
                return;
            }
            crypto_generichash_update(&up.hash, data.data(), data.size());
            pos += data.size();
        }
    } else {
        // A bounded range skips part of the file, so hash the whole file now.
        std::string err;
        Key32 whole = contentHash(path, entry.size, err);
        if (whole[0] == 0 && whole[1] == 0 && whole[2] == 0 && whole[3] == 0) {
            Writer w = message(Msg::FileError);
            w.u64(wireId);
            w.str(err.empty() ? "cannot hash file for range" : err);
            sendOnChannel(ch, w.take());
            return;
        }
        up.wholeHash.assign(whole.begin(), whole.end());
        up.hashing = false;
    }
    uploads_[{ch.peerId, wireId}] = up;

    {
        std::lock_guard<std::mutex> lk(stateMu_);
        NetTransfer t;
        t.id = up.uiId;
        t.wireId = wireId;
        t.fileName = entry.name;
        t.folder = entry.folder;
        t.peerId = ch.peerId;
        auto pit = state_.peers.find(ch.peerId);
        t.peerName = pit != state_.peers.end() ? pit->second.nickname : shortId(ch.peerId);
        t.size = entry.size;
        t.received = offset;
        t.outgoing = true;
        t.active = true;
        t.startedMs = nowMs();
        t.lastUpdateMs = t.startedMs;
        auto rit = routes_.find(ch.peerId);
        t.route = rit != routes_.end() ? routeLabel(pit != state_.peers.end()
                                                        ? pit->second.route
                                                        : RouteKind::Offline)
                                        : "link";
        state_.transfers.insert(state_.transfers.begin(), t);
    }

    Writer w = message(Msg::FileBegin);
    w.u64(wireId);
    writeKey32(w, entry.id);
    w.u64(entry.size);
    w.str(entry.folder);
    w.str(entry.name);
    if (!sendOnChannel(ch, w.take())) {
        uploads_.erase({ch.peerId, wireId});
        failTransfer(up.uiId, "link lost during upload");
    }
}

void NetworkClient::handleChannelFileRequest(Channel& ch, Reader& r) {
    uint64_t wireId = r.u64();
    Key32 cid = readKey32(r);
    Key32 fileId = readKey32(r);
    if (!r.ok()) return;
    std::string channelId = idHexOf(cid);
    std::string fileIdHex = idHexOf(fileId);
    auto sit = channelShares_.find(channelId);
    if (sit == channelShares_.end()) {
        Writer w = message(Msg::FileError);
        w.u64(wireId);
        w.str("file not shared in this channel");
        sendOnChannel(ch, w.take());
        return;
    }
    uint64_t offset = r.remaining() >= 8 ? r.u64() : 0;
    uint64_t length = r.remaining() >= 8 ? r.u64() : 0;
    const FileEntry* entry = sit->second.index.find(fileIdHex);
    if (!entry) {
        Writer w = message(Msg::FileError);
        w.u64(wireId);
        w.str("file not found in channel share");
        sendOnChannel(ch, w.take());
        return;
    }
    beginUpload(ch, wireId, *entry, sit->second.index.pathOf(*entry).string(), offset, length);
}

void NetworkClient::pumpUploads(uint64_t now) {
    uint64_t budget = 8ull * 1024 * 1024; // bytes per tick, shared across uploads
    std::vector<std::pair<std::string, uint64_t>> finished;

    for (auto& [key, up] : uploads_) {
        if (budget == 0) break;
        Channel* ch = channelById(up.channelId);
        if (!ch || !ch->secure || ch->closing || ch->peerId != up.peerId) {
            finished.push_back(key);
            failTransfer(up.uiId, "link lost during upload");
            continue;
        }
        while (budget > 0 && up.offset < up.end) {
            if (!carrierWritable(ch->carrierFd, kChunkSize + 512)) break;
            size_t want = size_t(std::min<uint64_t>(uint64_t(kChunkSize), up.end - up.offset));
            std::vector<uint8_t> data;
            std::string err;
            if (!readFileChunk(up.path, up.offset, want, data, err)) {
                Writer w = message(Msg::FileError);
                w.u64(up.wireId);
                w.str(err);
                sendOnChannel(*ch, w.take());
                failTransfer(up.uiId, err);
                finished.push_back(key);
                break;
            }
            if (data.empty()) {
                failTransfer(up.uiId, "short read");
                finished.push_back(key);
                break;
            }
            auto chunkHash = hashBlob(data);
            Writer w = message(Msg::FileChunk);
            w.u64(up.wireId);
            w.u64(up.offset);
            w.raw(chunkHash.data(), chunkHash.size());
            w.bytes(data);
            if (!sendOnChannel(*ch, w.take())) break;
            if (up.hashing)
                crypto_generichash_update(&up.hash, data.data(), data.size());
            up.offset += data.size();
            budget -= std::min<uint64_t>(budget, data.size());
            updateTransferProgress(up.uiId, up.offset, up.size);
        }
        if (up.offset >= up.end) {
            std::vector<uint8_t> total = up.wholeHash;
            if (total.size() != crypto_generichash_BYTES) {
                total.resize(crypto_generichash_BYTES);
                crypto_generichash_final(&up.hash, total.data(), total.size());
            }
            Writer w = message(Msg::FileEnd);
            w.u64(up.wireId);
            w.raw(total.data(), total.size());
            if (!sendOnChannel(*ch, w.take())) break;
            completeTransfer(up.uiId);
            finished.push_back(key);
        }
    }
    for (auto& k : finished) uploads_.erase(k);
}

void NetworkClient::handleFileBegin(Channel& ch, Reader& r) {
    uint64_t wireId = r.u64();
    Key32 fileId = readKey32(r);
    uint64_t size = r.u64();
    std::string folder = r.str();
    std::string name = r.str();
    if (!r.ok()) return;
    auto it = downloads_.find(wireId);
    if (it == downloads_.end()) {
        Writer w = message(Msg::FileError);
        w.u64(wireId);
        w.str("unsolicited transfer");
        sendOnChannel(ch, w.take());
        return;
    }
    auto download = it->second;
    DownloadSource* source = nullptr;
    for (auto& s : download->sources)
        if (s.wireId == wireId) { source = &s; break; }
    if (!source || source->peerId != ch.peerId) return;
    if (download->failed) return;
    if (std::memcmp(fileId.data(), download->fileId.data(), 32) != 0 ||
        size != download->size) {
        failDownload(download, "transfer metadata mismatch", true);
        return;
    }
    if (!name.empty()) {
        std::lock_guard<std::mutex> lk(stateMu_);
        for (auto& t : state_.transfers)
            if (t.id == download->transferId) {
                t.fileName = name;
                t.folder = folder;
                break;
            }
    }
}

void NetworkClient::handleFileChunk(Channel& ch, Reader& r) {
    uint64_t wireId = r.u64();
    uint64_t offset = r.u64();
    const uint8_t* hashPtr = r.takePtr(32);
    auto data = r.bytes();
    if (!r.ok() || !hashPtr) return;
    Key32 expected{};
    std::memcpy(expected.data(), hashPtr, 32);

    auto it = downloads_.find(wireId);
    if (it == downloads_.end()) return;
    auto download = it->second;
    if (download->failed) return;
    DownloadSource* source = nullptr;
    for (auto& s : download->sources)
        if (s.wireId == wireId) { source = &s; break; }
    if (!source || source->peerId != ch.peerId) return;

    auto actual = hashBlob(data);
    if (actual.size() != 32 || std::memcmp(actual.data(), expected.data(), 32) != 0) {
        failDownload(download, "chunk verification failed", false);
        return;
    }

    uint64_t start = offset;
    uint64_t finish = offset + data.size();
    if (finish <= source->begin || start >= source->end) {
        if (start >= source->end && download->haveHash) {
            Writer w = message(Msg::FileError);
            w.u64(wireId);
            w.str("range complete");
            sendOnChannel(ch, w.take());
            source->complete = true;
            downloads_.erase(it);
        }
        return;
    }
    if (start < source->begin) {
        size_t skip = size_t(source->begin - start);
        if (skip >= data.size()) return;
        data.erase(data.begin(), data.begin() + std::ptrdiff_t(skip));
        start = source->begin;
    }
    if (finish > source->end) {
        size_t keep = size_t(source->end - start);
        if (keep == 0) return;
        data.resize(keep);
        finish = source->end;
    }
    if (start % download->chunkSize != 0) {
        failDownload(download, "unaligned chunk", false);
        return;
    }
    uint64_t chunk = start / download->chunkSize;
    if (chunk >= download->chunks.size()) return;
    uint64_t expectedLen =
        std::min<uint64_t>(download->chunkSize, download->size - start);
    if (data.size() != expectedLen) {
        failDownload(download, "short range chunk", false);
        return;
    }
    if (download->chunks[size_t(chunk)]) return;
    std::string err;
    if (!writeFileChunk(download->path, start, data, err)) {
        failDownload(download, err, false);
        return;
    }
    download->chunks[size_t(chunk)] = 1;
    download->received += data.size();
    updateTransferProgress(download->transferId, download->received, download->size);
}

void NetworkClient::handleFileEnd(Channel& ch, Reader& r) {
    uint64_t wireId = r.u64();
    const uint8_t* hashPtr = r.takePtr(32);
    if (!r.ok() || !hashPtr) return;
    Key32 hash{};
    std::memcpy(hash.data(), hashPtr, 32);

    auto it = downloads_.find(wireId);
    if (it == downloads_.end()) return;
    auto download = it->second;
    if (download->failed) return;
    DownloadSource* source = nullptr;
    for (auto& s : download->sources)
        if (s.wireId == wireId) { source = &s; break; }
    if (!source || source->peerId != ch.peerId) return;
    source->complete = true;
    if (!download->haveHash) {
        download->expectedHash = hash;
        download->haveHash = true;
    } else if (std::memcmp(download->expectedHash.data(), hash.data(), 32) != 0) {
        failDownload(download, "sources disagree on file hash", true);
        return;
    }
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        for (auto& t : state_.transfers)
            if (t.id == download->transferId) {
                t.sourceDone++;
                break;
            }
    }
    if (download->received == download->size && download->haveHash)
        finalizeDownload(download);
}

void NetworkClient::handleFileError(Channel& ch, Reader& r) {
    uint64_t wireId = r.u64();
    std::string reason = r.str();
    auto dit = downloads_.find(wireId);
    if (dit != downloads_.end()) {
        auto download = dit->second;
        DownloadSource* source = nullptr;
        for (auto& s : download->sources)
            if (s.wireId == wireId) { source = &s; break; }
        if (source && source->peerId == ch.peerId) {
            failDownload(download, reason, false);
            return;
        }
    }
    for (auto uit = uploads_.begin(); uit != uploads_.end();) {
        if (uit->second.peerId == ch.peerId && uit->second.wireId == wireId) {
            failTransfer(uit->second.uiId, reason);
            uit = uploads_.erase(uit);
        } else {
            ++uit;
        }
    }
}

// ---------------------------------------------------------------------------
// State helpers
// ---------------------------------------------------------------------------

void NetworkClient::updateTransferProgress(uint64_t uiId, uint64_t got, uint64_t total) {
    std::lock_guard<std::mutex> lk(stateMu_);
    uint64_t now = nowMs();
    for (auto& t : state_.transfers) {
        if (t.id != uiId) continue;
        t.received = got;
        if (total) t.size = total;
        if (now - t.lastUpdateMs >= 250) {
            double dt = double(now - t.lastUpdateMs) / 1000.0;
            if (dt > 0) t.speed = double(got - t.lastBytes) / dt;
            t.lastBytes = got;
            t.lastUpdateMs = now;
        }
        t.active = !t.completed && !t.failed;
    }
}

void NetworkClient::completeTransfer(uint64_t uiId) {
    std::lock_guard<std::mutex> lk(stateMu_);
    for (auto& t : state_.transfers) {
        if (t.id != uiId) continue;
        t.received = t.size;
        t.active = false;
        t.completed = true;
        t.failed = false;
        t.speed = 0;
    }
}

void NetworkClient::failTransfer(uint64_t uiId, const std::string& why) {
    std::lock_guard<std::mutex> lk(stateMu_);
    for (auto& t : state_.transfers) {
        if (t.id != uiId) continue;
        t.active = false;
        t.failed = true;
        t.completed = false;
        t.speed = 0;
        t.error = why;
    }
}

void NetworkClient::updatePeerRoute(const std::string& peerId) {
    std::lock_guard<std::mutex> lk(stateMu_);
    NetPeer& p = ensurePeerLocked(peerId);
    p.route = RouteKind::Offline;
    p.webrtc = false;
    auto it = routes_.find(peerId);
    if (it != routes_.end() && it->second.ready) {
        Channel* ch = channelById(it->second.channelId);
        if (ch) {
            p.route = ch->direct ? RouteKind::Direct
                                 : (ch->viaBootstrap ? RouteKind::BootstrapRelay
                                                     : RouteKind::PeerRelay);
            p.webrtc = ch->webrtc;
            p.online = true;
        }
    }
    if (p.route == RouteKind::Offline) {
        auto dit = discovery_.find(peerId);
        bool opening = false;
        for (auto& [k, po] : pendingOpens_)
            if (po.targetId == peerId) opening = true;
        if ((dit != discovery_.end() && dit->second.connecting) || opening)
            p.route = RouteKind::Connecting;
    }
    p.online = p.online || p.listed || p.route != RouteKind::Offline;
    if (p.noDirect) p.noDirect = true;
    if (p.haveIndex) p.note = std::to_string(p.files.size()) + " files";
    if (p.color.empty()) p.color = peerColor(peerId);
}

NetPeer& NetworkClient::ensurePeerLocked(const std::string& id) {
    auto it = state_.peers.find(id);
    if (it != state_.peers.end()) return it->second;
    NetPeer p;
    p.id = id;
    p.color = peerColor(id);
    p.nickname = shortId(id, 4, 4);
    auto [ins, _] = state_.peers.emplace(id, std::move(p));
    (void)_;
    return ins->second;
}

void NetworkClient::pushToast(const std::string& text) {
    std::lock_guard<std::mutex> lk(stateMu_);
    state_.toasts.push_back(text);
    while (state_.toasts.size() > 8) state_.toasts.pop_front();
}

void NetworkClient::recomputeCounts() {
    size_t sharedCount = shared_.files.size();
    uint64_t sharedBytes = shared_.totalBytes;
    if (!cfg_.accountId.empty()) {
        sharedCount = 0;
        sharedBytes = 0;
        for (auto& [id, share] : channelShares_) {
            sharedCount += share.index.files.size();
            sharedBytes += share.index.totalBytes;
        }
    }
    std::lock_guard<std::mutex> lk(stateMu_);
    int d = 0, pr = 0, br = 0;
    for (auto& [id, p] : state_.peers) {
        if (p.route == RouteKind::Direct) ++d;
        else if (p.route == RouteKind::PeerRelay) ++pr;
        else if (p.route == RouteKind::BootstrapRelay) ++br;
    }
    state_.directCount = d;
    state_.peerRelayCount = pr;
    state_.bootstrapRelayCount = br;
    state_.sharedCount = sharedCount;
    state_.sharedBytes = sharedBytes;
}

} // namespace rw
