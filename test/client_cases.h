// ApiClient: LocalClient against an API in the same process, PeerClient over
// the in-memory datagram link.
#pragma once

#include <string>
#include <vector>

#include "core_cases.h"
#include "datagram_cases.h"

namespace client_cases {

using datagram_cases::addr;
using tesser::Status;

struct Log {
    std::vector<std::string> lines;
    tesser::ApiClient::ResponseHandler handler() {
        return [this](Status s, JsonVariantConst body) {
            std::string b;
            serializeJson(body, b);
            lines.push_back(std::string(tesser::toString(s)) + " " + b);
        };
    }
    void watch(tesser::ApiClient& c) {
        c.onNotification([this](JsonObjectConst env) {
            std::string e;
            serializeJson(env, e);
            lines.push_back(e);
        });
    }
    std::string last() const { return lines.empty() ? "" : lines.back(); }
};

TEST(client_local) {
    cases::Device d;
    tesser::LocalClient c(d.api);
    Log log;
    log.watch(c);
    tesser::Query q;
    q.keys = "on";
    CHECK(c.get("/lamp", log.handler(), q));
    CHECK(c.set("/lamp/brightness", "300", log.handler()));
    CHECK(!c.set("/lamp/brightness", "{nope", log.handler()));  // not JSON: not sent
    // Nothing runs before process(), in the caller's task.
    CHECK_EQ(log.lines.size(), 0u);
    CHECK_EQ(c.queued(), 2u);
    CHECK_EQ(c.process(), 2u);
    CHECK_EQ(log.lines.size(), 2u);
    if (log.lines.size() == 2) {
        CHECK_EQ(log.lines[0], "ok {\"on\":false}");
        CHECK(log.lines[1].find("invalid_value {\"error\":\"invalid_value\"") == 0);
    }

    // Subscriptions: the snapshot as a response, then change notifications.
    CHECK(c.subscribe("/lamp", log.handler()));
    c.process();
    CHECK_EQ(log.last(), "ok {\"on\":false,\"brightness\":128,\"label\":\"desk\"}");
    cases::set(d.api, "/lamp/on", "true");
    d.api.poll(1000);
    CHECK_EQ(c.process(), 1u);
    CHECK_EQ(log.last(), "{\"op\":\"change\",\"path\":\"/lamp\",\"body\":{\"on\":true}}");

    // A slow client loses notifications beyond its queue, and is told.
    tesser::LocalClient small(d.api, 1);
    Log slow;
    slow.watch(small);
    small.subscribe("/lamp", nullptr);
    small.process();
    cases::set(d.api, "/lamp/brightness", "1");
    d.api.poll(1100);
    cases::set(d.api, "/lamp/brightness", "2");
    d.api.poll(1200);
    cases::set(d.api, "/lamp/brightness", "3");
    d.api.poll(1300);
    small.process();
    CHECK_EQ(slow.lines.size(), 1u);
    cases::set(d.api, "/lamp/brightness", "4");
    d.api.poll(1400);
    small.process();
    CHECK(slow.last().find("\"overflow\":true") != std::string::npos);

    // Destroying a client drops its subscriptions.
    size_t before = d.api.subscriptionCount();
    { tesser::LocalClient gone(d.api); gone.subscribe("/sensors", nullptr); }
    CHECK_EQ(d.api.subscriptionCount(), before);
}

TEST(client_local_deferred_and_auth) {
    tesser::Api api;
    tesser::Pending held;
    int secret = 1;
    api.action("slow", [&](tesser::Call& call) { held = call.defer(); });
    api.value("secret", secret);
    api.authorize(tesser::authorizers::readOnlyUnlessAuthenticated());
    tesser::LocalClient c(api);
    Log log;
    c.set("/slow", "", log.handler());
    CHECK_EQ(c.process(), 0u);
    held.reply(42);
    CHECK_EQ(c.process(), 1u);
    CHECK_EQ(log.last(), "ok 42");

    c.set("/secret", "2", log.handler());
    c.setAuthenticated(false);
    c.set("/secret", "3", log.handler());
    c.process();
    CHECK_EQ(secret, 2);
    CHECK(log.last().find("unauthorized") == 0);

    // A reply that arrives after the client is gone is dropped.
    {
        tesser::LocalClient brief(api);
        brief.set("/slow", "", log.handler());
    }
    held.reply(1);
}

// Replies nest as deep as the node wrote them, whatever maxDepth says:
// a schema takes two or three JSON levels per tree level.
TEST(client_deep_replies) {
    cases::DeepTree t;
    std::string schema = cases::get(t.api, "/", cases::schema()).body;
    std::string value = cases::get(t.api, "/").body;
    CHECK(schema.find("\"ip\":{\"type\":\"integer\",\"writable\":true}") != std::string::npos);

    tesser::LocalClient c(t.api);
    Log log;
    log.watch(c);
    CHECK(c.get("/", log.handler(), cases::schema()));
    CHECK(c.get("/", log.handler()));
    c.process();
    CHECK_EQ(log.lines.size(), 2u);
    if (log.lines.size() == 2) {
        CHECK_EQ(log.lines[0], "ok " + schema);
        CHECK_EQ(log.lines[1], "ok " + value);
    }

    // Request bodies as deep as the tree, and notifications that deep.
    CHECK(c.subscribe("/", log.handler()));
    CHECK(c.set("/", "{\"a\":{\"b\":{\"c\":{\"d\":{\"e\":{\"f\":{\"g\":{\"h\":{\"networks\":[{\"ssid\":\"home\",\"static\":"
                     "{\"addr\":{\"ip\":7}}}]}}}}}}}}}",
                log.handler()));
    c.process();
    CHECK_EQ(t.networks[0].ip, 7);
    t.api.poll(1000);
    c.process();
    CHECK(log.last().find("{\"op\":\"change\"") == 0);
    CHECK(log.last().find("\"ip\":7") != std::string::npos);

    // The same through a peer.
    datagram_cases::Net net;
    tesser::DatagramEndpoint server(&t.api, tesser::TransportKind::NowTP, net.sender(addr(2)), net.clockFn());
    tesser::DatagramEndpoint ep(nullptr, tesser::TransportKind::NowTP, net.sender(addr(1)), net.clockFn());
    net.nodes = {{addr(1), &ep}, {addr(2), &server}};
    tesser::PeerClient p(ep, addr(2));
    Log remote;
    p.get("/", remote.handler(), cases::schema());
    net.run();
    p.process();
    CHECK_EQ(remote.last(), "ok " + schema);
}

TEST(client_peer) {
    cases::Device d;
    datagram_cases::Net net;
    tesser::DatagramEndpoint server(&d.api, tesser::TransportKind::NowTP, net.sender(addr(2)), net.clockFn());
    tesser::DatagramEndpoint ep(nullptr, tesser::TransportKind::NowTP, net.sender(addr(1)), net.clockFn());
    net.nodes = {{addr(1), &ep}, {addr(2), &server}};
    Log log;
    {
        tesser::PeerClient c(ep, addr(2));
        log.watch(c);
        CHECK(c.get("/lamp/on", log.handler()));
        CHECK(c.subscribe("/lamp", log.handler()));
        net.run();
        CHECK_EQ(log.lines.size(), 0u);  // queued until process()
        CHECK_EQ(c.process(), 2u);
        CHECK_EQ(log.lines.size(), 2u);
        if (log.lines.size() == 2) CHECK_EQ(log.lines[0], "ok false");
        CHECK_EQ(d.api.subscriptionCount(), 1u);

        cases::set(d.api, "/lamp/brightness", "9");
        d.api.poll(1000);
        net.run();
        c.process();
        CHECK_EQ(log.last(), "{\"op\":\"change\",\"path\":\"/lamp\",\"body\":{\"brightness\":9}}");

        // A peer that doesn't answer: the call times out.
        net.dropAll = true;
        CHECK(c.get("/lamp", log.handler()));
        net.clock += 4000;
        ep.process();
        c.process();
        CHECK_EQ(log.last(), "timeout null");
        net.dropAll = false;
    }
    // The client's subscriptions are undone when it goes.
    net.run();
    CHECK_EQ(d.api.subscriptionCount(), 0u);
    CHECK_EQ(ep.pendingCalls(), 0u);
}

// The known-path branch of PeerClient::request's queue lambda (client.cpp
// 157-160). A PeerClient over the in-memory datagram link subscribes to a path
// twice: the second subscribe finds the path already tracked and takes the
// known-path branch without adding a second entry (dedup). Unsubscribing takes
// the same branch and erases that one entry. The server dedups the second
// subscribe too (Api::addSubscription, Leo's call 2026-12-19), so
// d.api.subscriptionCount() runs 1 -> 1 -> 0 and the client's tracked set is
// empty by the time its destructor runs.
TEST(client_peer_sub_dedup) {
    cases::Device d;
    datagram_cases::Net net;
    tesser::DatagramEndpoint server(&d.api, tesser::TransportKind::NowTP, net.sender(addr(2)), net.clockFn());
    tesser::DatagramEndpoint ep(nullptr, tesser::TransportKind::NowTP, net.sender(addr(1)), net.clockFn());
    net.nodes = {{addr(1), &ep}, {addr(2), &server}};
    Log log;
    {
        tesser::PeerClient c(ep, addr(2));
        CHECK(c.subscribe("/lamp", log.handler()));
        net.run();
        c.process();
        CHECK_EQ(d.api.subscriptionCount(), 1u);  // the first subscribe is tracked

        // Second subscribe to the same path: the known-path branch must dedup
        // and keep the one tracked entry (client.cpp 157-160).
        CHECK(c.subscribe("/lamp", log.handler()));
        net.run();
        c.process();
        CHECK_EQ(d.api.subscriptionCount(), 1u);  // the server's addSubscription dedups: nothing added

        // Unsubscribe: the known-path branch erases the tracked entry (159) and
        // the server drops the path's subscriptions.
        CHECK(c.unsubscribe("/lamp", log.handler()));
        net.run();
        c.process();
        CHECK_EQ(d.api.subscriptionCount(), 0u);
    }
    // The client is gone. Its unsubscribe emptied the tracked set, so the
    // destructor has nothing left to undo and no call is pending.
    net.run();
    CHECK_EQ(d.api.subscriptionCount(), 0u);
    CHECK_EQ(ep.pendingCalls(), 0u);
}

// A double-subscribe to one path notifies twice per change unless the server
// dedups it: Api::addSubscription kept one subscription per subscribe request,
// and both fanned out on poll(), while the client's own tracked set dedups the
// path (client.cpp 157-162). Leo's call (2026-12-19): a second subscribe to
// the same path by the same subscriber adds nothing, one change notifies once,
// and one unsubscribe removes the subscription. Both halves are pinned here.
TEST(client_peer_double_sub) {
    cases::Device d;
    datagram_cases::Net net;
    tesser::DatagramEndpoint server(&d.api, tesser::TransportKind::NowTP, net.sender(addr(2)), net.clockFn());
    tesser::DatagramEndpoint ep(nullptr, tesser::TransportKind::NowTP, net.sender(addr(1)), net.clockFn());
    net.nodes = {{addr(1), &ep}, {addr(2), &server}};
    Log log;
    {
        tesser::PeerClient c(ep, addr(2));
        log.watch(c);
        CHECK(c.subscribe("/lamp", log.handler()));
        CHECK(c.subscribe("/lamp", log.handler()));  // the second subscribe: the card's bug
        net.run();
        c.process();
        CHECK_EQ(d.api.subscriptionCount(), 1u);  // the second subscribe added nothing

        // One change to a watched key: one notification, not one per
        // subscription.
        cases::set(d.api, "/lamp/on", "true");
        d.api.poll(1000);
        net.run();
        c.process();

        // How many change notifications did that one change produce?
        size_t changes = 0;
        for (const std::string& line : log.lines)
            if (line.find("{\"op\":\"change\"") == 0) changes++;
        CHECK_EQ(changes, 1u);
        CHECK_EQ(log.last(), "{\"op\":\"change\",\"path\":\"/lamp\",\"body\":{\"on\":true}}");

        // One unsubscribe removes the subscription.
        CHECK(c.unsubscribe("/lamp", log.handler()));
        net.run();
        c.process();
        CHECK_EQ(d.api.subscriptionCount(), 0u);
    }
    // The client is gone with nothing left to undo.
    net.run();
    CHECK_EQ(d.api.subscriptionCount(), 0u);
}

}  // namespace client_cases
