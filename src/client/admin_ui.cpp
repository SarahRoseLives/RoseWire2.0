#include "client/admin_ui.h"

#include <imgui.h>

#include <cstring>

namespace rw {

AdminUi::AdminUi(AccountClient& account) : account_(account) {}

void AdminUi::refreshAccounts() {
    loaded_ = true;
    std::string err;
    if (account_.listAccounts(filter_, accounts_, err)) {
        error_.clear();
    } else {
        error_ = err;
    }
}

void AdminUi::refreshAudit() {
    auditLoaded_ = true;
    std::string err;
    if (account_.listAudit(audit_, err)) {
        error_.clear();
    } else {
        error_ = err;
    }
}

void AdminUi::draw(bool* open) {
    if (!loaded_) refreshAccounts();
    ImGui::SetNextWindowSize(ImVec2(880, 520), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Network Admin", open)) {
        ImGui::End();
        return;
    }
    ImGui::TextWrapped("Network operator controls. Actions are authenticated by your account key; "
                       "the admin token is never used by the client.");
    if (!error_.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.38f, 0.45f, 1.0f));
        ImGui::TextWrapped("%s", error_.c_str());
        ImGui::PopStyleColor();
    } else if (!notice_.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.45f, 0.85f, 0.55f, 1.0f));
        ImGui::TextWrapped("%s", notice_.c_str());
        ImGui::PopStyleColor();
    }

    if (ImGui::BeginTabBar("##admintabs")) {
        if (ImGui::BeginTabItem("Accounts")) {
            ImGui::SetNextItemWidth(260);
            ImGui::InputTextWithHint("##adminfilter", "Search handle...", filter_, sizeof filter_);
            ImGui::SameLine();
            if (ImGui::Button("Search")) {
                refreshAccounts();
                notice_.clear();
            }
            ImGui::SameLine();
            if (ImGui::Button("Refresh")) {
                refreshAccounts();
                notice_.clear();
            }
            ImGui::Separator();
            if (ImGui::BeginTable("##accounts", 5,
                                  ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH |
                                      ImGuiTableFlags_SizingStretchProp)) {
                ImGui::TableSetupColumn("Handle", ImGuiTableColumnFlags_WidthStretch, 2.0f);
                ImGui::TableSetupColumn("Role", ImGuiTableColumnFlags_WidthFixed, 60.0f);
                ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthFixed, 70.0f);
                ImGui::TableSetupColumn("Account ID", ImGuiTableColumnFlags_WidthFixed, 270.0f);
                ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthFixed, 80.0f);
                ImGui::TableHeadersRow();
                for (const auto& account : accounts_) {
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::TextUnformatted(account.handle.c_str());
                    ImGui::TableSetColumnIndex(1);
                    ImGui::TextDisabled("%s", account.role.c_str());
                    ImGui::TableSetColumnIndex(2);
                    bool banned = account.status == "banned";
                    ImGui::PushStyleColor(ImGuiCol_Text, banned
                                                             ? ImVec4(0.95f, 0.38f, 0.45f, 1.0f)
                                                             : ImVec4(0.45f, 0.85f, 0.55f, 1.0f));
                    ImGui::TextUnformatted(account.status.c_str());
                    ImGui::PopStyleColor();
                    ImGui::TableSetColumnIndex(3);
                    ImGui::TextDisabled("%s", account.id.c_str());
                    ImGui::TableSetColumnIndex(4);
                    ImGui::PushID(account.id.c_str());
                    if (banned) {
                        if (ImGui::SmallButton("Unban")) {
                            std::string err;
                            if (account_.unbanAccount(account.id, err)) {
                                notice_ = "Unbanned @" + account.handle;
                                refreshAccounts();
                            } else {
                                error_ = err;
                            }
                        }
                    } else {
                        if (ImGui::SmallButton("Ban")) {
                            banId_ = account.id;
                            banHandle_ = account.handle;
                            banReason_[0] = 0;
                            openBan_ = true;
                        }
                    }
                    ImGui::PopID();
                }
                ImGui::EndTable();
            }
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Audit")) {
            if (!auditLoaded_) refreshAudit();
            if (ImGui::Button("Refresh")) refreshAudit();
            ImGui::Separator();
            if (ImGui::BeginTable("##audit", 5,
                                  ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH |
                                      ImGuiTableFlags_SizingStretchProp)) {
                ImGui::TableSetupColumn("Time", ImGuiTableColumnFlags_WidthFixed, 145.0f);
                ImGui::TableSetupColumn("Actor", ImGuiTableColumnFlags_WidthFixed, 150.0f);
                ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthFixed, 150.0f);
                ImGui::TableSetupColumn("Target", ImGuiTableColumnFlags_WidthStretch, 2.0f);
                ImGui::TableSetupColumn("Metadata", ImGuiTableColumnFlags_WidthStretch, 2.0f);
                ImGui::TableHeadersRow();
                for (const auto& entry : audit_) {
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::TextDisabled("%s", entry.createdAt.c_str());
                    ImGui::TableSetColumnIndex(1);
                    ImGui::TextUnformatted(entry.actor.c_str());
                    ImGui::TableSetColumnIndex(2);
                    ImGui::TextUnformatted(entry.action.c_str());
                    ImGui::TableSetColumnIndex(3);
                    ImGui::TextDisabled("%s", entry.target.c_str());
                    ImGui::TableSetColumnIndex(4);
                    ImGui::TextDisabled("%s", entry.metadata.c_str());
                }
                ImGui::EndTable();
            }
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }

    if (openBan_) {
        ImGui::OpenPopup("Ban account");
        openBan_ = false;
    }
    if (ImGui::BeginPopupModal("Ban account", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("Ban @%s?", banHandle_.c_str());
        ImGui::TextWrapped("Active sessions are revoked, the bootstrap will disconnect the account, "
                           "and every IP observed on its sessions is banned.");
        ImGui::SetNextItemWidth(420);
        ImGui::InputTextWithHint("##banreason", "Reason (optional)", banReason_, sizeof banReason_);
        if (ImGui::Button("Ban", ImVec2(120, 0))) {
            std::string err;
            if (account_.banAccount(banId_, banReason_, err)) {
                notice_ = "Banned @" + banHandle_;
                refreshAccounts();
                ImGui::CloseCurrentPopup();
            } else {
                error_ = err;
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(120, 0))) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }

    ImGui::End();
}

} // namespace rw
