#include "client/updater.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>

using namespace rw;

int main() {
    std::string dir = (std::filesystem::temp_directory_path() /
                       ("rosewire-updatetest-" + std::to_string(std::rand()))).string();
    std::filesystem::create_directories(dir);
    Updater updater("/nonexistent/rosewire-update-test", dir);
    updater.checkAsync();
    for (int i = 0; i < 200; ++i) {
        auto state = updater.state();
        if (state != UpdateState::Checking) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    auto state = updater.state();
    if (state == UpdateState::Error) {
        std::fprintf(stderr, "update check failed: %s\n", updater.error().c_str());
        return 1;
    }
    if (state == UpdateState::Idle) {
        std::printf("UPDATETEST no update available\n");
        return 0;
    }
    if (state != UpdateState::Available) {
        std::fprintf(stderr, "unexpected update state %d\n", int(state));
        return 1;
    }
    auto info = updater.info();
    std::printf("UPDATETEST available version=%s size=%llu\n", info.version.c_str(),
                (unsigned long long)info.size);
    updater.downloadAsync();
    for (int i = 0; i < 1200; ++i) {
        state = updater.state();
        if (state != UpdateState::Downloading) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (state != UpdateState::Ready) {
        std::fprintf(stderr, "update download failed: %s\n", updater.error().c_str());
        return 1;
    }
    info = updater.info();
    if (info.stagedPath.empty() || !std::filesystem::exists(info.stagedPath)) {
        std::fprintf(stderr, "update was not staged\n");
        return 1;
    }
    std::printf("UPDATETEST downloaded and verified %s\n", info.stagedPath.c_str());
    std::filesystem::remove_all(dir);
    return 0;
}
