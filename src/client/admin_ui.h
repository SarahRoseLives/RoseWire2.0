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

    AccountClient& account_;
    std::vector<ManagedAccount> accounts_;
    std::vector<AuditEntry> audit_;
    char filter_[64] = {0};
    char banReason_[256] = {0};
    std::string error_;
    std::string notice_;
    std::string banId_;
    std::string banHandle_;
    bool loaded_ = false;
    bool auditLoaded_ = false;
    bool openBan_ = false;
};

} // namespace rw
