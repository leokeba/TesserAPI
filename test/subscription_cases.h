// Change tracking, subscriptions and events.
#pragma once

#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include "core_cases.h"
#include "datagram_cases.h"

namespace subscription_cases {

using cases::Resp;
using tesser::Api;
using tesser::Op;
using tesser::Query;
using tesser::Status;

struct FakeSubscriber : tesser::Subscriber {
    std::vector<std::string> messages;
    int failNext = 0;
    bool notify(const std::string& m, tesser::Delivery) override {
        if (failNext > 0) {
            failNext--;
            return false;
        }
        tesser::testing::HeapExempt client;  // the subscriber's own (heap_cases.h)
        messages.push_back(m);
        return true;
    }
    std::string last() const { return messages.empty() ? "" : messages.back(); }
};

// As an admin client, unless `level` says otherwise.
inline Resp request(Api& api, tesser::Subscriber* sub, Op op, const char* path, Query q = Query(),
                    tesser::Access level = tesser::Access::Admin) {
    tesser::Request req;
    req.op = op;
    req.path = path;
    req.query = q;
    req.subscriber = sub;
    req.client.access = level;
    req.client.authenticated = level != tesser::Access::Public;
    tesser::StringReply reply;
    api.handle(req, reply);
    tesser::testing::HeapExempt client;  // the client's copy (heap_cases.h)
    return {reply.status, reply.body};
}

inline Resp subscribe(Api& api, tesser::Subscriber* sub, const char* path, Query q = Query(),
                      tesser::Access level = tesser::Access::Admin) {
    return request(api, sub, Op::Subscribe, path, q, level);
}

// "events": "toast" keeps only the events that carry that ui hint: an
// admin page's toasts without every log line.
TEST(sub_events_with_a_hint) {
    cases::Device d;
    tesser::EventNode& line = d.api.object("log").event("line");
    tesser::EventNode& alert = d.api.object("log").event("alert").ui("toast");
    FakeSubscriber all, toasts;
    Query q;
    q.changes = false;
    CHECK_EQ(subscribe(d.api, &all, "/", q).status, Status::Ok);
    q.eventHint = "toast";
    CHECK_EQ(subscribe(d.api, &toasts, "/", q).status, Status::Ok);
    line.emit(std::string("booted"));
    alert.emit(std::string("hot"));
    CHECK_EQ(all.messages.size(), 2u);
    CHECK_EQ(toasts.messages.size(), 1u);
    CHECK(toasts.messages[0].find("\"hot\"") != std::string::npos);
    // From an envelope: a string; anything else but a boolean is refused.
    tesser::Request r;
    JsonDocument doc;
    tesser::EnvelopeId id;
    const char* message = nullptr;
    std::string text = "{\"id\":1,\"op\":\"sub\",\"path\":\"/\",\"events\":\"toast\"}";
    CHECK_EQ(tesser::parseEnvelope(text, doc, 16, r, id, message), Status::Ok);
    CHECK(r.query.eventHint == "toast");
    text = "{\"id\":1,\"op\":\"sub\",\"path\":\"/\",\"events\":3}";
    CHECK_EQ(tesser::parseEnvelope(text, doc, 16, r, id, message), Status::BadRequest);
}

// An event nobody wants is not rendered: the payload writer runs only
// when a subscriber that passes every filter asks for the event's own
// path (the shared `base` in emitEvent), once for however many share it.
TEST(sub_event_not_rendered_without_events) {
    Api api;
    tesser::EventNode& line = api.object("log").event("line");
    FakeSubscriber s;
    Query q;
    q.events = false;
    CHECK_EQ(subscribe(api, &s, "/", q).status, Status::Ok);
    int calls = 0;
    line.emitWith([&](tesser::JsonWriter& w) {
        calls++;
        w.integer(3);
    });
    CHECK_EQ(calls, 0);
    CHECK_EQ(s.messages.size(), 0u);
}

TEST(sub_event_not_rendered_without_hint) {
    Api api;
    tesser::EventNode& line = api.object("log").event("line");
    FakeSubscriber s;
    Query q;
    q.eventHint = "toast";
    CHECK_EQ(subscribe(api, &s, "/", q).status, Status::Ok);
    int calls = 0;
    line.emitWith([&](tesser::JsonWriter& w) {
        calls++;
        w.integer(3);
    });
    CHECK_EQ(calls, 0);
    CHECK_EQ(s.messages.size(), 0u);
}

TEST(sub_event_rendered_once_for_many) {
    Api api;
    tesser::EventNode& line = api.object("log").event("line");
    FakeSubscriber a, b;
    CHECK_EQ(subscribe(api, &a, "/").status, Status::Ok);
    CHECK_EQ(subscribe(api, &b, "/").status, Status::Ok);
    int calls = 0;
    line.emitWith([&](tesser::JsonWriter& w) {
        calls++;
        w.integer(3);
    });
    CHECK_EQ(calls, 1);
    CHECK_EQ(a.messages.size(), 1u);
    CHECK_EQ(b.messages.size(), 1u);
    if (!a.messages.empty()) CHECK_EQ(a.messages[0], "{\"op\":\"event\",\"path\":\"/log/line\",\"body\":3}");
    if (!b.messages.empty()) CHECK_EQ(b.messages[0], "{\"op\":\"event\",\"path\":\"/log/line\",\"body\":3}");
}

TEST(sub_without_snapshot) {
    cases::Device d;
    FakeSubscriber s;
    Query q;
    q.snapshot = false;
    Resp r = subscribe(d.api, &s, "/lamp", q);
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(r.body, "null");
    cases::set(d.api, "/lamp/on", "true");
    d.api.poll(1000);
    CHECK_EQ(s.last(), "{\"op\":\"change\",\"path\":\"/lamp\",\"body\":{\"on\":true}}");
    q.interval = 5;
    CHECK_EQ(tesser::buildRequestEnvelope(3, Op::Subscribe, "/lamp", q, std::string_view()),
             "{\"id\":3,\"op\":\"sub\",\"path\":\"/lamp\",\"interval\":5,\"snapshot\":false,\"v\":2}");
}

TEST(sub_snapshot_and_changes) {
    cases::Device d;
    FakeSubscriber s;
    Resp r = subscribe(d.api, &s, "/lamp");
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(r.body, "{\"on\":false,\"brightness\":128,\"label\":\"desk\"}");
    CHECK_EQ(d.api.subscriptionCount(), 1u);

    d.api.poll(1000);
    CHECK_EQ(s.messages.size(), 0u);  // nothing changed yet

    CHECK_EQ(cases::set(d.api, "/lamp/brightness", "200").status, Status::Ok);
    d.api.poll(1010);
    CHECK_EQ(s.last(), "{\"op\":\"change\",\"path\":\"/lamp\",\"body\":{\"brightness\":200}}");
    d.api.poll(1020);
    CHECK_EQ(s.messages.size(), 1u);  // delivered once

    // A patch touching two values gives one notification with both.
    cases::set(d.api, "/lamp", "{\"on\":true,\"label\":\"x\"}");
    d.api.poll(1030);
    CHECK_EQ(s.last(), "{\"op\":\"change\",\"path\":\"/lamp\",\"body\":{\"on\":true,\"label\":\"x\"}}");
    // Changes elsewhere don't concern this subscription.
    cases::set(d.api, "/config/level", "9");
    d.api.poll(1040);
    CHECK_EQ(s.messages.size(), 2u);
}

TEST(sub_nested_sparse_patch) {
    cases::Device d;
    FakeSubscriber s;
    subscribe(d.api, &s, "/");
    cases::set(d.api, "/config/numbers/huge", "5");
    cases::set(d.api, "/lamp/on", "true");
    d.api.poll(1000);
    CHECK_EQ(s.last(), "{\"op\":\"change\",\"path\":\"/\",\"body\":{\"lamp\":{\"on\":true},\"config\":{\"numbers\":{\"huge\":5}}}}");
}

TEST(sub_filters_and_leaf) {
    cases::Device d;
    FakeSubscriber keyed, shallow, leaf;
    Query q;
    q.keys = "lamp";
    subscribe(d.api, &keyed, "/", q);
    subscribe(d.api, &shallow, "/config", cases::depth(1));
    subscribe(d.api, &leaf, "/lamp/on");

    cases::set(d.api, "/config/numbers/big", "1");
    cases::set(d.api, "/config/level", "4");
    d.api.poll(1000);
    CHECK_EQ(keyed.messages.size(), 0u);
    CHECK_EQ(shallow.last(), "{\"op\":\"change\",\"path\":\"/config\",\"body\":{\"level\":4}}");
    CHECK_EQ(leaf.messages.size(), 0u);

    cases::set(d.api, "/lamp/on", "true");
    d.api.poll(1010);
    CHECK_EQ(keyed.last(), "{\"op\":\"change\",\"path\":\"/\",\"body\":{\"lamp\":{\"on\":true}}}");
    CHECK_EQ(leaf.last(), "{\"op\":\"change\",\"path\":\"/lamp/on\",\"body\":true}");
}

// Subscribe to /lamp with `exclude` naming one child (on). Change both
// the excluded child and another child (brightness), then poll: the
// notification must carry only the non-excluded child.
TEST(sub_exclude_child_on_change) {
    cases::Device d;
    FakeSubscriber s;
    Query q;
    q.exclude = "on";
    subscribe(d.api, &s, "/lamp", q);

    cases::set(d.api, "/lamp/on", "true");
    cases::set(d.api, "/lamp/brightness", "200");
    d.api.poll(1000);
    CHECK_EQ(s.messages.size(), 1u);
    CHECK_EQ(s.last(), "{\"op\":\"change\",\"path\":\"/lamp\",\"body\":{\"brightness\":200}}");
}

TEST(sub_interval_coalesces) {
    cases::Device d;
    FakeSubscriber s;
    Query q;
    q.interval = 100;
    subscribe(d.api, &s, "/lamp", q);
    cases::set(d.api, "/lamp/brightness", "1");
    d.api.poll(1000);
    CHECK_EQ(s.messages.size(), 1u);
    cases::set(d.api, "/lamp/brightness", "2");
    d.api.poll(1050);
    cases::set(d.api, "/lamp/brightness", "3");
    d.api.poll(1090);
    CHECK_EQ(s.messages.size(), 1u);  // inside the interval
    d.api.poll(1100);
    CHECK_EQ(s.messages.size(), 2u);
    CHECK_EQ(s.last(), "{\"op\":\"change\",\"path\":\"/lamp\",\"body\":{\"brightness\":3}}");
}

TEST(sub_failed_notify_retries_with_overflow) {
    cases::Device d;
    FakeSubscriber s;
    subscribe(d.api, &s, "/lamp");
    s.failNext = 1;
    cases::set(d.api, "/lamp/brightness", "7");
    d.api.poll(1000);
    CHECK_EQ(s.messages.size(), 0u);
    CHECK(s.missed.load());
    cases::set(d.api, "/lamp/on", "true");
    d.api.poll(1010);
    CHECK_EQ(s.messages.size(), 0u);  // put off for 50 ms
    d.api.poll(1050);
    CHECK_EQ(s.last(), "{\"op\":\"change\",\"path\":\"/lamp\",\"body\":{\"on\":true,\"brightness\":7},\"overflow\":true}");
    CHECK(!s.missed.load());
}

TEST(sub_events) {
    Api api;
    auto& btn = api.object("button");
    tesser::EventNode& pressed = btn.event("pressed");
    tesser::EventNode& held = btn.event("held").doc("long press");
    auto& other = api.object("other").event("ping");
    int presses = 0;
    btn.value("presses", presses);

    FakeSubscriber all, button, quiet, unrelated;
    CHECK_EQ(subscribe(api, &all, "/").status, Status::Ok);
    subscribe(api, &button, "/button");
    subscribe(api, &button, "/button/pressed");  // overlapping: still delivered once
    Query noEvents;
    noEvents.events = false;
    subscribe(api, &quiet, "/button", noEvents);
    CHECK_EQ(subscribe(api, &unrelated, "/other/ping").body, "null");

    pressed.emit(3);
    CHECK_EQ(all.last(), "{\"op\":\"event\",\"path\":\"/button/pressed\",\"body\":3}");
    CHECK_EQ(button.messages.size(), 1u);
    CHECK_EQ(quiet.messages.size(), 0u);
    CHECK_EQ(unrelated.messages.size(), 0u);

    held.emit();
    CHECK_EQ(button.last(), "{\"op\":\"event\",\"path\":\"/button/held\",\"body\":null}");
    other.emitWith([](tesser::JsonWriter& w) {
        w.beginObject();
        w.key("n");
        w.integer(1);
        w.endObject();
    });
    CHECK_EQ(unrelated.last(), "{\"op\":\"event\",\"path\":\"/other/ping\",\"body\":{\"n\":1}}");
    CHECK_EQ(all.messages.size(), 3u);
    CHECK_EQ(cases::get(api, "/button", cases::schema()).body,
             "{\"type\":\"object\",\"children\":{\"pressed\":{\"type\":\"event\"},"
             "\"held\":{\"type\":\"event\",\"description\":\"long press\"},\"presses\":{\"type\":\"integer\",\"writable\":true}}}");
    CHECK_EQ(cases::get(api, "/button").body, "{\"presses\":0}");
    CHECK_EQ(cases::set(api, "/button/pressed", "1").status, Status::NotAllowed);
}

// "changes": false: events only, from anywhere under the path.
TEST(sub_events_only) {
    Api api;
    tesser::EventNode& joined = api.object("sys").object("wifi").event("joined");
    int level = 0;
    api.value("level", level);
    cases::Lines lines;
    tesser::LineTransport t(api, [&](const char* data, size_t n) { lines.add(data, n); });
    const char* sub = "{\"id\":1,\"op\":\"sub\",\"path\":\"/\",\"changes\":false,\"snapshot\":false,\"interval\":60000}\n";
    t.feed(sub, strlen(sub));
    CHECK_EQ(lines.out.size(), 1u);
    if (!lines.out.empty()) CHECK_EQ(lines.out[0], "{\"id\":1,\"status\":\"ok\",\"body\":null}");
    CHECK_EQ(api.subscriptionCount(), 1u);

    cases::set(api, "/level", "3");
    api.poll(1000);
    api.poll(70000);
    CHECK_EQ(lines.out.size(), 1u);  // no change notifications, ever
    joined.emit(7);
    CHECK_EQ(lines.out.size(), 2u);
    if (lines.out.size() == 2) CHECK_EQ(lines.out[1], "{\"op\":\"event\",\"path\":\"/sys/wifi/joined\",\"body\":7}");

    const char* bad = "{\"id\":2,\"op\":\"sub\",\"path\":\"/\",\"changes\":0}\n";
    t.feed(bad, strlen(bad));
    CHECK(!lines.out.empty() && lines.out.back().find("changes must be a boolean") != std::string::npos);

    Query q;
    q.changes = false;
    q.snapshot = false;
    CHECK_EQ(tesser::buildRequestEnvelope(3, Op::Subscribe, "/", q, std::string_view()),
             "{\"id\":3,\"op\":\"sub\",\"path\":\"/\",\"changes\":false,\"snapshot\":false,\"v\":2}");
}

TEST(sub_watch_and_changed) {
    Api api;
    int counter = 0, untracked = 0, explicitly = 0;
    api.value("counter", counter).watch();
    api.value("untracked", untracked);
    auto& e = api.value("explicit", explicitly);
    FakeSubscriber s;
    subscribe(api, &s, "/");
    api.poll(1000);  // first sample: no change
    CHECK_EQ(s.messages.size(), 0u);

    counter = 5;
    untracked = 5;
    api.poll(1100);  // before the watch interval
    CHECK_EQ(s.messages.size(), 0u);
    api.poll(1200);
    CHECK_EQ(s.last(), "{\"op\":\"change\",\"path\":\"/\",\"body\":{\"counter\":5}}");

    explicitly = 9;
    e.changed();
    api.poll(1210);
    CHECK_EQ(s.last(), "{\"op\":\"change\",\"path\":\"/\",\"body\":{\"explicit\":9}}");

    // Api::changed(path), and changed() on an object marks everything below.
    CHECK(api.changed("/untracked"));
    CHECK(!api.changed("/nope"));
    api.poll(1220);
    CHECK_EQ(s.last(), "{\"op\":\"change\",\"path\":\"/\",\"body\":{\"untracked\":5}}");
    api.changed("/");
    api.poll(1230);
    CHECK_EQ(s.last(), "{\"op\":\"change\",\"path\":\"/\",\"body\":{\"counter\":5,\"untracked\":5,\"explicit\":9}}");
}

// The example toggles (SerialApi, HttpAndNowTP, http_api): an action that
// flips a value bound to a variable directly must call changed() on the
// kept node, or subscribers are never told and persisted state is not
// saved.
TEST(sub_action_toggle_changed_notifies) {
    Api api;
    bool lampOn = false;
    auto& l = api.object("lamp");
    auto& on = l.value("on", lampOn);
    l.action("toggle", [&on, &lampOn] {
        lampOn = !lampOn;
        on.changed();
    });
    FakeSubscriber s;
    subscribe(api, &s, "/lamp");
    api.poll(1000);  // first sample: no change
    CHECK_EQ(s.messages.size(), 0u);

    CHECK_EQ(request(api, &s, Op::Set, "/lamp/toggle").status, Status::Ok);
    CHECK_EQ(lampOn, true);
    api.poll(1100);
    CHECK_EQ(s.last(), "{\"op\":\"change\",\"path\":\"/lamp\",\"body\":{\"on\":true}}");

    CHECK_EQ(request(api, &s, Op::Set, "/lamp/toggle").status, Status::Ok);
    CHECK_EQ(lampOn, false);
    api.poll(1200);
    CHECK_EQ(s.last(), "{\"op\":\"change\",\"path\":\"/lamp\",\"body\":{\"on\":false}}");
}

// The subscription's snapshot is the watch baseline: a change before the
// first sample is still notified.
TEST(sub_watch_baseline_at_subscribe) {
    Api api;
    int counter = 1;
    api.value("counter", counter).watch();
    FakeSubscriber s;
    CHECK_EQ(subscribe(api, &s, "/").body, "{\"counter\":1}");
    counter = 2;
    api.poll(1000);  // first sample
    CHECK_EQ(s.last(), "{\"op\":\"change\",\"path\":\"/\",\"body\":{\"counter\":2}}");

    // A change while nobody was subscribed is in the next snapshot, and not
    // notified again.
    api.dropSubscriber(&s);
    counter = 3;
    FakeSubscriber t;
    CHECK_EQ(subscribe(api, &t, "/counter").body, "3");
    api.poll(2000);
    CHECK_EQ(t.messages.size(), 0u);
}

TEST(sub_limits_unsub_and_drop) {
    cases::Device d;
    FakeSubscriber s, t;
    // A duplicate subscribe adds nothing (docs/DESIGN.md section 11), so the
    // per-client budget fills with distinct paths.
    CHECK_EQ(subscribe(d.api, &s, "/lamp").status, Status::Ok);
    CHECK_EQ(subscribe(d.api, &s, "/lamp").status, Status::Ok);  // the duplicate: nothing added
    CHECK_EQ(d.api.subscriptionCount(), 1u);
    CHECK_EQ(subscribe(d.api, &s, "/sensors").status, Status::Ok);
    CHECK_EQ(subscribe(d.api, &s, "/config").status, Status::Ok);
    CHECK_EQ(subscribe(d.api, &s, "/config/numbers").status, Status::Ok);
    CHECK_EQ(d.api.subscriptionCount(), 4u);
    CHECK_EQ(subscribe(d.api, &s, "/lamp").status, Status::Busy);  // budget full

    CHECK_EQ(subscribe(d.api, &t, "/lamp/on").status, Status::Ok);
    CHECK_EQ(request(d.api, &s, Op::Unsubscribe, "/lamp").body, "1");
    CHECK_EQ(request(d.api, &s, Op::Unsubscribe, "/lamp").body, "0");
    CHECK_EQ(d.api.subscriptionCount(), 4u);  // s: three, t: one
    d.api.dropSubscriber(&t);
    CHECK_EQ(d.api.subscriptionCount(), 3u);

    CHECK_EQ(subscribe(d.api, nullptr, "/lamp").status, Status::NotAllowed);
    CHECK_EQ(subscribe(d.api, &s, "/lamp/toggle").status, Status::NotAllowed);
    CHECK_EQ(subscribe(d.api, &s, "/nope").status, Status::NotFound);
    CHECK_EQ(subscribe(d.api, &s, "/lamp", cases::keys("nope")).status, Status::NotFound);
    CHECK_EQ(d.api.subscriptionCount(), 3u);  // failed snapshots don't subscribe
}

// At the per-client cap of one line subscriber (maxSubscriptionsPerClient,
// 4 slots), an events-only subscription (changes:false — the launcher's
// events stream on "/") is admitted ahead of a changes-only auxiliary one
// (Leo, 2026-12-19): it evicts a changes-only sub where a changes-only sub
// would itself be refused Busy, and the cap still refuses further changes
// subs. Same shape as sub_limits_unsub_and_drop, on the cap path.
TEST(sub_events_priority_at_cap) {
    cases::Device d;
    FakeSubscriber s;
    // Four changes-only aux subs fill the subscriber's cap (changes stays
    // true, the default; events is off).
    Query aux;
    aux.events = false;
    CHECK_EQ(subscribe(d.api, &s, "/lamp", aux).status, Status::Ok);
    CHECK_EQ(subscribe(d.api, &s, "/sensors", aux).status, Status::Ok);
    CHECK_EQ(subscribe(d.api, &s, "/config", aux).status, Status::Ok);
    CHECK_EQ(subscribe(d.api, &s, "/config/numbers", aux).status, Status::Ok);
    CHECK_EQ(d.api.subscriptionCount(), 4u);
    // The events stream (changes:false, the launcher's "/") is admitted at
    // the cap: it evicts the most recent changes-only aux sub, here
    // /config/numbers. One in, one out: the cap is not raised.
    Query events;
    events.changes = false;
    events.snapshot = false;
    CHECK_EQ(subscribe(d.api, &s, "/", events).status, Status::Ok);
    CHECK_EQ(d.api.subscriptionCount(), 4u);
    // The evicted path notifies no more; the parent /config sub still does.
    s.messages.clear();
    cases::set(d.api, "/config/numbers/big", "5");
    d.api.poll(1000);
    CHECK_EQ(s.messages.size(), 1u);
    if (s.messages.size() == 1)
        CHECK_EQ(s.messages[0], "{\"op\":\"change\",\"path\":\"/config\",\"body\":{\"numbers\":{\"big\":5}}}");
    // The events sub is live: an event under any path reaches it.
    tesser::EventNode& line = d.api.object("log").event("line");
    s.messages.clear();
    line.emit(1);
    CHECK_EQ(s.last(), "{\"op\":\"event\",\"path\":\"/log/line\",\"body\":1}");
    // A changes-only sub is refused at the cap: the evicted slot does not
    // come back to aux subs while the events sub holds it.
    CHECK_EQ(subscribe(d.api, &s, "/config/numbers", aux).status, Status::Busy);
}

// TODO(evicted-sub-signal): an events-only sub admitted at the cap evicts
// a changes-only sub silently today; the victim's subscriber is never told
// and its values stay frozen until reconnect. The evicted subscriber
// should receive an {"op":"evicted","path":P} frame naming the victim,
// in order, before the events sub's snapshot reply, so it can fall back
// (poll, or re-subscribe once a slot frees). Same cap shape as
// sub_events_priority_at_cap, on the FakeSubscriber.
TEST(sub_events_at_cap_notifies_evicted) {
    cases::Device d;
    FakeSubscriber s;
    // Four changes-only aux subs fill the subscriber's cap (changes stays
    // true, the default; events is off).
    Query aux;
    aux.events = false;
    CHECK_EQ(subscribe(d.api, &s, "/lamp", aux).status, Status::Ok);
    CHECK_EQ(subscribe(d.api, &s, "/sensors", aux).status, Status::Ok);
    CHECK_EQ(subscribe(d.api, &s, "/config", aux).status, Status::Ok);
    CHECK_EQ(subscribe(d.api, &s, "/config/numbers", aux).status, Status::Ok);
    CHECK_EQ(d.api.subscriptionCount(), 4u);
    // The events stream (changes:false, the launcher's "/") is admitted at
    // the cap: it evicts the most recent changes-only aux sub, here
    // /config/numbers. One in, one out: the cap is not raised. The victim
    // is told, in order, before the events sub's snapshot reply (snapshot
    // stays on, the default): the evicted frame is the only notification
    // the subscriber has seen when subscribe() returns the snapshot.
    Query events;
    events.changes = false;
    s.messages.clear();
    Resp admitted = subscribe(d.api, &s, "/", events);
    CHECK_EQ(admitted.status, Status::Ok);
    CHECK_EQ(d.api.subscriptionCount(), 4u);
    CHECK_EQ(s.messages.size(), 1u);
    if (s.messages.size() == 1)
        CHECK_EQ(s.messages[0], "{\"op\":\"evicted\",\"path\":\"/config/numbers\"}");
    CHECK(admitted.body.size() > 1 && admitted.body.front() == '{');  // the snapshot reply
}

// A loopback subscription served through a peer (DESIGN.md section 14.1)
// is stored under its local path but carries the client-facing wire path
// (Request::clientPath, stored as Subscription::wirePath). Same cap shape
// as sub_events_at_cap_notifies_evicted: four changes-only aux subs fill
// the cap, with the most recent victim created through the wire path, and
// an events-only sub admitted at the cap evicts it. The evicted frame
// should name the wire path the client subscribed through, not the local
// path.
TEST(sub_evicted_frame_names_wire_path) {
    cases::Device d;
    FakeSubscriber s;
    Query aux;
    aux.events = false;
    CHECK_EQ(subscribe(d.api, &s, "/lamp", aux).status, Status::Ok);
    CHECK_EQ(subscribe(d.api, &s, "/sensors", aux).status, Status::Ok);
    CHECK_EQ(subscribe(d.api, &s, "/config", aux).status, Status::Ok);
    // The victim, as a loopback sub served through a peer: stored under
    // its local path, but the client subscribed through the wire path, so
    // the sub carries wirePath != path.
    tesser::Request victimReq;
    victimReq.op = Op::Subscribe;
    victimReq.path = "/config/numbers";
    victimReq.query = aux;
    victimReq.subscriber = &s;
    victimReq.clientPath = "/peers/peerx/peers/gw/config/numbers";
    victimReq.client.access = tesser::Access::Admin;
    victimReq.client.authenticated = true;
    tesser::StringReply victimReply;
    d.api.handle(victimReq, victimReply);
    CHECK_EQ(victimReply.status, Status::Ok);
    CHECK_EQ(d.api.subscriptionCount(), 4u);
    Query events;
    events.changes = false;
    events.snapshot = false;
    s.messages.clear();
    CHECK_EQ(subscribe(d.api, &s, "/", events).status, Status::Ok);
    CHECK_EQ(d.api.subscriptionCount(), 4u);
    CHECK_EQ(s.messages.size(), 1u);
    if (s.messages.size() == 1)
        CHECK_EQ(s.messages[0],
                 "{\"op\":\"evicted\",\"path\":\"/peers/peerx/peers/gw/config/numbers\"}");
}

// TODO(evicted-sub-signal): a victim made at a ceiling ("sub@user") should
// carry that ceiling in its evicted frame, as its change notifications do,
// so a gateway can tell which of its subscriptions it was. Same cap shape
// as sub_events_at_cap_notifies_evicted, with the victim at Access::User.
TEST(sub_evicted_frame_carries_ceiling) {
    cases::Device d;
    FakeSubscriber s;
    Query aux;
    aux.events = false;
    CHECK_EQ(subscribe(d.api, &s, "/lamp", aux).status, Status::Ok);
    CHECK_EQ(subscribe(d.api, &s, "/sensors", aux).status, Status::Ok);
    CHECK_EQ(subscribe(d.api, &s, "/config", aux).status, Status::Ok);
    Query victim = aux;
    victim.ceiling = tesser::Access::User;
    CHECK_EQ(subscribe(d.api, &s, "/config/numbers", victim).status, Status::Ok);
    CHECK_EQ(d.api.subscriptionCount(), 4u);
    Query events;
    events.changes = false;
    events.snapshot = false;
    s.messages.clear();
    CHECK_EQ(subscribe(d.api, &s, "/", events).status, Status::Ok);
    CHECK_EQ(s.messages.size(), 1u);
    if (s.messages.size() == 1)
        CHECK_EQ(s.messages[0], "{\"op\":\"evicted\",\"path\":\"/config/numbers\",\"as\":\"user\"}");
}

// TODO(evicted-sub-signal): when the evicted frame itself can't be
// queued, the subscriber is marked missed, so its next change
// notification carries "overflow": true and it re-reads rather than
// trusting that it heard the eviction. Same cap shape as
// sub_events_at_cap_notifies_evicted, with the first notify refused.
TEST(sub_evicted_frame_refused_marks_missed) {
    cases::Device d;
    FakeSubscriber s;
    Query aux;
    aux.events = false;
    CHECK_EQ(subscribe(d.api, &s, "/lamp", aux).status, Status::Ok);
    CHECK_EQ(subscribe(d.api, &s, "/sensors", aux).status, Status::Ok);
    CHECK_EQ(subscribe(d.api, &s, "/config", aux).status, Status::Ok);
    CHECK_EQ(subscribe(d.api, &s, "/config/numbers", aux).status, Status::Ok);
    CHECK_EQ(d.api.subscriptionCount(), 4u);
    Query events;
    events.changes = false;
    events.snapshot = false;
    s.failNext = 1;
    CHECK_EQ(subscribe(d.api, &s, "/", events).status, Status::Ok);
    CHECK_EQ(s.messages.size(), 0u);  // the refused frame went nowhere
    CHECK(s.missed.load());
    // The parent /config sub still notifies, now carrying "overflow":
    // the client re-reads instead of trusting the lost eviction.
    s.messages.clear();
    cases::set(d.api, "/config/numbers/big", "5");
    d.api.poll(1000);
    CHECK_EQ(s.messages.size(), 1u);
    if (s.messages.size() == 1)
        CHECK_EQ(s.messages[0], "{\"op\":\"change\",\"path\":\"/config\",\"body\":{\"numbers\":{\"big\":5}},\"overflow\":true}");
}

// A duplicate events-only sub for a path the subscriber already holds at
// the cap: the re-send is a dedup no-op in addSubscription, so evicting
// a changes-only sub first would lose it for nothing. The subscriber
// holds the events stream on "/" plus three changes-only aux subs (cap
// 4); re-sending the identical events "/" must be admitted (Ok) and
// leave every changes-only sub, including the most recent one, in place.
TEST(sub_dup_events_at_cap_evicts_nothing) {
    cases::Device d;
    FakeSubscriber s;
    Query events;
    events.changes = false;
    events.snapshot = false;
    CHECK_EQ(subscribe(d.api, &s, "/", events).status, Status::Ok);
    Query aux;
    aux.events = false;
    CHECK_EQ(subscribe(d.api, &s, "/lamp", aux).status, Status::Ok);
    CHECK_EQ(subscribe(d.api, &s, "/sensors", aux).status, Status::Ok);
    CHECK_EQ(subscribe(d.api, &s, "/config/numbers", aux).status, Status::Ok);
    CHECK_EQ(d.api.subscriptionCount(), 4u);
    // Re-send the identical events sub at the cap.
    s.messages.clear();
    CHECK_EQ(subscribe(d.api, &s, "/", events).status, Status::Ok);
    CHECK_EQ(d.api.subscriptionCount(), 4u);  // the dedup adds nothing, and nothing was evicted
    CHECK_EQ(s.messages.size(), 0u);          // and no evicted frame goes out
    // The most recent changes sub still delivers after a set + poll.
    s.messages.clear();
    cases::set(d.api, "/config/numbers/big", "5");
    d.api.poll(1000);
    CHECK_EQ(s.messages.size(), 1u);
    if (s.messages.size() == 1)
        CHECK_EQ(s.messages[0], "{\"op\":\"change\",\"path\":\"/config/numbers\",\"body\":{\"big\":5}}");
}

// The duplicate events sub at the cap on a real line: the events stream
// on "/" plus three changes-only aux subs fill the line subscriber's
// cap, and re-sending the identical events stream must be answered ok
// without evicting the most recent changes sub.
TEST(sub_dup_events_at_cap_over_line) {
    cases::Device d;
    cases::Lines lines;
    {
        tesser::LineTransport t(d.api, [&](const char* data, size_t n) { lines.add(data, n); });
        const char* subs[] = {
            "{\"id\":1,\"op\":\"sub\",\"path\":\"/\",\"changes\":false,\"snapshot\":false}\n",
            "{\"id\":2,\"op\":\"sub\",\"path\":\"/lamp\",\"events\":false,\"snapshot\":false}\n",
            "{\"id\":3,\"op\":\"sub\",\"path\":\"/sensors\",\"events\":false,\"snapshot\":false}\n",
            "{\"id\":4,\"op\":\"sub\",\"path\":\"/config/numbers\",\"events\":false,\"snapshot\":false}\n",
        };
        for (const char* sub : subs) t.feed(sub, strlen(sub));
        CHECK_EQ(lines.out.size(), 4u);
        CHECK_EQ(d.api.subscriptionCount(), 4u);
        // Re-send the identical events stream at the cap.
        const char* dup = "{\"id\":5,\"op\":\"sub\",\"path\":\"/\",\"changes\":false,\"snapshot\":false}\n";
        t.feed(dup, strlen(dup));
        CHECK_EQ(lines.out.size(), 5u);
        if (lines.out.size() == 5) CHECK_EQ(lines.out[4], "{\"id\":5,\"status\":\"ok\",\"body\":null}");
        CHECK_EQ(d.api.subscriptionCount(), 4u);  // the dedup adds nothing, and nothing was evicted
        // The most recent changes sub still notifies after a set + poll.
        cases::set(d.api, "/config/numbers/big", "5");
        d.api.poll(1000);
        CHECK_EQ(lines.out.size(), 6u);
        if (lines.out.size() == 6)
            CHECK_EQ(lines.out[5], "{\"op\":\"change\",\"path\":\"/config/numbers\",\"body\":{\"big\":5}}");
    }
    // Destroying the transport drops its subscriptions.
    CHECK_EQ(d.api.subscriptionCount(), 0u);
}

// The card's scenario on a real line: one LineTransport subscriber (the
// uart line is one subscriber, line_transport.h) at its 4-slot cap with
// changes-only aux subs; the events stream fed as {"changes": false} is
// admitted on the line — no subscription_limit — evicts an aux sub and
// keeps delivering, while the cap still refuses further changes subs.
TEST(sub_events_priority_over_line) {
    cases::Device d;
    cases::Lines lines;
    {
        tesser::LineTransport t(d.api, [&](const char* data, size_t n) { lines.add(data, n); });
        // Four changes-only aux subs fill the line subscriber's cap.
        const char* aux[] = {
            "{\"id\":1,\"op\":\"sub\",\"path\":\"/lamp\",\"events\":false,\"snapshot\":false}\n",
            "{\"id\":2,\"op\":\"sub\",\"path\":\"/sensors\",\"events\":false,\"snapshot\":false}\n",
            "{\"id\":3,\"op\":\"sub\",\"path\":\"/config\",\"events\":false,\"snapshot\":false}\n",
            "{\"id\":4,\"op\":\"sub\",\"path\":\"/config/numbers\",\"events\":false,\"snapshot\":false}\n",
        };
        for (const char* sub : aux) t.feed(sub, strlen(sub));
        CHECK_EQ(lines.out.size(), 4u);
        CHECK_EQ(d.api.subscriptionCount(), 4u);
        // The events stream at the cap: admitted, evicting the most recent
        // changes-only aux sub (/config/numbers). The evicted frame goes
        // out first, ahead of the events sub's reply.
        const char* events = "{\"id\":5,\"op\":\"sub\",\"path\":\"/\",\"changes\":false,\"snapshot\":false}\n";
        t.feed(events, strlen(events));
        CHECK_EQ(lines.out.size(), 6u);
        if (lines.out.size() == 6) {
            CHECK_EQ(lines.out[4], "{\"op\":\"evicted\",\"path\":\"/config/numbers\"}");
            CHECK_EQ(lines.out[5], "{\"id\":5,\"status\":\"ok\",\"body\":null}");
        }
        CHECK_EQ(d.api.subscriptionCount(), 4u);  // one in, one out: the cap holds
        // The evicted path notifies no more; the parent /config sub still does.
        cases::set(d.api, "/config/numbers/big", "5");
        d.api.poll(1000);
        CHECK_EQ(lines.out.size(), 7u);
        if (lines.out.size() == 7)
            CHECK_EQ(lines.out[6], "{\"op\":\"change\",\"path\":\"/config\",\"body\":{\"numbers\":{\"big\":5}}}");
        // The events sub is live: an event under any path reaches it on the line.
        tesser::EventNode& ping = d.api.object("sys").event("ping");
        ping.emit(1);
        CHECK_EQ(lines.out.size(), 8u);
        if (lines.out.size() == 8)
            CHECK_EQ(lines.out[7], "{\"op\":\"event\",\"path\":\"/sys/ping\",\"body\":1}");
        // A further changes-only sub is refused at the cap: the evicted slot
        // does not come back to aux subs while the events sub holds it.
        const char* more = "{\"id\":6,\"op\":\"sub\",\"path\":\"/config/numbers\",\"events\":false}\n";
        t.feed(more, strlen(more));
        CHECK_EQ(lines.out.size(), 9u);
        CHECK(!lines.out.empty() && lines.out.back().find("busy") != std::string::npos);
        CHECK(!lines.out.empty() && lines.out.back().find("subscription_limit") != std::string::npos);
    }
    // Destroying the transport drops its subscriptions.
    CHECK_EQ(d.api.subscriptionCount(), 0u);
}

// A second subscribe adds nothing only when it is identical: one path with
// other options is another subscription. TesserUI holds its events stream
// (changes off) at / beside a page's subscription at / that wants changes;
// merged into the events stream, the page would get no changes.
TEST(sub_dedup_only_identical) {
    cases::Device d;
    FakeSubscriber s;
    Query events;
    events.changes = false;
    events.snapshot = false;
    CHECK_EQ(subscribe(d.api, &s, "/", events).status, Status::Ok);
    CHECK_EQ(subscribe(d.api, &s, "/", events).status, Status::Ok);  // identical: nothing added
    CHECK_EQ(d.api.subscriptionCount(), 1u);
    CHECK_EQ(subscribe(d.api, &s, "/").status, Status::Ok);  // the page's, which wants changes
    CHECK_EQ(d.api.subscriptionCount(), 2u);
    s.messages.clear();
    cases::set(d.api, "/lamp/on", "true");
    d.api.poll(1000);
    CHECK_EQ(s.messages.size(), 1u);  // the page's change, once
    CHECK(!s.messages.empty() && s.messages[0].find("\"op\":\"change\"") != std::string::npos);
    CHECK_EQ(subscribe(d.api, &s, "/", cases::keys("lamp")).status, Status::Ok);  // other keys
    CHECK_EQ(d.api.subscriptionCount(), 3u);
    // One unsubscribe still ends every subscription at the path.
    CHECK_EQ(request(d.api, &s, Op::Unsubscribe, "/").body, "3");
    CHECK_EQ(d.api.subscriptionCount(), 0u);
}

TEST(sub_over_line_transport) {
    cases::Device d;
    cases::Lines lines;
    {
        tesser::LineTransport t(d.api, [&](const char* data, size_t n) { lines.add(data, n); });
        const char* sub = "{\"id\":1,\"op\":\"sub\",\"path\":\"/lamp\",\"keys\":\"on\",\"interval\":0}\n";
        t.feed(sub, strlen(sub));
        CHECK_EQ(lines.out.size(), 1u);
        if (!lines.out.empty()) CHECK_EQ(lines.out[0], "{\"id\":1,\"status\":\"ok\",\"body\":{\"on\":false}}");
        cases::set(d.api, "/lamp/on", "true");
        cases::set(d.api, "/lamp/brightness", "3");  // filtered out by keys
        d.api.poll(1000);
        CHECK_EQ(lines.out.size(), 2u);
        if (lines.out.size() == 2) CHECK_EQ(lines.out[1], "{\"op\":\"change\",\"path\":\"/lamp\",\"body\":{\"on\":true}}");
        CHECK_EQ(d.api.subscriptionCount(), 1u);
    }
    // Destroying the transport drops its subscriptions.
    CHECK_EQ(d.api.subscriptionCount(), 0u);
}

TEST(sub_over_datagram) {
    using datagram_cases::addr;
    cases::Device d;
    datagram_cases::Net net;
    tesser::DatagramEndpoint server(&d.api, tesser::TransportKind::NowTP, net.sender(addr(2)), net.clockFn());
    const char* sub = "{\"id\":1,\"op\":\"sub\",\"path\":\"/lamp/brightness\"}";
    server.receive(addr(1), sub, strlen(sub), true);
    server.process();
    CHECK_EQ(net.frames.size(), 1u);
    CHECK_EQ(d.api.subscriptionCount(), 1u);
    net.frames.clear();

    cases::set(d.api, "/lamp/brightness", "42");
    d.api.poll(1000);
    CHECK_EQ(net.frames.size(), 1u);
    if (!net.frames.empty()) {
        CHECK_EQ(net.frames[0].text, "{\"op\":\"change\",\"path\":\"/lamp/brightness\",\"body\":42}");
        CHECK(net.frames[0].to == addr(1));
    }

    // An unreliable sub (broadcast) is refused; a lost peer is dropped.
    server.receive(addr(3), sub, strlen(sub), false);
    server.process();
    CHECK_EQ(d.api.subscriptionCount(), 1u);
    server.forgetPeer(addr(1));
    CHECK_EQ(d.api.subscriptionCount(), 1u);
    server.process();
    CHECK_EQ(d.api.subscriptionCount(), 0u);
}

TEST(sub_client_receives_notifications) {
    using datagram_cases::addr;
    cases::Device d;
    datagram_cases::Net net;
    tesser::DatagramEndpoint server(&d.api, tesser::TransportKind::NowTP, net.sender(addr(2)), net.clockFn());
    tesser::DatagramEndpoint client(nullptr, tesser::TransportKind::NowTP, net.sender(addr(1)), net.clockFn());
    net.nodes = {{addr(1), &client}, {addr(2), &server}};
    std::vector<std::string> got;
    client.onNotification([&](const tesser::PeerAddress& from, JsonObjectConst env) {
        CHECK(from == addr(2));
        std::string s;
        serializeJson(env, s);
        got.push_back(s);
    });
    datagram_cases::Result r;
    tesser::Query q;
    q.keys = "on";
    q.interval = 5;
    CHECK(client.request(addr(2), Op::Subscribe, "/lamp", std::string_view(), datagram_cases::capture(r), q));
    net.run();
    CHECK_EQ(r.body, "{\"on\":false}");
    cases::set(d.api, "/lamp/on", "true");
    d.api.poll(5000);
    net.run();
    CHECK_EQ(got.size(), 1u);
    if (!got.empty()) CHECK_EQ(got[0], "{\"op\":\"change\",\"path\":\"/lamp\",\"body\":{\"on\":true}}");
    CHECK_EQ(server.stats().dropped, 0u);
    CHECK_EQ(client.stats().dropped, 0u);
}

TEST(queued_mode) {
    cases::Device d;
    d.api.config().queued = true;
    d.api.config().maxQueued = 2;
    cases::Lines lines;
    tesser::LineTransport t(d.api, [&](const char* data, size_t n) { lines.add(data, n); });
    const char* set = "{\"id\":1,\"op\":\"set\",\"path\":\"/lamp/brightness\",\"body\":5}\n";
    t.feed(set, strlen(set));
    CHECK_EQ(lines.out.size(), 0u);  // waits for poll()
    CHECK_EQ(d.api.queuedRequests(), 1u);
    CHECK_EQ(d.lamp.brightness, 128);
    t.feed(set, strlen(set));
    t.feed(set, strlen(set));  // queue full
    CHECK_EQ(lines.out.size(), 1u);
    if (!lines.out.empty()) CHECK(lines.out[0].find("\"status\":\"busy\"") != std::string::npos);
    d.api.poll(1000);
    CHECK_EQ(lines.out.size(), 3u);
    if (lines.out.size() == 3) CHECK_EQ(lines.out[1], "{\"id\":1,\"status\":\"ok\",\"body\":5}");
    CHECK_EQ(d.lamp.brightness, 5);

    // Replies that can't wait are handled inline.
    CHECK_EQ(cases::set(d.api, "/lamp/brightness", "6").body, "6");

    // Deferred actions still work from the queue.
    tesser::Pending held;
    d.api.action("slow", [&](tesser::Call& call) { held = call.defer(); });
    lines.out.clear();
    const char* slow = "{\"id\":2,\"op\":\"set\",\"path\":\"/slow\"}\n";
    t.feed(slow, strlen(slow));
    d.api.poll(1010);
    CHECK_EQ(lines.out.size(), 0u);
    held.reply(1);
    CHECK_EQ(lines.out.size(), 1u);
    if (!lines.out.empty()) CHECK_EQ(lines.out[0], "{\"id\":2,\"status\":\"ok\",\"body\":1}");
}

TEST(queued_requests_die_with_their_client) {
    cases::Device d;
    d.api.config().queued = true;
    {
        cases::Lines lines;
        tesser::LineTransport t(d.api, [&](const char* data, size_t n) { lines.add(data, n); });
        const char* get = "{\"id\":1,\"op\":\"get\",\"path\":\"/lamp\"}\n";
        t.feed(get, strlen(get));
        CHECK_EQ(d.api.queuedRequests(), 1u);
    }
    CHECK_EQ(d.api.queuedRequests(), 0u);
    d.api.poll(1000);  // nothing left to run
}

TEST(queued_request_and_its_client_dropped_meanwhile) {
    // The client goes away while poll() runs in another task: its request
    // runs before dropSubscriber() returns, or not at all, never against
    // the destroyed client (a subscription left pointing at it).
    cases::Device d;
    d.api.config().queued = true;
    cases::Lines lines;
    auto* t = new tesser::LineTransport(d.api, [&](const char* data, size_t n) { lines.add(data, n); });
    const char* sub = "{\"id\":1,\"op\":\"sub\",\"path\":\"/lamp\"}\n";
    t->feed(sub, strlen(sub));
    CHECK_EQ(d.api.queuedRequests(), 1u);
    std::thread poller;
    {
        tesser::Lock lock(d.api);
        poller = std::thread([&] { d.api.poll(1000); });
        // poll() takes the request under the API lock, so it waits for this
        // one first. (Had it taken it before, it would be gone from the
        // queue now; 10 ms sleeps: shorter ones busy-wait on ESP-IDF.)
        for (int i = 0; i < 20 && d.api.queuedRequests() > 0; i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        delete t;  // dropSubscriber(), then the client is gone
    }
    poller.join();
    CHECK_EQ(d.api.subscriptionCount(), 0u);
    CHECK_EQ(d.api.queuedRequests(), 0u);
}

// The generation counter wraps (docs/DESIGN.md section 11): a value changed
// once is notified once, however many changes elsewhere follow, and changes
// across the wrap are all seen.
TEST(sub_generation_wraparound) {
    tesser::detail::setGeneration(0x1000);  // these stamps stay clear of the wrap
    cases::Device d;
    FakeSubscriber s;
    subscribe(d.api, &s, "/lamp");
    cases::set(d.api, "/lamp/on", "true");
    d.api.poll(1000);
    CHECK_EQ(s.last(), "{\"op\":\"change\",\"path\":\"/lamp\",\"body\":{\"on\":true}}");
    // Many changes elsewhere, past half of what 16 bits held.
    for (int i = 0; i < 40000; i++) d.api.changed("/config/level");
    cases::set(d.api, "/lamp/brightness", "1");
    d.api.poll(1010);
    CHECK_EQ(s.last(), "{\"op\":\"change\",\"path\":\"/lamp\",\"body\":{\"brightness\":1}}");
    // Across the wrap of the 32-bit counter, and half of it away; polled
    // along the way, as a live device is.
    auto advance = [&](uint32_t to) {
        while (to - tesser::currentGeneration() > tesser::kGenerationHorizon / 2) {
            tesser::detail::setGeneration(tesser::currentGeneration() + tesser::kGenerationHorizon / 2);
            d.api.poll(1000);
        }
        tesser::detail::setGeneration(to);
    };
    advance(0xfffffffeu);
    cases::set(d.api, "/lamp/brightness", "2");
    d.api.poll(1020);
    CHECK_EQ(s.last(), "{\"op\":\"change\",\"path\":\"/lamp\",\"body\":{\"brightness\":2}}");
    d.api.changed("/config/level");
    d.api.changed("/config/level");
    cases::set(d.api, "/lamp/label", "\"x\"");
    d.api.poll(1030);
    CHECK_EQ(s.last(), "{\"op\":\"change\",\"path\":\"/lamp\",\"body\":{\"label\":\"x\"}}");
    advance(tesser::currentGeneration() + 0x80000000u);
    cases::set(d.api, "/lamp/on", "false");
    d.api.poll(1040);
    CHECK_EQ(s.last(), "{\"op\":\"change\",\"path\":\"/lamp\",\"body\":{\"on\":false}}");
    // Jumped over, the first changes' stamps may each be notified once
    // more (a whole lap old): never again after that.
    size_t sent = s.messages.size();
    d.api.poll(1050);
    CHECK_EQ(s.messages.size(), sent);
    // A subscription left undelivered for longer than the horizon loses
    // what is older (the next notification says "overflow": re-read), and
    // stays in step afterwards.
    s.failNext = 1;
    cases::set(d.api, "/lamp/brightness", "3");
    d.api.poll(1060);
    CHECK_EQ(s.messages.size(), sent);
    tesser::detail::setGeneration(tesser::currentGeneration() + tesser::kGenerationHorizon + 10);
    cases::set(d.api, "/lamp/label", "\"y\"");
    d.api.poll(1110);  // after the 50 ms the failed one was put off
    CHECK_EQ(s.last(), "{\"op\":\"change\",\"path\":\"/lamp\",\"body\":{\"label\":\"y\"},\"overflow\":true}");
    d.api.poll(1120);
    CHECK_EQ(s.messages.size(), sent + 1);
}

}  // namespace subscription_cases
