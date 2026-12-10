#include "client/updater.h"
#include "client/ca_bundle.h"
#include "client/update_keys.h"
#include "core/crypto.h"
#include "core/util.h"
#include "rosewire_version.h"

#include <nlohmann/json.hpp>
#include <curl/curl.h>
#include <sodium.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace rw {
namespace {

constexpr const char* kPlatform =
#ifdef _WIN32
    "windows-x86_64";
#else
    "linux-x86_64";
#endif

size_t writeBody(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    out->append(ptr, size * nmemb);
    return size * nmemb;
}

std::string trimSlash(std::string s) {
    while (!s.empty() && s.back() == '/') s.pop_back();
    return s;
}

bool startsWith(const std::string& value, const std::string& prefix) {
    return value.size() >= prefix.size() && value.compare(0, prefix.size(), prefix) == 0;
}

std::string hexSha256(const std::string& bytes) {
    unsigned char hash[crypto_hash_sha256_BYTES];
    crypto_hash_sha256(hash, reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size());
    return hexEncode(hash, sizeof hash);
}

std::string platformFileName(const std::string& version) {
#ifdef _WIN32
    return "rosewire-update-" + version + ".exe";
#else
    return "rosewire-update-" + version;
#endif
}

} // namespace

Updater::Updater(std::string installPath, std::string configDir,
                 std::vector<std::string> restartArgs)
    : installPath_(std::move(installPath)), configDir_(std::move(configDir)),
      restartArgs_(std::move(restartArgs)) {}

Updater::~Updater() {
    if (checkThread_.joinable()) checkThread_.join();
    if (downloadThread_.joinable()) downloadThread_.join();
}

void Updater::checkAsync() {
    if (state_.load() == UpdateState::Checking || state_.load() == UpdateState::Downloading)
        return;
    if (checkThread_.joinable()) checkThread_.join();
    state_.store(UpdateState::Checking);
    checkThread_ = std::thread([this] { checkWorker(); });
}

void Updater::downloadAsync() {
    if (state_.load() != UpdateState::Available) return;
    if (downloadThread_.joinable()) downloadThread_.join();
    state_.store(UpdateState::Downloading);
    downloadThread_ = std::thread([this] { downloadWorker(); });
}

void Updater::dismissError() {
    if (state_.load() == UpdateState::Error) state_.store(UpdateState::Idle);
}

UpdateInfo Updater::info() const {
    std::lock_guard<std::mutex> lk(mu_);
    return info_;
}

std::string Updater::error() const {
    std::lock_guard<std::mutex> lk(mu_);
    return error_;
}

void Updater::setError(const std::string& message) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        error_ = message.empty() ? "update failed" : message;
    }
    state_.store(UpdateState::Error);
}

bool Updater::fetchUrl(const std::string& url, std::string& body, std::string& err) {
    body.clear();
    CURL* curl = curl_easy_init();
    if (!curl) {
        err = "could not initialize HTTP client";
        return false;
    }
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 3L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "RoseWire-updater/1");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeBody);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
#ifdef _WIN32
    struct curl_blob blob {};
    blob.data = const_cast<char*>(embeddedCaBundlePem());
    blob.len = std::strlen(embeddedCaBundlePem());
    blob.flags = CURL_BLOB_COPY;
    curl_easy_setopt(curl, CURLOPT_CAINFO_BLOB, &blob);
#endif
    CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_cleanup(curl);
    if (rc != CURLE_OK) {
        err = std::string("update request failed: ") + curl_easy_strerror(rc);
        return false;
    }
    if (status < 200 || status >= 300) {
        err = "update server returned HTTP " + std::to_string(status);
        return false;
    }
    return true;
}

bool Updater::isNewerVersion(const std::string& candidate, const std::string& current) {
    return compareVersion(candidate, current) > 0;
}

int Updater::compareVersion(const std::string& a, const std::string& b) {
    auto parse = [](const std::string& value, std::vector<int>& out) {
        std::string part;
        for (char c : value + ".") {
            if (std::isdigit(static_cast<unsigned char>(c))) part.push_back(c);
            else if (c == '.') {
                out.push_back(part.empty() ? 0 : std::atoi(part.c_str()));
                part.clear();
            } else {
                break;
            }
        }
        while (out.size() < 3) out.push_back(0);
    };
    std::vector<int> va, vb;
    parse(a, va);
    parse(b, vb);
    for (size_t i = 0; i < std::max(va.size(), vb.size()); ++i) {
        int av = i < va.size() ? va[i] : 0;
        int bv = i < vb.size() ? vb[i] : 0;
        if (av < bv) return -1;
        if (av > bv) return 1;
    }
    return 0;
}

void Updater::checkWorker() {
    try {
        const std::string base = trimSlash(std::string(kUpdateBaseUrl));
        std::string manifest, sigHex, err;
        if (!fetchUrl(base + "/manifest.json", manifest, err) ||
            !fetchUrl(base + "/manifest.json.sig", sigHex, err)) {
            setError(err);
            return;
        }
        auto sig = hexDecode(sigHex);
        auto pk = hexDecode(kUpdatePublicKeyHex);
        if (pk.size() != crypto_sign_PUBLICKEYBYTES || sig.size() != crypto_sign_BYTES ||
            crypto_sign_verify_detached(sig.data(),
                reinterpret_cast<const unsigned char*>(manifest.data()), manifest.size(),
                pk.data()) != 0) {
            setError("update manifest signature is invalid");
            return;
        }
        json j = json::parse(manifest);
        const std::string channel = j.value("channel", "");
        if (channel != kUpdateChannel) {
            setError("update manifest is for a different channel");
            return;
        }
        const std::string version = j.value("version", "");
        if (version.empty()) {
            setError("update manifest has no version");
            return;
        }
        if (!isNewerVersion(version, std::string(kAppVersion))) {
            state_.store(UpdateState::Idle);
            return;
        }
        if (!j.contains("platforms") || !j["platforms"].contains(kPlatform)) {
            state_.store(UpdateState::Idle);
            return;
        }
        const auto& p = j["platforms"][kPlatform];
        UpdateInfo info;
        info.version = version;
        info.notes = j.value("notes", "");
        info.url = p.value("url", "");
        info.sha256 = p.value("sha256", "");
        info.size = p.value("size", uint64_t(0));
        const std::string prefix = base + "/";
        if (!startsWith(info.url, prefix) || info.sha256.empty() || info.size == 0) {
            setError("update manifest has an invalid artifact");
            return;
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            info_ = info;
        }
        state_.store(UpdateState::Available);
    } catch (const std::exception& e) {
        setError(std::string("could not read update manifest: ") + e.what());
    }
}

void Updater::downloadWorker() {
    UpdateInfo info;
    {
        std::lock_guard<std::mutex> lk(mu_);
        info = info_;
    }
    std::string body, err;
    if (!fetchUrl(info.url, body, err)) {
        setError(err);
        return;
    }
    total_.store(body.size());
    downloaded_.store(body.size());
    if (body.size() != info.size || hexSha256(body) != info.sha256) {
        setError("downloaded update failed its checksum");
        return;
    }
    try {
        fs::path dir = fs::path(configDir_) / "updates";
        fs::create_directories(dir);
        fs::path staged = dir / platformFileName(info.version);
        {
            std::ofstream out(staged, std::ios::binary | std::ios::trunc);
            if (!out) {
                setError("could not create the update file");
                return;
            }
            out.write(body.data(), std::streamsize(body.size()));
        }
#ifndef _WIN32
        fs::permissions(staged, fs::perms::owner_exec | fs::perms::owner_read |
                                  fs::perms::owner_write,
                        fs::perm_options::replace);
#endif
        {
            std::lock_guard<std::mutex> lk(mu_);
            info_.stagedPath = staged.string();
        }
        state_.store(UpdateState::Ready);
    } catch (const std::exception& e) {
        setError(std::string("could not stage the update: ") + e.what());
    }
}

bool Updater::applyAndRestart(std::string& err) {
    UpdateInfo info;
    {
        std::lock_guard<std::mutex> lk(mu_);
        info = info_;
    }
    if (info.stagedPath.empty() || installPath_.empty()) {
        err = "no downloaded update is ready";
        return false;
    }
#ifdef _WIN32
    try {
        wchar_t self[MAX_PATH] = {0};
        if (!GetModuleFileNameW(nullptr, self, MAX_PATH)) {
            err = "could not locate the running executable";
            return false;
        }
        wchar_t tempDir[MAX_PATH] = {0};
        GetTempPathW(MAX_PATH, tempDir);
        fs::path helper = fs::path(tempDir) / "rosewire-update-helper.exe";
        if (!CopyFileW(self, helper.c_str(), FALSE)) {
            err = "could not create the update helper";
            return false;
        }
        std::wstring staged = fs::path(info.stagedPath).wstring();
        std::wstring target = fs::path(installPath_).wstring();
        std::wstring cmd = L"\"" + helper.wstring() + L"\" --apply-update \"" + staged +
                           L"\" \"" + target + L"\" " + std::to_wstring(GetCurrentProcessId());
        for (const auto& arg : restartArgs_) {
            std::wstring warg = fs::path(arg).wstring();
            cmd += L" \"" + warg + L"\"";
        }
        STARTUPINFOW si{};
        si.cb = sizeof si;
        PROCESS_INFORMATION pi{};
        std::vector<wchar_t> command(cmd.begin(), cmd.end());
        command.push_back(0);
        if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE,
                            CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
            err = "could not start the update helper";
            return false;
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return true;
    } catch (const std::exception& e) {
        err = std::string("could not start the update helper: ") + e.what();
        return false;
    }
#else
    try {
        fs::path target(installPath_);
        fs::path staged(info.stagedPath);
        fs::path backup = target;
        backup += ".old";
        std::error_code ec;
        fs::remove(backup, ec);
        fs::rename(target, backup, ec);
        if (ec) {
            err = "could not back up the current executable: " + ec.message();
            return false;
        }
        fs::rename(staged, target, ec);
        if (ec) {
            fs::rename(backup, target, ec);
            err = "could not install the update: " + ec.message();
            return false;
        }
        fs::permissions(target, fs::perms::owner_exec | fs::perms::owner_read |
                                    fs::perms::owner_write,
                        fs::perm_options::replace, ec);
        return true;
    } catch (const std::exception& e) {
        err = std::string("could not install the update: ") + e.what();
        return false;
    }
#endif
}

#ifdef _WIN32
int runWindowsUpdateHelper(const std::string& staged, const std::string& target,
                           int parentPid, const std::vector<std::string>& restartArgs) {
    HANDLE parent = OpenProcess(SYNCHRONIZE, FALSE, DWORD(parentPid));
    if (parent) {
        WaitForSingleObject(parent, 30000);
        CloseHandle(parent);
    }
    fs::path targetPath(target);
    fs::path backup = targetPath;
    backup += ".old";
    std::error_code ec;
    fs::remove(backup, ec);
    if (!MoveFileExW(targetPath.c_str(), backup.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        return 1;
    }
    if (!MoveFileExW(fs::path(staged).c_str(), targetPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        MoveFileExW(backup.c_str(), targetPath.c_str(), MOVEFILE_REPLACE_EXISTING);
        return 1;
    }
    std::wstring command = L"\"" + targetPath.wstring() + L"\"";
    for (const auto& arg : restartArgs) {
        std::wstring warg = fs::path(arg).wstring();
        command += L" \"" + warg + L"\"";
    }
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> commandLine(command.begin(), command.end());
    commandLine.push_back(0);
    if (!CreateProcessW(nullptr, commandLine.data(), nullptr, nullptr, FALSE, 0, nullptr,
                        nullptr, &si, &pi)) {
        MoveFileExW(backup.c_str(), targetPath.c_str(), MOVEFILE_REPLACE_EXISTING);
        return 1;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 0;
}
#endif

} // namespace rw
