#include "client/account.h"
#include "client/ca_bundle.h"
#include "core/util.h"

#include <nlohmann/json.hpp>

#include <curl/curl.h>
#include <sodium.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace rw {
namespace {

size_t writeResponse(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    out->append(ptr, size * nmemb);
    return size * nmemb;
}

std::string jsonString(const json& value, const char* key) {
    if (!value.contains(key) || value[key].is_null()) return {};
    if (value[key].is_string()) return value[key].get<std::string>();
    return {};
}

std::string trimUrl(std::string url) {
    while (!url.empty() && url.back() == '/') url.pop_back();
    return url;
}

std::string errorFromJson(const std::string& response, long status) {
    try {
        auto j = json::parse(response);
        if (j.contains("error") && j["error"].is_string()) return j["error"].get<std::string>();
    } catch (...) {
    }
    return "account server returned HTTP " + std::to_string(status);
}

int leadingZeroBits(const unsigned char* data, size_t n) {
    int total = 0;
    for (size_t i = 0; i < n; ++i) {
        if (data[i] == 0) {
            total += 8;
            continue;
        }
        unsigned char v = data[i];
        while ((v & 0x80) == 0) {
            ++total;
            v <<= 1;
        }
        break;
    }
    return total;
}

uint64_t solveRegistrationProof(const std::vector<uint8_t>& challenge, int difficulty) {
    if (difficulty <= 0) return 0;
    crypto_hash_sha256_state state;
    unsigned char hash[crypto_hash_sha256_BYTES];
    for (uint64_t nonce = 0;; ++nonce) {
        unsigned char nonceBytes[8];
        for (int i = 0; i < 8; ++i)
            nonceBytes[i] = static_cast<unsigned char>((nonce >> (56 - i * 8)) & 0xff);
        crypto_hash_sha256_init(&state);
        crypto_hash_sha256_update(&state, challenge.data(), challenge.size());
        crypto_hash_sha256_update(&state, nonceBytes, sizeof nonceBytes);
        crypto_hash_sha256_final(&state, hash);
        if (leadingZeroBits(hash, sizeof hash) >= difficulty) return nonce;
    }
}

} // namespace

AccountClient::AccountClient(std::string serverUrl, std::string configDir,
                             std::string caBundle)
    : serverUrl_(trimUrl(std::move(serverUrl))), configDir_(std::move(configDir)),
      caBundle_(std::move(caBundle)) {
    static bool curlInit = false;
    if (!curlInit) {
        curl_global_init(CURL_GLOBAL_DEFAULT);
        curlInit = true;
    }
}

std::string AccountClient::sessionPath() const { return configDir_ + "/account.json"; }

bool AccountClient::request(const std::string& method, const std::string& path,
                            const std::string& body, std::string& response,
                            bool authenticated, std::string& err, int* httpStatus) {
    response.clear();
    CURL* curl = curl_easy_init();
    if (!curl) {
        err = "could not initialize HTTP client";
        return false;
    }
    std::string url = serverUrl_ + path;
    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Accept: application/json");
    if (!body.empty()) headers = curl_slist_append(headers, "Content-Type: application/json");
    if (authenticated && !accessToken_.empty()) {
        std::string auth = "Authorization: Bearer " + accessToken_;
        headers = curl_slist_append(headers, auth.c_str());
    }

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeResponse);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "RoseWire/0.1");
    if (!caBundle_.empty()) {
        curl_easy_setopt(curl, CURLOPT_CAINFO, caBundle_.c_str());
    } else {
#ifdef _WIN32
        struct curl_blob blob {};
        blob.data = const_cast<char*>(embeddedCaBundlePem());
        blob.len = strlen(embeddedCaBundlePem());
        blob.flags = CURL_BLOB_COPY;
        curl_easy_setopt(curl, CURLOPT_CAINFO_BLOB, &blob);
#endif
    }
    if (method == "POST") {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
    } else if (method != "GET") {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method.c_str());
    }

    CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    if (httpStatus) *httpStatus = int(status);
    if (rc != CURLE_OK) {
        err = std::string("cannot reach account server: ") + curl_easy_strerror(rc);
        return false;
    }
    if (status < 200 || status >= 300) {
        err = errorFromJson(response, status);
        return false;
    }
    return true;
}

bool AccountClient::adminRequest(const std::string& method, const std::string& path,
                                 const std::string& body, std::string& response,
                                 std::string& err) {
    int status = 0;
    if (request(method, path, body, response, true, err, &status)) return true;
    if (status != 401) return false;
    if (!refreshSession(err)) return false;
    return request(method, path, body, response, true, err, nullptr);
}

bool AccountClient::applyAuthJson(const std::string& response, std::string& err) {
    try {
        auto j = json::parse(response);
        if (!j.contains("account") || !j.contains("device") ||
            !j.contains("access_token") || !j.contains("refresh_token")) {
            err = "account server returned an incomplete response";
            return false;
        }
        const auto& a = j["account"];
        const auto& d = j["device"];
        info_.accountId = a.value("id", "");
        info_.handle = a.value("handle", "");
        info_.status = a.value("status", "");
        info_.role = a.value("role", "");
        info_.admin = a.value("admin", false);
        info_.trustLevel = a.value("trust_level", 0);
        info_.deviceId = d.value("id", "");
        info_.deviceName = d.value("name", "");
        info_.deviceCert = j.value("device_cert", "");
        info_.serverSigningKey = j.value("server_signing_key", "");
        accessToken_ = j.value("access_token", "");
        refreshToken_ = j.value("refresh_token", "");
        recoveryCodes_.clear();
        if (j.contains("recovery_codes") && j["recovery_codes"].is_array()) {
            for (const auto& code : j["recovery_codes"])
                if (code.is_string()) recoveryCodes_.push_back(code.get<std::string>());
        }
        haveSession_ = !accessToken_.empty() && !refreshToken_.empty();
        if (!haveSession_) {
            err = "account server returned empty credentials";
            return false;
        }
        return true;
    } catch (const std::exception& e) {
        err = std::string("invalid account server response: ") + e.what();
        return false;
    }
}

bool AccountClient::saveSession(const std::string& errPrefix) const {
    try {
        std::error_code ec;
        fs::create_directories(configDir_, ec);
        json j = {
            {"account_id", info_.accountId},
            {"handle", info_.handle},
            {"status", info_.status},
            {"role", info_.role},
            {"admin", info_.admin},
            {"trust_level", info_.trustLevel},
            {"device_id", info_.deviceId},
            {"device_name", info_.deviceName},
            {"device_cert", info_.deviceCert},
            {"server_signing_key", info_.serverSigningKey},
            {"refresh_token", refreshToken_},
            {"server_url", serverUrl_},
        };
        std::string tmp = sessionPath() + ".tmp";
        {
            std::ofstream out(tmp, std::ios::trunc);
            if (!out) return false;
            out << j.dump(2) << "\n";
        }
        fs::permissions(tmp, fs::perms::owner_read | fs::perms::owner_write,
                        fs::perm_options::replace, ec);
        fs::rename(tmp, sessionPath(), ec);
        if (ec) {
            fs::remove(sessionPath(), ec);
            fs::rename(tmp, sessionPath(), ec);
        }
        if (ec) {
            std::fprintf(stderr, "%s: %s\n", errPrefix.c_str(), ec.message().c_str());
            return false;
        }
        return true;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "%s: %s\n", errPrefix.c_str(), e.what());
        return false;
    }
}

void AccountClient::clearSession() {
    accessToken_.clear();
    refreshToken_.clear();
    pendingChallengeId_.clear();
    info_ = {};
    recoveryCodes_.clear();
    haveSession_ = false;
    std::error_code ec;
    fs::remove(sessionPath(), ec);
}

bool AccountClient::hasStoredSession() const {
    std::error_code ec;
    return fs::exists(sessionPath(), ec);
}

bool AccountClient::loadSession(std::string& err) {
    err.clear();
    std::ifstream in(sessionPath());
    if (!in) return false;
    try {
        json j;
        in >> j;
        info_.accountId = j.value("account_id", "");
        info_.handle = j.value("handle", "");
        info_.status = j.value("status", "");
        info_.role = j.value("role", "");
        info_.admin = j.value("admin", false);
        info_.trustLevel = j.value("trust_level", 0);
        info_.deviceId = j.value("device_id", "");
        info_.deviceName = j.value("device_name", "");
        info_.deviceCert = j.value("device_cert", "");
        info_.serverSigningKey = j.value("server_signing_key", "");
        refreshToken_ = j.value("refresh_token", "");
        if (refreshToken_.empty()) return false;
        if (!refreshSession(err)) return false;
        return true;
    } catch (const std::exception& e) {
        err = std::string("could not read saved account: ") + e.what();
        return false;
    }
}

bool AccountClient::refreshSession(std::string& err) {
    json body = {{"refresh_token", refreshToken_}};
    std::string response;
    if (!request("POST", "/v2/auth/refresh", body.dump(), response, false, err)) return false;
    if (!applyAuthJson(response, err)) return false;
    saveSession("could not save refreshed session");
    return true;
}

bool AccountClient::registerAccount(const std::string& handle, const std::string& password,
                                    const Identity& identity, std::string& err,
                                    const std::string& termsVersion) {
    std::string response;
    if (!request("POST", "/v2/accounts/register/challenge", "{}", response, false, err))
        return false;
    std::string challengeId;
    std::vector<uint8_t> challenge;
    int difficulty = 0;
    try {
        auto j = json::parse(response);
        challengeId = j.value("challenge_id", "");
        difficulty = j.value("difficulty", 0);
        auto challengeHex = j.value("challenge", "");
        if (challengeId.empty() || difficulty <= 0 || difficulty > 28 ||
            challengeHex.empty())
            throw std::runtime_error("incomplete proof-of-work challenge");
        challenge = hexDecode(challengeHex);
    } catch (const std::exception& e) {
        err = std::string("invalid registration challenge: ") + e.what();
        return false;
    }
    uint64_t nonce = solveRegistrationProof(challenge, difficulty);
    json body = {
        {"handle", handle},
        {"password", password},
        {"device_public_key", identity.idHex()},
        {"device_name", "desktop"},
        {"challenge_id", challengeId},
        {"nonce", nonce},
        {"terms_version", termsVersion},
    };
    if (!request("POST", "/v2/accounts/register", body.dump(), response, false, err))
        return false;
    if (!applyAuthJson(response, err)) return false;
    saveSession("could not save account");
    return true;
}

bool AccountClient::login(const std::string& handle, const std::string& password,
                          const Identity& identity, std::string& err) {
    json startBody = {
        {"handle", handle},
        {"password", password},
        {"device_public_key", identity.idHex()},
    };
    std::string response;
    if (!request("POST", "/v2/accounts/login/start", startBody.dump(), response, false, err))
        return false;
    try {
        auto j = json::parse(response);
        pendingChallengeId_ = j.value("challenge_id", "");
        std::string challengeHex = j.value("challenge", "");
        if (pendingChallengeId_.empty() || challengeHex.empty()) {
            err = "account server did not return a login challenge";
            return false;
        }
        auto challenge = hexDecode(challengeHex);
        auto sig = identity.sign(challenge);
        json finishBody = {
            {"challenge_id", pendingChallengeId_},
            {"signature", hexEncode(sig)},
        };
        if (!request("POST", "/v2/accounts/login/finish", finishBody.dump(), response, false, err))
            return false;
        if (!applyAuthJson(response, err)) return false;
        saveSession("could not save account");
        pendingChallengeId_.clear();
        return true;
    } catch (const std::exception& e) {
        err = std::string("invalid login response: ") + e.what();
        return false;
    }
}

bool AccountClient::recoverAccount(const std::string& handle, const std::string& recoveryCode,
                                   const std::string& newPassword, const Identity& identity,
                                   std::string& err) {
    json body = {
        {"handle", handle},
        {"recovery_code", recoveryCode},
        {"new_password", newPassword},
        {"device_public_key", identity.idHex()},
        {"device_name", "desktop"},
    };
    std::string response;
    if (!request("POST", "/v2/accounts/recover", body.dump(), response, false, err))
        return false;
    if (!applyAuthJson(response, err)) return false;
    saveSession("could not save recovered account");
    return true;
}

static std::string urlEncode(const std::string& value) {
    CURL* curl = curl_easy_init();
    if (!curl) return value;
    char* escaped = curl_easy_escape(curl, value.c_str(), int(value.size()));
    std::string out = escaped ? escaped : value;
    if (escaped) curl_free(escaped);
    curl_easy_cleanup(curl);
    return out;
}

bool AccountClient::listAccounts(const std::string& query, std::vector<ManagedAccount>& out,
                                 std::string& err) {
    out.clear();
    std::string path = "/v2/manage/accounts";
    if (!query.empty()) path += "?q=" + urlEncode(query);
    std::string response;
    if (!adminRequest("GET", path, "", response, err)) return false;
    try {
        auto j = json::parse(response);
        if (!j.contains("accounts") || !j["accounts"].is_array()) {
            err = "account server returned no account list";
            return false;
        }
        for (const auto& a : j["accounts"]) {
            ManagedAccount m;
            m.id = a.value("id", "");
            m.handle = a.value("handle", "");
            m.status = a.value("status", "");
            m.role = a.value("role", "");
            m.trustLevel = a.value("trust_level", 0);
            m.createdAt = jsonString(a, "created_at");
            m.updatedAt = jsonString(a, "updated_at");
            m.banReason = a.value("ban_reason", "");
            m.bannedAt = jsonString(a, "banned_at");
            m.termsVersion = a.value("terms_version", "");
            m.termsAcceptedAt = jsonString(a, "terms_accepted_at");
            m.deletedAt = jsonString(a, "deleted_at");
            m.legalHold = a.value("legal_hold", false);
            if (!m.id.empty()) out.push_back(m);
        }
        return true;
    } catch (const std::exception& e) {
        err = std::string("invalid account list: ") + e.what();
        return false;
    }
}

bool AccountClient::banAccount(const std::string& accountId, const std::string& reason,
                               std::string& err) {
    json body = {{"account_id", accountId}, {"reason", reason}};
    std::string response;
    return adminRequest("POST", "/v2/manage/accounts/ban", body.dump(), response, err);
}

bool AccountClient::unbanAccount(const std::string& accountId, std::string& err) {
    json body = {{"account_id", accountId}};
    std::string response;
    return adminRequest("POST", "/v2/manage/accounts/unban", body.dump(), response, err);
}

bool AccountClient::listAudit(std::vector<AuditEntry>& out, std::string& err) {
    out.clear();
    std::string response;
    if (!adminRequest("GET", "/v2/manage/audit?limit=100", "", response, err)) return false;
    try {
        auto j = json::parse(response);
        if (!j.contains("entries") || !j["entries"].is_array()) {
            err = "account server returned no audit entries";
            return false;
        }
        for (const auto& e : j["entries"]) {
            AuditEntry a;
            a.actor = e.value("actor", "");
            a.action = e.value("action", "");
            a.target = e.value("target", "");
            a.metadata = e.value("metadata", "");
            a.sourceIp = e.value("source_ip", "");
            a.createdAt = e.value("created_at", "");
            out.push_back(a);
        }
        return true;
    } catch (const std::exception& e) {
        err = std::string("invalid audit list: ") + e.what();
        return false;
    }
}

bool AccountClient::listRoomMembers(const std::string& roomId,
                                    std::vector<RoomMember>& out, std::string& myRole,
                                    std::string& err) {
    out.clear();
    myRole.clear();
    std::string response;
    if (!adminRequest("GET", "/v2/rooms/" + urlEncode(roomId) + "/members", "", response, err))
        return false;
    try {
        auto j = json::parse(response);
        myRole = j.value("role", "");
        if (!j.contains("members") || !j["members"].is_array()) {
            err = "account server returned no room members";
            return false;
        }
        for (const auto& m : j["members"]) {
            RoomMember member;
            member.accountId = m.value("account_id", "");
            member.handle = m.value("handle", "");
            member.role = m.value("role", "");
            member.status = m.value("status", "");
            member.joinedAt = m.value("joined_at", "");
            member.lastSeen = m.value("last_seen", "");
            if (!member.accountId.empty()) out.push_back(std::move(member));
        }
        return true;
    } catch (const std::exception& e) {
        err = std::string("invalid room member list: ") + e.what();
        return false;
    }
}

bool AccountClient::banRoomMember(const std::string& roomId, const std::string& accountId,
                                  const std::string& reason, std::string& err) {
    json body = {{"reason", reason}};
    std::string response;
    return adminRequest("POST", "/v2/rooms/" + urlEncode(roomId) + "/members/" +
                                   urlEncode(accountId) + "/ban",
                        body.dump(), response, err);
}

bool AccountClient::unbanRoomMember(const std::string& roomId, const std::string& accountId,
                                    std::string& err) {
    std::string response;
    return adminRequest("POST", "/v2/rooms/" + urlEncode(roomId) + "/members/" +
                                   urlEncode(accountId) + "/unban",
                        "{}", response, err);
}

bool AccountClient::setRoomMemberRole(const std::string& roomId, const std::string& accountId,
                                      const std::string& role, std::string& err) {
    json body = {{"role", role}};
    std::string response;
    return adminRequest("POST", "/v2/rooms/" + urlEncode(roomId) + "/members/" +
                                   urlEncode(accountId) + "/role",
                        body.dump(), response, err);
}

bool AccountClient::accountDetail(const std::string& accountId, ManagedAccount& account,
                                   std::vector<ManagedDevice>& devices,
                                   std::vector<ManagedSession>& sessions, RecoveryStats& recovery,
                                   std::vector<ManagedAccountRoom>& rooms, std::string& err) {
    devices.clear();
    sessions.clear();
    rooms.clear();
    recovery = {};
    std::string response;
    if (!adminRequest("GET", "/v2/manage/accounts/" + urlEncode(accountId), "", response, err))
        return false;
    try {
        auto j = json::parse(response);
        const auto& a = j.at("account");
        account.id = jsonString(a, "id");
        account.handle = a.value("handle", "");
        account.status = a.value("status", "");
        account.role = a.value("role", "");
        account.trustLevel = a.value("trust_level", 0);
        account.createdAt = jsonString(a, "created_at");
        account.updatedAt = jsonString(a, "updated_at");
        account.banReason = a.value("ban_reason", "");
        account.bannedAt = jsonString(a, "banned_at");
        account.termsVersion = a.value("terms_version", "");
        account.termsAcceptedAt = jsonString(a, "terms_accepted_at");
        account.deletedAt = jsonString(a, "deleted_at");
        account.legalHold = a.value("legal_hold", false);
        if (j.contains("devices")) {
            for (const auto& d : j["devices"]) {
                ManagedDevice x;
                x.id = jsonString(d, "id");
                x.name = d.value("name", "");
                x.status = d.value("status", "");
                x.publicKey = d.value("public_key", "");
                x.createdAt = jsonString(d, "created_at");
                x.lastSeenAt = jsonString(d, "last_seen_at");
                devices.push_back(std::move(x));
            }
        }
        if (j.contains("sessions")) {
            for (const auto& d : j["sessions"]) {
                ManagedSession x;
                x.id = jsonString(d, "id");
                x.deviceId = jsonString(d, "device_id");
                x.createdAt = jsonString(d, "created_at");
                x.accessExpiresAt = jsonString(d, "access_expires_at");
                x.refreshExpiresAt = jsonString(d, "refresh_expires_at");
                x.revokedAt = jsonString(d, "revoked_at");
                x.clientIp = d.value("client_ip", "");
                x.userAgent = d.value("user_agent", "");
                sessions.push_back(std::move(x));
            }
        }
        recovery.total = j["recovery"].value("total", 0);
        recovery.unused = j["recovery"].value("unused", 0);
        if (j.contains("rooms")) {
            for (const auto& d : j["rooms"]) {
                ManagedAccountRoom x;
                x.id = jsonString(d, "id");
                x.name = d.value("name", "");
                x.role = d.value("role", "");
                x.status = d.value("status", "");
                x.joinedAt = jsonString(d, "joined_at");
                x.lastSeen = jsonString(d, "last_seen");
                rooms.push_back(std::move(x));
            }
        }
        return true;
    } catch (const std::exception& e) {
        err = std::string("invalid account detail: ") + e.what();
        return false;
    }
}

bool AccountClient::setAccountLegalHold(const std::string& accountId, bool hold, std::string& err) {
    std::string response;
    json body = {{"hold", hold}};
    return adminRequest("POST", "/v2/manage/accounts/" + urlEncode(accountId) + "/hold",
                        body.dump(), response, err);
}

bool AccountClient::listIPBans(std::vector<ManagedIPBan>& out, std::string& err) {
    out.clear();
    std::string response;
    if (!adminRequest("GET", "/v2/manage/ip-bans", "", response, err)) return false;
    try {
        auto j = json::parse(response);
        for (const auto& d : j["bans"]) {
            ManagedIPBan x;
            x.ip = d.value("ip", "");
            x.reason = d.value("reason", "");
            x.sourceAccountId = jsonString(d, "source_account_id");
            x.createdBy = d.value("created_by", "");
            x.createdAt = jsonString(d, "created_at");
            x.legalHold = d.value("legal_hold", false);
            if (!x.ip.empty()) out.push_back(std::move(x));
        }
        return true;
    } catch (const std::exception& e) {
        err = std::string("invalid IP ban list: ") + e.what();
        return false;
    }
}

bool AccountClient::unbanIP(const std::string& ip, std::string& err) {
    std::string response;
    json body = {{"ip", ip}};
    return adminRequest("POST", "/v2/manage/ip-bans/unban", body.dump(), response, err);
}

bool AccountClient::setIPBanLegalHold(const std::string& ip, bool hold, std::string& err) {
    std::string response;
    json body = {{"ip", ip}, {"hold", hold}};
    return adminRequest("POST", "/v2/manage/ip-bans/hold", body.dump(), response, err);
}

bool AccountClient::listRooms(std::vector<ManagedRoom>& out, std::string& err) {
    out.clear();
    std::string response;
    if (!adminRequest("GET", "/v2/manage/rooms", "", response, err)) return false;
    try {
        auto j = json::parse(response);
        for (const auto& d : j["rooms"]) {
            ManagedRoom x;
            x.id = d.value("id", "");
            x.name = d.value("name", "");
            x.topic = d.value("topic", "");
            x.ownerAccountId = jsonString(d, "owner_account_id");
            x.createdAt = jsonString(d, "created_at");
            x.updatedAt = jsonString(d, "updated_at");
            x.members = d.value("members", 0);
            x.legalHold = d.value("legal_hold", false);
            if (!x.id.empty()) out.push_back(std::move(x));
        }
        return true;
    } catch (const std::exception& e) {
        err = std::string("invalid room list: ") + e.what();
        return false;
    }
}

bool AccountClient::setRoomLegalHold(const std::string& roomId, bool hold, std::string& err) {
    std::string response;
    json body = {{"hold", hold}};
    return adminRequest("POST", "/v2/manage/rooms/" + urlEncode(roomId) + "/hold",
                        body.dump(), response, err);
}

bool AccountClient::fetchTurnCredentials(TurnCredentials& out, std::string& err) {
    out = {};
    std::string response;
    int status = 0;
    bool ok = request("GET", "/v2/turn-credentials", "", response, true, err, &status);
    if (!ok && status == 401 && refreshSession(err)) {
        status = 0;
        ok = request("GET", "/v2/turn-credentials", "", response, true, err, &status);
    }
    if (!ok) return false;
    try {
        auto j = json::parse(response);
        out.url = j.value("url", "");
        out.username = j.value("username", "");
        out.password = j.value("password", "");
        out.expiresAt = j.value("expires_at", "");
        if (out.url.empty() || out.username.empty() || out.password.empty()) {
            err = "account server returned incomplete TURN credentials";
            return false;
        }
        return true;
    } catch (const std::exception& e) {
        err = std::string("invalid TURN credential response: ") + e.what();
        return false;
    }
}

bool AccountClient::deleteAccount(std::string& err) {
    std::string response;
    if (!request("DELETE", "/v2/account", "", response, true, err)) return false;
    clearSession();
    return true;
}

bool AccountClient::logout(std::string& err) {
    if (haveSession_ && !accessToken_.empty()) {
        std::string response;
        std::string ignored;
        request("POST", "/v2/auth/logout", "", response, true, ignored);
    }
    clearSession();
    (void)err;
    return true;
}

} // namespace rw
