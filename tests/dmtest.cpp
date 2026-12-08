#include "client/network.h"
#include "core/crypto.h"
#include "core/util.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <thread>

#include <signal.h>
#include <sys/types.h>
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
    setLogPrefix("dmtest");
    cryptoInit();
    fs::path base = fs::temp_directory_path() / ("rosewire_dm_" + randomHex(4));
    fs::create_directories(base / "a" / "share");
    fs::create_directories(base / "a" / "dl");
    fs::create_directories(base / "a" / "cfg");
    fs::create_directories(base / "b" / "share");
    fs::create_directories(base / "b" / "dl");
    fs::create_directories(base / "b" / "cfg");

    uint16_t port = 19621;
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
    ClientConfig ca;
    ca.bootstrapHost = "127.0.0.1"; ca.bootstrapPort = port;
    ca.shareDir = (base / "a" / "share").string();
    ca.downloadDir = (base / "a" / "dl").string();
    ca.configDir = (base / "a" / "cfg").string();
    ca.nickname = "alice"; ca.stunServer = "none";
    ClientConfig cb = ca;
    cb.shareDir = (base / "b" / "share").string();
    cb.downloadDir = (base / "b" / "dl").string();
    cb.configDir = (base / "b" / "cfg").string();
    cb.nickname = "bob";

    NetworkClient na, nb;
    std::string err;
    CHECK(na.start(ca, a, err), ("A start: " + err).c_str());
    CHECK(nb.start(cb, b, err), ("B start: " + err).c_str());
    std::string aid = a.idHex(), bid = b.idHex();
    auto routeReady = [](NetworkClient& n, const std::string& id) {
        std::lock_guard<std::mutex> lk(n.mutex());
        auto it = n.state().peers.find(id);
        return it != n.state().peers.end() && it->second.route != RouteKind::Offline;
    };
    CHECK(waitFor([&] { return routeReady(na, bid) && routeReady(nb, aid); }, 12000),
          "both peers establish a route");

    na.sendDirectMessage(bid, "hello from alice");
    bool got = waitFor([&] {
        std::lock_guard<std::mutex> lk(nb.mutex());
        auto it = nb.state().directMessages.find(aid);
        if (it == nb.state().directMessages.end()) return false;
        for (auto& m : it->second)
            if (!m.outgoing && m.text == "hello from alice") return true;
        return false;
    }, 8000);
    CHECK(got, "B receives A's direct message");

    nb.sendDirectMessage(aid, "hello back");
    bool reply = waitFor([&] {
        std::lock_guard<std::mutex> lk(na.mutex());
        auto it = na.state().directMessages.find(bid);
        if (it == na.state().directMessages.end()) return false;
        for (auto& m : it->second)
            if (!m.outgoing && m.text == "hello back") return true;
        return false;
    }, 8000);
    CHECK(reply, "A receives B's direct message");

    na.stop();
    nb.stop();
    kill(pid, SIGTERM);
    waitpid(pid, nullptr, 0);
    fs::remove_all(base);
    if (failures == 0) {
        std::printf("dmtest: all checks passed\n");
        return 0;
    }
    std::printf("dmtest: %d failure(s)\n", failures);
    return 1;
}
