#pragma once

#include "client/account.h"

#include <string>
#include <vector>

namespace rw {

class AdminUi {
public:
    explicit AdminUi(AccountClient& account);

    void draw(bool* open);

private:
    void refreshAccounts();
    void refreshAudit();
    void refreshDetail();
    void refreshIPBans();
    void refreshRooms();

    AccountClient& account_;
    std::vector<ManagedAccount> accounts_;
    std::vector<AuditEntry> audit_;
    std::vector<ManagedIPBan> ipBans_;
    std::vector<ManagedRoom> rooms_;
    ManagedAccount detailAccount_;
    std::vector<ManagedDevice> devices_;
    std::vector<ManagedSession> sessions_;
    std::vector<ManagedAccountRoom> accountRooms_;
    RecoveryStats recovery_;

    char filter_[64] = {0};
    char banReason_[256] = {0};
    std::string error_;
    std::string notice_;
    std::string banId_;
    std::string banHandle_;
    std::string detailId_;
    bool loaded_ = false;
    bool auditLoaded_ = false;
    bool detailLoaded_ = false;
    bool ipLoaded_ = false;
    bool roomsLoaded_ = false;
    bool openBan_ = false;
};

} // namespace rw
