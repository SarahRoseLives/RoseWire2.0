#include "client/app.h"
#include "client/admin_ui.h"
#include "client/image_loader.h"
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
#include <unordered_set>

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

std::string lowerExt(const std::string& name) {
    auto dot = name.find_last_of('.');
    if (dot == std::string::npos) return {};
    std::string ext = name.substr(dot + 1);
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) {
        return char(std::tolower(c));
    });
    return ext;
}

bool isImageFileName(const std::string& name) {
    std::string ext = lowerExt(name);
    return ext == "png" || ext == "jpg" || ext == "jpeg" || ext == "bmp" || ext == "gif";
}

std::string fileUrlForPath(const std::string& path) {
    std::string p = path;
#ifdef _WIN32
    std::replace(p.begin(), p.end(), '\\', '/');
#endif
    std::string url = "file://";
    if (p.empty() || p.front() != '/') url += '/';
    static const char* hex = "0123456789ABCDEF";
    for (unsigned char c : p) {
        if (std::isalnum(c) || c == '/' || c == '-' || c == '_' || c == '.' || c == '~' ||
            c == ':') {
            url.push_back(char(c));
        } else {
            url.push_back('%');
            url.push_back(hex[c >> 4]);
            url.push_back(hex[c & 0x0f]);
        }
    }
    return url;
}

std::vector<std::string> extractUrls(const std::string& text) {
    std::vector<std::string> urls;
    std::unordered_set<std::string> seen;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t start = text.find("https://", pos);
        size_t http = text.find("http://", pos);
        if (start == std::string::npos || (http != std::string::npos && http < start))
            start = http;
        if (start == std::string::npos) break;
        size_t end = start;
        while (end < text.size() && !std::isspace(static_cast<unsigned char>(text[end])))
            ++end;
        std::string url = text.substr(start, end - start);
        while (!url.empty() && (url.back() == '.' || url.back() == ',' || url.back() == ';' ||
                                url.back() == ':' || url.back() == '!' || url.back() == '?' ||
                                url.back() == ')' || url.back() == ']' || url.back() == '}'))
            url.pop_back();
        if (url.size() > 8 && seen.insert(url).second) urls.push_back(std::move(url));
        pos = end;
    }
    return urls;
}

} // namespace

App::App(NetworkClient& net, GLFWwindow* window, AccountClient* account)
    : net_(net), window_(window), account_(account) {}

App::~App() {
    for (auto& [path, image] : imageCache_) {
        (void)path;
        if (image.texture) {
            unsigned int tex = image.texture;
            glDeleteTextures(1, &tex);
        }
    }
}

void App::clearPendingAttachment() {
    pendingAttachChannel_.clear();
    pendingAttachFolder_.clear();
    pendingAttachName_.clear();
    pendingAttachOwnerId_.clear();
    pendingAttachOwnerName_.clear();
    hasPendingAttachment_ = false;
}

const FileEntry* App::findChatAttachment(NetState& st, ChannelState& channel,
                                         const ChatMessage& msg) const {
    if (msg.fileName.empty()) return nullptr;
    std::string cid = channelIdHex(channel.manifest.id);
    std::string owner = msg.fileOwnerId.empty() ? msg.senderId : msg.fileOwnerId;
    const std::vector<FileEntry>* files = nullptr;
    if (owner == st.localId) {
        auto it = st.channelShareFiles.find(cid);
        if (it != st.channelShareFiles.end()) files = &it->second;
    } else {
        auto pit = st.peers.find(owner);
        if (pit != st.peers.end()) {
            auto cit = pit->second.channelFiles.find(cid);
            if (cit != pit->second.channelFiles.end()) files = &cit->second.files;
        }
    }
    if (!files) return nullptr;
    for (const auto& f : *files)
        if (f.name == msg.fileName && f.folder == msg.fileFolder) return &f;
    for (const auto& f : *files)
        if (f.name == msg.fileName) return &f;
    return nullptr;
}

std::string App::chatAttachmentPath(NetState& st, ChannelState& channel,
                                    const ChatMessage& msg) const {
    if (msg.fileName.empty()) return {};
    std::error_code ec;
    std::string cid = channelIdHex(channel.manifest.id);
    std::string owner = msg.fileOwnerId.empty() ? msg.senderId : msg.fileOwnerId;
    if (owner == st.localId) {
        auto it = st.channelShareRoots.find(cid);
        if (it == st.channelShareRoots.end()) return {};
        std::filesystem::path p = it->second;
        if (!msg.fileFolder.empty()) p /= msg.fileFolder;
        p /= msg.fileName;
        if (std::filesystem::is_regular_file(p, ec)) return p.string();
        return {};
    }
    for (auto it = st.transfers.rbegin(); it != st.transfers.rend(); ++it) {
        if (it->completed && !it->outgoing && it->peerId == owner &&
            it->fileName == msg.fileName && !it->path.empty()) {
            if (std::filesystem::is_regular_file(it->path, ec)) return it->path;
        }
    }
    std::filesystem::path fallback = st.downloadDir;
    fallback /= msg.fileName;
    if (std::filesystem::is_regular_file(fallback, ec)) return fallback.string();
    return {};
}

bool App::requestChatAttachment(NetState& st, ChannelState& channel, const ChatMessage& msg) {
    std::string cid = channelIdHex(channel.manifest.id);
    std::string owner = msg.fileOwnerId.empty() ? msg.senderId : msg.fileOwnerId;
    if (owner == st.localId) return true;
    for (const auto& t : st.transfers) {
        if (t.active && !t.outgoing && t.peerId == owner && t.fileName == msg.fileName)
            return true;
    }
    const FileEntry* entry = findChatAttachment(st, channel, msg);
    if (!entry) {
        net_.requestChannelFiles(cid);
        appToast(st, "File list is still loading; try again in a moment");
        return false;
    }
    net_.requestChannelFile(owner, cid, hexEncode(entry->id.data(), 32));
    return true;
}

unsigned int App::imageTexture(const std::string& path, int& width, int& height) {
    width = height = 0;
    std::error_code ec;
    auto ft = std::filesystem::last_write_time(path, ec);
    uint64_t mtime = ec ? 0 : uint64_t(ft.time_since_epoch().count());
    auto it = imageCache_.find(path);
    if (it != imageCache_.end() && it->second.mtime == mtime) {
        width = it->second.width;
        height = it->second.height;
        return it->second.texture;
    }
    if (it != imageCache_.end()) {
        if (it->second.texture) {
            unsigned int old = it->second.texture;
            glDeleteTextures(1, &old);
        }
        imageCache_.erase(it);
    }

    CachedImage cached;
    cached.mtime = mtime;
    std::vector<uint8_t> rgba;
    int w = 0, h = 0;
    std::string err;
    if (!loadImageRGBA(path, rgba, w, h, err)) {
        cached.failed = true;
        imageCache_[path] = cached;
        return 0;
    }

    GLuint tex = 0;
    glGenTextures(1, &tex);
    if (!tex) {
        cached.failed = true;
        imageCache_[path] = cached;
        return 0;
    }
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                 rgba.data());
    glBindTexture(GL_TEXTURE_2D, 0);

    cached.texture = tex;
    cached.width = w;
    cached.height = h;
    imageCache_[path] = cached;
    width = w;
    height = h;
    return tex;
}

void App::drawMessageLinks(const std::string& text) {
    std::vector<std::string> urls = extractUrls(text);
    if (urls.empty()) return;
    ImGui::Indent(64.0f);
    for (const auto& url : urls) {
        std::string label = truncate(url, 88);
        ImGui::PushID(url.c_str());
        ImGui::TextLinkOpenURL(label.c_str(), url.c_str());
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", url.c_str());
        ImGui::PopID();
    }
    ImGui::Unindent(64.0f);
}

void App::drawChatAttachment(NetState& st, ChannelState& channel, const ChatMessage& msg) {
    if (msg.fileName.empty()) return;
    const FileEntry* entry = findChatAttachment(st, channel, msg);
    std::string path = chatAttachmentPath(st, channel, msg);
    std::string owner = msg.fileOwnerId.empty() ? msg.senderId : msg.fileOwnerId;
    bool downloading = false;
    for (const auto& t : st.transfers) {
        if (t.active && !t.outgoing && t.peerId == owner && t.fileName == msg.fileName) {
            downloading = true;
            break;
        }
    }
    bool image = isImageFileName(msg.fileName);
    if (image && path.empty() && !downloading && owner != st.localId) {
        if (!entry) {
            uint64_t now = nowMs();
            if (requestedFilesChannel_ != channelIdHex(channel.manifest.id) ||
                now - requestedFilesAt_ > 5000) {
                net_.requestChannelFiles(channelIdHex(channel.manifest.id));
                requestedFilesChannel_ = channelIdHex(channel.manifest.id);
                requestedFilesAt_ = now;
            }
        } else if (entry->size <= 12ull * 1024ull * 1024ull) {
            auto pit = st.peers.find(owner);
            int activeDownloads = 0;
            for (const auto& t : st.transfers)
                if (t.active && !t.outgoing) ++activeDownloads;
            if (pit != st.peers.end() && peerOnline(pit->second) && activeDownloads < 2 &&
                autoImageRequested_.insert(msg.id).second) {
                net_.requestChannelFile(owner, channelIdHex(channel.manifest.id),
                                        hexEncode(entry->id.data(), 32));
                downloading = true;
            }
        }
    }

    ImGui::Indent(64.0f);
    ImGui::BeginGroup();
    if (image && !path.empty()) {
        int w = 0, h = 0;
        unsigned int tex = imageTexture(path, w, h);
        if (tex) {
            float maxW = 420.0f;
            float maxH = 300.0f;
            float scale = 1.0f;
            if (w > maxW) scale = maxW / float(w);
            if (float(h) * scale > maxH) scale = maxH / float(h);
            ImGui::Image(ImTextureID(tex), ImVec2(float(w) * scale, float(h) * scale));
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", msg.fileName.c_str());
        } else {
            ImGui::TextDisabled("[Image: %s]", msg.fileName.c_str());
        }
    } else {
        ImGui::TextColored(hexColor("#7dd3fc"), "%s", image ? "Image attachment" : "File attachment");
        ImGui::TextWrapped("%s", msg.fileName.c_str());
    }

    std::string meta = msg.fileFolder.empty() ? msg.fileName : msg.fileFolder + "/" + msg.fileName;
    if (entry) meta += "  " + humanBytes(entry->size);
    ImGui::TextDisabled("%s", meta.c_str());

    if (!path.empty()) {
        std::string url = fileUrlForPath(path);
        ImGui::TextLinkOpenURL("Open", url.c_str());
    } else if (downloading) {
        ImGui::TextDisabled("Downloading...");
    } else if (ImGui::SmallButton(image ? "Load image" : "Download")) {
        requestChatAttachment(st, channel, msg);
    }
    ImGui::EndGroup();
    ImGui::Unindent(64.0f);
}

void App::drawAttachPopup(NetState& st, ChannelState& channel) {
    ImGui::SetNextWindowSize(ImVec2(540.0f, 430.0f), ImGuiCond_Appearing);
    if (!ImGui::BeginPopup("attach-popup")) return;

    std::string cid = channelIdHex(channel.manifest.id);
    ImGui::TextDisabled("Attach a file from this channel's share folder.");
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputTextWithHint("##attachfilter", "Filter files...", attachFilter_,
                             sizeof attachFilter_);
    if (ImGui::Button("Attach any file from disk...")) {
        attachBrowserChannel_ = cid;
        attachBrowserError_.clear();
        auto rootIt = st.channelShareRoots.find(cid);
        if (rootIt != st.channelShareRoots.end() && !rootIt->second.empty()) {
            std::snprintf(attachBrowserPath_, sizeof attachBrowserPath_, "%s",
                          rootIt->second.c_str());
        } else {
            const char* home = getenv("HOME");
            std::snprintf(attachBrowserPath_, sizeof attachBrowserPath_, "%s",
                          home ? home : "/");
        }
        showAttachBrowser_ = true;
        ImGui::CloseCurrentPopup();
    }
    ImGui::Separator();
    auto rootIt = st.channelShareRoots.find(cid);
    if (rootIt == st.channelShareRoots.end()) {
        ImGui::Spacing();
        ImGui::TextWrapped("No share folder is set for this channel.");
        if (ImGui::Button("Open channel settings")) {
            showChannelManager_ = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
        return;
    }

    auto it = st.channelShareFiles.find(cid);
    if (it == st.channelShareFiles.end() || it->second.empty()) {
        ImGui::Spacing();
        ImGui::TextWrapped("This channel share is empty. Add files to the folder below, then rescan.");
        ImGui::TextDisabled("%s", rootIt->second.c_str());
        if (ImGui::Button("Open channel settings")) {
            showChannelManager_ = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
        return;
    }

    std::vector<const FileEntry*> files;
    files.reserve(it->second.size());
    for (const auto& f : it->second)
        if (containsCI(f.name + " " + f.folder, attachFilter_)) files.push_back(&f);
    ImGui::TextDisabled("%zu matching files in this channel share.", files.size());
    std::string rootUrl = fileUrlForPath(rootIt->second);
    ImGui::TextLinkOpenURL("Open share folder", rootUrl.c_str());
    ImGui::SameLine();
    if (ImGui::SmallButton("Rescan")) net_.rescanChannelShare(cid);
    ImGui::BeginChild("##attachlist", ImVec2(0.0f, 270.0f), true);
    for (const FileEntry* f : files) {
        ImGui::PushID(hexEncode(f->id.data(), 32).c_str());
        std::string label = f->folder.empty() ? f->name : f->folder + "/" + f->name;
        if (ImGui::Selectable(label.c_str())) {
            pendingAttachChannel_ = cid;
            pendingAttachFolder_ = f->folder;
            pendingAttachName_ = f->name;
            pendingAttachOwnerId_ = st.localId;
            pendingAttachOwnerName_ = st.nickname;
            hasPendingAttachment_ = true;
            ImGui::CloseCurrentPopup();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s\n%s", label.c_str(), humanBytes(f->size).c_str());
        ImGui::PopID();
    }
    if (files.empty()) ImGui::TextDisabled("No files match the filter.");
    ImGui::EndChild();

    if (ImGui::Button("Open channel settings")) {
        showChannelManager_ = true;
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

bool App::attachLocalFile(NetState& st, ChannelState& channel, const std::string& path) {
    std::error_code ec;
    std::filesystem::path src(path);
    if (!std::filesystem::is_regular_file(src, ec)) {
        attachBrowserError_ = "Select an existing file";
        return false;
    }

    std::string cid = channelIdHex(channel.manifest.id);
    std::filesystem::path root;
    bool createdRoot = false;
    auto rootIt = st.channelShareRoots.find(cid);
    if (rootIt != st.channelShareRoots.end() && !rootIt->second.empty()) {
        root = rootIt->second;
    } else {
        std::filesystem::path base = !st.configDir.empty() ? std::filesystem::path(st.configDir)
                                                          : std::filesystem::path(st.shareDir);
        if (base.empty()) {
            attachBrowserError_ = "No channel share folder is configured";
            return false;
        }
        root = base / "attachments" / cid;
        std::filesystem::create_directories(root, ec);
        if (ec) {
            attachBrowserError_ = "Cannot create attachment folder: " + ec.message();
            return false;
        }
        net_.setChannelShare(cid, root.string());
        createdRoot = true;
    }

    std::filesystem::path rel = std::filesystem::relative(src, root, ec);
    bool inside = !ec && !rel.empty() && rel != "." &&
                  rel.generic_string().rfind("..", 0) != 0;
    if (inside) {
        for (const auto& part : rel) {
            std::string name = part.string();
            if (!name.empty() && name[0] == '.') {
                inside = false;
                break;
            }
        }
    }
    std::filesystem::path attachPath;
    std::string folder;

    if (inside) {
        attachPath = src;
        std::filesystem::path parent = rel.parent_path();
        folder = (parent.empty() || parent == ".") ? std::string() : parent.generic_string();
    } else {
        std::filesystem::path attachDir = root / "Attachments";
        std::filesystem::create_directories(attachDir, ec);
        if (ec) {
            attachBrowserError_ = "Cannot create attachment folder: " + ec.message();
            return false;
        }
        std::string name = src.filename().string();
        if (name.empty()) {
            attachBrowserError_ = "File has no name";
            return false;
        }
        attachPath = uniqueDownloadPath(attachDir, name);
        std::error_code linkEc;
        std::filesystem::create_hard_link(src, attachPath, linkEc);
        if (linkEc) {
            linkEc.clear();
            std::filesystem::copy_file(src, attachPath, std::filesystem::copy_options::none,
                                       linkEc);
        }
        if (linkEc) {
            std::error_code removeEc;
            std::filesystem::remove(attachPath, removeEc);
            attachBrowserError_ = "Could not add file to share: " + linkEc.message();
            return false;
        }
        folder = "Attachments";
    }

    pendingAttachChannel_ = cid;
    pendingAttachFolder_ = folder;
    pendingAttachName_ = attachPath.filename().string();
    pendingAttachOwnerId_ = st.localId;
    pendingAttachOwnerName_ = st.nickname;
    hasPendingAttachment_ = true;
    if (createdRoot) {
        appToast(st, "Created channel attachment folder");
    } else {
        appToast(st, "Attached " + pendingAttachName_);
    }
    net_.rescanChannelShare(cid);
    showAttachBrowser_ = false;
    attachBrowserError_.clear();
    return true;
}

void App::drawAttachFileBrowser(NetState& st) {
    if (!showAttachBrowser_) return;
    ChannelState* channel = nullptr;
    for (auto& ch : st.channels)
        if (channelIdHex(ch.manifest.id) == attachBrowserChannel_) {
            channel = &ch;
            break;
        }
    if (!channel) {
        showAttachBrowser_ = false;
        return;
    }

    ImGui::SetNextWindowSize(ImVec2(760.0f, 560.0f), ImGuiCond_FirstUseEver);
    ImGui::Begin("Attach a file from disk", &showAttachBrowser_,
                 ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoSavedSettings);
    ImGui::SetNextItemWidth(-210.0f);
    ImGui::InputText("##attachbrowserpath", attachBrowserPath_, sizeof attachBrowserPath_);
    ImGui::SameLine();
    if (ImGui::Button("Go")) {
        std::error_code ec;
        if (!std::filesystem::is_directory(attachBrowserPath_, ec))
            attachBrowserError_ = "Not a directory";
        else
            attachBrowserError_.clear();
    }
    ImGui::SameLine();
    if (ImGui::Button("Home")) {
        const char* home = getenv("HOME");
        std::snprintf(attachBrowserPath_, sizeof attachBrowserPath_, "%s", home ? home : "/");
        attachBrowserError_.clear();
    }
    ImGui::SameLine();
    if (ImGui::Button("Up")) {
        std::filesystem::path p(attachBrowserPath_);
        auto parent = p.parent_path();
        if (!parent.empty()) {
            std::snprintf(attachBrowserPath_, sizeof attachBrowserPath_, "%s",
                          parent.string().c_str());
            attachBrowserError_.clear();
        }
    }

    std::filesystem::path current(attachBrowserPath_);
    std::error_code ec;
    if (!std::filesystem::is_directory(current, ec)) {
        ImGui::TextColored(hexColor("#f87171"), "Not a directory: %s", attachBrowserPath_);
    } else {
        ImGui::TextDisabled("%s", current.string().c_str());
        std::vector<std::string> dirs;
        std::vector<std::filesystem::path> files;
        std::filesystem::directory_iterator it(
            current, std::filesystem::directory_options::skip_permission_denied, ec);
        std::filesystem::directory_iterator end;
        for (; !ec && it != end; it.increment(ec)) {
            std::error_code fec;
            std::string name = it->path().filename().string();
            if (name.empty()) continue;
            if (it->is_directory(fec) && !fec) {
                dirs.push_back(name);
            } else if (it->is_regular_file(fec) && !fec) {
                files.push_back(it->path());
            }
        }
        std::sort(dirs.begin(), dirs.end());
        std::sort(files.begin(), files.end());
        ImGui::BeginChild("##attachbrowserlist", ImVec2(0, -34), true);
        for (auto& name : dirs) {
            std::string label = name + "/";
            if (ImGui::Selectable(label.c_str())) {
                std::filesystem::path next = current / name;
                std::snprintf(attachBrowserPath_, sizeof attachBrowserPath_, "%s",
                              next.string().c_str());
                attachBrowserError_.clear();
            }
        }
        for (auto& file : files) {
            std::error_code sec;
            uint64_t size = uint64_t(std::filesystem::file_size(file, sec));
            if (sec) size = 0;
            ImGui::PushID(file.string().c_str());
            std::string label = file.filename().string() + "  (" + humanBytes(size) + ")";
            if (ImGui::Selectable(label.c_str())) {
                attachLocalFile(st, *channel, file.string());
                ImGui::PopID();
                break;
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("%s\n%s", file.string().c_str(), humanBytes(size).c_str());
            ImGui::PopID();
        }
        if (dirs.empty() && files.empty()) ImGui::TextDisabled("No files or folders here.");
        ImGui::EndChild();
    }

    if (!attachBrowserError_.empty())
        ImGui::TextColored(hexColor("#f87171"), "%s", attachBrowserError_.c_str());
    if (ImGui::Button("Cancel")) showAttachBrowser_ = false;
    ImGui::End();
}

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
    drawAttachFileBrowser(st);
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

    auto collectPeerIds = [&](bool channelOnly) {
        std::vector<std::string> ids;
        ids.reserve(st.peers.size());
        if (channelOnly && (!currentChannel || !currentChannel->joined)) return ids;
        for (auto& [id, p] : st.peers) {
            if (channelOnly && !peerInChannel(*currentChannel, id)) continue;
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
        return ids;
    };

    auto drawPeerEntry = [&](const std::string& id) {
        NetPeer& p = st.peers[id];
        ImGui::PushID(id.c_str());
        bool sel = selectedPeer_ == id;
        ImGui::PushStyleColor(ImGuiCol_Text, hexColor(p.color));
        std::string label = "● @" + truncate(p.nickname, 18);
        auto unreadIt = st.directUnread.find(id);
        if (unreadIt != st.directUnread.end() && unreadIt->second > 0)
            label += " (" + std::to_string(unreadIt->second) + ")";
        if (ImGui::Selectable(label.c_str(), sel)) selectedPeer_ = id;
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
    };

    ImGui::Spacing();
    ImGui::PushID("channel-peers");
    if (ImGui::CollapsingHeader("PEERS IN CHANNEL", ImGuiTreeNodeFlags_DefaultOpen)) {
        if (!currentChannel || !currentChannel->joined) {
            ImGui::TextDisabled("Select a joined channel to see its peers.");
        } else {
            auto ids = collectPeerIds(true);
            if (ids.empty())
                ImGui::TextDisabled("No connected peers in #%s yet.",
                                    currentChannel->manifest.name.c_str());
            for (auto& id : ids) drawPeerEntry(id);
        }
    }
    ImGui::PopID();

    ImGui::Spacing();
    ImGui::PushID("mesh-peers");
    if (ImGui::CollapsingHeader("PEERS IN MESH", ImGuiTreeNodeFlags_DefaultOpen)) {
        auto ids = collectPeerIds(false);
        if (ids.empty()) ImGui::TextDisabled("No peers yet — waiting for the mesh.");
        for (auto& id : ids) drawPeerEntry(id);
    }
    ImGui::PopID();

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
        if (ImGui::BeginTabItem("Live Channel Chat##channel_chat")) {
            drawChat(st, *channel);
            ImGui::EndTabItem();
        }
        char searchLabel[160];
        std::snprintf(searchLabel, sizeof searchLabel, "Search Files in #%s (%zu)##channel_files",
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
            ImGui::PushID(m.id.c_str());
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
            drawMessageLinks(m.text);
            ImGui::PopID();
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
    std::string cid = channelIdHex(channel.manifest.id);
    if (hasPendingAttachment_ && pendingAttachChannel_ != cid) clearPendingAttachment();
    bool pendingHere = hasPendingAttachment_ && pendingAttachChannel_ == cid;

    float footer = ImGui::GetFrameHeightWithSpacing() + 6.0f;
    if (pendingHere) footer += ImGui::GetTextLineHeightWithSpacing() + 2.0f;
    ImGui::BeginChild("##chatscroll", ImVec2(0, -footer), false,
                      ImGuiWindowFlags_HorizontalScrollbar);

    float maxY = ImGui::GetScrollMaxY();
    bool stick = maxY <= 0.0f || ImGui::GetScrollY() >= maxY - 12.0f;

    for (auto& m : channel.messages) {
        ImGui::PushID(m.id.c_str());
        std::string ts = timeOf(m.ts);
        if (m.system) {
            ImGui::TextDisabled("[%s] * %s", ts.c_str(), m.text.c_str());
            ImGui::PopID();
            continue;
        }
        ImGui::TextDisabled("[%s]", ts.c_str());
        ImGui::SameLine();
        ImGui::TextColored(hexColor(m.color), "<@%s>", m.senderName.c_str());
        if (!m.text.empty()) {
            ImGui::SameLine();
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextWrapped("%s", m.text.c_str());
            ImGui::PopTextWrapPos();
        }
        drawMessageLinks(m.text);
        drawChatAttachment(st, channel, m);
        ImGui::PopID();
    }

    if (stick) ImGui::SetScrollHereY(1.0f);
    ImGui::EndChild();

    ImGui::Separator();
    if (pendingHere) {
        std::string label = pendingAttachFolder_.empty()
                                ? pendingAttachName_
                                : pendingAttachFolder_ + "/" + pendingAttachName_;
        ImGui::TextDisabled("Attached: %s", label.c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton("Remove")) {
            clearPendingAttachment();
            pendingHere = false;
        }
    }
    if (refocusChat_) {
        ImGui::SetKeyboardFocusHere();
        refocusChat_ = false;
    }
    ImGui::SetNextItemWidth(-172.0f);
    const char* hint = channel.hostedActive
                           ? (pendingHere ? "Message hosted room (optional)..."
                                          : "Message hosted room (Enter to broadcast)...")
                           : (pendingHere ? "Message channel (optional)..."
                                          : "Message channel (Enter to broadcast P2P)...");
    bool submit = ImGui::InputTextWithHint("##chatinput", hint, chatBuf_, sizeof chatBuf_,
                                           ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    if (ImGui::Button("Attach")) {
        attachFilter_[0] = 0;
        ImGui::OpenPopup("attach-popup");
    }
    ImGui::SameLine();
    submit = ImGui::Button("Send") || submit;

    if (submit && (chatBuf_[0] != '\0' || pendingHere)) {
        std::string folder, name, owner, ownerName;
        if (pendingHere) {
            folder = pendingAttachFolder_;
            name = pendingAttachName_;
            owner = pendingAttachOwnerId_;
            ownerName = pendingAttachOwnerName_;
        }
        net_.sendChannelChat(cid, chatBuf_, folder, name, owner, ownerName);
        chatBuf_[0] = '\0';
        if (pendingHere) clearPendingAttachment();
        refocusChat_ = true;
    }
    drawAttachPopup(st, channel);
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
        if (ImGui::BeginTable("##meshsearchtable", 5, flags,
                              ImVec2(0.0f, ImGui::GetContentRegionAvail().y))) {
            ImGui::TableSetupColumn("File Name", ImGuiTableColumnFlags_WidthStretch, 3.0f);
            ImGui::TableSetupColumn("Peer", ImGuiTableColumnFlags_WidthFixed, 150.0f);
            ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthFixed, 80.0f);
            ImGui::TableSetupColumn("Get", ImGuiTableColumnFlags_WidthFixed, 56.0f);
            ImGui::TableSetupColumn("Folder", ImGuiTableColumnFlags_WidthFixed, 64.0f);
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
                ImGui::TableSetColumnIndex(4);
                if (ImGui::SmallButton("Folder")) {
                    net_.requestChannelFolder(hit.peerId, cid, f.folder);
                }
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Download every file in this folder");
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
            (!cit->second.haveIndex || cit->second.stale) &&
            (cit->second.count > 0 || !cit->second.files.empty())) {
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
    if (ImGui::BeginTable("##searchtable", 5, flags,
                          ImVec2(0.0f, ImGui::GetContentRegionAvail().y))) {
        ImGui::TableSetupColumn("File Name", ImGuiTableColumnFlags_WidthStretch, 3.0f);
        ImGui::TableSetupColumn("Peer", ImGuiTableColumnFlags_WidthFixed, 180.0f);
        ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthFixed, 80.0f);
        ImGui::TableSetupColumn("Get", ImGuiTableColumnFlags_WidthFixed, 56.0f);
        ImGui::TableSetupColumn("Folder", ImGuiTableColumnFlags_WidthFixed, 64.0f);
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
                ImGui::TableSetColumnIndex(4);
                if (ImGui::SmallButton("Folder"))
                    net_.requestChannelFolder(hit.peerId, cid, f.folder);
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Download every file in this folder");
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
    if (channelEntries && !channelEntries->empty()) {
        ImGui::SameLine();
        if (ImGui::SmallButton("Download all files"))
            net_.requestChannelFolder(peer.id, chId, "");
    }
    if (cfIt != peer.channelFiles.end() && cfIt->second.haveSummary &&
        (!cfIt->second.haveIndex || cfIt->second.stale) &&
        (cfIt->second.count > 0 || !cfIt->second.files.empty())) {
        uint64_t now = nowMs();
        if (requestedFilesChannel_ != chId || now - requestedFilesAt_ > 5000) {
            net_.requestChannelFiles(chId);
            requestedFilesChannel_ = chId;
            requestedFilesAt_ = now;
        }
    }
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
                                    ImGuiTreeNodeFlags_Framed;
        ImGui::SetNextItemAllowOverlap();
        bool open = ImGui::TreeNodeEx("##folder", tflags, "%s (%zu)", folder.c_str(),
                                      entries.size());
        ImGui::SameLine();
        if (ImGui::SmallButton("Download folder")) {
            net_.requestChannelFolder(peer.id, chId, folder == "(root)" ? "" : folder);
        }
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
    if (st.queuedDownloads > 0) {
        ImGui::SameLine();
        ImGui::TextDisabled("| %zu queued", st.queuedDownloads);
    }
    ImGui::SameLine(ImGui::GetWindowWidth() - 235.0f);
    if (ImGui::SmallButton("Resume failed")) net_.resumeFailedDownloads();
    ImGui::SameLine();
    if (ImGui::SmallButton("Clear Done")) net_.clearCompletedTransfers();

    const ImGuiTableFlags flags = ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_BordersInnerV |
                                  ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp;
    if (ImGui::BeginTable("##transfers", 6, flags)) {
        ImGui::TableSetupColumn("File", ImGuiTableColumnFlags_WidthStretch, 2.4f);
        ImGui::TableSetupColumn("Peer", ImGuiTableColumnFlags_WidthFixed, 160.0f);
        ImGui::TableSetupColumn("Route", ImGuiTableColumnFlags_WidthFixed, 120.0f);
        ImGui::TableSetupColumn("Speed", ImGuiTableColumnFlags_WidthFixed, 105.0f);
        ImGui::TableSetupColumn("Progress", ImGuiTableColumnFlags_WidthFixed, 200.0f);
        ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthFixed, 70.0f);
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
                if (!t.outgoing && t.sourceCount > 1) {
                    ImGui::TextColored(dirColor, "↓ From %d peers", t.sourceCount);
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("Downloading chunks from %d peers",
                                          t.sourceCount);
                } else {
                    ImGui::TextColored(dirColor, t.outgoing ? "↑ To @%s" : "↓ From @%s",
                                       t.peerName.c_str());
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip(t.outgoing ? "Uploading to @%s"
                                                     : "Downloading from @%s",
                                          t.peerName.c_str());
                }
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
            ImGui::TableSetColumnIndex(5);
            if (t.failed && !t.outgoing) {
                const char* label = t.received > 0 ? "Resume" : "Retry";
                if (ImGui::SmallButton(label)) net_.resumeTransfer(t.id);
            }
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
