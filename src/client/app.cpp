#include "client/app.h"
#include "client/admin_ui.h"
#include "client/theme.h"
#include "core/util.h"

#include <imgui.h>
#include <imgui_internal.h>

#include <GLFW/glfw3.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <map>
#include <set>

#ifndef _WIN32
#include <unistd.h>
#endif

namespace rw {
namespace {

bool containsCI(const std::string& hay, const std::string& needle) {
    if (needle.empty()) return true;
    auto it = std::search(hay.begin(), hay.end(), needle.begin(), needle.end(),
                          [](char a, char b) {
                              return std::tolower(static_cast<unsigned char>(a)) ==
                                     std::tolower(static_cast<unsigned char>(b));
                          });
    return it != hay.end();
}

std::string timeOf(uint64_t ms) {
    time_t t = time_t(ms / 1000);
    struct tm tmv;
#ifdef _WIN32
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    char buf[8];
    std::strftime(buf, sizeof buf, "%H:%M", &tmv);
    return buf;
}

ImVec4 routeColor(RouteKind r) {
    switch (r) {
    case RouteKind::Direct: return hexColor("#4ade80");
    case RouteKind::PeerRelay: return hexColor("#fbbf24");
    case RouteKind::BootstrapRelay: return hexColor("#fb923c");
    case RouteKind::Connecting: return hexColor("#e05a7a");
    case RouteKind::Offline: return hexColor("#8b8496");
    }
    return hexColor("#8b8496");
}

const char* routeTag(RouteKind r) {
    switch (r) {
    case RouteKind::Direct: return "P2P";
    case RouteKind::PeerRelay: return "RELAY";
    case RouteKind::BootstrapRelay: return "BOOT";
    case RouteKind::Connecting: return "...";
    case RouteKind::Offline: return "OFF";
    }
    return "OFF";
}

std::string truncate(const std::string& s, size_t n) {
    if (s.size() <= n) return s;
    return s.substr(0, n - 1) + "~";
}

std::string notifyText(const NetTransfer& t) {
    if (t.failed) return t.error.empty() ? "failed" : t.error;
    if (t.completed) return "done";
    return humanRate(t.speed);
}

std::string channelPrefix(const ChannelState& ch) { return ch.manifest.isPrivate ? "* " : "# "; }

bool peerInChannel(const ChannelState& ch, const std::string& peerId) {
    return rosterHasMember(ch.roster, channelKeyFromHex(peerId));
}

bool peerOnline(const NetPeer& p) { return p.online || p.route != RouteKind::Offline; }

void playDmSound() {
#ifdef _WIN32
    return;
#else
    const char* sound = "/usr/share/sounds/freedesktop/stereo/message.oga";
    if (access(sound, R_OK) == 0 && access("/usr/bin/paplay", X_OK) == 0) {
        std::system("paplay /usr/share/sounds/freedesktop/stereo/message.oga >/dev/null 2>&1 &");
    } else {
        std::system("canberra-gtk-play -i message >/dev/null 2>&1 &");
    }
#endif
}

void showDmDesktopNotification(const std::string& label) {
#ifdef _WIN32
    (void)label;
    return;
#else
    if (!getenv("DISPLAY") && !getenv("WAYLAND_DISPLAY")) return;
    std::string safe;
    for (char c : label) {
        unsigned char u = static_cast<unsigned char>(c);
        if (std::isalnum(u) || c == '@' || c == '_' || c == '-' || c == '.' || c == ' ')
            safe.push_back(c);
    }
    std::string cmd = "notify-send -a RoseWire 'RoseWire' 'New direct message from " + safe +
                      "' >/dev/null 2>&1 &";
    std::system(cmd.c_str());
#endif
}

} // namespace

App::App(NetworkClient& net, GLFWwindow* window, AccountClient* account)
    : net_(net), window_(window), account_(account) {}

App::~App() = default;

ChannelState* App::selectedChannel(NetState& st) {
    for (auto& ch : st.channels)
        if (channelIdHex(ch.manifest.id) == selectedChannel_) {
            ch.unread = 0;
            return &ch;
        }
    for (auto& ch : st.channels) {
        if (ch.joined) {
            selectedChannel_ = channelIdHex(ch.manifest.id);
            ch.unread = 0;
            return &ch;
        }
    }
    if (!st.channels.empty()) {
        selectedChannel_ = channelIdHex(st.channels.front().manifest.id);
        st.channels.front().unread = 0;
        return &st.channels.front();
    }
    return nullptr;
}

bool App::amIAdmin(const ChannelState& ch, NetState& st) {
    return isChannelAdmin(ch.manifest, channelKeyFromHex(st.localId));
}

std::string App::peerLabel(NetState& st, const std::string& peerId) {
    auto it = st.peers.find(peerId);
    if (it != st.peers.end() && !it->second.nickname.empty()) return "@" + it->second.nickname;
    return "@" + shortId(peerId, 4, 4);
}

bool App::accountBound() const {
    return account_ && !account_->info().accountId.empty();
}

void App::appToast(NetState& /*st*/, const std::string& text) {
    toasts_.push_back({text, nowMs() + 3400});
    if (toasts_.size() > 6) toasts_.pop_front();
}

void App::draw() {
    std::lock_guard<std::mutex> lk(net_.mutex());
    NetState& st = net_.state();
    collectToasts(st);

    if (st.directNotifySeq != lastDirectNotifySeq_) {
        lastDirectNotifySeq_ = st.directNotifySeq;
        bool focused = window_ && glfwGetWindowAttrib(window_, GLFW_FOCUSED);
        bool active = showDm_ && dmPeer_ == st.lastDirectPeer && focused;
        if (!active && !st.lastDirectPeer.empty()) {
            std::string label = peerLabel(st, st.lastDirectPeer);
            appToast(st, "New direct message from " + label);
            playDmSound();
            showDmDesktopNotification(label);
        }
    }

    if (!accountBound() && ImGui::IsKeyPressed(ImGuiKey_F2, false) && !editingNick_) {
        editingNick_ = true;
        std::snprintf(nickBuf_, sizeof nickBuf_, "%s", st.nickname.c_str());
    }

    drawMenuBar(st);

    ImGuiID dockId = ImGui::DockSpaceOverViewport(0, ImGui::GetMainViewport(), 0);
    ImVec2 work = ImGui::GetMainViewport()->WorkSize;
    bool needLayout = false;
    if (!layoutBuilt_) {
        layoutBuilt_ = true;
        builtSize_ = work;
        needLayout = needsInitialLayout_;
    } else if (resetLayout_) {
        resetLayout_ = false;
        needLayout = true;
    } else if (resizeRebuilds_ < 4 && builtSize_.x > 0.0f &&
               (std::abs(work.x - builtSize_.x) > builtSize_.x * 0.25f ||
                std::abs(work.y - builtSize_.y) > builtSize_.y * 0.25f)) {
        needLayout = true;
        ++resizeRebuilds_;
    }
    if (needLayout) {
        buildLayout(dockId);
        builtSize_ = work;
    }

    drawLeftPanel(st);
    drawCenterPanel(st);
    drawPeerBrowser(st);
    drawTransfers(st);

    drawCreateChannelDialog(st);
    drawBrowseChannelsDialog(st);
    drawChannelManagerDialog(st);
    drawImportInviteDialog(st);
    drawShareBrowserDialog(st);
    drawDeleteAccountDialog();
    if (showMetrics_) drawMetrics(st);
    if (editingNick_) drawNickBar(st);
    drawAdmin();
    drawToasts();
}

void App::buildLayout(ImGuiID dockId) {
    ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::DockBuilderRemoveNode(dockId);
    ImGui::DockBuilderAddNode(dockId, ImGuiDockNodeFlags_DockSpace);
    ImGui::DockBuilderSetNodeSize(dockId, vp->WorkSize);

    ImGuiID main = dockId;
    ImGuiID bottom = 0, left = 0, right = 0;
    bottom = ImGui::DockBuilderSplitNode(main, ImGuiDir_Down, 0.185f, nullptr, &main);
    left = ImGui::DockBuilderSplitNode(main, ImGuiDir_Left, 0.19f, nullptr, &main);
    right = ImGui::DockBuilderSplitNode(main, ImGuiDir_Right, 0.24f, nullptr, &main);

    ImGui::DockBuilderDockWindow("Channels & Peers", left);
    ImGui::DockBuilderDockWindow("Peer Browser", right);
    ImGui::DockBuilderDockWindow("Transfers", bottom);
    ImGui::DockBuilderDockWindow("Channel", main);
    ImGui::DockBuilderFinish(dockId);
}

void App::drawMenuBar(NetState& st) {
    if (!ImGui::BeginMainMenuBar()) return;

    ImGui::TextColored(hexColor("#f06e8d"), "RoseWire");

    if (ImGui::BeginMenu("File")) {
        if (accountBound()) {
            ImGui::TextDisabled("Account handle: @%s", st.nickname.c_str());
        } else if (ImGui::MenuItem("Set Local Nickname...", "F2")) {
            editingNick_ = true;
            std::snprintf(nickBuf_, sizeof nickBuf_, "%s", st.nickname.c_str());
        }
        if (ImGui::MenuItem(accountBound() ? "Rescan Channel Shares" : "Rescan Shared Directory"))
            net_.rescan();
        ImGui::TextDisabled("%zu files • %s", st.sharedCount, humanBytes(st.sharedBytes).c_str());
        ImGui::Separator();
        if (ImGui::MenuItem("Clear Completed Transfers")) net_.clearCompletedTransfers();
        ImGui::Separator();
        if (ImGui::MenuItem("Quit")) glfwSetWindowShouldClose(window_, 1);
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Channels")) {
        if (ImGui::MenuItem("Create Channel...")) {
            showCreateChannel_ = true;
            channelName_[0] = channelTopic_[0] = 0;
            createPrivate_ = false;
        }
        if (ImGui::MenuItem("Browse Public Channels...")) {
            showBrowseChannels_ = true;
            net_.requestChannelDirectory();
        }
        if (ImGui::MenuItem("Channel Settings...", nullptr, false,
                            !selectedChannel_.empty())) {
            showChannelManager_ = true;
        }
        if (ImGui::MenuItem("Import Invite Code...")) showImportInvite_ = true;
        ImGui::Separator();
        if (ImGui::MenuItem("Refresh Public Directory")) net_.requestChannelDirectory();
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("View")) {
        if (ImGui::MenuItem("Theme: RoseWire Dark", nullptr, !classic_)) {
            classic_ = false;
            applyRoseTheme();
        }
        if (ImGui::MenuItem("Theme: ImGui Classic Blue", nullptr, classic_)) {
            classic_ = true;
            applyClassicTheme();
        }
        ImGui::Separator();
        ImGui::MenuItem("Metrics / FPS Overlay", nullptr, &showMetrics_);
        ImGui::MenuItem("Show Offline Peers", nullptr, &showOffline_);
        if (ImGui::MenuItem("Reset Docking Layout")) resetLayout_ = true;
        ImGui::EndMenu();
    }
    if (account_ && account_->isAdmin()) {
        if (ImGui::BeginMenu("Admin")) {
            if (ImGui::MenuItem("Network Admin...")) {
                if (!adminUi_) adminUi_ = std::make_unique<AdminUi>(*account_);
                showAdmin_ = true;
            }
            ImGui::EndMenu();
        }
    }
    if (ImGui::BeginMenu("Network")) {
        ImGui::TextDisabled("Bootstrap: %s:%u", st.bootstrapHost.c_str(), unsigned(st.bootstrapPort));
        ImGui::TextDisabled("Status: %s", st.bootstrapOnline
                                             ? "online"
                                             : (st.lastError.empty() ? "connecting" : st.lastError.c_str()));
        ImGui::TextDisabled("Identity: ed25519:%s", shortId(st.localId, 4, 4).c_str());
        if (!accountLabel_.empty()) {
            ImGui::TextDisabled("Account: @%s%s", accountLabel_.c_str(),
                                (account_ && account_->isAdmin()) ? " [admin]" : "");
        }
        if (ImGui::MenuItem("Copy Device Public Key")) ImGui::SetClipboardText(st.localId.c_str());
        ImGui::TextDisabled("Listening: %s",
                            st.listenEndpoint.empty()
                                ? ("0.0.0.0:" + std::to_string(st.listenPort)).c_str()
                                : st.listenEndpoint.c_str());
        ImGui::TextDisabled("Transport: TCP + WebRTC/ICE + libsodium");
        ImGui::Separator();
        bool relayOnly = st.forceRelay;
        if (ImGui::MenuItem("Relay-only mode", nullptr, &relayOnly)) net_.setForceRelay(relayOnly);
        if (ImGui::MenuItem("Reconnect to bootstrap")) net_.reconnectBootstrap();
        if (ImGui::MenuItem("Request Channel Directory")) net_.requestChannelDirectory();
        if (accountBound() && account_ && account_->hasSession()) {
            ImGui::Separator();
            if (ImGui::MenuItem("Delete Account...")) {
                showDeleteAccount_ = true;
                deleteAccountConfirm_[0] = 0;
                deleteAccountError_.clear();
            }
        }
        ImGui::EndMenu();
    }

    float winW = ImGui::GetWindowWidth();
    if (winW > 860.0f) {
        ImGui::SameLine(winW - 540.0f);
        ImGui::TextColored(st.bootstrapOnline ? hexColor("#34d399") : hexColor("#f87171"), "%s",
                           st.bootstrapOnline ? "[ONLINE]" : "[OFFLINE]");
        ImGui::SameLine();
        std::string handle = "@" + st.nickname;
        if (accountBound()) {
            ImGui::TextColored(hexColor("#f06e8d"), "%s", handle.c_str());
        } else if (ImGui::SmallButton(handle.c_str())) {
            editingNick_ = true;
            std::snprintf(nickBuf_, sizeof nickBuf_, "%s", st.nickname.c_str());
        }
        ImGui::SameLine();
        ImGui::TextDisabled(accountBound() ? "| Channel files: %zu" : "| Sharing: %zu files",
                            st.sharedCount);
        ImGui::SameLine();
        ImGui::TextColored(hexColor("#e05a7a"), "| Mesh: %d P2P / %d relay", st.directCount,
                           st.peerRelayCount + st.bootstrapRelayCount);
    } else {
        ImGui::SameLine();
        ImGui::TextColored(st.bootstrapOnline ? hexColor("#34d399") : hexColor("#f87171"), "%s",
                           st.bootstrapOnline ? "[ONLINE]" : "[OFFLINE]");
        ImGui::SameLine();
        ImGui::TextColored(hexColor("#e05a7a"), "@%s", st.nickname.c_str());
    }

    ImGui::EndMainMenuBar();
}

void App::drawNickBar(NetState& /*st*/) {
    ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + 34.0f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.98f);
    ImGui::PushStyleColor(ImGuiCol_Border, hexColor("#e05a7a"));
    ImGui::Begin("##nickbar", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::TextColored(hexColor("#f06e8d"), "Nickname:");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(220.0f);
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    bool enter = ImGui::InputText("##nickname", nickBuf_, sizeof nickBuf_,
                                  ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    bool ok = ImGui::Button("OK") || enter;
    ImGui::SameLine();
    bool cancel = ImGui::Button("Cancel");
    ImGui::SameLine();
    ImGui::TextDisabled("(keypair unchanged)");
    ImGui::End();
    ImGui::PopStyleColor();
    if (ok) {
        std::string nick = nickBuf_;
        if (!nick.empty()) net_.setNickname(nick);
        editingNick_ = false;
    } else if (cancel) {
        editingNick_ = false;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) editingNick_ = false;
}

void App::drawLeftPanel(NetState& st) {
    ImGui::Begin("Channels & Peers");
    ChannelState* currentChannel = selectedChannel(st);
    std::string currentChannelId =
        currentChannel ? channelIdHex(currentChannel->manifest.id) : std::string();

    if (ImGui::Button("+ Create")) {
        showCreateChannel_ = true;
        channelName_[0] = channelTopic_[0] = 0;
        createPrivate_ = false;
    }
    ImGui::SameLine();
    if (ImGui::Button("Browse")) {
        showBrowseChannels_ = true;
        net_.requestChannelDirectory();
    }
    ImGui::SameLine();
    if (ImGui::Button("Code")) showImportInvite_ = true;

    if (!selectedChannel_.empty()) {
        ImGui::SameLine(ImGui::GetWindowWidth() - 86.0f);
        if (ImGui::SmallButton("Settings")) showChannelManager_ = true;
    }

    ImGui::Spacing();
    if (ImGui::CollapsingHeader("CHANNELS", ImGuiTreeNodeFlags_DefaultOpen)) {
        if (st.channels.empty())
            ImGui::TextDisabled("No channels yet. Create or browse public channels.");
        for (auto& ch : st.channels) {
            std::string id = channelIdHex(ch.manifest.id);
            ImGui::PushID(id.c_str());
            std::string label = channelPrefix(ch) + ch.manifest.name;
            if (isBuiltinChannel(ch.manifest.id)) label += "  [pinned]";
            if (ch.meshActive) label += " [mesh]";
            if (ch.meshPaused) label += " [paused]";
            if (!ch.joined && !isBuiltinChannel(ch.manifest.id)) label += " (pending)";
            bool sel = id == selectedChannel_;
            if (ImGui::Selectable(label.c_str(), sel)) {
                selectedChannel_ = id;
                ch.unread = 0;
                searchBuf_[0] = 0;
                showDm_ = false;
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s\nid: %s\nmembers: %zu%s", ch.manifest.topic.c_str(),
                                  id.c_str(), ch.roster.members.size(),
                                  isBuiltinChannel(ch.manifest.id)
                                      ? "\nBuilt-in public channel (pinned)"
                                      : "");
            }
            if (ch.unread > 0) {
                ImGui::SameLine(ImGui::GetWindowWidth() - 38.0f);
                ImGui::TextColored(hexColor("#e05a7a"), "%u", ch.unread);
            }
            if (!ch.joined) {
                if (isBuiltinChannel(ch.manifest.id))
                    ImGui::TextDisabled("   not joined — select to join");
                else
                    ImGui::TextDisabled("   waiting for admin approval");
            }
            ImGui::PopID();
        }
    }

    ImGui::Spacing();
    if (ImGui::CollapsingHeader("PEERS IN MESH", ImGuiTreeNodeFlags_DefaultOpen)) {
        std::vector<std::string> ids;
        ids.reserve(st.peers.size());
        for (auto& [id, p] : st.peers) {
            if (!showOffline_ && !p.online && p.route == RouteKind::Offline) continue;
            ids.push_back(id);
        }
        std::sort(ids.begin(), ids.end(), [&](const std::string& a, const std::string& b) {
            const NetPeer& pa = st.peers[a];
            const NetPeer& pb = st.peers[b];
            bool oa = pa.route != RouteKind::Offline;
            bool ob = pb.route != RouteKind::Offline;
            if (oa != ob) return oa;
            return pa.nickname < pb.nickname;
        });
        if (ids.empty()) ImGui::TextDisabled("No peers yet — waiting for the mesh.");
        for (auto& id : ids) {
            NetPeer& p = st.peers[id];
            ImGui::PushID(id.c_str());
            bool sel = selectedPeer_ == id;
            ImGui::PushStyleColor(ImGuiCol_Text, hexColor(p.color));
            std::string label = "● @" + truncate(p.nickname, 18);
            auto unreadIt = st.directUnread.find(id);
            if (unreadIt != st.directUnread.end() && unreadIt->second > 0)
                label += " (" + std::to_string(unreadIt->second) + ")";
            if (ImGui::Selectable(label.c_str(), sel)) {
                selectedPeer_ = id;
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("@%s", p.nickname.c_str());
            ImGui::PopStyleColor();
            ImGui::SameLine(ImGui::GetWindowWidth() - 84.0f);
            ImGui::TextColored(routeColor(p.route), "[%s]", routeTag(p.route));
            std::string note;
            if (currentChannel && currentChannel->joined) {
                if (peerInChannel(*currentChannel, id)) {
                    auto cit = p.channelFiles.find(currentChannelId);
                    if (cit != p.channelFiles.end() && cit->second.haveSummary)
                        note = std::to_string(cit->second.count) + " files in channel";
                    else if (cit != p.channelFiles.end() && cit->second.haveIndex)
                        note = std::to_string(cit->second.files.size()) + " files in channel";
                    else
                        note = "waiting for channel index";
                } else {
                    note = "not in this channel";
                }
            } else {
                note = "select a channel";
            }
            if (p.webrtc) note += " • RTC";
            if (p.route == RouteKind::Direct && p.pingMs > 0)
                note += " • " + std::to_string(p.pingMs) + "ms";
            ImGui::TextDisabled("   %s", note.c_str());
            ImGui::PopID();
        }
    }

    ImGui::End();
}

void App::drawCenterPanel(NetState& st) {
    ImGui::Begin("Channel");
    if (showDm_ && !dmPeer_.empty()) {
        if (ImGui::Button("< Back to channel")) showDm_ = false;
        ImGui::SameLine();
        ImGui::TextDisabled("Direct message");
        ImGui::Separator();
        drawDirectChat(st, dmPeer_);
        ImGui::End();
        return;
    }
    ChannelState* channel = selectedChannel(st);
    if (!channel) {
        ImGui::TextDisabled("No channel selected.");
        if (ImGui::Button("Create a channel")) {
            showCreateChannel_ = true;
            channelName_[0] = channelTopic_[0] = 0;
            createPrivate_ = false;
        }
        ImGui::SameLine();
        if (ImGui::Button("Browse public channels")) {
            showBrowseChannels_ = true;
            net_.requestChannelDirectory();
        }
        ImGui::End();
        return;
    }
    channel->unread = 0;
    std::string id = channelIdHex(channel->manifest.id);
    ImGui::TextColored(hexColor("#f06e8d"), "%s%s", channel->manifest.isPrivate ? "* " : "# ",
                       channel->manifest.name.c_str());
    ImGui::SameLine();
    ImGui::TextDisabled("%s", channel->manifest.topic.empty() ? "(no topic)"
                                                              : channel->manifest.topic.c_str());
    ImGui::SameLine(ImGui::GetWindowWidth() - 210.0f);
    ImGui::TextDisabled("%zu members", channel->roster.members.size());
    if (channel->hostedActive) {
        ImGui::SameLine();
        ImGui::TextColored(hexColor("#55d68a"), "hosted (%d)", channel->hostedOnline);
    } else if (channel->hostedConnecting) {
        ImGui::SameLine();
        ImGui::TextColored(hexColor("#fbbf24"), "connecting hosted...");
    } else if (!channel->hostedError.empty()) {
        ImGui::SameLine();
        ImGui::TextColored(hexColor("#f87171"), "hosted unavailable");
    }
    if (channel->meshActive) {
        ImGui::SameLine();
        ImGui::TextColored(hexColor("#fbbf24"), "mesh gossip");
    } else if (channel->meshPaused) {
        ImGui::SameLine();
        ImGui::TextColored(hexColor("#fbbf24"), "paused");
        ImGui::SameLine();
        if (ImGui::SmallButton("Activate")) net_.activateChannel(id);
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Manage")) showChannelManager_ = true;

    if (!channel->joined) {
        ImGui::Separator();
        if (isBuiltinChannel(channel->manifest.id)) {
            ImGui::TextDisabled("Pinned public channel. Join to participate.");
            if (ImGui::Button("Join #RoseWire")) net_.joinPublicChannel(id);
        } else {
            ImGui::TextColored(hexColor("#fbbf24"),
                               "Private channel pending: waiting for an admin to approve your request.");
            if (ImGui::Button("Cancel request")) {
                net_.leaveChannel(id);
                showChannelManager_ = false;
            }
        }
        ImGui::End();
        return;
    }

    std::string channelId = channelIdHex(channel->manifest.id);
    size_t totalFiles = 0;
    for (auto& [pid, p] : st.peers) {
        if (!peerOnline(p) || !peerInChannel(*channel, pid)) continue;
        auto cit = p.channelFiles.find(channelId);
        if (cit == p.channelFiles.end()) continue;
        if (cit->second.haveSummary) totalFiles += cit->second.count;
        else if (cit->second.haveIndex) totalFiles += cit->second.files.size();
    }

    if (ImGui::BeginTabBar("CenterTabs")) {
        if (ImGui::BeginTabItem("Live Channel Chat")) {
            drawChat(st, *channel);
            ImGui::EndTabItem();
        }
        char searchLabel[128];
        std::snprintf(searchLabel, sizeof searchLabel, "Search Files in #%s (%zu)",
                      truncate(channel->manifest.name, 28).c_str(), totalFiles);
        if (ImGui::BeginTabItem(searchLabel)) {
            drawSearch(st, *channel);
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    ImGui::End();
}

void App::drawDirectChat(NetState& st, const std::string& peerId) {
    st.directUnread.erase(peerId);
    NetPeer* peer = nullptr;
    auto pit = st.peers.find(peerId);
    if (pit != st.peers.end()) peer = &pit->second;
    ImGui::TextColored(peer ? hexColor(peer->color) : ImVec4(0.9f, 0.8f, 0.9f, 1.0f),
                       "%s", peerLabel(st, peerId).c_str());
    ImGui::SameLine();
    if (peer && peerOnline(*peer))
        ImGui::TextColored(routeColor(peer->route), "[%s]", routeTag(peer->route));
    else
        ImGui::TextDisabled("[offline / queued]");
    ImGui::Separator();

    float footer = ImGui::GetFrameHeightWithSpacing() + 6.0f;
    ImGui::BeginChild("##dmscroll", ImVec2(0, -footer), false,
                      ImGuiWindowFlags_HorizontalScrollbar);
    auto mit = st.directMessages.find(peerId);
    if (mit == st.directMessages.end() || mit->second.empty()) {
        ImGui::TextDisabled("No direct messages yet.");
    } else {
        for (auto& m : mit->second) {
            std::string ts;
            {
                time_t t = time_t(m.ts / 1000);
                struct tm tmv;
#ifdef _WIN32
                localtime_s(&tmv, &t);
#else
                localtime_r(&t, &tmv);
#endif
                char buf[8];
                std::strftime(buf, sizeof buf, "%H:%M", &tmv);
                ts = buf;
            }
            ImGui::TextDisabled("[%s]", ts.c_str());
            ImGui::SameLine();
            ImGui::TextColored(m.outgoing ? hexColor("#55d68a") : hexColor("#7dd3fc"),
                               "%s", (m.outgoing ? "<you>" : ("<@" + m.senderName + ">").c_str()));
            ImGui::SameLine();
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextWrapped("%s", m.text.c_str());
            ImGui::PopTextWrapPos();
        }
        if (ImGui::GetScrollMaxY() <= 0.0f ||
            ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 12.0f)
            ImGui::SetScrollHereY(1.0f);
    }
    ImGui::EndChild();
    ImGui::Separator();
    if (dmRefocus_) {
        ImGui::SetKeyboardFocusHere();
        dmRefocus_ = false;
    }
    ImGui::SetNextItemWidth(-84.0f);
    bool submit = ImGui::InputTextWithHint("##dminput", "Direct message...", dmInput_,
                                           sizeof dmInput_,
                                           ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    submit = ImGui::Button("Send") || submit;
    if (submit && dmInput_[0] != 0) {
        net_.sendDirectMessage(peerId, dmInput_);
        dmInput_[0] = 0;
        dmRefocus_ = true;
    }
}

void App::drawChat(NetState& st, ChannelState& channel) {
    float footer = ImGui::GetFrameHeightWithSpacing() + 6.0f;
    ImGui::BeginChild("##chatscroll", ImVec2(0, -footer), false,
                      ImGuiWindowFlags_HorizontalScrollbar);

    float maxY = ImGui::GetScrollMaxY();
    bool stick = maxY <= 0.0f || ImGui::GetScrollY() >= maxY - 12.0f;

    for (auto& m : channel.messages) {
        std::string ts = timeOf(m.ts);
        if (m.system) {
            ImGui::TextDisabled("[%s] * %s", ts.c_str(), m.text.c_str());
            continue;
        }
        ImGui::TextDisabled("[%s]", ts.c_str());
        ImGui::SameLine();
        ImGui::TextColored(hexColor(m.color), "<@%s>", m.senderName.c_str());
        ImGui::SameLine();
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextWrapped("%s", m.text.c_str());
        ImGui::PopTextWrapPos();

        if (!m.fileName.empty()) {
            ImGui::Indent(64.0f);
            std::string chip = "[Get: " + m.fileName + "]";
            if (ImGui::SmallButton(chip.c_str())) {
                std::string owner = m.fileOwnerId.empty() ? m.senderId : m.fileOwnerId;
                auto pit = st.peers.find(owner);
                std::string cid = channelIdHex(channel.manifest.id);
                if (pit != st.peers.end()) {
                    auto cit = pit->second.channelFiles.find(cid);
                    if (cit != pit->second.channelFiles.end()) {
                        for (auto& f : cit->second.files) {
                            if (f.name == m.fileName && f.folder == m.fileFolder) {
                                net_.requestChannelFile(owner, cid, hexEncode(f.id.data(), 32));
                                break;
                            }
                        }
                    }
                } else {
                    appToast(st, "File owner is not currently known");
                }
            }
            ImGui::Unindent(64.0f);
        }
    }

    if (stick) ImGui::SetScrollHereY(1.0f);
    ImGui::EndChild();

    ImGui::Separator();
    if (refocusChat_) {
        ImGui::SetKeyboardFocusHere();
        refocusChat_ = false;
    }
    ImGui::SetNextItemWidth(-84.0f);
    const char* hint = channel.hostedActive
                           ? "Message hosted room (Enter to broadcast)..."
                           : "Message channel (Enter to broadcast P2P)...";
    bool submit = ImGui::InputTextWithHint("##chatinput", hint, chatBuf_, sizeof chatBuf_,
                                           ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    submit = ImGui::Button("Send") || submit;
    if (submit && chatBuf_[0] != '\0') {
        net_.sendChannelChat(channelIdHex(channel.manifest.id), chatBuf_);
        chatBuf_[0] = '\0';
        refocusChat_ = true;
    }
}

void App::drawSearch(NetState& st, ChannelState& channel) {

    if (channel.meshActive) {
        std::string cid = channelIdHex(channel.manifest.id);
        ImGui::SetNextItemWidth(-1.0f);
        std::string hint = "Search mesh files in #" + channel.manifest.name;
        if (ImGui::InputTextWithHint("##meshsearch", hint.c_str(), searchBuf_, sizeof searchBuf_)) {
            searchPending_ = true;
            searchChangedAt_ = nowMs();
        }
        if (meshSearchChannel_ != cid) {
            meshSearchChannel_ = cid;
            searchPending_ = true;
            searchChangedAt_ = 0;
        }
        if (searchPending_ && nowMs() - searchChangedAt_ >= 300) {
            net_.searchChannelFiles(cid, searchBuf_);
            searchPending_ = false;
        }
        ImGui::Spacing();
        ImGui::TextDisabled("%zu matching files in this mesh room.", channel.fileSearchResults.size());
        const ImGuiTableFlags flags = ImGuiTableFlags_BordersInnerH |
                                      ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg |
                                      ImGuiTableFlags_ScrollY |
                                      ImGuiTableFlags_SizingStretchProp;
        if (ImGui::BeginTable("##meshsearchtable", 4, flags,
                              ImVec2(0.0f, ImGui::GetContentRegionAvail().y))) {
            ImGui::TableSetupColumn("File Name", ImGuiTableColumnFlags_WidthStretch, 3.0f);
            ImGui::TableSetupColumn("Peer", ImGuiTableColumnFlags_WidthFixed, 150.0f);
            ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthFixed, 80.0f);
            ImGui::TableSetupColumn("Get", ImGuiTableColumnFlags_WidthFixed, 56.0f);
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableHeadersRow();
            int shown = 0;
            for (auto& hit : channel.fileSearchResults) {
                const auto& f = hit.file;
                auto pit = st.peers.find(hit.peerId);
                std::string peerName = pit != st.peers.end() ? pit->second.nickname
                                                              : shortId(hit.peerId, 4, 4);
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::PushID((hit.peerId + hexEncode(f.id.data(), 8)).c_str());
                ImGui::TextUnformatted(f.name.c_str());
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("/%s/%s", peerName.c_str(), f.relPath().c_str());
                ImGui::TableSetColumnIndex(1);
                ImGui::TextColored(hexColor(pit != st.peers.end() ? pit->second.color : "#ebe7f0"),
                                   "@%s", peerName.c_str());
                ImGui::TableSetColumnIndex(2);
                ImGui::TextDisabled("%s", humanBytes(f.size).c_str());
                ImGui::TableSetColumnIndex(3);
                if (ImGui::SmallButton("Get"))
                    net_.requestChannelFile(hit.peerId, cid, hexEncode(f.id.data(), 32));
                ImGui::PopID();
                ++shown;
            }
            if (shown == 0)
                ImGui::TextDisabled("No matching files from active mesh peers.");
            ImGui::EndTable();
        }
        return;
    }
    std::string cid = channelIdHex(channel.manifest.id);
    uint64_t now = nowMs();
    bool needIndexes = requestedFilesChannel_ != cid;
    for (auto& [pid, p] : st.peers) {
        if (!peerOnline(p) || !peerInChannel(channel, pid)) continue;
        auto cit = p.channelFiles.find(cid);
        if (cit != p.channelFiles.end() && cit->second.haveSummary &&
            cit->second.count > 0 && !cit->second.haveIndex) {
            needIndexes = true;
            break;
        }
    }
    if (needIndexes && (requestedFilesChannel_ != cid || now - requestedFilesAt_ > 5000)) {
        net_.requestChannelFiles(cid);
        requestedFilesChannel_ = cid;
        requestedFilesAt_ = now;
    }

    ImGui::SetNextItemWidth(-1.0f);
    std::string hint = "Filter files shared by peers in #" + channel.manifest.name;
    ImGui::InputTextWithHint("##roomsearch", hint.c_str(), searchBuf_, sizeof searchBuf_);
    ImGui::Spacing();

    struct Hit {
        std::string peerId;
        const FileEntry* file = nullptr;
    };
    std::vector<Hit> hits;
    size_t loadedPeers = 0;
    size_t expectedFiles = 0;
    std::string q = searchBuf_;
    for (auto& [pid, p] : st.peers) {
        if (!peerOnline(p) || !peerInChannel(channel, pid)) continue;
        auto cit = p.channelFiles.find(cid);
        if (cit == p.channelFiles.end()) continue;
        if (!cit->second.haveIndex) {
            if (cit->second.haveSummary) expectedFiles += cit->second.count;
            continue;
        }
        ++loadedPeers;
        for (auto& f : cit->second.files) {
            std::string hay = f.name + " " + f.folder;
            if (!containsCI(hay, q)) continue;
            hits.push_back({pid, &f});
        }
    }

    if (loadedPeers == 0) {
        ImGui::TextDisabled("Loading file lists from peers in this channel...");
        if (expectedFiles > 0)
            ImGui::TextDisabled("%zu files reported; waiting for indexes.", expectedFiles);
        return;
    }
    ImGui::TextDisabled("%zu matching files from %zu online peer(s) in this channel.", hits.size(),
                        loadedPeers);
    if (hits.empty()) {
        ImGui::TextDisabled(q.empty() ? "No files shared in this channel."
                                      : "No matching files in this channel.");
        return;
    }

    const ImGuiTableFlags flags = ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_BordersInnerV |
                                  ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY |
                                  ImGuiTableFlags_SizingStretchProp;
    if (ImGui::BeginTable("##searchtable", 4, flags,
                          ImVec2(0.0f, ImGui::GetContentRegionAvail().y))) {
        ImGui::TableSetupColumn("File Name", ImGuiTableColumnFlags_WidthStretch, 3.0f);
        ImGui::TableSetupColumn("Peer", ImGuiTableColumnFlags_WidthFixed, 180.0f);
        ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthFixed, 80.0f);
        ImGui::TableSetupColumn("Get", ImGuiTableColumnFlags_WidthFixed, 56.0f);
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();

        ImGuiListClipper clipper;
        clipper.Begin(int(hits.size()));
        while (clipper.Step()) {
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                const Hit& hit = hits[size_t(i)];
                const FileEntry& f = *hit.file;
                auto pit = st.peers.find(hit.peerId);
                std::string peerName =
                    pit != st.peers.end() ? pit->second.nickname : shortId(hit.peerId, 4, 4);
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::PushID((hit.peerId + hexEncode(f.id.data(), 8)).c_str());
                ImGui::TextUnformatted(f.name.c_str());
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("/%s/%s", peerName.c_str(), f.relPath().c_str());
                ImGui::TableSetColumnIndex(1);
                ImGui::TextColored(hexColor(pit != st.peers.end() ? pit->second.color : "#ebe7f0"),
                                   "@%s", peerName.c_str());
                ImGui::TableSetColumnIndex(2);
                ImGui::TextDisabled("%s", humanBytes(f.size).c_str());
                ImGui::TableSetColumnIndex(3);
                if (ImGui::SmallButton("Get"))
                    net_.requestChannelFile(hit.peerId, cid, hexEncode(f.id.data(), 32));
                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    }
}

void App::drawPeerBrowser(NetState& st) {
    ImGui::Begin("Peer Browser");
    auto it = st.peers.find(selectedPeer_);
    if (it == st.peers.end()) {
        for (auto& [id, p] : st.peers) {
            if (p.route != RouteKind::Offline || p.online) {
                selectedPeer_ = id;
                break;
            }
        }
        if (!selectedPeer_.empty()) it = st.peers.find(selectedPeer_);
    }
    if (it == st.peers.end()) {
        ImGui::TextDisabled("No peer selected yet.");
        ImGui::End();
        return;
    }
    NetPeer& peer = it->second;

    ChannelState* selected = selectedChannel(st);
    if (!selected || !selected->joined) {
        ImGui::TextDisabled("Select a joined channel to browse its peers.");
        ImGui::End();
        return;
    }
    if (!peerInChannel(*selected, peer.id)) {
        ImGui::TextColored(hexColor(peer.color), "@%s", peer.nickname.c_str());
        ImGui::TextDisabled("This peer is not in #%s.", selected->manifest.name.c_str());
        ImGui::End();
        return;
    }

    std::string chId = channelIdHex(selected->manifest.id);
    auto cfIt = peer.channelFiles.find(chId);
    const std::vector<FileEntry>* channelEntries = nullptr;
    if (cfIt != peer.channelFiles.end() && cfIt->second.haveIndex)
        channelEntries = &cfIt->second.files;

    uint64_t total = 0;
    if (channelEntries) for (auto& f : *channelEntries) total += f.size;
    ImGui::TextColored(hexColor(peer.color), "@%s", peer.nickname.c_str());
    ImGui::SameLine();
    if (ImGui::SmallButton("Message")) {
        dmPeer_ = peer.id;
        selectedPeer_ = peer.id;
        showDm_ = true;
        st.directUnread.erase(peer.id);
    }
    ImGui::SameLine();
    ImGui::TextColored(routeColor(peer.route), "[%s%s] %s", routeLabel(peer.route),
                       peer.webrtc ? " · RTC" : "",
                       peer.pingMs > 0 ? ("• " + std::to_string(peer.pingMs) + "ms").c_str()
                                        : "");
    ImGui::TextDisabled("%zu files • %s • shared in #%s",
                        channelEntries ? channelEntries->size() : 0,
                        humanBytes(total).c_str(), selected->manifest.name.c_str());
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputTextWithHint("##peerfilter", "Filter peer folder...", peerFilter_,
                             sizeof peerFilter_);
    ImGui::Separator();

    ImGui::BeginChild("##peertree", ImVec2(0, -1), false);
    if (!channelEntries) {
        uint32_t expected = 0;
        if (cfIt != peer.channelFiles.end()) expected = cfIt->second.haveSummary ? cfIt->second.count : 0;
        if (expected > 0) {
            uint64_t now = nowMs();
            if (requestedFilesChannel_ != chId || now - requestedFilesAt_ > 15000) {
                net_.requestChannelFiles(chId);
                requestedFilesChannel_ = chId;
                requestedFilesAt_ = now;
            }
            ImGui::TextDisabled("Requesting @%s's %u files for #%s...", peer.nickname.c_str(),
                                expected, selected->manifest.name.c_str());
        } else {
            ImGui::TextDisabled("@%s is not sharing files in #%s.", peer.nickname.c_str(),
                                selected->manifest.name.c_str());
        }
        ImGui::EndChild();
        ImGui::End();
        return;
    }

    std::map<std::string, std::vector<const FileEntry*>> folders;
    for (auto& f : *channelEntries) {
        std::string hay = f.name + " " + f.folder;
        if (!containsCI(hay, peerFilter_)) continue;
        folders[f.folder.empty() ? "(root)" : f.folder].push_back(&f);
    }
    if (folders.empty()) ImGui::TextDisabled("No files match filter.");

    for (auto& [folder, entries] : folders) {
        ImGui::PushID(folder.c_str());
        ImGuiTreeNodeFlags tflags = ImGuiTreeNodeFlags_DefaultOpen |
                                    ImGuiTreeNodeFlags_SpanAvailWidth |
                                    ImGuiTreeNodeFlags_Framed;
        bool open = ImGui::TreeNodeEx("##folder", tflags, "%s (%zu)", folder.c_str(),
                                      entries.size());
        if (open) {
            const ImGuiTableFlags tableFlags = ImGuiTableFlags_RowBg |
                                               ImGuiTableFlags_BordersInnerH |
                                               ImGuiTableFlags_SizingStretchProp;
            if (ImGui::BeginTable("##peerfiles", 3, tableFlags)) {
                ImGui::TableSetupColumn("File", ImGuiTableColumnFlags_WidthStretch, 3.0f);
                ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthFixed, 80.0f);
                ImGui::TableSetupColumn("Get", ImGuiTableColumnFlags_WidthFixed, 52.0f);
                for (const FileEntry* f : entries) {
                    ImGui::PushID(static_cast<const void*>(f->id.data()));
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    std::string label = truncate(f->name, 46);
                    ImGui::TextUnformatted(label.c_str());
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", f->name.c_str());
                    ImGui::TableSetColumnIndex(1);
                    ImGui::TextDisabled("(%s)", humanBytes(f->size).c_str());
                    ImGui::TableSetColumnIndex(2);
                    if (ImGui::SmallButton("Get"))
                        net_.requestChannelFile(peer.id, chId, hexEncode(f->id.data(), 32));
                    ImGui::PopID();
                }
                ImGui::EndTable();
            }
            ImGui::TreePop();
        }
        ImGui::PopID();
    }

    ImGui::EndChild();
    ImGui::End();
}

void App::drawTransfers(NetState& st) {
    ImGui::Begin("Transfers");
    ImGui::TextDisabled("BLAKE2b chunk verification active");
    int active = 0;
    int activeUp = 0;
    int activeDown = 0;
    for (auto& t : st.transfers) {
        if (!t.active) continue;
        ++active;
        if (t.outgoing) ++activeUp;
        else ++activeDown;
    }
    ImGui::SameLine();
    ImGui::TextDisabled("| %d active (%d up, %d down)", active, activeUp, activeDown);
    ImGui::SameLine(ImGui::GetWindowWidth() - 110.0f);
    if (ImGui::SmallButton("Clear Done")) net_.clearCompletedTransfers();

    const ImGuiTableFlags flags = ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_BordersInnerV |
                                  ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp;
    if (ImGui::BeginTable("##transfers", 5, flags)) {
        ImGui::TableSetupColumn("File", ImGuiTableColumnFlags_WidthStretch, 2.4f);
        ImGui::TableSetupColumn("Peer", ImGuiTableColumnFlags_WidthFixed, 180.0f);
        ImGui::TableSetupColumn("Route", ImGuiTableColumnFlags_WidthFixed, 130.0f);
        ImGui::TableSetupColumn("Speed", ImGuiTableColumnFlags_WidthFixed, 110.0f);
        ImGui::TableSetupColumn("Progress", ImGuiTableColumnFlags_WidthFixed, 220.0f);
        ImGui::TableHeadersRow();

        if (st.transfers.empty()) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextDisabled("No transfers. Click [Get] on any peer file.");
        }
        for (auto& t : st.transfers) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::PushID(int(t.id & 0x7fffffff));
            ImGui::TextUnformatted(truncate(t.fileName, 48).c_str());
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("%s\n%s", t.fileName.c_str(), t.path.c_str());
            ImGui::TableSetColumnIndex(1);
            {
                ImVec4 dirColor = t.outgoing ? hexColor("#fbbf24") : hexColor("#4ade80");
                ImGui::TextColored(dirColor, t.outgoing ? "↑ To @%s" : "↓ From @%s",
                                   t.peerName.c_str());
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip(t.outgoing ? "Uploading to @%s" : "Downloading from @%s",
                                      t.peerName.c_str());
            }
            ImGui::TableSetColumnIndex(2);
            ImGui::TextDisabled("%s", t.route.c_str());
            ImGui::TableSetColumnIndex(3);
            ImVec4 sc = t.failed ? hexColor("#f87171")
                                 : (t.completed ? hexColor("#4ade80") : hexColor("#ddd6e6"));
            ImGui::TextColored(sc, "%s", notifyText(t).c_str());
            ImGui::TableSetColumnIndex(4);
            float frac = t.size > 0 ? float(double(t.received) / double(t.size)) : 0.0f;
            if (frac > 1.0f) frac = 1.0f;
            char overlay[96];
            int pct = int(frac * 100.0f + 0.5f);
            if (t.failed)
                std::snprintf(overlay, sizeof overlay, "FAILED %d%%", pct);
            else if (t.completed)
                std::snprintf(overlay, sizeof overlay, "100%%  %s", humanBytes(t.size).c_str());
            else
                std::snprintf(overlay, sizeof overlay, "%d%%  %s / %s", pct,
                              humanBytes(t.received).c_str(), humanBytes(t.size).c_str());
            ImVec4 pc = t.failed ? hexColor("#bf4360")
                                 : (t.completed ? hexColor("#2f8f5b") : hexColor("#e05a7a"));
            ImGui::PushStyleColor(ImGuiCol_PlotHistogram, pc);
            ImGui::ProgressBar(frac, ImVec2(-1.0f, 0.0f), overlay);
            ImGui::PopStyleColor();
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    ImGui::End();
}

void App::drawDeleteAccountDialog() {
    if (!showDeleteAccount_) return;
    ImGui::SetNextWindowSize(ImVec2(520, 0), ImGuiCond_Appearing);
    ImGui::Begin("Delete account", &showDeleteAccount_,
                 ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::TextWrapped("Deleting your account revokes all sessions and devices, removes recovery codes and room memberships, and retires this handle permanently. Your handle cannot be reused.");
    ImGui::Spacing();
    ImGui::TextWrapped("Messages or files already held by other peers cannot be removed. Limited audit records may remain for 90 days and backups for 14 days.");
    ImGui::Spacing();
    ImGui::Text("Type @%s to confirm:", accountLabel_.c_str());
    ImGui::SetNextItemWidth(-1);
    ImGui::InputText("##deleteconfirm", deleteAccountConfirm_, sizeof deleteAccountConfirm_);
    if (!deleteAccountError_.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.38f, 0.45f, 1.0f));
        ImGui::TextWrapped("%s", deleteAccountError_.c_str());
        ImGui::PopStyleColor();
    }
    std::string expected = "@" + accountLabel_;
    bool canDelete = !accountLabel_.empty() && expected == deleteAccountConfirm_;
    if (!canDelete) ImGui::BeginDisabled();
    if (ImGui::Button("Delete account permanently", ImVec2(-1, 0))) {
        std::string err;
        if (account_ && account_->deleteAccount(err)) {
            showDeleteAccount_ = false;
            glfwSetWindowShouldClose(window_, GLFW_TRUE);
        } else {
            deleteAccountError_ = err.empty() ? "account deletion failed" : err;
        }
    }
    if (!canDelete) ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Cancel")) showDeleteAccount_ = false;
    ImGui::End();
}

void App::drawCreateChannelDialog(NetState& st) {
    if (!showCreateChannel_) return;
    ImGui::SetNextWindowSize(ImVec2(460.0f, 300.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(420.0f, 240.0f),
                                        ImVec2(FLT_MAX, FLT_MAX));
    ImGui::Begin("Create Channel", &showCreateChannel_,
                 ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoSavedSettings);
    ImGui::TextDisabled("Channels are end-to-end encrypted by default.");
    ImGui::Spacing();
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputTextWithHint("##cname", "channel name (without #)", channelName_,
                             sizeof channelName_);
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputTextWithHint("##ctopic", "topic (optional)", channelTopic_,
                             sizeof channelTopic_);
    ImGui::Spacing();
    if (ImGui::RadioButton("Public (discoverable)", !createPrivate_)) createPrivate_ = false;
    ImGui::SameLine();
    if (ImGui::RadioButton("Private (invite only)", createPrivate_)) createPrivate_ = true;
    ImGui::Spacing();
    if (createPrivate_)
        ImGui::TextDisabled("Private channels are never published. Invite members after creation.");
    else
        ImGui::TextDisabled("Public names must be unique in the bootstrap directory.");
    ImGui::Spacing();
    bool reserved = !createPrivate_ &&
                    normalizeChannelName(channelName_) ==
                        normalizeChannelName(builtinChannelName());
    bool valid = validChannelName(channelName_) && !reserved;
    ImGui::BeginDisabled(!valid);
    if (ImGui::Button("Create")) {
        net_.createChannel(channelName_, channelTopic_, createPrivate_);
        showCreateChannel_ = false;
        channelName_[0] = channelTopic_[0] = 0;
        createPrivate_ = false;
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Cancel")) showCreateChannel_ = false;
    if (reserved) {
        ImGui::SameLine();
        ImGui::TextColored(hexColor("#f87171"), "reserved for the built-in channel");
    } else if (!valid && channelName_[0] != '\0') {
        ImGui::SameLine();
        ImGui::TextColored(hexColor("#f87171"), "invalid name");
    }
    ImGui::End();
    (void)st;
}

void App::drawBrowseChannelsDialog(NetState& st) {
    if (!showBrowseChannels_) return;
    ImGui::SetNextWindowSize(ImVec2(620.0f, 440.0f), ImGuiCond_FirstUseEver);
    ImGui::Begin("Public Channels", &showBrowseChannels_,
                 ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoSavedSettings);
    if (ImGui::IsWindowAppearing()) net_.requestChannelDirectory();
    if (ImGui::Button("Refresh")) net_.requestChannelDirectory();
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputTextWithHint("##dirfilter", "Filter public channels...", directoryFilter_,
                             sizeof directoryFilter_);
    ImGui::Separator();

    std::set<std::string> joined;
    for (auto& ch : st.channels)
        if (ch.joined) joined.insert(channelIdHex(ch.manifest.id));

    int shown = 0;
    for (auto& m : st.directory) {
        std::string id = channelIdHex(m.id);
        std::string hay = m.name + " " + m.topic;
        if (!containsCI(hay, directoryFilter_)) continue;
        ++shown;
        ImGui::PushID(id.c_str());
        ImGui::TextColored(hexColor("#f06e8d"), "#%s", m.name.c_str());
        ImGui::SameLine();
        bool isJoined = joined.count(id) > 0;
        if (isJoined) {
            ImGui::TextDisabled("joined");
        } else if (ImGui::SmallButton("Join")) {
            net_.joinPublicChannel(id);
        }
        ImGui::SameLine(ImGui::GetWindowWidth() - 200.0f);
        ImGui::TextDisabled("creator @%s", shortId(channelIdHex(m.creator), 4, 4).c_str());
        ImGui::TextDisabled("   %s", m.topic.empty() ? "(no topic)" : m.topic.c_str());
        ImGui::TextDisabled("   id %s", shortId(id, 6, 6).c_str());
        ImGui::Separator();
        ImGui::PopID();
    }
    if (shown == 0) {
        ImGui::TextDisabled("No public channels match. Try Refresh or create one.");
    }
    ImGui::End();
}

void App::drawChannelManagerDialog(NetState& st) {
    if (!showChannelManager_) return;
    ChannelState* ch = selectedChannel(st);
    if (!ch) {
        showChannelManager_ = false;
        return;
    }
    std::string id = channelIdHex(ch->manifest.id);
    std::string title = "Channel: " + channelPrefix(*ch) + ch->manifest.name;
    ImGui::SetNextWindowSize(ImVec2(560.0f, 520.0f), ImGuiCond_FirstUseEver);
    ImGui::Begin(title.c_str(), &showChannelManager_,
                 ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoSavedSettings);
    bool admin = amIAdmin(*ch, st);
    ImGui::TextDisabled("id: %s", id.c_str());
    ImGui::SameLine();
    if (ImGui::SmallButton("Copy id")) ImGui::SetClipboardText(id.c_str());
    ImGui::Text("Visibility: %s", ch->manifest.isPrivate ? "private (invite only)" : "public");
    ImGui::Text("Topic: %s", ch->manifest.topic.empty() ? "(none)" : ch->manifest.topic.c_str());
    if (!ch->joined)
        ImGui::TextColored(hexColor("#fbbf24"), "Pending admin approval");

    ImGui::Separator();
    ImGui::Text("Files shared in this channel");
    if (sharePathChannel_ != id) {
        sharePathChannel_ = id;
        std::string cur;
        auto sit = st.channelShareRoots.find(id);
        if (sit != st.channelShareRoots.end()) cur = sit->second;
        std::snprintf(sharePath_, sizeof sharePath_, "%s", cur.c_str());
    }
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputTextWithHint("##channelshare", "folder path shared with this channel only",
                             sharePath_, sizeof sharePath_);
    if (ImGui::Button("Browse...")) {
        showShareBrowser_ = true;
        shareBrowserChannel_ = id;
        shareBrowserError_.clear();
        const char* home = getenv("HOME");
        const char* initial = sharePath_[0] ? sharePath_ : (home ? home : "/");
        std::snprintf(shareBrowserPath_, sizeof shareBrowserPath_, "%s", initial);
    }
    ImGui::SameLine();
    if (ImGui::Button("Set share")) net_.setChannelShare(id, sharePath_);
    ImGui::SameLine();
    ImGui::BeginDisabled(st.channelShareRoots.find(id) == st.channelShareRoots.end());
    if (ImGui::Button("Rescan")) net_.rescanChannelShare(id);
    ImGui::SameLine();
    if (ImGui::Button("Clear")) {
        sharePath_[0] = 0;
        net_.setChannelShare(id, "");
    }
    ImGui::EndDisabled();
    ImGui::TextDisabled("Only members of this channel can search these files.");

    if (account_ && accountBound() && !ch->manifest.isPrivate) {
        ImGui::Separator();
        ImGui::Text("Hosted room moderation");
        if (roomMembersChannel_ != id) {
            roomMembersChannel_ = id;
            roomMembersLoaded_ = false;
            roomMembers_.clear();
            myRoomRole_.clear();
            roomModError_.clear();
        }
        if (!roomMembersLoaded_) {
            std::string err;
            if (account_->listRoomMembers(id, roomMembers_, myRoomRole_, err)) {
                roomMembersLoaded_ = true;
                roomModError_.clear();
            } else {
                roomModError_ = err;
            }
        }
        if (!roomModError_.empty()) {
            ImGui::TextColored(hexColor("#f87171"), "%s", roomModError_.c_str());
            ImGui::SameLine();
            if (ImGui::SmallButton("Retry")) {
                roomMembersLoaded_ = false;
                roomModError_.clear();
            }
        } else if (roomMembersLoaded_) {
            bool canMod = account_->isAdmin() || myRoomRole_ == "owner" ||
                         myRoomRole_ == "moderator";
            ImGui::TextDisabled("Your room role: %s", myRoomRole_.empty() ? "member" : myRoomRole_.c_str());
            if (ImGui::Button("Refresh members")) roomMembersLoaded_ = false;
            ImGui::SameLine();
            ImGui::TextDisabled("%zu durable members", roomMembers_.size());
            if (ImGui::BeginTable("##roommembers", 4,
                                  ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH |
                                      ImGuiTableFlags_SizingStretchProp)) {
                ImGui::TableSetupColumn("Member", ImGuiTableColumnFlags_WidthStretch, 2.0f);
                ImGui::TableSetupColumn("Role", ImGuiTableColumnFlags_WidthFixed, 80.0f);
                ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthFixed, 70.0f);
                ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 150.0f);
                ImGui::TableHeadersRow();
                for (auto& member : roomMembers_) {
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::TextUnformatted(("@" + member.handle).c_str());
                    ImGui::TableSetColumnIndex(1);
                    ImGui::TextDisabled("%s", member.role.c_str());
                    ImGui::TableSetColumnIndex(2);
                    ImGui::TextDisabled("%s", member.status.c_str());
                    ImGui::TableSetColumnIndex(3);
                    if (!canMod || member.accountId == account_->info().accountId ||
                        (member.role == "owner" && !account_->isAdmin()))
                        continue;
                    if (member.status == "banned") {
                        if (ImGui::SmallButton(("Unban##" + member.accountId).c_str())) {
                            std::string err;
                            if (account_->unbanRoomMember(id, member.accountId, err)) roomMembersLoaded_ = false;
                            else roomModError_ = err;
                        }
                    } else {
                        if (ImGui::SmallButton(("Ban##" + member.accountId).c_str())) {
                            std::string err;
                            if (account_->banRoomMember(id, member.accountId, "room moderator action", err))
                                roomMembersLoaded_ = false;
                            else roomModError_ = err;
                        }
                        ImGui::SameLine();
                        if (member.role == "moderator") {
                            if (ImGui::SmallButton(("Demote##" + member.accountId).c_str())) {
                                std::string err;
                                if (account_->setRoomMemberRole(id, member.accountId, "member", err))
                                    roomMembersLoaded_ = false;
                                else roomModError_ = err;
                            }
                        } else if (ImGui::SmallButton(("Make mod##" + member.accountId).c_str())) {
                            std::string err;
                            if (account_->setRoomMemberRole(id, member.accountId, "moderator", err))
                                roomMembersLoaded_ = false;
                            else roomModError_ = err;
                        }
                    }
                }
                ImGui::EndTable();
            }
        }
    }

    ImGui::Separator();
    ImGui::Text("Members (%zu)", ch->roster.members.size());
    ImGui::BeginChild("##members", ImVec2(0, 180), true);
    for (auto& key : ch->roster.members) {
        std::string pid = channelIdHex(key);
        bool self = pid == st.localId;
        bool isAdmin = isChannelAdmin(ch->manifest, key);
        auto pit = st.peers.find(pid);
        bool online = pit != st.peers.end() && (pit->second.online || pit->second.route != RouteKind::Offline);
        ImGui::PushID(pid.c_str());
        ImGui::TextColored(hexColor(pit != st.peers.end() ? pit->second.color : "#ebe7f0"), "%s%s",
                           peerLabel(st, pid).c_str(), self ? " (you)" : "");
        if (isAdmin) {
            ImGui::SameLine();
            ImGui::TextColored(hexColor("#f06e8d"), "admin");
        }
        ImGui::SameLine();
        ImGui::TextDisabled(online ? "online" : "offline");
        if (admin && ch->manifest.isPrivate && !self) {
            ImGui::SameLine(ImGui::GetWindowWidth() - 78.0f);
            if (ImGui::SmallButton("Remove")) net_.removeChannelMember(id, pid);
        }
        ImGui::PopID();
    }
    ImGui::EndChild();

    if (admin && ch->manifest.isPrivate) {
        ImGui::Separator();
        ImGui::TextDisabled("Channel key epoch %llu%s", (unsigned long long)ch->meshEpoch,
                            ch->meshKeyValid ? "" : " (missing)");
        if (ImGui::SmallButton("Rotate channel key")) net_.rotateChannelKey(id);
        ImGui::SameLine();
        ImGui::TextDisabled("Rotate after removals or key loss; old history stays unreadable.");
        ImGui::Separator();
        ImGui::TextDisabled("Invite an online peer");
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputTextWithHint("##invitefilter", "filter peers...", invitePeerFilter_,
                                 sizeof invitePeerFilter_);
        std::set<std::string> members;
        for (auto& key : ch->roster.members) members.insert(channelIdHex(key));
        int invitedShown = 0;
        for (auto& [pid, p] : st.peers) {
            if (pid == st.localId || members.count(pid)) continue;
            if (!(p.online || p.route != RouteKind::Offline)) continue;
            if (!containsCI(p.nickname, invitePeerFilter_)) continue;
            ++invitedShown;
            ImGui::PushID(pid.c_str());
            ImGui::TextColored(hexColor(p.color), "@%s", p.nickname.c_str());
            ImGui::SameLine();
            if (ImGui::SmallButton("Invite")) net_.inviteToChannel(id, pid);
            ImGui::PopID();
        }
        if (invitedShown == 0) ImGui::TextDisabled("No eligible online peers right now.");

        ImGui::Separator();
        if (ImGui::Button("Generate Invite Code")) net_.generateInviteCode(id);
        if (st.lastInviteChannel == id && !st.lastInviteCode.empty()) {
            if (ImGui::Button("Copy Invite Code")) ImGui::SetClipboardText(st.lastInviteCode.c_str());
            std::vector<char> code(st.lastInviteCode.begin(), st.lastInviteCode.end());
            code.push_back('\0');
            ImGui::InputTextMultiline("##invitecode", code.data(), code.size(),
                                      ImVec2(-1.0f, 70.0f), ImGuiInputTextFlags_ReadOnly);
        }
    }

    ImGui::Separator();
    ImGui::TextDisabled("Import a private invite code");
    ImGui::SetNextItemWidth(-90.0f);
    ImGui::InputTextWithHint("##importcode", "RWINV1:...", inviteCodeInput_,
                             sizeof inviteCodeInput_);
    ImGui::SameLine();
    if (ImGui::Button("Import")) {
        net_.importInviteCode(inviteCodeInput_);
        inviteCodeInput_[0] = '\0';
    }

    if (admin) {
        bool any = false;
        for (auto& req : st.joinRequests) {
            if (req.channelId != id) continue;
            any = true;
            ImGui::Separator();
            ImGui::Text("%s requests to join", peerLabel(st, req.requesterId).c_str());
            ImGui::SameLine();
            if (ImGui::SmallButton("Approve")) net_.approveJoin(id, req.requesterId);
            ImGui::SameLine();
            if (ImGui::SmallButton("Reject")) net_.rejectJoin(id, req.requesterId);
        }
        (void)any;
    }

    ImGui::Separator();
    if (isBuiltinChannel(ch->manifest.id)) {
        ImGui::TextDisabled("Built-in public channel — pinned, not auto-joined.");
        if (!ch->joined) {
            if (ImGui::Button("Join #RoseWire")) net_.joinPublicChannel(id);
        } else {
            if (ImGui::Button("Leave #RoseWire")) {
                net_.leaveChannel(id);
                showChannelManager_ = false;
            }
        }
    } else {
        if (ImGui::Button("Leave Channel")) {
            net_.leaveChannel(id);
            showChannelManager_ = false;
        }
        if (ch->manifest.isPrivate && admin) {
            ImGui::SameLine();
            ImGui::TextDisabled("Removing members rotates the roster version.");
        }
    }
    ImGui::End();
}

void App::drawShareBrowserDialog(NetState& st) {
    if (!showShareBrowser_) return;
    ImGui::SetNextWindowSize(ImVec2(680.0f, 520.0f), ImGuiCond_FirstUseEver);
    ImGui::Begin("Select Channel Share Folder", &showShareBrowser_,
                 ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoSavedSettings);

    ImGui::SetNextItemWidth(-150.0f);
    ImGui::InputText("##sharebrowserpath", shareBrowserPath_, sizeof shareBrowserPath_);
    ImGui::SameLine();
    if (ImGui::Button("Go")) {
        std::error_code ec;
        std::filesystem::path p(shareBrowserPath_);
        if (!std::filesystem::is_directory(p, ec)) shareBrowserError_ = "Not a directory";
        else shareBrowserError_.clear();
    }
    ImGui::SameLine();
    if (ImGui::Button("Home")) {
        const char* home = getenv("HOME");
        std::snprintf(shareBrowserPath_, sizeof shareBrowserPath_, "%s", home ? home : "/");
        shareBrowserError_.clear();
    }
    ImGui::SameLine();
    if (ImGui::Button("Up")) {
        std::filesystem::path p(shareBrowserPath_);
        auto parent = p.parent_path();
        if (!parent.empty()) {
            std::snprintf(shareBrowserPath_, sizeof shareBrowserPath_, "%s", parent.string().c_str());
            shareBrowserError_.clear();
        }
    }

    std::filesystem::path current(shareBrowserPath_);
    std::error_code ec;
    if (!std::filesystem::is_directory(current, ec)) {
        ImGui::TextColored(hexColor("#f87171"), "Not a directory: %s", shareBrowserPath_);
    } else {
        ImGui::TextDisabled("%s", current.string().c_str());
        std::vector<std::string> dirs;
        std::filesystem::directory_iterator it(current,
            std::filesystem::directory_options::skip_permission_denied, ec);
        std::filesystem::directory_iterator end;
        for (; !ec && it != end; it.increment(ec)) {
            std::error_code fec;
            if (!it->is_directory(fec) || fec) continue;
            std::string name = it->path().filename().string();
            if (name.empty() || name[0] == '.') continue;
            dirs.push_back(name);
        }
        std::sort(dirs.begin(), dirs.end());
        ImGui::BeginChild("##sharesubdirs", ImVec2(0, -44), true);
        for (auto& name : dirs) {
            std::string label = name + "/";
            if (ImGui::Selectable(label.c_str())) {
                std::filesystem::path next = current / name;
                std::snprintf(shareBrowserPath_, sizeof shareBrowserPath_, "%s",
                              next.string().c_str());
                shareBrowserError_.clear();
            }
        }
        if (dirs.empty()) ImGui::TextDisabled("No subfolders here.");
        ImGui::EndChild();
    }

    if (!shareBrowserError_.empty())
        ImGui::TextColored(hexColor("#f87171"), "%s", shareBrowserError_.c_str());
    if (ImGui::Button("Use This Folder")) {
        std::filesystem::path p(shareBrowserPath_);
        std::error_code uec;
        if (std::filesystem::is_directory(p, uec)) {
            std::string chosen = p.lexically_normal().string();
            std::snprintf(sharePath_, sizeof sharePath_, "%s", chosen.c_str());
            net_.setChannelShare(shareBrowserChannel_, chosen);
            appToast(st, "Channel share set to " + chosen);
            showShareBrowser_ = false;
        } else {
            shareBrowserError_ = "Select an existing directory first";
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel")) showShareBrowser_ = false;
    ImGui::End();
}

void App::drawImportInviteDialog(NetState& /*st*/) {
    if (!showImportInvite_) return;
    ImGui::SetNextWindowSize(ImVec2(560.0f, 320.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(480.0f, 260.0f),
                                        ImVec2(FLT_MAX, FLT_MAX));
    ImGui::Begin("Import Private Invite", &showImportInvite_,
                 ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoSavedSettings);
    ImGui::TextDisabled("Paste an invite code from a private channel admin.");
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputTextMultiline("##importinvite", inviteCodeInput_, sizeof inviteCodeInput_,
                              ImVec2(-1.0f, 90.0f));
    if (ImGui::Button("Import")) {
        net_.importInviteCode(inviteCodeInput_);
        inviteCodeInput_[0] = '\0';
        showImportInvite_ = false;
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel")) showImportInvite_ = false;
    ImGui::End();
}

void App::drawMetrics(NetState& st) {
    ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x - 340.0f, vp->WorkPos.y + 30.0f),
                            ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(340.0f, 0.0f), ImGuiCond_FirstUseEver);
    ImGui::Begin("Dear ImGui Metrics", &showMetrics_,
                 ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_AlwaysAutoResize);
    ImGuiIO& io = ImGui::GetIO();
    ImDrawData* dd = ImGui::GetDrawData();
    ImGui::Text("Dear ImGui %s [docking]", ImGui::GetVersion());
    ImGui::TextDisabled("Backend: GLFW + OpenGL3");
    float fps = io.Framerate;
    ImGui::Text("Application average %.2f ms/frame (%.1f FPS)",
                fps > 0.0f ? 1000.0f / fps : 0.0f, fps);
    if (dd)
        ImGui::Text("Vertices: %d | Indices: %d | Draw calls: %d", dd->TotalVtxCount,
                    dd->TotalIdxCount, dd->CmdListsCount);
    ImGui::Separator();
    ImGui::TextDisabled("Transport: TCP + WebRTC/ICE + libsodium");
    ImGui::Text("Routes: %d direct, %d peer relay, %d bootstrap relay", st.directCount,
                st.peerRelayCount, st.bootstrapRelayCount);
    int rtcCount = 0;
    for (auto& [id, p] : st.peers) if (p.webrtc) ++rtcCount;
    ImGui::Text("WebRTC direct links: %d", rtcCount);
    int activeTransfers = 0;
    for (auto& t : st.transfers) if (t.active) ++activeTransfers;
    ImGui::Text("Active transfers: %d", activeTransfers);
    ImGui::Text("Peers known: %zu", st.peers.size());
    ImGui::Text("Channels: %zu | Directory: %zu | Join requests: %zu", st.channels.size(),
                st.directory.size(), st.joinRequests.size());
    ImGui::TextDisabled("ed25519:%s", shortId(st.localId, 6, 6).c_str());
    ImGui::End();
}

void App::collectToasts(NetState& st) {
    uint64_t now = nowMs();
    while (!st.toasts.empty()) {
        Toast t;
        t.text = st.toasts.front();
        t.expires = now + 3400;
        st.toasts.pop_front();
        toasts_.push_back(std::move(t));
        if (toasts_.size() > 6) toasts_.pop_front();
    }
    while (!toasts_.empty() && toasts_.front().expires < now) toasts_.pop_front();
}

void App::drawAdmin() {
    if (showAdmin_ && adminUi_) adminUi_->draw(&showAdmin_);
}

void App::drawToasts() {
    if (toasts_.empty()) return;
    ImGuiViewport* vp = ImGui::GetMainViewport();
    for (size_t i = 0; i < toasts_.size(); ++i) {
        ImGui::SetNextWindowPos(
            ImVec2(vp->WorkPos.x + 12.0f, vp->WorkPos.y + vp->WorkSize.y - 46.0f - 30.0f * i));
        ImGui::SetNextWindowBgAlpha(0.94f);
        ImGui::PushStyleColor(ImGuiCol_Border, hexColor("#e05a7a"));
        ImGui::Begin(("##toast" + std::to_string(i)).c_str(), nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs |
                         ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
                         ImGuiWindowFlags_NoDocking);
        ImGui::TextColored(hexColor("#f06e8d"), "RoseWire");
        ImGui::SameLine();
        ImGui::TextUnformatted(toasts_[i].text.c_str());
        ImGui::End();
        ImGui::PopStyleColor();
    }
}

} // namespace rw
