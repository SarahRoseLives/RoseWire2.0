#include "client/account.h"
#include "client/network.h"
#include "core/channel.h"
#include "core/crypto.h"
#include "core/util.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace rw;

static uint64_t rssKb(pid_t pid = 0) {
    std::string path = pid > 0 ? "/proc/" + std::to_string(pid) + "/status" : "/proc/self/status";
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("VmRSS:", 0) == 0) return std::strtoull(line.c_str() + 6, nullptr, 10);
    }
    return 0;
}

int main(int argc, char** argv) {
    int clients = 30;
    int messages = 1;
    int waitSec = 60;
    bool webrtc = false;
    bool hosted = false;
    std::string accountUrl = "http://127.0.0.1:8080";
    std::string hostedUrl = "ws://127.0.0.1:8080/v2/rooms";
    std::string restartCmd;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--clients" && i + 1 < argc) clients = std::atoi(argv[++i]);
        else if (a == "--messages" && i + 1 < argc) messages = std::atoi(argv[++i]);
        else if (a == "--wait" && i + 1 < argc) waitSec = std::atoi(argv[++i]);
        else if (a == "--webrtc") webrtc = true;
        else if (a == "--hosted") hosted = true;
        else if (a == "--account-url" && i + 1 < argc) accountUrl = argv[++i];
        else if (a == "--hosted-url" && i + 1 < argc) hostedUrl = argv[++i];
        else if (a == "--restart-cmd" && i + 1 < argc) restartCmd = argv[++i];
    }
    if (clients < 2 || clients > 200 || messages < 1 || messages > 10) {
        std::fprintf(stderr, "usage: %s [--clients 2..200] [--messages 1..10] [--wait seconds] "
                             "[--hosted --account-url URL --hosted-url URL [--restart-cmd CMD]]\n",
                     argv[0]);
        return 2;
    }
    if (!restartCmd.empty() && !hosted) {
        std::fprintf(stderr, "--restart-cmd requires --hosted\n");
        return 2;
    }
    setLogQuiet(true);
    cryptoInit();

    fs::path base = fs::temp_directory_path() / ("rosewire_load_" + randomHex(4));
    fs::create_directories(base / "boot");
    for (int i = 0; i < clients; ++i) {
        fs::create_directories(base / ("c" + std::to_string(i)) / "share");
        fs::create_directories(base / ("c" + std::to_string(i)) / "dl");
        fs::create_directories(base / ("c" + std::to_string(i)) / "cfg");
    }

    uint16_t port = uint16_t(19700 + (getpid() % 200));
    std::string bootstrapBin = "/tmp/rw_bootstrap";
    {
        char exe[4096];
        ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
        if (n > 0) {
            exe[n] = 0;
            fs::path candidate = fs::path(exe).parent_path() / "rosewire-bootstrap";
            std::error_code ec;
            if (fs::exists(candidate, ec)) bootstrapBin = candidate.string();
        }
    }
    std::string bootData = (base / "boot").string();
    pid_t bpid = fork();
    if (bpid == 0) {
        execl(bootstrapBin.c_str(), "rosewire-bootstrap", "--port",
              std::to_string(port).c_str(), "--data-dir", bootData.c_str(), "--quiet",
              "--max-per-ip", "1000", "--conns-per-minute", "100000", (char*)nullptr);
        _exit(127);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(400));

    std::vector<Identity> ids;
    std::vector<AccountInfo> accounts;
    std::vector<std::unique_ptr<NetworkClient>> nets;
    std::vector<ClientConfig> cfgs;
    ids.reserve(clients);
    accounts.reserve(clients);
    nets.reserve(clients);
    cfgs.reserve(clients);
    for (int i = 0; i < clients; ++i) {
        Identity id = Identity::generate();
        id.nickname = "n" + std::to_string(i);
        ids.push_back(id);
    }
    if (hosted) {
        std::printf("REGISTER count=%d account_url=%s\n", clients, accountUrl.c_str());
        std::fflush(stdout);
        for (int i = 0; i < clients; ++i) {
            AccountClient account(accountUrl, (base / ("c" + std::to_string(i)) / "cfg").string());
            std::string err;
            std::string handle = "load_" + randomHex(5);
            if (!account.registerAccount(handle, "correct horse battery", ids[size_t(i)], err)) {
                std::fprintf(stderr, "client %d account registration failed: %s\n", i, err.c_str());
                kill(bpid, SIGTERM);
                waitpid(bpid, nullptr, 0);
                fs::remove_all(base);
                return 1;
            }
            ids[size_t(i)].nickname = account.info().handle;
            accounts.push_back(account.info());
        }
    }

    auto startAt = std::chrono::steady_clock::now();
    for (int i = 0; i < clients; ++i) {
        Identity id = ids[size_t(i)];
        ClientConfig cfg;
        cfg.bootstrapHost = "127.0.0.1";
        cfg.bootstrapPort = port;
        cfg.shareDir = (base / ("c" + std::to_string(i)) / "share").string();
        cfg.downloadDir = (base / ("c" + std::to_string(i)) / "dl").string();
        cfg.configDir = (base / ("c" + std::to_string(i)) / "cfg").string();
        cfg.nickname = id.nickname;
        if (hosted) {
            cfg.accountId = accounts[size_t(i)].accountId;
            cfg.accountDeviceId = accounts[size_t(i)].deviceId;
            cfg.accountDeviceCert = accounts[size_t(i)].deviceCert;
            cfg.accountSigningKey = accounts[size_t(i)].serverSigningKey;
            cfg.hostedRoomUrl = hostedUrl;
        }
        cfg.stunServer = "none";
        cfg.enableWebrtc = webrtc;
        cfg.meshEnter = 32;
        cfg.meshLeave = 24;
        cfg.meshDegree = 12;
        cfg.meshFanout = 6;
        cfg.meshTtl = 8;
        cfg.maxPeerConnections = 32;
        cfgs.push_back(cfg);
        auto net = std::make_unique<NetworkClient>();
        std::string err;
        if (!net->start(cfg, id, err)) {
            std::fprintf(stderr, "client %d start failed: %s\n", i, err.c_str());
            for (auto& n : nets) n->stop();
            kill(bpid, SIGTERM);
            return 1;
        }
        nets.push_back(std::move(net));
    }
    auto started = std::chrono::steady_clock::now();
    std::string builtin = channelIdHex(builtinChannelManifest().id);
    bool useMesh = !hosted && clients > 32;
    for (auto& n : nets) n->joinPublicChannel(builtin);

    auto isReady = [&](NetworkClient& n) {
        std::lock_guard<std::mutex> lk(n.mutex());
        for (auto& ch : n.state().channels) {
            if (channelIdHex(ch.manifest.id) != builtin || !ch.joined) continue;
            if (useMesh && !ch.meshActive) return false;
            if (hosted && !(ch.hostedActive && ch.hostedKeyValid)) return false;
            return true;
        }
        return false;
    };

    auto readyDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(waitSec);
    int ready = -1;
    size_t peakRss = 0;
    while (std::chrono::steady_clock::now() < readyDeadline) {
        ready = 0;
        for (auto& n : nets) if (isReady(*n)) ++ready;
        peakRss = std::max(peakRss, rssKb());
        if (ready == clients) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    auto readyAt = std::chrono::steady_clock::now();
    if (ready != clients) {
        std::printf("LOAD clients=%d ready=%d/%d ready_ms=%lld use_mesh=%d hosted=%d\n",
                    clients, ready, clients,
                    (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                        readyAt - started).count(),
                    useMesh ? 1 : 0, hosted ? 1 : 0);
        for (auto& n : nets) n->stop();
        kill(bpid, SIGTERM);
        waitpid(bpid, nullptr, 0);
        fs::remove_all(base);
        return 1;
    }

    std::vector<uint64_t> sendAt(size_t(clients), nowMs());
    std::vector<std::set<std::string>> expected;
    expected.reserve(size_t(clients));
    for (int i = 0; i < clients; ++i) {
        std::set<std::string> texts;
        for (int m = 0; m < messages; ++m)
            texts.insert("load-" + std::to_string(i) + "-" + std::to_string(m));
        expected.push_back(std::move(texts));
    }

    auto sendStart = std::chrono::steady_clock::now();
    for (int i = 0; i < clients; ++i) {
        uint64_t t = nowMs();
        for (int m = 0; m < messages; ++m) {
            std::string text = "load-" + std::to_string(i) + "-" + std::to_string(m);
            sendAt[size_t(i)] = t;
            nets[size_t(i)]->sendChannelChat(builtin, text);
        }
    }

    std::map<std::string, uint64_t> firstSeen;
    std::vector<int> missing(size_t(clients), messages);
    std::vector<int> duplicates(size_t(clients), 0);
    std::vector<std::set<std::string>> seen;
    seen.resize(size_t(clients));
    int allDeliveredAt = -1;
    auto deadline = sendStart + std::chrono::seconds(waitSec);
    while (std::chrono::steady_clock::now() < deadline) {
        int complete = 0;
        for (int i = 0; i < clients; ++i) {
            std::lock_guard<std::mutex> lk(nets[size_t(i)]->mutex());
            for (auto& ch : nets[size_t(i)]->state().channels) {
                if (channelIdHex(ch.manifest.id) != builtin) continue;
                for (auto& m : ch.messages) {
                    if (m.text.rfind("load-", 0) != 0) continue;
                    if (seen[size_t(i)].insert(m.text).second && !firstSeen.count(m.text))
                        firstSeen[m.text] = std::chrono::duration_cast<std::chrono::milliseconds>(
                                                std::chrono::steady_clock::now() - sendStart)
                                                .count();
                }
            }
            missing[size_t(i)] = messages;
            for (int m = 0; m < messages; ++m) {
                std::string t = "load-" + std::to_string(i) + "-" + std::to_string(m);
                if (seen[size_t(i)].count(t)) --missing[size_t(i)];
            }
            if (missing[size_t(i)] == 0) ++complete;
        }
        if (complete == clients) {
            allDeliveredAt = int(std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now() - sendStart)
                                     .count());
            break;
        }
        peakRss = std::max(peakRss, rssKb());
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    std::vector<uint64_t> lat;
    for (auto& [_, t] : firstSeen) lat.push_back(t);
    std::sort(lat.begin(), lat.end());
    auto pct = [&](double p) -> uint64_t {
        if (lat.empty()) return 0;
        size_t i = std::min(lat.size() - 1, size_t(p * double(lat.size() - 1)));
        return lat[i];
    };
    int totalMissing = 0;
    int clientsComplete = 0;
    for (int m : missing) {
        totalMissing += m;
        if (m == 0) ++clientsComplete;
    }
    int totalMessages = clients * messages;
    int received = totalMessages * clients - totalMissing;
    std::printf("LOAD clients=%d messages_per_client=%d total_messages=%d use_mesh=%d hosted=%d\n",
                clients, messages, totalMessages, useMesh ? 1 : 0, hosted ? 1 : 0);
    std::printf("READY ready=%d/%d start_ms=%lld ready_ms=%lld\n", ready, clients,
                (long long)std::chrono::duration_cast<std::chrono::milliseconds>(started - startAt)
                    .count(),
                (long long)std::chrono::duration_cast<std::chrono::milliseconds>(readyAt - started)
                    .count());
    std::printf("DELIVERY received=%d expected=%d missing=%d clients_complete=%d elapsed_ms=%d\n",
                received, totalMessages * clients, totalMissing, clientsComplete, allDeliveredAt);
    std::printf("LATENCY p50=%llu p95=%llu p99=%llu max=%llu ms\n",
                (unsigned long long)pct(0.50), (unsigned long long)pct(0.95),
                (unsigned long long)pct(0.99), (unsigned long long)(lat.empty() ? 0 : lat.back()));
    std::printf("RSS peak_self=%zuKB bootstrap=%zuKB\n", peakRss, rssKb(bpid));

    bool restartOk = true;
    if (!restartCmd.empty()) {
        std::vector<uint64_t> beforeSeq(size_t(clients), 0);
        for (int i = 0; i < clients; ++i) {
            std::lock_guard<std::mutex> lk(nets[size_t(i)]->mutex());
            for (auto& ch : nets[size_t(i)]->state().channels) {
                if (channelIdHex(ch.manifest.id) == builtin) beforeSeq[size_t(i)] = ch.hostedSequence;
            }
        }
        std::printf("RESTART command=%s\n", restartCmd.c_str());
        std::fflush(stdout);
        int rc = std::system(restartCmd.c_str());
        if (rc != 0) {
            std::printf("RESTART failed exit=%d\n", rc);
            restartOk = false;
        }
        std::this_thread::sleep_for(std::chrono::seconds(2));
        auto recoverStart = std::chrono::steady_clock::now();
        auto recoverDeadline = recoverStart + std::chrono::seconds(waitSec);
        int recovered = 0;
        while (restartOk && std::chrono::steady_clock::now() < recoverDeadline) {
            recovered = 0;
            for (int i = 0; i < clients; ++i) {
                std::lock_guard<std::mutex> lk(nets[size_t(i)]->mutex());
                for (auto& ch : nets[size_t(i)]->state().channels) {
                    if (channelIdHex(ch.manifest.id) != builtin) continue;
                    if (ch.hostedActive && ch.hostedKeyValid &&
                        ch.hostedSequence != beforeSeq[size_t(i)])
                        ++recovered;
                }
            }
            if (recovered == clients) break;
            peakRss = std::max(peakRss, rssKb());
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        long long recoverMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now() - recoverStart)
                                  .count();
        std::printf("RECONNECT ready=%d/%d elapsed_ms=%lld\n", recovered, clients, recoverMs);
        if (recovered != clients) {
            restartOk = false;
        } else {
            auto restartSendStart = std::chrono::steady_clock::now();
            for (int i = 0; i < clients; ++i) {
                nets[size_t(i)]->sendChannelChat(builtin, "restart-" + std::to_string(i));
            }
            std::vector<std::set<std::string>> restartSeen(static_cast<size_t>(clients));
            int restartMissing = 0;
            int restartElapsed = -1;
            auto restartDeadline = restartSendStart + std::chrono::seconds(waitSec);
            while (std::chrono::steady_clock::now() < restartDeadline) {
                int complete = 0;
                restartMissing = 0;
                for (int i = 0; i < clients; ++i) {
                    std::lock_guard<std::mutex> lk(nets[size_t(i)]->mutex());
                    for (auto& ch : nets[size_t(i)]->state().channels) {
                        if (channelIdHex(ch.manifest.id) != builtin) continue;
                        for (auto& m : ch.messages) {
                            if (m.text.rfind("restart-", 0) == 0)
                                restartSeen[size_t(i)].insert(m.text);
                        }
                    }
                    for (int j = 0; j < clients; ++j) {
                        if (!restartSeen[size_t(i)].count("restart-" + std::to_string(j)))
                            ++restartMissing;
                    }
                    if (restartMissing == 0) ++complete;
                }
                if (complete == clients) {
                    restartElapsed = int(std::chrono::duration_cast<std::chrono::milliseconds>(
                                             std::chrono::steady_clock::now() - restartSendStart)
                                             .count());
                    break;
                }
                peakRss = std::max(peakRss, rssKb());
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            std::printf("RESTART_DELIVERY received=%d expected=%d missing=%d elapsed_ms=%d\n",
                        clients * clients - restartMissing, clients * clients, restartMissing,
                        restartElapsed);
            if (restartMissing != 0 || restartElapsed < 0) restartOk = false;
        }
    }

    for (auto& n : nets) n->stop();
    kill(bpid, SIGTERM);
    waitpid(bpid, nullptr, 0);
    fs::remove_all(base);
    return totalMissing == 0 && restartOk ? 0 : 1;
}
