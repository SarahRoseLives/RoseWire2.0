#include "client/network.h"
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
    setLogPrefix("relaytest");
    cryptoInit();

    fs::path base = fs::temp_directory_path() / ("rosewire_relay_" + randomHex(4));
    fs::path aShare = base / "a" / "share";
    fs::path bShare = base / "b" / "share";
    fs::path cShare = base / "c" / "share";
    for (auto& p : {aShare, bShare, cShare}) fs::create_directories(p);
    fs::create_directories(base / "a" / "dl");
    fs::create_directories(base / "b" / "dl");
    fs::create_directories(base / "c" / "dl");
    fs::create_directories(base / "a" / "cfg");
    fs::create_directories(base / "b" / "cfg");
    fs::create_directories(base / "c" / "cfg");

    const char* charliePayload = "charlie's secret loop\n";
    {
        std::ofstream f(cShare / "charlie.txt", std::ios::binary);
        f << charliePayload;
    }
    {
        std::ofstream f(aShare / "alice.txt", std::ios::binary);
        f << "alice file\n";
    }

    uint16_t port = 19612;
    std::string bootstrapBin = "/tmp/rw_bootstrap";
    {
        char exe[4096];
        ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
        if (n > 0) {
            exe[n] = 0;
            fs::path candidate = fs::path(exe).parent_path() / "rosewire-bootstrap";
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

    Identity a = Identity::generate(); a.nickname = "alice";
    Identity b = Identity::generate(); b.nickname = "bob";
    Identity c = Identity::generate(); c.nickname = "charlie";

    ClientConfig ca;
    ca.bootstrapHost = "127.0.0.1"; ca.bootstrapPort = port;
    ca.shareDir = aShare.string(); ca.downloadDir = (base / "a" / "dl").string();
    ca.configDir = (base / "a" / "cfg").string(); ca.nickname = "alice";
    ca.noDirectNames = {"charlie"};
    ca.stunServer = "none";

    ClientConfig cb = ca;
    cb.shareDir = bShare.string(); cb.downloadDir = (base / "b" / "dl").string();
    cb.configDir = (base / "b" / "cfg").string(); cb.nickname = "bob";
    cb.noDirectNames.clear();

    ClientConfig cc = ca;
    cc.shareDir = cShare.string(); cc.downloadDir = (base / "c" / "dl").string();
    cc.configDir = (base / "c" / "cfg").string(); cc.nickname = "charlie";
    cc.noDirectNames = {"alice"};
    ca.webrtcOnly = true;
    cb.webrtcOnly = true;
    cc.webrtcOnly = true;

    NetworkClient na, nb, nc;
    std::string err;
    CHECK(na.start(ca, a, err), ("A start: " + err).c_str());
    CHECK(nb.start(cb, b, err), ("B start: " + err).c_str());
    CHECK(nc.start(cc, c, err), ("C start: " + err).c_str());

    std::string aId = a.idHex(), bId = b.idHex(), cId = c.idHex();
    std::printf("ids: alice=%s bob=%s charlie=%s\n", shortId(aId, 4, 4).c_str(),
                shortId(bId, 4, 4).c_str(), shortId(cId, 4, 4).c_str());

    auto routeOf = [](NetworkClient& n, const std::string& id) {
        std::lock_guard<std::mutex> lk(n.mutex());
        auto it = n.state().peers.find(id);
        return it == n.state().peers.end() ? RouteKind::Offline : it->second.route;
    };

    bool abDirect = waitFor([&] { return routeOf(na, bId) == RouteKind::Direct; }, 12000);
    bool cbDirect = waitFor([&] { return routeOf(nc, bId) == RouteKind::Direct; }, 12000);
    CHECK(abDirect, "A has a direct link to relay B");
    CHECK(cbDirect, "C has a direct link to relay B");

    bool peerRelayA = waitFor([&] { return routeOf(na, cId) == RouteKind::PeerRelay; }, 15000);
    bool peerRelayC = waitFor([&] { return routeOf(nc, aId) == RouteKind::PeerRelay; }, 15000);
    CHECK(peerRelayA, "A reaches C through peer relay B");
    CHECK(peerRelayC, "C reaches A through peer relay B");
    std::printf("A->C route=%s   C->A route=%s\n", routeLabel(routeOf(na, cId)),
                routeLabel(routeOf(nc, aId)));

    std::string chName = "relaytest-" + randomHex(3);
    na.createChannel(chName, "peer relay test", false);
    bool chCreated = waitFor([&] {
        std::lock_guard<std::mutex> lk(na.mutex());
        for (auto& ch : na.state().channels)
            if (ch.manifest.name == chName && ch.joined) return true;
        return false;
    }, 12000);
    CHECK(chCreated, "A creates a public channel");
    std::string chId;
    if (chCreated) {
        std::lock_guard<std::mutex> lk(na.mutex());
        for (auto& ch : na.state().channels)
            if (ch.manifest.name == chName) chId = channelIdHex(ch.manifest.id);
    }
    nc.requestChannelDirectory();
    bool cSawDir = !chId.empty() && waitFor([&] {
        std::lock_guard<std::mutex> lk(nc.mutex());
        for (auto& m : nc.state().directory)
            if (channelIdHex(m.id) == chId) return true;
        return false;
    }, 10000);
    CHECK(cSawDir, "C sees the channel in the directory");
    if (!chId.empty()) nc.joinPublicChannel(chId);
    bool cJoined = !chId.empty() && waitFor([&] {
        std::lock_guard<std::mutex> lk(nc.mutex());
        for (auto& ch : nc.state().channels)
            if (channelIdHex(ch.manifest.id) == chId && ch.joined) return true;
        return false;
    }, 10000);
    CHECK(cJoined, "C joins the public channel");
    bool aKnowsC = !chId.empty() && waitFor([&] {
        std::lock_guard<std::mutex> lk(na.mutex());
        for (auto& ch : na.state().channels)
            if (channelIdHex(ch.manifest.id) == chId &&
                rosterHasMember(ch.roster, channelKeyFromHex(cId)))
                return true;
        return false;
    }, 12000);
    CHECK(aKnowsC, "A learns C's membership over the relay");

    if (!chId.empty()) na.sendChannelChat(chId, "hello over a peer relay");
    bool chat = !chId.empty() && waitFor([&] {
        std::lock_guard<std::mutex> lk(nc.mutex());
        for (auto& ch : nc.state().channels)
            if (channelIdHex(ch.manifest.id) == chId)
                for (auto& m : ch.messages)
                    if (m.text == "hello over a peer relay") return true;
        return false;
    }, 12000);
    CHECK(chat, "channel chat traverses the peer relay");

    bool gotIndex = waitFor([&] {
        std::lock_guard<std::mutex> lk(na.mutex());
        auto it = na.state().peers.find(cId);
        return it != na.state().peers.end() && it->second.haveIndex && !it->second.files.empty();
    }, 12000);
    CHECK(gotIndex, "A receives C's file index over the relay");

    std::string fileId;
    if (gotIndex) {
        std::lock_guard<std::mutex> lk(na.mutex());
        auto& f = na.state().peers[cId].files.front();
        fileId = hexEncode(f.id.data(), 32);
    }
    if (!fileId.empty()) {
        na.requestFile(cId, fileId);
        bool done = waitFor([&] {
            std::lock_guard<std::mutex> lk(na.mutex());
            for (auto& t : na.state().transfers) if (t.completed) return true;
            return false;
        }, 20000);
        CHECK(done, "file transfer completes over the peer relay");
        fs::path out = base / "a" / "dl" / "charlie.txt";
        CHECK(fs::exists(out), "relayed download exists");
        if (fs::exists(out)) {
            std::ifstream f(out, std::ios::binary);
            std::string got((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            CHECK(got == charliePayload, "relayed download content matches");
        }
    }

    na.stop(); nb.stop(); nc.stop();
    kill(pid, SIGTERM);
    waitpid(pid, nullptr, 0);
    std::error_code ec;
    fs::remove_all(base, ec);

    if (failures == 0) { std::printf("relaytest: all checks passed\n"); return 0; }
    std::printf("relaytest: %d failure(s)\n", failures);
    return 1;
}
