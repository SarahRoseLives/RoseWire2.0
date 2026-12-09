#include "server/bootstrap.h"
#include "server/account_verifier.h"
#include "core/channel.h"
#include "core/net.h"
#include "core/protocol.h"
#include "core/util.h"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#else
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace rw {
namespace {

volatile std::sig_atomic_t gStop = 0;
void onSignal(int) { gStop = 1; }

struct Client {
    int fd = -1;
    std::string ip;
    uint16_t remotePort = 0;
    FrameParser parser;
    std::vector<uint8_t> out;
    bool registered = false;
    bool closing = false;
    std::string id;
    std::string nickname;
    uint16_t listenPort = 0;
    bool relayCapable = false;
    std::string accountId;
    std::string accountDeviceId;
    std::string accountDeviceCert;
    std::vector<uint8_t> accountChallenge;
    uint64_t lastAccountCheck = 0;
    uint64_t lastHeard = 0;
    bool counted = false;
    bool proxyParsed = false;
    std::vector<uint8_t> proxyBuf;
};

struct IpRate {
    uint64_t windowStart = 0;
    int count = 0;
};

using Circuit = std::pair<int, uint64_t>;

class BootstrapServer {
public:
    explicit BootstrapServer(BootstrapOptions opts)
        : opts_(std::move(opts)),
          verifier_(opts_.controlUrl, opts_.serviceToken) {}

    int run() {
        cryptoInit();
        loadChannels();
        seedBuiltinChannel();
        std::string err;
        listenFd_ = createListener(opts_.host, opts_.port, err);
        if (listenFd_ < 0) {
            logError("failed to listen on %s:%u: %s", opts_.host.empty() ? "*" : opts_.host.c_str(),
                     unsigned(opts_.port), err.c_str());
            return 1;
        }
        logInfo("RoseWire bootstrap listening on %s:%u (relay %s, limits %d/%d/IP, %d/min/IP)",
                opts_.host.empty() ? "0.0.0.0" : opts_.host.c_str(), unsigned(opts_.port),
                opts_.relayEnabled ? "on" : "off", opts_.maxClients, opts_.maxClientsPerIp,
                opts_.connectionsPerMinute);

        uint64_t lastPeerList = 0;
        uint64_t lastPing = 0;
        uint64_t lastSweep = 0;
        uint64_t lastAccountCheck = 0;

        while (!gStop) {
            std::vector<struct pollfd> pfds;
            std::vector<int> who;
            pfds.push_back({(SOCKET)listenFd_, POLLIN, 0});
            who.push_back(-1);
            for (auto& [fd, c] : clients_) {
                short ev = POLLIN;
                if (!c->out.empty()) ev |= POLLOUT;
                pfds.push_back({(SOCKET)fd, ev, 0});
                who.push_back(fd);
            }

            int pr = poll(pfds.data(), pfds.size(), 200);
            if (pr < 0) {
                if (socketInterrupted(socketLastError())) continue;
                logError("poll: %s", lastSocketError().c_str());
                break;
            }

            uint64_t now = nowMs();
            for (size_t i = 0; i < pfds.size(); ++i) {
                if (who[i] == -1) {
                    if (pfds[i].revents & POLLIN) acceptClients();
                    continue;
                }
                int fd = who[i];
                auto it = clients_.find(fd);
                if (it == clients_.end()) continue;
                Client& c = *it->second;
                if (pfds[i].revents & POLLIN) readClient(c);
                if (!c.closing && (pfds[i].revents & (POLLOUT | POLLERR | POLLHUP))) flush(c);
                if (!c.closing && (pfds[i].revents & (POLLERR | POLLHUP))) c.closing = true;
            }

            // Broadcast a fresh directory regularly and keep links warm.
            if (now - lastPeerList > 3000) {
                lastPeerList = now;
                broadcastPeerList();
            }
            if (now - lastPing > 12000) {
                lastPing = now;
                Writer p = message(Msg::Ping);
                p.u64(now);
                auto frame = makeFrame(p.data());
                for (auto& [fd, c] : clients_) {
                    if (c->registered) append(c.get(), frame);
                }
            }
            if (now - lastSweep > 10000) {
                lastSweep = now;
                for (auto& [fd, c] : clients_) {
                    uint64_t limit = c->registered ? 90000 : uint64_t(opts_.registerTimeoutMs);
                    if (now - c->lastHeard > limit) {
                        logWarn("peer %s timed out", c->id.empty() ? c->ip.c_str() : shortId(c->id).c_str());
                        c->closing = true;
                    }
                }
            }
            if (verifier_.enabled() && now - lastAccountCheck > 60000) {
                lastAccountCheck = now;
                revalidateAccounts();
            }

            reapClosed();
        }

        for (auto& [fd, c] : clients_) {
            if (fd >= 0) closeSocket(fd);
        }
        clients_.clear();
        if (listenFd_ >= 0) closeSocket(listenFd_);
        logInfo("bootstrap stopped");
        return 0;
    }

private:
    bool allowConnectionRate(const std::string& ip) {
        uint64_t now = nowMs();
        if (ipRates_.size() > 10000) {
            for (auto it = ipRates_.begin(); it != ipRates_.end();) {
                if (now - it->second.windowStart > 60000) it = ipRates_.erase(it);
                else ++it;
            }
        }
        IpRate& rate = ipRates_[ip];
        if (now - rate.windowStart >= 60000) {
            rate.windowStart = now;
            rate.count = 0;
        }
        if (rate.count >= opts_.connectionsPerMinute) return false;
        rate.count++;
        return true;
    }

    bool countConnectionIp(Client& c) {
        if (ipConnections_[c.ip] >= opts_.maxClientsPerIp || !allowConnectionRate(c.ip)) {
            logWarn("rejecting bootstrap connection from %s (limits)", c.ip.c_str());
            return false;
        }
        ipConnections_[c.ip]++;
        c.counted = true;
        return true;
    }

    void acceptClients() {
        for (;;) {
            std::string ip;
            uint16_t port = 0;
            int fd = acceptConn(listenFd_, ip, port);
            if (fd < 0) break;
            if (clients_.size() >= size_t(opts_.maxClients)) {
                logWarn("rejecting bootstrap connection from %s (global limit)", ip.c_str());
                closeSocket(fd);
                continue;
            }
            auto c = std::make_unique<Client>();
            c->fd = fd;
            c->ip = ip;
            c->remotePort = port;
            c->lastHeard = nowMs();
            if (!opts_.proxyProtocol) {
                if (!countConnectionIp(*c)) {
                    closeSocket(fd);
                    continue;
                }
            }
            logInfo("connection from %s:%u", ip.c_str(), unsigned(port));
            clients_[fd] = std::move(c);
        }
    }

    bool parseProxyHeader(Client& c) {
        if (c.proxyParsed) return true;
        static const uint8_t marker[] = {'\r', '\n'};
        auto end = std::search(c.proxyBuf.begin(), c.proxyBuf.end(),
                               marker, marker + 2);
        if (end == c.proxyBuf.end()) {
            if (c.proxyBuf.size() > 256) {
                logWarn("oversized PROXY header from %s", c.ip.c_str());
                c.closing = true;
                return false;
            }
            return false;
        }
        std::string line(c.proxyBuf.begin(), end);
        std::vector<uint8_t> rest(end + 2, c.proxyBuf.end());
        c.proxyBuf.clear();
        std::istringstream in(line);
        std::string proto, family, src, dst, sport, dport;
        in >> proto >> family >> src >> dst >> sport >> dport;
        if (proto != "PROXY" || src.empty() || src == "UNKNOWN") {
            logWarn("invalid PROXY header from %s", c.ip.c_str());
            c.closing = true;
            return false;
        }
        c.ip = src;
        c.remotePort = uint16_t(std::atoi(sport.c_str()));
        c.proxyParsed = true;
        if (!countConnectionIp(c)) {
            c.closing = true;
            return false;
        }
        logInfo("proxied client %s:%u", c.ip.c_str(), unsigned(c.remotePort));
        if (!rest.empty()) c.parser.append(rest.data(), rest.size());
        return true;
    }

    void readClient(Client& c) {
        uint8_t buf[65536];
        for (;;) {
            ssize_t n = recv((SOCKET)c.fd, (char*)buf, sizeof buf, 0);
            if (n > 0) {
                c.lastHeard = nowMs();
                if (opts_.proxyProtocol && !c.proxyParsed) {
                    c.proxyBuf.insert(c.proxyBuf.end(), buf, buf + n);
                    if (!parseProxyHeader(c)) {
                        if (c.closing) return;
                        continue;
                    }
                } else {
                    c.parser.append(buf, size_t(n));
                }
                while (auto payload = c.parser.next()) {
                    handleMessage(c, *payload);
                    if (c.closing) return;
                }
                if (c.parser.error()) {
                    logWarn("frame error from %s", c.ip.c_str());
                    c.closing = true;
                    return;
                }
                continue;
            }
            if (n == 0) {
                c.closing = true;
                return;
            }
            if (socketWouldBlock(socketLastError())) return;
            c.closing = true;
            return;
        }
    }

    void flush(Client& c) {
        while (!c.out.empty()) {
            ssize_t n = send((SOCKET)c.fd, (const char*)c.out.data(), int(c.out.size()), 0);
            if (n > 0) {
                c.out.erase(c.out.begin(), c.out.begin() + n);
                continue;
            }
            if (n < 0 && socketWouldBlock(socketLastError())) return;
            c.closing = true;
            return;
        }
    }

    void append(Client* c, const std::vector<uint8_t>& frame) {
        if (!c || c->closing) return;
        if (c->out.size() + frame.size() > opts_.maxOutBytes) {
            logWarn("outbound queue overflow for %s", c->ip.c_str());
            c->closing = true;
            return;
        }
        c->out.insert(c->out.end(), frame.begin(), frame.end());
    }

    void sendPayload(Client& c, const std::vector<uint8_t>& payload) {
        append(&c, makeFrame(payload));
    }

    void sendError(Client& c, const std::string& reason) {
        logWarn("bootstrap error to %s: %s", c.ip.c_str(), reason.c_str());
        Writer w = message(Msg::Error);
        w.str(reason);
        sendPayload(c, w.data());
        // Error paths often close immediately; deliver the error before the
        // connection is reaped.
        flush(c);
    }

    void handleMessage(Client& c, const std::vector<uint8_t>& payload) {
        Reader r(payload);
        uint16_t type = r.u16();
        if (!r.ok()) return;
        switch (Msg(type)) {
        case Msg::Register: return handleRegister(c, r);
        case Msg::RegisterAuth: return handleRegisterAuth(c, r);
        case Msg::Pong: c.lastHeard = nowMs(); return;
        case Msg::Ping: {
            Writer p = message(Msg::Pong);
            p.u64(nowMs());
            sendPayload(c, p.data());
            return;
        }
        case Msg::RelayOpen: return handleRelayOpen(c, r);
        case Msg::RelayData: return handleRelayData(c, r);
        case Msg::RelayClose: return handleRelayClose(c, r);
        case Msg::RtcSignal: return handleRtcSignal(c, r);
        case Msg::ChannelPublish: return handleChannelPublish(c, r);
        case Msg::ChannelDirectoryRequest: return handleChannelDirectory(c, r);
        case Msg::MeshPresence: return handleMeshPresence(c, r);
        case Msg::MeshPeersReq: return handleMeshPeers(c, r);
        case Msg::MeshSearchReq: return handleMeshSearchReq(c, r);
        case Msg::MeshSearchRes: return handleMeshSearchRes(c, r);
        default:
            if (!c.registered) sendError(c, "register first");
            return;
        }
    }

    void handleRegister(Client& c, Reader& r) {
        if (c.registered) {
            // Duplicate Register messages must not tear down a verified link.
            // Account-bound handles cannot be changed by re-registering.
            sendError(c, "already registered");
            return;
        }
        Key32 key = readKey32(r);
        std::string nickname = r.str();
        uint16_t listenPort = r.u16();
        bool relayCapable = r.b();
        std::string accountId, accountDeviceId, accountCert;
        if (r.remaining() > 0) {
            accountId = r.str();
            accountDeviceId = r.str();
            accountCert = r.str();
        }
        if (!r.ok() || nickname.size() > 64) {
            sendError(c, "malformed register");
            c.closing = true;
            return;
        }
        bool allZero = true;
        for (auto b : key) if (b) { allZero = false; break; }
        if (allZero) {
            sendError(c, "invalid identity");
            c.closing = true;
            return;
        }

        c.id = hexEncode(key.data(), key.size());
        c.nickname = nickname.empty() ? shortId(c.id) : nickname;
        c.listenPort = listenPort;
        c.relayCapable = relayCapable;
        c.accountId = accountId;
        c.accountDeviceId = accountDeviceId;
        c.accountDeviceCert = accountCert;

        bool hasAccount = !accountId.empty() || !accountDeviceId.empty() || !accountCert.empty();
        logInfo("register from %s id=%s account=%s",
                c.ip.c_str(), shortId(c.id).c_str(), hasAccount ? "yes" : "no");
        if (hasAccount && (accountId.empty() || accountDeviceId.empty() || accountCert.empty())) {
            sendError(c, "malformed account binding");
            c.closing = true;
            return;
        }
        if (hasAccount && verifier_.enabled()) {
            c.accountChallenge = randomBytes(32);
            logInfo("sending account challenge to %s", c.ip.c_str());
            Writer w = message(Msg::RegisterChallenge);
            w.bytes(c.accountChallenge);
            sendPayload(c, w.data());
            return;
        }
        if (opts_.requireAccounts) {
            sendError(c, hasAccount ? "account verifier is not configured"
                                    : "a v2 account is required");
            c.closing = true;
            return;
        }
        if (hasAccount) {
            logWarn("accepting peer %s without account verification (control API disabled)",
                    shortId(c.id).c_str());
        }
        completeRegister(c);
    }

    void handleRegisterAuth(Client& c, Reader& r) {
        auto signature = r.bytes();
        if (!r.ok() || c.registered || c.accountChallenge.empty() ||
            c.accountId.empty() || c.accountDeviceId.empty() || c.accountDeviceCert.empty()) {
            sendError(c, "unexpected register authentication");
            c.closing = true;
            return;
        }
        AccountVerifyResult check = verifier_.verify(
            c.accountId, c.accountDeviceId, c.accountDeviceCert, c.id, c.ip,
            hexEncode(c.accountChallenge), hexEncode(signature));
        if (!check.ok) {
            logWarn("account verification failed for peer %s: %s",
                    shortId(c.id).c_str(), check.error.c_str());
            sendError(c, "account verification failed: " + check.error);
            c.closing = true;
            return;
        }
        c.accountChallenge.clear();
        if (!check.handle.empty()) c.nickname = check.handle;
        if (!check.accountId.empty()) c.accountId = check.accountId;
        completeRegister(c);
    }

    void completeRegister(Client& c) {
        auto prior = byId_.find(c.id);
        if (prior != byId_.end() && prior->second != c.fd) {
            auto old = clients_.find(prior->second);
            if (old != clients_.end()) {
                logInfo("peer %s reconnected, closing old link", shortId(c.id).c_str());
                old->second->closing = true;
            }
        }

        c.registered = true;
        c.accountChallenge.clear();
        c.lastAccountCheck = nowMs();
        byId_[c.id] = c.fd;

        Writer ok = message(Msg::RegisterOk);
        ok.u16(kProtocolVersion);
        ok.u64(nowMs());
        sendPayload(c, ok.data());
        logInfo("peer %s registered as @%s (port %u%s%s)", shortId(c.id).c_str(),
                c.nickname.c_str(), unsigned(c.listenPort), c.relayCapable ? ", relay" : "",
                c.accountId.empty() ? "" : ", account-bound");
        broadcastPeerList();
    }

    void revalidateAccounts() {
        for (auto& [fd, c] : clients_) {
            if (!c->registered || c->accountId.empty() || c->accountChallenge.size() > 0)
                continue;
            AccountVerifyResult check = verifier_.verify(
                c->accountId, c->accountDeviceId, c->accountDeviceCert, c->id, c->ip, "", "");
            if (!check.reachable) {
                logWarn("account check unavailable for %s: %s",
                        shortId(c->id).c_str(), check.error.c_str());
                continue;
            }
            if (!check.ok) {
                logWarn("closing %s: account no longer authorized: %s",
                        shortId(c->id).c_str(), check.error.c_str());
                Writer w = message(Msg::AccountBan);
                writeKey32(w, hexToKey(c->id));
                auto frame = makeFrame(w.data());
                for (auto& [fd, peer] : clients_) {
                    if (peer->registered && !peer->closing) append(peer.get(), frame);
                }
                c->closing = true;
            }
        }
    }

    Client* findClient(const std::string& id) {
        auto it = byId_.find(id);
        if (it == byId_.end()) return nullptr;
        auto cit = clients_.find(it->second);
        if (cit == clients_.end()) return nullptr;
        return cit->second.get();
    }

    void handleRelayOpen(Client& c, Reader& r) {
        Key32 targetKey = readKey32(r);
        uint64_t cid = r.u64();
        if (!r.ok() || !c.registered) {
            sendRelayFail(c, cid, "not registered");
            return;
        }
        if (!opts_.relayEnabled) {
            sendRelayFail(c, cid, "relay disabled");
            return;
        }
        std::string targetId = hexEncode(targetKey.data(), targetKey.size());
        if (targetId == c.id) {
            sendRelayFail(c, cid, "cannot relay to self");
            return;
        }
        Client* target = findClient(targetId);
        if (!target) {
            sendRelayFail(c, cid, "peer offline");
            return;
        }
        Circuit a{c.fd, cid}, b{target->fd, cid};
        if (relays_.count(a) || relays_.count(b)) {
            sendRelayFail(c, cid, "circuit id in use");
            return;
        }
        relays_[a] = target->fd;
        relays_[b] = c.fd;

        Writer inc = message(Msg::RelayIncoming);
        inc.u64(cid);
        writeKey32(inc, hexToKey(c.id));
        inc.b(true);
        sendPayload(*target, inc.data());

        Writer ok = message(Msg::RelayOpenOk);
        ok.u64(cid);
        sendPayload(c, ok.data());
        return;
    }

    void handleRelayData(Client& c, Reader& r) {
        uint64_t cid = r.u64();
        std::vector<uint8_t> blob = r.bytes();
        if (!r.ok()) return;
        auto it = relays_.find({c.fd, cid});
        if (it == relays_.end()) return;
        auto targetIt = clients_.find(it->second);
        if (targetIt == clients_.end()) {
            sendRelayClose(c, cid);
            return;
        }
        Writer w = message(Msg::RelayData);
        w.u64(cid);
        w.bytes(blob);
        sendPayload(*targetIt->second, w.data());
    }

    void handleRelayClose(Client& c, Reader& r) {
        uint64_t cid = r.u64();
        closeCircuit(c.fd, cid, true);
    }

    void loadChannels() {
        namespace fs = std::filesystem;
        channelsPath_ = opts_.dataDir.empty() ? "channels.bin" : opts_.dataDir + "/channels.bin";
        std::error_code ec;
        if (!opts_.dataDir.empty()) fs::create_directories(opts_.dataDir, ec);
        std::ifstream in(channelsPath_, std::ios::binary);
        if (!in) return;
        std::vector<uint8_t> data((std::istreambuf_iterator<char>(in)),
                                  std::istreambuf_iterator<char>());
        Reader r(data);
        uint32_t magic = r.u32();
        uint16_t version = r.u16();
        uint32_t count = r.u32();
        if (!r.ok() || magic != 0x48435752u || version != 1) {
            logWarn("channel directory %s is unreadable", channelsPath_.c_str());
            return;
        }
        size_t loaded = 0;
        for (uint32_t i = 0; i < count && r.ok(); ++i) {
            auto bytes = r.bytes();
            auto m = decodeChannelManifest(bytes);
            if (!m || m->isPrivate || !verifyChannelManifest(*m) || !validChannelName(m->name))
                continue;
            std::string id = channelIdHex(m->id);
            std::string norm = normalizeChannelName(m->name);
            auto nameIt = channelNames_.find(norm);
            if (nameIt != channelNames_.end() && nameIt->second != id) continue;
            auto it = channels_.find(id);
            if (it != channels_.end() && m->version <= it->second.version) continue;
            channels_[id] = *m;
            channelNames_[norm] = id;
            ++loaded;
        }
        logInfo("loaded %zu public channel(s) from %s", loaded, channelsPath_.c_str());
    }

    void seedBuiltinChannel() {
        const ChannelManifest& m = builtinChannelManifest();
        std::string id = channelIdHex(m.id);
        std::string norm = normalizeChannelName(m.name);
        bool changed = false;
        for (auto it = channelNames_.begin(); it != channelNames_.end();) {
            if (it->second == id && it->first != norm)
                it = channelNames_.erase(it);
            else
                ++it;
        }
        auto it = channels_.find(id);
        if (it == channels_.end() ||
            encodeChannelManifest(it->second) != encodeChannelManifest(m)) {
            channels_[id] = m;
            changed = true;
        }
        if (channelNames_[norm] != id) {
            channelNames_[norm] = id;
            changed = true;
        }
        if (changed) saveChannels();
        logInfo("built-in channel #%s ready", m.name.c_str());
    }

    void saveChannels() {
        namespace fs = std::filesystem;
        std::error_code ec;
        if (!opts_.dataDir.empty()) fs::create_directories(opts_.dataDir, ec);
        Writer w;
        w.u32(0x48435752u);
        w.u16(1);
        w.u32(uint32_t(channels_.size()));
        for (auto& [id, m] : channels_) w.bytes(encodeChannelManifest(m));
        std::string tmp = channelsPath_ + ".tmp";
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out) {
                logWarn("cannot write channel directory %s", tmp.c_str());
                return;
            }
            const auto& d = w.data();
            out.write(reinterpret_cast<const char*>(d.data()), std::streamsize(d.size()));
        }
        fs::rename(tmp, channelsPath_, ec);
        fs::permissions(channelsPath_,
                        fs::perms::owner_read | fs::perms::owner_write,
                        fs::perm_options::replace, ec);
    }

    void channelFail(Client& c, const std::string& reason, const Key32& id = Key32{}) {
        Writer w = message(Msg::ChannelPublishFail);
        writeKey32(w, id);
        w.str(reason);
        sendPayload(c, w.data());
    }

    void handleChannelPublish(Client& c, Reader& r) {
        auto bytes = r.bytes();
        if (!r.ok() || bytes.size() > 64 * 1024) { channelFail(c, "malformed channel"); return; }
        auto m = decodeChannelManifest(bytes);
        if (!m) { channelFail(c, "malformed channel"); return; }
        if (m->isPrivate) { channelFail(c, "private channels are not published"); return; }
        if (!verifyChannelManifest(*m)) { channelFail(c, "invalid channel signature", m->id); return; }
        if (isBuiltinChannel(m->id)) {
            channelFail(c, "built-in channel is immutable", m->id);
            return;
        }
        if (!validChannelName(m->name)) { channelFail(c, "invalid channel name", m->id); return; }
        if (channels_.size() >= 2000) { channelFail(c, "channel directory is full", m->id); return; }

        std::string id = channelIdHex(m->id);
        std::string norm = normalizeChannelName(m->name);
        auto nameIt = channelNames_.find(norm);
        if (nameIt != channelNames_.end() && nameIt->second != id) {
            channelFail(c, "channel name is already taken", m->id);
            return;
        }
        auto existing = channels_.find(id);
        if (existing != channels_.end()) {
            if (std::memcmp(existing->second.creator.data(), m->creator.data(), 32) != 0) {
                channelFail(c, "creator mismatch", m->id);
                return;
            }
            if (m->version <= existing->second.version) {
                channelFail(c, "channel version is not newer", m->id);
                return;
            }
            std::string oldNorm = normalizeChannelName(existing->second.name);
            if (oldNorm != norm) channelNames_.erase(oldNorm);
        }
        channelNames_[norm] = id;
        channels_[id] = *m;
        saveChannels();

        Writer ok = message(Msg::ChannelPublishOk);
        ok.bytes(encodeChannelManifest(*m));
        sendPayload(c, ok.data());
        logInfo("public channel #%s (%s) published by %s", m->name.c_str(), id.c_str(),
                c.nickname.c_str());
    }

    void handleChannelDirectory(Client& c, Reader& /*r*/) {
        Writer w = message(Msg::ChannelDirectory);
        uint16_t count = uint16_t(std::min<size_t>(channels_.size(), 65535));
        w.u16(count);
        uint16_t sent = 0;
        for (auto& [id, m] : channels_) {
            if (sent >= count) break;
            w.bytes(encodeChannelManifest(m));
            ++sent;
        }
        sendPayload(c, w.data());
    }

    void handleMeshPresence(Client& c, Reader& r) {
        Key32 channel = readKey32(r);
        uint8_t action = r.u8();
        if (!r.ok() || !c.registered || c.id.empty()) return;
        std::string id = channelIdHex(channel);
        if (action == 0) {
            meshRooms_[id][c.id] = nowMs();
        } else {
            auto it = meshRooms_.find(id);
            if (it != meshRooms_.end()) {
                it->second.erase(c.id);
                if (it->second.empty()) meshRooms_.erase(it);
            }
        }
    }

    void handleMeshPeers(Client& c, Reader& r) {
        Key32 channel = readKey32(r);
        if (!r.ok() || !c.registered) return;
        std::string id = channelIdHex(channel);
        uint64_t now = nowMs();
        auto it = meshRooms_.find(id);
        if (it != meshRooms_.end()) {
            for (auto pit = it->second.begin(); pit != it->second.end();) {
                if (now - pit->second > 20000) pit = it->second.erase(pit);
                else ++pit;
            }
        }
        Writer w = message(Msg::MeshPeers);
        writeKey32(w, channel);
        std::vector<Client*> peers;
        if (it != meshRooms_.end()) {
            for (auto& [pid, seen] : it->second) {
                auto byIt = byId_.find(pid);
                if (byIt == byId_.end()) continue;
                auto cit = clients_.find(byIt->second);
                if (cit == clients_.end() || cit->second->closing) continue;
                peers.push_back(cit->second.get());
            }
        }
        w.u16(uint16_t(std::min<size_t>(peers.size(), 65535)));
        for (auto* p : peers) {
            PeerInfo info;
            info.id = p->id;
            info.nickname = p->nickname;
            info.host = p->ip;
            info.port = p->listenPort;
            info.relayCapable = p->relayCapable;
            info.online = true;
            info.lastSeen = p->lastHeard;
            writePeer(w, info);
        }
        sendPayload(c, w.data());
    }

    void handleMeshSearchReq(Client& c, Reader& r) {
        Key32 channel = readKey32(r);
        uint64_t searchId = r.u64();
        auto cipher = r.bytes();
        if (!r.ok() || !c.registered || cipher.empty()) return;
        std::string id = channelIdHex(channel);
        auto it = meshRooms_.find(id);
        if (it == meshRooms_.end()) return;
        Writer w = message(Msg::MeshSearchForward);
        writeKey32(w, channel);
        w.u64(searchId);
        writeKey32(w, hexToKey(c.id));
        w.bytes(cipher);
        auto frame = makeFrame(w.data());
        for (auto& [pid, _] : it->second) {
            if (pid == c.id) continue;
            auto byIt = byId_.find(pid);
            if (byIt == byId_.end()) continue;
            auto cit = clients_.find(byIt->second);
            if (cit == clients_.end() || cit->second->closing) continue;
            append(cit->second.get(), frame);
        }
    }

    void handleMeshSearchRes(Client& c, Reader& r) {
        Key32 channel = readKey32(r);
        uint64_t searchId = r.u64();
        Key32 requester = readKey32(r);
        auto cipher = r.bytes();
        if (!r.ok() || !c.registered || cipher.empty()) return;
        std::string requesterId = channelIdHex(requester);
        Client* target = findClient(requesterId);
        if (!target) return;
        Writer w = message(Msg::MeshSearchResult);
        writeKey32(w, channel);
        w.u64(searchId);
        writeKey32(w, hexToKey(c.id));
        w.bytes(cipher);
        sendPayload(*target, w.data());
    }

    void handleRtcSignal(Client& c, Reader& r) {
        Key32 from = readKey32(r);
        Key32 to = readKey32(r);
        uint8_t kind = r.u8();
        std::string mid = r.str();
        std::string payload = r.str();
        if (!r.ok() || !c.registered) return;
        std::string fromId = hexEncode(from.data(), from.size());
        if (fromId != c.id) return; // never trust a spoofed sender field
        std::string toId = hexEncode(to.data(), to.size());
        if (toId == c.id) return;
        Client* target = findClient(toId);
        if (!target) return;
        Writer w = message(Msg::RtcSignal);
        writeKey32(w, hexToKey(c.id));
        writeKey32(w, to);
        w.u8(kind);
        w.str(mid);
        w.str(payload);
        sendPayload(*target, w.data());
    }

    void sendRelayFail(Client& c, uint64_t cid, const std::string& reason) {
        Writer w = message(Msg::RelayOpenFail);
        w.u64(cid);
        w.str(reason);
        sendPayload(c, w.data());
    }

    void sendRelayClose(Client& c, uint64_t cid) {
        Writer w = message(Msg::RelayClose);
        w.u64(cid);
        sendPayload(c, w.data());
    }

    void closeCircuit(int fromFd, uint64_t cid, bool notify) {
        auto it = relays_.find({fromFd, cid});
        if (it == relays_.end()) return;
        int otherFd = it->second;
        relays_.erase(it);
        relays_.erase({otherFd, cid});
        if (notify) {
            auto other = clients_.find(otherFd);
            if (other != clients_.end()) sendRelayClose(*other->second, cid);
        }
    }

    void broadcastPeerList() {
        Writer w = message(Msg::PeerList);
        uint16_t count = 0;
        for (auto& [fd, c] : clients_) {
            if (c->registered && !c->closing && count < 65535) ++count;
        }
        w.u16(count);
        for (auto& [fd, c] : clients_) {
            if (!c->registered || c->closing) continue;
            PeerInfo p;
            p.id = c->id;
            p.nickname = c->nickname;
            p.host = c->ip;
            p.port = c->listenPort;
            p.relayCapable = c->relayCapable;
            p.online = true;
            p.lastSeen = c->lastHeard;
            writePeer(w, p);
        }
        auto frame = makeFrame(w.data());
        for (auto& [fd, c] : clients_) {
            if (c->registered) append(c.get(), frame);
        }
    }

    static Key32 hexToKey(const std::string& hex) {
        Key32 k{};
        auto v = hexDecode(hex);
        std::memcpy(k.data(), v.data(), std::min<size_t>(v.size(), 32));
        return k;
    }

    void reapClosed() {
        bool changed = false;
        for (auto it = clients_.begin(); it != clients_.end();) {
            Client& c = *it->second;
            if (!c.closing) { ++it; continue; }
            changed = true;
            // Tear down any relay circuits involving this connection.
            std::vector<uint64_t> cids;
            for (auto& [circ, other] : relays_) {
                if (circ.first == c.fd) cids.push_back(circ.second);
            }
            for (uint64_t cid : cids) closeCircuit(c.fd, cid, true);

            if (c.counted) {
                auto iit = ipConnections_.find(c.ip);
                if (iit != ipConnections_.end()) {
                    if (--iit->second <= 0) ipConnections_.erase(iit);
                }
                c.counted = false;
            }
            if (c.registered) {
                auto bi = byId_.find(c.id);
                if (bi != byId_.end() && bi->second == c.fd) byId_.erase(bi);
                for (auto mit = meshRooms_.begin(); mit != meshRooms_.end();) {
                    mit->second.erase(c.id);
                    if (mit->second.empty()) mit = meshRooms_.erase(mit);
                    else ++mit;
                }
                logInfo("peer %s disconnected", shortId(c.id).c_str());
            }
            closeSocket(c.fd);
            it = clients_.erase(it);
        }
        if (changed) broadcastPeerList();
    }

    BootstrapOptions opts_;
    AccountVerifier verifier_;
    int listenFd_ = -1;
    std::unordered_map<int, std::unique_ptr<Client>> clients_;
    std::unordered_map<std::string, int> ipConnections_;
    std::unordered_map<std::string, IpRate> ipRates_;
    std::unordered_map<std::string, int> byId_;
    std::map<Circuit, int> relays_;
    std::map<std::string, ChannelManifest> channels_;
    std::unordered_map<std::string, std::string> channelNames_;
    std::unordered_map<std::string, std::unordered_map<std::string, uint64_t>> meshRooms_;
    std::string channelsPath_;
};

} // namespace

int runBootstrap(const BootstrapOptions& opts) {
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
#endif
    signal(SIGINT, onSignal);
    signal(SIGTERM, onSignal);
    BootstrapServer server(opts);
    return server.run();
}

} // namespace rw
