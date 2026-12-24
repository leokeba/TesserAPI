// What one node of the tree costs on the heap, pinned per declaration
// (docs/DESIGN.md sections 7.1 and 15). Each row is the bytes a declaration
// adds, measured with the same hook the memory cases use, so a layout change
// either keeps a number or updates it here in the same commit, with the
// measurement that motivated it. Host numbers (64-bit); the 32-bit target
// figures are in DESIGN.md, computed from the same layout.
#pragma once

#include "check.h"
#include "core_cases.h"
#include "tesser/testing/heap_limit.h"

#include <cstdint>

// The rows are 64-bit host figures: a 32-bit build (CI's -m32 job) has
// other sizes, which DESIGN.md gives, so these cases are left out there.
#if UINTPTR_MAX > 0xFFFFFFFFu

namespace tree_ram_cases {

using tesser::testing::heapUsed;

// Runs `expr` and checks the heap moved exactly `want` bytes.
#define PIN_BYTES(want, expr)                        \
    do {                                             \
        size_t before = heapUsed();                  \
        expr;                                        \
        CHECK_EQ(heapUsed() - before, size_t(want)); \
    } while (0)

// Access levels live in the node itself (docs/DESIGN.md section 13.1): they
// fit the node's existing padding, so declaring one never grows a node and
// never costs a metadata block. Node's size is what every node costs; a
// change to it must re-measure the rows below.
static_assert(sizeof(tesser::Node) == 40,
              "Node changed size: re-measure what a node costs (docs/DESIGN.md section 15)");

// Every row below is a heapUsed()/heapAllocations() measurement, which is
// 0 without the replacement operators: skipped under ThreadSanitizer.
#if !defined(TESSER_HEAP_LIMIT_TSAN)
TEST(tree_ram_value) {
    using namespace tesser;
    Api api;
    int i = 0;
    int brightness = 128;
    // A value bound to a variable, and what each modifier adds to it.
    PIN_BYTES(48, api.value("v_bare", i));
    PIN_BYTES(48, api.value("v_access", i).readAccess(Access::Admin).writeAccess(Access::Admin));
    // Watch and validate are separate fields of one block: the hash alone
    // is one slot, the validator Fn alone is three slots on the host
    // (16 B on 32-bit targets, where the hash is 4 B).
    PIN_BYTES(64, api.value("v_watch", i).watch());
    PIN_BYTES(80, api.value("v_validate", i).validate([](int) { return Check::ok(); }));
    PIN_BYTES(88, api.value("v_watch_validate", i).watch().validate([](int) { return Check::ok(); }));
    PIN_BYTES(64, api.value("v_access_watch", i).readAccess(Access::Admin).writeAccess(Access::Admin).watch());
    // The annotated value of a typical /sys node, all at once: node, then one
    // metadata block (doc, label, unit, step, range, two hints, the validator
    // and the watch hash in separate fields), nothing else.
    PIN_BYTES(176, api.value("v_everything", brightness)
                       .doc("PWM duty")
                       .label("Brightness")
                       .unit("%")
                       .step(5)
                       .range(0, 255)
                       .ui("widget", "knob")
                       .ui("advanced")
                       .readAccess(Access::Admin)
                       .writeAccess(Access::Admin)
                       .persist()
                       .watch()
                       .validate([](int v) { return v >= 0 ? Check::ok() : Check::fail(Status::InvalidValue, "neg"); }));
}

TEST(tree_ram_const_metadata) {
    using namespace tesser;
    Api api;
    int i = 0;
    auto all = [] { return Meta().doc("D").label("L").unit("%").step(5).range(0, 255).ui("widget", "knob").ui("advanced"); };
    // The same fields set at run time cost a metadata block; annotated,
    // they cost nothing: the node alone (48 B), the block living in flash.
    // The run-time row only holds when neither define drops a field.
#if !defined(TESSER_NO_DESCRIPTIONS) && !defined(TESSER_NO_UI)
    PIN_BYTES(144, api.value("r_all", i).doc("D").label("L").unit("%").step(5).range(0, 255).ui("widget", "knob").ui("advanced"));
#endif
    PIN_BYTES(48, api.value("k_all", i).annotate(all));
    PIN_BYTES(48 + 8 + 8 + 8, api.value("k_watch", i).annotate(all).watch());
}

TEST(tree_ram_enum_names) {
    using namespace tesser;
    Api api;
    enum Mode : int { kA, kB, kC };
    Mode m = kA;
    static const char* const kNames[] = {"a", "b", "c"};
    // A braced list is copied (3 pointers here); a static array is kept.
    // The names themselves are literals either way, in flash.
    PIN_BYTES(88, api.value("e_braced", m, {"a", "b", "c"}));
    PIN_BYTES(64, api.value("e_static", m, kNames));
}

TEST(tree_ram_object) {
    using namespace tesser;
    Api api;
    PIN_BYTES(56, api.object("o_bare"));
    PIN_BYTES(128, api.object("o_annotated").label("O2").ui("icon", "info").ui("group", "Device").ui("summary", "state"));
    // An event under an object: the object's own bytes are above.
    Object& btn = api.object("btn");
    PIN_BYTES(56, btn.event("pressed"));
}

TEST(tree_ram_action) {
    using namespace tesser;
    Api api;
    int i = 0;
    int brightness = 128;
    // The node holds the callable inline when it fits (8 bytes of captures);
    // a bigger capture list goes on the heap with it.
    PIN_BYTES(96, api.action("a_empty", [] {}));
    PIN_BYTES(96, api.action("a_one", [&i] { i++; }));
    PIN_BYTES(112, api.action("a_two", [&i, &brightness] { i += brightness; }));
}

TEST(tree_ram_list_array_file) {
    using namespace tesser;
    Api api;
    std::vector<std::string> items = {"one", "two"};
    std::vector<int> numbers = {1, 2, 3};
    // One node whatever the length; elements are built per request.
    PIN_BYTES(88, api.list("items", items, [](Object& o, std::string& s) { o.value("name", s); }));
    PIN_BYTES(112, api.list("items2", items, [](Object& o, std::string& s) { o.value("name", s); }).label("Items").doc("A list"));
    PIN_BYTES(56, api.array("numbers", numbers));
    PIN_BYTES(88, api.array("numbers2", numbers).range(0, 9).label("Numbers"));
    PIN_BYTES(112, api.file("blob"));
    // libc++ (macOS's clang) allocates 8 bytes more than libstdc++ for this
    // row (measured: 200 against 192); every other row is the same on both.
#ifdef _LIBCPP_VERSION
    constexpr size_t kTextFile = 200;
#else
    constexpr size_t kTextFile = 192;
#endif
    PIN_BYTES(kTextFile, api.file("notes")
                       .text([] { return std::string("x"); },
                             [](std::string_view t, JsonWriter& w) {
                                 (void)t;
                                 w.null();
                                 return Check::ok();
                             })
                       .maxSize(1024)
                       .contentType("text/plain")
                       .accept(".txt"));
}

// How many blocks a declaration allocates, kept or not. A modifier that adds
// a metadata field grows the node's block (allocate, copy, free), so an
// annotated node churns one transient block per field after the first
// (docs/DESIGN.md section 7.1). This pins that churn, so a change to how
// the block grows says here what it saves; the bytes kept are the rows above.
#define PIN_ALLOCS(want, expr)                                                   \
    do {                                                                         \
        size_t before = tesser::testing::heapAllocations();                      \
        expr;                                                                    \
        CHECK_EQ(tesser::testing::heapAllocations() - before, size_t(want));     \
    } while (0)

TEST(tree_ram_meta_allocations) {
    using namespace tesser;
    Api api;
    int i = 0;
    int brightness = 128;
    // The node, then its metadata block: one block whatever it holds...
    PIN_ALLOCS(1, api.value("m_bare", i));
    PIN_ALLOCS(2, api.value("m_label", i).label("Label"));
    // ...allocated again for each field it gains (a hint is one, the first
    // with the kinds slot): four blocks made, three freed.
    ValueNode* typical = nullptr;
    PIN_ALLOCS(5, typical = &api.value("m_typical", i).doc("A description").label("Label").ui("widget", "slider").ui("advanced"));
    // Replacing a hint reuses the block; the validator and the watch hash
    // are separate fields, so each grows the block once.
    PIN_ALLOCS(0, typical->ui("widget", "knob"));
    PIN_ALLOCS(10, api.value("m_everything", brightness)
                      .doc("PWM duty")
                      .label("Brightness")
                      .unit("%")
                      .step(5)
                      .range(0, 255)
                      .ui("widget", "knob")
                      .ui("advanced")
                      .watch()
                      .validate([](int v) { return v >= 0 ? Check::ok() : Check::fail(Status::InvalidValue, "neg"); }));
    PIN_ALLOCS(5, api.object("m_object").label("O").ui("icon", "info").ui("group", "Device").ui("summary", "state"));
}

#endif  // !TESSER_HEAP_LIMIT_TSAN

}  // namespace tree_ram_cases

#endif  // 64-bit host
