#include "core/archive.h"
#include "core/crypto.h"
#include "core/fileshare.h"
#include "core/protocol.h"
#include "core/util.h"

#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>

using namespace rw;

static int failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::printf("FAIL: %s (%s:%d)\n", #cond, __FILE__, __LINE__); ++failures; } } while (0)

static void testArchive() {
    Writer w;
    w.u8(0x12);
    w.u16(0xBEEF);
    w.u32(0xDEADBEEF);
    w.u64(0x0123456789ABCDEFull);
    w.str("hello world");
    w.bytes({1, 2, 3, 4, 5});
    Reader r(w.data());
    CHECK(r.u8() == 0x12);
    CHECK(r.u16() == 0xBEEF);
    CHECK(r.u32() == 0xDEADBEEF);
    CHECK(r.u64() == 0x0123456789ABCDEFull);
    CHECK(r.str() == "hello world");
    auto b = r.bytes();
    CHECK(b.size() == 5 && b[4] == 5);
    CHECK(r.ok());
}

static void testFrame() {
    Writer p = message(Msg::Chat);
    p.str("#lobby");
    auto framed = makeFrame(p.data());
    FrameParser fp;
    fp.append(framed.data(), 2);
    CHECK(!fp.next().has_value());
    fp.append(framed.data() + 2, framed.size() - 2);
    auto out = fp.next();
    CHECK(out.has_value());
    Reader r(*out);
    CHECK(r.u16() == uint16_t(Msg::Chat));
    CHECK(r.str() == "#lobby");
    CHECK(!fp.next().has_value());
}

static void testCrypto() {
    Identity a = Identity::generate();
    Identity b = Identity::generate();
    a.nickname = "alice";
    b.nickname = "bob";

    SecureSession sa, sb;
    auto ha = sa.makeHello(a);
    auto hb = sb.makeHello(b);
    CHECK(sa.acceptHello(hb));
    CHECK(sb.acceptHello(ha));
    CHECK(sa.ready() && sb.ready());
    CHECK(sa.peerIdHex() == b.idHex());
    CHECK(sb.peerIdHex() == a.idHex());

    std::vector<uint8_t> msg = {'h', 'i', ' ', 'r', 'o', 's', 'e'};
    auto ct = sa.seal(msg);
    auto pt = sb.open(ct);
    CHECK(pt.has_value());
    CHECK(*pt == msg);

    auto ct2 = sb.seal({9, 8, 7});
    auto pt2 = sa.open(ct2);
    CHECK(pt2.has_value());
    CHECK((*pt2)[0] == 9);

    // Tampering must fail.
    auto bad = ct;
    bad.back() ^= 0xff;
    CHECK(!sb.open(bad).has_value());
}

static void testFiles() {
    namespace fs = std::filesystem;
    fs::path root = fs::temp_directory_path() / ("rosewire_selftest_" + randomHex(4));
    fs::create_directories(root / "sub");
    {
        std::ofstream f(root / "sub" / "note.txt", std::ios::binary);
        f << "hello rosewire";
    }
    SharedIndex idx;
    idx.scan(root.string());
    CHECK(idx.files.size() == 1);
    CHECK(idx.files[0].folder == "sub");
    CHECK(idx.files[0].name == "note.txt");
    CHECK(idx.files[0].size == 14);
    CHECK(idx.find(hexEncode(idx.files[0].id.data(), 32)) != nullptr);
    std::string err;
    auto h = hashFile(root / "sub" / "note.txt", err);
    CHECK(h.size() == 32);
    fs::remove_all(root);
}

int main() {
    setLogQuiet(true);
    cryptoInit();
    testArchive();
    testFrame();
    testCrypto();
    testFiles();
    if (failures == 0) {
        std::printf("selftest: all checks passed\n");
        return 0;
    }
    std::printf("selftest: %d failure(s)\n", failures);
    return 1;
}
