#include "core/protocol.h"
#include "core/util.h"

#include <cstring>

namespace rw {

std::vector<uint8_t> makeFrame(const std::vector<uint8_t>& payload) {
    Writer w;
    w.u32(uint32_t(payload.size()));
    w.raw(payload.data(), payload.size());
    return w.take();
}

Writer message(Msg type) {
    Writer w;
    w.u16(uint16_t(type));
    return w;
}

Key32 readKey32(Reader& r) {
    Key32 k{};
    const uint8_t* p = r.takePtr(32);
    if (p) std::memcpy(k.data(), p, 32);
    return k;
}

void writeKey32(Writer& w, const Key32& k) { w.raw(k.data(), k.size()); }

void writePeer(Writer& w, const PeerInfo& p) {
    auto id = hexDecode(p.id);
    id.resize(32, 0);
    w.raw(id.data(), 32);
    w.str(p.nickname);
    w.str(p.host);
    w.u16(p.port);
    w.b(p.relayCapable);
    w.b(p.online);
    w.u64(p.lastSeen);
}

bool readPeer(Reader& r, PeerInfo& p) {
    const uint8_t* idp = r.takePtr(32);
    if (!idp) return false;
    p.id = hexEncode(idp, 32);
    p.nickname = r.str();
    p.host = r.str();
    p.port = r.u16();
    p.relayCapable = r.b();
    p.online = r.b();
    p.lastSeen = r.u64();
    return r.ok();
}

void writeFileEntry(Writer& w, const FileEntry& f) {
    writeKey32(w, f.id);
    w.str(f.folder);
    w.str(f.name);
    w.u64(f.size);
}

bool readFileEntry(Reader& r, FileEntry& f) {
    const uint8_t* idp = r.takePtr(32);
    if (!idp) return false;
    std::memcpy(f.id.data(), idp, 32);
    f.folder = r.str();
    f.name = r.str();
    f.size = r.u64();
    if (f.folder.size() > 512 || f.name.size() > 512) return false;
    return r.ok();
}

std::optional<std::vector<uint8_t>> FrameParser::next() {
    if (error_) return std::nullopt;
    if (buf_.size() - offset_ < 4) {
        maybeCompact();
        return std::nullopt;
    }
    const uint8_t* p = buf_.data() + offset_;
    uint32_t len = uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) |
                   (uint32_t(p[3]) << 24);
    if (len > kMaxFrame) {
        error_ = true;
        return std::nullopt;
    }
    if (buf_.size() - offset_ < size_t(4) + len) {
        maybeCompact();
        return std::nullopt;
    }
    std::vector<uint8_t> out(p + 4, p + 4 + len);
    offset_ += 4 + len;
    maybeCompact();
    return out;
}

void FrameParser::maybeCompact() {
    if (offset_ == 0) return;
    if (offset_ == buf_.size()) {
        buf_.clear();
        offset_ = 0;
    } else if (offset_ > 64 * 1024 && offset_ * 2 > buf_.size()) {
        buf_.erase(buf_.begin(), buf_.begin() + offset_);
        offset_ = 0;
    }
}

} // namespace rw
