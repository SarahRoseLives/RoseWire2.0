#include "client/account.h"
#include "client/hosted_room.h"
#include "core/channel.h"
#include "core/crypto.h"
#include "core/util.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <thread>
#include <vector>

using namespace rw;
namespace fs = std::filesystem;

static bool waitReady(HostedRoomClient& room, std::string& error,
                      std::string& mode, uint64_t& epoch, std::string& salt) {
    auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < end) {
        for (auto& ev : room.drainEvents()) {
            if (ev.type == HostedRoomClient::EventType::State) {
                mode = ev.mode;
                epoch = ev.epoch;
                salt = ev.salt;
                return true;
            }
            if (ev.type == HostedRoomClient::EventType::Error ||
                ev.type == HostedRoomClient::EventType::Closed) {
                error = ev.error;
                return false;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
    error = "hosted room ready timeout";
    return false;
}

int main() {
    const char* envUrl = std::getenv("ROSEWIRE_ACCOUNT_URL");
    std::string accountUrl = envUrl ? envUrl : "http://127.0.0.1:8080";
    std::string dir = (fs::temp_directory_path() / ("rosewire-hostedtest-" + randomHex(5))).string();
    fs::create_directories(dir);
    cryptoInit();
    Identity identity = Identity::generate();
    std::string handle = "hosted_" + randomHex(4);
    AccountClient account(accountUrl, dir);
    std::string err;
    if (!account.registerAccount(handle, "correct horse battery", identity, err)) {
        std::fprintf(stderr, "register: %s\n", err.c_str());
        return 1;
    }
    std::string base = accountUrl;
    if (base.rfind("https://", 0) == 0) base = "wss://" + base.substr(8);
    else if (base.rfind("http://", 0) == 0) base = "ws://" + base.substr(7);
    if (!base.empty() && base.back() == '/') base.pop_back();
    base += "/v2/rooms";
    std::string channel = hexEncode(randomBytes(32));
    ChannelManifest manifest;
    manifest.id = channelKeyFromHex(channel);
    manifest.name = "hosted-test";
    manifest.topic = "test";
    manifest.isPrivate = false;
    manifest.creator = identity.pk;
    manifest.admins.push_back(identity.pk);
    manifest.createdAt = nowMs();
    signChannelManifest(manifest, identity);
    HostedRoomClient room(base, channel, identity, account.info().accountId,
                          account.info().deviceId, account.info().deviceCert,
                          hexEncode(encodeChannelManifest(manifest)));
    if (!room.start(err)) {
        std::fprintf(stderr, "start: %s\n", err.c_str());
        return 1;
    }
    std::string mode;
    uint64_t epoch = 0;
    std::string salt;
    if (!waitReady(room, err, mode, epoch, salt)) {
        std::fprintf(stderr, "ready: %s\n", err.c_str());
        return 1;
    }
    std::vector<RoomMember> members;
    std::string myRole;
    if (!account.listRoomMembers(channel, members, myRole, err)) {
        std::fprintf(stderr, "room member list: %s\n", err.c_str());
        room.stop();
        return 1;
    }
    if (myRole != "owner" || members.empty()) {
        std::fprintf(stderr, "expected owner role, got %s (%zu members)\n",
                     myRole.c_str(), members.size());
        room.stop();
        return 1;
    }
    if (mode != "hosted") {
        std::printf("HOSTED ROOM AUTH OK (server mode=%s, owner=%s, members=%zu)\n",
                    mode.c_str(), myRole.c_str(), members.size());
        room.stop();
        return 0;
    }
    std::vector<uint8_t> sealed = {0xde, 0xad, 0xbe, 0xef};
    if (!room.sendChat("hosted-test-message", nowMs(), sealed, epoch, salt)) {
        std::fprintf(stderr, "sendChat failed\n");
        return 1;
    }
    auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < end) {
        for (auto& ev : room.drainEvents()) {
            if (ev.type == HostedRoomClient::EventType::Chat && ev.id == "hosted-test-message" &&
                ev.sealed == sealed) {
                std::printf("HOSTED ROOM TEST OK\n");
                room.stop();
                return 0;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
    std::fprintf(stderr, "did not receive hosted chat echo\n");
    room.stop();
    return 1;
}
