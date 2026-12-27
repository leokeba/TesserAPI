// A link that reports failed deliveries (NowTP's completion handlers):
// DatagramEndpoint::sendFailed() fails calls at once instead of letting them
// time out (docs/DESIGN.md section 10.3).
#pragma once

#include <string>
#include <vector>

#include "datagram_cases.h"
#include "remote_cases.h"

namespace link_failure_cases {

using datagram_cases::addr;
using datagram_cases::Net;
using datagram_cases::Result;
using tesser::DatagramEndpoint;
using tesser::PeerLoss;
using tesser::SendFailure;
using tesser::Status;

// Sends `envelope` to the gateway; the frame to the device is held back and
// reported as `failure`, as the link would.
// `idMask`: what NowTP's completion tags carry of the call id (its low 24
// bits, the peer's index above them).
inline std::string failedAsk(remote_cases::Rig& r, const std::string& envelope, SendFailure failure,
                             uint32_t idMask = 0xffffffffu) {
    r.lines.out.clear();
    std::string l = envelope + "\n";
    r.line.feed(l.data(), l.size());
    uint32_t id = 0;
    for (size_t i = 0; i < r.net.frames.size(); i++) {
        if (r.net.frames[i].to != addr(2)) continue;
        id = tesser::DatagramEndpoint::callIdOf(r.net.frames[i].text);
        r.net.frames.erase(r.net.frames.begin() + static_cast<std::ptrdiff_t>(i));
        break;
    }
    r.gatewayEnd.sendFailed(addr(2), id & idMask, failure, idMask);
    r.net.run();  // no clock advance: no timeout involved
    return r.lines.out.size() == 1 ? r.lines.out[0] : "<" + std::to_string(r.lines.out.size()) + " lines>";
}

TEST(link_call_ids) {
    using tesser::DatagramEndpoint;
    CHECK_EQ(DatagramEndpoint::callIdOf("{\"id\":42,\"op\":\"get\",\"path\":\"/\"}"), 42u);
    CHECK_EQ(DatagramEndpoint::callIdOf("{\"id\":42,\"status\":\"ok\",\"body\":1}"), 0u);  // a reply
    CHECK_EQ(DatagramEndpoint::callIdOf("{\"op\":\"change\",\"path\":\"/\",\"body\":{}}"), 0u);
    CHECK_EQ(DatagramEndpoint::callIdOf(tesser::buildRequestEnvelope(7, tesser::Op::Set, "/a", tesser::Query(), "1")),
             7u);
}

TEST(link_undelivered_fails_now) {
    remote_cases::Rig r;
    std::vector<PeerLoss> losses;
    r.gatewayEnd.onPeerLost([&](const tesser::PeerAddress&, const tesser::PeerAddress&, PeerLoss why) {
        losses.push_back(why);
    });
    CHECK(r.ask("{\"id\":1,\"op\":\"get\",\"path\":\"/kitchen/lamp/on\"}").find("\"ok\"") != std::string::npos);
    CHECK_EQ(failedAsk(r, "{\"id\":2,\"op\":\"get\",\"path\":\"/kitchen/lamp/on\"}", SendFailure::Undelivered),
             "{\"id\":2,\"status\":\"timeout\",\"body\":{\"error\":\"timeout\",\"reason\":\"send_failed\","
             "\"path\":\"/kitchen\",\"message\":\"the link couldn't deliver to the remote node\"}}");
    CHECK(!r.kitchen.online());  // its routes fail over now
    CHECK_EQ(losses.size(), 1u);
    if (!losses.empty()) CHECK(losses[0] == PeerLoss::Failed);
    CHECK_EQ(r.gateway.pending(), 0);
}

TEST(link_auth_failed_is_its_own) {
    remote_cases::Rig r;
    std::vector<PeerLoss> losses;
    r.gatewayEnd.onPeerLost([&](const tesser::PeerAddress&, const tesser::PeerAddress&, PeerLoss why) {
        losses.push_back(why);
    });
    // Never heard from (its frames don't authenticate either): reported all
    // the same, once.
    CHECK(failedAsk(r, "{\"id\":1,\"op\":\"get\",\"path\":\"/kitchen/lamp\"}", SendFailure::AuthFailed)
              .find("\"reason\":\"auth_failed\"") != std::string::npos);
    CHECK_EQ(losses.size(), 1u);
    if (!losses.empty()) CHECK(losses[0] == PeerLoss::AuthFailed);
    CHECK_EQ(std::string(tesser::toString(PeerLoss::AuthFailed)), "auth_failed");
    r.kitchen.setOnline(true);
    failedAsk(r, "{\"id\":2,\"op\":\"get\",\"path\":\"/kitchen/lamp\"}", SendFailure::AuthFailed);
    CHECK_EQ(losses.size(), 1u);
    // Heard again (the key fixed), a new failure is reported again.
    r.kitchen.setOnline(true);
    CHECK(r.ask("{\"id\":3,\"op\":\"get\",\"path\":\"/kitchen/lamp/on\"}").find("\"ok\"") != std::string::npos);
    failedAsk(r, "{\"id\":4,\"op\":\"get\",\"path\":\"/kitchen/lamp\"}", SendFailure::AuthFailed);
    CHECK_EQ(losses.size(), 2u);
}

// A link reporting only part of the call id (NowTP's tags): the call to
// that peer whose id has those bits fails.
TEST(link_partial_call_id) {
    remote_cases::Rig r;
    CHECK(r.ask("{\"id\":1,\"op\":\"get\",\"path\":\"/kitchen/lamp/on\"}").find("\"ok\"") != std::string::npos);
    CHECK(failedAsk(r, "{\"id\":2,\"op\":\"get\",\"path\":\"/kitchen/lamp\"}", SendFailure::Rejected, 0x00ffffffu)
              .find("\"reason\":\"rejected\"") != std::string::npos);
    // Bits no call has: a reply's, or the call is gone. Nothing fails.
    r.gatewayEnd.sendFailed(addr(2), 0x00abcdefu, SendFailure::Rejected, 0x00ffffffu);
    r.net.run();
    CHECK(r.kitchen.online());
    CHECK(r.ask("{\"id\":3,\"op\":\"get\",\"path\":\"/kitchen/lamp/on\"}").find("\"ok\"") != std::string::npos);
    CHECK_EQ(r.gateway.pending(), 0);
}

TEST(link_rejected_fails_that_call) {
    remote_cases::Rig r;
    CHECK(r.ask("{\"id\":1,\"op\":\"get\",\"path\":\"/kitchen/lamp/on\"}").find("\"ok\"") != std::string::npos);
    CHECK(failedAsk(r, "{\"id\":2,\"op\":\"get\",\"path\":\"/kitchen/lamp\"}", SendFailure::Rejected)
              .find("\"status\":\"internal\",\"body\":{\"error\":\"internal\",\"reason\":\"rejected\",\"path\":\"/kitchen\"") !=
          std::string::npos);
    CHECK(r.kitchen.online());  // the peer is there
    // A reply or notification refused (no call id) changes nothing.
    r.gatewayEnd.sendFailed(addr(2), 0, SendFailure::Rejected);
    r.net.run();
    CHECK(r.ask("{\"id\":3,\"op\":\"get\",\"path\":\"/kitchen/lamp/on\"}").find("\"ok\"") != std::string::npos);
    CHECK_EQ(r.gateway.pending(), 0);
}

// The peer is lost while the link refuses a request to it: the call failed
// through its handler already, so request() doesn't say it wasn't sent, or
// its caller would handle the failure twice (a streamed set put back twice).
TEST(link_refusal_of_a_call_already_failed) {
    datagram_cases::Net net;
    tesser::DatagramEndpoint* self = nullptr;
    tesser::DatagramEndpoint end(
        nullptr, tesser::TransportKind::NowTP,
        [&self](const tesser::PeerAddress& to, const std::string&, tesser::Delivery) {
            self->forgetPeer(to);  // as the worker's task would meanwhile
            self->process();
            return false;
        },
        net.clockFn());
    self = &end;
    int called = 0;
    bool sent = end.request(addr(2), tesser::Op::Get, "/", std::string_view(),
                            [&](Status, JsonVariantConst) { called++; });
    CHECK_EQ(called, 1);
    CHECK(sent);
    CHECK_EQ(end.pendingCalls(), 0u);
}

// A notification the link reports undelivered: the subscription stays, and
// its next one says that changes were lost (docs/DESIGN.md section 11). It
// came without a word, and a client without a copy to compare never knew.
TEST(link_undelivered_notification_overflows) {
    remote_cases::Rig r;
    CHECK(r.ask("{\"id\":1,\"op\":\"sub\",\"path\":\"/kitchen\",\"snapshot\":false}").find("\"ok\"") !=
          std::string::npos);
    cases::set(r.device.api, "/lamp/on", "true");
    r.device.api.poll(1000);
    CHECK_EQ(r.net.frames.size(), 1u);
    r.net.frames.clear();
    r.deviceEnd.sendFailed(addr(1), 0, SendFailure::Undelivered);
    r.net.run();
    CHECK_EQ(r.device.api.subscriptionCount(), 1u);
    cases::set(r.device.api, "/lamp/brightness", "42");
    r.device.api.poll(2000);
    CHECK_EQ(r.net.frames.size(), 1u);
    if (!r.net.frames.empty()) {
        CHECK_EQ(r.net.frames[0].text,
                 "{\"op\":\"change\",\"path\":\"/\",\"body\":{\"lamp\":{\"brightness\":42}},\"overflow\":true}");
    }
}

// Replies the link has no room for (NowTP keeps 4 messages per peer: a
// snapshot, a few changes and it is full) were dropped, and the client waited
// out its timeout. They wait for room now (docs/DESIGN.md section 10.3).
struct FullLink {
    cases::Device dev;
    Net net;
    DatagramEndpoint server{&dev.api, tesser::TransportKind::NowTP, net.sender(addr(2)), net.clockFn()};

    void ask(const std::string& text) { server.receive(addr(1), text.data(), text.size(), true); }
    void get(int id) { ask("{\"id\":" + std::to_string(id) + ",\"op\":\"get\",\"path\":\"/lamp/on\"}"); }
    void tick() {
        net.clock += DatagramEndpoint::kRetryMs;
        server.process();
    }
    std::string sent() {
        std::string all;
        for (auto& f : net.frames) all += f.text + "\n";
        net.frames.clear();
        return all;
    }
};

TEST(link_full_reply_waits) {
    FullLink r;
    r.net.room = 1;
    r.get(1);
    r.get(2);
    r.get(3);
    r.server.process();
    CHECK_EQ(r.sent(), "{\"id\":1,\"status\":\"ok\",\"body\":false}\n");
    // The second waits for the link; the third isn't even read, so that
    // replies don't pile up. Neither has the worker spin meanwhile.
    CHECK_EQ(r.server.stats().requests, 2u);
    CHECK_EQ(r.server.nextDelayMs(1000), DatagramEndpoint::kRetryMs);
    r.tick();
    CHECK_EQ(r.sent(), "");
    r.net.room = -1;
    r.tick();
    CHECK_EQ(r.sent(), "{\"id\":2,\"status\":\"ok\",\"body\":false}\n{\"id\":3,\"status\":\"ok\",\"body\":false}\n");
    CHECK_EQ(r.server.nextDelayMs(1000), 1000u);
    CHECK_EQ(r.server.stats().dropped, 0u);
}

TEST(link_full_reply_waits_in_its_buffer) {
    FullLink r;
    bool full = true;
    std::vector<std::string> got;
    r.server.setOwnedSend(
        [&](const tesser::PeerAddress&, tesser::Bytes&& m, tesser::Delivery) {
            if (full) return false;
            tesser::Bytes taken = std::move(m);
            got.emplace_back(taken.data(), taken.size());
            return true;
        },
        32);
    r.get(1);
    r.server.process();
    CHECK(got.empty());
    full = false;
    r.tick();
    CHECK_EQ(got.size(), 1u);
    if (!got.empty()) CHECK_EQ(got[0], "{\"id\":1,\"status\":\"ok\",\"body\":false}");
}

// A change must not overtake the snapshot it changes; the one after says
// that some were missed.
TEST(link_full_snapshot_comes_before_changes) {
    FullLink r;
    r.net.room = 0;
    r.ask("{\"id\":1,\"op\":\"sub\",\"path\":\"/lamp/on\",\"interval\":0}");
    r.server.process();
    r.net.room = -1;
    cases::set(r.dev.api, "/lamp/on", "true");
    r.dev.api.poll(1000);
    CHECK_EQ(r.sent(), "");
    r.tick();
    CHECK_EQ(r.sent(), "{\"id\":1,\"status\":\"ok\",\"body\":false}\n");
    cases::set(r.dev.api, "/lamp/on", "false");
    r.dev.api.poll(2000);
    std::string change = r.sent();
    CHECK(change.find("\"overflow\":true") != std::string::npos);
}

// Another peer's requests, and a waiting peer's own answers to our calls,
// are handled meanwhile.
TEST(link_full_for_one_peer_only) {
    FullLink r;
    Result answer;
    CHECK(r.server.request(addr(1), tesser::Op::Get, "/", std::string_view(), datagram_cases::capture(answer)));
    std::string call = r.sent();
    r.net.room = 0;
    r.get(1);
    r.server.process();
    r.get(2);
    std::string reply = call.substr(0, call.find(",\"op\"")) + ",\"status\":\"ok\",\"body\":5}";
    r.ask(reply);
    std::string other = "{\"id\":9,\"op\":\"get\",\"path\":\"/lamp/on\"}";
    r.server.receive(addr(3), other.data(), other.size(), true);
    r.server.process();
    CHECK(answer.called);
    CHECK_EQ(r.server.stats().requests, 2u);
    r.net.room = -1;
    r.tick();
    CHECK_EQ(r.net.frames.size(), 3u);
}

// A reply nobody waits for any more isn't sent, nor one to a peer that is
// gone, and a full queue of requests is worked off, within the limits.
TEST(link_full_replies_end) {
    FullLink r;
    r.net.room = 0;
    r.get(1);
    r.server.process();
    r.net.clock += 3000;
    r.net.room = -1;
    r.tick();
    CHECK_EQ(r.sent(), "");

    r.net.room = 0;
    r.get(2);
    r.server.process();
    r.server.forgetPeer(addr(1), tesser::PeerLoss::Restarted);
    r.net.room = -1;
    r.tick();
    CHECK_EQ(r.sent(), "");

    r.net.room = 0;
    r.get(10);
    r.server.process();
    for (int id = 11; id < 40; id++) {
        r.get(id);
        r.server.process();
    }
    CHECK(r.server.stats().dropped > 0);
    r.net.room = -1;
    r.tick();
    size_t replies = r.net.frames.size();
    CHECK(replies >= 8u && replies <= 16u);
}

// A deferred reply may come once its endpoint is gone.
TEST(link_full_reply_outlives_the_endpoint) {
    cases::Device d;
    tesser::Pending saved;
    d.api.action("later", [&](tesser::Call& call) { saved = call.defer(); });
    Net net;
    {
        DatagramEndpoint server(&d.api, tesser::TransportKind::NowTP, net.sender(addr(2)), net.clockFn());
        std::string req = "{\"id\":2,\"op\":\"set\",\"path\":\"/later\"}";
        server.receive(addr(1), req.data(), req.size(), true);
        server.process();
    }
    net.room = 0;
    saved.reply(7);
    CHECK(net.frames.empty());
}

}  // namespace link_failure_cases
