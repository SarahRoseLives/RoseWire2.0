#include "client/network.h"
#include "core/channel.h"
#include "core/crypto.h"
#include "core/util.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <thread>

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace rw;

static int failures = 0;
#define CHECK(cond, msg) do { if (!(cond)) { std::printf("FAIL: %s (%s)\n", msg, #cond); ++failures; } } while (0)

static bool waitFor(const std::function<bool()>& pred, int ms) {
    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
    }
    return pred();
}

int main() {
    setLogPrefix("automeshtest");
    cryptoInit();

    fs::path base = fs::temp_directory_path() / ("rosewire_meshauto_" + randomHex(4));
    fs::create_directories(base / "boot");
    for (char who : {'a', 'b', 'c'}) {
        fs::create_directories(base / std::string(1, who) / "share");
        fs::create_directories(base / std::string(1, who) / "dl");
        fs::create_directories(base / std::string(1, who) / "cfg");
    }

    uint16_t port = 19617;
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
    pid_t pid = fork();
    if (pid == 0) {
        execl(bootstrapBin.c_str(), "rosewire-bootstrap", "--port",
              std::to_string(port).c_str(), "--data-dir", bootData.c_str(), "--quiet",
              (char*)nullptr);
        _exit(127);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    Identity a = Identity::generate(); a.nickname = "alice";
    Identity b = Identity::generate(); b.nickname = "bob";
    Identity c = Identity::generate(); c.nickname = "charlie";

    ClientConfig ca;
    ca.bootstrapHost = "127.0.0.1"; ca.bootstrapPort = port;
    ca.shareDir = (base / "a" / "share").string();
    ca.downloadDir = (base / "a" / "dl").string();
    ca.configDir = (base / "a" / "cfg").string();
    ca.nickname = "alice";
    ca.stunServer = "none";
    ca.meshEnter = 2;
    ca.meshLeave = 1;
    ca.meshDegree = 2;
    ca.meshFanout = 2;
    ca.meshTtl = 3;

    ClientConfig cb = ca;
    cb.shareDir = (base / "b" / "share").string();
    cb.downloadDir = (base / "b" / "dl").string();
    cb.configDir = (base / "b" / "cfg").string();
    cb.nickname = "bob";

    ClientConfig cc = ca;
    cc.shareDir = (base / "c" / "share").string();
    cc.downloadDir = (base / "c" / "dl").string();
    cc.configDir = (base / "c" / "cfg").string();
    cc.nickname = "charlie";

    NetworkClient na, nb, nc;
    std::string err;
    CHECK(na.start(ca, a, err), ("A start: " + err).c_str());
    CHECK(nb.start(cb, b, err), ("B start: " + err).c_str());
    CHECK(nc.start(cc, c, err), ("C start: " + err).c_str());

    std::string chName = "auto-mesh-" + randomHex(2);
    na.createChannel(chName, "auto mesh key test", false);
    std::string chId;
    CHECK(waitFor([&] {
        std::lock_guard<std::mutex> lk(na.mutex());
        for (auto& ch : na.state().channels)
            if (ch.manifest.name == chName && ch.joined) {
                chId = channelIdHex(ch.manifest.id);
                return true;
            }
        return false;
    }, 15000), "A creates public mesh channel");

    nb.requestChannelDirectory();
    nc.requestChannelDirectory();
    auto seenDir = [&](NetworkClient& n) {
        return waitFor([&] {
            std::lock_guard<std::mutex> lk(n.mutex());
            for (auto& m : n.state().directory)
                if (channelIdHex(m.id) == chId) return true;
            return false;
        }, 12000);
    };
    CHECK(seenDir(nb) && seenDir(nc), "B and C see the public channel");
    nb.joinPublicChannel(chId);
    nc.joinPublicChannel(chId);
    auto joined = [&](NetworkClient& n) {
        return waitFor([&] {
            std::lock_guard<std::mutex> lk(n.mutex());
            for (auto& ch : n.state().channels)
                if (channelIdHex(ch.manifest.id) == chId && ch.joined) return true;
            return false;
        }, 12000);
    };
    CHECK(joined(na) && joined(nb) && joined(nc), "all clients join the mesh channel");

    auto meshReady = [&](NetworkClient& n) {
        return waitFor([&] {
            std::lock_guard<std::mutex> lk(n.mutex());
            for (auto& ch : n.state().channels)
                if (channelIdHex(ch.manifest.id) == chId && ch.meshActive)
                    return true;
            return false;
        }, 20000);
    };
    CHECK(meshReady(na) && meshReady(nb) && meshReady(nc), "all clients enter mesh mode");
    auto presenceReady = [&](NetworkClient& n) {
        return waitFor([&] {
            std::lock_guard<std::mutex> lk(n.mutex());
            auto it = n.state().meshPeerCounts.find(chId);
            return it != n.state().meshPeerCounts.end() && it->second >= 2;
        }, 20000);
    };
    CHECK(presenceReady(na) && presenceReady(nb) && presenceReady(nc),
          "bootstrap presence discovery sees room peers");

    {
        std::ofstream out(base / "b" / "share" / "mesh-search.txt");
        out << "searchable mesh file\n";
    }
    nb.setChannelShare(chId, (base / "b" / "share").string());
    CHECK(waitFor([&] {
        std::lock_guard<std::mutex> lk(nb.mutex());
        auto it = nb.state().channelShareRoots.find(chId);
        return it != nb.state().channelShareRoots.end();
    }, 12000), "B installs a channel share");

    na.sendChannelChat(chId, "mesh hello");
    auto got = [&](NetworkClient& n) {
        return waitFor([&] {
            std::lock_guard<std::mutex> lk(n.mutex());
            for (auto& ch : n.state().channels)
                if (channelIdHex(ch.manifest.id) == chId)
                    for (auto& m : ch.messages)
                        if (m.text == "mesh hello") return true;
            return false;
        }, 12000);
    };
    CHECK(got(nb), "B receives mesh chat");
    CHECK(got(nc), "C receives mesh chat");

    na.searchChannelFiles(chId, "mesh-search");
    CHECK(waitFor([&] {
        std::lock_guard<std::mutex> lk(na.mutex());
        for (auto& ch : na.state().channels)
            if (channelIdHex(ch.manifest.id) == chId)
                return !ch.fileSearchResults.empty();
        return false;
    }, 15000), "mesh-wide channel search returns a result");

    na.stop(); nb.stop(); nc.stop();
    kill(pid, SIGTERM);
    waitpid(pid, nullptr, 0);
    std::error_code ec;
    fs::remove_all(base, ec);

    if (failures == 0) { std::printf("automeshtest: all checks passed\n"); return 0; }
    std::printf("automeshtest: %d failure(s)\n", failures);
    return 1;
}
