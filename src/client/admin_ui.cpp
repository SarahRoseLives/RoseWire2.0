#include "client/admin_ui.h"

#include <imgui.h>

#include <cstring>

namespace rw {

AdminUi::AdminUi(AccountClient& account) : account_(account) {}

void AdminUi::refreshAccounts() {
    loaded_ = true;
    std::string err;
    if (account_.listAccounts(filter_, accounts_, err)) error_.clear();
    else error_ = err;
}

void AdminUi::refreshAudit() {
    auditLoaded_ = true;
    std::string err;
    if (account_.listAudit(audit_, err)) error_.clear();
    else error_ = err;
}

void AdminUi::refreshDetail() {
    detailLoaded_ = true;
    std::string err;
    if (detailId_.empty()) return;
    if (!account_.accountDetail(detailId_, detailAccount_, devices_, sessions_, recovery_,
                                accountRooms_, err))
        error_ = err;
}

void AdminUi::refreshIPBans() {
    ipLoaded_ = true;
    std::string err;
    if (!account_.listIPBans(ipBans_, err)) error_ = err;
}

void AdminUi::refreshRooms() {
    roomsLoaded_ = true;
    std::string err;
    if (!account_.listRooms(rooms_, err)) error_ = err;
}

void AdminUi::draw(bool* open) {
    if (!loaded_) refreshAccounts();
    ImGui::SetNextWindowSize(ImVec2(1120, 650), ImGuiCond_FirstUseEver);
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
            if (ImGui::Button("Search")) { refreshAccounts(); notice_.clear(); }
            ImGui::SameLine();
            if (ImGui::Button("Refresh")) { refreshAccounts(); notice_.clear(); }
            ImGui::Separator();
            if (ImGui::BeginTable("##accounts", 5,
                                  ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH |
                                      ImGuiTableFlags_SizingStretchProp)) {
                ImGui::TableSetupColumn("Handle", ImGuiTableColumnFlags_WidthStretch, 2.0f);
                ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthFixed, 140.0f);
                ImGui::TableSetupColumn("Hold", ImGuiTableColumnFlags_WidthFixed, 50.0f);
                ImGui::TableSetupColumn("Account ID", ImGuiTableColumnFlags_WidthFixed, 270.0f);
                ImGui::TableSetupColumn("Actions", ImGuiTableColumnFlags_WidthFixed, 190.0f);
                ImGui::TableHeadersRow();
                for (auto& account : accounts_) {
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::TextUnformatted(account.handle.c_str());
                    ImGui::TableSetColumnIndex(1);
                    bool banned = account.status == "banned";
                    ImGui::TextColored(banned ? ImVec4(0.95f, 0.38f, 0.45f, 1.0f)
                                              : ImVec4(0.45f, 0.85f, 0.55f, 1.0f),
                                       "%s / %s", account.status.c_str(), account.role.c_str());
                    ImGui::TableSetColumnIndex(2);
                    bool hold = account.legalHold;
                    ImGui::PushID(account.id.c_str());
                    if (ImGui::Checkbox("##hold", &hold)) {
                        std::string err;
                        if (account_.setAccountLegalHold(account.id, hold, err)) {
                            account.legalHold = hold;
                            notice_ = hold ? "Legal hold enabled" : "Legal hold removed";
                        } else {
                            error_ = err;
                        }
                    }
                    ImGui::TableSetColumnIndex(3);
                    ImGui::TextDisabled("%s", account.id.c_str());
                    ImGui::TableSetColumnIndex(4);
                    if (ImGui::SmallButton("Details")) {
                        detailId_ = account.id;
                        detailLoaded_ = false;
                        refreshDetail();
                    }
                    ImGui::SameLine();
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
                    } else if (ImGui::SmallButton("Ban")) {
                        banId_ = account.id;
                        banHandle_ = account.handle;
                        banReason_[0] = 0;
                        openBan_ = true;
                    }
                    ImGui::PopID();
                }
                ImGui::EndTable();
            }
            ImGui::EndTabItem();
        }

        if (ImGui::BeginTabItem("Account Detail")) {
            if (detailId_.empty()) {
                ImGui::TextDisabled("Select Details on an account.");
            } else {
                if (!detailLoaded_) refreshDetail();
                ImGui::Text("Handle: @%s   ID: %s", detailAccount_.handle.c_str(),
                            detailAccount_.id.c_str());
                ImGui::TextDisabled("Status: %s   Role: %s   Trust: %d   Terms: %s",
                                    detailAccount_.status.c_str(), detailAccount_.role.c_str(),
                                    detailAccount_.trustLevel,
                                    detailAccount_.termsVersion.empty()
                                        ? "not recorded"
                                        : detailAccount_.termsVersion.c_str());
                ImGui::TextDisabled("Created: %s   Updated: %s",
                                    detailAccount_.createdAt.c_str(),
                                    detailAccount_.updatedAt.c_str());
                if (!detailAccount_.banReason.empty())
                    ImGui::TextColored(ImVec4(0.95f, 0.6f, 0.3f, 1.0f), "Ban: %s (%s)",
                                       detailAccount_.banReason.c_str(),
                                       detailAccount_.bannedAt.c_str());
                if (!detailAccount_.deletedAt.empty())
                    ImGui::TextDisabled("Deleted: %s", detailAccount_.deletedAt.c_str());
                bool hold = detailAccount_.legalHold;
                if (ImGui::Checkbox("Legal hold", &hold)) {
                    std::string err;
                    if (account_.setAccountLegalHold(detailAccount_.id, hold, err)) {
                        detailAccount_.legalHold = hold;
                        refreshAccounts();
                    } else {
                        error_ = err;
                    }
                }
                ImGui::TextDisabled("Recovery codes: %d total / %d unused",
                                    recovery_.total, recovery_.unused);
                if (ImGui::BeginChild("##detailscroll", ImVec2(0, -1))) {
                    ImGui::SeparatorText("Devices");
                    if (ImGui::BeginTable("##devices", 5,
                                          ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH)) {
                        ImGui::TableSetupColumn("ID");
                        ImGui::TableSetupColumn("Name");
                        ImGui::TableSetupColumn("Public Key");
                        ImGui::TableSetupColumn("Status");
                        ImGui::TableSetupColumn("Last Seen");
                        ImGui::TableHeadersRow();
                        for (auto& d : devices_) {
                            ImGui::TableNextRow();
                            ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted(d.id.c_str());
                            ImGui::TableSetColumnIndex(1); ImGui::TextUnformatted(d.name.c_str());
                            ImGui::TableSetColumnIndex(2); ImGui::TextUnformatted(d.publicKey.c_str());
                            ImGui::TableSetColumnIndex(3); ImGui::TextUnformatted(d.status.c_str());
                            ImGui::TableSetColumnIndex(4); ImGui::TextUnformatted(d.lastSeenAt.c_str());
                        }
                        ImGui::EndTable();
                    }
                    ImGui::SeparatorText("Sessions");
                    if (ImGui::BeginTable("##sessions", 6,
                                          ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH)) {
                        ImGui::TableSetupColumn("IP");
                        ImGui::TableSetupColumn("Device");
                        ImGui::TableSetupColumn("Created");
                        ImGui::TableSetupColumn("Refresh Expires");
                        ImGui::TableSetupColumn("Revoked");
                        ImGui::TableSetupColumn("User Agent");
                        ImGui::TableHeadersRow();
                        for (auto& s : sessions_) {
                            ImGui::TableNextRow();
                            ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted(s.clientIp.c_str());
                            ImGui::TableSetColumnIndex(1); ImGui::TextUnformatted(s.deviceId.c_str());
                            ImGui::TableSetColumnIndex(2); ImGui::TextUnformatted(s.createdAt.c_str());
                            ImGui::TableSetColumnIndex(3); ImGui::TextUnformatted(s.refreshExpiresAt.c_str());
                            ImGui::TableSetColumnIndex(4); ImGui::TextUnformatted(s.revokedAt.c_str());
                            ImGui::TableSetColumnIndex(5); ImGui::TextUnformatted(s.userAgent.c_str());
                        }
                        ImGui::EndTable();
                    }
                    ImGui::SeparatorText("Rooms");
                    if (ImGui::BeginTable("##accountrooms", 4,
                                          ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH)) {
                        ImGui::TableSetupColumn("Room");
                        ImGui::TableSetupColumn("Role");
                        ImGui::TableSetupColumn("Status");
                        ImGui::TableSetupColumn("Last Seen");
                        ImGui::TableHeadersRow();
                        for (auto& r : accountRooms_) {
                            ImGui::TableNextRow();
                            ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted(r.name.c_str());
                            ImGui::TableSetColumnIndex(1); ImGui::TextUnformatted(r.role.c_str());
                            ImGui::TableSetColumnIndex(2); ImGui::TextUnformatted(r.status.c_str());
                            ImGui::TableSetColumnIndex(3); ImGui::TextUnformatted(r.lastSeen.c_str());
                        }
                        ImGui::EndTable();
                    }
                }
                ImGui::EndChild();
            }
            ImGui::EndTabItem();
        }

        if (ImGui::BeginTabItem("IP Bans")) {
            if (!ipLoaded_) refreshIPBans();
            if (ImGui::Button("Refresh")) refreshIPBans();
            ImGui::Separator();
            if (ImGui::BeginTable("##ipbans", 6,
                                  ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH)) {
                ImGui::TableSetupColumn("IP");
                ImGui::TableSetupColumn("Reason");
                ImGui::TableSetupColumn("Source Account");
                ImGui::TableSetupColumn("Created");
                ImGui::TableSetupColumn("Hold");
                ImGui::TableSetupColumn("Actions");
                ImGui::TableHeadersRow();
                for (auto& ban : ipBans_) {
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted(ban.ip.c_str());
                    ImGui::TableSetColumnIndex(1); ImGui::TextUnformatted(ban.reason.c_str());
                    ImGui::TableSetColumnIndex(2); ImGui::TextUnformatted(ban.sourceAccountId.c_str());
                    ImGui::TableSetColumnIndex(3); ImGui::TextUnformatted(ban.createdAt.c_str());
                    ImGui::TableSetColumnIndex(4);
                    bool hold = ban.legalHold;
                    ImGui::PushID(ban.ip.c_str());
                    if (ImGui::Checkbox("##iphold", &hold)) {
                        std::string err;
                        if (account_.setIPBanLegalHold(ban.ip, hold, err)) ban.legalHold = hold;
                        else error_ = err;
                    }
                    ImGui::TableSetColumnIndex(5);
                    if (ImGui::SmallButton("Unban")) {
                        std::string err;
                        if (account_.unbanIP(ban.ip, err)) refreshIPBans();
                        else error_ = err;
                    }
                    ImGui::PopID();
                }
                ImGui::EndTable();
            }
            ImGui::EndTabItem();
        }

        if (ImGui::BeginTabItem("Rooms")) {
            if (!roomsLoaded_) refreshRooms();
            if (ImGui::Button("Refresh")) refreshRooms();
            ImGui::Separator();
            if (ImGui::BeginTable("##rooms", 6,
                                  ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH)) {
                ImGui::TableSetupColumn("Room");
                ImGui::TableSetupColumn("Name");
                ImGui::TableSetupColumn("Owner");
                ImGui::TableSetupColumn("Members");
                ImGui::TableSetupColumn("Hold");
                ImGui::TableSetupColumn("Updated");
                ImGui::TableHeadersRow();
                for (auto& room : rooms_) {
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted(room.id.c_str());
                    ImGui::TableSetColumnIndex(1); ImGui::TextUnformatted(room.name.c_str());
                    ImGui::TableSetColumnIndex(2); ImGui::TextUnformatted(room.ownerAccountId.c_str());
                    ImGui::TableSetColumnIndex(3); ImGui::Text("%d", room.members);
                    ImGui::TableSetColumnIndex(4);
                    bool hold = room.legalHold;
                    ImGui::PushID(room.id.c_str());
                    if (ImGui::Checkbox("##roomhold", &hold)) {
                        std::string err;
                        if (account_.setRoomLegalHold(room.id, hold, err)) room.legalHold = hold;
                        else error_ = err;
                    }
                    ImGui::TableSetColumnIndex(5); ImGui::TextUnformatted(room.updatedAt.c_str());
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
            if (ImGui::BeginTable("##audit", 6,
                                  ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH |
                                      ImGuiTableFlags_SizingStretchProp)) {
                ImGui::TableSetupColumn("Time", ImGuiTableColumnFlags_WidthFixed, 145.0f);
                ImGui::TableSetupColumn("Actor", ImGuiTableColumnFlags_WidthFixed, 150.0f);
                ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthFixed, 150.0f);
                ImGui::TableSetupColumn("Target", ImGuiTableColumnFlags_WidthStretch, 2.0f);
                ImGui::TableSetupColumn("Source IP", ImGuiTableColumnFlags_WidthFixed, 125.0f);
                ImGui::TableSetupColumn("Metadata", ImGuiTableColumnFlags_WidthStretch, 2.0f);
                ImGui::TableHeadersRow();
                for (const auto& entry : audit_) {
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0); ImGui::TextDisabled("%s", entry.createdAt.c_str());
                    ImGui::TableSetColumnIndex(1); ImGui::TextUnformatted(entry.actor.c_str());
                    ImGui::TableSetColumnIndex(2); ImGui::TextUnformatted(entry.action.c_str());
                    ImGui::TableSetColumnIndex(3); ImGui::TextDisabled("%s", entry.target.c_str());
                    ImGui::TableSetColumnIndex(4); ImGui::TextUnformatted(entry.sourceIp.c_str());
                    ImGui::TableSetColumnIndex(5); ImGui::TextDisabled("%s", entry.metadata.c_str());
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
