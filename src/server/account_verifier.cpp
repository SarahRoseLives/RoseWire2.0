#include "server/account_verifier.h"

#include <nlohmann/json.hpp>

#include <curl/curl.h>

#include <cstdio>
#include <string>

using json = nlohmann::json;

namespace rw {
namespace {

size_t writeBody(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    out->append(ptr, size * nmemb);
    return size * nmemb;
}

std::string trimSlash(std::string s) {
    while (!s.empty() && s.back() == '/') s.pop_back();
    return s;
}

} // namespace

AccountVerifier::AccountVerifier(std::string baseUrl, std::string serviceToken)
    : baseUrl_(trimSlash(std::move(baseUrl))), serviceToken_(std::move(serviceToken)) {
    static bool initialized = false;
    if (!initialized) {
        curl_global_init(CURL_GLOBAL_DEFAULT);
        initialized = true;
    }
}

AccountVerifyResult AccountVerifier::verify(const std::string& accountId,
                                            const std::string& deviceId,
                                            const std::string& deviceCert,
                                            const std::string& devicePub,
                                            const std::string& clientIp,
                                            const std::string& challengeHex,
                                            const std::string& signatureHex) const {
    AccountVerifyResult result;
    if (!enabled()) {
        result.error = "account verifier is disabled";
        return result;
    }
    CURL* curl = curl_easy_init();
    if (!curl) {
        result.error = "could not initialize account verifier";
        return result;
    }
    json body = {
        {"account_id", accountId},
        {"device_id", deviceId},
        {"device_cert", deviceCert},
        {"device_public_key", devicePub},
        {"client_ip", clientIp},
        {"challenge", challengeHex},
        {"signature", signatureHex},
    };
    std::string request = body.dump();
    std::string response;
    std::string url = baseUrl_ + "/v2/service/verify-device";
    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    headers = curl_slist_append(headers, "Accept: application/json");
    std::string serviceHeader = "X-Service-Token: " + serviceToken_;
    headers = curl_slist_append(headers, serviceHeader.c_str());

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(request.size()));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeBody);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 3L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

    CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    if (rc != CURLE_OK) {
        result.error = std::string("account service unreachable: ") + curl_easy_strerror(rc);
        return result;
    }
    result.reachable = true;
    try {
        auto j = json::parse(response);
        if (status < 200 || status >= 300) {
            result.error = j.value("error", "account verification failed");
            return result;
        }
        result.ok = j.value("ok", false);
        result.accountId = j.value("account_id", "");
        result.deviceId = j.value("device_id", "");
        result.handle = j.value("handle", "");
        if (!result.ok) result.error = "account verification rejected";
    } catch (const std::exception& e) {
        result.error = std::string("invalid account verifier response: ") + e.what();
    }
    return result;
}

} // namespace rw
