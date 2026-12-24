// core_export_probe: an application that only links tesser_core and sets
// no compile options of its own. Copied from the Device declaration in
// test/core_cases.h:121-129 (a value and an action) and TEST(actions) at
// test/core_cases.h:655.
//
// Scenario: linking tesser_core must carry -fno-rtti to the consumer,
// because the library itself is built with it (CMakeLists.txt:149). Without
// the export the consumer is compiled with RTTI on, and linking fails with
// "undefined reference to `typeinfo for tesser::Node'" -- an error that
// names neither the cause nor the option. Once the export lands this
// executable links and its value/action round trip below runs.
#include <string>

#include "TesserAPI.h"
#include "check.h"

using tesser::Api;
using tesser::Query;
using tesser::Status;

namespace {

struct Resp {
    Status status;
    std::string body;
};

Resp request(Api& api, tesser::Op op, const char* path, const char* body = nullptr) {
    JsonDocument doc;
    tesser::Request req;
    req.op = op;
    req.path = path;
    req.query = Query();
    if (body) {
        if (deserializeJson(doc, body)) return {Status::Internal, "test body is not JSON"};
        req.body = doc.as<JsonVariantConst>();
    }
    tesser::StringReply reply;
    api.handle(req, reply);
    if (!reply.begun || !reply.ended) return {Status::Internal, "reply not completed"};
    return {reply.status, reply.body};
}

}  // namespace

int main() {
    Api api;
    int brightness = 128;
    bool on = false;
    int toggles = 0;
    api.value("brightness", brightness).range(0, 255);
    api.action("toggle", [&] {
        on = !on;
        ++toggles;
    });

    CHECK_EQ(request(api, tesser::Op::Get, "/brightness").body, "128");
    CHECK_EQ(request(api, tesser::Op::Set, "/brightness", "42").body, "42");
    CHECK_EQ(brightness, 42);
    CHECK_EQ(request(api, tesser::Op::Set, "/toggle").body, "null");
    CHECK(on);
    CHECK_EQ(toggles, 1);
    // The value survives the action: both declarations share one Api.
    CHECK_EQ(request(api, tesser::Op::Get, "/brightness").body, "42");
    return check::g_caseFailures ? 1 : 0;
}
