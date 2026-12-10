#pragma once

#include "core/crypto.h"

#include <string>
#include <vector>

namespace rw {

struct AccountInfo {
    std::string accountId;
    std::string handle;
    std::string status;
    std::string deviceId;
    std::string deviceName;
    std::string deviceCert;
    std::string serverSigningKey;
    std::string role;
    bool admin = false;
    int trustLevel = 0;
};

struct ManagedAccount {
    std::string id;
    std::string handle;
    std::string status;
    std::string role;
    int trustLevel = 0;
    std::string createdAt;
};

struct RoomMember {
    std::string accountId;
    std::string handle;
    std::string role;
    std::string status;
    std::string joinedAt;
    std::string lastSeen;
};

struct TurnCredentials {
    std::string url;
    std::string username;
    std::string password;
    std::string expiresAt;
};

struct AuditEntry {
    std::string actor;
    std::string action;
    std::string target;
    std::string metadata;
    std::string sourceIp;
    std::string createdAt;
};

class AccountClient {
public:
    AccountClient(std::string serverUrl, std::string configDir,
                  std::string caBundle = {});

    // Attempts to restore a session from account.json and refresh it.
    bool loadSession(std::string& err);
    bool hasSession() const { return haveSession_; }
    bool hasStoredSession() const;
    const AccountInfo& info() const { return info_; }
    const std::string& serverUrl() const { return serverUrl_; }

    bool registerAccount(const std::string& handle, const std::string& password,
                         const Identity& identity, std::string& err,
                         const std::string& termsVersion = "1.0");
    bool login(const std::string& handle, const std::string& password,
               const Identity& identity, std::string& err);
    bool recoverAccount(const std::string& handle, const std::string& recoveryCode,
                        const std::string& newPassword, const Identity& identity,
                        std::string& err);
    bool logout(std::string& err);
    bool deleteAccount(std::string& err);
    bool fetchTurnCredentials(TurnCredentials& out, std::string& err);

    const std::vector<std::string>& recoveryCodes() const { return recoveryCodes_; }
    void clearRecoveryCodes() { recoveryCodes_.clear(); }
    bool isAdmin() const { return info_.admin; }

    bool listAccounts(const std::string& query, std::vector<ManagedAccount>& out, std::string& err);
    bool banAccount(const std::string& accountId, const std::string& reason, std::string& err);
    bool unbanAccount(const std::string& accountId, std::string& err);
    bool listAudit(std::vector<AuditEntry>& out, std::string& err);
    bool listRoomMembers(const std::string& roomId, std::vector<RoomMember>& out,
                         std::string& myRole, std::string& err);
    bool banRoomMember(const std::string& roomId, const std::string& accountId,
                       const std::string& reason, std::string& err);
    bool unbanRoomMember(const std::string& roomId, const std::string& accountId,
                         std::string& err);
    bool setRoomMemberRole(const std::string& roomId, const std::string& accountId,
                           const std::string& role, std::string& err);

private:
    bool refreshSession(std::string& err);
    bool request(const std::string& method, const std::string& path,
                 const std::string& body, std::string& response, bool authenticated,
                 std::string& err, int* httpStatus = nullptr);
    bool adminRequest(const std::string& method, const std::string& path,
                      const std::string& body, std::string& response, std::string& err);
    bool applyAuthJson(const std::string& response, std::string& err);
    bool saveSession(const std::string& errPrefix) const;
    void clearSession();
    std::string sessionPath() const;

    std::string serverUrl_;
    std::string configDir_;
    std::string caBundle_;
    std::string accessToken_;
    std::string refreshToken_;
    std::string pendingChallengeId_;
    AccountInfo info_;
    std::vector<std::string> recoveryCodes_;
    bool haveSession_ = false;
};

} // namespace rw
