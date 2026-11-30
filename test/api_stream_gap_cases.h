// What happens to streamed sets when the node goes offline or there is no
// room to send them: the paths the route and timed suites never take.
#pragma once

#include <string>
#include <vector>

#include "route_cases.h"
#include "timed_cases.h"

namespace api_stream_gap {

using tesser::Query;
using tesser::RemoteNode;
using tesser::Status;

TEST(stream_timed_dropped_offline) {
    route_cases::Defaults d;
    route_cases::Rig r;
    RemoteNode& n = r.node();
    // Timed sets go without waiting for one another: with the window full,
    // the rest wait in the node.
    tesser::RemoteNode::setDefaultRouteOrder({tesser::TransportKind::Udp});
    r.radio.dropAll = true;  // nothing completes for now
    r.net.lose = [](const udp_cases::Net::Datagram&) { return true; };
    Query q = timed_cases::at(1000);
    q.persist = false;
    for (int i = 1; i <= 6; i++) {
        CHECK_EQ(n.stream("/out/level", std::to_string(i), q), Status::Ok);
    }
    CHECK_EQ(n.streamStats().sent, uint32_t(tesser::detail::SetStream::kTimedWindow));  // the rest wait
    std::vector<std::string> errors;
    n.onStreamError([&](const std::string& path, Status s, JsonVariantConst body) {
        errors.push_back(path + " " + tesser::toString(s) + " " + (body["message"] | ""));
    });
    // Every route lost: the in flight ones time out, and what is waiting is
    // dropped with them, each with an error.
    r.gwNow.forgetPeer(r.mac);
    r.advance(3100);
    CHECK(!n.online());
    // The in flight ones fail as the link gives up; the two that were still
    // waiting are dropped with "peer offline".
    CHECK_EQ(errors.size(), 6u);
    int dropped = 0;
    for (const std::string& e : errors) {
        CHECK(e.rfind("/out/level timeout", 0) == 0);
        if (e == "/out/level timeout peer offline") dropped++;
    }
    CHECK_EQ(dropped, 2);
    CHECK_EQ(n.streaming(), 0u);
    CHECK_EQ(n.streamStats().failed, 6u);
}

TEST(stream_timed_unsent_no_call_slot) {
    route_cases::Defaults d;
    route_cases::Rig r;
    RemoteNode& n = r.node();
    // The device's clock has already passed the time: it applies at once.
    auto& dev = r.dev;
    dev.setScheduler([&dev](tesser::TimedWrite&& w) { return dev.applyTimed(w); });
    // No call slot on the node's endpoint: the set is accepted but can't go,
    // and waits to be sent again by the node's tick.
    tesser::RemoteNode::setDefaultRouteOrder({tesser::TransportKind::Udp});
    r.net.lose = [](const udp_cases::Net::Datagram&) { return true; };  // nothing completes
    for (size_t i = 0; i < tesser::DatagramEndpoint::Options().maxCalls; i++) {
        CHECK(r.gwUdp.endpoint().request(udp_cases::ip(20), tesser::Op::Get, "/", std::string_view(),
                                         [](Status, JsonVariantConst) {}));
    }
    Query q = timed_cases::at(1000);
    q.persist = false;
    CHECK_EQ(n.stream("/out/level", "1", q), Status::Ok);
    // It came back to the front of the queue: not counted as sent, and the
    // node tries again soon.
    CHECK_EQ(n.streaming(), 1u);
    CHECK_EQ(n.streamStats().sent, 0u);
    constexpr uint32_t none = 1000000;
    tesser::Deadline at(r.net.clock);
    n.nextTick(r.gwUdp.endpoint(), at);
    CHECK_EQ(at.delay(none), tesser::DatagramEndpoint::kRetryMs);
    // Once there is room, it goes and is applied.
    r.net.lose = nullptr;
    r.advance(tesser::DatagramEndpoint::kRetryMs + 280);
    CHECK_EQ(n.streaming(), 0u);
    CHECK_EQ(n.streamStats().sent, 1u);
    CHECK_EQ(r.level, 1);
}

}  // namespace api_stream_gap
