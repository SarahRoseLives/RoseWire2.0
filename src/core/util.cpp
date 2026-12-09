#include "core/util.h"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/time.h>
#include <unistd.h>
#endif

#include <chrono>
#include <random>

namespace rw {

std::string hexEncode(const uint8_t* p, size_t n) {
    static const char* digits = "0123456789abcdef";
    std::string out;
    out.reserve(n * 2);
    for (size_t i = 0; i < n; ++i) {
        out.push_back(digits[p[i] >> 4]);
        out.push_back(digits[p[i] & 0x0f]);
    }
    return out;
}
std::string hexEncode(const std::vector<uint8_t>& v) { return hexEncode(v.data(), v.size()); }

std::vector<uint8_t> hexDecode(const std::string& s) {
    auto val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::vector<uint8_t> out;
    out.reserve(s.size() / 2);
    int hi = -1;
    for (char c : s) {
        int v = val(c);
        if (v < 0) continue;
        if (hi < 0) hi = v;
        else { out.push_back(uint8_t((hi << 4) | v)); hi = -1; }
    }
    return out;
}

std::string shortId(const std::string& hex, size_t head, size_t tail) {
    if (hex.size() <= head + tail + 2) return hex;
    return hex.substr(0, head) + ".." + hex.substr(hex.size() - tail);
}

std::string humanBytes(uint64_t n) {
    static const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    double v = double(n);
    int u = 0;
    while (v >= 1024.0 && u < 4) { v /= 1024.0; ++u; }
    char buf[64];
    if (u == 0) std::snprintf(buf, sizeof buf, "%llu B", (unsigned long long)n);
    else std::snprintf(buf, sizeof buf, "%.1f %s", v, units[u]);
    return buf;
}

std::string humanRate(double bytesPerSec) {
    return humanBytes(uint64_t(bytesPerSec)) + "/s";
}

std::string formatClock() {
    time_t t = time(nullptr);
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

std::string formatTimestamp() {
    time_t t = time(nullptr);
    struct tm tmv;
#ifdef _WIN32
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    char buf[16];
    std::strftime(buf, sizeof buf, "%H:%M:%S", &tmv);
    return buf;
}

uint64_t nowMs() {
    using namespace std::chrono;
    return uint64_t(duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

std::string sanitizeFilename(const std::string& name) {
    std::string out;
    out.reserve(name.size());
    for (char c : name) {
        if (c == '/' || c == '\\' || c == ':' || c == '\0') out.push_back('_');
        else out.push_back(c);
    }
    if (out.empty() || out == "." || out == "..") out = "unnamed";
    return out;
}

std::string expandHome(const std::string& path) {
    if (path.empty() || path[0] != '~') return path;
#ifdef _WIN32
    const char* home = getenv("USERPROFILE");
#else
    const char* home = getenv("HOME");
#endif
    if (!home) return path;
    if (path.size() == 1) return home;
    if (path[1] == '/' || path[1] == '\\')
        return std::string(home) + path.substr(1);
    return path;
}

std::string randomHex(size_t bytes) {
    std::vector<uint8_t> v(bytes);
#ifdef _WIN32
    std::random_device rd;
    for (auto& b : v) b = uint8_t(rd());
#else
    FILE* f = fopen("/dev/urandom", "rb");
    if (f) {
        size_t got = fread(v.data(), 1, v.size(), f);
        fclose(f);
        if (got != v.size()) v.assign(v.size(), 0);
    } else {
        for (auto& b : v) b = uint8_t(rand());
    }
#endif
    return hexEncode(v);
}

namespace {
std::atomic<bool> gQuiet{false};
std::mutex gLogMutex;
std::string gPrefix;

void vlog(const char* level, const char* fmt, va_list ap) {
    if (gQuiet.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lk(gLogMutex);
    char msg[2048];
    vsnprintf(msg, sizeof msg, fmt, ap);
    fprintf(stderr, "[%s] %s%s%s\n", formatTimestamp().c_str(),
            gPrefix.empty() ? "" : gPrefix.c_str(), gPrefix.empty() ? "" : " ",
            msg);
    fflush(stderr);
    (void)level;
}
} // namespace

void logInfo(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vlog("info", fmt, ap);
    va_end(ap);
}
void logWarn(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vlog("warn", fmt, ap);
    va_end(ap);
}
void logError(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vlog("error", fmt, ap);
    va_end(ap);
}
void setLogPrefix(const std::string& prefix) {
    std::lock_guard<std::mutex> lk(gLogMutex);
    gPrefix = prefix;
}
void setLogQuiet(bool quiet) { gQuiet.store(quiet); }

} // namespace rw
