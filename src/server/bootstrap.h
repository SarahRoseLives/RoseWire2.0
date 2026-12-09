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
    bool proxyProtocol = false;       // accept PROXY v1 from the TLS terminator
    int maxClients = 2000;
    int maxClientsPerIp = 20;
    int connectionsPerMinute = 120;   // per source IP
    int registerTimeoutMs = 20000;
    size_t maxOutBytes = 64ull * 1024 * 1024;
};

int runBootstrap(const BootstrapOptions& opts);

} // namespace rw
