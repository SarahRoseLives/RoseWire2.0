#include "client/network.h"
#include "core/crypto.h"
#include "core/fileshare.h"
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
    setLogPrefix("bigfiletest");
    cryptoInit();

    fs::path base = fs::temp_directory_path() / ("rosewire_big_" + randomHex(4));
    fs::create_directories(base / "a" / "share");
    fs::create_directories(base / "a" / "dl");
    fs::create_directories(base / "a" / "cfg");
    fs::create_directories(base / "b" / "share");
    fs::create_directories(base / "b" / "dl");
    fs::create_directories(base / "b" / "cfg");

    // 4 MiB of non-trivial data, large enough to exercise WebRTC framing and
    // SCTP buffering beyond the old 1.25 MiB failure point.
    fs::path source = base / "a" / "share" / "big.bin";
    {
        std::ofstream out(source, std::ios::binary);
        std::vector<char> chunk(64 * 1024);
        for (int c = 0; c < 64; ++c) {
            for (size_t i = 0; i < chunk.size(); ++i)
                chunk[i] = char((c * 131 + i * 17) & 0xff);
            out.write(chunk.data(), std::streamsize(chunk.size()));
        }
    }

    uint16_t port = 19615;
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

    ClientConfig ca;
    ca.bootstrapHost = "127.0.0.1";
    ca.bootstrapPort = port;
    ca.shareDir = (base / "a" / "share").string();
    ca.downloadDir = (base / "a" / "dl").string();
    ca.configDir = (base / "a" / "cfg").string();
    ca.nickname = "alice";
    ca.stunServer = "none";
    ca.webrtcOnly = true;

    ClientConfig cb = ca;
    cb.shareDir = (base / "b" / "share").string();
    cb.downloadDir = (base / "b" / "dl").string();
    cb.configDir = (base / "b" / "cfg").string();
    cb.nickname = "bob";

    NetworkClient na, nb;
    std::string err;
    CHECK(na.start(ca, a, err), ("A start: " + err).c_str());
    CHECK(nb.start(cb, b, err), ("B start: " + err).c_str());

    std::string aId = a.idHex();
    auto routeReady = [&] {
        std::lock_guard<std::mutex> lk(nb.mutex());
        auto it = nb.state().peers.find(aId);
        return it != nb.state().peers.end() && it->second.route != RouteKind::Offline;
    };
    CHECK(waitFor(routeReady, 12000), "WebRTC route established");

    bool gotIndex = waitFor([&] {
        std::lock_guard<std::mutex> lk(nb.mutex());
        auto it = nb.state().peers.find(aId);
        return it != nb.state().peers.end() && it->second.haveIndex &&
               !it->second.files.empty();
    }, 12000);
    CHECK(gotIndex, "B receives A's file index");
    if (!gotIndex) {
        na.stop(); nb.stop();
        kill(pid, SIGTERM); waitpid(pid, nullptr, 0);
        return 1;
    }

    std::string fileId;
    uint64_t fileSize = 0;
    {
        std::lock_guard<std::mutex> lk(nb.mutex());
        auto& f = nb.state().peers[aId].files.front();
        fileId = hexEncode(f.id.data(), 32);
        fileSize = f.size;
    }
    nb.requestFile(aId, fileId);

    bool done = waitFor([&] {
        std::lock_guard<std::mutex> lk(nb.mutex());
        for (auto& t : nb.state().transfers)
            if (t.completed) return true;
        return false;
    }, 30000);
    CHECK(done, "4 MiB file completes over WebRTC");

    std::string outPath;
    {
        std::lock_guard<std::mutex> lk(nb.mutex());
        for (auto& t : nb.state().transfers)
            if (t.completed) outPath = t.path;
    }
    CHECK(!outPath.empty(), "download path recorded");
    if (!outPath.empty()) {
        CHECK(fs::file_size(outPath) == fileSize, "downloaded size matches");
        std::string e1, e2;
        auto h1 = hashFile(source, e1);
        auto h2 = hashFile(outPath, e2);
        CHECK(h1.size() == 32 && h1 == h2, "downloaded content hash matches");
    }

    na.stop();
    nb.stop();
    kill(pid, SIGTERM);
    waitpid(pid, nullptr, 0);
    std::error_code ec;
    fs::remove_all(base, ec);

    if (failures == 0) { std::printf("bigfiletest: all checks passed\n"); return 0; }
    std::printf("bigfiletest: %d failure(s)\n", failures);
    return 1;
}
