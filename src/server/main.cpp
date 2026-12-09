#include "server/bootstrap.h"
#include "core/net.h"
#include "core/util.h"

#include <cstdio>
#include <cstring>
#include <string>

namespace {

void usage(const char* argv0) {
    std::printf(
        "RoseWire bootstrap server\n"
        "Usage: %s [options]\n"
        "  --host <addr>     Bind address (default: all interfaces)\n"
        "  --port <port>     Listen port (default: 9447)\n"
        "  --no-relay        Disable the bootstrap relay fallback\n"
        "  --data-dir <dir>  Public channel directory data (default ~/.local/share/rosewire)\n"
        "  --control-url <url>  v2 account/control API for account-bound admission\n"
        "  --service-token <t>  X-Service-Token for the control API\n"
        "  --require-accounts   Reject clients without a verified v2 account\n"
        "  --proxy-protocol     Read PROXY v1 headers from the TLS terminator\n"
        "  --max-clients <n>    Global connected-client limit (default 2000)\n"
        "  --max-per-ip <n>     Per-IP connected-client limit (default 20)\n"
        "  --conns-per-minute <n> Per-IP connection attempts per minute (default 120)\n"
        "  --register-timeout <ms> Close unregistered clients after this delay (default 20000)\n"
        "  --quiet           Suppress log output\n"
        "  --help            Show this help\n",
        argv0);
}

} // namespace

int main(int argc, char** argv) {
    rw::BootstrapOptions opts;
    {
        const char* home = getenv("HOME");
        opts.dataDir = std::string(home ? home : ".") + "/.local/share/rosewire";
    }
    if (const char* v = getenv("ROSEWIRE_CONTROL_URL"); v && *v) opts.controlUrl = v;
    if (const char* v = getenv("ROSEWIRE_SERVICE_TOKEN"); v && *v) opts.serviceToken = v;
    if (const char* v = getenv("ROSEWIRE_PROXY_PROTOCOL"); v && *v)
        opts.proxyProtocol = std::string(v) != "0";
    if (const char* v = getenv("ROSEWIRE_BOOTSTRAP_MAX_CLIENTS"); v && *v)
        opts.maxClients = std::atoi(v);
    if (const char* v = getenv("ROSEWIRE_BOOTSTRAP_MAX_PER_IP"); v && *v)
        opts.maxClientsPerIp = std::atoi(v);
    if (const char* v = getenv("ROSEWIRE_BOOTSTRAP_CONNS_PER_MINUTE"); v && *v)
        opts.connectionsPerMinute = std::atoi(v);
    if (const char* v = getenv("ROSEWIRE_BOOTSTRAP_REGISTER_TIMEOUT_MS"); v && *v)
        opts.registerTimeoutMs = std::atoi(v);
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&](std::string& out) -> bool {
            if (i + 1 >= argc) return false;
            out = argv[++i];
            return true;
        };
        if (a == "--host") {
            if (!next(opts.host)) { usage(argv[0]); return 2; }
        } else if (a == "--port") {
            std::string v;
            if (!next(v)) { usage(argv[0]); return 2; }
            opts.port = uint16_t(std::atoi(v.c_str()));
        } else if (a == "--no-relay") {
            opts.relayEnabled = false;
        } else if (a == "--data-dir") {
            if (!next(opts.dataDir)) { usage(argv[0]); return 2; }
        } else if (a == "--control-url") {
            if (!next(opts.controlUrl)) { usage(argv[0]); return 2; }
        } else if (a == "--service-token") {
            if (!next(opts.serviceToken)) { usage(argv[0]); return 2; }
        } else if (a == "--require-accounts") {
            opts.requireAccounts = true;
        } else if (a == "--proxy-protocol") {
            opts.proxyProtocol = true;
        } else if (a == "--max-clients") {
            std::string v;
            if (!next(v)) { usage(argv[0]); return 2; }
            opts.maxClients = std::atoi(v.c_str());
        } else if (a == "--max-per-ip") {
            std::string v;
            if (!next(v)) { usage(argv[0]); return 2; }
            opts.maxClientsPerIp = std::atoi(v.c_str());
        } else if (a == "--conns-per-minute") {
            std::string v;
            if (!next(v)) { usage(argv[0]); return 2; }
            opts.connectionsPerMinute = std::atoi(v.c_str());
        } else if (a == "--register-timeout") {
            std::string v;
            if (!next(v)) { usage(argv[0]); return 2; }
            opts.registerTimeoutMs = std::atoi(v.c_str());
        } else if (a == "--quiet") {
            opts.quiet = true;
        } else if (a == "--help" || a == "-h") {
            usage(argv[0]);
            return 0;
        } else {
            std::fprintf(stderr, "unknown option: %s\n", a.c_str());
            usage(argv[0]);
            return 2;
        }
    }
    if (opts.maxClients < 1) opts.maxClients = 1;
    if (opts.maxClientsPerIp < 1) opts.maxClientsPerIp = 1;
    if (opts.connectionsPerMinute < 1) opts.connectionsPerMinute = 1;
    if (opts.registerTimeoutMs < 1000) opts.registerTimeoutMs = 1000;
    if (opts.quiet) rw::setLogQuiet(true);
    rw::setLogPrefix("bootstrap");
    return rw::runBootstrap(opts);
}
