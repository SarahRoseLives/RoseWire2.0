#include "client/account.h"
#include "client/network.h"
#include "core/channel.h"
#include "core/crypto.h"
#include "core/util.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <thread>

using namespace rw;
namespace fs = std::filesystem;

static bool waitFor(const std::function<bool()>& pred, int ms) {
    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return pred();
}

int main() {
    const char* envUrl = std::getenv("ROSEWIRE_ACCOUNT_URL");
    std::string accountUrl = envUrl ? envUrl : "https://rosewire.network";
    std::string base = accountUrl;
    if (base.rfind("https://", 0) == 0) base = "wss://" + base.substr(8);
    else if (base.rfind("http://", 0) == 0) base = "ws://" + base.substr(7);
    if (!base.empty() && base.back() == '/') base.pop_back();
    base += "/v2/rooms";

    fs::path root = fs::temp_directory_path() / ("rosewire-hostednet-" + randomHex(5));
    fs::create_directories(root / "share");
    fs::create_directories(root / "dl");
    fs::create_directories(root / "cfg");
    cryptoInit();
    Identity identity = Identity::generate();
    const char* caEnv = std::getenv("ROSEWIRE_BOOTSTRAP_CA");
    AccountClient account(accountUrl, (root / "cfg").string(), caEnv ? caEnv : "");
    std::string err;
    if (!account.registerAccount("hostednet_" + randomHex(3), "correct horse battery",
                                 identity, err)) {
        std::fprintf(stderr, "register: %s\n", err.c_str());
        return 1;
    }
    ClientConfig cfg;
    const char* bootHost = std::getenv("ROSEWIRE_BOOTSTRAP_HOST");
    const char* bootPort = std::getenv("ROSEWIRE_BOOTSTRAP_PORT");
    cfg.bootstrapHost = bootHost ? bootHost : "rosewire.network";
    cfg.bootstrapPort = bootPort ? uint16_t(std::atoi(bootPort)) : 9447;
    if (const char* ca = std::getenv("ROSEWIRE_BOOTSTRAP_CA"); ca && *ca) cfg.bootstrapTlsCa = ca;
    if (const char* tls = std::getenv("ROSEWIRE_BOOTSTRAP_TLS"); tls && *tls)
        cfg.bootstrapTls = std::string(tls) != "0";
    cfg.shareDir = (root / "share").string();
    cfg.downloadDir = (root / "dl").string();
    cfg.configDir = (root / "cfg").string();
    cfg.nickname = account.info().handle;
    cfg.stunServer = "none";
    cfg.hostedRoomUrl = base;
    cfg.accountId = account.info().accountId;
    cfg.accountDeviceId = account.info().deviceId;
    cfg.accountDeviceCert = account.info().deviceCert;
    cfg.accountSigningKey = account.info().serverSigningKey;
    NetworkClient net;
    if (!net.start(cfg, identity, err)) {
        std::fprintf(stderr, "network start: %s\n", err.c_str());
        return 1;
    }
    bool online = waitFor([&] {
        std::lock_guard<std::mutex> lk(net.mutex());
        return net.state().bootstrapOnline;
    }, 12000);
    if (!online) {
        std::fprintf(stderr, "bootstrap timeout\n");
        net.stop();
        return 1;
    }
    if (std::getenv("ROSEWIRE_BOOTSTRAP_ONLY")) {
        std::printf("BOOTSTRAP TLS TEST OK\n");
        net.stop();
        return 0;
    }
    std::string builtin = channelIdHex(builtinChannelManifest().id);
    net.joinPublicChannel(builtin);
    bool joined = waitFor([&] {
        std::lock_guard<std::mutex> lk(net.mutex());
        for (auto& ch : net.state().channels)
            if (channelIdHex(ch.manifest.id) == builtin && ch.joined) return true;
        return false;
    }, 12000);
    if (!joined) {
        std::fprintf(stderr, "channel join timeout\n");
        net.stop();
        return 1;
    }
    bool hosted = waitFor([&] {
        std::lock_guard<std::mutex> lk(net.mutex());
        for (auto& ch : net.state().channels)
            if (channelIdHex(ch.manifest.id) == builtin) return ch.hostedActive;
        return false;
    }, 20000);
    if (!hosted) {
        std::fprintf(stderr, "hosted promotion timeout\n");
        net.stop();
        return 1;
    }
    bool system = false;
    {
        std::lock_guard<std::mutex> lk(net.mutex());
        for (auto& ch : net.state().channels)
            if (channelIdHex(ch.manifest.id) == builtin)
                for (auto& m : ch.messages)
                    if (m.system && m.text.find("hosted") != std::string::npos) system = true;
    }
    std::printf("HOSTED NETWORK TEST OK (system=%s)\n", system ? "yes" : "no");
    if (const char* stay = std::getenv("ROSEWIRE_STAY_SECONDS")) {
        int seconds = std::atoi(stay);
        for (int i = 0; i < seconds; ++i) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            bool active = false;
            bool bootstrap = false;
            size_t messages = 0;
            {
                std::lock_guard<std::mutex> lk(net.mutex());
                bootstrap = net.state().bootstrapOnline;
                for (auto& ch : net.state().channels)
                    if (channelIdHex(ch.manifest.id) == builtin) {
                        active = ch.hostedActive;
                        messages = ch.messages.size();
                    }
            }
            std::printf("stay %d hosted=%s bootstrap=%s messages=%zu\n", i, active ? "yes" : "no",
                        bootstrap ? "yes" : "no", messages);
            std::fflush(stdout);
        }
    }
    net.stop();
    return system ? 0 : 1;
}
