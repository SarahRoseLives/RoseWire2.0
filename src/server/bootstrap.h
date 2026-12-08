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
    std::string controlUrl;    // v2 account/control service
    std::string serviceToken;  // X-Service-Token for control service
    bool requireAccounts = false;
};

int runBootstrap(const BootstrapOptions& opts);

} // namespace rw
