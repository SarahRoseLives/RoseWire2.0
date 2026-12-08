#pragma once

#include "core/crypto.h"

#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace rw {

class HostedRoomClient {
public:
    enum class EventType { Ready, Closed, Error, Chat, Presence };

    struct Event {
        EventType type = EventType::Error;
        int online = 0;
        std::string error;
        std::string id;
        std::string senderId;
        std::string senderName;
        uint64_t ts = 0;
        std::vector<uint8_t> sealed;
    };

    HostedRoomClient(std::string baseUrl, std::string channelId, Identity identity,
                     std::string accountId, std::string deviceId, std::string deviceCert);
    ~HostedRoomClient();

    HostedRoomClient(const HostedRoomClient&) = delete;
    HostedRoomClient& operator=(const HostedRoomClient&) = delete;

    bool start(std::string& err);
    void stop();
    bool ready() const;
    bool sendChat(const std::string& id, uint64_t ts, const std::vector<uint8_t>& sealed);
    std::vector<Event> drainEvents();

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace rw
