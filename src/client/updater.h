#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace rw {

struct UpdateInfo {
    std::string version;
    std::string notes;
    std::string url;
    std::string sha256;
    uint64_t size = 0;
    std::string stagedPath;
};

enum class UpdateState { Idle, Checking, Available, Downloading, Ready, Error };

class Updater {
public:
    Updater(std::string installPath, std::string configDir,
            std::vector<std::string> restartArgs = {});
    ~Updater();

    void checkAsync();
    void downloadAsync();
    void dismissError();

    UpdateState state() const { return state_.load(); }
    UpdateInfo info() const;
    std::string error() const;
    uint64_t downloaded() const { return downloaded_.load(); }
    uint64_t total() const { return total_.load(); }
    bool applyAndRestart(std::string& err);

private:
    void checkWorker();
    void downloadWorker();
    void setError(const std::string& message);
    bool fetchUrl(const std::string& url, std::string& body, std::string& err);
    static bool isNewerVersion(const std::string& candidate, const std::string& current);
    static int compareVersion(const std::string& a, const std::string& b);

    std::string installPath_;
    std::string configDir_;
    std::vector<std::string> restartArgs_;
    std::atomic<UpdateState> state_{UpdateState::Idle};
    std::atomic<uint64_t> downloaded_{0};
    std::atomic<uint64_t> total_{0};
    mutable std::mutex mu_;
    UpdateInfo info_;
    std::string error_;
    std::thread checkThread_;
    std::thread downloadThread_;
};

#ifdef _WIN32
int runWindowsUpdateHelper(const std::string& staged, const std::string& target,
                           int parentPid, const std::vector<std::string>& restartArgs);
#endif

} // namespace rw
