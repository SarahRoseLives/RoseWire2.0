#include "core/fileshare.h"
#include "core/crypto.h"
#include "core/util.h"

#include <sodium.h>

#include <algorithm>
#include <fstream>

namespace fs = std::filesystem;

namespace rw {

size_t SharedIndex::scan(const std::string& rootPath) {
    root = rootPath;
    files.clear();
    byId.clear();
    totalBytes = 0;
    lastScanMs = nowMs();

    std::error_code ec;
    if (!fs::exists(root, ec) || !fs::is_directory(root, ec)) {
        fs::create_directories(root, ec);
        return 0;
    }

    std::vector<FileEntry> found;
    fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
    fs::recursive_directory_iterator end;
    for (; it != end && !ec; it.increment(ec)) {
        if (found.size() >= 100000) break;
        const fs::directory_entry& de = *it;
        std::error_code fec;
        if (!de.is_regular_file(fec) || fec) continue;

        fs::path rel = fs::relative(de.path(), root, fec);
        if (fec) continue;
        std::string relStr = rel.generic_string();
        if (relStr.empty()) continue;
        if (relStr.find("/.") != std::string::npos || relStr.rfind(".", 0) == 0) {
            // Skip hidden files and directories.
            continue;
        }

        FileEntry e;
        auto h = hashBlob(reinterpret_cast<const uint8_t*>(relStr.data()), relStr.size());
        std::copy(h.begin(), h.begin() + 32, e.id.begin());
        fs::path parent = rel.parent_path();
        e.folder = (parent.empty() || parent == ".") ? std::string() : parent.generic_string();
        e.name = rel.filename().string();
        e.size = uint64_t(de.file_size(fec));
        if (fec) e.size = 0;
        found.push_back(std::move(e));
    }

    std::sort(found.begin(), found.end(), [](const FileEntry& a, const FileEntry& b) {
        if (a.folder != b.folder) return a.folder < b.folder;
        return a.name < b.name;
    });

    for (size_t i = 0; i < found.size(); ++i) {
        totalBytes += found[i].size;
        byId[hexEncode(found[i].id.data(), 32)] = i;
    }
    files = std::move(found);
    lastScanMs = nowMs();
    return files.size();
}

const FileEntry* SharedIndex::find(const std::string& idHex) const {
    auto it = byId.find(idHex);
    if (it == byId.end()) return nullptr;
    return &files[it->second];
}

fs::path SharedIndex::pathOf(const FileEntry& f) const {
    fs::path p = root;
    if (!f.folder.empty()) p /= f.folder;
    p /= f.name;
    return p;
}

const FileEntry* SharedIndex::findByName(const std::string& folder, const std::string& name) const {
    for (const auto& f : files) {
        if (f.name == name && f.folder == folder) return &f;
    }
    return nullptr;
}

std::vector<uint8_t> hashFile(const fs::path& path, std::string& err) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        err = "cannot open " + path.string();
        return {};
    }
    cryptoInit();
    crypto_generichash_state st;
    crypto_generichash_init(&st, nullptr, 0, crypto_generichash_BYTES);
    std::vector<char> buf(256 * 1024);
    while (in) {
        in.read(buf.data(), buf.size());
        std::streamsize got = in.gcount();
        if (got > 0) {
            crypto_generichash_update(&st, reinterpret_cast<const unsigned char*>(buf.data()),
                                      size_t(got));
        }
    }
    std::vector<uint8_t> out(crypto_generichash_BYTES);
    crypto_generichash_final(&st, out.data(), out.size());
    return out;
}

bool readFileChunk(const fs::path& path, uint64_t offset, size_t size, std::vector<uint8_t>& out,
                   std::string& err) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        err = "cannot open file";
        return false;
    }
    in.seekg(std::streamoff(offset), std::ios::beg);
    if (!in) {
        err = "seek failed";
        return false;
    }
    out.resize(size);
    in.read(reinterpret_cast<char*>(out.data()), std::streamsize(size));
    std::streamsize got = in.gcount();
    if (got < 0) got = 0;
    out.resize(size_t(got));
    return true;
}

bool writeFileChunk(const fs::path& path, uint64_t offset, const std::vector<uint8_t>& data,
                    std::string& err) {
    std::ofstream out(path, std::ios::binary | std::ios::in | std::ios::out);
    if (!out) {
        // File does not exist yet.
        out.open(path, std::ios::binary | std::ios::out | std::ios::trunc);
        if (!out) {
            err = "cannot create download file";
            return false;
        }
    }
    out.seekp(std::streamoff(offset), std::ios::beg);
    if (!out) {
        err = "seek failed";
        return false;
    }
    out.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
    if (!out) {
        err = "write failed";
        return false;
    }
    return true;
}

bool ensureDirectory(const fs::path& p) {
    std::error_code ec;
    if (fs::exists(p, ec)) return fs::is_directory(p, ec);
    return fs::create_directories(p, ec);
}

std::string uniqueDownloadPath(const fs::path& dir, const std::string& name) {
    fs::path base(name);
    std::string stem = base.stem().string();
    std::string ext = base.extension().string();
    fs::path candidate = dir / base;
    std::error_code ec;
    int n = 1;
    while (fs::exists(candidate, ec)) {
        candidate = dir / (stem + " (" + std::to_string(n) + ")" + ext);
        ++n;
    }
    return candidate.string();
}

} // namespace rw
