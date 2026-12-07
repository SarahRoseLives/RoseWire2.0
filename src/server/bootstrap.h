#pragma once
#include <cstdint>
#include <string>

namespace rw {

struct BootstrapOptions {
    std::string host;          // bind address, empty = all interfaces
    uint16_t port = 9447;
    bool quiet = false;
    bool relayEnabled = true;
    std::string dataDir;       // public channel directory persistence
};

int runBootstrap(const BootstrapOptions& opts);

} // namespace rw
