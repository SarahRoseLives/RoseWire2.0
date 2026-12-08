#pragma once

#include "core/crypto.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace rw {

class HostedRoomClient {
public:
    enum class EventType { State, Closed, Error, Chat };

    struct Member {
        std::string accountId;
        std::string deviceId;
        std::string handle;
        std::string senderId;
    };

    struct Event {
        EventType type = EventType::Error;
        std::string mode;
        uint64_t sequence = 0;
        uint64_t epoch = 0;
        std::string salt;
        int online = 0;
        std::vector<Member> members;
        std::string error;
        std::string id;
        std::string senderId;
        std::string senderName;
        uint64_t ts = 0;
        uint64_t chatEpoch = 0;
        std::string chatSalt;
        std::vector<uint8_t> sealed;
    };

    HostedRoomClient(std::string baseUrl, std::string channelId, Identity identity,
                     std::string accountId, std::string deviceId, std::string deviceCert,
                     std::string manifestHex);
    ~HostedRoomClient();

    HostedRoomClient(const HostedRoomClient&) = delete;
    HostedRoomClient& operator=(const HostedRoomClient&) = delete;

    bool start(std::string& err);
    void stop();
    bool ready() const;
    bool sendChat(const std::string& id, uint64_t ts, const std::vector<uint8_t>& sealed,
                  uint64_t epoch, const std::string& salt);
    std::vector<Event> drainEvents();

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace rw
