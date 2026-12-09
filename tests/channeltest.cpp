#include "client/network.h"
#include "core/channel.h"
#include "core/crypto.h"
#include "core/util.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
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
    setLogPrefix("channeltest");
    cryptoInit();

    fs::path base = fs::temp_directory_path() / ("rosewire_chan_" + randomHex(4));
    fs::create_directories(base / "a" / "share");
    fs::create_directories(base / "b" / "share");
    fs::create_directories(base / "c" / "share");
    fs::create_directories(base / "a" / "dl");
    fs::create_directories(base / "b" / "dl");
    fs::create_directories(base / "c" / "dl");
    fs::create_directories(base / "a" / "cfg");
    fs::create_directories(base / "b" / "cfg");
    fs::create_directories(base / "c" / "cfg");

    uint16_t port = 19613;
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
    ca.shareDir = (base / "a" / "share").string();
    ca.downloadDir = (base / "a" / "dl").string();
    ca.configDir = (base / "a" / "cfg").string();
    ca.nickname = "alice";
    ca.stunServer = "none";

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

    std::string aId = a.idHex(), bId = b.idHex(), cId = c.idHex();

    auto online = [](NetworkClient& n, const std::string& id) {
        std::lock_guard<std::mutex> lk(n.mutex());
        auto it = n.state().peers.find(id);
        return it != n.state().peers.end() && it->second.route != RouteKind::Offline;
    };
    CHECK(waitFor([&] { return online(na, bId) && online(na, cId) && online(nb, aId) && online(nc, aId); },
                  12000), "peers online");

    // ---------------- built-in pinned channel ----------------
    std::string builtinId = channelIdHex(builtinChannelManifest().id);
    auto builtinJoined = [&](NetworkClient& n) {
        std::lock_guard<std::mutex> lk(n.mutex());
        if (n.state().channels.empty()) return false;
        auto& first = n.state().channels.front();
        return channelIdHex(first.manifest.id) == builtinId && first.joined &&
               first.manifest.name == "RoseWire" &&
               rosterHasMember(first.roster, channelKeyFromHex(n.state().localId));
    };
    CHECK(waitFor([&] {
        std::lock_guard<std::mutex> lk(na.mutex());
        return !na.state().channels.empty() &&
               channelIdHex(na.state().channels.front().manifest.id) == builtinId &&
               !na.state().channels.front().joined;
    }, 8000), "built-in RoseWire channel is pinned but not auto-joined");
    na.joinPublicChannel(builtinId);
    nb.joinPublicChannel(builtinId);
    nc.joinPublicChannel(builtinId);
    CHECK(waitFor([&] { return builtinJoined(na) && builtinJoined(nb) && builtinJoined(nc); }, 8000),
          "built-in RoseWire channel joins on request");
    bool lobbySync = waitFor([&] {
        std::lock_guard<std::mutex> lk(na.mutex());
        for (auto& ch : na.state().channels) {
            if (channelIdHex(ch.manifest.id) != builtinId) continue;
            return rosterHasMember(ch.roster, channelKeyFromHex(bId)) &&
                   rosterHasMember(ch.roster, channelKeyFromHex(cId));
        }
        return false;
    }, 10000);
    CHECK(lobbySync, "built-in channel membership syncs across peers");
    na.sendChannelChat(builtinId, "lobby hello");
    bool lobbyChat = waitFor([&] {
        std::lock_guard<std::mutex> lk(nb.mutex());
        for (auto& ch : nb.state().channels) {
            if (channelIdHex(ch.manifest.id) != builtinId) continue;
            for (auto& m : ch.messages)
                if (m.text == "lobby hello") return true;
        }
        return false;
    }, 8000);
    CHECK(lobbyChat, "built-in channel chat is delivered");
    na.leaveChannel(builtinId);
    CHECK(waitFor([&] { return !builtinJoined(na); }, 8000),
          "built-in channel can be left while remaining pinned");
    nb.createChannel("RoseWire", "reserved", false);
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    {
        std::lock_guard<std::mutex> lk(nb.mutex());
        int count = 0;
        for (auto& ch : nb.state().channels)
            if (ch.manifest.name == "RoseWire") ++count;
        CHECK(count == 1, "built-in channel name is reserved");
    }

    // ---------------- public channel ----------------
    std::string pubName = "pub-" + randomHex(3);
    na.createChannel(pubName, "public test", false);
    bool pubCreated = waitFor([&] {
        std::lock_guard<std::mutex> lk(na.mutex());
        for (auto& ch : na.state().channels)
            if (ch.manifest.name == pubName && ch.joined) return true;
        return false;
    }, 12000);
    CHECK(pubCreated, "public channel created");
    std::string pubId;
    if (pubCreated) {
        std::lock_guard<std::mutex> lk(na.mutex());
        for (auto& ch : na.state().channels)
            if (ch.manifest.name == pubName) pubId = channelIdHex(ch.manifest.id);
    }

    // Duplicate public name must be rejected.
    nb.createChannel(pubName, "duplicate", false);
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    {
        std::lock_guard<std::mutex> lk(nb.mutex());
        bool dup = false;
        for (auto& ch : nb.state().channels)
            if (ch.manifest.name == pubName && ch.joined) dup = true;
        CHECK(!dup, "duplicate public name rejected");
    }

    nb.requestChannelDirectory();
    bool bDir = !pubId.empty() && waitFor([&] {
        std::lock_guard<std::mutex> lk(nb.mutex());
        for (auto& m : nb.state().directory)
            if (channelIdHex(m.id) == pubId) return true;
        return false;
    }, 8000);
    CHECK(bDir, "B sees public channel");
    if (!pubId.empty()) nb.joinPublicChannel(pubId);
    bool bJoinedPub = !pubId.empty() && waitFor([&] {
        std::lock_guard<std::mutex> lk(nb.mutex());
        for (auto& ch : nb.state().channels)
            if (channelIdHex(ch.manifest.id) == pubId && ch.joined) return true;
        return false;
    }, 8000);
    CHECK(bJoinedPub, "B joins public channel");
    bool aKnowsB = !pubId.empty() && waitFor([&] {
        std::lock_guard<std::mutex> lk(na.mutex());
        for (auto& ch : na.state().channels)
            if (channelIdHex(ch.manifest.id) == pubId &&
                rosterHasMember(ch.roster, channelKeyFromHex(bId)))
                return true;
        return false;
    }, 8000);
    CHECK(aKnowsB, "A knows B joined");
    if (!pubId.empty()) na.sendChannelChat(pubId, "public hello");
    bool bGotPub = !pubId.empty() && waitFor([&] {
        std::lock_guard<std::mutex> lk(nb.mutex());
        for (auto& ch : nb.state().channels)
            if (channelIdHex(ch.manifest.id) == pubId)
                for (auto& m : ch.messages)
                    if (m.text == "public hello") return true;
        return false;
    }, 8000);
    CHECK(bGotPub, "B receives public channel message");
    {
        std::lock_guard<std::mutex> lk(nc.mutex());
        bool saw = false;
        for (auto& ch : nc.state().channels)
            if (channelIdHex(ch.manifest.id) == pubId) saw = true;
        CHECK(!saw, "C does not receive non-member public channel");
    }

    // ---------------- private in-app invite ----------------
    std::string privName = "priv-" + randomHex(3);
    na.createChannel(privName, "private test", true);
    bool privCreated = waitFor([&] {
        std::lock_guard<std::mutex> lk(na.mutex());
        for (auto& ch : na.state().channels)
            if (ch.manifest.name == privName && ch.joined) return true;
        return false;
    }, 8000);
    CHECK(privCreated, "private channel created");
    std::string privId;
    if (privCreated) {
        std::lock_guard<std::mutex> lk(na.mutex());
        for (auto& ch : na.state().channels)
            if (ch.manifest.name == privName) privId = channelIdHex(ch.manifest.id);
    }
    {
        std::lock_guard<std::mutex> lk(nc.mutex());
        bool exposed = false;
        for (auto& m : nc.state().directory)
            if (channelIdHex(m.id) == privId) exposed = true;
        CHECK(!exposed, "private channel not in public directory");
    }
    if (!privId.empty()) na.inviteToChannel(privId, bId);
    bool bInvited = !privId.empty() && waitFor([&] {
        std::lock_guard<std::mutex> lk(nb.mutex());
        for (auto& ch : nb.state().channels)
            if (channelIdHex(ch.manifest.id) == privId && ch.joined) return true;
        return false;
    }, 8000);
    CHECK(bInvited, "B receives in-app private invite");
    if (!privId.empty()) na.sendChannelChat(privId, "secret hello");
    bool bGotPriv = !privId.empty() && waitFor([&] {
        std::lock_guard<std::mutex> lk(nb.mutex());
        for (auto& ch : nb.state().channels)
            if (channelIdHex(ch.manifest.id) == privId)
                for (auto& m : ch.messages)
                    if (m.text == "secret hello") return true;
        return false;
    }, 8000);
    CHECK(bGotPriv, "B receives private channel message");
    {
        std::lock_guard<std::mutex> lk(nc.mutex());
        bool saw = false;
        for (auto& ch : nc.state().channels)
            if (channelIdHex(ch.manifest.id) == privId) saw = true;
        CHECK(!saw, "C cannot see the private channel");
    }

    // ---------------- private invite code + approval ----------------
    std::string codeName = "code-" + randomHex(3);
    na.createChannel(codeName, "code test", true);
    bool codeCreated = waitFor([&] {
        std::lock_guard<std::mutex> lk(na.mutex());
        for (auto& ch : na.state().channels)
            if (ch.manifest.name == codeName && ch.joined) return true;
        return false;
    }, 8000);
    CHECK(codeCreated, "second private channel created");
    std::string codeId;
    if (codeCreated) {
        std::lock_guard<std::mutex> lk(na.mutex());
        for (auto& ch : na.state().channels)
            if (ch.manifest.name == codeName) codeId = channelIdHex(ch.manifest.id);
    }
    if (!codeId.empty()) na.generateInviteCode(codeId);
    std::string inviteCode;
    bool codeReady = !codeId.empty() && waitFor([&] {
        std::lock_guard<std::mutex> lk(na.mutex());
        if (na.state().lastInviteChannel == codeId && !na.state().lastInviteCode.empty()) {
            inviteCode = na.state().lastInviteCode;
            return true;
        }
        return false;
    }, 8000);
    CHECK(codeReady, "invite code generated");
    if (!inviteCode.empty()) nb.importInviteCode(inviteCode);
    bool bPending = !codeId.empty() && waitFor([&] {
        std::lock_guard<std::mutex> lk(nb.mutex());
        for (auto& ch : nb.state().channels)
            if (channelIdHex(ch.manifest.id) == codeId) return true;
        return false;
    }, 8000);
    CHECK(bPending, "B imports the invite code");
    bool aHasRequest = !codeId.empty() && waitFor([&] {
        std::lock_guard<std::mutex> lk(na.mutex());
        for (auto& r : na.state().joinRequests)
            if (r.channelId == codeId && r.requesterId == bId) return true;
        return false;
    }, 8000);
    CHECK(aHasRequest, "A receives pending join request");
    if (!codeId.empty()) na.approveJoin(codeId, bId);
    bool bCodeJoined = !codeId.empty() && waitFor([&] {
        std::lock_guard<std::mutex> lk(nb.mutex());
        for (auto& ch : nb.state().channels)
            if (channelIdHex(ch.manifest.id) == codeId && ch.joined) return true;
        return false;
    }, 8000);
    CHECK(bCodeJoined, "B is approved into the private channel");
    if (!codeId.empty()) na.sendChannelChat(codeId, "code hello");
    bool bGotCode = !codeId.empty() && waitFor([&] {
        std::lock_guard<std::mutex> lk(nb.mutex());
        for (auto& ch : nb.state().channels)
            if (channelIdHex(ch.manifest.id) == codeId)
                for (auto& m : ch.messages)
                    if (m.text == "code hello") return true;
        return false;
    }, 8000);
    CHECK(bGotCode, "B receives code-invited channel message");

    auto keyState = [&](NetworkClient& n, const std::string& id, Key32& key,
                        uint64_t& epoch, bool& valid) {
        std::lock_guard<std::mutex> lk(n.mutex());
        for (auto& ch : n.state().channels) {
            if (channelIdHex(ch.manifest.id) != id) continue;
            key = ch.meshKey;
            epoch = ch.meshEpoch;
            valid = ch.meshKeyValid;
            return;
        }
        valid = false;
    };

    // ---------------- offline key rotation and catch-up ----------------
    if (!codeId.empty()) na.inviteToChannel(codeId, cId);
    bool cInvited = !codeId.empty() && waitFor([&] {
        std::lock_guard<std::mutex> lk(nc.mutex());
        for (auto& ch : nc.state().channels)
            if (channelIdHex(ch.manifest.id) == codeId && ch.joined && ch.meshKeyValid)
                return true;
        return false;
    }, 8000);
    CHECK(cInvited, "C joins the private channel and receives its key");

    Key32 keyBefore{}, cKeyBefore{}, aKeyAfter{}, cKeyAfter{};
    uint64_t epochBefore = 0, cEpochBefore = 0, aEpochAfter = 0, cEpochAfter = 0;
    bool beforeValid = false, cBeforeValid = false, aAfterValid = false, cAfterValid = false;
    if (cInvited) {
        keyState(na, codeId, keyBefore, epochBefore, beforeValid);
        keyState(nc, codeId, cKeyBefore, cEpochBefore, cBeforeValid);
    }
    CHECK(beforeValid && cBeforeValid, "private channel key is valid on A and C");

    // C goes offline before the rotation and must catch up when it returns.
    nc.stop();
    if (!codeId.empty()) na.removeChannelMember(codeId, bId);
    bool bRemoved = !codeId.empty() && waitFor([&] {
        std::lock_guard<std::mutex> lk(nb.mutex());
        for (auto& ch : nb.state().channels)
            if (channelIdHex(ch.manifest.id) == codeId) return false;
        return true;
    }, 8000);
    CHECK(bRemoved, "B is removed from the private channel");
    bool rotated = !codeId.empty() && waitFor([&] {
        keyState(na, codeId, aKeyAfter, aEpochAfter, aAfterValid);
        return aAfterValid && aEpochAfter > epochBefore;
    }, 8000);
    CHECK(rotated, "private channel key rotates after member removal");
    CHECK(std::memcmp(aKeyAfter.data(), keyBefore.data(), 32) != 0,
          "rotated key differs from the previous key");

    NetworkClient reloadC;
    CHECK(reloadC.start(cc, c, err), ("C restart: " + err).c_str());
    bool cCaughtUp = !codeId.empty() && waitFor([&] {
        keyState(reloadC, codeId, cKeyAfter, cEpochAfter, cAfterValid);
        return cAfterValid && cEpochAfter == aEpochAfter &&
               std::memcmp(cKeyAfter.data(), aKeyAfter.data(), 32) == 0;
    }, 12000);
    CHECK(cCaughtUp, "offline member requests and accepts the rotated key on reconnect");

    uint64_t manualEpochBefore = aEpochAfter;
    if (!codeId.empty()) na.rotateChannelKey(codeId);
    bool manualRotated = !codeId.empty() && waitFor([&] {
        keyState(na, codeId, aKeyAfter, aEpochAfter, aAfterValid);
        return aAfterValid && aEpochAfter > manualEpochBefore;
    }, 8000);
    CHECK(manualRotated, "admin can explicitly rotate a private channel key");
    bool cGotManualKey = !codeId.empty() && waitFor([&] {
        keyState(reloadC, codeId, cKeyAfter, cEpochAfter, cAfterValid);
        return cAfterValid && cEpochAfter == aEpochAfter &&
               std::memcmp(cKeyAfter.data(), aKeyAfter.data(), 32) == 0;
    }, 8000);
    CHECK(cGotManualKey, "remaining member receives an explicitly rotated key");

    // ---------------- key persistence across restart ----------------
    na.stop();
    NetworkClient reloadA;
    CHECK(reloadA.start(ca, a, err), ("A restart: " + err).c_str());
    Key32 reloadedKey{};
    uint64_t reloadedEpoch = 0;
    bool reloadedValid = false;
    keyState(reloadA, codeId, reloadedKey, reloadedEpoch, reloadedValid);
    CHECK(reloadedValid && reloadedEpoch == aEpochAfter &&
              std::memcmp(reloadedKey.data(), aKeyAfter.data(), 32) == 0,
          "rotated channel key persists across client restart");
    reloadA.stop();
    reloadC.stop();
    nb.stop();
    nc.stop();
    kill(pid, SIGTERM);
    waitpid(pid, nullptr, 0);
    std::error_code ec;
    fs::remove_all(base, ec);

    if (failures == 0) { std::printf("channeltest: all checks passed\n"); return 0; }
    std::printf("channeltest: %d failure(s)\n", failures);
    return 1;
}
