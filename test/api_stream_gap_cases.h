// What happens to streamed sets when the node goes offline or there is no
// room to send them, to streamed subscriptions whose remote answer comes
// back as an error, and to replies too deep for the writer: the paths the
// route, timed and stream suites never take.
#pragma once

#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include "remote_cases.h"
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

// A reply nested one level past JsonWriter::kMaxNesting (64) can't be
// written: the core rolls the buffered reply back and answers too_large,
// whatever transport it came in on. Written with the writer's own object
// calls, because a variant goes out through ArduinoJson's serializer, which
// has no nesting limit of its own.
inline void deepAction(tesser::Api& api) {
    auto& n = api.object("node");
    n.action("deep", [](tesser::Call& call) {
        call.replyWith([](tesser::JsonWriter& w) {
            for (int i = 0; i <= tesser::JsonWriter::kMaxNesting; i++) {
                if (i > 0) w.key("n");
                w.beginObject();
            }
            for (int i = 0; i <= tesser::JsonWriter::kMaxNesting; i++) w.endObject();
        });
    });
}

TEST(deep_reply_too_large) {
    // Non-queued: the LocalClient's own reply is rolled back in place.
    {
        tesser::Api api;
        deepAction(api);
        tesser::LocalClient c(api);
        Status st = Status::Internal;
        std::string body;
        CHECK(c.set("/node/deep", "", [&](Status s, JsonVariantConst b) {
            st = s;
            serializeJson(b, body);
        }));
        CHECK_EQ(c.process(), 1u);
        CHECK_EQ(st, Status::TooLarge);
        CHECK_EQ(body, "{\"error\":\"too_large\",\"path\":\"/node/deep\",\"message\":\"response too large\"}");
    }
    // Queued: the request waits for poll(), which runs it through a
    // QueuedReply wrapping the client's detached reply.
    {
        tesser::Api api;
        deepAction(api);
        api.config().queued = true;
        tesser::LocalClient c(api);
        Status st = Status::Internal;
        std::string body;
        CHECK(c.set("/node/deep", "", [&](Status s, JsonVariantConst b) {
            st = s;
            serializeJson(b, body);
        }));
        CHECK_EQ(api.queuedRequests(), 1u);
        api.poll(1000);
        CHECK_EQ(api.queuedRequests(), 0u);
        CHECK_EQ(c.process(), 1u);
        CHECK_EQ(st, Status::TooLarge);
        CHECK_EQ(body, "{\"error\":\"too_large\",\"path\":\"/node/deep\",\"message\":\"response too large\"}");
    }
}

// A timed set is applied straight into the API with a reply that counts and
// drops its body: when the action's answer can't be written, applyTimed()
// reports it instead of writing anything.
TEST(timed_apply_too_large) {
    tesser::Api api;
    deepAction(api);
    tesser::TimedWrite w;
    w.path = "/node/deep";
    w.body = "null";  // the action takes no argument
    CHECK_EQ(api.applyTimed(w), Status::TooLarge);
}

// The default view asked for by name: an envelope get carries "view" as a
// string, and parseView must accept "value" like it accepts the rest.
TEST(envelope_get_view_value) {
    cases::Device d;
    CHECK_EQ(cases::roundTrip(d.api, "{\"id\":7,\"op\":\"get\",\"path\":\"/lamp/on\",\"view\":\"value\"}"),
             "{\"id\":7,\"status\":\"ok\",\"body\":false}");
}

// belowRemote() says whether a path goes through a remote node (the HTTP
// server uses it to tell whose ceiling applies): true below the mounted
// peer, false for a local path and for one that leads nowhere.
TEST(below_remote) {
    route_cases::Defaults d;
    route_cases::Rig r;
    CHECK(r.master.belowRemote("/peers/lamp/out/level"));
    CHECK(!r.master.belowRemote("/peers"));
    CHECK(!r.master.belowRemote("/nope"));
}

// NetInterface::Any names no interface at all: it stands for whichever one
// a route uses, so its name is the empty string (route names and query
// fields are built from it). The other three name themselves.
TEST(net_interface_names) {
    CHECK_EQ(std::string(tesser::toString(tesser::NetInterface::Any)), "");
    CHECK_EQ(std::string(tesser::toString(tesser::NetInterface::Ethernet)), "ethernet");
    CHECK_EQ(std::string(tesser::toString(tesser::NetInterface::Wifi)), "wifi");
    CHECK_EQ(std::string(tesser::toString(tesser::NetInterface::Ap)), "ap");
}

#if !defined(ESP_PLATFORM)
// The remote answers from another task while open() waits (the pattern of
// remote_streamed_subscription_waits): start it before the open, join after.
inline std::thread answerer(remote_cases::Rig& r) {
    return std::thread([&r] {
        while (r.gatewayEnd.pendingCalls() == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        for (int i = 0; i < 5; i++) r.net.run();
    });
}

TEST(stream_remote_open_refused) {
    // A streamed subscription below a remote node that can't be opened: the
    // snapshot too large for maxResponse, or the node refusing it. The error
    // goes to the client's reply and no subscription is left behind.
    {
        remote_cases::Rig r;
        // 128 fits the too_large error (70 bytes for "/kitchen") but not the
        // snapshot (238): a smaller limit would truncate the error itself,
        // which answers into the same limited buffer.
        r.gateway.config().maxResponse = 128;
        std::vector<std::string> lines;
        tesser::StreamSubscriber stream(r.gateway, [&](const tesser::StreamSubscriber::Piece& p) {
            lines.push_back(p.str());
            return true;
        });
        tesser::Request req;
        req.path = "/kitchen";
        tesser::StringReply error;
        std::thread remote = answerer(r);
        CHECK_EQ(stream.open(req, error), Status::TooLarge);
        remote.join();
        r.net.run();  // the unsubscribe open() sent while giving up
        CHECK_EQ(error.status, Status::TooLarge);
        CHECK_EQ(error.body, "{\"error\":\"too_large\",\"path\":\"/kitchen\",\"message\":\"response too large\"}");
        CHECK(lines.empty());
        CHECK_EQ(r.gateway.pending(), 0);
        CHECK_EQ(r.gatewayEnd.pendingCalls(), 0u);
        CHECK_EQ(r.device.api.subscriptionCount(), 0u);
        // The gateway still serves.
        CHECK_EQ(r.ask("{\"id\":1,\"op\":\"get\",\"path\":\"/kitchen/lamp\",\"keys\":\"on\"}"),
                 "{\"id\":1,\"status\":\"ok\",\"body\":{\"on\":false}}");
    }
    {
        remote_cases::Rig r;
        std::vector<std::string> lines;
        tesser::StreamSubscriber stream(r.gateway, [&](const tesser::StreamSubscriber::Piece& p) {
            lines.push_back(p.str());
            return true;
        });
        tesser::Request req;
        req.path = "/kitchen/nope";
        tesser::StringReply error;
        std::thread remote = answerer(r);
        CHECK_EQ(stream.open(req, error), Status::NotFound);
        remote.join();
        CHECK_EQ(error.status, Status::NotFound);
        CHECK_EQ(error.body, "{\"error\":\"not_found\",\"path\":\"/kitchen/nope\",\"message\":\"no such node\"}");
        CHECK(lines.empty());
        CHECK_EQ(r.gateway.pending(), 0);
        CHECK_EQ(r.gatewayEnd.pendingCalls(), 0u);
        CHECK_EQ(r.device.api.subscriptionCount(), 0u);
    }
}

// The same open() that times out: a streamed subscription below a remote
// node that doesn't answer during the wait. No answerer thread and nothing
// runs the link while open() waits out Config::deferTimeoutMs, so the
// open's call is never answered: open() gives up — Timeout, "the remote
// node didn't answer", the waiting subscription dropped. When the link runs,
// the device answers the call that went out before the wait ended; the
// answer lands on the abandoned OpenState and is dropped: nothing is
// streamed, no subscription is left on either side, and the gateway still
// serves.
TEST(stream_remote_open_timeout) {
    remote_cases::Rig r;
    r.gateway.config().deferTimeoutMs = 50;  // a short wait; the default is 10 s
    std::vector<std::string> lines;
    tesser::StreamSubscriber stream(r.gateway, [&](const tesser::StreamSubscriber::Piece& p) {
        lines.push_back(p.str());
        return true;
    });
    tesser::Request req;
    req.path = "/kitchen/lamp";
    tesser::StringReply error;
    CHECK_EQ(stream.open(req, error), Status::Timeout);
    CHECK_EQ(error.status, Status::Timeout);
    CHECK_EQ(error.body, "{\"error\":\"timeout\",\"reason\":\"no_answer\",\"path\":\"/kitchen/lamp\","
                         "\"message\":\"the remote node didn't answer\"}");
    CHECK(lines.empty());
    CHECK_EQ(r.gateway.subscriptionCount(), 0u);
    // The late answer: the link runs now, and the device answers the
    // subscribe that went out during the wait. The OpenState is abandoned:
    // the answer is dropped, not streamed, and the released upstream goes
    // away with it.
    r.net.run();
    CHECK(lines.empty());
    CHECK_EQ(r.gateway.subscriptionCount(), 0u);
    CHECK_EQ(r.device.api.subscriptionCount(), 0u);
    CHECK_EQ(r.gatewayEnd.pendingCalls(), 0u);
    // The gateway still serves.
    CHECK_EQ(r.ask("{\"id\":1,\"op\":\"get\",\"path\":\"/kitchen/lamp\",\"keys\":\"on\"}"),
             "{\"id\":1,\"status\":\"ok\",\"body\":{\"on\":false}}");
}
#endif

}  // namespace api_stream_gap
