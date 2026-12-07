#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace rw {

std::string hexEncode(const uint8_t* p, size_t n);
std::string hexEncode(const std::vector<uint8_t>& v);
std::vector<uint8_t> hexDecode(const std::string& s);
std::string shortId(const std::string& hex, size_t head = 4, size_t tail = 4);

std::string humanBytes(uint64_t n);
std::string humanRate(double bytesPerSec);
std::string formatClock();      // HH:MM
std::string formatTimestamp();  // HH:MM:SS
uint64_t nowMs();
std::string sanitizeFilename(const std::string& name);
std::string expandHome(const std::string& path);
std::string randomHex(size_t bytes);

void logInfo(const char* fmt, ...);
void logWarn(const char* fmt, ...);
void logError(const char* fmt, ...);
void setLogPrefix(const std::string& prefix);
void setLogQuiet(bool quiet);

} // namespace rw
