#include "client/update_ui.h"

#include <imgui.h>

#include <cstdio>
#include <cstdlib>

namespace rw {

bool UpdateUi::draw() {
    UpdateState state = updater_.state();
    if (state == UpdateState::Idle || state == UpdateState::Checking) return false;

    UpdateInfo info = updater_.info();
    if (state == UpdateState::Available && info.version != notifiedVersion_) {
        notifiedVersion_ = info.version;
        dismissed_ = false;
#ifndef _WIN32
        if (!info.version.empty()) {
            std::string version;
            for (char c : info.version) {
                if ((c >= '0' && c <= '9') || c == '.') version.push_back(c);
            }
            if (!version.empty()) {
                std::string cmd = "notify-send -a RoseWire 'RoseWire update' "
                                  "'RoseWire " + version + " is available.' >/dev/null 2>&1 &";
                (void)std::system(cmd.c_str());
            }
        }
#endif
    }
    if (state == UpdateState::Available && dismissed_) return false;
    if (state == UpdateState::Error && dismissed_) return false;
    if (state == UpdateState::Ready && dismissed_) return false;

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f,
                                 vp->WorkPos.y + vp->WorkSize.y * 0.5f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(560, 0), ImGuiCond_Always);
    ImGui::Begin("RoseWire Update", nullptr,
                 ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoMove);

    if (state == UpdateState::Available) {
        ImGui::Text("RoseWire %s is available.", info.version.c_str());
        if (!info.notes.empty()) {
            ImGui::Spacing();
            ImGui::TextWrapped("%s", info.notes.c_str());
        }
        ImGui::Spacing();
        if (ImGui::Button("Download update", ImVec2(-1, 0))) {
            updater_.downloadAsync();
        }
        if (ImGui::Button("Later", ImVec2(-1, 0))) dismissed_ = true;
    } else if (state == UpdateState::Downloading) {
        ImGui::TextUnformatted("Downloading the update...");
        uint64_t total = updater_.total();
        uint64_t got = updater_.downloaded();
        if (total > 0) {
            ImGui::ProgressBar(float(got) / float(total), ImVec2(-1, 0));
        } else {
            ImGui::TextDisabled("Please wait...");
        }
    } else if (state == UpdateState::Ready) {
        ImGui::Text("RoseWire %s is ready to install.", info.version.c_str());
        ImGui::Spacing();
        if (!applyError_.empty()) {
            ImGui::TextColored(ImVec4(0.95f, 0.38f, 0.45f, 1.0f), "%s", applyError_.c_str());
            ImGui::Spacing();
        }
        if (ImGui::Button("Restart and update", ImVec2(-1, 0))) {
            std::string err;
            if (updater_.applyAndRestart(err)) {
                restartRequested_ = true;
            } else {
                applyError_ = err;
            }
        }
        if (ImGui::Button("Later", ImVec2(-1, 0))) dismissed_ = true;
    } else if (state == UpdateState::Error) {
        ImGui::TextUnformatted("The update could not be installed.");
        ImGui::Spacing();
        ImGui::TextWrapped("%s", updater_.error().c_str());
        ImGui::Spacing();
        if (ImGui::Button("Try again", ImVec2(-1, 0))) {
            updater_.dismissError();
            updater_.checkAsync();
        }
        if (ImGui::Button("Later", ImVec2(-1, 0))) dismissed_ = true;
    }

    ImGui::End();
    return restartRequested_;
}

} // namespace rw
