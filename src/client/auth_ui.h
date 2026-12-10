#pragma once

#include "client/account.h"
#include "core/crypto.h"

#include <string>

namespace rw {

class AuthUi {
public:
    AuthUi(AccountClient& account, const Identity& identity, bool sessionLoaded);
    bool draw();
    void setStartupError(const std::string& error) { error_ = error; }

private:
    bool drawRecoveryCodes();
    void drawLogin();
    void drawRegister();
    void drawRecover();
    void setError(const std::string& e) { error_ = e; notice_.clear(); }
    void setNotice(const std::string& n) { notice_ = n; error_.clear(); }

    AccountClient& account_;
    const Identity& identity_;
    bool authenticated_ = false;
    bool startOnRegister_ = false;
    bool termsAccepted_ = false;
    std::string error_;
    std::string notice_;

    char handle_[64] = {0};
    char password_[256] = {0};
    char confirm_[256] = {0};
    char recoveryCode_[128] = {0};
};

} // namespace rw
