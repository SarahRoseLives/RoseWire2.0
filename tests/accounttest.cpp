#include "client/account.h"
#include "core/crypto.h"
#include "core/util.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>

using namespace rw;
namespace fs = std::filesystem;

int main() {
    const char* urlEnv = std::getenv("ROSEWIRE_ACCOUNT_URL");
    std::string url = urlEnv ? urlEnv : "http://127.0.0.1:8080";
    std::string dir = (fs::temp_directory_path() / ("rosewire-accounttest-" + randomHex(6))).string();
    fs::create_directories(dir);
    cryptoInit();
    Identity identity = Identity::generate();
    bool expectAdmin = false;
    if (const char* seedHex = std::getenv("ROSEWIRE_ADMIN_SEED")) {
        auto seed = hexDecode(seedHex);
        if (seed.size() == 32) {
            identity = Identity::fromSeed(seed.data());
            expectAdmin = true;
        }
    }
    std::string handle = "cpptest_" + randomHex(4);
    AccountClient account(url, dir);
    std::string err;
    if (account.hasStoredSession()) {
        std::fprintf(stderr, "fresh account client unexpectedly has a stored session\n");
        return 1;
    }

    if (!account.registerAccount(handle, "correct horse battery", identity, err)) {
        std::fprintf(stderr, "register failed: %s\n", err.c_str());
        return 1;
    }
    if (!account.hasSession() || !account.hasStoredSession() ||
        account.recoveryCodes().size() != 10) {
        std::fprintf(stderr, "register returned incomplete account state\n");
        return 1;
    }
    Key32 serverKey{};
    auto keyBytes = hexDecode(account.info().serverSigningKey);
    if (keyBytes.size() != 32) {
        std::fprintf(stderr, "register did not return a signing key\n");
        return 1;
    }
    std::memcpy(serverKey.data(), keyBytes.data(), 32);
    auto cert = verifyDeviceCertificate(account.info().deviceCert, serverKey);
    if (!cert || cert->accountId != account.info().accountId ||
        cert->handle != account.info().handle || cert->status != 1 ||
        std::memcmp(cert->devicePub.data(), identity.pk.data(), 32) != 0) {
        std::fprintf(stderr, "device certificate verification failed\n");
        return 1;
    }
    std::printf("verified device certificate for @%s\n", cert->handle.c_str());
    std::string firstCode = account.recoveryCodes().front();
    std::printf("registered @%s role=%s admin=%s\n", account.info().handle.c_str(),
                account.info().role.c_str(), account.isAdmin() ? "yes" : "no");
    if (account.isAdmin() != expectAdmin) {
        std::fprintf(stderr, "unexpected admin capability\n");
        return 1;
    }
    if (expectAdmin) {
        std::vector<ManagedAccount> managed;
        if (!account.listAccounts("", managed, err) || managed.empty()) {
            std::fprintf(stderr, "admin list failed: %s\n", err.c_str());
            return 1;
        }
        std::vector<AuditEntry> audit;
        if (!account.listAudit(audit, err)) {
            std::fprintf(stderr, "admin audit failed: %s\n", err.c_str());
            return 1;
        }
        std::printf("admin listed %zu accounts and %zu audit entries\n",
                    managed.size(), audit.size());
    }

    account.clearRecoveryCodes();
    if (!account.logout(err)) {
        std::fprintf(stderr, "logout failed: %s\n", err.c_str());
        return 1;
    }
    if (account.hasStoredSession()) {
        std::fprintf(stderr, "logout left a stored session behind\n");
        return 1;
    }
    if (!account.login(handle, "correct horse battery", identity, err)) {
        std::fprintf(stderr, "login failed: %s\n", err.c_str());
        return 1;
    }
    std::printf("logged in @%s\n", account.info().handle.c_str());
    if (std::getenv("ROSEWIRE_EXPECT_TURN")) {
        TurnCredentials turn;
        if (!account.fetchTurnCredentials(turn, err)) {
            std::fprintf(stderr, "turn credentials failed: %s\n", err.c_str());
            return 1;
        }
        if (turn.url.empty() || turn.username.empty() || turn.password.empty()) {
            std::fprintf(stderr, "turn credentials incomplete\n");
            return 1;
        }
        std::printf("got TURN credentials for %s\n", turn.url.c_str());
    }

    if (!account.recoverAccount(handle, firstCode, "a new correct horse battery", identity, err)) {
        std::fprintf(stderr, "recover failed: %s\n", err.c_str());
        return 1;
    }
    if (account.recoveryCodes().size() != 10) {
        std::fprintf(stderr, "recover did not return a fresh code set\n");
        return 1;
    }
    std::printf("recovered @%s\n", account.info().handle.c_str());

    AccountClient restarted(url, dir);
    if (!restarted.loadSession(err)) {
        std::fprintf(stderr, "session restore failed: %s\n", err.c_str());
        return 1;
    }
    if (restarted.info().accountId != account.info().accountId) {
        std::fprintf(stderr, "restored account mismatch\n");
        return 1;
    }
    std::printf("restored session for @%s\n", restarted.info().handle.c_str());
    std::printf("ACCOUNT TEST OK\n");
    return 0;
}
