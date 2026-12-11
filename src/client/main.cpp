#include "client/account.h"
#include "client/app.h"
#include "client/auth_ui.h"
#include "client/network.h"
#include "client/theme.h"
#include "client/updater.h"
#include "client/update_ui.h"
#include "core/crypto.h"
#include "core/net.h"
#include "core/util.h"
#include "rosewire_version.h"

#include <imgui.h>
#include <imgui_impl_glfw.h>
#include <imgui_impl_opengl3.h>

#include <GLFW/glfw3.h>
#include <GL/gl.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

#ifndef _WIN32
#include <unistd.h>
#else
#include <windows.h>
#endif

namespace fs = std::filesystem;
using namespace rw;

namespace {

void usage(const char* argv0) {
    std::printf(
        "RoseWire v0.1 — encrypted P2P chat & file sharing\n"
        "Usage: %s [options]\n"
        "  --bootstrap <host:port>  Bootstrap/rendezvous server (default rosewire.network:443)\n"
        "  --bootstrap-fallback <port> Try this TLS port after repeated failures (default 8443)\n"
        "  --bootstrap-tls          Use TLS for the bootstrap link (default)\n"
        "  --no-bootstrap-tls       Use a plaintext bootstrap link\n"
        "  --bootstrap-ca <file>    CA bundle for the bootstrap TLS certificate\n"
        "  --account-server <url>   Identity/control API (default https://rosewire.network)\n"
        "  --hosted-url <url>       Hosted room WebSocket base (default wss://rosewire.network/v2/rooms)\n"
        "  --port <port>            Listening port for direct P2P (default: random)\n"
        "  --share <dir>            Shared directory (default ~/RoseWire/shared)\n"
        "  --downloads <dir>        Download directory (default ~/RoseWire/downloads)\n"
        "  --config <dir>           Config/identity directory (default ~/.config/rosewire)\n"
        "  --nick <name>            Local nickname\n"
        "  --relay-only             Disable direct links; route through relays\n"
        "  --webrtc-only            Disable TCP direct links; use ICE/STUN direct links\n"
        "  --stun <url|none>        STUN server for WebRTC (default public STUN)\n"
        "  --turn <url>             TURN server, e.g. turn:turn.rosewire.network:3478\n"
        "  --turn-user <user>       TURN credential username\n"
        "  --turn-pass <pass>       TURN credential password\n"
        "  --turn-only              Force WebRTC through TURN (NAT test mode)\n"
        "  --rtc-ports <a-b>        WebRTC UDP port range (for firewalled hosts)\n"
        "  --no-direct <handle>     Never link directly to this handle (repeatable)\n"
        "  --windowed               Do not start maximized\n"
        "  --classic                Start with the classic ImGui blue theme\n"
        "  --reset-layout           Rebuild the docking layout\n"
        "  --version                Show version\n"
        "  --help                   Show this help\n",
        argv0);
}

std::string defaultConfigDir() {
#ifdef _WIN32
    const char* appdata = getenv("APPDATA");
    return std::string(appdata ? appdata : ".") + "/RoseWire";
#else
    const char* xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && *xdg) return std::string(xdg) + "/rosewire";
    const char* home = getenv("HOME");
    return std::string(home ? home : ".") + "/.config/rosewire";
#endif
}

std::string readNickname(const std::string& dir) {
    std::ifstream in(dir + "/nickname");
    std::string nick;
    if (in) std::getline(in, nick);
    while (!nick.empty() && (nick.back() == '\r' || nick.back() == ' ')) nick.pop_back();
    return nick;
}

const char* pickFont() {
    static const char* candidates[] = {
        "/home/rose/.local/share/fonts/jbm-nerd/JetBrainsMonoNerdFontMono-Regular.ttf",
        "/usr/share/fonts/truetype/jetbrains-mono/JetBrainsMono-Regular.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
        "/usr/share/fonts/liberation/LiberationMono-Regular.ttf",
    };
    for (const char* p : candidates) {
        std::error_code ec;
        if (fs::exists(p, ec)) return p;
    }
    return nullptr;
}

std::string executablePath() {
#ifdef _WIN32
    wchar_t buf[4096] = {0};
    if (GetModuleFileNameW(nullptr, buf, 4096)) return fs::path(buf).string();
    return {};
#else
    char buf[4096] = {0};
    ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n > 0) {
        buf[n] = 0;
        return buf;
    }
    return {};
#endif
}

} // namespace

int main(int argc, char** argv) {
    if (argc >= 5 && std::string(argv[1]) == "--apply-update") {
#ifdef _WIN32
        std::vector<std::string> restartArgs;
        for (int i = 5; i < argc; ++i) restartArgs.emplace_back(argv[i]);
        return rw::runWindowsUpdateHelper(argv[2], argv[3], std::atoi(argv[4]), restartArgs);
#else
        return 1;
#endif
    }
    std::vector<std::string> restartArgs;
    for (int i = 1; i < argc; ++i) restartArgs.emplace_back(argv[i]);

    ClientConfig cfg;
    std::string bootstrap = "rosewire.network:443";
    cfg.bootstrapTls = true;
    std::string accountServer = "https://rosewire.network";
    if (const char* v = getenv("ROSEWIRE_ACCOUNT_URL"); v && *v) accountServer = v;
    if (const char* v = getenv("ROSEWIRE_BOOTSTRAP_TLS"); v && *v) {
        std::string flag(v);
        cfg.bootstrapTls = !(flag == "0" || flag == "false" || flag == "no");
    }
    if (const char* v = getenv("ROSEWIRE_BOOTSTRAP_CA"); v && *v) cfg.bootstrapTlsCa = v;
    if (const char* v = getenv("ROSEWIRE_BOOTSTRAP_FALLBACK_PORT"); v && *v)
        cfg.bootstrapFallbackPort = uint16_t(std::atoi(v));
    if (const char* v = getenv("ROSEWIRE_HOSTED_URL"); v && *v) cfg.hostedRoomUrl = v;
    cfg.configDir = defaultConfigDir();
    cfg.shareDir = expandHome("~/RoseWire/shared");
    cfg.downloadDir = expandHome("~/RoseWire/downloads");
    bool resetLayout = false;
    bool classic = false;
    bool maximized = true;

    if (const char* v = getenv("ROSEWIRE_TURN_URL"); v && *v) cfg.turnServer = v;
    if (const char* v = getenv("ROSEWIRE_TURN_USER"); v && *v) cfg.turnUser = v;
    if (const char* v = getenv("ROSEWIRE_TURN_PASS"); v && *v) cfg.turnPass = v;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&](std::string& out) -> bool {
            if (i + 1 >= argc) return false;
            out = argv[++i];
            return true;
        };
        std::string v;
        if (a == "--bootstrap") { if (!next(bootstrap)) { usage(argv[0]); return 2; } }
        else if (a == "--bootstrap-tls") cfg.bootstrapTls = true;
        else if (a == "--no-bootstrap-tls") cfg.bootstrapTls = false;
        else if (a == "--bootstrap-ca") { if (!next(cfg.bootstrapTlsCa)) { usage(argv[0]); return 2; } }
        else if (a == "--bootstrap-fallback") {
            if (!next(v)) { usage(argv[0]); return 2; }
            cfg.bootstrapFallbackPort = uint16_t(std::atoi(v.c_str()));
        }
        else if (a == "--account-server") { if (!next(accountServer)) { usage(argv[0]); return 2; } }
        else if (a == "--hosted-url") { if (!next(cfg.hostedRoomUrl)) { usage(argv[0]); return 2; } }
        else if (a == "--port") { if (!next(v)) { usage(argv[0]); return 2; } cfg.listenPort = uint16_t(atoi(v.c_str())); }
        else if (a == "--share") { if (!next(cfg.shareDir)) { usage(argv[0]); return 2; } cfg.shareDir = expandHome(cfg.shareDir); }
        else if (a == "--downloads") { if (!next(cfg.downloadDir)) { usage(argv[0]); return 2; } cfg.downloadDir = expandHome(cfg.downloadDir); }
        else if (a == "--config") { if (!next(cfg.configDir)) { usage(argv[0]); return 2; } cfg.configDir = expandHome(cfg.configDir); }
        else if (a == "--nick") { if (!next(cfg.nickname)) { usage(argv[0]); return 2; } }
        else if (a == "--relay-only") { cfg.forceRelay = true; }
        else if (a == "--webrtc-only") { cfg.webrtcOnly = true; }
        else if (a == "--stun") { if (!next(cfg.stunServer)) { usage(argv[0]); return 2; } }
        else if (a == "--turn") { if (!next(cfg.turnServer)) { usage(argv[0]); return 2; } }
        else if (a == "--turn-user") { if (!next(cfg.turnUser)) { usage(argv[0]); return 2; } }
        else if (a == "--turn-pass") { if (!next(cfg.turnPass)) { usage(argv[0]); return 2; } }
        else if (a == "--turn-only") { cfg.turnOnly = true; cfg.webrtcOnly = true; }
        else if (a == "--rtc-ports") {
            if (!next(v)) { usage(argv[0]); return 2; }
            auto dash = v.find('-');
            if (dash != std::string::npos) {
                cfg.rtcPortBegin = uint16_t(atoi(v.substr(0, dash).c_str()));
                cfg.rtcPortEnd = uint16_t(atoi(v.substr(dash + 1).c_str()));
            }
        }
        else if (a == "--no-direct") { if (!next(v)) { usage(argv[0]); return 2; } cfg.noDirectNames.push_back(v); }
        else if (a == "--classic") { classic = true; }
        else if (a == "--windowed") { maximized = false; }
        else if (a == "--reset-layout") { resetLayout = true; }
        else if (a == "--version") {
            std::printf("RoseWire %.*s (%s)\n", int(rw::kAppVersion.size()),
                        rw::kAppVersion.data(), std::string(rw::kUpdateChannel).c_str());
            return 0;
        }
        else if (a == "--help" || a == "-h") { usage(argv[0]); return 0; }
        else { std::fprintf(stderr, "unknown option: %s\n", a.c_str()); usage(argv[0]); return 2; }
    }

    std::string host;
    uint16_t bport = 9447;
    parseHostPort(bootstrap, host, bport, 9448);
    cfg.bootstrapHost = host;
    cfg.bootstrapPort = bport;
    if (cfg.bootstrapFallbackPort == 0 && cfg.bootstrapTls) cfg.bootstrapFallbackPort = 9448;

    std::error_code ec;
    fs::create_directories(cfg.configDir, ec);
    fs::create_directories(cfg.shareDir, ec);
    fs::create_directories(cfg.downloadDir, ec);

    Updater updater(executablePath(), cfg.configDir, restartArgs);
    UpdateUi updateUi(updater);

    // Windows uses the CA bundle embedded in the executable unless the user
    // explicitly supplies one. Do not auto-load files: a stale or partial
    // cacert.pem in the launch directory should not break a good build.
    std::string caBundle = cfg.bootstrapTlsCa;

    cryptoInit();
    logInfo("RoseWire build 2026-12-09-embedded-ca-443");
    Identity identity = Identity::loadOrCreate(cfg.configDir + "/identity.key");
    if (cfg.nickname.empty()) cfg.nickname = readNickname(cfg.configDir);
    if (cfg.nickname.empty()) cfg.nickname = "rose_" + identity.idHex().substr(0, 4);
    identity.nickname = cfg.nickname;

    if (!glfwInit()) {
        std::fprintf(stderr, "failed to initialise GLFW\n");
        return 1;
    }
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    if (maximized) glfwWindowHint(GLFW_MAXIMIZED, GLFW_TRUE);
    GLFWwindow* window = glfwCreateWindow(1440, 900, "RoseWire v0.1 — P2P chat & file sharing",
                                          nullptr, nullptr);
    if (!window) {
        std::fprintf(stderr, "failed to create window\n");
        glfwTerminate();
        return 1;
    }
    glfwSetWindowSizeLimits(window, 1000, 640, GLFW_DONT_CARE, GLFW_DONT_CARE);
    if (maximized) glfwMaximizeWindow(window);
    glfwMakeContextCurrent(window);
    glfwSwapInterval(1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigWindowsMoveFromTitleBarOnly = true;

    std::string iniPath = cfg.configDir + "/imgui.ini";
    bool needInitialLayout = !fs::exists(iniPath);
    if (resetLayout) {
        std::error_code rmec;
        fs::remove(iniPath, rmec);
        needInitialLayout = true;
    }
    io.IniFilename = iniPath.c_str();

    applyRoseTheme();
    if (classic) applyClassicTheme();

    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init("#version 330");
    updater.checkAsync();
    auto nextUpdateCheck = std::chrono::steady_clock::now() + std::chrono::minutes(15);
    UpdateState lastUpdateState = UpdateState::Idle;

    const char* fontPath = pickFont();
    if (fontPath) {
        ImFont* font = io.Fonts->AddFontFromFileTTF(fontPath, 14.0f);
        if (!font) io.Fonts->AddFontDefault();
    } else {
        io.Fonts->AddFontDefault();
    }
    io.Fonts->Build();

    AccountClient account(accountServer, cfg.configDir, caBundle);
    std::string accountError;
    bool sessionLoaded = account.loadSession(accountError);
    AuthUi auth(account, identity, sessionLoaded);
    if (!accountError.empty()) auth.setStartupError(accountError);

    NetworkClient net;
    std::unique_ptr<App> app;
    bool netStarted = false;
    auto startNetwork = [&]() -> bool {
        std::string err;
        cfg.accountId = account.info().accountId;
        cfg.accountDeviceId = account.info().deviceId;
        cfg.accountDeviceCert = account.info().deviceCert;
        cfg.accountSigningKey = account.info().serverSigningKey;
        if (!account.info().handle.empty()) cfg.nickname = account.info().handle;
        if (account.hasSession() && (cfg.turnUser.empty() || cfg.turnPass.empty())) {
            TurnCredentials turn;
            std::string turnErr;
            if (account.fetchTurnCredentials(turn, turnErr)) {
                cfg.turnServer = turn.url;
                cfg.turnUser = turn.username;
                cfg.turnPass = turn.password;
            } else if (turnErr.find("HTTP 404") == std::string::npos) {
                logWarn("TURN credentials unavailable: %s", turnErr.c_str());
            }
        }
        if (!net.start(cfg, identity, err)) {
            std::fprintf(stderr, "failed to start RoseWire: %s\n", err.c_str());
            return false;
        }
        app = std::make_unique<App>(net, window, &account);
        app->setResetLayout(resetLayout);
        app->setNeedsInitialLayout(needInitialLayout);
        app->setAccountLabel(account.info().handle);
        logInfo("sharing %s, downloads %s, bootstrap %s:%u", cfg.shareDir.c_str(),
                cfg.downloadDir.c_str(), cfg.bootstrapHost.c_str(), unsigned(cfg.bootstrapPort));
        netStarted = true;
        return true;
    };

    if (sessionLoaded && !startNetwork()) {
        ImGui_ImplOpenGL3_Shutdown();
        ImGui_ImplGlfw_Shutdown();
        ImGui::DestroyContext();
        glfwDestroyWindow(window);
        glfwTerminate();
        return 1;
    }

    while (!glfwWindowShouldClose(window)) {
        glfwPollEvents();
        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();
        if (netStarted) {
            app->draw();
        } else if (auth.draw()) {
            if (!startNetwork()) {
                glfwSetWindowShouldClose(window, GLFW_TRUE);
            }
        }
        if (updateUi.draw()) glfwSetWindowShouldClose(window, GLFW_TRUE);
        UpdateState updateState = updater.state();
        if (updateState == UpdateState::Available && lastUpdateState != UpdateState::Available)
            glfwRequestWindowAttention(window);
        lastUpdateState = updateState;
        if (std::chrono::steady_clock::now() >= nextUpdateCheck) {
            if (updateState != UpdateState::Checking &&
                updateState != UpdateState::Downloading &&
                updateState != UpdateState::Ready) {
                updater.checkAsync();
            }
            nextUpdateCheck = std::chrono::steady_clock::now() + std::chrono::minutes(15);
        }
        ImGui::Render();

        int fbw = 0, fbh = 0;
        glfwGetFramebufferSize(window, &fbw, &fbh);
        glViewport(0, 0, fbw, fbh);
        glClearColor(0.086f, 0.078f, 0.106f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        glfwSwapBuffers(window);
    }

    app.reset();
    if (netStarted) net.stop();
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
    glfwDestroyWindow(window);
    glfwTerminate();
    return 0;
}
