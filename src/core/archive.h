#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace rw {

// Simple little-endian binary serialization used for every wire message.
class Writer {
public:
    void u8(uint8_t v) { buf_.push_back(v); }
    void u16(uint16_t v) {
        buf_.push_back(uint8_t(v & 0xff));
        buf_.push_back(uint8_t((v >> 8) & 0xff));
    }
    void u32(uint32_t v) {
        for (int i = 0; i < 4; ++i) buf_.push_back(uint8_t((v >> (8 * i)) & 0xff));
    }
    void u64(uint64_t v) {
        for (int i = 0; i < 8; ++i) buf_.push_back(uint8_t((v >> (8 * i)) & 0xff));
    }
    void i32(int32_t v) { u32(uint32_t(v)); }
    void b(bool v) { u8(v ? 1 : 0); }
    void str(const std::string& s) {
        u32(uint32_t(s.size()));
        raw(s.data(), s.size());
    }
    void bytes(const std::vector<uint8_t>& v) { blk(v.data(), v.size()); }
    void blk(const void* p, size_t n) {
        u32(uint32_t(n));
        raw(p, n);
    }
    void raw(const void* p, size_t n) {
        const auto* b = static_cast<const uint8_t*>(p);
        buf_.insert(buf_.end(), b, b + n);
    }

    const std::vector<uint8_t>& data() const { return buf_; }
    std::vector<uint8_t> take() { return std::move(buf_); }
    size_t size() const { return buf_.size(); }

private:
    std::vector<uint8_t> buf_;
};

class Reader {
public:
    Reader(const void* p, size_t n) : p_(static_cast<const uint8_t*>(p)), n_(n) {}
    explicit Reader(const std::vector<uint8_t>& v) : Reader(v.data(), v.size()) {}

    bool ok() const { return ok_; }
    bool exhausted() const { return off_ >= n_; }
    size_t remaining() const { return ok_ ? n_ - off_ : 0; }

    uint8_t u8() {
        if (!need(1)) return 0;
        return p_[off_++];
    }
    uint16_t u16() {
        if (!need(2)) return 0;
        uint16_t v = uint16_t(p_[off_]) | uint16_t(p_[off_ + 1] << 8);
        off_ += 2;
        return v;
    }
    uint32_t u32() {
        if (!need(4)) return 0;
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) v |= uint32_t(p_[off_ + i]) << (8 * i);
        off_ += 4;
        return v;
    }
    uint64_t u64() {
        if (!need(8)) return 0;
        uint64_t v = 0;
        for (int i = 0; i < 8; ++i) v |= uint64_t(p_[off_ + i]) << (8 * i);
        off_ += 8;
        return v;
    }
    int32_t i32() { return int32_t(u32()); }
    bool b() { return u8() != 0; }

    std::string str() {
        uint32_t n = u32();
        if (!ok_ || n > maxBlob || !need(n)) return {};
        std::string s(reinterpret_cast<const char*>(p_ + off_), n);
        off_ += n;
        return s;
    }
    std::vector<uint8_t> bytes() {
        uint32_t n = u32();
        if (!ok_ || n > maxBlob || !need(n)) return {};
        std::vector<uint8_t> v(p_ + off_, p_ + off_ + n);
        off_ += n;
        return v;
    }
    // Copy a block without a length prefix.
    std::vector<uint8_t> take(size_t n) {
        if (!need(n)) return {};
        std::vector<uint8_t> v(p_ + off_, p_ + off_ + n);
        off_ += n;
        return v;
    }
    const uint8_t* takePtr(size_t n) {
        if (!need(n)) return nullptr;
        const uint8_t* q = p_ + off_;
        off_ += n;
        return q;
    }

    void skip(size_t n) { if (need(n)) off_ += n; }

private:
    bool need(size_t n) {
        if (!ok_ || off_ + n > n_) { ok_ = false; return false; }
        return true;
    }

    static constexpr uint32_t maxBlob = 64u * 1024u * 1024u;
    const uint8_t* p_ = nullptr;
    size_t n_ = 0;
    size_t off_ = 0;
    bool ok_ = true;
};

} // namespace rw
