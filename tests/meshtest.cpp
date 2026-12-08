#include "client/mesh.h"
#include "core/crypto.h"
#include "core/util.h"

#include <cstdio>
#include <cstring>
#include <deque>
#include <random>
#include <set>
#include <vector>

using namespace rw;

static int failures = 0;
#define CHECK(cond, msg) do { if (!(cond)) { std::printf("FAIL: %s (%s)\n", msg, #cond); ++failures; } } while (0)

int main() {
    setLogPrefix("meshtest");
    cryptoInit();

    constexpr size_t N = 100;
    Key32 channelId{};
    auto ch = randomBytes(32);
    std::memcpy(channelId.data(), ch.data(), 32);

    std::vector<Identity> ids;
    for (size_t i = 0; i < N; ++i) {
        Identity id = Identity::generate();
        id.nickname = "n" + std::to_string(i);
        ids.push_back(id);
    }

    MeshConfig cfg;
    cfg.ttl = 16;
    cfg.fanout = 8;
    cfg.seenLimit = 1000;
    std::vector<MeshRoom> rooms;
    for (size_t i = 0; i < N; ++i) rooms.emplace_back(channelId, ids[i].pk, cfg);

    std::mt19937 rng(1234567);
    std::uniform_int_distribution<size_t> pick(0, N - 1);
    for (size_t i = 0; i < N; ++i) {
        std::vector<Key32> neighbors;
        for (size_t j = 1; j <= 4; ++j) neighbors.push_back(ids[(i + j) % N].pk);
        for (size_t j = 0; j < 4; ++j) {
            size_t k = pick(rng);
            if (k != i) neighbors.push_back(ids[k].pk);
        }
        rooms[i].setNeighbors(neighbors);
    }

    MeshMessage msg = rooms[0].createMessage(ids[0], std::vector<uint8_t>{'h', 'e', 'l', 'l', 'o'});
    CHECK(verifyMeshMessage(msg), "signed mesh message verifies");
    auto encoded = encodeMeshMessage(msg);
    auto decoded = decodeMeshMessage(encoded);
    CHECK(decoded.has_value(), "mesh message round-trips");
    if (decoded) CHECK(verifyMeshMessage(*decoded), "decoded message verifies");

    struct Event {
        size_t to;
        Key32 from;
        MeshMessage msg;
    };
    std::deque<Event> q;
    std::vector<int> deliveries(N, 0);
    deliveries[0] = 1;
    for (auto& n : rooms[0].forwardTargets(msg, ids[0].pk)) {
        size_t to = 0;
        for (size_t i = 0; i < N; ++i) if (std::memcmp(ids[i].pk.data(), n.data(), 32) == 0) to = i;
        q.push_back({to, ids[0].pk, msg});
    }

    while (!q.empty()) {
        Event e = q.front();
        q.pop_front();
        if (e.to == 0) continue;
        auto res = rooms[e.to].receive(e.msg, e.from);
        if (!res.accepted || !res.deliver) continue;
        deliveries[e.to]++;
        if (res.forward.ttl == 0) continue;
        for (auto& n : rooms[e.to].forwardTargets(res.forward, e.from)) {
            size_t to = 0;
            for (size_t i = 0; i < N; ++i) if (std::memcmp(ids[i].pk.data(), n.data(), 32) == 0) to = i;
            q.push_back({to, ids[e.to].pk, res.forward});
        }
    }

    int missing = 0, duplicated = 0;
    for (size_t i = 0; i < N; ++i) {
        if (deliveries[i] == 0) ++missing;
        if (deliveries[i] > 1) ++duplicated;
    }
    CHECK(missing == 0, "gossip reaches all 100 nodes");
    CHECK(duplicated == 0, "gossip deduplicates");
    auto recent = rooms[0].recentIds(8);
    CHECK(!recent.empty(), "recent message cache populated");
    CHECK(rooms[0].findRecent(msg.messageId) != nullptr, "recent message lookup");
    std::vector<Key32> unknown{msg.messageId};
    CHECK(rooms[99].missingIds(unknown).empty(), "anti-entropy missing set after delivery");
    MeshRoom fresh(channelId, ids[99].pk, cfg);
    CHECK(fresh.missingIds(unknown).size() == 1, "anti-entropy detects a missing message");

    MeshMessage tampered = msg;
    tampered.ciphertext[0] ^= 0x7f;
    CHECK(!verifyMeshMessage(tampered), "tampered message rejected");
    auto bad = rooms[1].receive(tampered, ids[0].pk);
    CHECK(!bad.accepted, "tampered message not delivered");

    if (failures == 0) {
        std::printf("meshtest: all checks passed (%d nodes, %d missing)\n", int(N), missing);
        return 0;
    }
    std::printf("meshtest: %d failure(s)\n", failures);
    return 1;
}
