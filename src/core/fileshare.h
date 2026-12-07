#pragma once
#include "core/protocol.h"

#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

namespace rw {

struct SharedIndex {
    std::string root;
    std::vector<FileEntry> files;
    std::unordered_map<std::string, size_t> byId;
    uint64_t totalBytes = 0;
    uint64_t lastScanMs = 0;

    // Recursively index `root`. Returns number of files found.
    size_t scan(const std::string& rootPath);
    const FileEntry* find(const std::string& idHex) const;
    std::filesystem::path pathOf(const FileEntry& f) const;
    const FileEntry* findByName(const std::string& folder, const std::string& name) const;
};

std::vector<uint8_t> hashFile(const std::filesystem::path& path, std::string& err);
bool readFileChunk(const std::filesystem::path& path, uint64_t offset, size_t size,
                   std::vector<uint8_t>& out, std::string& err);
bool writeFileChunk(const std::filesystem::path& path, uint64_t offset,
                    const std::vector<uint8_t>& data, std::string& err);
bool ensureDirectory(const std::filesystem::path& p);
std::string uniqueDownloadPath(const std::filesystem::path& dir, const std::string& name);

} // namespace rw
