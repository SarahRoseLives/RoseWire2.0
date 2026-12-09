#include "client/network.h"
#include "core/channel.h"
#include "core/crypto.h"
#include "core/fileshare.h"
#include "core/util.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace rw;

static uint64_t rssKb() {
    std::ifstream in("/proc/self/status");
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("VmRSS:", 0) == 0) return std::strtoull(line.c_str() + 6, nullptr, 10);
    }
    return 0;
}

static bool waitFor(const std::function<bool()>& pred, int ms) {
    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return pred();
}

static void writeFile(const fs::path& path, int sizeMb) {
    std::ofstream out(path, std::ios::binary);
    std::vector<char> chunk(64 * 1024);
    for (int c = 0; c < sizeMb * 16; ++c) {
        for (size_t i = 0; i < chunk.size(); ++i)
            chunk[i] = char((c * 73 + i * 29 + (c >> 3)) & 0xff);
        out.write(chunk.data(), std::streamsize(chunk.size()));
    }
}

int main(int argc, char** argv) {
    int clients = 10;
    int sizeMb = 8;
    int waitSec = 180;
    std::string transport = "tcp";
    const char* envTurn = std::getenv("ROSEWIRE_TURN_URL");
    const char* envUser = std::getenv("ROSEWIRE_TURN_USER");
    const char* envPass = std::getenv("ROSEWIRE_TURN_PASS");
    std::string turnUrl = envTurn ? envTurn : "";
    std::string turnUser = envUser ? envUser : "";
    std::string turnPass = envPass ? envPass : "";
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--clients" && i + 1 < argc) clients = std::atoi(argv[++i]);
        else if (a == "--file-size-mb" && i + 1 < argc) sizeMb = std::atoi(argv[++i]);
        else if (a == "--wait" && i + 1 < argc) waitSec = std::atoi(argv[++i]);
        else if (a == "--transport" && i + 1 < argc) transport = argv[++i];
        else if (a == "--turn" && i + 1 < argc) turnUrl = argv[++i];
        else if (a == "--turn-user" && i + 1 < argc) turnUser = argv[++i];
        else if (a == "--turn-pass" && i + 1 < argc) turnPass = argv[++i];
    }
    if (clients < 2 || clients > 32 || sizeMb < 1 || sizeMb > 32 ||
        (transport != "tcp" && transport != "webrtc" && transport != "turn")) {
        std::fprintf(stderr,
                     "usage: %s [--clients 2..32] [--file-size-mb 1..32] [--wait seconds] "
                     "[--transport tcp|webrtc|turn] [--turn URL --turn-user USER --turn-pass PASS]\n",
                     argv[0]);
        return 2;
    }
    if (transport == "turn" && (turnUrl.empty() || turnUser.empty() || turnPass.empty())) {
        std::fprintf(stderr, "TURN transport requires --turn/--turn-user/--turn-pass or "
                             "ROSEWIRE_TURN_URL/ROSEWIRE_TURN_USER/ROSEWIRE_TURN_PASS\n");
        return 2;
    }
    setLogQuiet(true);
    cryptoInit();

    fs::path base = fs::temp_directory_path() / ("rosewire_xferload_" + randomHex(4));
    fs::create_directories(base / "boot");
    for (int i = 0; i < clients; ++i) {
        fs::create_directories(base / ("c" + std::to_string(i)) / "share");
        fs::create_directories(base / ("c" + std::to_string(i)) / "dl");
        fs::create_directories(base / ("c" + std::to_string(i)) / "cfg");
    }
    fs::path source = base / "c0" / "share" / "load-source.bin";
    writeFile(source, sizeMb);
    std::string sourceHashErr;
    auto sourceHash = hashFile(source, sourceHashErr);
    if (sourceHash.size() != 32) {
        std::fprintf(stderr, "could not hash source file: %s\n", sourceHashErr.c_str());
        fs::remove_all(base);
        return 1;
    }

    uint16_t port = uint16_t(19900 + (getpid() % 90));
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
    std::vector<std::unique_ptr<NetworkClient>> nets;
    ids.reserve(clients);
    nets.reserve(clients);
    for (int i = 0; i < clients; ++i) {
        Identity id = Identity::generate();
        id.nickname = "x" + std::to_string(i);
        ids.push_back(id);
    }
    for (int i = 0; i < clients; ++i) {
        ClientConfig cfg;
        cfg.bootstrapHost = "127.0.0.1";
        cfg.bootstrapPort = port;
        cfg.shareDir = (base / ("c" + std::to_string(i)) / "share").string();
        cfg.downloadDir = (base / ("c" + std::to_string(i)) / "dl").string();
        cfg.configDir = (base / ("c" + std::to_string(i)) / "cfg").string();
        cfg.nickname = ids[size_t(i)].nickname;
        cfg.stunServer = "none";
        cfg.enableWebrtc = transport != "tcp";
        cfg.webrtcOnly = transport != "tcp";
        cfg.turnOnly = transport == "turn";
        cfg.turnServer = turnUrl;
        cfg.turnUser = turnUser;
        cfg.turnPass = turnPass;
        cfg.meshEnter = 1000;
        cfg.meshLeave = 1000;
        cfg.maxPeerConnections = size_t(clients + 2);
        // Only the source needs to be reachable for this test. Avoid building a
        // full WebRTC mesh between all downloaders.
        if (i != 0) {
            for (int j = 1; j < clients; ++j) {
                if (j == i) continue;
                cfg.noDirectNames.push_back("x" + std::to_string(j));
            }
        }
        auto net = std::make_unique<NetworkClient>();
        std::string err;
        if (!net->start(cfg, ids[size_t(i)], err)) {
            std::fprintf(stderr, "client %d start failed: %s\n", i, err.c_str());
            for (auto& n : nets) n->stop();
            kill(bpid, SIGTERM);
            waitpid(bpid, nullptr, 0);
            fs::remove_all(base);
            return 1;
        }
        nets.push_back(std::move(net));
    }

    std::string builtin = channelIdHex(builtinChannelManifest().id);
    for (auto& n : nets) n->joinPublicChannel(builtin);
    std::string sourceId = ids[0].idHex();
    bool ready = waitFor([&] {
        for (int i = 1; i < clients; ++i) {
            std::lock_guard<std::mutex> lk(nets[size_t(i)]->mutex());
            auto it = nets[size_t(i)]->state().peers.find(sourceId);
            if (it == nets[size_t(i)]->state().peers.end() || !it->second.online ||
                it->second.route == RouteKind::Offline || !it->second.haveIndex ||
                it->second.files.empty())
                return false;
            if (transport != "tcp" && !it->second.webrtc) return false;
        }
        return true;
    }, std::max(waitSec, 30) * 1000);
    if (!ready) {
        std::printf("XFER_READY failed transport=%s clients=%d\n", transport.c_str(), clients);
        for (auto& n : nets) n->stop();
        kill(bpid, SIGTERM);
        waitpid(bpid, nullptr, 0);
        fs::remove_all(base);
        return 1;
    }

    std::string fileId;
    uint64_t fileSize = 0;
    {
        std::lock_guard<std::mutex> lk(nets[1]->mutex());
        auto it = nets[1]->state().peers.find(sourceId);
        if (it == nets[1]->state().peers.end() || it->second.files.empty()) {
            std::printf("XFER_READY missing file index\n");
            for (auto& n : nets) n->stop();
            kill(bpid, SIGTERM);
            waitpid(bpid, nullptr, 0);
            fs::remove_all(base);
            return 1;
        }
        fileId = hexEncode(it->second.files.front().id.data(), 32);
        fileSize = it->second.files.front().size;
    }
    auto start = std::chrono::steady_clock::now();
    for (int i = 1; i < clients; ++i) nets[size_t(i)]->requestFile(sourceId, fileId);

    auto deadline = start + std::chrono::seconds(waitSec);
    int completed = 0;
    int failed = 0;
    size_t peakRss = 0;
    std::vector<std::string> failureReasons;
    while (std::chrono::steady_clock::now() < deadline) {
        completed = 0;
        failed = 0;
        for (int i = 1; i < clients; ++i) {
            std::lock_guard<std::mutex> lk(nets[size_t(i)]->mutex());
            for (auto& t : nets[size_t(i)]->state().transfers) {
                if (t.peerId != sourceId || t.fileName != "load-source.bin") continue;
                if (t.completed) ++completed;
                else if (t.failed) {
                    ++failed;
                    if (!t.error.empty() && failureReasons.size() < 12)
                        failureReasons.push_back(t.error);
                }
            }
        }
        if (completed + failed >= clients - 1) break;
        peakRss = std::max(peakRss, rssKb());
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    long long elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - start)
                              .count();
    int hashOk = 0;
    for (int i = 1; i < clients; ++i) {
        std::string path;
        {
            std::lock_guard<std::mutex> lk(nets[size_t(i)]->mutex());
            for (auto& t : nets[size_t(i)]->state().transfers) {
                if (t.peerId == sourceId && t.fileName == "load-source.bin" && t.completed) {
                    path = t.path;
                    break;
                }
            }
        }
        if (path.empty()) continue;
        std::string err;
        if (fs::file_size(path) == fileSize && hashFile(path, err) == sourceHash) ++hashOk;
    }
    int expected = clients - 1;
    double mib = double(expected) * double(fileSize) / (1024.0 * 1024.0);
    double throughput = elapsedMs > 0 ? mib / (double(elapsedMs) / 1000.0) : 0.0;
    std::printf("XFER transport=%s clients=%d file_mb=%d transfers=%d completed=%d failed=%d "
                "hash_ok=%d elapsed_ms=%lld throughput_mib_s=%.2f rss=%zuKB\n",
                transport.c_str(), clients, sizeMb, expected, completed, failed, hashOk,
                elapsedMs, throughput, peakRss);
    for (auto& reason : failureReasons) std::printf("XFER_ERROR %s\n", reason.c_str());

    for (auto& n : nets) n->stop();
    kill(bpid, SIGTERM);
    waitpid(bpid, nullptr, 0);
    fs::remove_all(base);
    return completed == expected && failed == 0 && hashOk == expected ? 0 : 1;
}
