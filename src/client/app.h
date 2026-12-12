#pragma once
#include "client/account.h"
#include "client/network.h"

#include <imgui.h>

#include <deque>
#include <map>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

struct GLFWwindow;

namespace rw {

class AccountClient;
class AdminUi;

class App {
public:
    App(NetworkClient& net, GLFWwindow* window, AccountClient* account = nullptr);
    ~App();

    void draw();

    void setResetLayout(bool v) { resetLayout_ = v; }
    void setNeedsInitialLayout(bool v) { needsInitialLayout_ = v; }
    void setAccountLabel(const std::string& label) { accountLabel_ = label; }

private:
    void drawMenuBar(NetState& st);
    void drawNickBar(NetState& st);
    void buildLayout(ImGuiID dockId);
    void drawLeftPanel(NetState& st);
    void drawCenterPanel(NetState& st);
    void drawChat(NetState& st, ChannelState& channel);
    void drawChatAttachment(NetState& st, ChannelState& channel, const ChatMessage& msg);
    void drawMessageLinks(const std::string& text);
    void drawAttachPopup(NetState& st, ChannelState& channel);
    void drawAttachFileBrowser(NetState& st);
    bool attachLocalFile(NetState& st, ChannelState& channel, const std::string& path);
    void clearPendingAttachment();
    const FileEntry* findChatAttachment(NetState& st, ChannelState& channel,
                                        const ChatMessage& msg) const;
    std::string chatAttachmentPath(NetState& st, ChannelState& channel,
                                   const ChatMessage& msg) const;
    bool requestChatAttachment(NetState& st, ChannelState& channel, const ChatMessage& msg);
    unsigned int imageTexture(const std::string& path, int& width, int& height);
    void drawSearch(NetState& st, ChannelState& channel);
    void drawPeerBrowser(NetState& st);
    void drawDirectChat(NetState& st, const std::string& peerId);
    void drawTransfers(NetState& st);
    void drawMetrics(NetState& st);
    void drawToasts();
    void collectToasts(NetState& st);
    void drawAdmin();
    bool accountBound() const;

    void drawCreateChannelDialog(NetState& st);
    void drawBrowseChannelsDialog(NetState& st);
    void drawChannelManagerDialog(NetState& st);
    void drawImportInviteDialog(NetState& st);
    void drawShareBrowserDialog(NetState& st);
    void drawDeleteAccountDialog();

    ChannelState* selectedChannel(NetState& st);
    bool amIAdmin(const ChannelState& ch, NetState& st);
    std::string peerLabel(NetState& st, const std::string& peerId);
    void appToast(NetState& st, const std::string& text);

    NetworkClient& net_;
    GLFWwindow* window_ = nullptr;
    AccountClient* account_ = nullptr;
    std::unique_ptr<AdminUi> adminUi_;
    bool showAdmin_ = false;

    bool layoutBuilt_ = false;
    int resizeRebuilds_ = 0;
    ImVec2 builtSize_ = ImVec2(0, 0);
    bool resetLayout_ = false;
    bool needsInitialLayout_ = false;
    bool classic_ = false;
    bool showMetrics_ = false;
    bool showOffline_ = true;
    bool editingNick_ = false;
    bool refocusChat_ = false;

    bool showCreateChannel_ = false;
    bool showBrowseChannels_ = false;
    bool showChannelManager_ = false;
    bool showImportInvite_ = false;
    bool showShareBrowser_ = false;
    bool showAttachBrowser_ = false;
    bool showDeleteAccount_ = false;

    char nickBuf_[64] = {0};
    char chatBuf_[4096] = {0};
    char attachFilter_[128] = {0};
    char searchBuf_[256] = {0};
    char peerFilter_[128] = {0};
    char channelName_[64] = {0};
    char sharePath_[1024] = {0};
    std::string sharePathChannel_;
    char shareBrowserPath_[4096] = {0};
    std::string shareBrowserChannel_;
    std::string shareBrowserError_;
    char attachBrowserPath_[4096] = {0};
    std::string attachBrowserChannel_;
    std::string attachBrowserError_;
    char channelTopic_[256] = {0};
    bool createPrivate_ = false;
    char directoryFilter_[128] = {0};
    char inviteCodeInput_[2048] = {0};
    char invitePeerFilter_[64] = {0};
    char deleteAccountConfirm_[64] = {0};
    std::string deleteAccountError_;

    std::string accountLabel_;
    std::string selectedChannel_;
    std::string selectedPeer_;
    std::string pendingAttachChannel_;
    std::string pendingAttachFolder_;
    std::string pendingAttachName_;
    std::string pendingAttachOwnerId_;
    std::string pendingAttachOwnerName_;
    bool hasPendingAttachment_ = false;
    struct CachedImage {
        unsigned int texture = 0;
        int width = 0;
        int height = 0;
        uint64_t mtime = 0;
        bool failed = false;
    };
    std::map<std::string, CachedImage> imageCache_;
    std::unordered_set<std::string> autoImageRequested_;
    std::string dmPeer_;
    bool showDm_ = false;
    bool dmRefocus_ = false;
    uint64_t lastDirectNotifySeq_ = 0;
    char dmInput_[4096] = {0};
    std::string requestedFilesChannel_;
    uint64_t requestedFilesAt_ = 0;
    uint64_t searchChangedAt_ = 0;
    bool searchPending_ = false;
    std::string meshSearchChannel_;
    std::string inviteTargetPeer_;
    std::string roomMembersChannel_;
    std::string myRoomRole_;
    std::string roomModError_;
    std::vector<RoomMember> roomMembers_;
    bool roomMembersLoaded_ = false;

    struct Toast {
        std::string text;
        uint64_t expires = 0;
    };
    std::deque<Toast> toasts_;
};

} // namespace rw
