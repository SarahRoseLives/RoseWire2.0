#include "client/network.h"
#include "core/net.h"
#include "core/util.h"

#include <rtc/rtc.hpp>

#include <cstring>
#include <mutex>
#include <variant>

namespace rw {
namespace {

Key32 keyFromHexLocal(const std::string& hex) {
    Key32 k{};
    auto v = hexDecode(hex);
    std::memcpy(k.data(), v.data(), std::min<size_t>(v.size(), 32));
    return k;
}

// Keep per-link queues bounded. A small SCTP/TURN queue matters more than a
// large burst when many peers transfer at once: overrunning libdatachannel's
// send buffer can corrupt a framed stream and force the link to close.
constexpr size_t kRtcBufferLimitDirect = 128ull * 1024;
constexpr size_t kRtcBufferLimitRelayed = 64ull * 1024;
constexpr size_t kRtcRateDirectPerWindow = 256ull * 1024;
constexpr size_t kRtcRateRelayPerWindow = 32ull * 1024;
constexpr uint64_t kRtcRateWindowMs = 100;

} // namespace

void NetworkClient::initWebRtc() {
    static std::once_flag once;
    std::call_once(once, [] {
        try {
            rtc::InitLogger(rtc::LogLevel::Warning);
            rtc::Preload();
        } catch (const std::exception& e) {
            logWarn("libdatachannel init: %s", e.what());
        }
    });
}

NetworkClient::WebRtcLink* NetworkClient::webrtcLink(int linkId) {
    auto it = rtcLinks_.find(linkId);
    return it == rtcLinks_.end() ? nullptr : it->second.get();
}

NetworkClient::WebRtcLink* NetworkClient::webrtcLinkForPeer(const std::string& peerId) {
    for (auto& [id, link] : rtcLinks_) {
        if (!link->closed && link->peerId == peerId) return link.get();
    }
    return nullptr;
}

void NetworkClient::enqueueRtc(RtcEvent&& e) {
    {
        std::lock_guard<std::mutex> lk(rtcMu_);
        rtcEvents_.push_back(std::move(e));
    }
    if (running_.load(std::memory_order_relaxed)) wakeSignal(wakePipe_[1]);
}

void NetworkClient::drainRtcEvents() {
    std::deque<RtcEvent> local;
    {
        std::lock_guard<std::mutex> lk(rtcMu_);
        local.swap(rtcEvents_);
    }
    for (auto& e : local) handleRtcEvent(e);
}

int NetworkClient::createWebRtcLink(const std::string& peerId, bool offerer) {
    auto link = std::make_unique<WebRtcLink>();
    link->id = nextRtcLinkId_++;
    link->peerId = peerId;
    link->offerer = offerer;
    link->created = nowMs();
    int id = link->id;

    rtc::Configuration config;
    if (!cfg_.stunServer.empty() && cfg_.stunServer != "none") {
        try {
            config.iceServers.emplace_back(cfg_.stunServer);
        } catch (const std::exception& e) {
            logWarn("invalid STUN server '%s': %s", cfg_.stunServer.c_str(), e.what());
        }
    }
    if (!cfg_.turnServer.empty() && !cfg_.turnUser.empty() && !cfg_.turnPass.empty()) {
        std::string url = cfg_.turnServer;
        auto relayType = rtc::IceServer::RelayType::TurnUdp;
        bool tls = false;
        if (url.rfind("turns:", 0) == 0) {
            tls = true;
            url.erase(0, 6);
        } else if (url.rfind("turn:", 0) == 0) {
            url.erase(0, 5);
        }
        auto q = url.find('?');
        if (q != std::string::npos) {
            std::string query = url.substr(q + 1);
            url.erase(q);
            if (query.find("transport=tcp") != std::string::npos)
                relayType = rtc::IceServer::RelayType::TurnTcp;
        }
        if (tls) relayType = rtc::IceServer::RelayType::TurnTls;
        std::string host, port;
        uint16_t portNum = tls ? 5349 : 3478;
        parseHostPort(url, host, portNum, portNum);
        port = std::to_string(portNum);
        if (host.empty()) {
            logWarn("invalid TURN URL '%s'", cfg_.turnServer.c_str());
        } else {
            try {
                config.iceServers.emplace_back(host, port, cfg_.turnUser, cfg_.turnPass, relayType);
                logInfo("TURN relay: %s:%s (%s) user=%s", host.c_str(), port.c_str(),
                        tls ? "tls"
                            : (relayType == rtc::IceServer::RelayType::TurnTcp ? "tcp" : "udp"),
                        cfg_.turnUser.c_str());
            } catch (const std::exception& e) {
                logWarn("invalid TURN server '%s': %s", cfg_.turnServer.c_str(), e.what());
            }
        }
    } else if (!cfg_.turnServer.empty() && cfg_.turnOnly) {
        logWarn("--turn-only requested but TURN credentials are missing");
    }
    if (cfg_.turnOnly) {
        config.iceTransportPolicy = rtc::TransportPolicy::Relay;
    }
    // TURN adds encapsulation overhead. A conservative MTU avoids IP
    // fragmentation on paths where large UDP datagrams are dropped.
    if (!cfg_.turnUser.empty() && !cfg_.turnPass.empty()) {
        config.mtu = 1200;
    }
    if (cfg_.rtcPortBegin > 0 && cfg_.rtcPortEnd >= cfg_.rtcPortBegin) {
        config.portRangeBegin = cfg_.rtcPortBegin;
        config.portRangeEnd = cfg_.rtcPortEnd;
    }

    auto pc = std::make_shared<rtc::PeerConnection>(config);
    link->pc = pc;

    pc->onLocalDescription([this, id](rtc::Description desc) {
        RtcEvent e;
        e.type = RtcEvent::LocalDesc;
        e.linkId = id;
        e.sdp = desc.generateSdp();
        e.isOffer = desc.type() == rtc::Description::Type::Offer;
        enqueueRtc(std::move(e));
    });
    pc->onLocalCandidate([this, id](rtc::Candidate cand) {
        RtcEvent e;
        e.type = RtcEvent::LocalCand;
        e.linkId = id;
        e.mid = cand.mid();
        e.candidate = cand.candidate();
        enqueueRtc(std::move(e));
    });
    pc->onStateChange([this, id](rtc::PeerConnection::State state) {
        RtcEvent e;
        e.type = RtcEvent::StateChanged;
        e.linkId = id;
        e.state = int(state);
        enqueueRtc(std::move(e));
    });
    pc->onDataChannel([this, id](std::shared_ptr<rtc::DataChannel> dc) {
        RtcEvent e;
        e.type = RtcEvent::DataChannelReady;
        e.linkId = id;
        e.dc = dc;
        enqueueRtc(std::move(e));
        attachRtcCallbacks(id, dc);
    });

    rtcLinks_[id] = std::move(link);
    return id;
}

void NetworkClient::attachRtcCallbacks(int linkId, std::shared_ptr<rtc::DataChannel> dc) {
    if (!dc) return;
    dc->onOpen([this, linkId] {
        RtcEvent e;
        e.type = RtcEvent::Opened;
        e.linkId = linkId;
        enqueueRtc(std::move(e));
    });
    dc->onClosed([this, linkId] {
        RtcEvent e;
        e.type = RtcEvent::Closed;
        e.linkId = linkId;
        enqueueRtc(std::move(e));
    });
    dc->onMessage([this, linkId](rtc::message_variant data) {
        RtcEvent e;
        e.type = RtcEvent::Message;
        e.linkId = linkId;
        if (auto* b = std::get_if<rtc::binary>(&data)) {
            e.data.resize(b->size());
            if (!b->empty()) std::memcpy(e.data.data(), b->data(), b->size());
        } else if (auto* s = std::get_if<rtc::string>(&data)) {
            e.data.assign(s->begin(), s->end());
        } else {
            return;
        }
        enqueueRtc(std::move(e));
    });
}

void NetworkClient::startRtcOffer(const std::string& peerId, uint64_t now) {
    if (!cfg_.enableWebrtc) return;
    if (cfg_.forceRelay) return;
    if (webrtcLinkForPeer(peerId)) return;
    int id = createWebRtcLink(peerId, true);
    WebRtcLink* link = webrtcLink(id);
    if (!link || !link->pc) return;

    rtc::DataChannelInit init;
    init.reliability.unordered = false;
    auto dc = link->pc->createDataChannel("rosewire", init);
    link->dc = dc;
    attachRtcCallbacks(id, dc);
    rtcNextAttempt_[peerId] = now + 20000;
    std::string targetNick;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto it = state_.peers.find(peerId);
        if (it != state_.peers.end()) targetNick = it->second.nickname;
    }
    logInfo("WebRTC offer @%s -> @%s (%s)", cfg_.nickname.c_str(), targetNick.c_str(),
            shortId(peerId, 4, 4).c_str());
}

void NetworkClient::maybeStartRtcOffer(const std::string& peerId, uint64_t now) {
    if (!cfg_.enableWebrtc) return;
    if (peerId == identity_.idHex()) return;
    if (cfg_.forceRelay) return;
    if (noDirectIds_.count(peerId)) return;
    if (!selectedPeers_.count(peerId)) return;
    if (webrtcLinkForPeer(peerId)) return;
    if (!(identity_.idHex() < peerId)) return; // lower id offers, higher answers
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        auto it = state_.peers.find(peerId);
        if (it == state_.peers.end() || !it->second.listed) return;
    }
    auto it = rtcNextAttempt_.find(peerId);
    if (it != rtcNextAttempt_.end() && now < it->second) return;
    startRtcOffer(peerId, now);
}

void NetworkClient::handleRtcSignal(const std::string& fromId, uint8_t kind,
                                    const std::string& mid, const std::string& payload) {
    if (!cfg_.enableWebrtc) return;
    if (fromId == identity_.idHex()) return;
    if (kind == 0) { // offer
        if (noDirectIds_.count(fromId)) {
            closeWebRtcForPeer(fromId, "direct disabled");
            return;
        }
        closeWebRtcForPeer(fromId, "replaced by new offer");
        int id = createWebRtcLink(fromId, false);
        WebRtcLink* link = webrtcLink(id);
        if (!link || !link->pc) return;
        try {
            link->pc->setRemoteDescription(
                rtc::Description(payload, rtc::Description::Type::Offer));
            link->remoteDescSet = true;
        } catch (const std::exception& e) {
            logWarn("WebRTC bad offer from %s: %s", shortId(fromId, 4, 4).c_str(), e.what());
            closeWebRtcLink(id, "bad offer");
            return;
        }
        auto pit = rtcPendingCandidates_.find(fromId);
        if (pit != rtcPendingCandidates_.end()) {
            for (auto& [cmid, cand] : pit->second) {
                try { link->pc->addRemoteCandidate(rtc::Candidate(cand, cmid)); } catch (...) {}
            }
            rtcPendingCandidates_.erase(pit);
        }
        logInfo("WebRTC answering %s", shortId(fromId, 4, 4).c_str());
        return;
    }
    if (kind == 1) { // answer
        WebRtcLink* link = webrtcLinkForPeer(fromId);
        if (!link || !link->pc || link->remoteDescSet) return;
        try {
            link->pc->setRemoteDescription(
                rtc::Description(payload, rtc::Description::Type::Answer));
            link->remoteDescSet = true;
        } catch (const std::exception& e) {
            logWarn("WebRTC bad answer from %s: %s", shortId(fromId, 4, 4).c_str(), e.what());
            closeWebRtcLink(link->id, "bad answer");
            return;
        }
        auto pit = rtcPendingCandidates_.find(fromId);
        if (pit != rtcPendingCandidates_.end()) {
            for (auto& [cmid, cand] : pit->second) {
                try { link->pc->addRemoteCandidate(rtc::Candidate(cand, cmid)); } catch (...) {}
            }
            rtcPendingCandidates_.erase(pit);
        }
        return;
    }
    if (kind == 2) { // candidate
        WebRtcLink* link = webrtcLinkForPeer(fromId);
        if (link && link->pc && link->remoteDescSet) {
            try {
                link->pc->addRemoteCandidate(rtc::Candidate(payload, mid));
            } catch (const std::exception& e) {
                logWarn("WebRTC candidate rejected: %s", e.what());
            }
        } else {
            rtcPendingCandidates_[fromId].push_back({mid, payload});
        }
        return;
    }
    if (kind == 3) { // bye
        closeWebRtcForPeer(fromId, "remote closed");
    }
}

void NetworkClient::sendRtcSignal(const std::string& toId, uint8_t kind, const std::string& mid,
                                  const std::string& payload) {
    Conn* bc = nullptr;
    for (auto& [fd, c] : conns_) {
        if (c->kind == Conn::Bootstrap && c->registered && !c->closing) {
            bc = c.get();
            break;
        }
    }
    if (!bc) return;
    Writer w = message(Msg::RtcSignal);
    writeKey32(w, identity_.pk);
    writeKey32(w, keyFromHexLocal(toId));
    w.u8(kind);
    w.str(mid);
    w.str(payload);
    sendPayload(*bc, w.take());
}

void NetworkClient::handleRtcEvent(RtcEvent& e) {
    WebRtcLink* link = webrtcLink(e.linkId);
    if (!link) return;
    switch (e.type) {
    case RtcEvent::LocalDesc:
        sendRtcSignal(link->peerId, e.isOffer ? 0 : 1, "", e.sdp);
        break;
    case RtcEvent::LocalCand:
        sendRtcSignal(link->peerId, 2, e.mid, e.candidate);
        break;
    case RtcEvent::StateChanged: {
        auto state = rtc::PeerConnection::State(e.state);
        if (state == rtc::PeerConnection::State::Failed ||
            state == rtc::PeerConnection::State::Closed) {
            closeWebRtcLink(e.linkId, "ice failed");
        } else if (state == rtc::PeerConnection::State::Connected) {
            rtc::Candidate local, remote;
            if (link->pc && link->pc->getSelectedCandidatePair(&local, &remote)) {
                link->relayed = local.type() == rtc::Candidate::Type::Relayed ||
                                remote.type() == rtc::Candidate::Type::Relayed;
            }
            logInfo("WebRTC connected to %s%s", shortId(link->peerId, 4, 4).c_str(),
                    link->relayed ? " via TURN" : "");
        }
        break;
    }
    case RtcEvent::DataChannelReady:
        if (e.dc) link->dc = e.dc;
        break;
    case RtcEvent::Opened: {
        link->open = true;
        // Keep a cooldown after a successful open. If the link is torn down
        // without going through closeWebRtcLink(), this prevents an immediate
        // duplicate offer from replacing a healthy transfer.
        rtcNextAttempt_[link->peerId] = nowMs() + 60000;
        if (link->channelId == 0 && link->dc) {
            link->channelId = makeWebRtcChannel(link->id, link->offerer, link->peerId);
            std::string nick;
            {
                std::lock_guard<std::mutex> lk(stateMu_);
                auto it = state_.peers.find(link->peerId);
                if (it != state_.peers.end()) nick = it->second.nickname;
            }
            logInfo("WebRTC data channel @%s <-> @%s", cfg_.nickname.c_str(), nick.c_str());
        }
        flushWebRtc();
        break;
    }
    case RtcEvent::Message: {
        // SCTP messages are fragments of a framed byte stream. Reassemble
        // complete application frames before dispatching.
        std::string peer = link->peerId;
        link->parser.append(e.data.data(), e.data.size());
        std::vector<std::vector<uint8_t>> payloads;
        while (auto payload = link->parser.next()) payloads.push_back(std::move(*payload));
        bool parserError = link->parser.error();
        size_t parserBuffered = link->parser.buffered();
        auto parserPeek = link->parser.peek(16);
        for (auto& payload : payloads) {
            WebRtcLink* current = webrtcLink(e.linkId);
            if (!current) break;
            dispatchCarrierPayload(-e.linkId, payload);
        }
        if (parserError) {
            logWarn("WebRTC frame parser error with %s (buffered %zu next %s)",
                    shortId(peer, 4, 4).c_str(), parserBuffered,
                    hexEncode(parserPeek).c_str());
            closeWebRtcLink(e.linkId, "frame error");
        }
        break;
    }
    case RtcEvent::Closed:
        closeWebRtcLink(e.linkId, "datachannel closed");
        break;
    }
}

void NetworkClient::closeWebRtcLink(int linkId, const std::string& reason) {
    auto it = rtcLinks_.find(linkId);
    if (it == rtcLinks_.end()) return;
    WebRtcLink* link = it->second.get();
    std::string peer = link->peerId;
    logInfo("WebRTC link %s closed: %s", shortId(peer, 4, 4).c_str(), reason.c_str());
    link->closed = true;
    uint64_t ch = link->channelId;
    link->channelId = 0;
    if (ch) {
        // closeChannel() will call destroyWebRtcLink().
        closeChannel(ch, false, reason);
    } else {
        destroyWebRtcLink(linkId);
    }
    if (!peer.empty()) {
        rtcNextAttempt_[peer] = nowMs() + 8000;
        rtcPendingCandidates_.erase(peer);
    }
}

void NetworkClient::closeWebRtcForPeer(const std::string& peerId, const std::string& reason) {
    std::vector<int> ids;
    for (auto& [id, link] : rtcLinks_)
        if (link->peerId == peerId) ids.push_back(id);
    for (int id : ids) closeWebRtcLink(id, reason);
}

void NetworkClient::destroyWebRtcLink(int linkId) {
    auto it = rtcLinks_.find(linkId);
    if (it == rtcLinks_.end()) return;
    WebRtcLink* link = it->second.get();
    link->closed = true;
    link->channelId = 0;
    int carrier = -linkId;

    std::vector<uint64_t> circuits;
    for (auto& [key, chId] : circuitIndex_)
        if (key.first == carrier) circuits.push_back(chId);
    for (uint64_t chId : circuits) closeChannel(chId, false, "webrtc transport closed");

    for (auto pit = pendingOpens_.begin(); pit != pendingOpens_.end();) {
        if (pit->first.first == carrier) pit = pendingOpens_.erase(pit);
        else ++pit;
    }

    std::vector<std::pair<int, uint64_t>> relayKeys;
    for (auto& [key, other] : relayMap_)
        if (key.first == carrier) relayKeys.push_back(key);
    for (auto& key : relayKeys) {
        auto mit = relayMap_.find(key);
        if (mit == relayMap_.end()) continue;
        int other = mit->second;
        relayMap_.erase(mit);
        relayMap_.erase({other, key.second});
        Writer w = message(Msg::RelayClose);
        w.u64(key.second);
        sendCarrierPayload(other, w.take());
    }

    try {
        if (link->dc) link->dc->close();
    } catch (const std::exception& e) {
        logWarn("WebRTC datachannel close: %s", e.what());
    }
    try {
        if (link->pc) link->pc->close();
    } catch (const std::exception& e) {
        logWarn("WebRTC peerconnection close: %s", e.what());
    }
    rtcLinks_.erase(it);
    rtcSendFailed_.erase(linkId);
}

void NetworkClient::closeAllWebRtc() {
    std::vector<int> ids;
    for (auto& [id, link] : rtcLinks_) ids.push_back(id);
    for (int id : ids) closeWebRtcLink(id, "shutdown");
    std::lock_guard<std::mutex> lk(rtcMu_);
    rtcEvents_.clear();
}

void NetworkClient::sweepWebRtc(uint64_t now) {
    std::vector<int> failed(rtcSendFailed_.begin(), rtcSendFailed_.end());
    rtcSendFailed_.clear();
    for (int id : failed) closeWebRtcLink(id, "send failed");

    std::vector<int> dead;
    for (auto& [id, link] : rtcLinks_) {
        if (!link->open && now - link->created > 25000) dead.push_back(id);
    }
    for (int id : dead) closeWebRtcLink(id, "ice timeout");
    flushWebRtc();
}

bool NetworkClient::carrierWritable(int carrier, size_t bytes) {
    if (carrier > 0) return true;
    WebRtcLink* link = webrtcLink(-carrier);
    if (!link || !link->dc || !link->dc->isOpen()) return false;
    // Count both our queue and libdatachannel's SCTP send buffer. Keeping the
    // total in flight bounded avoids SCTP send-buffer overruns, which would
    // otherwise drop a fragment and desynchronise the framed stream.
    size_t limit = link->relayed ? kRtcBufferLimitRelayed : kRtcBufferLimitDirect;
    size_t inFlight = link->outBytes + link->dc->bufferedAmount();
    return inFlight + bytes <= limit;
}

bool NetworkClient::sendCarrierPayload(int carrier, const std::vector<uint8_t>& inner) {
    if (carrier > 0) {
        Conn* c = connByFd(carrier);
        return c ? sendPayload(*c, inner) : false;
    }
    WebRtcLink* link = webrtcLink(-carrier);
    if (!link || !link->dc || !link->dc->isOpen()) return false;

    // The WebRTC carrier is a framed byte stream, so a 256 KB file chunk can be
    // split across as many SCTP messages as maxMessageSize() requires.
    auto framed = makeFrame(inner);
    size_t limit = link->relayed ? kRtcBufferLimitRelayed : kRtcBufferLimitDirect;
    if (link->outBytes + framed.size() > limit) {
        logWarn("WebRTC send queue full for %s", shortId(link->peerId, 4, 4).c_str());
        return false;
    }
    link->out.insert(link->out.end(), framed.begin(), framed.end());
    link->outBytes += framed.size();
    flushWebRtc();
    return true;
}

void NetworkClient::flushWebRtc() {
    uint64_t now = nowMs();

    for (auto& [id, link] : rtcLinks_) {
        if (!link->dc || !link->dc->isOpen() || link->out.empty()) continue;
        if (link->rateWindowStart == 0 || now - link->rateWindowStart >= kRtcRateWindowMs) {
            link->rateWindowStart = now;
            link->rateBytes = 0;
        }
        size_t rateLimit = link->relayed ? kRtcRateRelayPerWindow : kRtcRateDirectPerWindow;
        size_t rateAllowance = link->rateBytes >= rateLimit ? 0 : rateLimit - link->rateBytes;
        if (rateAllowance == 0) continue;

        size_t maxMsg = 0;
        try {
            maxMsg = link->dc->maxMessageSize();
        } catch (...) {
            maxMsg = 0;
        }
        if (maxMsg == 0) maxMsg = 64 * 1024;
        maxMsg = std::min<size_t>(maxMsg, link->relayed ? 1024 : 8 * 1024);

        size_t offset = 0;
        size_t limit = link->relayed ? kRtcBufferLimitRelayed : kRtcBufferLimitDirect;
        size_t budget = std::min(limit, rateAllowance);
        bool failed = false;
        while (offset < link->out.size() && budget > 0) {
            size_t n = std::min(maxMsg, link->out.size() - offset);
            n = std::min(n, budget);
            if (n == 0) break;
            if (link->dc->bufferedAmount() + n > limit) break;

            bool sent = false;
            try {
                sent = link->dc->send(
                    reinterpret_cast<const std::byte*>(link->out.data() + offset), n);
            } catch (const std::exception& e) {
                logWarn("WebRTC send failed for %s: %s", shortId(link->peerId, 4, 4).c_str(),
                        e.what());
                rtcSendFailed_.insert(id);
                link->out.clear();
                link->outBytes = 0;
                offset = 0;
                failed = true;
                break;
            }
            // libdatachannel's DataChannel::send() returns false when the
            // message was accepted into its SCTP send queue instead of being
            // written immediately. It has still been consumed, so advancing
            // the offset is mandatory; retrying the same bytes duplicates
            // them on the ordered stream and desynchronises the frame parser.
            (void)sent;
            offset += n;
            budget -= n;
        }
        if (failed) continue;
        if (offset > 0) {
            link->out.erase(link->out.begin(), link->out.begin() + std::ptrdiff_t(offset));
            link->outBytes -= std::min(link->outBytes, offset);
            rateAllowance -= std::min(rateAllowance, offset);
            link->rateBytes += offset;
        }
    }
}

uint64_t NetworkClient::channelOnCarrier(int carrier) {
    if (carrier > 0) {
        Conn* c = connByFd(carrier);
        return c ? c->channelId : 0;
    }
    WebRtcLink* link = webrtcLink(-carrier);
    return link ? link->channelId : 0;
}

} // namespace rw
