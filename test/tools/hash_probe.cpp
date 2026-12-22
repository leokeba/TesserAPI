// hash_probe: timing probe for the root hash render path
// (Handler::hashHex -> renderSchema, src/tesser/api_render.cpp).
//
// A synthetic ~34 KB schema tree, -O2, median of 300 GETs, operator new
// counted. Prints, for view=info and view=hash: the cold time of the first
// GET, the warm (cached) median, and the cold median after a schema change
// (a label toggle retires the cached hash). Baselines measured on the bench
// with the scratch probe that motivated this card: view=info 155 us cold /
// 1.0 us warm, 36/6 allocations. This is a tool, not a test: timing is
// machine-dependent, so it is not a ctest case. Build and run it from a
// -DTESSER_SANITIZE=OFF build (ASan distorts both numbers); it also builds
// under tk check's default configure.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <string>
#include <vector>

#include "TesserAPI.h"
#include "check.h"

// Count every heap allocation the measured GETs make. malloc-backed, so
// ASan/UBSan still intercept the underlying allocation; on failure abort
// rather than throw (the host build has -fno-exceptions). Under
// ThreadSanitizer the runtime replaces operator new/delete itself, so the
// counting replacements below are not emitted there (g_allocs stays 0);
// the probe still times the GETs.
static long long g_allocs = 0;

#if defined(__has_feature)
#  if !__has_feature(thread_sanitizer)
#    define HASH_PROBE_COUNT_ALLOCS 1
#  endif
#elif !defined(__SANITIZE_THREAD__)
#  define HASH_PROBE_COUNT_ALLOCS 1
#endif

#if defined(HASH_PROBE_COUNT_ALLOCS)
void* operator new(std::size_t n) {
    ++g_allocs;
    void* p = std::malloc(n ? n : 1);
    if (!p) std::abort();
    return p;
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void* operator new[](std::size_t n) { return operator new(n); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
#endif  // HASH_PROBE_COUNT_ALLOCS

using tesser::Api;
using tesser::Status;
using tesser::ValueNode;
using tesser::View;

namespace {

// Tree shape: enough labelled, ranged, documented integer fields for the
// schema to render at ~34 KB (printed, and checked, below), plus one list
// per device: a list's describe lambda rebuilds its prototype on every
// render, which is where a cold hash spends its allocations (a plain field
// renders allocation-free).
constexpr int kDevices = 18;
constexpr int kFields = 11;

struct Resp {
    Status status;
    std::string body;
};

Resp get(Api& api, View view) {
    tesser::Request req;
    req.op = tesser::Op::Get;
    req.path = "/";
    req.query.view = view;
    tesser::StringReply reply;
    api.handle(req, reply);
    return {reply.status, reply.body};
}

struct Sample {
    double us;
    long long allocs;
};

Sample timedGet(Api& api, View view) {
    g_allocs = 0;
    const auto t0 = std::chrono::steady_clock::now();
    Resp r = get(api, view);
    const auto t1 = std::chrono::steady_clock::now();
    CHECK_EQ(r.status, Status::Ok);
    return {std::chrono::duration<double, std::micro>(t1 - t0).count(), g_allocs};
}

double median(std::vector<double> values) {
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

long long medianAlloc(std::vector<long long> values) {
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

// Builds the tree; `probe` is one field whose label is toggled to force a
// re-render. `names`/`labels` outlive the Api (node names are stored by
// reference in some paths, so keep the strings alive for the measurement).
void buildTree(Api& api, std::vector<int>& backing, std::vector<std::vector<int>>& rows,
               std::vector<std::string>& names, std::vector<std::string>& labels, ValueNode*& probe) {
    backing.assign(static_cast<std::size_t>(kDevices * kFields), 0);
    rows.assign(static_cast<std::size_t>(kDevices), {});
    // Node names are stored as pointers into the caller's buffers, so the
    // vectors must never reallocate (and move a string) after a node took
    // one: reserve everything up front.
    names.reserve(static_cast<std::size_t>(kDevices * (kFields + 2)));
    labels.reserve(static_cast<std::size_t>(kDevices * kFields));
    probe = nullptr;
    for (int d = 0; d < kDevices; ++d) {
        names.push_back("device" + std::to_string(d));
        auto& dev = api.object(names.back().c_str()).label("Device");
        for (int f = 0; f < kFields; ++f) {
            names.push_back("field" + std::to_string(f));
            labels.push_back("Field " + std::to_string(f) + " of device " + std::to_string(d));
            auto& field = dev.value(names.back().c_str(), backing[static_cast<std::size_t>(d * kFields + f)])
                              .label(labels.back().c_str())
                              .range(0, 100)
                              .unit("%")
                              .doc("A synthetic sensor reading.");
            if (d == 0 && f == 0) probe = &field;
        }
        names.push_back("rows");
        dev.list(names.back().c_str(), rows[static_cast<std::size_t>(d)],
                 [](tesser::Object& o, int& r) { o.value("x", r).range(0, 100); });
    }
    CHECK(probe != nullptr);
}

void measure(const char* name, View view) {
    Api api;
    std::vector<int> backing;
    std::vector<std::vector<int>> rows;
    std::vector<std::string> names;
    std::vector<std::string> labels;
    ValueNode* probe = nullptr;
    buildTree(api, backing, rows, names, labels, probe);

    Resp schema = get(api, View::Schema);
    CHECK_EQ(schema.status, Status::Ok);
    CHECK(schema.body.size() >= 30000 && schema.body.size() <= 40000);

    // Cold: the first GET on a fresh Api renders the whole schema.
    Sample coldFirst = timedGet(api, view);
    Resp first = get(api, view);

    // Warm: the cached hash, median of 300 GETs.
    std::vector<double> warmUs;
    std::vector<long long> warmAllocs;
    std::string warmBody;
    for (int i = 0; i < 300; ++i) {
        Sample s = timedGet(api, view);
        warmUs.push_back(s.us);
        warmAllocs.push_back(s.allocs);
        if (i == 0) warmBody = get(api, view).body;
    }
    CHECK_EQ(warmBody, first.body);  // the cache returns the same hash

    // Cold again: each label toggle bumps the schema revision, so the next
    // GET renders again. Median of 11 toggles.
    std::vector<double> coldUs;
    std::vector<long long> coldAllocs;
    std::string prevBody = warmBody;
    for (int i = 0; i < 11; ++i) {
        probe->label(i % 2 == 0 ? "Probe A" : "Probe B");
        Sample s = timedGet(api, view);
        coldUs.push_back(s.us);
        coldAllocs.push_back(s.allocs);
        Resp after = get(api, view);
        CHECK(after.body != prevBody);  // the hash moved with the schema
        prevBody = after.body;
    }

    std::printf("%s schema_bytes=%zu cold_first_us=%.2f cold_first_allocs=%lld "
                "warm_median_us=%.2f warm_median_allocs=%lld "
                "cold_after_change_median_us=%.2f cold_after_change_median_allocs=%lld\n",
                name, schema.body.size(), coldFirst.us, coldFirst.allocs, median(warmUs),
                medianAlloc(warmAllocs), median(coldUs), medianAlloc(coldAllocs));
}

}  // namespace

int main() {
    measure("view=info", View::Info);
    measure("view=hash", View::Hash);
    return check::g_caseFailures ? 1 : 0;
}
