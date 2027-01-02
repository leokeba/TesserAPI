// Core test cases, compiled into both the host test binary and the on-target
// firmware (test/hardware). Keep them free of platform code.
#pragma once

#include <math.h>
#include <stdint.h>

#include <string>
#include <vector>

#include "TesserAPI.h"
#include "check.h"
#include "tesser/testing/heap_limit.h"

namespace cases {

using tesser::Api;
using tesser::Query;
using tesser::Status;
using tesser::View;

struct Resp {
    Status status;
    std::string body;
};

inline Resp request(Api& api, tesser::Op op, const char* path, const char* body = nullptr, Query q = Query(),
                    tesser::Client client = tesser::Client()) {
    JsonDocument doc;
    tesser::Request req;
    req.op = op;
    req.path = path;
    req.query = q;
    req.client = client;
    if (body) {
        DeserializationError err = deserializeJson(doc, body);
        if (err) return {Status::Internal, std::string("test body is not JSON: ") + body};
        req.body = doc.as<JsonVariantConst>();
    }
    tesser::StringReply reply;
    api.handle(req, reply);
    if (!reply.begun || !reply.ended) return {Status::Internal, "reply not completed"};
    return {reply.status, reply.body};
}

// On target a root schema shows the board's own device id (docs/DESIGN.md
// section 14.1), which these expectations, written for the host, leave out:
// it is taken out of a schema root (`at`: where the schema is in the JSON).
inline std::string withoutOwnId(const std::string& json, const char* at = nullptr) {
#if defined(ESP_PLATFORM)
    JsonDocument doc;
    if (deserializeJson(doc, json)) return json;
    JsonObject root = at ? doc[at].as<JsonObject>() : doc.as<JsonObject>();
    if (root.isNull() || !root["type"].is<const char*>() || !root["id"].is<const char*>()) return json;
    root.remove("id");
    std::string out;
    serializeJson(doc, out);
    return out;
#else
    (void)at;
    return json;
#endif
}

inline Resp get(Api& api, const char* path, Query q = Query(), const char* shape = nullptr) {
    Resp r = request(api, tesser::Op::Get, path, shape, q);
    if (q.view == tesser::View::Schema) r.body = withoutOwnId(r.body);
    return r;
}

inline Resp set(Api& api, const char* path, const char* body) { return request(api, tesser::Op::Set, path, body); }

inline Query keys(const char* k) {
    Query q;
    q.keys = k;
    return q;
}

inline Query depth(int d) {
    Query q;
    q.depth = d;
    return q;
}

inline Query schema(int d = Query::kUnlimited) {
    Query q;
    q.view = View::Schema;
    q.depth = d;
    return q;
}

inline std::string writeJson(void (*fn)(tesser::JsonWriter&)) {
    std::string out;
    tesser::StringSink sink(out);
    tesser::JsonWriter w(sink);
    fn(w);
    return out;
}

// ---- A small device used by most tests -----------------------------------

struct Lamp {
    bool on = false;
    int brightness = 128;
    char label[8] = "desk";
};

struct Device {
    Lamp lamp;
    float temperature = 21.5f;
    double gain = 0.25;
    uint8_t level = 3;
    int64_t big = -9007199254740993LL;
    uint64_t huge = 18446744073709551615ULL;
    std::string owner = "leo";
    const int serial = 4242;
    int toggles = 0;
    std::vector<std::string> log;
    Api api;

    Device() {
        auto& l = api.object("lamp");
        l.value("on", lamp.on);
        l.value("brightness", lamp.brightness).range(0, 255).doc("PWM duty");
        l.value("label", lamp.label);
        l.action("toggle", [this] {
            lamp.on = !lamp.on;
            toggles++;
        });
        auto& s = api.object("sensors");
        s.value("temperature", [this] { return temperature; });
        s.value("serial", serial);
        auto& c = api.object("config");
        c.value("gain", gain).persist();
        c.value("level", level);
        c.value("owner", owner);
        c.value("version", "1.2.0");
        auto& n = c.object("numbers");
        n.value("big", big);
        n.value("huge", huge);
    }
};

// A tree whose schema nests deeper than ArduinoJson's default limit (10) and
// than maxDepth + 1: a keyed list in a chain of objects, elements holding
// nested objects. The root schema nests 26 levels, the root value 13.
struct DeepTree {
    struct Network {
        std::string ssid;
        bool dhcp = true;
        int ip = 0;
    };
    std::vector<Network> networks = {{"home", true, 0}};
    Api api;

    DeepTree() {
        tesser::Object* o = &api.object("a").persist();
        for (const char* name : {"b", "c", "d", "e", "f", "g", "h"}) o = &o->object(name);
        o->list("networks", networks, [](tesser::Object& e, Network& n) {
             e.value("ssid", n.ssid);
             auto& st = e.object("static");
             st.value("dhcp", n.dhcp);
             st.object("addr").value("ip", n.ip);
         }).key("ssid");
    }
    static constexpr const char* kPath = "/a/b/c/d/e/f/g/h/networks/home/static/addr/ip";
};

// ---- JSON writer -------------------------------------------------------

TEST(writer_structure) {
    std::string s = writeJson([](tesser::JsonWriter& w) {
        w.beginObject();
        w.key("a");
        w.integer(1);
        w.key("b");
        w.beginArray();
        w.boolean(true);
        w.null();
        w.beginObject();
        w.endObject();
        w.endArray();
        w.key("c");
        w.beginObject();
        w.key("d");
        w.string("x");
        w.endObject();
        w.endObject();
    });
    CHECK_EQ(s, "{\"a\":1,\"b\":[true,null,{}],\"c\":{\"d\":\"x\"}}");
}

TEST(writer_escapes) {
    std::string s = writeJson([](tesser::JsonWriter& w) {
        w.beginObject();
        w.key("q\"k");
        w.string(std::string_view("a\"b\\c\n\t\x01z\0", 10));
        w.endObject();
    });
    CHECK_EQ(s, "{\"q\\\"k\":\"a\\\"b\\\\c\\n\\t\\u0001z\\u0000\"}");
}

TEST(writer_numbers) {
    std::string s = writeJson([](tesser::JsonWriter& w) {
        w.beginArray();
        w.integer(INT64_MIN);
        w.uinteger(UINT64_MAX);
        w.integer(0);
        w.number(0.1f, 7);
        w.number(22.7);
        w.number(NAN);
        w.number(INFINITY);
        w.number(-1.5e300);
        w.endArray();
    });
    CHECK_EQ(s, "[-9223372036854775808,18446744073709551615,0,0.1,22.7,null,null,-1.5e+300]");
}

TEST(writer_sink_failure_stops_output) {
    std::string out;
    tesser::StringSink sink(out, 5);
    tesser::JsonWriter w(sink);
    w.beginArray();
    w.string("long string");
    w.endArray();
    CHECK(!w.ok());
    CHECK(out.size() <= 5);
}

// ---- get ---------------------------------------------------------------

TEST(get_root) {
    Device d;
    Resp r = get(d.api, "/");
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(r.body,
             "{\"lamp\":{\"on\":false,\"brightness\":128,\"label\":\"desk\"},"
             "\"sensors\":{\"temperature\":21.5,\"serial\":4242},"
             "\"config\":{\"gain\":0.25,\"level\":3,\"owner\":\"leo\",\"version\":\"1.2.0\","
             "\"numbers\":{\"big\":-9007199254740993,\"huge\":18446744073709551615}}}");
    CHECK_EQ(get(d.api, "").body, r.body);
}

TEST(get_paths) {
    Device d;
    CHECK_EQ(get(d.api, "/lamp/brightness").body, "128");
    CHECK_EQ(get(d.api, "/lamp/").body, get(d.api, "/lamp").body);
    CHECK_EQ(get(d.api, "/config/numbers/big").body, "-9007199254740993");

    Resp r = get(d.api, "/lamp/nope/deeper");
    CHECK_EQ(r.status, Status::NotFound);
    CHECK_EQ(r.body, "{\"error\":\"not_found\",\"path\":\"/lamp/nope\",\"message\":\"no such node\"}");

    r = get(d.api, "/lamp/on/x");
    CHECK_EQ(r.status, Status::NotFound);
    CHECK(r.body.find("\"path\":\"/lamp/on/x\"") != std::string::npos);

    CHECK_EQ(get(d.api, "/lamp//on").status, Status::BadRequest);
    CHECK_EQ(get(d.api, "lamp").status, Status::BadRequest);
}

TEST(get_depth) {
    Device d;
    CHECK_EQ(get(d.api, "/", depth(0)).body, "{}");
    CHECK_EQ(get(d.api, "/", depth(1)).body, "{\"lamp\":{},\"sensors\":{},\"config\":{}}");
    CHECK_EQ(get(d.api, "/config", depth(1)).body,
             "{\"gain\":0.25,\"level\":3,\"owner\":\"leo\",\"version\":\"1.2.0\",\"numbers\":{}}");
    CHECK_EQ(get(d.api, "/lamp/on", depth(0)).body, "false");
}

TEST(get_keys_and_exclude) {
    Device d;
    CHECK_EQ(get(d.api, "/lamp", keys("on, label")).body, "{\"on\":false,\"label\":\"desk\"}");
    Query q;
    q.exclude = "brightness";
    CHECK_EQ(get(d.api, "/lamp", q).body, "{\"on\":false,\"label\":\"desk\"}");

    Resp r = get(d.api, "/lamp", keys("on,nope"));
    CHECK_EQ(r.status, Status::NotFound);
    CHECK(r.body.find("\"path\":\"/lamp/nope\"") != std::string::npos);

    q.keys = "on";
    CHECK_EQ(get(d.api, "/lamp", q).status, Status::BadRequest);
    CHECK_EQ(get(d.api, "/lamp/on", keys("x")).status, Status::BadRequest);
}

TEST(get_shape) {
    Device d;
    Resp r = get(d.api, "/", Query(), "{\"config\":{\"numbers\":{\"huge\":null},\"owner\":true},\"lamp\":{\"on\":null}}");
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(r.body, "{\"config\":{\"numbers\":{\"huge\":18446744073709551615},\"owner\":\"leo\"},\"lamp\":{\"on\":false}}");

    CHECK_EQ(get(d.api, "/", Query(), "{\"sensors\":true}").body, "{\"sensors\":{\"temperature\":21.5,\"serial\":4242}}");

    r = get(d.api, "/", Query(), "{\"lamp\":{\"nope\":null}}");
    CHECK_EQ(r.status, Status::NotFound);
    CHECK(r.body.find("\"path\":\"/lamp/nope\"") != std::string::npos);

    CHECK_EQ(get(d.api, "/", Query(), "{\"lamp\":1}").status, Status::BadRequest);
    CHECK_EQ(get(d.api, "/", Query(), "{\"lamp\":{\"on\":{}}}").status, Status::BadRequest);
    CHECK_EQ(get(d.api, "/", Query(), "[1]").status, Status::BadRequest);
    CHECK_EQ(get(d.api, "/", keys("lamp"), "{\"lamp\":true}").status, Status::BadRequest);
}

TEST(get_action_value_not_allowed) {
    Device d;
    CHECK_EQ(get(d.api, "/lamp/toggle").status, Status::NotAllowed);
    CHECK_EQ(get(d.api, "/lamp/toggle", schema()).body, "{\"type\":\"action\"}");
}

// ---- schema ------------------------------------------------------------

TEST(schema_view) {
    Device d;
    Resp r = get(d.api, "/lamp", schema());
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(r.body,
             "{\"type\":\"object\",\"children\":{"
             "\"on\":{\"type\":\"boolean\",\"writable\":true},"
             "\"brightness\":{\"type\":\"integer\",\"writable\":true,\"min\":0,\"max\":255,\"description\":\"PWM duty\"},"
             "\"label\":{\"type\":\"string\",\"writable\":true,\"maxLength\":7},"
             "\"toggle\":{\"type\":\"action\"}}}");
    CHECK_EQ(get(d.api, "/sensors", schema()).body,
             "{\"type\":\"object\",\"children\":{\"temperature\":{\"type\":\"number\"},\"serial\":{\"type\":\"integer\"}}}");
    CHECK_EQ(get(d.api, "/", schema(1)).body,
             "{\"type\":\"object\",\"children\":{\"lamp\":{\"type\":\"object\"},\"sensors\":{\"type\":\"object\"},"
             "\"config\":{\"type\":\"object\"}}}");
    CHECK_EQ(get(d.api, "/config/gain", schema()).body, "{\"type\":\"number\",\"writable\":true,\"persist\":true}");
}

TEST(schema_presentation) {
    Api api;
    int level = 5;
    float angle = 0;
    api.label("Heliostat 3");
    auto& m = api.object("motor").label("Motor").ui("card");
    m.value("level", level).range(0, 10).label("Level").unit("%").step(0.5).ui("widget", "knob").ui("precision", 1);
    m.action("moveTo", [&](float deg) { angle = deg; }).range(0, 360).unit("°").ui("confirm", "Move?");
    m.event("stalled").label("Stalled");
    m.value("level2", level).ui("advanced").ui("widget", "slider").ui("widget", "dial");  // set again: replaced
    CHECK_EQ(get(api, "/", schema(0)).body, "{\"type\":\"object\",\"label\":\"Heliostat 3\"}");
    CHECK_EQ(get(api, "/motor", schema()).body,
             "{\"type\":\"object\",\"label\":\"Motor\",\"ui\":{\"card\":true},\"children\":{"
             "\"level\":{\"type\":\"integer\",\"writable\":true,\"min\":0,\"max\":10,\"label\":\"Level\",\"unit\":\"%\","
             "\"step\":0.5,\"ui\":{\"widget\":\"knob\",\"precision\":1}},"
             "\"moveTo\":{\"type\":\"action\",\"arg\":\"number\",\"min\":0,\"max\":360,\"unit\":\"°\","
             "\"ui\":{\"confirm\":\"Move?\"}},"
             "\"stalled\":{\"type\":\"event\",\"label\":\"Stalled\"},"
             "\"level2\":{\"type\":\"integer\",\"writable\":true,\"ui\":{\"advanced\":true,\"widget\":\"dial\"}}}}");
    // An action's range is checked before it runs.
    CHECK_EQ(set(api, "/motor/moveTo", "400").status, Status::InvalidValue);
    CHECK_EQ(set(api, "/motor/moveTo", "90").status, Status::Ok);
    CHECK_EQ(angle, 90.0f);
    // Hints are part of the schema, so they change its hash.
    uint32_t before = api.schemaHash();
    m.value("level3", level).step(0.1);
    CHECK(api.schemaHash() != before);
    CHECK_EQ(get(api, "/motor/level3", schema()).body, "{\"type\":\"integer\",\"writable\":true,\"step\":0.1}");
}

// Constant metadata reads as the same metadata set at run time, alone or
// mixed with it in either order.
TEST(schema_metadata_const) {
    Api api, want;
    int x = 0;
    auto ok = [](int) { return tesser::Check::ok(); };
    want.value("a", x).range(-4, 1e12).label("A").doc("D").unit("mm").step(0.25).ui("advanced").ui("precision", 2).ui("widget", "knob");
    api.value("a", x).annotate([] {
        return tesser::Meta().ui("advanced").ui("precision", 1).ui("widget", "knob").ui("precision", 2)
            .range(-4, 1e12).label("A").doc("D").unit("mm").step(0.25);
    });
    // Over the constant block: new fields, a replaced one, hints added and replaced.
    want.value("b", x).doc("D2").label("B").range(0, 9).ui("advanced").ui("widget", "slider").ui("more").watch().validate(ok);
    api.value("b", x).watch().annotate([] { return tesser::Meta().doc("D").label("B").ui("advanced").ui("widget", "knob"); })
        .validate(ok).ui("widget", "slider").ui("more").doc("D2").range(0, 9);
    want.value("c", x).unit("s").label("C2").ui("k", "2").ui("n").watch();
    // The macro is that lambda; commas in its modifiers are its own.
    api.value("c", x).unit("s").annotate(TESSER_META(label("C").ui("k", "1")))
        .annotate([] { return tesser::Meta().label("C2").ui("k", "2").ui("n"); }).watch();
    for (const char* path : {"/a", "/b", "/c"}) CHECK_EQ(get(api, path, schema()).body, get(want, path, schema()).body);
    CHECK_EQ(set(api, "/a", "-5").status, Status::InvalidValue);
    CHECK_EQ(set(api, "/b", "10").status, Status::InvalidValue);
}

// Metadata is one block holding just the fields a node has: fields added in
// any order land in their place, and the ones after them move along.
TEST(schema_metadata_any_order) {
    Api api;
    int x = 0;
    auto& v = api.value("x", x);
    v.ui("advanced").ui("precision", 2).label("X").ui("widget", "knob");
    v.validate([](int n) { return n % 2 ? tesser::Check::fail(tesser::Status::InvalidValue, "odd") : tesser::Check::ok(); });
    v.unit("mm").range(-4, 1e12).doc("Where it is").step(0.25).watch().ui("precision", 3).label("Position");
    const tesser::NodeMeta* m = v.meta();
    CHECK(m != nullptr);
#if !defined(TESSER_NO_UI)
    CHECK_EQ(std::string(m->label()), "Position");
    CHECK_EQ(std::string(m->unit()), "mm");
    CHECK_EQ(m->step(), 0.25f);
#else
    // Compiled out with TESSER_NO_UI: the setters do nothing.
    CHECK(m->label() == nullptr);
    CHECK(m->unit() == nullptr);
    CHECK_EQ(m->step(), 0.0f);
#endif
#if !defined(TESSER_NO_DESCRIPTIONS)
    CHECK_EQ(std::string(m->doc()), "Where it is");
#else
    CHECK(m->doc() == nullptr);
#endif
    CHECK(m->hasRange());
    CHECK_EQ(m->min(), -4.0);
    CHECK_EQ(m->max(), 1e12);
#if !defined(TESSER_NO_UI)
    CHECK_EQ(m->hintCount(), size_t(3));
    CHECK(!m->hint("missing"));
    CHECK(m->hint("precision").kind == tesser::UiHint::Kind::Number);
    CHECK_EQ(m->hint("precision").num, 3.0f);
    CHECK_EQ(std::string(m->hint(2).str), "knob");
#else
    CHECK_EQ(m->hintCount(), size_t(0));
#endif
#if !defined(TESSER_NO_UI) && !defined(TESSER_NO_DESCRIPTIONS)
    CHECK_EQ(get(api, "/x", schema()).body,
             "{\"type\":\"integer\",\"writable\":true,\"min\":-4,\"max\":1000000000000,"
             "\"description\":\"Where it is\",\"label\":\"Position\",\"unit\":\"mm\",\"step\":0.25,"
             "\"ui\":{\"advanced\":true,\"precision\":3,\"widget\":\"knob\"}}");
#elif !defined(TESSER_NO_DESCRIPTIONS)
    CHECK_EQ(get(api, "/x", schema()).body,
             "{\"type\":\"integer\",\"writable\":true,\"min\":-4,\"max\":1000000000000,"
             "\"description\":\"Where it is\"}");
#elif !defined(TESSER_NO_UI)
    CHECK_EQ(get(api, "/x", schema()).body,
             "{\"type\":\"integer\",\"writable\":true,\"min\":-4,\"max\":1000000000000,"
             "\"label\":\"Position\",\"unit\":\"mm\",\"step\":0.25,"
             "\"ui\":{\"advanced\":true,\"precision\":3,\"widget\":\"knob\"}}");
#else
    CHECK_EQ(get(api, "/x", schema()).body,
             "{\"type\":\"integer\",\"writable\":true,\"min\":-4,\"max\":1000000000000}");
#endif
    // The validator and the range still apply.
    CHECK_EQ(set(api, "/x", "3").status, Status::InvalidValue);
    CHECK_EQ(set(api, "/x", "-6").status, Status::InvalidValue);
    CHECK_EQ(set(api, "/x", "8").status, Status::Ok);
    auto& w = api.value("w", x).writeAccess(tesser::Access::Admin);
#if !defined(TESSER_NO_UI)
    // At most 16 hints: the 17th is a declaration error. Guarded with the
    // hints: under TESSER_NO_UI addHint() is a no-op, so no hint is ever
    // stored and no error is raised.
    char keys[17][4];
    int errors = tesser::declarationErrors();
    for (int i = 0; i < 17; i++) {
        snprintf(keys[i], sizeof(keys[i]), "k%d", i);
        w.ui(keys[i], i);
    }
    CHECK_EQ(tesser::declarationErrors(), errors + 1);
    CHECK_EQ(w.meta()->hintCount(), size_t(16));
    CHECK_EQ(w.meta()->hint("k15").num, 15.0f);
#endif
    CHECK(w.writeAccess() == tesser::Access::Admin);  // the level lives in the node itself
}

// ---- set ---------------------------------------------------------------

TEST(set_values) {
    Device d;
    Resp r = set(d.api, "/lamp/brightness", "200");
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(r.body, "200");
    CHECK_EQ(d.lamp.brightness, 200);

    CHECK_EQ(set(d.api, "/lamp/on", "true").body, "true");
    CHECK(d.lamp.on);
    CHECK_EQ(set(d.api, "/config/gain", "2").body, "2");
    CHECK_EQ(d.gain, 2.0);
    CHECK_EQ(set(d.api, "/config/owner", "\"ada\"").body, "\"ada\"");
    CHECK_EQ(d.owner, "ada");
    CHECK_EQ(set(d.api, "/lamp/label", "\"shelf\"").body, "\"shelf\"");
    CHECK_EQ(std::string(d.lamp.label), "shelf");
    CHECK_EQ(set(d.api, "/config/numbers/huge", "1").body, "1");
    CHECK_EQ(d.huge, 1u);
}

TEST(set_validation) {
    Device d;
    Resp r = set(d.api, "/lamp/brightness", "300");
    CHECK_EQ(r.status, Status::InvalidValue);
    CHECK_EQ(r.body, "{\"error\":\"invalid_value\",\"path\":\"/lamp/brightness\",\"message\":\"out of range\"}");
    CHECK_EQ(d.lamp.brightness, 128);

    CHECK_EQ(set(d.api, "/lamp/brightness", "1.5").status, Status::InvalidValue);
    CHECK_EQ(set(d.api, "/lamp/brightness", "\"12\"").status, Status::InvalidValue);
    CHECK_EQ(set(d.api, "/lamp/on", "1").status, Status::InvalidValue);
    CHECK_EQ(set(d.api, "/config/level", "256").status, Status::InvalidValue);
    CHECK_EQ(set(d.api, "/config/level", "-1").status, Status::InvalidValue);
    CHECK_EQ(set(d.api, "/lamp/label", "\"12345678\"").status, Status::InvalidValue);
    CHECK_EQ(set(d.api, "/lamp/label", "\"1234567\"").status, Status::Ok);
    CHECK_EQ(d.level, 3);

    CHECK_EQ(set(d.api, "/sensors/temperature", "1").status, Status::ReadOnly);
    CHECK_EQ(set(d.api, "/sensors/serial", "1").status, Status::ReadOnly);
    CHECK_EQ(set(d.api, "/config/version", "\"2\"").status, Status::ReadOnly);
}

TEST(set_getter_setter) {
    Api api;
    double speed = 0;
    int writes = 0;
    api.value(
        "speed", [&] { return speed; },
        [&](double v) {
            writes++;
            if (v < 0) return false;
            speed = v;
            return true;
        });
    api.value(
        "mode", [&] { return std::string(speed > 1 ? "fast" : "slow"); },
        [&](const std::string& m) { return m == "fast" || m == "slow" ? Status::Ok : Status::InvalidValue; });

    CHECK_EQ(set(api, "/speed", "1.5").body, "1.5");
    CHECK_EQ(speed, 1.5);
    Resp r = set(api, "/speed", "-1");
    CHECK_EQ(r.status, Status::InvalidValue);
    CHECK(r.body.find("rejected") != std::string::npos);
    CHECK_EQ(speed, 1.5);
    CHECK_EQ(writes, 2);
    CHECK_EQ(get(api, "/", schema()).body,
             "{\"type\":\"object\",\"children\":{\"speed\":{\"type\":\"number\",\"writable\":true},"
             "\"mode\":{\"type\":\"string\",\"writable\":true}}}");
    CHECK_EQ(set(api, "/mode", "\"other\"").status, Status::InvalidValue);
}

TEST(set_patch) {
    Device d;
    Resp r = set(d.api, "/", "{\"lamp\":{\"on\":true,\"brightness\":10},\"config\":{\"level\":7}}");
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(r.body, "{\"lamp\":{\"on\":true,\"brightness\":10},\"config\":{\"level\":7}}");
    CHECK(d.lamp.on);
    CHECK_EQ(d.lamp.brightness, 10);
    CHECK_EQ(d.level, 7);
}

TEST(set_patch_is_validated_first) {
    Device d;
    Resp r = set(d.api, "/", "{\"lamp\":{\"on\":true,\"brightness\":999}}");
    CHECK_EQ(r.status, Status::InvalidValue);
    CHECK(r.body.find("\"path\":\"/lamp/brightness\"") != std::string::npos);
    CHECK(!d.lamp.on);

    r = set(d.api, "/lamp", "{\"on\":true,\"nope\":1}");
    CHECK_EQ(r.status, Status::NotFound);
    CHECK(r.body.find("\"path\":\"/lamp/nope\"") != std::string::npos);
    CHECK(!d.lamp.on);

    CHECK_EQ(set(d.api, "/", "{\"sensors\":{\"temperature\":3}}").status, Status::ReadOnly);
    CHECK_EQ(set(d.api, "/", "{\"lamp\":5}").status, Status::InvalidValue);
    CHECK_EQ(set(d.api, "/lamp", "5").status, Status::InvalidValue);
}

TEST(set_patch_runs_actions_after_values) {
    Device d;
    std::vector<std::string> order;
    int position = 0;
    auto& m = d.api.object("motor");
    m.value(
        "position", [&] { return position; },
        [&](int p) {
            order.push_back("set");
            position = p;
        });
    m.action("go", [&] { order.push_back("go@" + std::to_string(position)); });
    m.action("fail", [] { return Status::InvalidValue; });

    Resp r = set(d.api, "/motor", "{\"go\":null,\"position\":10}");
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(r.body, "{\"go\":null,\"position\":10}");
    CHECK_EQ(order.size(), 2u);
    if (order.size() == 2) {
        CHECK_EQ(order[0], "set");
        CHECK_EQ(order[1], "go@10");
    }

    r = set(d.api, "/motor", "{\"position\":5,\"fail\":null}");
    CHECK_EQ(r.status, Status::InvalidValue);
    CHECK(r.body.find("\"partial\":true") != std::string::npos);
    CHECK(r.body.find("\"path\":\"/motor/fail\"") != std::string::npos);
    CHECK_EQ(position, 5);
}

// An action refuses with a message, as setters do.
TEST(action_returns_check) {
    Api api;
    bool claimed = true;
    int jogs = 0;
    api.action("jog", [&] {
        if (claimed) return tesser::Check::fail(Status::Busy, "driven by tracking");
        jogs++;
        return tesser::Check::ok();
    });
    CHECK_EQ(get(api, "/jog", schema()).body, "{\"type\":\"action\"}");  // no "returns"
    Resp r = set(api, "/jog", "null");
    CHECK_EQ(r.status, Status::Busy);
    CHECK_EQ(r.body, "{\"error\":\"busy\",\"path\":\"/jog\",\"message\":\"driven by tracking\"}");
    r = set(api, "/", "{\"jog\":null}");
    CHECK_EQ(r.status, Status::Busy);
    CHECK(r.body.find("driven by tracking") != std::string::npos);
    claimed = false;
    CHECK_EQ(set(api, "/jog", "null").body, "null");
    CHECK_EQ(jogs, 1);
}

TEST(set_rejects_query_options) {
    Device d;
    tesser::Query q;
    q.view = View::Schema;
    CHECK_EQ(request(d.api, tesser::Op::Set, "/lamp/on", "true", q).status, Status::BadRequest);
}

// A patch that reaches a Custom node applies it like any other leaf: the
// node's apply() runs and its new value is rendered back.
TEST(set_patch_reaches_custom_node) {
    Api api;
    std::vector<int> items{1, 2};
    api.custom(
           "items",
           [&](tesser::JsonWriter& w) {
               w.beginArray();
               for (int i : items) w.integer(i);
               w.endArray();
           },
           [&](JsonVariantConst v) {
               items.clear();
               for (JsonVariantConst e : v.as<JsonArrayConst>()) items.push_back(e.as<int>());
               return Status::Ok;
           })
        .validate([](JsonVariantConst v) {
            return v.is<JsonArrayConst>() ? tesser::Check::ok()
                                          : tesser::Check::fail(Status::InvalidValue, "expected array");
        });
    Resp r = set(api, "/", "{\"items\":[3,4,5]}");
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(r.body, "{\"items\":[3,4,5]}");
    CHECK_EQ(items.size(), 3u);
    if (items.size() == 3) {
        CHECK_EQ(items[0], 3);
        CHECK_EQ(items[1], 4);
        CHECK_EQ(items[2], 5);
    }
}

// A patch that reaches an Event node is refused as a whole: events can't
// be set, and nothing in the patch is applied.
TEST(set_patch_refuses_event_node) {
    Api api;
    bool on = false;
    auto& l = api.object("lamp");
    l.value("on", on);
    l.event("pressed");
    Resp r = set(api, "/", "{\"lamp\":{\"on\":true,\"pressed\":null}}");
    CHECK_EQ(r.status, Status::NotAllowed);
    CHECK(r.body.find("\"path\":\"/lamp/pressed\"") != std::string::npos);
    CHECK(r.body.find("\"message\":\"events can't be set\"") != std::string::npos);
    CHECK(!on);  // the patch is validated whole: nothing applied
}

// A patch on a list applies element by element; when a later element's
// action fails, the earlier elements stay applied and the reply says so.
TEST(set_patch_list_partial) {
    struct Row {
        int value = 0;
    };
    std::vector<Row> rows(2);
    Api api;
    api.list("rows", rows, [](tesser::Object& e, Row& r) {
        e.value("value", r.value).range(0, 10);
        e.action("fail", [] { return Status::InvalidValue; });
    });
    Resp r = set(api, "/rows", "[{\"value\":5},{\"value\":6,\"fail\":null}]");
    CHECK_EQ(r.status, Status::InvalidValue);
    CHECK(r.body.find("\"path\":\"/rows/1/fail\"") != std::string::npos);
    CHECK(r.body.find("\"partial\":true") != std::string::npos);
    CHECK_EQ(rows[0].value, 5);  // applied before the failure
    CHECK_EQ(rows[1].value, 6);
}

// ---- actions -----------------------------------------------------------

TEST(actions) {
    Device d;
    Resp r = set(d.api, "/lamp/toggle", nullptr);
    CHECK_EQ(r.status, Status::Ok);
    CHECK_EQ(r.body, "null");
    CHECK(d.lamp.on);
    CHECK_EQ(d.toggles, 1);

    Api api;
    float moved = 0;
    api.action("moveTo", [&](float deg) { moved = deg; });
    api.action("count", [] { return 42; });
    api.action("echo", [](JsonVariantConst v) { return v["n"].as<int>() + 1; });
    api.action("check", [](int v) { return v > 0 ? Status::Ok : Status::InvalidValue; });
    api.action("manual", [](tesser::Call& call) { call.reply(call.arg()["x"].as<int>() * 2); });

    CHECK_EQ(set(api, "/moveTo", "12.5").body, "null");
    CHECK_EQ(moved, 12.5f);
    CHECK_EQ(set(api, "/moveTo", "\"x\"").status, Status::InvalidValue);
    CHECK_EQ(set(api, "/count", nullptr).body, "42");
    CHECK_EQ(set(api, "/echo", "{\"n\":4}").body, "5");
    CHECK_EQ(set(api, "/check", "1").status, Status::Ok);
    CHECK_EQ(set(api, "/check", "-1").status, Status::InvalidValue);
    CHECK_EQ(set(api, "/manual", "{\"x\":21}").body, "42");
    CHECK_EQ(get(api, "/", schema()).body,
             "{\"type\":\"object\",\"children\":{"
             "\"moveTo\":{\"type\":\"action\",\"arg\":\"number\"},"
             "\"count\":{\"type\":\"action\",\"returns\":\"integer\"},"
             "\"echo\":{\"type\":\"action\",\"arg\":\"any\",\"returns\":\"integer\"},"
             "\"check\":{\"type\":\"action\",\"arg\":\"integer\"},"
             "\"manual\":{\"type\":\"action\",\"arg\":\"any\",\"deferred\":true}}}");
}

// ---- custom nodes ------------------------------------------------------

TEST(custom_nodes) {
    Api api;
    std::vector<int> items{1, 2};
    api.custom(
           "items",
           [&](tesser::JsonWriter& w) {
               w.beginArray();
               for (int i : items) w.integer(i);
               w.endArray();
           },
           [&](JsonVariantConst v) {
               items.clear();
               for (JsonVariantConst e : v.as<JsonArrayConst>()) items.push_back(e.as<int>());
               return Status::Ok;
           })
        .validate([](JsonVariantConst v) {
            return v.is<JsonArrayConst>() ? tesser::Check::ok()
                                          : tesser::Check::fail(Status::InvalidValue, "expected array");
        });
    api.custom("fixed", [](tesser::JsonWriter& w) { w.string("x"); });

    CHECK_EQ(get(api, "/").body, "{\"items\":[1,2],\"fixed\":\"x\"}");
    CHECK_EQ(set(api, "/items", "[3,4,5]").body, "[3,4,5]");
    CHECK_EQ(items.size(), 3u);
    CHECK_EQ(set(api, "/items", "7").status, Status::InvalidValue);
    CHECK_EQ(set(api, "/", "{\"items\":{}}").status, Status::InvalidValue);
    CHECK_EQ(set(api, "/fixed", "1").status, Status::ReadOnly);
    CHECK_EQ(get(api, "/", schema()).body,
             "{\"type\":\"object\",\"children\":{\"items\":{\"type\":\"custom\",\"writable\":true},"
             "\"fixed\":{\"type\":\"custom\"}}}");
}

// ---- enums -------------------------------------------------------------

enum class Mode { Off, Auto, Manual, Unnamed };

TEST(enums) {
    Api api;
    Mode mode = Mode::Auto;
    api.value("mode", mode, {"off", "auto", "manual"});
    CHECK_EQ(get(api, "/mode").body, "\"auto\"");
    CHECK_EQ(set(api, "/mode", "\"manual\"").body, "\"manual\"");
    CHECK(mode == Mode::Manual);
    Resp r = set(api, "/mode", "\"turbo\"");
    CHECK_EQ(r.status, Status::InvalidValue);
    CHECK(r.body.find("not one of the options") != std::string::npos);
    CHECK_EQ(set(api, "/mode", "1").status, Status::InvalidValue);
    CHECK_EQ(get(api, "/mode", schema()).body,
             "{\"type\":\"string\",\"writable\":true,\"enum\":[\"off\",\"auto\",\"manual\"]}");
    mode = Mode::Unnamed;
    CHECK_EQ(get(api, "/mode").body, "3");
    // A static table of names is kept as it is, not copied.
    static const char* const kModes[] = {"off", "auto", "manual"};
    Mode other = Mode::Off;
    auto& o = api.value("other", other, kModes);
    CHECK(o.options()->begin() == kModes);
    CHECK_EQ(o.options()->size(), size_t(3));
    CHECK_EQ(set(api, "/other", "\"auto\"").body, "\"auto\"");
    CHECK(other == Mode::Auto);
    CHECK_EQ(get(api, "/other", schema()).body,
             "{\"type\":\"string\",\"writable\":true,\"enum\":[\"off\",\"auto\",\"manual\"]}");
}

// Node callbacks are tesser::Fn: inline when small and trivially copyable,
// on the heap otherwise, empty when made from an empty std::function.
TEST(fn_callables) {
    int hits = 0;
    tesser::Fn<int(int)> small = [&hits](int v) { return v + ++hits; };
    CHECK_EQ(small(1), 2);
    std::string text = std::string(40, 'x');  // a capture past 8 bytes: on the heap
    tesser::Fn<size_t()> big = [text]() { return text.size(); };
    CHECK_EQ(big(), size_t(40));
    tesser::Fn<size_t()> moved = std::move(big);
    CHECK(!big);
    CHECK_EQ(moved(), size_t(40));
    moved = nullptr;
    CHECK(!moved);
    std::function<int()> none;
    tesser::Fn<int()> fromNone = none;
    CHECK(!fromNone);
    int (*nullFn)() = nullptr;
    CHECK(!tesser::Fn<int()>(nullFn));
    std::function<int()> some = [] { return 7; };
    tesser::Fn<int()> fromSome = some;
    CHECK_EQ(fromSome(), 7);
    // A read-only enum through an empty setter stays read-only.
    Api api;
    Mode m = Mode::Off;
    std::function<void(Mode)> noSetter;
    api.value("m", [&] { return m; }, noSetter, {"off", "auto", "manual"});
    CHECK_EQ(set(api, "/m", "\"auto\"").status, Status::ReadOnly);
}

// Through a getter, for state another task owns under its own lock.
TEST(enums_through_functions) {
    Api api;
    Mode state = Mode::Off;
    int reads = 0;
    api.value("state", [&] { reads++; return state; }, {"off", "auto", "manual"}).watch();
    CHECK_EQ(get(api, "/state").body, "\"off\"");
    CHECK_EQ(reads, 1);
    CHECK_EQ(get(api, "/state", schema()).body, "{\"type\":\"string\",\"enum\":[\"off\",\"auto\",\"manual\"]}");
    CHECK_EQ(set(api, "/state", "\"auto\"").status, Status::ReadOnly);
    state = Mode::Unnamed;
    CHECK_EQ(get(api, "/state").body, "3");

    Mode mode = Mode::Off;
    api.value(
           "mode", [&] { return mode; },
           [&](Mode m) {
               if (m == Mode::Manual) return false;  // refused at apply time
               mode = m;
               return true;
           },
           {"off", "auto", "manual"})
        .validate([](const std::string& m) { return m != "off"; });
    CHECK_EQ(get(api, "/mode", schema()).body,
             "{\"type\":\"string\",\"writable\":true,\"enum\":[\"off\",\"auto\",\"manual\"]}");
    CHECK_EQ(set(api, "/mode", "\"auto\"").body, "\"auto\"");
    CHECK(mode == Mode::Auto);
    CHECK_EQ(set(api, "/mode", "\"manual\"").status, Status::InvalidValue);  // the setter's false
    CHECK_EQ(set(api, "/mode", "\"off\"").status, Status::InvalidValue);     // the validator
    CHECK_EQ(set(api, "/mode", "\"turbo\"").status, Status::InvalidValue);
    CHECK(mode == Mode::Auto);
}

TEST(schema_hash) {
    Device a, b;
    CHECK_EQ(a.api.schemaHash(), b.api.schemaHash());  // same shape, different instances
    uint32_t before = a.api.schemaHash();
    a.lamp.brightness = 3;
    CHECK_EQ(a.api.schemaHash(), before);  // values don't count
    int extra = 0;
    a.api.value("extra", extra);
    CHECK(a.api.schemaHash() != before);
}

// The root hash is a function of the schema revision and the client's
// access level (docs/DESIGN.md section 7), so view=hash and view=info
// at the root reuse the last hash computed for that level until the schema
// changes. Without the cache every one of them renders the whole schema:
// TesserUI asks view=info twice after every action, and a 45 KB tree took
// 148 µs and 260 allocations per hash on the host (est. 40-95 ms on a
// classic ESP32 under the API lock).

TEST(schema_hash_cache) {
    // The list's describe lambda builds the prototype once per schema
    // render, so `builds` counts the renders: two view=hash GETs of the
    // root render the schema twice without the cache, once with it.
    Api api;
    std::vector<int> rows;
    int builds = 0;
    api.list("rows", rows, [&](tesser::Object& o, int& r) { builds++; o.value("x", r); });
    Query q;
    q.view = View::Hash;
    Resp first = request(api, tesser::Op::Get, "/", nullptr, q);
    Resp second = request(api, tesser::Op::Get, "/", nullptr, q);
    CHECK_EQ(first.status, Status::Ok);
    CHECK_EQ(second.status, Status::Ok);
    CHECK_EQ(first.body, second.body);  // the same hash
    CHECK_EQ(builds, 1);                // the second GET rendered nothing
    // view=info at the root carries the same hash, and reuses the cache.
    Query info;
    info.view = View::Info;
    Resp shown = request(api, tesser::Op::Get, "/", nullptr, info);
    CHECK_EQ(shown.status, Status::Ok);
    CHECK(shown.body.find(second.body) != std::string::npos);
    CHECK_EQ(builds, 1);
}

TEST(schema_hash_cache_label) {
    // A label change is a schema change: the hash differs, and matches the
    // one a fresh Api of the same shape gives.
    Query q;
    q.view = View::Hash;
    Api api;
    int x = 0;
    auto& v = api.value("x", x);
    v.label("First");
    Resp first = request(api, tesser::Op::Get, "/", nullptr, q);
    std::string before = first.body;
    v.label("Renamed");
    Resp second = request(api, tesser::Op::Get, "/", nullptr, q);
    std::string after = second.body;
    CHECK_EQ(first.status, Status::Ok);
    CHECK_EQ(second.status, Status::Ok);
    CHECK(before != after);
    Api fresh;
    int y = 0;
    fresh.value("x", y).label("Renamed");
    Resp third = request(fresh, tesser::Op::Get, "/", nullptr, q);
    CHECK_EQ(third.status, Status::Ok);
    CHECK_EQ(after, third.body);
}

TEST(schema_hash_cache_access) {
    // A node only admins read: anonymous and admin clients hash what they
    // can read, and each level keeps its own hash across GETs.
    Api api;
    int open = 0;
    int hidden = 0;
    api.value("open", open);
    api.value("hidden", hidden).readAccess(tesser::Access::Admin);
    Query q;
    q.view = View::Hash;
    tesser::Client admin;
    admin.authenticated = true;  // level() is Admin
    Resp anon1 = request(api, tesser::Op::Get, "/", nullptr, q);
    Resp admin1 = request(api, tesser::Op::Get, "/", nullptr, q, admin);
    Resp anon2 = request(api, tesser::Op::Get, "/", nullptr, q);
    Resp admin2 = request(api, tesser::Op::Get, "/", nullptr, q, admin);
    CHECK_EQ(anon1.status, Status::Ok);
    CHECK_EQ(admin1.status, Status::Ok);
    CHECK(anon1.body != admin1.body);
    CHECK_EQ(anon1.body, anon2.body);
    CHECK_EQ(admin1.body, admin2.body);
}

// ---- composition -------------------------------------------------------

struct Motor {
    double speed = 0;
    bool invert = false;
};

inline void describe(tesser::Object& o, Motor& m) {
    o.value("speed", m.speed);
    o.value("invert", m.invert);
}

struct Pump {
    int rate = 5;
    void describe(tesser::Object& o) { o.value("rate", rate); }
};

TEST(mount) {
    Api api;
    Motor left, right;
    Pump pump;
    api.mount("left", left);
    api.mount("right", right);
    api.mount("pump", pump);
    CHECK_EQ(get(api, "/").body,
             "{\"left\":{\"speed\":0,\"invert\":false},\"right\":{\"speed\":0,\"invert\":false},\"pump\":{\"rate\":5}}");
    CHECK_EQ(set(api, "/right/speed", "3").body, "3");
    CHECK_EQ(right.speed, 3.0);
    CHECK_EQ(left.speed, 0.0);
}

TEST(declaration_errors) {
    Api api;
    int a = 1, b = 2;
    int before = tesser::declarationErrors();
    api.value("a", a);
    api.value("a", b);           // duplicate
    api.value("bad name", b);    // invalid character
    api.object("o").value("x", a);
    api.object("o").value("y", b);  // reuses the object
    CHECK_EQ(tesser::declarationErrors() - before, 2);
    CHECK_EQ(get(api, "/").body, "{\"a\":1,\"o\":{\"x\":1,\"y\":2}}");
}

// ---- envelope and line transport ----------------------------------------

struct Lines {
    std::vector<std::string> out;
    std::string partial;
    void add(const char* data, size_t len) {
        tesser::testing::HeapExempt client;  // the other end's memory (heap_cases.h)
        partial.append(data, len);
        size_t nl;
        while ((nl = partial.find('\n')) != std::string::npos) {
            out.push_back(partial.substr(0, nl));
            partial.erase(0, nl + 1);
        }
    }
};

inline std::string roundTrip(Api& api, const char* line) {
    Lines lines;
    tesser::LineTransport t(api, [&](const char* d, size_t n) { lines.add(d, n); });
    t.feed(line, strlen(line));
    t.feed('\n');
    return lines.out.size() == 1 ? lines.out[0] : "<" + std::to_string(lines.out.size()) + " lines>";
}

TEST(envelope_requests) {
    Device d;
    CHECK_EQ(roundTrip(d.api, "{\"id\":7,\"op\":\"get\",\"path\":\"/lamp\",\"keys\":\"on\"}"),
             "{\"id\":7,\"status\":\"ok\",\"body\":{\"on\":false}}");
    CHECK_EQ(roundTrip(d.api, "{\"id\":\"a\\\"b\",\"op\":\"set\",\"path\":\"/lamp/brightness\",\"body\":9}"),
             "{\"id\":\"a\\\"b\",\"status\":\"ok\",\"body\":9}");
    CHECK_EQ(d.lamp.brightness, 9);
    CHECK_EQ(roundTrip(d.api, "{\"op\":\"get\",\"path\":\"/\",\"depth\":1}"),
             "{\"status\":\"ok\",\"body\":{\"lamp\":{},\"sensors\":{},\"config\":{}}}");
    CHECK_EQ(roundTrip(d.api, "{\"op\":\"get\",\"path\":\"/sensors/serial\",\"view\":\"schema\"}"),
             "{\"status\":\"ok\",\"body\":{\"type\":\"integer\"}}");
    CHECK_EQ(roundTrip(d.api, "{\"id\":1,\"op\":\"get\",\"path\":\"/\",\"body\":{\"lamp\":{\"on\":null}}}"),
             "{\"id\":1,\"status\":\"ok\",\"body\":{\"lamp\":{\"on\":false}}}");
    // "events" as a boolean is accepted on any request (docs/DESIGN.md section 10.1):
    // answered ok, and ignored by a get.
    CHECK_EQ(roundTrip(d.api, "{\"id\":8,\"op\":\"get\",\"path\":\"/lamp/on\",\"events\":true}"),
             "{\"id\":8,\"status\":\"ok\",\"body\":false}");
}

TEST(envelope_errors) {
    Device d;
    CHECK_EQ(roundTrip(d.api, "{\"id\":3,\"op\":\"get\",\"path\":\"/x\"}"),
             "{\"id\":3,\"status\":\"not_found\",\"body\":{\"error\":\"not_found\",\"path\":\"/x\",\"message\":\"no such node\"}}");
    CHECK_EQ(roundTrip(d.api, "{\"id\":3,\"op\":\"delete\"}"),
             "{\"id\":3,\"status\":\"bad_request\",\"body\":{\"error\":\"bad_request\",\"path\":\"/\",\"message\":"
             "\"op must be \\\"get\\\", \\\"set\\\", \\\"sub\\\" or \\\"unsub\\\"\"}}");
    CHECK_EQ(roundTrip(d.api, "{\"op\":\"get\""),
             "{\"status\":\"bad_request\",\"body\":{\"error\":\"bad_request\",\"path\":\"/\",\"message\":\"malformed JSON\"}}");
    CHECK(roundTrip(d.api, "{\"id\":{},\"op\":\"get\"}").find("id must be a scalar") != std::string::npos);
    CHECK(roundTrip(d.api, "{\"op\":\"get\",\"depth\":-1}").find("depth must be") != std::string::npos);
    CHECK(roundTrip(d.api, "{\"op\":\"get\",\"keys\":[\"a\"]}").find("keys must be") != std::string::npos);
}

// Request bodies nest as deep over an envelope as over HTTP: maxDepth + 1.
TEST(envelope_nesting) {
    Api api;
    int x = 0;
    api.object("a").object("b").object("c").value("x", x);
    api.config().maxDepth = 3;
    CHECK(roundTrip(api, "{\"op\":\"set\",\"path\":\"/\",\"body\":{\"a\":{\"b\":{\"c\":{\"x\":1}}}}}")
              .find("\"status\":\"ok\"") != std::string::npos);
    CHECK_EQ(x, 1);
    CHECK(roundTrip(api, "{\"op\":\"set\",\"path\":\"/\",\"body\":{\"a\":{\"b\":{\"c\":{\"x\":[2]}}}}}")
              .find("envelope nested too deeply") != std::string::npos);
    CHECK_EQ(x, 1);
}

// A queued set's body is re-parsed by poll() at the nesting the request came
// in at, not at the writer's: the deepest body enqueue() took (maxDepth + 1
// levels) runs its action instead of being answered "out of memory" though no
// memory ran out.
TEST(queued_reparse_nesting) {
    Api api;
    api.config().maxDepth = 65;
    api.config().queued = true;
    int ran = 0;
    api.action("take", [&](JsonVariantConst) { ran++; });
    // The deepest body the client parses at this maxDepth: requestNesting()
    // objects around a value.
    const int levels = tesser::requestNesting(api.config().maxDepth);
    std::string body;
    for (int i = 0; i < levels; i++) body += "{\"a\":";
    body += "1";
    for (int i = 0; i < levels; i++) body += "}";
    tesser::LocalClient c(api);
    Status st = Status::Internal;
    CHECK(c.set("/take", body, [&](Status s, JsonVariantConst) { st = s; }));
    CHECK_EQ(api.queuedRequests(), 1u);
    api.poll(1000);
    CHECK_EQ(api.queuedRequests(), 0u);
    CHECK_EQ(c.process(), 1u);
    CHECK_EQ(ran, 1);  // the action ran, not the "out of memory" refusal
    CHECK_EQ(st, Status::Ok);
}

// Buffered envelope replies (NowTP, deferred replies) are limited by
// maxResponse; streamed ones (serial, WebSocket) aren't: see stream_cases.h.
inline std::string bufferedRoundTrip(Api& api, const char* text) {
    std::string out;
    tesser::handleEnvelope(api, text, tesser::Client(), [&](const std::string& m) { out = m; });
    return out;
}

TEST(envelope_response_limit) {
    Device d;
    d.api.config().maxResponse = 64;
    std::string r = bufferedRoundTrip(d.api, "{\"id\":1,\"op\":\"get\",\"path\":\"/\"}");
    CHECK(r.find("\"status\":\"too_large\"") != std::string::npos);
    CHECK(r.size() <= 120);
    d.api.config().maxResponse = 0;  // unlimited
    CHECK(bufferedRoundTrip(d.api, "{\"id\":1,\"op\":\"get\",\"path\":\"/\"}").find("\"status\":\"ok\"") !=
          std::string::npos);
}

// An error repeats the client's path, so the error itself may not fit: it is
// then sent without path and message, never cut (found by fuzzing).
TEST(envelope_error_over_limit) {
    Device d;
    d.api.config().maxResponse = 1024;
    for (const char* unit : {"a", "\\u0001"}) {  // a control character takes six in JSON
        std::string path = "/";
        for (int i = 0; i < 1000; i++) path += unit;
        std::string r = bufferedRoundTrip(d.api, ("{\"id\":1,\"op\":\"get\",\"path\":\"" + path + "\"}").c_str());
        JsonDocument doc;
        CHECK(!tesser::parseJson(doc, r));
        CHECK(doc["status"] == "not_found");
        CHECK(doc["body"]["error"] == "not_found");
        CHECK(doc["body"]["path"].isNull());
    }
    // One that fits keeps them.
    std::string r = bufferedRoundTrip(d.api, "{\"id\":1,\"op\":\"get\",\"path\":\"/nope\"}");
    CHECK(r.find("\"path\":\"/nope\",\"message\":") != std::string::npos);
}

// Every refusal message in envelope.cpp, one row each: a check that loses
// its branch loses its row here. The message is as it appears in the reply.
// handleEnvelope (not roundTrip): LineTransport drops lines without a
// leading '{', so "envelope must be an object" only reaches the parser
// through it, as over WebSocket.
TEST(envelope_validation_table) {
    Device d;
    struct Row {
        std::string envelope;
        const char* message;
    };
    const std::string longId(tesser::EnvelopeId::kMax + 1, 'x');  // serializes to kMax + 3 bytes
    const Row rows[] = {
        {"[1]", "envelope must be an object"},
        {"{\"id\":\"" + longId + "\",\"op\":\"get\"}", "id too long"},
        {"{\"op\":\"get\",\"path\":42}", "path must be a string"},
        {"{\"op\":\"get\",\"exclude\":[1]}", "exclude must be a comma-separated string"},
        {"{\"op\":\"get\",\"view\":\"nope\"}", "view must be \\\"value\\\", \\\"schema\\\", \\\"hash\\\" or \\\"info\\\""},
        {"{\"op\":\"get\",\"interval\":-1}", "interval must be a non-negative integer (ms)"},
        {"{\"op\":\"get\",\"interval\":\"5\"}", "interval must be a non-negative integer (ms)"},
        {"{\"op\":\"get\",\"remotes\":\"yes\"}", "remotes must be a boolean"},
        {"{\"op\":\"get\",\"snapshot\":5}", "snapshot must be a boolean"},
    };
    for (const Row& row : rows) {
        std::string r = bufferedRoundTrip(d.api, row.envelope.c_str());
        CHECK(r.find("\"status\":\"bad_request\"") != std::string::npos);
        CHECK(r.find(row.message) != std::string::npos);
    }
}

TEST(line_transport_overrun) {
    // A line that lost bytes on the way in (a UART overrun) isn't parsed,
    // even when what is left still is JSON: it is answered busy under its
    // id, for the client to send it again; the next line is read as usual.
    Device d;
    Lines lines;
    tesser::LineTransport t(d.api, [&](const char* data, size_t n) { lines.add(data, n); });
    const char head[] = "{\"id\":7,\"op\":\"set\",\"path\":\"/lamp/brightness\",";
    t.feed(head, sizeof(head) - 1);
    t.lineDamaged();
    const char tail[] = "\"body\":12}\n";  // "body":120 lost a byte, say
    t.feed(tail, sizeof(tail) - 1);
    CHECK_EQ(lines.out.size(), 1u);
    if (!lines.out.empty())
        CHECK_EQ(lines.out[0], "{\"id\":7,\"status\":\"busy\",\"body\":{\"error\":\"busy\",\"reason\":\"line_overrun\","
                               "\"path\":\"/\",\"message\":\"bytes of the line were lost: send it again\"}}");
    CHECK_EQ(d.lamp.brightness, 128);
    CHECK_EQ(t.overruns(), 1u);
    const char again[] = "{\"id\":8,\"op\":\"get\",\"path\":\"/lamp/brightness\"}\n";
    t.feed(again, sizeof(again) - 1);
    CHECK_EQ(lines.out.size(), 2u);
    if (lines.out.size() == 2) CHECK_EQ(lines.out[1], "{\"id\":8,\"status\":\"ok\",\"body\":128}");
}

TEST(line_transport_queued_output) {
    // queueOutput(): notifications made under the API lock, in another task,
    // wait for the line's own task to flush() them, without the lock.
    Device d;
    Lines lines;
    bool notifying = false;
    tesser::LineTransport t(d.api, [&](const char* data, size_t n) {
        CHECK(!notifying);  // not from the notifying task, under the API lock
        lines.add(data, n);
    });
    int woken = 0;
    t.queueOutput([&woken] { woken++; });
    const char* sub = "{\"id\":1,\"op\":\"sub\",\"path\":\"/lamp\",\"snapshot\":false}\n";
    t.feed(sub, strlen(sub));
    CHECK_EQ(lines.out.size(), 1u);  // the reply, streamed by this task
    set(d.api, "/lamp/brightness", "7");
    notifying = true;
    d.api.poll(100000);
    notifying = false;
    CHECK_EQ(woken, 1);
    CHECK_EQ(lines.out.size(), 1u);
    t.flush();
    CHECK_EQ(lines.out.size(), 2u);
    if (lines.out.size() == 2) CHECK_EQ(lines.out[1], "{\"op\":\"change\",\"path\":\"/lamp\",\"body\":{\"brightness\":7}}");
    t.flush();
    CHECK_EQ(lines.out.size(), 2u);
}

// A port whose host stops reading for a while: `drops` output calls, from
// the `from`-th on, are dropped, and the line told (outputDropped()).
struct DroppingPort {
    explicit DroppingPort(Api& api)
        : line(api, [this](const char* data, size_t n) {
              int call = calls++;
              if (call >= from && call < from + drops) {
                  line.outputDropped();
              } else {
                  out.append(data, n);
              }
          }) {}
    void ask(const std::string& request) { line.feed(request.data(), request.size()); }
    std::string out;
    int calls = 0, from = 0, drops = 0;
    tesser::LineTransport line;
};

TEST(line_transport_cut_reply_does_not_parse) {
    // Whatever piece of a streamed reply a port nobody reads drops, what
    // arrives must not parse as a whole reply (a long array only lacked some
    // elements), and the next reply is whole, on its own line, even when the
    // newline is what was dropped.
    Api api;
    std::vector<int> samples;
    for (int i = 0; i < 1500; i++) samples.push_back(1000 + i);
    api.array("samples", samples);
    int x = 5;
    api.value("x", x);
    const std::string all = "{\"id\":1,\"op\":\"get\",\"path\":\"/samples\"}\n";
    DroppingPort whole(api);
    whole.ask(all);
    CHECK(whole.calls > 5);
    for (int drops = 1; drops <= 2; drops++) {
        for (int from = 0; from < whole.calls; from++) {
            DroppingPort port(api);
            port.from = from;
            port.drops = drops;
            port.ask(all);
            size_t end = port.out.find('\n');
            JsonDocument doc;
            CHECK(deserializeJson(doc, port.out.substr(0, end)) || from == whole.calls - 1);
            port.drops = 0;
            size_t before = port.out.size();
            port.ask("{\"id\":2,\"op\":\"get\",\"path\":\"/x\"}\n");
            std::string next = port.out.substr(before);
            if (before && port.out[before - 1] != '\n') {
                CHECK_EQ(next.substr(0, 1), "\n");
                next.erase(0, 1);
            }
            if (!next.empty() && next[0] == '\n') next.erase(0, 1);  // nothing of the first arrived
            CHECK_EQ(next, "{\"id\":2,\"status\":\"ok\",\"body\":5}\n");
        }
    }
}

TEST(line_transport_dropped_notification_is_told) {
    // A change notification the port drops is one that didn't go: it is
    // tried again, with "overflow", once the host reads.
    Api api;
    int x = 0;
    auto& node = api.value("x", x);
    DroppingPort port(api);
    port.ask("{\"id\":1,\"op\":\"sub\",\"path\":\"/\"}\n");
    uint32_t t = 1000;
    x = 1;
    node.changed();
    api.poll(t += 1000);
    CHECK(port.out.find("{\"op\":\"change\",\"path\":\"/\",\"body\":{\"x\":1}}\n") != std::string::npos);
    port.out.clear();
    port.from = 0;
    port.drops = 1 << 20;
    x = 2;
    node.changed();
    api.poll(t += 1000);
    CHECK_EQ(port.out, "");
    port.drops = 0;
    for (int i = 0; i < 3; i++) api.poll(t += 1000);
    CHECK_EQ(port.out, "\n{\"op\":\"change\",\"path\":\"/\",\"body\":{\"x\":2},\"overflow\":true}\n");
}

TEST(line_transport_dropped_log_ends_before_the_reply) {
    // The end of a log line is dropped: the next reply still starts on its
    // own line.
    Device d;
    std::string out;
    tesser::LineTransport line(d.api, [&](const char* data, size_t n) { out.append(data, n); });
    line.logOutput([&](const char* data, size_t n) {
        out.append(data, n / 2);
        line.outputDropped();
    });
    line.deferLog("I (1) hello\n", 12);
    std::string req = "{\"id\":2,\"op\":\"get\",\"path\":\"/lamp/brightness\"}\n";
    line.feed(req.data(), req.size());
    CHECK_EQ(out, "I (1) \n{\"id\":2,\"status\":\"ok\",\"body\":128}\n");
}

TEST(line_transport_notification_handed_over) {
    // A line busy with a streamed reply takes a change notification into
    // pending_ (docs/DESIGN.md section 9): the API's flush hands the rendered
    // notification over (Subscriber::notifyOwned(), section 15), and the line
    // moves it into the queue rather than copy it. The queue's own
    // bookkeeping -- pending_'s blocks, the lock check's held-mutex list --
    // settles over the first hand-overs; across the last one the message is
    // the only thing that can allocate, and it is handed over: none counted
    // after the line took the hand-over, the copy before it.
    Device d;
    Lines lines;
    std::string bulk(3000, 'x');
    d.api.value("bulk", bulk);
    // Counts the allocations across each hand-over, from wherever it comes.
    struct Counting : tesser::LineTransport {
        using LineTransport::LineTransport;
        std::vector<size_t> handoverAllocs;
        bool notifyOwned(std::string&& m, tesser::Delivery delivery) override {
            size_t before = tesser::testing::heapAllocations();
            bool ok = LineTransport::notifyOwned(std::move(m), delivery);
            handoverAllocs.push_back(tesser::testing::heapAllocations() - before);
            return ok;
        }
    };
    bool changed = false;
    Counting t(d.api, [&](const char* data, size_t n) {
        if (changed) {
            // The first piece of the streamed reply: the line is busy, so the
            // flush's hand-over lands in pending_ (streaming_, section 9).
            changed = false;
            d.api.poll(400);
        }
        lines.add(data, n);
    });
    t.queueOutput([] {});  // the line queues, as Bluetooth's
    const char* sub = "{\"id\":1,\"op\":\"sub\",\"path\":\"/lamp\",\"snapshot\":false}\n";
    t.feed(sub, strlen(sub));
    CHECK_EQ(lines.out.size(), 1u);
    lines.out.clear();
    // Three changes go first, settling the queue's bookkeeping.
    for (int i = 0; i < 3; i++) {
        d.lamp.brightness = 1 + i;
        d.api.changed("/lamp/brightness");
        d.api.poll(100 + i * 10);
    }
    CHECK_EQ(t.handoverAllocs.size(), 3u);
    // The fourth waits for the streamed reply, which keeps the line busy.
    d.lamp.brightness = 4;
    d.api.changed("/lamp/brightness");
    changed = true;
    const char* get = "{\"id\":2,\"op\":\"get\",\"path\":\"/bulk\"}\n";
    t.feed(get, strlen(get));
#if !defined(ESP_PLATFORM)
    // On target heapAllocations() counts nothing (host only). The last
    // hand-over: the message handed over, not copied -- none counted. Before
    // the line took the hand-over, the copy was counted (one).
    CHECK_EQ(t.handoverAllocs.size(), 4u);
    if (t.handoverAllocs.size() == 4) CHECK_EQ(t.handoverAllocs.back(), size_t(0));
#endif
    // The queued notifications arrive at the end of the stream, after the
    // reply they waited for, in the order they were handed over.
    CHECK_EQ(lines.out.size(), 5u);
    if (lines.out.size() == 5) {
        CHECK(lines.out[0].find("{\"id\":2,\"status\":\"ok\",\"body\":\"") == 0);
        for (int i = 0; i < 4; i++)
            CHECK_EQ(lines.out[1 + i],
                     std::string("{\"op\":\"change\",\"path\":\"/lamp\",\"body\":{\"brightness\":" +
                                 std::to_string(1 + i) + "}}"));
    }
}

TEST(line_transport_deferred_reply_takes_message) {
    // A deferred (detached) reply on a queued line: end() hands its buffer
    // to the line's Send, which may take it. In queueOutput() mode the
    // message waits in pending_; the rvalue send() moves it there, the
    // const& form copies it. Across replyWith() (begin/write/end) the
    // settled count is the buffer's own growth plus pending_'s blocks;
    // the copy into pending_ was one more, before the Send took the
    // message. The first round also grows pending_ for the first time.
    Api api;
    tesser::Pending saved;
    api.action("slow", [&](tesser::Call& call) { saved = call.defer(); });
    Lines lines;
    tesser::LineTransport t(api, [&](const char* data, size_t n) { lines.add(data, n); });
    t.queueOutput([] {});
    const std::string bulk(400, 'x');
    std::vector<size_t> allocs;
    for (int i = 0; i < 4; i++) {
        std::string req = "{\"id\":" + std::to_string(i + 1) + ",\"op\":\"set\",\"path\":\"/slow\"}\n";
        t.feed(req.data(), req.size());
        CHECK(static_cast<bool>(saved));
        size_t before = tesser::testing::heapAllocations();
        saved.replyWith([&](tesser::JsonWriter& w) { w.string(bulk); });
        allocs.push_back(tesser::testing::heapAllocations() - before);
        CHECK_EQ(lines.out.size(), 0u);  // queued: nothing until flush()
        t.flush();
        CHECK_EQ(lines.out.size(), 1u);
        if (!lines.out.empty()) {
            CHECK_EQ(lines.out[0],
                     std::string("{\"id\":") + std::to_string(i + 1) + ",\"status\":\"ok\",\"body\":\"" + bulk + "\"}");
            lines.out.clear();
        }
    }
#if !defined(ESP_PLATFORM)
    // On target heapAllocations() counts nothing (host only). Upper bounds:
    // libstdc++ allocates 5 times, libc++ 4.
    CHECK_EQ(allocs.size(), 4u);
    if (allocs.size() == 4) {
        CHECK(allocs[1] <= size_t(5));
        CHECK(allocs[2] <= size_t(5));
        CHECK(allocs[3] <= size_t(5));
    }
#endif
}

TEST(line_transport_framing) {
    Device d;
    Lines lines;
    tesser::LineTransport t(d.api, [&](const char* data, size_t n) { lines.add(data, n); });
    const char input[] =
        "I (123) boot: log noise\n"
        "\n"
        "\xff\x00\x13  {\"id\":1,\"op\":\"get\",\"path\":\"/lamp/on\"}\r\n"
        "{\"id\":2,\"op\":\"get\",\"path\":\"/lamp/brightness\"}\n";
    t.feed(input, sizeof(input) - 1);
    CHECK_EQ(lines.out.size(), 2u);
    if (lines.out.size() == 2) {
        CHECK_EQ(lines.out[0], "{\"id\":1,\"status\":\"ok\",\"body\":false}");
        CHECK_EQ(lines.out[1], "{\"id\":2,\"status\":\"ok\",\"body\":128}");
    }

    d.api.config().maxRequestBody = 16;
    lines.out.clear();
    std::string longLine = "{\"op\":\"get\",\"path\":\"/" + std::string(400, 'a') + "\"}\n";
    t.feed(longLine.data(), longLine.size());
    CHECK_EQ(lines.out.size(), 1u);
    if (!lines.out.empty()) CHECK(lines.out[0].find("too_large") != std::string::npos);
    CHECK_EQ(t.overflows(), 1u);
    // The transport recovers on the next line.
    const char* ok = "{\"op\":\"get\",\"path\":\"/lamp/on\"}\n";
    t.feed(ok, strlen(ok));
    CHECK_EQ(lines.out.size(), 2u);
    // A line with an id is refused under it.
    lines.out.clear();
    longLine = "{\"id\":\"big\",\"op\":\"get\",\"path\":\"/" + std::string(400, 'a') + "\"}\n";
    t.feed(longLine.data(), longLine.size());
    CHECK_EQ(lines.out.size(), 1u);
    if (!lines.out.empty()) CHECK_EQ(lines.out[0].substr(0, 33), "{\"id\":\"big\",\"status\":\"too_large\",");
}

TEST(deferred_replies) {
    Api api;
    tesser::Pending saved;
    api.action("slow", [&](tesser::Call& call) { saved = call.defer(); });

    Lines lines;
    tesser::LineTransport t(api, [&](const char* data, size_t n) { lines.add(data, n); });
    const char* req = "{\"id\":5,\"op\":\"set\",\"path\":\"/slow\"}\n";
    t.feed(req, strlen(req));
    CHECK_EQ(lines.out.size(), 0u);
    CHECK(static_cast<bool>(saved));
    CHECK_EQ(api.pending(), 1);
    saved.reply(3.5);
    saved.reply(1);  // ignored: first reply wins
    CHECK_EQ(lines.out.size(), 1u);
    if (!lines.out.empty()) CHECK_EQ(lines.out[0], "{\"id\":5,\"status\":\"ok\",\"body\":3.5}");
    CHECK_EQ(api.pending(), 0);

    // A dropped handle answers "internal" instead of leaving the client hanging.
    lines.out.clear();
    t.feed(req, strlen(req));
    saved = tesser::Pending();
    CHECK_EQ(lines.out.size(), 1u);
    if (!lines.out.empty()) CHECK(lines.out[0].find("\"status\":\"internal\"") != std::string::npos);
    CHECK_EQ(api.pending(), 0);

    // Too many in flight: "busy".
    api.config().maxPending = 1;
    std::vector<tesser::Pending> held;
    api.action("hold", [&](tesser::Call& call) { held.push_back(call.defer()); });
    lines.out.clear();
    const char* hold = "{\"id\":6,\"op\":\"set\",\"path\":\"/hold\"}\n";
    t.feed(hold, strlen(hold));
    t.feed(hold, strlen(hold));
    CHECK_EQ(lines.out.size(), 1u);
    if (!lines.out.empty()) CHECK(lines.out[0].find("\"status\":\"busy\"") != std::string::npos);
    held.clear();  // releases the first: internal error reply
    CHECK_EQ(api.pending(), 0);

    // Transports that can't defer report it.
    Resp r = set(api, "/slow", nullptr);
    CHECK_EQ(r.status, Status::NotAllowed);
    CHECK(!saved);
}

TEST(deferred_not_in_patch) {
    Api api;
    api.action("slow", [](tesser::Call& call) { call.defer(); });
    CHECK_EQ(set(api, "/", "{\"slow\":null}").status, Status::BadRequest);
}

}  // namespace cases
