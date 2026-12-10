#include "client/auth_ui.h"

#include <imgui.h>

#include <cstring>
#include <string>

namespace rw {

AuthUi::AuthUi(AccountClient& account, const Identity& identity, bool sessionLoaded)
    : account_(account), identity_(identity), authenticated_(sessionLoaded),
      startOnRegister_(!sessionLoaded && !account.hasStoredSession()) {}

bool AuthUi::draw() {
    if (authenticated_) return true;
    if (!account_.recoveryCodes().empty()) return drawRecoveryCodes();

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f,
                                 vp->WorkPos.y + vp->WorkSize.y * 0.5f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(560, 0), ImGuiCond_Always);
    ImGui::Begin("RoseWire Account", nullptr,
                 ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoMove);
    ImGui::TextUnformatted("RoseWire");
    ImGui::SameLine();
    ImGui::TextDisabled("v2 identity");
    ImGui::Separator();
    ImGui::TextWrapped("No email required. Your handle is permanent. Save your recovery codes.");
    ImGui::Spacing();

    if (!error_.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.38f, 0.45f, 1.0f));
        ImGui::TextWrapped("%s", error_.c_str());
        ImGui::PopStyleColor();
    } else if (!notice_.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.45f, 0.85f, 0.55f, 1.0f));
        ImGui::TextWrapped("%s", notice_.c_str());
        ImGui::PopStyleColor();
    }
    if (!error_.empty() || !notice_.empty()) ImGui::Spacing();

    if (ImGui::BeginTabBar("##authmode")) {
        if (ImGui::BeginTabItem("Login")) {
            drawLogin();
            ImGui::EndTabItem();
        }
        const ImGuiTabItemFlags createFlags =
            startOnRegister_ ? ImGuiTabItemFlags_SetSelected : ImGuiTabItemFlags_None;
        if (ImGui::BeginTabItem("Create account", nullptr, createFlags)) {
            drawRegister();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Recover")) {
            drawRecover();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    startOnRegister_ = false;

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::TextDisabled("Server: %s", account_.serverUrl().c_str());
    ImGui::TextDisabled("Device key: ed25519:%s", identity_.idHex().substr(0, 16).c_str());
    ImGui::End();
    return false;
}

void AuthUi::drawLogin() {
    ImGui::Spacing();
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##loginhandle", "Handle", handle_, sizeof handle_);
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##loginpassword", "Password", password_, sizeof password_,
                             ImGuiInputTextFlags_Password);
    ImGui::Spacing();
    if (ImGui::Button("Log in", ImVec2(-1, 0))) {
        std::string err;
        if (account_.login(handle_, password_, identity_, err)) {
            authenticated_ = true;
            std::memset(password_, 0, sizeof password_);
        } else {
            setError(err);
        }
    }
    ImGui::TextWrapped("A new device must use a recovery code to enroll.");
}

void AuthUi::drawRegister() {
    ImGui::Spacing();
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##reghandle", "Permanent handle", handle_, sizeof handle_);
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##regpassword", "Password (10+ characters)", password_, sizeof password_,
                             ImGuiInputTextFlags_Password);
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##regconfirm", "Confirm password", confirm_, sizeof confirm_,
                             ImGuiInputTextFlags_Password);
    ImGui::Checkbox("I agree to the Terms of Use and Community Rules", &termsAccepted_);
    ImGui::SameLine();
    ImGui::TextLinkOpenURL("Terms", "https://rosewire.network/terms.html");
    ImGui::SameLine();
    ImGui::TextLinkOpenURL("Rules", "https://rosewire.network/rules.html");
    ImGui::Spacing();
    if (ImGui::Button("Create account", ImVec2(-1, 0))) {
        if (!termsAccepted_) {
            setError("Accept the Terms of Use and Community Rules to continue");
        } else if (std::strcmp(password_, confirm_) != 0) {
            setError("Passwords do not match");
        } else {
            std::string err;
            if (account_.registerAccount(handle_, password_, identity_, err)) {
                std::memset(password_, 0, sizeof password_);
                std::memset(confirm_, 0, sizeof confirm_);
                setNotice("Account created. Save the recovery codes shown next.");
            } else {
                setError(err);
            }
        }
    }
    ImGui::TextWrapped("Creating an account requires a short proof-of-work. There is no "
                       "email recovery: if you lose your password and all recovery "
                       "codes, the account is lost.");
}

void AuthUi::drawRecover() {
    ImGui::Spacing();
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##rechandle", "Handle", handle_, sizeof handle_);
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##reccode", "Recovery code", recoveryCode_, sizeof recoveryCode_);
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##recpassword", "New password (10+ characters)", password_,
                             sizeof password_, ImGuiInputTextFlags_Password);
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##recconfirm", "Confirm new password", confirm_, sizeof confirm_,
                             ImGuiInputTextFlags_Password);
    ImGui::Spacing();
    if (ImGui::Button("Recover account", ImVec2(-1, 0))) {
        if (std::strcmp(password_, confirm_) != 0) {
            setError("Passwords do not match");
        } else {
            std::string err;
            if (account_.recoverAccount(handle_, recoveryCode_, password_, identity_, err)) {
                std::memset(password_, 0, sizeof password_);
                std::memset(confirm_, 0, sizeof confirm_);
                std::memset(recoveryCode_, 0, sizeof recoveryCode_);
                setNotice("Recovered. Save the new recovery codes shown next.");
            } else {
                setError(err);
            }
        }
    }
    ImGui::TextWrapped("Recovery revokes all existing sessions and invalidates the old codes.");
}

bool AuthUi::drawRecoveryCodes() {
    const auto& codes = account_.recoveryCodes();
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f,
                                 vp->WorkPos.y + vp->WorkSize.y * 0.5f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(620, 0), ImGuiCond_Always);
    ImGui::Begin("Save your recovery codes", nullptr,
                 ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoMove);
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.72f, 0.35f, 1.0f));
    ImGui::TextWrapped("These codes are shown once. Store them somewhere safe. Each code "
                       "can recover this account after a lost password or device.");
    ImGui::PopStyleColor();
    ImGui::Spacing();
    std::string all;
    for (const auto& code : codes) {
        ImGui::Selectable(code.c_str(), false, ImGuiSelectableFlags_None, ImVec2(300, 0));
        ImGui::SameLine();
        std::string id = "Copy##" + code;
        if (ImGui::SmallButton(id.c_str())) ImGui::SetClipboardText(code.c_str());
        all += code;
        all += "\n";
    }
    ImGui::Spacing();
    if (ImGui::Button("Copy all codes")) ImGui::SetClipboardText(all.c_str());
    ImGui::SameLine();
    ImGui::TextDisabled("%zu codes", codes.size());
    ImGui::Spacing();
    ImGui::Separator();
    if (ImGui::Button("I saved these codes", ImVec2(-1, 0))) {
        account_.clearRecoveryCodes();
        authenticated_ = true;
        error_.clear();
        notice_.clear();
        ImGui::End();
        return true;
    }
    ImGui::End();
    return false;
}

} // namespace rw
