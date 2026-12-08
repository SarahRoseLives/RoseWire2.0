#include "core/archive.h"
#include "core/crypto.h"
#include "core/fileshare.h"
#include "core/protocol.h"
#include "core/util.h"

#include <sodium.h>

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
    auto ha = sa.makeHello(a, "account-alice", "cert-alice");
    auto hb = sb.makeHello(b, "account-bob", "cert-bob");
    CHECK(ha.accountId == "account-alice");
    CHECK(hb.deviceCert == "cert-bob");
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

static std::string base64Url(const std::vector<uint8_t>& data) {
    size_t len = sodium_base64_encoded_len(data.size(),
                                           sodium_base64_VARIANT_URLSAFE_NO_PADDING);
    std::string out(len, '\0');
    sodium_bin2base64(out.data(), out.size(), data.data(), data.size(),
                      sodium_base64_VARIANT_URLSAFE_NO_PADDING);
    while (!out.empty() && out.back() == '\0') out.pop_back();
    return out;
}

static void putU64BE(std::vector<uint8_t>& out, uint64_t v) {
    for (int i = 0; i < 8; ++i) out.push_back(uint8_t((v >> (8 * (7 - i))) & 0xff));
}

static void testDeviceCertificate() {
    Identity server = Identity::generate();
    std::array<uint8_t, 16> accountId{}, deviceId{};
    Key32 accountKey{};
    auto a = randomBytes(16), d = randomBytes(16), k = randomBytes(32);
    std::memcpy(accountId.data(), a.data(), 16);
    std::memcpy(deviceId.data(), d.data(), 16);
    std::memcpy(accountKey.data(), k.data(), 32);
    std::string handle = "alice";
    uint64_t issued = uint64_t(std::time(nullptr));
    uint64_t expires = issued + 3600;

    std::vector<uint8_t> body = {'R', 'W', 'C', '2'};
    body.insert(body.end(), accountId.begin(), accountId.end());
    body.insert(body.end(), deviceId.begin(), deviceId.end());
    body.insert(body.end(), accountKey.begin(), accountKey.end());
    body.push_back(1);
    putU64BE(body, issued);
    putU64BE(body, expires);
    body.push_back(uint8_t(handle.size() >> 8));
    body.push_back(uint8_t(handle.size() & 0xff));
    body.insert(body.end(), handle.begin(), handle.end());
    auto sig = server.sign(body);
    body.insert(body.end(), sig.begin(), sig.end());
    auto encoded = base64Url(body);
    auto cert = verifyDeviceCertificate(encoded, server.pk);
    CHECK(cert.has_value());
    if (cert) {
        CHECK(cert->handle == handle);
        CHECK(cert->status == 1);
        CHECK(cert->accountId == "00000000-0000-0000-0000-000000000000" ||
              cert->accountId.size() == 36);
        CHECK(std::memcmp(cert->devicePub.data(), accountKey.data(), 32) == 0);
        HandshakeHello hello;
        hello.idPk = accountKey;
        hello.accountId = cert->accountId;
        hello.deviceCert = encoded;
        auto peer = verifyPeerAccount(hello, server.pk);
        CHECK(peer.has_value());
        if (peer) CHECK(peer->handle == handle);
        hello.accountId = "different-account";
        CHECK(!verifyPeerAccount(hello, server.pk).has_value());
    }

    // Tampering with the handle must invalidate the signature.
    body[87] ^= 1;
    CHECK(!verifyDeviceCertificate(base64Url(body), server.pk).has_value());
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
    testDeviceCertificate();
    testFiles();
    if (failures == 0) {
        std::printf("selftest: all checks passed\n");
        return 0;
    }
    std::printf("selftest: %d failure(s)\n", failures);
    return 1;
}
