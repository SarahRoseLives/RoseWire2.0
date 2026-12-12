#include "client/account.h"
#include "client/network.h"
#include "core/crypto.h"
#include "core/net.h"
#include "core/util.h"
#include "rosewire_version.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
using namespace rw;

namespace {

void usage(const char* argv0) {
    std::printf(
        "RoseWire headless peer (no GUI)\n"
        "Usage: %s [--bootstrap host:port] --nick NAME [options]\n"
        "  --bootstrap <host:port> bootstrap server (default rosewire.network:9447)\n"
        "  --bootstrap-tls      use TLS for the bootstrap link\n"
        "  --bootstrap-fallback <port> try this TLS port after repeated failures\n"
        "  --bootstrap-ca <file> CA bundle for bootstrap TLS\n"
        "  --account-server <url> v2 account server, e.g. https://rosewire.network\n"
        "  --account-password <p> account password (or ROSEWIRE_ACCOUNT_PASSWORD)\n"
        "  --register             create the account if no saved session exists\n"
        "  --join-builtin         join the built-in #RoseWire channel\n"
        "  --channel-share <dir>  share a directory in the built-in channel\n"
        "  --shared-channel <name> <dir>  join and share a public channel (repeatable)\n"
        "  --run-forever          keep running (for systemd/headless use)\n"
        "  --quiet                suppress periodic status lines\n"
        "  --share <dir>          shared directory\n"
        "  --downloads <dir>      download directory\n"
        "  --config <dir>         identity/config directory\n"
        "  --stun <url|none>      STUN server (default stun:stun.l.google.com:19302)\n"
        "  --turn <url>           TURN server, e.g. turn:turn.rosewire.network:3478\n"
        "  --turn-user <user>     TURN credential username\n"
        "  --turn-pass <pass>     TURN credential password\n"
        "  --turn-only            Force WebRTC through TURN (NAT test mode)\n"
        "  --rtc-ports <a-b>      WebRTC UDP port range (for firewalled hosts)\n"
        "  --webrtc-only          disable TCP direct links (test ICE only)\n"
        "  --relay-only           disable all direct links\n"
        "  --no-direct <handle>   never link directly to this handle (repeatable)\n"
        "  --seconds <n>          run time (default 30; 60 with --get)\n"
        "  --say <text>           send a chat message to the first joined channel\n"
        "  --create-public <name> create and join a public channel\n"
        "  --create-private <name> create a private channel\n"
        "  --join-public <id>     join a public channel by id\n"
        "  --import-code <code>   import a private invite code\n"
        "  --invite <peer>        invite a peer (nickname) to the private channel\n"
        "  --get-peer <handle>    peer to download from\n"
        "  --get-file <name>      file name to download\n"
        "  --version               show version\n"
        "  --json                 print a final JSON summary\n",
        argv0);
}

std::string defaultConfigDir() {
#ifdef _WIN32
    const char* appdata = getenv("APPDATA");
    return std::string(appdata ? appdata : ".") + "/RoseWire";
#else
    const char* home = getenv("HOME");
    return std::string(home ? home : ".") + "/.config/rosewire";
#endif
}

uint64_t nowMsLocal() { return nowMs(); }

} // namespace

int main(int argc, char** argv) {
    ClientConfig cfg;
    std::string bootstrap = "rosewire.network:9447";
    std::string say, getPeer, getFile;
    std::string createPublic, createPrivate, joinPublic, importCode, invitePeer;
    std::string accountServer, channelShare;
    std::vector<std::pair<std::string, std::string>> sharedChannels;
    std::string accountPassword = getenv("ROSEWIRE_ACCOUNT_PASSWORD") ? getenv("ROSEWIRE_ACCOUNT_PASSWORD") : "";
    int seconds = 0;
    bool json = false;
    bool bootstrapExplicit = false;
    bool registerAccount = false;
    bool joinBuiltin = false;
    bool runForever = false;
    bool quiet = false;

    if (const char* v = getenv("ROSEWIRE_TURN_URL"); v && *v) cfg.turnServer = v;
    if (const char* v = getenv("ROSEWIRE_TURN_USER"); v && *v) cfg.turnUser = v;
    if (const char* v = getenv("ROSEWIRE_TURN_PASS"); v && *v) cfg.turnPass = v;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&](std::string& out) -> bool {
            if (i + 1 >= argc) return false;
            out = argv[++i];
            return true;
        };
        std::string v;
        if (a == "--bootstrap") { if (!next(bootstrap)) { usage(argv[0]); return 2; } bootstrapExplicit = true; }
        else if (a == "--bootstrap-tls") cfg.bootstrapTls = true;
        else if (a == "--bootstrap-fallback") { if (!next(v)) { usage(argv[0]); return 2; } cfg.bootstrapFallbackPort = uint16_t(std::atoi(v.c_str())); }
        else if (a == "--bootstrap-ca") { if (!next(cfg.bootstrapTlsCa)) { usage(argv[0]); return 2; } }
        else if (a == "--account-server") { if (!next(accountServer)) { usage(argv[0]); return 2; } }
        else if (a == "--account-password") { if (!next(accountPassword)) { usage(argv[0]); return 2; } }
        else if (a == "--register") registerAccount = true;
        else if (a == "--join-builtin") joinBuiltin = true;
        else if (a == "--channel-share") { if (!next(channelShare)) { usage(argv[0]); return 2; } channelShare = expandHome(channelShare); }
        else if (a == "--shared-channel") {
            std::string name, dir;
            if (!next(name) || !next(dir) || name.empty()) { usage(argv[0]); return 2; }
            sharedChannels.push_back({name, expandHome(dir)});
        }
        else if (a == "--run-forever") runForever = true;
        else if (a == "--quiet") quiet = true;
        else if (a == "--nick") { if (!next(cfg.nickname)) { usage(argv[0]); return 2; } }
        else if (a == "--share") { if (!next(cfg.shareDir)) { usage(argv[0]); return 2; } cfg.shareDir = expandHome(cfg.shareDir); }
        else if (a == "--downloads") { if (!next(cfg.downloadDir)) { usage(argv[0]); return 2; } cfg.downloadDir = expandHome(cfg.downloadDir); }
        else if (a == "--config") { if (!next(cfg.configDir)) { usage(argv[0]); return 2; } cfg.configDir = expandHome(cfg.configDir); }
        else if (a == "--stun") { if (!next(cfg.stunServer)) { usage(argv[0]); return 2; } }
        else if (a == "--turn") { if (!next(cfg.turnServer)) { usage(argv[0]); return 2; } }
        else if (a == "--turn-user") { if (!next(cfg.turnUser)) { usage(argv[0]); return 2; } }
        else if (a == "--turn-pass") { if (!next(cfg.turnPass)) { usage(argv[0]); return 2; } }
        else if (a == "--turn-only") { cfg.turnOnly = true; cfg.webrtcOnly = true; }
        else if (a == "--rtc-ports") {
            if (!next(v)) { usage(argv[0]); return 2; }
            auto dash = v.find('-');
            if (dash != std::string::npos) {
                cfg.rtcPortBegin = uint16_t(atoi(v.substr(0, dash).c_str()));
                cfg.rtcPortEnd = uint16_t(atoi(v.substr(dash + 1).c_str()));
            }
        }
        else if (a == "--webrtc-only") { cfg.webrtcOnly = true; }
        else if (a == "--relay-only") { cfg.forceRelay = true; }
        else if (a == "--no-direct") { if (!next(v)) { usage(argv[0]); return 2; } cfg.noDirectNames.push_back(v); }
        else if (a == "--seconds") { if (!next(v)) { usage(argv[0]); return 2; } seconds = atoi(v.c_str()); }
        else if (a == "--say") { if (!next(say)) { usage(argv[0]); return 2; } }
        else if (a == "--create-public") { if (!next(createPublic)) { usage(argv[0]); return 2; } }
        else if (a == "--create-private") { if (!next(createPrivate)) { usage(argv[0]); return 2; } }
        else if (a == "--join-public") { if (!next(joinPublic)) { usage(argv[0]); return 2; } }
        else if (a == "--import-code") { if (!next(importCode)) { usage(argv[0]); return 2; } }
        else if (a == "--invite") { if (!next(invitePeer)) { usage(argv[0]); return 2; } }
        else if (a == "--get-peer") { if (!next(getPeer)) { usage(argv[0]); return 2; } }
        else if (a == "--get-file") { if (!next(getFile)) { usage(argv[0]); return 2; } }
        else if (a == "--version") {
            std::printf("RoseWire %.*s (%s)\n", int(rw::kAppVersion.size()),
                        rw::kAppVersion.data(), std::string(rw::kUpdateChannel).c_str());
            return 0;
        }
        else if (a == "--json") { json = true; }
        else if (a == "--help" || a == "-h") { usage(argv[0]); return 0; }
        else { std::fprintf(stderr, "unknown option: %s\n", a.c_str()); usage(argv[0]); return 2; }
    }

    if (bootstrap.empty()) bootstrap = "rosewire.network:9447";
    if (!accountServer.empty() && !bootstrapExplicit) {
        bootstrap = "rosewire.network:443";
        cfg.bootstrapTls = true;
        cfg.bootstrapFallbackPort = 9448;
    }
    if (cfg.nickname.empty()) cfg.nickname = "peer";
    if (cfg.configDir.empty()) cfg.configDir = defaultConfigDir();
    if (cfg.shareDir.empty()) cfg.shareDir = expandHome("~/RoseWire/shared");
    if (cfg.downloadDir.empty()) cfg.downloadDir = expandHome("~/RoseWire/downloads");
    std::string host;
    uint16_t bport = 9447;
    parseHostPort(bootstrap, host, bport, 9447);
    cfg.bootstrapHost = host;
    cfg.bootstrapPort = bport;

    std::error_code ec;
    fs::create_directories(cfg.configDir, ec);
    fs::create_directories(cfg.shareDir, ec);
    fs::create_directories(cfg.downloadDir, ec);
    if (!channelShare.empty()) fs::create_directories(channelShare, ec);
    for (auto& [name, dir] : sharedChannels) {
        (void)name;
        fs::create_directories(dir, ec);
    }

    cryptoInit();
    Identity identity = Identity::loadOrCreate(cfg.configDir + "/identity.key");
    identity.nickname = cfg.nickname;

    std::unique_ptr<AccountClient> account;
    if (!accountServer.empty()) {
        account = std::make_unique<AccountClient>(accountServer, cfg.configDir);
        std::string accountErr;
        bool restored = account->hasStoredSession() && account->loadSession(accountErr);
        if (!restored) {
            if (accountPassword.empty()) {
                std::fprintf(stderr, "account session unavailable and no account password supplied: %s\n",
                             accountErr.empty() ? "not logged in" : accountErr.c_str());
                return 1;
            }
            bool ok = false;
            if (registerAccount)
                ok = account->registerAccount(cfg.nickname, accountPassword, identity, accountErr);
            else
                ok = account->login(cfg.nickname, accountPassword, identity, accountErr);
            if (!ok) {
                std::fprintf(stderr, "account login failed: %s\n", accountErr.c_str());
                return 1;
            }
        }
        if (!account->hasSession()) {
            std::fprintf(stderr, "account session is not active\n");
            return 1;
        }
        const auto& ai = account->info();
        if (!ai.handle.empty()) cfg.nickname = ai.handle;
        identity.nickname = cfg.nickname;
        cfg.accountId = ai.accountId;
        cfg.accountDeviceId = ai.deviceId;
        cfg.accountDeviceCert = ai.deviceCert;
        cfg.accountSigningKey = ai.serverSigningKey;
        if (cfg.turnUser.empty() || cfg.turnPass.empty()) {
            TurnCredentials turn;
            std::string turnErr;
            if (account->fetchTurnCredentials(turn, turnErr)) {
                cfg.turnServer = turn.url;
                cfg.turnUser = turn.username;
                cfg.turnPass = turn.password;
            } else if (turnErr.find("HTTP 404") == std::string::npos) {
                logWarn("TURN credentials unavailable: %s", turnErr.c_str());
            }
        }
        if (!account->recoveryCodes().empty()) {
            std::string rcPath = cfg.configDir + "/recovery-codes.txt";
            std::ofstream rc(rcPath, std::ios::trunc);
            if (rc) {
                for (const auto& code : account->recoveryCodes()) rc << code << "\n";
                rc.close();
                fs::permissions(rcPath, fs::perms::owner_read | fs::perms::owner_write,
                                fs::perm_options::replace, ec);
            }
            std::printf("RECOVERY_CODES %s\n", rcPath.c_str());
        }
    }

    if (seconds <= 0) seconds = getFile.empty() ? 30 : 90;
    if (quiet) setLogQuiet(true);

    NetworkClient net;
    std::string err;
    if (!net.start(cfg, identity, err)) {
        std::fprintf(stderr, "start failed: %s\n", err.c_str());
        return 1;
    }
    logInfo("headless peer @%s online, bootstrap %s:%u, stun %s, turn %s", cfg.nickname.c_str(),
            cfg.bootstrapHost.c_str(), unsigned(cfg.bootstrapPort),
            cfg.stunServer.empty() ? "none" : cfg.stunServer.c_str(),
            cfg.turnUser.empty() ? "disabled" : cfg.turnServer.c_str());
    std::string builtinId = channelIdHex(builtinChannelManifest().id);
    if (joinBuiltin) net.joinPublicChannel(builtinId);
    if (!channelShare.empty()) net.setChannelShare(builtinId, channelShare);
    if (!sharedChannels.empty()) net.requestChannelDirectory();
    if (!createPublic.empty()) net.createChannel(createPublic, "headless", false);
    if (!createPrivate.empty()) net.createChannel(createPrivate, "headless", true);
    if (!importCode.empty()) net.importInviteCode(importCode);
    if (!joinPublic.empty()) net.requestChannelDirectory();

    uint64_t start = nowMsLocal();
    uint64_t deadline = runForever ? UINT64_MAX : start + uint64_t(seconds) * 1000;
    uint64_t statusEvery = runForever ? 60000 : 2000;
    bool said = false;
    bool inviteSent = false;
    uint64_t lastShareScan = start;
    uint64_t lastDirectoryRequest = start;
    std::vector<bool> sharedJoinIssued(sharedChannels.size(), false);
    std::vector<bool> sharedSet(sharedChannels.size(), false);
    std::vector<uint64_t> sharedJoinAt(sharedChannels.size(), 0);
    std::vector<std::string> sharedIds(sharedChannels.size());
    std::vector<uint64_t> sharedLastScan(sharedChannels.size(), start);
    uint64_t bootstrapDownSince = 0;
    bool joinIssued = false;
    bool requested = false;
    uint64_t requestAt = 0;
    bool transferDone = false;
    bool transferFailed = false;
    std::string transferPath;
    std::set<std::string> seenChat;
    std::string lastStatus;
    uint64_t lastPrint = 0;

    while (runForever || nowMsLocal() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        uint64_t now = nowMsLocal();
        if (!channelShare.empty() && now - lastShareScan >= 30000) {
            // Pick up files added to or removed from the share without a
            // service restart.
            net.rescanChannelShare(builtinId);
            lastShareScan = now;
        }
        for (size_t i = 0; i < sharedChannels.size(); ++i) {
            if (sharedSet[i] && now - sharedLastScan[i] >= 30000) {
                net.rescanChannelShare(sharedIds[i]);
                sharedLastScan[i] = now;
            }
        }
        bool needDirectory = false;
        for (size_t i = 0; i < sharedChannels.size(); ++i)
            if (!sharedSet[i]) needDirectory = true;
        if (needDirectory && now - lastDirectoryRequest >= 5000) {
            net.requestChannelDirectory();
            lastDirectoryRequest = now;
        }
        for (size_t i = 0; i < sharedChannels.size(); ++i) {
            if (sharedJoinIssued[i] && !sharedSet[i] && sharedJoinAt[i] != 0 &&
                now - sharedJoinAt[i] > 15000) {
                sharedJoinIssued[i] = false;
            }
        }

        struct RouteInfo { std::string nick; RouteKind route; bool webrtc; };
        std::vector<RouteInfo> routes;
        std::vector<std::string> newChats;
        bool bootstrapOnline = false;
        bool haveTarget = false;
        bool dirHasJoin = false;
        bool alreadyJoined = false;
        bool sayHasPeer = false;
        std::string targetId;
        std::string sayChannel;
        std::string privateChannel;
        std::string inviteTarget;
        std::vector<std::string> channelLabels;
        std::map<std::string, std::string> joinedByName;
        std::map<std::string, std::string> directoryByName;
        {
            std::lock_guard<std::mutex> lk(net.mutex());
            NetState& st = net.state();
            bootstrapOnline = st.bootstrapOnline;
            for (auto& [id, p] : st.peers) {
                routes.push_back({p.nickname, p.route, p.webrtc});
                if (p.nickname == getPeer) {
                    haveTarget = true;
                    targetId = id;
                }
            }
            for (auto& ch : st.channels) {
                if (ch.joined)
                    joinedByName[normalizeChannelName(ch.manifest.name)] =
                        channelIdHex(ch.manifest.id);
                if (!joinPublic.empty() && channelIdHex(ch.manifest.id) == joinPublic && ch.joined)
                    alreadyJoined = true;
                if (ch.joined && sayChannel.empty()) sayChannel = channelIdHex(ch.manifest.id);
                if (ch.joined && channelIdHex(ch.manifest.id) == sayChannel) {
                    for (auto& member : ch.roster.members)
                        if (channelIdHex(member) != st.localId) sayHasPeer = true;
                }
                if (ch.manifest.isPrivate && ch.joined && privateChannel.empty())
                    privateChannel = channelIdHex(ch.manifest.id);
                channelLabels.push_back("#" + ch.manifest.name + (ch.joined ? "" : "(pending)"));
                for (auto& m : ch.messages) {
                    if (m.system || m.senderName == cfg.nickname) continue;
                    if (seenChat.insert(m.id).second)
                        newChats.push_back("@" + m.senderName + ": " + m.text);
                }
            }
            for (auto& m : st.directory)
                directoryByName[normalizeChannelName(m.name)] = channelIdHex(m.id);
            if (!joinPublic.empty()) {
                for (auto& m : st.directory)
                    if (channelIdHex(m.id) == joinPublic) dirHasJoin = true;
            }
            if (!invitePeer.empty()) {
                for (auto& [pid, p] : st.peers) {
                    if (p.nickname == invitePeer) {
                        inviteTarget = pid;
                        break;
                    }
                }
            }

            if (requested) {
                for (auto& t : st.transfers) {
                    if (getFile.empty() || t.fileName == getFile) {
                        if (t.completed) { transferDone = true; transferPath = t.path; }
                        if (t.failed) transferFailed = true;
                    }
                }
            }
        }

        uint64_t lastBootstrap = net.bootstrapLastRecvMs();
        bool bootstrapFresh = bootstrapOnline && lastBootstrap != 0 &&
                              now - lastBootstrap < 30000;
        if (bootstrapFresh) {
            bootstrapDownSince = 0;
        } else if (bootstrapDownSince == 0) {
            bootstrapDownSince = now;
        } else if (now - bootstrapDownSince > 30000) {
            // In-process TLS reconnects have proven unreliable after a
            // bootstrap restart. Exit and let systemd start a clean process.
            std::fprintf(stderr, "bootstrap unavailable for 30s; restarting peer\n");
            std::fflush(stderr);
            std::_Exit(1);
        }

        for (auto& line : newChats) {
            std::printf("RECV_CHAT %s\n", line.c_str());
            std::fflush(stdout);
        }

        if (!joinPublic.empty() && !joinIssued && !alreadyJoined && dirHasJoin) {
            net.joinPublicChannel(joinPublic);
            joinIssued = true;
            std::printf("JOINING %s\n", joinPublic.c_str());
            std::fflush(stdout);
        }

        for (size_t i = 0; i < sharedChannels.size(); ++i) {
            std::string norm = normalizeChannelName(sharedChannels[i].first);
            auto jit = joinedByName.find(norm);
            if (jit != joinedByName.end()) {
                if (!sharedSet[i]) {
                    sharedIds[i] = jit->second;
                    net.setChannelShare(sharedIds[i], sharedChannels[i].second);
                    sharedSet[i] = true;
                    sharedLastScan[i] = now;
                    std::printf("SHARED #%s %s\n", sharedChannels[i].first.c_str(),
                                sharedChannels[i].second.c_str());
                    std::fflush(stdout);
                }
                continue;
            }
            if (sharedJoinIssued[i]) continue;
            auto dit = directoryByName.find(norm);
            if (dit == directoryByName.end()) continue;
            net.joinPublicChannel(dit->second);
            sharedJoinIssued[i] = true;
            sharedJoinAt[i] = now;
            std::printf("JOINING #%s (%s)\n", sharedChannels[i].first.c_str(),
                        dit->second.c_str());
            std::fflush(stdout);
        }

        if (!say.empty() && !said && bootstrapOnline && !sayChannel.empty() && sayHasPeer) {
            net.sendChannelChat(sayChannel, say);
            said = true;
            std::printf("SENT_CHAT %s\n", say.c_str());
            std::fflush(stdout);
        }

        if (!invitePeer.empty() && !inviteSent && !privateChannel.empty() &&
            !inviteTarget.empty()) {
            net.inviteToChannel(privateChannel, inviteTarget);
            inviteSent = true;
            std::printf("INVITED @%s\n", invitePeer.c_str());
            std::fflush(stdout);
        }

        if (!getPeer.empty() && !getFile.empty() && !requested && haveTarget) {
            std::string fileId;
            std::string fileName;
            {
                std::lock_guard<std::mutex> lk(net.mutex());
                auto it = net.state().peers.find(targetId);
                if (it != net.state().peers.end() && it->second.haveIndex) {
                    for (auto& f : it->second.files) {
                        if (f.name == getFile) {
                            fileId = hexEncode(f.id.data(), 32);
                            fileName = f.name;
                            break;
                        }
                    }
                }
            }
            if (!fileId.empty()) {
                net.requestFile(targetId, fileId);
                requested = true;
                requestAt = now;
                std::printf("REQUESTED %s from @%s\n", fileName.c_str(), getPeer.c_str());
                std::fflush(stdout);
            }
        }

        if (!quiet && now - lastPrint > statusEvery) {
            lastPrint = now;
            std::string line = "STATUS bootstrap=" + std::string(bootstrapOnline ? "up" : "down");
            for (auto& ri : routes)
                line += " " + ri.nick + "=" + routeLabel(ri.route) + (ri.webrtc ? "/RTC" : "");
            if (!channelLabels.empty()) {
                line += " channels=";
                for (auto& label : channelLabels) line += label + ",";
            }
            std::printf("%s\n", line.c_str());
            std::fflush(stdout);
            lastStatus = line;
        }

        if (!runForever && transferDone) break;
        if (!runForever && transferFailed) break;
        if (!runForever && requested && now - requestAt > 60000) break;
    }

    bool ok = transferDone || (getFile.empty() && !transferFailed);
    if (getFile.empty()) ok = true;
    if (!getFile.empty() && !requested) ok = false;

    if (json) {
        std::lock_guard<std::mutex> lk(net.mutex());
        NetState& st = net.state();
        std::printf("{\"nickname\":\"%s\",\"bootstrap\":%s,\"peers\":[", cfg.nickname.c_str(),
                    st.bootstrapOnline ? "true" : "false");
        bool first = true;
        for (auto& [id, p] : st.peers) {
            if (!first) std::printf(",");
            first = false;
            std::printf("{\"name\":\"%s\",\"route\":\"%s\",\"webrtc\":%s,\"files\":%zu}",
                        p.nickname.c_str(), routeLabel(p.route), p.webrtc ? "true" : "false",
                        p.files.size());
        }
        std::printf("],\"requested\":%s,\"completed\":%s,\"failed\":%s",
                    requested ? "true" : "false", transferDone ? "true" : "false",
                    transferFailed ? "true" : "false");
        if (!transferPath.empty()) std::printf(",\"path\":\"%s\"", transferPath.c_str());
        std::printf("}\n");
    } else {
        {
            std::lock_guard<std::mutex> lk(net.mutex());
            NetState& st = net.state();
            std::string line = "FINAL bootstrap=" + std::string(st.bootstrapOnline ? "up" : "down");
            for (auto& [id, p] : st.peers)
                line += " " + p.nickname + "=" + routeLabel(p.route) + (p.webrtc ? "/RTC" : "");
            std::printf("%s\n", line.c_str());
        }
        std::printf("RESULT ok=%d requested=%d completed=%d failed=%d path=%s\n", ok ? 1 : 0,
                    requested ? 1 : 0, transferDone ? 1 : 0, transferFailed ? 1 : 0,
                    transferPath.c_str());
    }
    std::fflush(stdout);
    net.stop();
    return ok ? 0 : 1;
}
