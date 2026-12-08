#pragma once

#include <string>

namespace rw {

struct AccountVerifyResult {
    bool ok = false;
    bool reachable = false;
    std::string error;
    std::string accountId;
    std::string deviceId;
    std::string handle;
};

class AccountVerifier {
public:
    AccountVerifier(std::string baseUrl, std::string serviceToken);
    bool enabled() const { return !baseUrl_.empty(); }

    // Registration requires challenge + signature. Revalidation can call with
    // empty challenge/signature; the account/device/cert checks still apply.
    AccountVerifyResult verify(const std::string& accountId, const std::string& deviceId,
                               const std::string& deviceCert, const std::string& devicePub,
                               const std::string& clientIp,
                               const std::string& challengeHex,
                               const std::string& signatureHex) const;

private:
    std::string baseUrl_;
    std::string serviceToken_;
};

} // namespace rw
