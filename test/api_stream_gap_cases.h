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

}  // namespace api_stream_gap
