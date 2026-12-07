#include "client/network.h"
#include "core/crypto.h"
#include "core/util.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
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
    setLogPrefix("nettest");
    cryptoInit();

    fs::path base = fs::temp_directory_path() / ("rosewire_net_" + randomHex(4));
    fs::path shareA = base / "shareA";
    fs::path shareB = base / "shareB";
    fs::path downA = base / "downA";
    fs::path downB = base / "downB";
    fs::create_directories(shareA / "notes");
    fs::create_directories(shareB);
    fs::create_directories(downA);
    fs::create_directories(downB);

    const char* payload = "the quick brown fox jumps over the lazy dog\n";
    {
        std::ofstream f(shareA / "notes" / "hello.txt", std::ios::binary);
        f << payload;
    }

    uint16_t port = 19611;
    std::string bootstrapBin = "/tmp/rw_bootstrap";
    {
        char exe[4096];
        ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
        if (n > 0) {
            exe[n] = 0;
            fs::path dir = fs::path(exe).parent_path();
            fs::path candidate = dir / "rosewire-bootstrap";
            std::error_code ec2;
            if (fs::exists(candidate, ec2)) bootstrapBin = candidate.string();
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

    Identity idA = Identity::generate();
    idA.nickname = "alice";
    Identity idB = Identity::generate();
    idB.nickname = "bob";

    ClientConfig ca;
    ca.bootstrapHost = "127.0.0.1";
    ca.bootstrapPort = port;
    ca.shareDir = shareA.string();
    ca.downloadDir = downA.string();
    ca.configDir = (base / "cfgA").string();
    ca.nickname = "alice";
    ca.stunServer = "none";

    ClientConfig cb = ca;
    cb.shareDir = shareB.string();
    cb.downloadDir = downB.string();
    cb.configDir = (base / "cfgB").string();
    cb.nickname = "bob";

    NetworkClient a, b;
    std::string err;
    CHECK(a.start(ca, idA, err), ("A start: " + err).c_str());
    CHECK(b.start(cb, idB, err), ("B start: " + err).c_str());

    std::string aId = idA.idHex(), bId = idB.idHex();

    auto peerOnline = [](NetworkClient& n, const std::string& id) {
        std::lock_guard<std::mutex> lk(n.mutex());
        auto it = n.state().peers.find(id);
        return it != n.state().peers.end() && it->second.route != RouteKind::Offline;
    };

    CHECK(waitFor([&] { return peerOnline(a, bId) && peerOnline(b, aId); }, 12000),
          "both peers reach a route");
    {
        std::lock_guard<std::mutex> lk(a.mutex());
        auto it = a.state().peers.find(bId);
        std::printf("A sees B route=%s\n", it != a.state().peers.end()
                                                 ? routeLabel(it->second.route)
                                                 : "(none)");
    }

    std::string chName = "nettest-" + randomHex(3);
    a.createChannel(chName, "direct test", false);
    bool chCreated = waitFor([&] {
        std::lock_guard<std::mutex> lk(a.mutex());
        for (auto& ch : a.state().channels)
            if (ch.manifest.name == chName && ch.joined) return true;
        return false;
    }, 12000);
    CHECK(chCreated, "A creates a public channel");
    std::string chId;
    if (chCreated) {
        std::lock_guard<std::mutex> lk(a.mutex());
        for (auto& ch : a.state().channels)
            if (ch.manifest.name == chName) chId = channelIdHex(ch.manifest.id);
    }
    b.requestChannelDirectory();
    bool bSawDir = !chId.empty() && waitFor([&] {
        std::lock_guard<std::mutex> lk(b.mutex());
        for (auto& m : b.state().directory)
            if (channelIdHex(m.id) == chId) return true;
        return false;
    }, 8000);
    CHECK(bSawDir, "B sees the public channel in the directory");
    if (!chId.empty()) b.joinPublicChannel(chId);
    bool bJoined = !chId.empty() && waitFor([&] {
        std::lock_guard<std::mutex> lk(b.mutex());
        for (auto& ch : b.state().channels)
            if (channelIdHex(ch.manifest.id) == chId && ch.joined) return true;
        return false;
    }, 8000);
    CHECK(bJoined, "B joins the public channel");
    bool aKnowsB = !chId.empty() && waitFor([&] {
        std::lock_guard<std::mutex> lk(a.mutex());
        for (auto& ch : a.state().channels)
            if (channelIdHex(ch.manifest.id) == chId &&
                rosterHasMember(ch.roster, channelKeyFromHex(bId)))
                return true;
        return false;
    }, 8000);
    CHECK(aKnowsB, "A learns B's channel membership");

    if (!chId.empty()) a.sendChannelChat(chId, "hello from alice");
    bool gotChat = !chId.empty() && waitFor([&] {
        std::lock_guard<std::mutex> lk(b.mutex());
        for (auto& ch : b.state().channels)
            if (channelIdHex(ch.manifest.id) == chId)
                for (auto& m : ch.messages)
                    if (m.text == "hello from alice") return true;
        return false;
    }, 8000);
    CHECK(gotChat, "B receives A's channel chat");

    // Wait for B to receive A's file index.
    bool gotIndex = waitFor([&] {
        std::lock_guard<std::mutex> lk(b.mutex());
        auto it = b.state().peers.find(aId);
        return it != b.state().peers.end() && it->second.haveIndex && !it->second.files.empty();
    }, 8000);
    CHECK(gotIndex, "B receives A's file index");

    std::string fileId;
    if (gotIndex) {
        std::lock_guard<std::mutex> lk(b.mutex());
        auto& f = b.state().peers[aId].files.front();
        fileId = hexEncode(f.id.data(), 32);
    }
    if (!fileId.empty()) {
        b.requestFile(aId, fileId);
        bool done = waitFor([&] {
            std::lock_guard<std::mutex> lk(b.mutex());
            for (auto& t : b.state().transfers)
                if (t.completed) return true;
            return false;
        }, 15000);
        CHECK(done, "file transfer completes");
        fs::path out = downB / "hello.txt";
        CHECK(fs::exists(out), "download file exists");
        if (fs::exists(out)) {
            std::ifstream f(out, std::ios::binary);
            std::string got((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            CHECK(got == payload, "download content matches");
        }
    }

    // ---- relay-only mode -------------------------------------------------
    a.setForceRelay(true);
    b.setForceRelay(true);
    bool relayRoute = waitFor([&] {
        std::lock_guard<std::mutex> lk(a.mutex());
        auto it = a.state().peers.find(bId);
        return it != a.state().peers.end() &&
               (it->second.route == RouteKind::BootstrapRelay ||
                it->second.route == RouteKind::PeerRelay);
    }, 12000);
    CHECK(relayRoute, "relay route established in relay-only mode");
    {
        std::lock_guard<std::mutex> lk(a.mutex());
        auto it = a.state().peers.find(bId);
        std::printf("A sees B relay route=%s\n", it != a.state().peers.end()
                                                      ? routeLabel(it->second.route)
                                                      : "(none)");
    }
    if (!chId.empty()) a.sendChannelChat(chId, "relayed hello");
    bool gotRelayChat = !chId.empty() && waitFor([&] {
        std::lock_guard<std::mutex> lk(b.mutex());
        for (auto& ch : b.state().channels)
            if (channelIdHex(ch.manifest.id) == chId)
                for (auto& m : ch.messages)
                    if (m.text == "relayed hello") return true;
        return false;
    }, 10000);
    CHECK(gotRelayChat, "channel chat arrives over relay");

    a.stop();
    b.stop();

    kill(pid, SIGTERM);
    waitpid(pid, nullptr, 0);

    std::error_code ec;
    fs::remove_all(base, ec);

    if (failures == 0) {
        std::printf("nettest: all checks passed\n");
        return 0;
    }
    std::printf("nettest: %d failure(s)\n", failures);
    return 1;
}
