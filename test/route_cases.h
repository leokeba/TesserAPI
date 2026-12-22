// Routes and streamed sets: a master reaching a device over UDP and NowTP,
// failing over between them, streaming state in order over lossy links, and
// the device noticing when its master is gone.
#pragma once

#include <string>
#include <vector>

#include "core_cases.h"
#include "datagram_cases.h"
#include "udp_cases.h"

namespace route_cases {

using tesser::DatagramEndpoint;
using tesser::PeerAddress;
using tesser::RemoteNode;
using tesser::Status;
using tesser::TransportKind;
using tesser::UdpLink;
using udp_cases::ip;

inline std::string hex(const uint8_t* b, size_t n) {
    std::string s;
    char h[3];
    for (size_t i = 0; i < n; i++) {
        snprintf(h, sizeof(h), "%02x", b[i]);
        s += h;
    }
    return s;
}

// Whether any of these routes goes through `peer`.
inline bool hasPeer(const std::vector<RemoteNode::Route>& routes, const PeerAddress& p) {
    for (const RemoteNode::Route& r : routes)
        if (r.peer == p) return true;
    return false;
}

// A device at 192.168.1.20 and MAC addr(0x7c), and a master at 192.168.1.1
// and addr(1) that mounts it under /peers over both links. One clock (the
// UDP network's) drives everything.
struct Rig {
    tesser::Api dev;
    int level = 0;
    bool on = false;
    std::vector<int> applied;  // levels in the order the device applied them
    std::string writer;        // the device of the last client that wrote the level
    udp_cases::Net net;
    datagram_cases::Net radio;
    UdpLink devUdp;
    DatagramEndpoint devNow;
    tesser::Api master;
    tesser::Object& peers;
    UdpLink gwUdp;
    DatagramEndpoint gwNow;
    PeerAddress mac = datagram_cases::addr(0x7c);
    PeerAddress masterMac = datagram_cases::addr(1);

    Rig()
        : devUdp(&dev, net.sender(ip(20)), net.clockFn()),
          devNow(&dev, TransportKind::NowTP, radio.sender(datagram_cases::addr(0x7c)), net.clockFn()),
          peers(master.object("peers")),
          gwUdp(&master, net.sender(ip(1)), net.clockFn()),
          gwNow(&master, TransportKind::NowTP, radio.sender(datagram_cases::addr(1)), net.clockFn()) {
        auto& out = dev.object("out");
        out.value(
            "level", [this] { return level; },
            [this](int v) {
                applied.push_back(v);
                level = v;
                const tesser::Client* c = dev.currentClient();
                writer = c ? hex(c->device, c->deviceLength) : "?";
            });
        out.value("on", on);
        net.nodes = {{ip(20), &devUdp}, {ip(1), &gwUdp}};
        radio.nodes = {{mac, &devNow}, {masterMac, &gwNow}};
        devUdp.setName("lamp");
        devUdp.setDeviceId(mac.bytes);
        devUdp.advertise();
        gwUdp.setName("master");
        gwUdp.setDeviceId(masterMac.bytes);
        gwUdp.advertise();
        gwNow.mountPeers(peers);
        gwUdp.mountPeers(peers);
        net.start();
        gwNow.peerSeen(mac, "lamp", dev.schemaHash());  // NowTP discovery
        run();
    }
    void run() {
        for (int i = 0; i < 10; i++) {
            net.run();
            radio.run();
        }
    }
    // UDP's nodes sleep between deadlines, as their workers do (Net::advance()).
    void advance(uint32_t ms) {
        for (uint32_t t = 0; t < ms; t += 10) {
            net.clock += 10;
            for (int i = 0; i < 10; i++) {
                net.settle();
                radio.run();
            }
        }
    }
    RemoteNode& node() { return *RemoteNode::byDevice(peers, mac); }
    TransportKind kind() {
        RemoteNode::Route r;
        return node().route(r) ? r.kind() : TransportKind::Local;
    }
    std::string stub() {
        tesser::Query q = cases::schema(1);
        q.keys = "lamp";
        return cases::get(master, "/peers", q).body;
    }
};

// Restores the library-wide settings a test changed.
struct Defaults {
    ~Defaults() {
        RemoteNode::setDefaultRouteOrder({});
        RemoteNode::onStateChange(nullptr);
        RemoteNode::onAccess(nullptr);
    }
};

TEST(route_one_node_per_device) {
    Defaults d;
    Rig r;
    // One node, a route per link, in the order they were announced (UDP
    // first here).
    CHECK_EQ(cases::get(r.master, "/peers", cases::depth(1)).body, "{\"lamp\":null}");
    CHECK(RemoteNode::byDevice(r.peers, r.mac) != nullptr);
    CHECK(RemoteNode::byDevice(r.peers, datagram_cases::addr(0x7d)) == nullptr);
    std::vector<RemoteNode::Route> routes = r.node().routes();
    CHECK_EQ(routes.size(), 2u);
    CHECK(routes[0].kind() == TransportKind::Udp);
    CHECK(routes[0].peer == ip(20));
    CHECK(routes[1].kind() == TransportKind::NowTP);
    CHECK(r.kind() == TransportKind::Udp);
    // The default order, then the node's own.
    RemoteNode::setDefaultRouteOrder({TransportKind::NowTP});
    CHECK(r.kind() == TransportKind::NowTP);
    CHECK(r.node().routes()[0].kind() == TransportKind::NowTP);
    r.node().routeOrder({TransportKind::Udp, TransportKind::NowTP});
    CHECK(r.kind() == TransportKind::Udp);
    r.node().routeOrder({});
    CHECK(r.kind() == TransportKind::NowTP);
    RemoteNode::setDefaultRouteOrder({TransportKind::Udp, TransportKind::NowTP});
    CHECK(r.kind() == TransportKind::Udp);
    // The stub shows the route in use and the device.
    char hash[9];
    snprintf(hash, sizeof(hash), "%08lx", static_cast<unsigned long>(r.dev.schemaHash()));
    CHECK_EQ(r.stub(), std::string("{\"type\":\"object\",\"children\":{\"lamp\":{\"type\":\"remote\",\"route\":"
                                   "\"udp\",\"schema\":\"") +
                           hash + "\",\"id\":\"10521c75f37c\",\"protocol\":2}}}");
    // Requests go that way, and time the round trip.
    tesser::LocalClient client(r.master);
    udp_cases::Result got;
    client.get("/peers/lamp/out/level", [&](Status s, JsonVariantConst body) {
        got.calls++;
        got.status = s;
        serializeJson(body, got.body);
    });
    for (int i = 0; i < 5; i++) {
        r.run();
        client.process();
    }
    CHECK_EQ(got.status, Status::Ok);
    CHECK_EQ(got.body, "0");
    CHECK_EQ(r.gwNow.stats().requests + r.gwNow.stats().responses, 0u);
    CHECK(r.node().routes()[0].heardMs > 0);
}

TEST(route_mount_under_several_parents) {
    // An endpoint mounts its peers under every parent it was given: here
    // UDP's alone under /lan, next to /peers where both links meet.
    Defaults d;
    Rig r;
    auto& lan = r.master.object("lan");
    r.gwUdp.mountPeers(lan);
    r.gwUdp.mountPeers(r.peers, 0);  // again: no second mount
    r.advance(5100);                  // the next advertisement
    CHECK_EQ(cases::get(r.master, "/lan", cases::depth(1)).body, "{\"lamp\":null}");
    CHECK_EQ(cases::get(r.master, "/peers", cases::depth(1)).body, "{\"lamp\":null}");
    CHECK_EQ(RemoteNode::byDevice(lan, r.mac)->routes().size(), 1u);
    CHECK_EQ(r.node().routes().size(), 2u);
}

TEST(route_hooks_per_api) {
    // Each Api has its own hooks and route order (Api::remoteHooks()), with
    // several handlers each: two applications in one program don't replace
    // each other's. The process-wide ones still hear every node.
    Defaults d;
    RemoteNode::setDefaultRouteOrder({TransportKind::NowTP, TransportKind::Udp});
    Rig r;
    r.master.remoteHooks().setRouteOrder({TransportKind::Udp, TransportKind::NowTP});
    r.run();
    CHECK(r.kind() == TransportKind::Udp);  // the Api's, over the process-wide
    CHECK(r.node().api() == &r.master);
    std::vector<std::string> heard;
    auto first = r.master.remoteHooks().onStateChange([&](RemoteNode& node) {
        heard.push_back(std::string("first ") + (node.online() ? "online" : "offline"));
    });
    r.master.remoteHooks().onStateChange([&](RemoteNode&) { heard.push_back("second"); });
    r.dev.remoteHooks().onStateChange([&](RemoteNode&) { heard.push_back("other api"); });
    RemoteNode::onStateChange([&](RemoteNode&) { heard.push_back("process"); });
    // UDP goes: the node fails over to NowTP, and says so once to each.
    r.net.lose = [](const udp_cases::Net::Datagram&) { return true; };
    CHECK_EQ(r.node().stream("/out", "{\"level\":2}"), Status::Ok);
    r.advance(3100);
    CHECK(r.kind() == TransportKind::NowTP);
    CHECK((heard == std::vector<std::string>{"process", "first online", "second"}));
    // Removed, a handler hears no more; the order follows the Api's at once.
    r.master.remoteHooks().remove(first);
    heard.clear();
    r.net.lose = nullptr;
    r.advance(5100);
    CHECK(r.kind() == TransportKind::Udp);
    CHECK((heard == std::vector<std::string>{"process", "second"}));
    r.master.remoteHooks().setRouteOrder({TransportKind::NowTP, TransportKind::Udp});
    CHECK(r.kind() == TransportKind::NowTP);
}

TEST(route_hooks_per_api_access) {
    // The Api's own access hook hears its nodes' token answers (docs/
    // DESIGN.md section 14.3), and remove() takes it out again.
    Defaults d;
    Rig r;
    r.dev.object("out").writeAccess(tesser::Access::Admin);
    r.dev.authenticate([](std::string_view t) {
        return t == "good" ? tesser::Access::Admin : tesser::Access::Public;
    });
    RemoteNode& n = r.node();
    std::vector<std::string> heard;
    auto id = r.master.remoteHooks().onAccess([&](RemoteNode& node, Status s, tesser::Access level) {
        CHECK(&node == &n);
        heard.push_back(std::string(tesser::toString(s)) + " " + tesser::toString(level));
    });
    n.setToken("good");
    CHECK_EQ(n.stream("/out", "{\"level\":2}"), Status::Ok);
    r.run();
    CHECK_EQ(r.level, 2);
    CHECK((heard == std::vector<std::string>{"ok admin"}));

    // Removed: the next answer goes unheard.
    r.master.remoteHooks().remove(id);
    heard.clear();
    r.devUdp.stop();
    r.devUdp.start(0x4321);  // a new nonce: the token is presented again
    r.run();
    CHECK_EQ(n.stream("/out", "{\"level\":3}"), Status::Ok);
    r.run();
    CHECK_EQ(r.level, 3);
    CHECK(heard.empty());
}

TEST(route_defaults_reset_access_hook) {
    // ~Defaults() also takes out the process-wide onAccess hook (DESIGN.md
    // section 14.3: one of them, replaced by the next caller), so a case
    // that registers one doesn't leak it into the next case's token answers.
    Rig r;
    r.dev.object("out").writeAccess(tesser::Access::Admin);
    r.dev.authenticate([](std::string_view t) {
        return t == "good" ? tesser::Access::Admin : tesser::Access::Public;
    });
    RemoteNode& n = r.node();
    int calls = 0;
    {
        Defaults d;
        RemoteNode::onAccess([&](RemoteNode&, Status, tesser::Access) { calls++; });
        n.setToken("good");
        CHECK_EQ(n.stream("/out", "{\"level\":1}"), Status::Ok);
        r.run();
        CHECK_EQ(r.level, 1);
        CHECK_EQ(calls, 1);  // the answer to the presented token is heard
    }  // the Defaults goes away: the hook must be reset with it
    r.devUdp.stop();
    r.devUdp.start(0x4321);  // a new nonce: the token is presented again
    r.run();
    CHECK_EQ(n.stream("/out", "{\"level\":2}"), Status::Ok);
    r.run();
    CHECK_EQ(r.level, 2);
    CHECK_EQ(calls, 1);  // no second answer reaches the old handler
}

TEST(route_failover_and_back) {
    Defaults d;
    RemoteNode::setDefaultRouteOrder({TransportKind::Udp, TransportKind::NowTP});
    Rig r;
    RemoteNode& n = r.node();
    std::vector<std::string> states;
    RemoteNode::onStateChange([&](RemoteNode& node) {
        RemoteNode::Route cur;
        node.route(cur);
        states.push_back(std::string(node.online() ? "online " : "offline ") + tesser::toString(cur.kind()));
    });
    r.run();
    CHECK_EQ(n.stream("/out", "{\"level\":1}"), Status::Ok);
    r.run();
    CHECK_EQ(r.level, 1);
    states.clear();

    // The Ethernet cable is pulled: the set in flight, and those after it,
    // go over NowTP once UDP gives up (sendTimeoutMs), in order: the set in
    // flight again, with the newer ones merged on top.
    r.net.lose = [](const udp_cases::Net::Datagram&) { return true; };
    CHECK_EQ(n.stream("/out", "{\"level\":2}"), Status::Ok);
    CHECK_EQ(n.stream("/out", "{\"on\":true}"), Status::Ok);
    CHECK_EQ(n.stream("/out", "{\"level\":3}"), Status::Ok);  // merged with the one above
    CHECK_EQ(n.streaming(), 2u);
    r.advance(2900);
    CHECK_EQ(r.level, 1);
    r.advance(200);
    CHECK(r.kind() == TransportKind::NowTP);
    CHECK(n.online());
    CHECK_EQ(r.level, 3);
    CHECK(r.on);
    CHECK((r.applied == std::vector<int>{1, 3}));
    CHECK_EQ(n.streaming(), 0u);
    CHECK_EQ(n.streamStats().merged, 1u);
    CHECK_EQ(n.streamStats().failed, 0u);
    CHECK((states == std::vector<std::string>{"online nowtp"}));
    CHECK(r.stub().find("\"route\":\"nowtp\"") != std::string::npos);

    // Plugged back: the next advertisement brings UDP back.
    r.net.lose = nullptr;
    r.advance(5100);
    CHECK(r.kind() == TransportKind::Udp);
    CHECK((states == std::vector<std::string>{"online nowtp", "online udp"}));
    uint32_t radioRequests = r.devNow.stats().requests;
    CHECK_EQ(n.stream("/out", "{\"level\":4}"), Status::Ok);
    r.run();
    CHECK_EQ(r.level, 4);
    CHECK_EQ(r.devNow.stats().requests, radioRequests);
}

TEST(route_stream_in_order_under_loss) {
    Defaults d;
    Rig r;
    // UDP only, losing a datagram in three.
    r.radio.dropAll = true;
    r.gwNow.forgetPeer(r.mac);
    r.run();
    CHECK(r.kind() == TransportKind::Udp);
    int count = 0;
    r.net.lose = [&](const udp_cases::Net::Datagram&) { return ++count % 3 == 0; };
    RemoteNode& n = r.node();
    for (int v = 1; v <= 60; v++) {
        // A note on and its note off, sent while a set is in flight: merged.
        char body[48];
        snprintf(body, sizeof(body), "{\"level\":%d,\"on\":%s}", v, v % 2 ? "true" : "false");
        CHECK_EQ(n.stream("/out", body), Status::Ok);
        if (v % 4 == 0) r.advance(10);
    }
    r.advance(3000);
    CHECK_EQ(r.level, 60);
    CHECK(!r.on);
    CHECK(r.net.lost > 0);
    // Never an older value after a newer one.
    bool ordered = true;
    for (size_t i = 1; i < r.applied.size(); i++) ordered = ordered && r.applied[i] > r.applied[i - 1];
    CHECK(ordered);
    CHECK(r.applied.size() < 60u);
    CHECK_EQ(n.streamStats().queued, 60u);
    CHECK_EQ(n.streamStats().merged, 60u - r.applied.size());
    CHECK_EQ(n.streamStats().failed, 0u);
}

TEST(route_stream_queue) {
    Defaults d;
    Rig r;
    RemoteNode& n = r.node();
    CHECK_EQ(n.stream("/out", "not json"), Status::BadRequest);
    // Different paths keep their order; a path above or below one that is
    // queued isn't merged across it.
    r.radio.dropAll = true;  // nothing completes for now
    r.net.lose = [](const udp_cases::Net::Datagram&) { return true; };
    CHECK_EQ(n.stream("/out/level", "1"), Status::Ok);  // in flight
    CHECK_EQ(n.stream("/out/level", "2"), Status::Ok);
    CHECK_EQ(n.stream("/out", "{\"level\":3}"), Status::Ok);
    CHECK_EQ(n.stream("/out/level", "4"), Status::Ok);  // not merged into "2": "/out" is between
    CHECK_EQ(n.stream("/out", "{\"on\":true}"), Status::Ok);  // nor into the "/out" above: "4" is between
    CHECK_EQ(n.streaming(), 5u);
    CHECK_EQ(n.streamStats().merged, 0u);
    n.streamLimit(4);
    CHECK_EQ(n.stream("/out/on", "true"), Status::Busy);
    CHECK_EQ(n.stream("/out", "{\"on\":false}"), Status::Ok);  // the last one queued: merged
    CHECK_EQ(n.streamStats().merged, 1u);

    // Every route lost: the set in flight takes "2" on top of it, and then
    // what is queued is dropped, each with an error.
    std::vector<std::string> errors;
    n.onStreamError([&](const std::string& path, Status s, JsonVariantConst body) {
        errors.push_back(path + " " + tesser::toString(s) + " " + (body["message"] | ""));
    });
    r.gwNow.forgetPeer(r.mac);
    r.advance(3100);
    CHECK(!n.online());
    CHECK_EQ(errors.size(), 4u);
    if (errors.size() == 4) {
        CHECK_EQ(errors[0], "/out/level timeout peer offline");
        CHECK_EQ(errors[3], "/out timeout peer offline");
    }
    CHECK_EQ(n.streaming(), 0u);
    CHECK_EQ(n.streamStats().failed, 4u);
    // Known to be offline: refused at once.
    CHECK_EQ(n.stream("/out/level", "5"), Status::Timeout);
}

TEST(route_stream_unsaved) {
    // A knob on the master sweeping a persisted value on the device: streamed
    // with Query::persist false, the device doesn't rewrite its record.
    Defaults d;
    Rig r;
    tesser::MemoryStorage storage;
    r.dev.object("out").persist();
    r.dev.persistence(storage, 1000);
    r.dev.load();  // nothing stored yet
    auto settle = [&r](uint32_t ms) {
        for (uint32_t t = 0; t < ms; t += 50) {
            r.advance(50);
            r.dev.poll(r.net.clock);
        }
    };
    RemoteNode& n = r.node();
    tesser::Query unsaved;
    unsaved.persist = false;
    for (int v = 1; v <= 20; v++) {
        CHECK_EQ(n.stream("/out", "{\"level\":" + std::to_string(v) + "}", unsaved), Status::Ok);
        settle(100);
    }
    settle(3000);
    CHECK_EQ(r.level, 20);
    CHECK_EQ(storage.saves, 0);

    // A forwarded set carries it too.
    tesser::LocalClient local(r.master);
    Status got = Status::Internal;
    CHECK(local.set("/peers/lamp/out/level", "21", [&got](Status s, JsonVariantConst) { got = s; }, unsaved));
    for (int i = 0; i < 10 && got == Status::Internal; i++) {
        settle(50);
        local.process();
    }
    CHECK_EQ(got, Status::Ok);
    CHECK_EQ(r.level, 21);
    settle(3000);
    CHECK_EQ(storage.saves, 0);

    // Merged with a set that is saved, it is saved: as the device would
    // have done with the two (a save due takes the unsaved value along).
    CHECK_EQ(n.stream("/out", "{\"level\":22}", unsaved), Status::Ok);  // in flight
    CHECK_EQ(n.stream("/out", "{\"level\":23}", unsaved), Status::Ok);
    CHECK_EQ(n.stream("/out", "{\"on\":true}"), Status::Ok);  // merged into "23"
    CHECK_EQ(n.streamStats().merged, 1u);
    settle(3000);
    CHECK_EQ(r.level, 23);
    CHECK(r.on);
    CHECK_EQ(storage.saves, 1);
    CHECK_EQ(storage.records["out"], "{\"level\":23,\"on\":true}");
}

TEST(route_writer_released) {
    // The device tracks who writes /out as one unit, and releases it when
    // that device is lost (docs/DESIGN.md section 14.4).
    Defaults d;
    Rig r;
    tesser::Object& out = r.dev.object("out");
    tesser::Node& level = *out.child("level");
    std::vector<std::string> released;
    r.dev.trackWriter(out, [&](tesser::Node& n, tesser::PeerLoss why) {
        released.push_back(std::string(n.name()) + " " + tesser::toString(why));
        r.on = false;
    });
    // Pressing a key on the device: an action whose handler writes the
    // state, claiming it for whoever called.
    r.dev.action("press", [&r, &level] {
        r.on = true;
        r.dev.wrote(level);
    });
    PeerAddress w;
    CHECK(!r.dev.writerOf(out, w));
    RemoteNode& n = r.node();
    auto writer = [&]() { return r.dev.writerOf(out, w) ? hex(w.bytes, w.length) : std::string("none"); };
    const std::string master = hex(r.masterMac.bytes, r.masterMac.length);

    CHECK_EQ(n.stream("/out/level", "1"), Status::Ok);  // below it
    r.advance(200);
    CHECK_EQ(writer(), master);
    // The node's own page (a client without a device) takes it.
    tesser::LocalClient local(r.dev);
    CHECK(local.set("/out/on", "true"));
    local.process();
    CHECK_EQ(writer(), "none");
    r.dev.writerLost(r.masterMac, tesser::PeerLoss::Goodbye);
    CHECK(released.empty());
    CHECK(r.on);
    // A patch from above takes it back; a set elsewhere doesn't touch it.
    CHECK_EQ(n.stream("/", "{\"out\":{\"on\":false}}"), Status::Ok);
    r.advance(200);
    CHECK_EQ(writer(), master);
    CHECK(local.set("/press", "null"));  // the action's wrote(): local
    local.process();
    CHECK_EQ(writer(), "none");
    tesser::LocalClient remote(r.master);
    CHECK(remote.set("/peers/lamp/press", "null"));
    for (int i = 0; i < 10 && writer() == "none"; i++) {
        r.advance(20);
        remote.process();
    }
    CHECK_EQ(writer(), master);
    // A task of the application (a player), outside any request.
    r.dev.wrote(out);
    CHECK_EQ(writer(), "none");

    CHECK_EQ(n.stream("/out/level", "2"), Status::Ok);
    r.advance(200);
    CHECK_EQ(writer(), master);
    r.dev.writerLost(r.mac, tesser::PeerLoss::Lost);  // another device
    CHECK(released.empty());
    r.dev.writerLost(r.masterMac, tesser::PeerLoss::Restarted);
    CHECK_EQ(released.size(), 1u);
    if (released.size() == 1) CHECK_EQ(released[0], "out restarted");
    CHECK(!r.on);
    CHECK_EQ(writer(), "none");
    r.dev.writerLost(r.masterMac, tesser::PeerLoss::Restarted);  // once
    CHECK_EQ(released.size(), 1u);

    r.dev.untrackWriter(out);
    CHECK_EQ(n.stream("/out/level", "3"), Status::Ok);
    r.advance(200);
    CHECK_EQ(r.level, 3);
    CHECK_EQ(writer(), "none");
}

TEST(route_groups_on_both_links) {
    // One node, two routes: each endpoint's group decides for its own route,
    // and the node goes with its last one (docs/DESIGN.md section 14.1).
    Defaults d;
    Rig r;
    auto nowtpSeen = [&r](const char* group) {
        r.gwNow.peerSeen(r.mac, "lamp", r.dev.schemaHash(), PeerAddress(), 2, 0, group);
        r.run();
    };
    CHECK(r.devUdp.endpoint().setGroup("ballet"));
    nowtpSeen("ballet");
    CHECK(r.gwUdp.endpoint().setGroup("ballet"));
    CHECK(r.gwNow.setGroup("ballet"));
    r.advance(200);
    CHECK(RemoteNode::byDevice(r.peers, r.mac) != nullptr);
    CHECK_EQ(r.node().routes().size(), 2u);
    CHECK_EQ(r.node().group(), "ballet");

    // NowTP's group no longer takes it: the UDP route stays.
    CHECK(r.gwNow.setGroup("fluante"));
    r.advance(200);
    CHECK_EQ(r.node().routes().size(), 1u);
    CHECK(r.kind() == TransportKind::Udp);
    nowtpSeen("ballet");  // announced again: not routed
    CHECK_EQ(r.node().routes().size(), 1u);

    // Neither does UDP's: gone.
    CHECK(r.gwUdp.endpoint().setGroup("fluante"));
    r.advance(200);
    CHECK(RemoteNode::byDevice(r.peers, r.mac) == nullptr);
    CHECK_EQ(cases::get(r.master, "/peers", cases::depth(1)).body, "{}");

    // Back in both: mounted again, both routes.
    CHECK(r.gwUdp.endpoint().setGroup("ballet,fluante"));
    CHECK(r.gwNow.setGroup("ballet,fluante"));
    r.advance(200);
    nowtpSeen("ballet");
    CHECK(RemoteNode::byDevice(r.peers, r.mac) != nullptr);
    if (RemoteNode::byDevice(r.peers, r.mac)) CHECK_EQ(r.node().routes().size(), 2u);
}

TEST(route_peer_lost_on_the_device) {
    Defaults d;
    Rig r;
    // The device knows the master's device: its advertisement over UDP, its
    // address over NowTP.
    CHECK_EQ(hex(r.devUdp.endpoint().deviceOf(ip(1)).bytes, 6), "10521c75f301");
    RemoteNode::setDefaultRouteOrder({TransportKind::NowTP});
    CHECK_EQ(r.node().stream("/out", "{\"level\":7}"), Status::Ok);
    r.run();
    CHECK_EQ(r.writer, "10521c75f301");
    RemoteNode::setDefaultRouteOrder({TransportKind::Udp});
    CHECK_EQ(r.node().stream("/out", "{\"level\":8}"), Status::Ok);
    r.run();
    CHECK_EQ(r.writer, "10521c75f301");
    CHECK_EQ(r.level, 8);
    CHECK(r.devNow.deviceOnline(r.masterMac));
    CHECK(r.devUdp.endpoint().deviceOnline(r.masterMac));
    // Outside a request there is no client.
    CHECK(r.dev.currentClient() == nullptr);

    std::vector<std::string> lost, all;
    r.devUdp.endpoint().onPeerLost([&](const PeerAddress& peer, const PeerAddress& device) {
        all.push_back(tesser::formatUdpAddress(peer) + " " + hex(device.bytes, device.length));
    });
    // The master leaves the LAN (a goodbye): still there over NowTP.
    r.gwUdp.stop();
    r.run();
    CHECK((all == std::vector<std::string>{"192.168.1.1:8484 10521c75f301"}));
    CHECK(!r.devUdp.endpoint().deviceOnline(r.masterMac));
    r.gwUdp.start(0x9999);
    r.run();
    CHECK(r.devUdp.endpoint().deviceOnline(r.masterMac));

    tesser::watchDevices({&r.devUdp.endpoint(), &r.devNow},
                         [&](const PeerAddress&, const PeerAddress& device, tesser::PeerLoss reason) {
                             lost.push_back(hex(device.bytes, 6) + " " + tesser::toString(reason));
                         });
    // The master restarts without a goodbye (a power blip): back at once,
    // and still on NowTP, but whatever it turned on went with its previous
    // run.
    r.gwUdp.start(0x7777);
    r.run();
    CHECK((lost == std::vector<std::string>{"10521c75f301 restarted"}));
    lost.clear();
    r.gwUdp.stop();
    r.run();
    CHECK(lost.empty());
    // Gone from NowTP too: now it is lost.
    r.devNow.forgetPeer(r.masterMac);
    r.devNow.process();
    CHECK((lost == std::vector<std::string>{"10521c75f301 lost"}));
    // A peer forgotten again isn't reported twice.
    r.devNow.forgetPeer(r.masterMac);
    r.devNow.process();
    CHECK_EQ(lost.size(), 1u);
}

TEST(route_master_back_after_a_loss) {
    // A device that lost its master (silent over UDP, a failed delivery
    // over NowTP) counts it online again on its first message, not at its
    // next advertisement: a grace before releasing what it wrote
    // (TesserKIT's peers.grace()) ends as soon as the master's writes come
    // back. How soon they do is the master's: its probe (RemoteNode::probe())
    // or the device's advertisement.
    Defaults d;
    Rig r;
    RemoteNode::setDefaultRouteOrder({TransportKind::Udp});
    r.gwNow.forgetPeer(r.mac);  // UDP only
    r.devNow.forgetPeer(r.masterMac);
    r.run();
    RemoteNode& n = r.node();
    n.probe(500);
    CHECK_EQ(n.stream("/out/level", "1"), Status::Ok);
    r.advance(200);
    CHECK_EQ(r.level, 1);
    std::vector<std::string> lost;
    auto record = DatagramEndpoint::PeerLossHandler(
        [&](const PeerAddress&, const PeerAddress&, tesser::PeerLoss reason) { lost.push_back(tesser::toString(reason)); });
    r.devUdp.endpoint().onPeerLost(record);
    r.devNow.onPeerLost(record);

    // UDP: silent for peerTimeoutMs, then back.
    bool down = true;
    r.net.lose = [&](const udp_cases::Net::Datagram&) { return down; };
    for (int i = 2; i < 300 && r.devUdp.endpoint().deviceOnline(r.masterMac); i++) {
        n.stream("/out/level", std::to_string(i));
        r.advance(100);
    }
    CHECK(!r.devUdp.endpoint().deviceOnline(r.masterMac));
    CHECK((lost == std::vector<std::string>{"silent"}));
    down = false;
    uint32_t t0 = r.net.clock;
    int last = 0;
    for (int i = 50; i < 700 && !r.devUdp.endpoint().deviceOnline(r.masterMac); i++) {
        n.stream("/out/level", std::to_string(i));
        r.advance(10);
        last = i;
    }
    CHECK(r.devUdp.endpoint().deviceOnline(r.masterMac));
    // The master's route comes back with its probe (backed off during a long
    // outage) or the device's next advertisement, then its writes.
    CHECK(r.net.clock - t0 <= UdpLink::Options().advertiseMs + 100);
    r.advance(200);
    CHECK_EQ(r.level, last);

    // NowTP: the device's reply undelivered, then the master's next write.
    RemoteNode::setDefaultRouteOrder({TransportKind::NowTP});
    r.gwNow.peerSeen(r.mac, "lamp", r.dev.schemaHash());
    r.run();
    CHECK_EQ(n.stream("/out/level", "200"), Status::Ok);
    r.run();
    CHECK_EQ(r.level, 200);
    CHECK(r.devNow.deviceOnline(r.masterMac));
    lost.clear();
    r.devNow.sendFailed(r.masterMac, 0, tesser::SendFailure::Undelivered);
    r.devNow.process();
    CHECK((lost == std::vector<std::string>{"failed"}));
    CHECK(!r.devNow.deviceOnline(r.masterMac));
    CHECK_EQ(n.stream("/out/level", "201"), Status::Ok);
    r.run();
    CHECK_EQ(r.level, 201);
    CHECK(r.devNow.deviceOnline(r.masterMac));
}

TEST(route_declared_device) {
    // A node declared by its UDP address takes the device it advertises,
    // and the device's other routes join it instead of mounting it again.
    Defaults d;
    Rig r;
    tesser::Api gw;
    auto& peers = gw.object("peers");
    UdpLink udp(&gw, r.net.sender(ip(2)), r.net.clockFn());
    DatagramEndpoint now(&gw, TransportKind::NowTP, r.radio.sender(datagram_cases::addr(2)), r.net.clockFn());
    r.net.nodes.push_back({ip(2), &udp});
    r.radio.nodes.push_back({datagram_cases::addr(2), &now});
    // Named at run time: the node keeps a copy of the name.
    std::string name = "far-";
    name += "lamp";
    RemoteNode& declared = peers.remote(name, udp.endpoint(), ip(20));
    name = "overwritten";
    std::vector<RemoteNode*> announced;
    RemoteNode::onStateChange([&](RemoteNode& node) { announced.push_back(&node); });
    udp.mountPeers(peers);
    now.mountPeers(peers);
    udp.start(0x2222);
    r.run();
    CHECK_EQ(declared.device().length, 6);
    now.peerSeen(r.mac, "lamp", 1);
    r.run();
    CHECK_EQ(cases::get(gw, "/peers", cases::depth(1)).body, "{\"far-lamp\":null,\"master\":null}");
    CHECK_EQ(declared.routes().size(), 2u);
    CHECK(RemoteNode::byDevice(peers, r.mac) == &declared);
    // Created, then a route added: the hook hears of both.
    CHECK(!announced.empty());
    bool onlyDeclared = true;
    for (RemoteNode* a : announced) {
        onlyDeclared = onlyDeclared && (a == &declared || a == peers.child("master"));
    }
    CHECK(onlyDeclared);
}

TEST(route_tokens) {
    // The device lets admins write /out; the master holds a token for it.
    Defaults d;
    Rig r;
    r.dev.object("out").writeAccess(tesser::Access::Admin);
    r.dev.authenticate([](std::string_view t) {
        return t == "good" ? tesser::Access::Admin : t == "user" ? tesser::Access::User : tesser::Access::Public;
    });
    RemoteNode& n = r.node();
    std::vector<std::string> errors, answers;
    n.onStreamError([&](const std::string&, Status s, JsonVariantConst) { errors.push_back(tesser::toString(s)); });
    RemoteNode::onAccess([&](RemoteNode& node, Status s, tesser::Access level) {
        RemoteNode::Route cur;
        node.route(cur);
        answers.push_back(std::string(tesser::toString(cur.kind())) + " " + tesser::toString(s) + " " +
                          tesser::toString(level));
    });
    auto write = [&](int v) {
        char body[24];
        snprintf(body, sizeof(body), "{\"level\":%d}", v);
        CHECK_EQ(n.stream("/out", body), Status::Ok);
        r.run();
    };
    write(1);
    CHECK_EQ(r.level, 0);
    CHECK((errors == std::vector<std::string>{"unauthorized"}));

    // Presented before the next request, which waits for its answer.
    n.setToken("good");
    write(2);
    CHECK_EQ(r.level, 2);
    CHECK((answers == std::vector<std::string>{"udp ok admin"}));
    CHECK(n.access() == tesser::Access::Admin);
    // On every route.
    n.routeOrder({TransportKind::NowTP});
    write(3);
    CHECK_EQ(r.level, 3);
    CHECK_EQ(answers.size(), 2u);
    CHECK(n.access() == tesser::Access::Admin);
    n.routeOrder({});

    // The device restarts (a new nonce): presented again.
    r.devUdp.stop();
    r.devUdp.start(0x4321);
    r.run();
    write(4);
    CHECK_EQ(r.level, 4);
    CHECK_EQ(answers.size(), 3u);
    // The device forgets the token unseen: "unauthorized", presented again,
    // and the set goes once more.
    r.devUdp.endpoint().forgetPeer(ip(1));
    r.run();
    write(5);
    CHECK_EQ(r.level, 5);
    CHECK_EQ(answers.size(), 4u);
    CHECK_EQ(errors.size(), 1u);

    // A token the device refuses: reported, and the set fails after one
    // more try.
    n.setToken("stale");
    write(6);
    CHECK_EQ(r.level, 5);
    CHECK((answers.back() == "udp ok public"));
    CHECK_EQ(answers.size(), 6u);  // presented, refused; presented again for the retry
    CHECK_EQ(errors.size(), 2u);
    CHECK(n.access() == tesser::Access::Public);
    // A fresh one works at once.
    n.setToken("good");
    write(7);
    CHECK_EQ(r.level, 7);
    CHECK_EQ(n.streamStats().failed, 2u);

    // A large request to a device that took the token isn't kept to go
    // again: if the device forgot the token unseen, it answers
    // "unauthorized", and the token is presented before the next one.
    udp_cases::Result set8;
    r.gwUdp.endpoint().request(ip(20), tesser::Op::Set, "/out/level", "8" + std::string(600, ' '),
                               udp_cases::capture(set8));
    r.run();
    CHECK_EQ(set8.status, Status::Ok);
    CHECK_EQ(r.level, 8);
    r.devUdp.endpoint().forgetPeer(ip(1));
    r.run();
    udp_cases::Result set9;
    r.gwUdp.endpoint().request(ip(20), tesser::Op::Set, "/out/level", "9" + std::string(600, ' '),
                               udp_cases::capture(set9));
    r.run();
    CHECK_EQ(set9.status, Status::Unauthorized);
    CHECK_EQ(r.level, 8);
    udp_cases::Result set10;
    r.gwUdp.endpoint().request(ip(20), tesser::Op::Set, "/out/level", "10" + std::string(600, ' '),
                               udp_cases::capture(set10));
    r.run();
    CHECK_EQ(set10.status, Status::Ok);
    CHECK_EQ(r.level, 10);
}

TEST(route_probe_backoff) {
    // An offline route is probed 5 s after it is lost, then ever less often,
    // up to once a minute; a route lost again starts over.
    datagram_cases::Net net;
    tesser::Api gw;
    int probes = 0;
    DatagramEndpoint ep(
        &gw, TransportKind::NowTP,
        [&](const PeerAddress&, const std::string& m, tesser::Delivery) {
            if (m.find("\"op\":\"get\"") != std::string::npos) probes++;
            return true;
        },
        net.clockFn());
    RemoteNode& ghost = gw.remote("ghost", ep, datagram_cases::addr(9));
    ep.forgetPeer(datagram_cases::addr(9));
    ep.process();
    CHECK(!ghost.online());
    auto until = [&](uint32_t ms) {
        while (net.clock < 1000 + ms) {
            net.clock += 100;
            ep.process();
        }
    };
    std::vector<int> counts;
    for (uint32_t t : {4900u, 5100u, 15100u, 35100u, 75100u, 135100u, 195100u}) {
        until(t);
        counts.push_back(probes);
    }
    CHECK((counts == std::vector<int>{0, 1, 2, 3, 4, 5, 6}));
    // Heard again, then lost: 5 s again.
    ep.peerSeen(datagram_cases::addr(9), "ghost", 1);
    ep.process();
    CHECK(ghost.online());
    ep.forgetPeer(datagram_cases::addr(9));
    ep.process();
    uint32_t lostAt = net.clock;
    while (net.clock < lostAt + 5100) {
        net.clock += 100;
        ep.process();
    }
    CHECK_EQ(probes, 7);
}

// A node reached only over NowTP whose peer is lost the way discovery
// loses one: linkLost() defers the loss while the peer was heard within
// kLossGraceMs (5 s), so the route goes offline but stays listed; five
// probe periods after the last heard message it ages out and is removed,
// and a re-announcement restores it. The peer must be heard first
// (peerSeen), or its route has heardMs 0 and never ages. Mounted under
// /peers, so a re-announcement re-adds the route to the node.
TEST(route_stale_nowtp_route_ages_out) {
    datagram_cases::Net net;
    tesser::Api gw;
    auto& peers = gw.object("peers");
    int probes = 0;
    DatagramEndpoint ep(
        &gw, TransportKind::NowTP,
        [&](const PeerAddress&, const std::string& m, tesser::Delivery) {
            if (m.find("\"op\":\"get\"") != std::string::npos) probes++;
            return true;
        },
        net.clockFn());
    ep.mountPeers(peers);
    ep.peerSeen(datagram_cases::addr(9), "ghost", 1);
    ep.process();
    RemoteNode& ghost = *RemoteNode::byDevice(peers, datagram_cases::addr(9));
    CHECK(ghost.online());
    CHECK_EQ(ghost.routes().size(), 1u);
    uint32_t heardAt = net.clock;

    // Lost the way discovery loses a peer: deferred while heard within
    // the grace, so offline but still listed, not dropped at once.
    ep.linkLost(datagram_cases::addr(9));
    ep.process();
    CHECK(!ghost.online());
    CHECK_EQ(ghost.routes().size(), 1u);
    CHECK(ep.lossPending(datagram_cases::addr(9)));

    auto until = [&](uint32_t target) {
        while (net.clock < target) {
            net.clock += 100;
            ep.process();
        }
    };
    until(heardAt + 4900);  // inside the grace: still listed
    CHECK_EQ(ghost.routes().size(), 1u);
    until(heardAt + 5100);  // grace passed, peer dropped: route lingers
    CHECK_EQ(ghost.routes().size(), 1u);
    until(heardAt + 24900);  // five probe periods from the last heard message
    CHECK_EQ(ghost.routes().size(), 1u);
    until(heardAt + 25100);  // aged out
    CHECK_EQ(ghost.routes().size(), 0u);
    CHECK(!ghost.online());

    // A re-announcement restores the route.
    ep.peerSeen(datagram_cases::addr(9), "ghost", 1);
    ep.process();
    CHECK_EQ(ghost.routes().size(), 1u);
    CHECK(ghost.online());
}

// A probe of a route whose peer doesn't answer is a health check, not an
// application message: it goes out once, unacknowledged, and its loss is
// the route's offline state, not the link's failed count. The 2026-12-10
// HIL run: probes of a peer restarting tripped e2e_udp's nothing_failed
// (failed 0->3, retransmits 18) while every check of the suite passed.
TEST(route_a_dead_route_probe_goes_once) {
    Rig r;
    RemoteNode& ghost = r.master.remote("ghost", r.gwUdp.endpoint(), ip(9));
    r.gwUdp.endpoint().forgetPeer(ip(9));  // nothing lives there: the route goes offline
    r.gwUdp.endpoint().process();
    CHECK(!ghost.online());
    int probes = 0;
    r.net.lose = [&probes](const udp_cases::Net::Datagram& d) {
        if (d.to != ip(9)) return false;
        probes++;
        return true;
    };
    uint32_t failed = r.gwUdp.stats().failed;
    uint32_t retx = r.gwUdp.stats().retransmits;
    r.advance(8600);  // the probe is due 5 s after the route, its next round 10 s later
    CHECK_EQ(probes, 1);
    CHECK_EQ(r.gwUdp.stats().failed - failed, 0u);
    CHECK_EQ(r.gwUdp.stats().retransmits - retx, 0u);
}

// A route to an address the peer no longer announces: the device's UDP
// advertisements stop reaching the master (as when a device reboots onto a
// new AutoIP address — the 2026-12-19 card: gledopto-d, 4.7 d uptime, probed
// gledopto-c's old ethernet address for days, failed 1173→1179, retransmits
// 6704→6738 over ~55 min, the route in /sys/peers the whole time). The route
// must age out after several advertisement periods without the address —
// Leo, 2026-12-19: not just one, so a multi-interface device re-advertising
// doesn't flap — and a route that comes back must be restored. Nothing
// removes a route today: RouteTable::detach (src/tesser/remote_routes.cpp:255)
// is the only removal, and dueProbes (:402) probes an offline route forever.
TEST(route_stale_address_ages_out) {
    Defaults d;
    RemoteNode::setDefaultRouteOrder({TransportKind::Udp, TransportKind::NowTP});
    Rig r;
    RemoteNode& n = r.node();
    CHECK_EQ(n.routes().size(), 2u);
    CHECK(r.kind() == TransportKind::Udp);

    // The device's UDP goes quiet: its advertisements and replies stop
    // reaching the master (everything from it is dropped). The peer times
    // out silent (UdpLink peerTimeoutMs, three advertisement periods), the
    // route goes offline and traffic fails over to NowTP — the offline route
    // is probed while it lingers, as route_a_dead_route_probe_goes_once has.
    uint32_t probes = 0;
    r.net.lose = [&probes](const udp_cases::Net::Datagram& dm) {
        if (dm.from == ip(20)) return true;  // the device's UDP: dropped
        if (dm.to == ip(20)) {
            probes++;  // the master's probes of the stale route
            return false;
        }
        return false;
    };
    r.advance(16000);
    CHECK(r.kind() == TransportKind::NowTP);  // failed over
    CHECK(n.online());
    CHECK(hasPeer(n.routes(), ip(20)));  // offline, not gone

    // Ages out: several advertisement periods without the address (five
    // default periods from the last message: three of silence take it
    // offline, two of grace), it is removed instead of probed forever.
    r.advance(15000);
    CHECK(!hasPeer(n.routes(), ip(20)));
    CHECK_EQ(n.routes().size(), 1u);
    CHECK(n.online());  // NowTP still carries the node

    // Nothing probes the gone address any more (before the fix: one
    // datagram per round, forever — the card's measured cost).
    uint32_t afterRemoval = probes;
    r.advance(25000);  // past the round that would follow: 20 s after the one that took the route
    CHECK_EQ(probes, afterRemoval);

    // Back: the device's next advertisement restores the route (the mount
    // re-adds it; the order puts UDP back in use).
    r.net.lose = nullptr;
    r.advance(6000);
    CHECK(hasPeer(n.routes(), ip(20)));
    CHECK_EQ(n.routes().size(), 2u);
    CHECK(r.kind() == TransportKind::Udp);
    CHECK(n.online());
}

TEST(route_stale_declared_address_is_kept) {
    Defaults d;
    cases::Device dev;
    tesser::Api master;
    auto& peers = master.object("peers");
    udp_cases::Net net;
    UdpLink devUdp(&dev.api, net.sender(ip(20)), net.clockFn());
    UdpLink gwUdp(&master, net.sender(ip(1)), net.clockFn());
    net.nodes = {{ip(20), &devUdp}, {ip(1), &gwUdp}};
    devUdp.setName("lamp");
    devUdp.setDeviceId(datagram_cases::addr(0x7c).bytes);
    devUdp.advertise();
    // Declared by address, as TesserKIT's Peers::declare() does for a peer
    // whose own advertisements don't reach the gateway: not an auto-mounted
    // node, and its route is kept when it goes quiet.
    RemoteNode& n = peers.remote("lamp", gwUdp.endpoint(), ip(20));
    net.start();
    CHECK(n.routeUp(&gwUdp.endpoint(), ip(20)));

    // Silenced past the stale-route window (peerTimeoutMs, then five probe
    // periods from the last heard message): the declared route stays offline.
    net.lose = [](const udp_cases::Net::Datagram& dm) { return dm.from == ip(20); };
    net.advance(16000);
    CHECK(!n.routeUp(&gwUdp.endpoint(), ip(20)));
    net.advance(15000);
    CHECK_EQ(n.routes().size(), 1u);
    CHECK(!n.routeUp(&gwUdp.endpoint(), ip(20)));

    // It answers again: the probe brings the declared route back and the
    // device is reached without the application adding the route again.
    net.lose = nullptr;
    net.advance(20000);
    CHECK(n.routeUp(&gwUdp.endpoint(), ip(20)));
    CHECK_EQ(n.routes().size(), 1u);
    udp_cases::Result got;
    gwUdp.endpoint().request(ip(20), tesser::Op::Get, "/lamp/on", "", udp_cases::capture(got));
    net.run();
    CHECK_EQ(got.status, Status::Ok);
    CHECK_EQ(got.body, "false");
}

TEST(route_order_text) {
    std::vector<tesser::RouteKind> order;
    CHECK(tesser::parseRouteOrder("udp/ethernet, nowtp,udp/wifi , udp", order));
    CHECK_EQ(order.size(), 4u);
    CHECK((order[0] == tesser::RouteKind(TransportKind::Udp, tesser::NetInterface::Ethernet)));
    CHECK((order[1] == tesser::RouteKind(TransportKind::NowTP)));
    CHECK_EQ(tesser::formatRouteOrder(order), "udp/ethernet, nowtp, udp/wifi, udp");
    CHECK(tesser::parseRouteOrder("", order));
    CHECK(order.empty());
    CHECK(tesser::parseRouteOrder("udp/ap", order));
    CHECK_EQ(tesser::formatRouteOrder(order), "udp/ap");
    CHECK(!tesser::parseRouteOrder("udp/lte", order));
    CHECK(!tesser::parseRouteOrder("pigeon", order));
    CHECK(!tesser::parseRouteOrder("udp,,nowtp", order));
    CHECK(!tesser::parseRouteOrder("udp/", order));
    CHECK_EQ(tesser::formatRouteOrder(order), "udp/ap");  // untouched on failure
    // A plain transport covers its routes on every interface.
    CHECK(tesser::RouteKind(TransportKind::Udp).covers(TransportKind::Udp, tesser::NetInterface::Wifi));
    CHECK(!tesser::RouteKind(TransportKind::Udp, tesser::NetInterface::Ethernet)
               .covers(TransportKind::Udp, tesser::NetInterface::Wifi));
}

TEST(route_per_interface) {
    // A device on two subnets, 10.0.0.x by Ethernet and 192.168.1.x by
    // Wi-Fi as the master sees them: one node, a UDP route each, ordered by
    // interface.
    Defaults d;
    cases::Device dev;
    tesser::Api master;
    auto& peers = master.object("peers");
    udp_cases::Net net;
    PeerAddress eth = tesser::udpAddress(10, 0, 0, 20, 8484), wifi = ip(20);
    UdpLink devEth(&dev.api, net.sender(eth), net.clockFn());
    UdpLink devWifi(&dev.api, net.sender(wifi), net.clockFn());
    UdpLink gw(&master, net.sender(ip(1)), net.clockFn());
    gw.endpoint().classifyInterfaces([](const PeerAddress& a) {
        return a.bytes[0] == 10 ? tesser::NetInterface::Ethernet : tesser::NetInterface::Wifi;
    });
    net.nodes = {{eth, &devEth}, {wifi, &devWifi}, {ip(1), &gw}};
    PeerAddress mac = datagram_cases::addr(0x7c);
    for (UdpLink* l : {&devEth, &devWifi}) {
        l->setName("lamp");
        l->setDeviceId(mac.bytes);
        l->advertise();
    }
    gw.mountPeers(peers);
    net.start();
    CHECK_EQ(cases::get(master, "/peers", cases::depth(1)).body, "{\"lamp\":null}");
    RemoteNode& n = *RemoteNode::byDevice(peers, mac);
    std::vector<std::string> names;
    for (const RemoteNode::Route& r : n.routes()) names.push_back(r.name());
    CHECK_EQ(names.size(), 2u);
    auto active = [&] {
        RemoteNode::Route r;
        return n.route(r) ? r.name() : std::string();
    };
    std::vector<tesser::RouteKind> order;
    CHECK(tesser::parseRouteOrder("udp/ethernet, udp/wifi", order));
    RemoteNode::setDefaultRouteOrder(order);
    CHECK_EQ(active(), "udp/ethernet");
    tesser::Query q = cases::schema(1);
    CHECK(cases::get(master, "/peers", q).body.find("\"route\":\"udp/ethernet\"") != std::string::npos);
    CHECK(tesser::parseRouteOrder("udp/wifi", order));
    n.routeOrder(order);
    CHECK_EQ(active(), "udp/wifi");
    n.routeOrder({});

    // Ethernet unplugged: Wi-Fi takes over, writes still in order.
    CHECK_EQ(n.stream("/lamp", "{\"brightness\":10}"), Status::Ok);
    net.run();
    CHECK_EQ(dev.lamp.brightness, 10);
    net.lose = [&](const udp_cases::Net::Datagram& d) { return d.to == eth || d.from == eth; };
    CHECK_EQ(n.stream("/lamp", "{\"brightness\":11}"), Status::Ok);
    net.advance(3200);
    CHECK_EQ(active(), "udp/wifi");
    CHECK_EQ(dev.lamp.brightness, 11);
    // Back: the next advertisement over Ethernet.
    net.lose = nullptr;
    net.advance(5100);
    CHECK_EQ(active(), "udp/ethernet");
}

// One endpoint, two addresses: the device is on two subnets, one UDP
// route each, as in route_per_interface. Silence the Ethernet
// advertisements only: the 10.0.0.20 route goes offline, then ages
// out, while the Wi-Fi route keeps the node online and the endpoint
// keeps the node listed (Mounter::unlistRemote must not fire while a
// route remains). Re-advertising over Ethernet restores that route.
TEST(route_stale_one_of_two_addresses) {
    Defaults d;
    cases::Device dev;
    tesser::Api master;
    auto& peers = master.object("peers");
    udp_cases::Net net;
    PeerAddress eth = tesser::udpAddress(10, 0, 0, 20, 8484), wifi = ip(20);
    UdpLink devEth(&dev.api, net.sender(eth), net.clockFn());
    UdpLink devWifi(&dev.api, net.sender(wifi), net.clockFn());
    UdpLink gw(&master, net.sender(ip(1)), net.clockFn());
    gw.endpoint().classifyInterfaces([](const PeerAddress& a) {
        return a.bytes[0] == 10 ? tesser::NetInterface::Ethernet : tesser::NetInterface::Wifi;
    });
    net.nodes = {{eth, &devEth}, {wifi, &devWifi}, {ip(1), &gw}};
    PeerAddress mac = datagram_cases::addr(0x7c);
    for (UdpLink* l : {&devEth, &devWifi}) {
        l->setName("lamp");
        l->setDeviceId(mac.bytes);
        l->advertise();
    }
    gw.mountPeers(peers);
    net.start();
    RemoteNode& n = *RemoteNode::byDevice(peers, mac);
    CHECK_EQ(n.routes().size(), 2u);
    auto hasRoute = [&](const PeerAddress& peer) {
        for (const RemoteNode::Route& r : n.routes())
            if (r.peer == peer) return true;
        return false;
    };
    CHECK(hasRoute(eth));
    CHECK(hasRoute(wifi));
    CHECK(n.online());

    // The Ethernet advertisements stop reaching the master: nothing
    // from that address arrives, so its heardMs stops advancing. The
    // route goes offline and fails over to Wi-Fi, but lingers as the
    // stale-route case's does.
    net.lose = [&](const udp_cases::Net::Datagram& dm) { return dm.from == eth; };
    net.advance(16000);
    CHECK_EQ(n.routes().size(), 2u);
    CHECK(hasRoute(eth));
    CHECK(n.online());

    // Five probe periods from the last heard message: only the
    // Ethernet route ages out. Wi-Fi keeps the node online and
    // listed, so the endpoint does not unlist it.
    net.advance(15000);
    CHECK_EQ(n.routes().size(), 1u);
    CHECK(!hasRoute(eth));
    CHECK(hasRoute(wifi));
    CHECK(n.online());
    CHECK(RemoteNode::byDevice(peers, mac) == &n);

    // Re-advertising over Ethernet restores that route.
    net.lose = nullptr;
    net.advance(6000);
    CHECK_EQ(n.routes().size(), 2u);
    CHECK(hasRoute(eth));
    CHECK(n.online());
}

TEST(route_own_device_id) {
    // A node shows its own device at the root of its schema, as its stub
    // does on a gateway, outside the hash.
    cases::Device dev;
    uint32_t hash = dev.api.schemaHash();
    CHECK_EQ(cases::get(dev.api, "/", cases::schema(0)).body, "{\"type\":\"object\"}");  // unknown off target
    PeerAddress mac = datagram_cases::addr(0x7c);
    dev.api.setDeviceId(mac.bytes);
    CHECK_EQ(dev.api.deviceIdHex(), "10521c75f37c");
    CHECK_EQ(cases::get(dev.api, "/", cases::schema(0)).body, "{\"type\":\"object\",\"id\":\"10521c75f37c\"}");
    CHECK(cases::get(dev.api, "/lamp", cases::schema(0)).body.find("\"id\"") == std::string::npos);
    CHECK_EQ(dev.api.schemaHash(), hash);
}

TEST(route_loss_wakes_the_other_endpoints_worker) {
    Defaults d;
    Rig r;
    r.advance(1000);
    r.node().routeOrder({{TransportKind::NowTP, tesser::NetInterface::Any}, {TransportKind::Udp, tesser::NetInterface::Any}});
    r.advance(1100);
    CHECK(r.kind() == TransportKind::NowTP);
    // NowTP loses the device: its task runs, and the route in use moves to
    // UDP, whose worker is asleep and has the rest to do (states, subscriptions).
    std::vector<std::string> states;
    RemoteNode::onStateChange([&](RemoteNode& n) {
        RemoteNode::Route route;
        n.route(route);
        states.push_back(tesser::toString(route.kind()));
    });
    r.gwNow.forgetPeer(r.mac);
    r.radio.run();
    CHECK(r.kind() == TransportKind::Udp);
    CHECK(r.net.workers[&r.gwUdp].woken);
    r.net.settle();
    CHECK_EQ(states.size(), 1u);
    if (!states.empty()) CHECK_EQ(states[0], "udp");
}

TEST(route_probes_are_deadlines) {
    Defaults d;
    Rig r;
    RemoteNode& n = r.node();
    constexpr uint32_t none = 1000000;
    auto next = [&](DatagramEndpoint& by) {
        tesser::Deadline at(r.net.clock);
        n.nextTick(by, at);
        return at.delay(none);
    };
    r.advance(100);
    CHECK(r.kind() == TransportKind::Udp);
    CHECK_EQ(next(r.gwUdp.endpoint()), none);  // nothing to do

    // UDP's route is lost: NowTP's endpoint now does the node's work,
    // probing it after probeMs, and the wait doubles.
    r.gwUdp.endpoint().forgetPeer(ip(20));
    r.net.lose = [](const udp_cases::Net::Datagram&) { return true; };
    r.advance(10);
    CHECK(r.kind() == TransportKind::NowTP);
    CHECK_EQ(next(r.gwNow), 5000u);
    CHECK_EQ(next(r.gwUdp.endpoint()), none);
    r.advance(1000);
    CHECK_EQ(next(r.gwNow), 4000u);
    r.advance(4100);
    CHECK(next(r.gwNow) > 9000);
    r.net.lose = nullptr;
}

TEST(route_stream_retry_is_a_deadline) {
    Defaults d;
    Rig r;
    RemoteNode& n = r.node();
    constexpr uint32_t none = 1000000;
    tesser::Deadline at(r.net.clock);
    r.net.lose = [](const udp_cases::Net::Datagram&) { return true; };
    // No call slot for it: the node's tick tries again, soon.
    for (int i = 0; i < 8; i++) {
        CHECK(r.gwUdp.endpoint().request(ip(20), tesser::Op::Get, "/", std::string_view(), [](Status, JsonVariantConst) {}));
    }
    CHECK_EQ(n.stream("/out", "{\"level\":5}"), Status::Ok);
    n.nextTick(r.gwUdp.endpoint(), at);
    CHECK_EQ(at.delay(none), DatagramEndpoint::kRetryMs);
    r.net.lose = nullptr;
}

}  // namespace route_cases
