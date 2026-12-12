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
    setLogPrefix("channelsharetest");
    cryptoInit();

    fs::path base = fs::temp_directory_path() / ("rosewire_cshare_" + randomHex(4));
    fs::create_directories(base / "a" / "one");
    fs::create_directories(base / "a" / "two");
    fs::create_directories(base / "a" / "dl");
    fs::create_directories(base / "b" / "dl");
    fs::create_directories(base / "c" / "dl");
    fs::create_directories(base / "a" / "cfg");
    fs::create_directories(base / "b" / "cfg");
    fs::create_directories(base / "c" / "cfg");
    {
        std::ofstream(base / "a" / "one" / "one.txt") << "channel one file\n";
        std::ofstream(base / "a" / "two" / "two.txt") << "channel two file\n";
    }

    uint16_t port = 19616;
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
    ca.shareDir = (base / "a" / "legacy").string();
    ca.downloadDir = (base / "a" / "dl").string();
    ca.configDir = (base / "a" / "cfg").string();
    ca.nickname = "alice";
    ca.stunServer = "none";

    ClientConfig cb = ca;
    cb.shareDir = (base / "b" / "legacy").string();
    cb.downloadDir = (base / "b" / "dl").string();
    cb.configDir = (base / "b" / "cfg").string();
    cb.nickname = "bob";

    ClientConfig cc = ca;
    cc.shareDir = (base / "c" / "legacy").string();
    cc.downloadDir = (base / "c" / "dl").string();
    cc.configDir = (base / "c" / "cfg").string();
    cc.nickname = "charlie";

    NetworkClient na, nb, nc;
    std::string err;
    CHECK(na.start(ca, a, err), ("A start: " + err).c_str());
    CHECK(nb.start(cb, b, err), ("B start: " + err).c_str());
    CHECK(nc.start(cc, c, err), ("C start: " + err).c_str());

    auto channelId = [](NetworkClient& n, const std::string& name) {
        std::lock_guard<std::mutex> lk(n.mutex());
        for (auto& ch : n.state().channels)
            if (ch.manifest.name == name) return channelIdHex(ch.manifest.id);
        return std::string();
    };
    auto waitJoined = [&](NetworkClient& n, const std::string& id) {
        return waitFor([&] {
            std::lock_guard<std::mutex> lk(n.mutex());
            for (auto& ch : n.state().channels)
                if (channelIdHex(ch.manifest.id) == id && ch.joined) return true;
            return false;
        }, 12000);
    };
    auto waitRoster = [&](NetworkClient& n, const std::string& id, const std::string& peerId) {
        return waitFor([&] {
            std::lock_guard<std::mutex> lk(n.mutex());
            for (auto& ch : n.state().channels)
                if (channelIdHex(ch.manifest.id) == id)
                    return rosterHasMember(ch.roster, channelKeyFromHex(peerId));
            return false;
        }, 12000);
    };
    auto channelSummary = [&](NetworkClient& n, const std::string& peerId,
                              const std::string& chId) -> uint32_t {
        std::lock_guard<std::mutex> lk(n.mutex());
        auto it = n.state().peers.find(peerId);
        if (it == n.state().peers.end()) return 0;
        auto cit = it->second.channelFiles.find(chId);
        if (cit == it->second.channelFiles.end() || !cit->second.haveSummary) return 0;
        return cit->second.count;
    };
    auto searchResults = [&](NetworkClient& n, const std::string& chId) {
        std::lock_guard<std::mutex> lk(n.mutex());
        for (auto& ch : n.state().channels)
            if (channelIdHex(ch.manifest.id) == chId) return ch.fileSearchResults;
        return std::vector<ChannelFileHit>();
    };
    auto channelFiles = [&](NetworkClient& n, const std::string& peerId,
                            const std::string& chId) {
        std::lock_guard<std::mutex> lk(n.mutex());
        auto it = n.state().peers.find(peerId);
        if (it == n.state().peers.end()) return std::vector<FileEntry>();
        auto cit = it->second.channelFiles.find(chId);
        if (cit == it->second.channelFiles.end() || !cit->second.haveIndex)
            return std::vector<FileEntry>();
        return cit->second.files;
    };

    std::string ch1 = "share-one-" + randomHex(2);
    na.createChannel(ch1, "channel share one", false);
    std::string ch1Id;
    CHECK(waitFor([&] { ch1Id = channelId(na, ch1); return !ch1Id.empty(); }, 12000),
          "channel one created");
    nb.requestChannelDirectory();
    CHECK(waitFor([&] {
        std::lock_guard<std::mutex> lk(nb.mutex());
        for (auto& m : nb.state().directory) if (channelIdHex(m.id) == ch1Id) return true;
        return false;
    }, 8000), "B sees channel one");
    nb.joinPublicChannel(ch1Id);
    CHECK(waitJoined(nb, ch1Id), "B joins channel one");
    CHECK(waitRoster(na, ch1Id, b.idHex()), "A sees B in channel one");
    na.setChannelShare(ch1Id, (base / "a" / "one").string());
    CHECK(waitFor([&] { return channelSummary(nb, a.idHex(), ch1Id) == 1; }, 12000),
          "B receives channel one file summary");
    CHECK(channelFiles(nb, a.idHex(), ch1Id).empty(), "full index is not sent eagerly");
    nb.searchChannelFiles(ch1Id, "");
    CHECK(waitFor([&] { return !searchResults(nb, ch1Id).empty(); }, 12000),
          "empty channel search lists shared files");
    nb.searchChannelFiles(ch1Id, "one");
    CHECK(waitFor([&] { return !searchResults(nb, ch1Id).empty(); }, 12000),
          "channel search returns a peer match");
    {
        auto hits = searchResults(nb, ch1Id);
        CHECK(hits.size() == 1, "channel search hit count");
        if (hits.size() == 1) {
            CHECK(hits[0].peerId == a.idHex(), "search hit peer matches");
            CHECK(hits[0].file.name == "one.txt", "search hit file matches");
        }
    }
    nb.requestChannelFiles(ch1Id);
    CHECK(waitFor([&] { return !channelFiles(nb, a.idHex(), ch1Id).empty(); }, 12000),
          "B receives channel one file index");
    CHECK(channelFiles(nc, a.idHex(), ch1Id).empty(), "C cannot see channel one index");

    {
        auto files = channelFiles(nb, a.idHex(), ch1Id);
        CHECK(files.size() == 1, "one file indexed");
        if (files.size() == 1) {
            nb.requestChannelFile(a.idHex(), ch1Id, hexEncode(files[0].id.data(), 32));
            CHECK(waitFor([&] {
                std::lock_guard<std::mutex> lk(nb.mutex());
                for (auto& t : nb.state().transfers) if (t.completed) return true;
                return false;
            }, 12000), "channel file transfer completes");
            fs::path out = base / "b" / "dl" / "one.txt";
            CHECK(fs::exists(out), "channel file exists");
            if (fs::exists(out)) {
                std::ifstream f(out);
                std::string got((std::istreambuf_iterator<char>(f)), {});
                CHECK(got == "channel one file\n", "channel file content matches");
            }
        }
    }

    // Folder download queues every file under the selected folder.
    nb.requestChannelFolder(a.idHex(), ch1Id, "");
    CHECK(waitFor([&] {
        std::lock_guard<std::mutex> lk(nb.mutex());
        int completed = 0;
        for (auto& t : nb.state().transfers) if (t.completed) ++completed;
        return completed >= 2;
    }, 12000), "folder download completes");

    // A new summary must not blank the visible index while a refresh is pending.
    na.rescanChannelShare(ch1Id);
    CHECK(waitFor([&] {
        std::lock_guard<std::mutex> lk(nb.mutex());
        auto pit = nb.state().peers.find(a.idHex());
        if (pit == nb.state().peers.end()) return false;
        auto cit = pit->second.channelFiles.find(ch1Id);
        return cit != pit->second.channelFiles.end() && cit->second.haveSummary &&
               cit->second.stale;
    }, 12000), "channel summary marks index stale");
    CHECK(!channelFiles(nb, a.idHex(), ch1Id).empty(),
          "old channel index remains visible during refresh");

    // A partial failed download can resume from the existing local bytes.
    {
        auto files = channelFiles(nb, a.idHex(), ch1Id);
        CHECK(!files.empty(), "resume source file indexed");
        fs::path partial = base / "b" / "dl" / "resume-one.txt";
        {
            std::ofstream out(partial, std::ios::binary | std::ios::trunc);
            out << "chann";
        }
        if (!files.empty()) {
            std::lock_guard<std::mutex> lk(nb.mutex());
            NetTransfer t;
            t.id = 9001;
            t.wireId = 9001;
            t.fileName = "one.txt";
            t.folder = "";
            t.peerId = a.idHex();
            t.peerName = "alice";
            t.path = partial.string();
            t.channelId = ch1Id;
            t.fileId = files[0].id;
            t.size = 17;
            t.received = 5;
            t.failed = true;
            nb.state().transfers.push_back(t);
        }
        nb.resumeTransfer(9001);
        CHECK(waitFor([&] {
            std::lock_guard<std::mutex> lk(nb.mutex());
            for (auto& t : nb.state().transfers)
                if (t.id == 9001) return t.completed;
            return false;
        }, 12000), "failed download resumes");
        std::ifstream in(partial);
        std::string got((std::istreambuf_iterator<char>(in)), {});
        CHECK(got == "channel one file\n", "resumed file contents match");
    }

    // Attachment-only chat messages carry file metadata without body text.
    na.sendChannelChat(ch1Id, "", "", "one.txt", a.idHex(), "alice");
    CHECK(waitFor([&] {
        std::lock_guard<std::mutex> lk(nb.mutex());
        for (auto& ch : nb.state().channels)
            if (channelIdHex(ch.manifest.id) == ch1Id) {
                for (auto& m : ch.messages)
                    if (m.fileName == "one.txt" && m.text.empty() &&
                        m.fileOwnerId == a.idHex())
                        return true;
            }
        return false;
    }, 12000), "attachment-only channel message arrives");

    // Clearing a share must remove the remote channel index after a refresh.
    na.setChannelShare(ch1Id, "");
    CHECK(waitFor([&] {
        std::lock_guard<std::mutex> lk(nb.mutex());
        auto pit = nb.state().peers.find(a.idHex());
        if (pit == nb.state().peers.end()) return false;
        auto cit = pit->second.channelFiles.find(ch1Id);
        return cit != pit->second.channelFiles.end() && cit->second.haveSummary &&
               cit->second.count == 0 && cit->second.stale;
    }, 12000), "cleared share summary is received");
    nb.requestChannelFiles(ch1Id);
    CHECK(waitFor([&] { return channelFiles(nb, a.idHex(), ch1Id).empty(); }, 12000),
          "clearing a channel share clears remote index");

    // Second channel with a different share root; B must not see it.
    std::string ch2 = "share-two-" + randomHex(2);
    na.createChannel(ch2, "channel share two", false);
    std::string ch2Id;
    CHECK(waitFor([&] { ch2Id = channelId(na, ch2); return !ch2Id.empty(); }, 12000),
          "channel two created");
    nc.requestChannelDirectory();
    CHECK(waitFor([&] {
        std::lock_guard<std::mutex> lk(nc.mutex());
        for (auto& m : nc.state().directory) if (channelIdHex(m.id) == ch2Id) return true;
        return false;
    }, 8000), "C sees channel two");
    nc.joinPublicChannel(ch2Id);
    CHECK(waitJoined(nc, ch2Id), "C joins channel two");
    CHECK(waitRoster(na, ch2Id, c.idHex()), "A sees C in channel two");
    na.setChannelShare(ch2Id, (base / "a" / "two").string());
    CHECK(waitFor([&] { return channelSummary(nc, a.idHex(), ch2Id) == 1; }, 12000),
          "C receives channel two file summary");
    nc.requestChannelFiles(ch2Id);
    CHECK(waitFor([&] { return !channelFiles(nc, a.idHex(), ch2Id).empty(); }, 12000),
          "C receives channel two file index");
    CHECK(channelFiles(nb, a.idHex(), ch2Id).empty(), "B cannot see channel two index");
    CHECK(channelFiles(nc, a.idHex(), ch1Id).empty(), "C cannot see channel one index after joining two");

    // Two peers with the same file id can serve disjoint ranges in parallel.
    {
        fs::create_directories(base / "a" / "swarm");
        fs::create_directories(base / "b" / "swarm");
        std::string payload(128 * 1024, '\0');
        for (size_t i = 0; i < payload.size(); ++i)
            payload[i] = char((i * 31 + 7) & 0xff);
        {
            std::ofstream out(base / "a" / "swarm" / "same.bin", std::ios::binary);
            out.write(payload.data(), std::streamsize(payload.size()));
        }
        {
            std::ofstream out(base / "b" / "swarm" / "same.bin", std::ios::binary);
            out.write(payload.data(), std::streamsize(payload.size()));
        }

        std::string swarmName = "swarm-" + randomHex(2);
        na.createChannel(swarmName, "swarm test", false);
        std::string swarmId;
        CHECK(waitFor([&] { swarmId = channelId(na, swarmName); return !swarmId.empty(); }, 12000),
              "swarm channel created");
        nb.requestChannelDirectory();
        nc.requestChannelDirectory();
        CHECK(waitFor([&] {
            std::lock_guard<std::mutex> lk(nb.mutex());
            for (auto& m : nb.state().directory)
                if (channelIdHex(m.id) == swarmId) return true;
            return false;
        }, 8000), "B sees swarm channel");
        CHECK(waitFor([&] {
            std::lock_guard<std::mutex> lk(nc.mutex());
            for (auto& m : nc.state().directory)
                if (channelIdHex(m.id) == swarmId) return true;
            return false;
        }, 8000), "C sees swarm channel");
        nb.joinPublicChannel(swarmId);
        nc.joinPublicChannel(swarmId);
        CHECK(waitJoined(nb, swarmId), "B joins swarm channel");
        CHECK(waitJoined(nc, swarmId), "C joins swarm channel");
        CHECK(waitRoster(na, swarmId, b.idHex()), "A sees B in swarm channel");
        CHECK(waitRoster(na, swarmId, c.idHex()), "A sees C in swarm channel");
        CHECK(waitRoster(nb, swarmId, c.idHex()), "B sees C in swarm channel");
        CHECK(waitRoster(nc, swarmId, b.idHex()), "C sees B in swarm channel");
        na.setChannelShare(swarmId, (base / "a" / "swarm").string());
        nb.setChannelShare(swarmId, (base / "b" / "swarm").string());

        auto waitPeerFiles = [&](NetworkClient& n, const std::string& peerId) {
            return waitFor([&] {
                std::lock_guard<std::mutex> lk(n.mutex());
                auto pit = n.state().peers.find(peerId);
                if (pit == n.state().peers.end()) return false;
                auto cit = pit->second.channelFiles.find(swarmId);
                return cit != pit->second.channelFiles.end() && cit->second.haveIndex &&
                       !cit->second.files.empty();
            }, 12000);
        };
        auto waitPeerSummary = [&](NetworkClient& n, const std::string& peerId) {
            return waitFor([&] {
                std::lock_guard<std::mutex> lk(n.mutex());
                auto pit = n.state().peers.find(peerId);
                if (pit == n.state().peers.end()) return false;
                auto cit = pit->second.channelFiles.find(swarmId);
                return cit != pit->second.channelFiles.end() &&
                       cit->second.haveSummary && cit->second.count > 0;
            }, 12000);
        };
        CHECK(waitPeerSummary(nc, a.idHex()), "C receives A swarm summary");
        CHECK(waitPeerSummary(nc, b.idHex()), "C receives B swarm summary");
        nc.requestChannelFiles(swarmId);
        CHECK(waitPeerFiles(nc, a.idHex()), "C receives A swarm index");
        CHECK(waitPeerFiles(nc, b.idHex()), "C receives B swarm index");

        std::string fileId;
        {
            auto files = channelFiles(nc, a.idHex(), swarmId);
            CHECK(files.size() == 1, "swarm source has one file");
            if (!files.empty()) fileId = hexEncode(files[0].id.data(), 32);
        }
        CHECK(!fileId.empty(), "swarm file id available");
        nc.requestChannelFile(a.idHex(), swarmId, fileId);
        CHECK(waitFor([&] {
            std::lock_guard<std::mutex> lk(nc.mutex());
            for (auto& t : nc.state().transfers)
                if (t.fileName == "same.bin" && t.completed)
                    return t.sourceCount >= 2;
            return false;
        }, 20000), "swarm download completes from multiple peers");
        {
            std::ifstream in(base / "c" / "dl" / "same.bin", std::ios::binary);
            std::string got((std::istreambuf_iterator<char>(in)), {});
            CHECK(got == payload, "swarm file contents match");
        }
    }

    na.stop(); nb.stop(); nc.stop();

    // Restarting a client must reload the persisted channel share.
    NetworkClient reloaded;
    CHECK(reloaded.start(ca, a, err), ("reload start: " + err).c_str());
    {
        std::lock_guard<std::mutex> lk(reloaded.mutex());
        auto it = reloaded.state().channelShareRoots.find(ch2Id);
        CHECK(it != reloaded.state().channelShareRoots.end() &&
                  it->second == (base / "a" / "two").string(),
              "channel share persists across restart");
    }
    reloaded.stop();

    kill(pid, SIGTERM);
    waitpid(pid, nullptr, 0);
    std::error_code ec;
    fs::remove_all(base, ec);

    if (failures == 0) { std::printf("channelsharetest: all checks passed\n"); return 0; }
    std::printf("channelsharetest: %d failure(s)\n", failures);
    return 1;
}
