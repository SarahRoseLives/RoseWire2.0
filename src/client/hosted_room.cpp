#include "client/hosted_room.h"
#include "core/util.h"

#include <nlohmann/json.hpp>
#include <rtc/rtc.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <deque>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

using json = nlohmann::json;

namespace rw {

struct HostedRoomClient::Impl {
    std::string baseUrl;
    std::string channelId;
    Identity identity;
    std::string accountId;
    std::string deviceId;
    std::string deviceCert;
    std::string manifestHex;
    std::shared_ptr<rtc::WebSocket> ws;
    std::atomic<bool> ready{false};
    std::atomic<bool> stopped{false};
    std::mutex mu;
    std::mutex sendMu;
    std::deque<HostedRoomClient::Event> events;

    void push(HostedRoomClient::Event ev) {
        std::lock_guard<std::mutex> lk(mu);
        events.push_back(std::move(ev));
        while (events.size() > 2000) events.pop_front();
    }

    bool sendJson(const json& j) {
        std::lock_guard<std::mutex> lk(sendMu);
        if (!ws || !ws->isOpen()) return false;
        try {
            return ws->send(j.dump());
        } catch (...) {
            return false;
        }
    }
};

HostedRoomClient::HostedRoomClient(std::string baseUrl, std::string channelId,
                                   Identity identity, std::string accountId,
                                   std::string deviceId, std::string deviceCert,
                                   std::string manifestHex)
    : impl_(std::make_shared<Impl>()) {
    impl_->baseUrl = std::move(baseUrl);
    while (!impl_->baseUrl.empty() && impl_->baseUrl.back() == '/') impl_->baseUrl.pop_back();
    impl_->channelId = std::move(channelId);
    impl_->identity = std::move(identity);
    impl_->accountId = std::move(accountId);
    impl_->deviceId = std::move(deviceId);
    impl_->deviceCert = std::move(deviceCert);
    impl_->manifestHex = std::move(manifestHex);
}

HostedRoomClient::~HostedRoomClient() { stop(); }

bool HostedRoomClient::start(std::string& err) {
    auto impl = impl_;
    try {
        rtc::WebSocket::Configuration cfg;
        cfg.connectionTimeout = std::chrono::milliseconds(10000);
        cfg.pingInterval = std::chrono::milliseconds(20000);
        cfg.maxMessageSize = 512 * 1024;
        impl->ws = std::make_shared<rtc::WebSocket>(cfg);
        impl->ws->onOpen([impl] {});
        impl->ws->onMessage([impl](rtc::message_variant data) {
            auto* text = std::get_if<std::string>(&data);
            if (!text) return;
            try {
                auto j = json::parse(*text);
                std::string type = j.value("type", "");
                if (type == "challenge") {
                    std::string challengeHex = j.value("challenge", "");
                    auto challenge = hexDecode(challengeHex);
                    json auth = {
                        {"type", "auth"},
                        {"account_id", impl->accountId},
                        {"device_id", impl->deviceId},
                        {"device_cert", impl->deviceCert},
                        {"device_public_key", impl->identity.idHex()},
                        {"manifest", impl->manifestHex},
                        {"signature", hexEncode(impl->identity.sign(challenge))},
                    };
                    impl->sendJson(auth);
                } else if (type == "room_state") {
                    impl->ready.store(true);
                    HostedRoomClient::Event ev;
                    ev.type = EventType::State;
                    ev.mode = j.value("mode", "p2p");
                    ev.sequence = j.value("sequence", uint64_t(0));
                    ev.epoch = j.value("epoch", uint64_t(0));
                    ev.salt = j.value("salt", "");
                    ev.online = j.value("online", 0);
                    if (j.contains("members") && j["members"].is_array()) {
                        for (const auto& m : j["members"]) {
                            Member member;
                            member.accountId = m.value("account_id", "");
                            member.deviceId = m.value("device_id", "");
                            member.handle = m.value("handle", "");
                            member.senderId = m.value("sender_id", "");
                            ev.members.push_back(std::move(member));
                        }
                    }
                    impl->push(std::move(ev));
                } else if (type == "chat") {
                    HostedRoomClient::Event ev;
                    ev.type = EventType::Chat;
                    ev.id = j.value("id", "");
                    ev.senderId = j.value("sender_id", "");
                    ev.senderName = j.value("sender", "");
                    ev.ts = j.value("ts", uint64_t(0));
                    ev.chatEpoch = j.value("epoch", uint64_t(0));
                    ev.chatSalt = j.value("salt", "");
                    ev.sealed = hexDecode(j.value("cipher", ""));
                    if (!ev.id.empty() && !ev.sealed.empty()) impl->push(std::move(ev));
                } else if (type == "auth_error") {
                    impl->ready.store(false);
                    HostedRoomClient::Event ev;
                    ev.type = EventType::Error;
                    ev.error = j.value("error", "hosted room authentication failed");
                    impl->push(std::move(ev));
                }
            } catch (...) {
            }
        });
        impl->ws->onClosed([impl] {
            try {
                impl->ready.store(false);
                if (impl->stopped.load()) return;
                HostedRoomClient::Event ev;
                ev.type = EventType::Closed;
                ev.error = "hosted room disconnected";
                impl->push(std::move(ev));
            } catch (...) {
            }
        });
        impl->ws->onError([impl](std::string error) {
            try {
                impl->ready.store(false);
                if (impl->stopped.load()) return;
                HostedRoomClient::Event ev;
                ev.type = EventType::Error;
                ev.error = std::move(error);
                impl->push(std::move(ev));
            } catch (...) {
            }
        });
        impl->ws->open(impl->baseUrl + "/" + impl->channelId + "/ws");
        return true;
    } catch (const std::exception& e) {
        err = std::string("hosted room connection failed: ") + e.what();
        return false;
    }
}

void HostedRoomClient::stop() {
    if (!impl_) return;
    impl_->stopped.store(true);
    impl_->ready.store(false);
    std::shared_ptr<rtc::WebSocket> ws;
    {
        std::lock_guard<std::mutex> lk(impl_->sendMu);
        ws = impl_->ws;
        impl_->ws.reset();
    }
    if (ws) {
        try {
            ws->close();
        } catch (...) {
        }
    }
}

bool HostedRoomClient::ready() const { return impl_ && impl_->ready.load(); }

bool HostedRoomClient::sendChat(const std::string& id, uint64_t ts,
                                const std::vector<uint8_t>& sealed,
                                uint64_t epoch, const std::string& salt) {
    if (!ready()) return false;
    try {
        json msg = {
            {"type", "chat"},
            {"id", id},
            {"ts", ts},
            {"cipher", hexEncode(sealed)},
            {"epoch", epoch},
            {"salt", salt},
        };
        return impl_->sendJson(msg);
    } catch (...) {
        return false;
    }
}

std::vector<HostedRoomClient::Event> HostedRoomClient::drainEvents() {
    std::vector<HostedRoomClient::Event> out;
    if (!impl_) return out;
    std::lock_guard<std::mutex> lk(impl_->mu);
    while (!impl_->events.empty()) {
        out.push_back(std::move(impl_->events.front()));
        impl_->events.pop_front();
    }
    return out;
}

} // namespace rw
