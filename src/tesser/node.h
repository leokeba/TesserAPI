#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <array>
#include <atomic>
#include <functional>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <ArduinoJson.h>

#include "tesser/call.h"
#include "tesser/fn.h"
#include "tesser/json_writer.h"
#include "tesser/request.h"
#include "tesser/status.h"
#include "tesser/value_types.h"

namespace tesser {

class Api;
class DatagramEndpoint;
class Object;
class RemoteNode;

namespace detail {
class Mounter;
}
struct PeerAddress;

enum class NodeType : uint8_t { Object, Value, Action, Event, Custom, List, Remote, Array, File };

// A presentation hint (docs/DESIGN.md section 7.1): a key and a string,
// number or `true`, emitted in the schema under "ui" and never interpreted.
// False when there is none.
struct UiHint {
    enum class Kind : uint8_t { Flag, String, Number };
    const char* key = nullptr;
    union {
        const char* str = nullptr;
        float num;
    };
    Kind kind = Kind::Flag;
    explicit operator bool() const { return key != nullptr; }
};

// Optional per-node metadata, allocated only when a modifier needs it: one
// block holding just the fields the node has (a 4-byte header, then a slot
// of pointer size per field, the validator and watch hash inline, the range's
// two doubles, the hints), so a label costs 8 bytes on 32-bit targets. Read
// through the accessors; nodes edit it.
class alignas(sizeof(void*)) NodeMeta {
public:
    // Null (0 for the step) when not set.
    const char* doc() const { return pointer(kDoc); }
    const char* label() const { return pointer(kLabel); }
    const char* unit() const { return pointer(kUnit); }
    float step() const;
    bool hasRange() const { return from(kRange) != nullptr; }
    double min() const { return bound(0); }
    double max() const { return bound(1); }
    // Hints in declaration order; hint(key) is false when the node has none.
    size_t hintCount() const {
        const NodeMeta* m = from(kHints);
        return m ? m->count_ : 0;
    }
    UiHint hint(size_t i) const;
    UiHint hint(const char* key) const;

private:
    friend class Node;
    friend class ValueNode;
    friend class CustomNode;
    friend class Api;
    template <size_t N>
    friend struct ConstMeta;
    // Fields in the order they are laid out in the block.
    enum Field : uint8_t {
        kDoc = 1,
        kLabel = 2,
        kUnit = 4,
        kStep = 8,
        kValidator = 16,  // the validator Fn, in the block's own slots
        kRange = 32,
        kHints = 64,  // a slot of 2-bit kinds, then a key and a value per hint
        kHash = 128,  // watch(): the last sampled hash, one slot; 0: not sampled yet
    };
    using Validator = Fn<Check(JsonVariantConst)>;  // ValueNode::validate(), CustomNode::validate()
    // A pointer's worth of the block, written at compile time or at run time.
    union Slot {
        const char* s;
        const NodeMeta* base;
        float f;
        uint32_t u[sizeof(void*) / sizeof(uint32_t)];
        constexpr Slot() : s(nullptr) {}
        constexpr Slot(const char* v) : s(v) {}
        constexpr Slot(float v) : f(v) {}
        // Two words of one value (a range bound): on a 32-bit target the
        // second word goes in a slot of its own, so `b` is ignored there.
        constexpr Slot(uint32_t a, uint32_t b) : u{} {
            u[0] = a;
            if (sizeof(u) > sizeof(uint32_t)) u[sizeof(u) / sizeof(uint32_t) - 1] = b;
        }
    };
    static_assert(sizeof(Slot) == sizeof(void*), "a slot is a pointer");
    enum BlockFlags : uint8_t {
        kConst = 1,    // a const table's, never written or freed
        kLayered = 2,  // on the heap, over a const block: the first slot points to it
    };
    static constexpr size_t kMaxHints = 16;

    NodeMeta() = default;
    constexpr NodeMeta(uint8_t present, uint8_t count, uint8_t flags) : present_(present), count_(count), flags_(flags) {}
    // The const block below this one, if any.
    const NodeMeta* base() const { return flags_ & kLayered ? reinterpret_cast<const Slot*>(this + 1)->base : nullptr; }
    // The block that holds `f`: this one, else the const one below; null if neither.
    const NodeMeta* from(Field f) const {
        if (present_ & f) return this;
        const NodeMeta* b = base();
        return b && (b->present_ & f) ? b : nullptr;
    }
    static size_t slotsOf(Field f, size_t hints);
    size_t offset(Field f) const;  // in slots, after the header
    size_t slots() const;
    Slot* slot(Field f) const { return reinterpret_cast<Slot*>(const_cast<NodeMeta*>(this) + 1) + offset(f); }
    const char* pointer(Field f) const {
        const NodeMeta* m = from(f);
        return m ? m->slot(f)->s : nullptr;
    }
    double bound(size_t i) const;
    Validator* validator() const { return present_ & kValidator ? reinterpret_cast<Validator*>(slot(kValidator)) : nullptr; }
    uint32_t* watchHash() const { return present_ & kHash ? reinterpret_cast<uint32_t*>(slot(kHash)) : nullptr; }
    // A copy of `old` (which may be null) with room for `f` (for kHints,
    // one more hint, counted); `old` is freed.
    static NodeMeta* grow(NodeMeta* old, Field f);
    // `old` (a heap block, not layered) over the const block `base`.
    void write(size_t hint, const char* key, UiHint::Kind kind, const char* str, float num);
    static NodeMeta* layer(NodeMeta* old, const NodeMeta* base);
    static void destroy(NodeMeta* m);

    uint8_t present_ = 0;  // Field bits
    uint8_t count_ = 0;    // hints
    uint8_t flags_ = 0;    // BlockFlags
};

// Metadata known at compile time, for annotate(): the same modifiers a node
// has. Range bounds as in ValueNode::range().
class Meta {
public:
    constexpr Meta() = default;
    constexpr Meta doc(const char* t) const { Meta m = *this; m.doc_ = t; return m; }
    constexpr Meta label(const char* t) const { Meta m = *this; m.label_ = t; return m; }
    constexpr Meta unit(const char* t) const { Meta m = *this; m.unit_ = t; return m; }
    constexpr Meta step(double v) const { Meta m = *this; m.step_ = static_cast<float>(v); m.hasStep_ = true; return m; }
    constexpr Meta range(double lo, double hi) const { Meta m = *this; m.min_ = lo; m.max_ = hi; m.hasRange_ = true; return m; }
    constexpr Meta ui(const char* key) const { return hint(Hint{key, nullptr, 0, UiHint::Kind::Flag}); }
    constexpr Meta ui(const char* key, const char* v) const { return hint(Hint{key, v, 0, UiHint::Kind::String}); }
    template <class T, std::enable_if_t<std::is_arithmetic<T>::value && !std::is_same<T, bool>::value, int> = 0>
    constexpr Meta ui(const char* key, T v) const { return hint(Hint{key, nullptr, static_cast<float>(v), UiHint::Kind::Number}); }

private:
    template <size_t N>
    friend struct ConstMeta;
    template <class F>
    friend const NodeMeta* constMeta(F f);
    struct Hint {
        const char* key = nullptr;
        const char* str = nullptr;
        float num = 0;
        UiHint::Kind kind = UiHint::Kind::Flag;
    };
    static constexpr bool same(const char* a, const char* b) {
        while (*a && *a == *b) { a++; b++; }
        return *a == *b;
    }
    constexpr Meta hint(Hint h) const {
        Meta m = *this;
        size_t i = 0;
        while (i < m.count_ && !same(m.hints_[i].key, h.key)) i++;
        m.hints_[i] = h;  // a 17th hint doesn't compile
        if (i == m.count_) m.count_++;
        return m;
    }
    // The slots the const block needs: a field the modifiers drop is not
    // stored, as Node::setDoc() and Node::setLabel() drop it at run time.
    constexpr size_t slots() const {
        size_t n = hasRange_ ? sizeof(double) * 2 / sizeof(void*) : 0;
#if !defined(TESSER_NO_DESCRIPTIONS)
        if (doc_) n++;
#endif
#if !defined(TESSER_NO_UI)
        n += (label_ ? 1 : 0) + (unit_ ? 1 : 0) + (hasStep_ ? 1 : 0) + (count_ ? 1 + 2 * count_ : 0);
#endif
        return n;
    }

    const char* doc_ = nullptr;
    const char* label_ = nullptr;
    const char* unit_ = nullptr;
    float step_ = 0;
    double min_ = 0, max_ = 0;
    Hint hints_[16] = {};
    uint8_t count_ = 0;
    bool hasStep_ = false, hasRange_ = false;
};

// A const metadata block, laid out as NodeMeta reads it.
template <size_t N>
struct ConstMeta {
    NodeMeta head;
    NodeMeta::Slot slots[N ? N : 1];

    constexpr explicit ConstMeta(const Meta& m) : head(0, 0, NodeMeta::kConst), slots{} {
        size_t at = 0;
        uint8_t present = 0;
#if !defined(TESSER_NO_DESCRIPTIONS)
        if (m.doc_) { slots[at++] = NodeMeta::Slot(m.doc_); present |= NodeMeta::kDoc; }
#endif
#if !defined(TESSER_NO_UI)
        if (m.label_) { slots[at++] = NodeMeta::Slot(m.label_); present |= NodeMeta::kLabel; }
        if (m.unit_) { slots[at++] = NodeMeta::Slot(m.unit_); present |= NodeMeta::kUnit; }
        if (m.hasStep_) { slots[at++] = NodeMeta::Slot(m.step_); present |= NodeMeta::kStep; }
#endif
        if (m.hasRange_) {
            put(at, m.min_);
            put(at, m.max_);
            present |= NodeMeta::kRange;
        }
#if !defined(TESSER_NO_UI)
        if (m.count_) {
            uint32_t kinds = 0;
            for (size_t i = 0; i < m.count_; i++) kinds |= static_cast<uint32_t>(m.hints_[i].kind) << (2 * i);
            slots[at++] = NodeMeta::Slot(kinds, 0);
            for (size_t i = 0; i < m.count_; i++) {
                const Meta::Hint& h = m.hints_[i];
                slots[at++] = NodeMeta::Slot(h.key);
                slots[at++] = h.kind == UiHint::Kind::Number ? NodeMeta::Slot(h.num) : NodeMeta::Slot(h.str);
            }
            present |= NodeMeta::kHints;
        }
        head = NodeMeta(present, m.count_, NodeMeta::kConst);
#else
        head = NodeMeta(present, 0, NodeMeta::kConst);
#endif
    }

private:
    struct Words { uint32_t w[2]; };
    constexpr void put(size_t& at, double v) {
        Words b = __builtin_bit_cast(Words, v);
        if (sizeof(void*) == 8) {
            slots[at++] = NodeMeta::Slot(b.w[0], b.w[1]);
        } else {
            slots[at++] = NodeMeta::Slot(b.w[0], 0);
            slots[at++] = NodeMeta::Slot(b.w[1], 0);
        }
    }
};

template <class F>
const NodeMeta* constMeta(F f) {
    static_assert(std::is_empty<F>::value, "annotate() takes a lambda without captures: what it returns is a constant");
    constexpr Meta m = f();
    static constexpr ConstMeta<m.slots()> block{m};
    return &block.head;
}

// annotate()'s argument without the lambda around it, which only makes the
// metadata a constant for the compiler: the modifiers, the first without its
// dot. Constants only: string literals, numbers, constexpr values.
//   v.annotate(TESSER_META(label("Speed").unit("%").ui("advanced")));
#define TESSER_META(...) [] { return ::tesser::Meta().__VA_ARGS__; }

// An enum's names, in order of their underlying values. A braced list is
// copied (at its exact size: the list itself is a temporary); a static array
// is kept, not copied, so an application's tables cost nothing on the heap.
// The names themselves must outlive the API either way.
class EnumNames {
public:
    EnumNames(std::initializer_list<const char*> names)
        : data_(copy(names.begin(), names.size())), size_(static_cast<uint16_t>(names.size())), owned_(true) {}
    template <size_t N>
    EnumNames(const char* const (&names)[N]) : data_(names), size_(static_cast<uint16_t>(N)) {}
    EnumNames(const std::vector<const char*>& names)
        : data_(copy(names.data(), names.size())), size_(static_cast<uint16_t>(names.size())), owned_(true) {}
    EnumNames(EnumNames&& o) noexcept : data_(o.data_), size_(o.size_), owned_(o.owned_) { o.owned_ = false; }
    EnumNames(const EnumNames&) = delete;
    EnumNames& operator=(const EnumNames&) = delete;
    ~EnumNames() {
        if (owned_) delete[] data_;
    }
    const char* const* begin() const { return data_; }
    const char* const* end() const { return data_ + size_; }
    size_t size() const { return size_; }
    const char* operator[](size_t i) const { return data_[i]; }

private:
    static const char* const* copy(const char* const* from, size_t n) {
        auto* to = new const char*[n ? n : 1];
        for (size_t i = 0; i < n; i++) to[i] = from[i];
        return to;
    }
    const char* const* data_;
    uint16_t size_;
    bool owned_ = false;
};

// Change tracking: a global 32-bit generation counter, stamped on nodes as
// they change; 0 means "never changed". A reader keeps the generation it
// last looked at (`since`) and reads the counter (`now`) before it looks at
// stamps.
uint32_t currentGeneration();

// True if a node stamped `stamp` changed after `since`, as of `now`: its
// stamp is in (since, now], so a change is never missed, whatever the
// counter did meanwhile. A stamp unchanged for a whole lap can fall into the
// window again, which costs one needless notification or save; readers keep
// `since` within kGenerationHorizon of the counter so the window stays
// narrow.
inline bool changedSince(uint32_t stamp, uint32_t since, uint32_t now) {
    return stamp != 0 && stamp - since - 1 < now - since;
}
constexpr uint32_t kGenerationHorizon = uint32_t(1) << 30;
namespace detail {
// Moves the counter (tests: wrap-around).
void setGeneration(uint32_t g);
}  // namespace detail

class Mutex;

namespace detail {
// Held by whoever walks a tree without its API's lock (Api::owner()), and
// by Object::remove() while it unlinks a node: a walk sees the node or not,
// and never a node being destroyed. Also guards the registry of APIs.
Mutex& treeWalkMutex();
}  // namespace detail

// Bumped whenever the shape of a tree changes: a node is added or removed, a modifier
// changes a node's schema. Temporary objects (list elements) and remote
// nodes' state (online, advertised hash) don't count. Lets transports re-advertise a changed schema
// (docs/DESIGN.md section 10.3) without rendering it to find out.
uint32_t schemaRevision();

// Number of declaration mistakes (duplicate or invalid names) since boot.
// Each one is also logged.
int declarationErrors();

class Node {
public:
    // A node without a name is temporary: part of a list element or
    // prototype, or an array element, built for one request.
    Node(const char* name, NodeType type)
        : name_(name), type_(type), readAccess_(Access::Public), writeAccess_(Access::Public) {
        if (!name) flags_ |= kTemporary;
    }
    virtual ~Node();
    Node(const Node&) = delete;
    Node& operator=(const Node&) = delete;

    const char* name() const { return name_; }
    NodeType type() const { return type_; }
    Node* next() const { return next_.load(std::memory_order_acquire); }
    const NodeMeta* meta() const { return meta_; }
    bool persisted() const { return flags_ & kPersist; }
    // False for a node left out of backups (backup(false)).
    bool backedUp() const { return !(flags_ & kNoBackup); }
    bool watched() const { return flags_ & kWatch; }
    // Levels this node itself requires (docs/DESIGN.md section 13); a node
    // also requires its ancestors'. They live in the node itself, in bits of
    // its own padding: declaring one costs no allocation.
    Access readAccess() const { return readAccess_; }
    Access writeAccess() const { return writeAccess_; }

    // Marks this node (for an object: every value below it) as changed, so
    // subscribers get it on the next Api::poll(). Writes through the API do
    // this automatically; call it when the application changes bound state.
    // Thread-safe and cheap.
    void changed();
    uint32_t generation() const { return generation_.load(std::memory_order_relaxed); }

protected:
    friend class Object;
    friend class Api;

    enum Flags : uint8_t {
        kReadOnly = 1,
        kPersist = 2,
        kDeferring = 4,
        kLinked = 8,
        kWatch = 16,
        kSecret = 32,
        kTemporary = 64,  // part of a temporary object (list element, prototype)
        kNoBackup = 128,
    };

    // Records a schema change (see schemaRevision()).
    void touch();
    void setFlag(uint8_t flag) {
        flags_ |= flag;
        touch();
    }

    // The metadata's slot for `f`, added if the node hasn't one yet.
    NodeMeta::Slot* metaSlot(NodeMeta::Field f);
    NodeMeta::Validator& editValidator();
    uint32_t& editWatchHash();
    void setDoc(const char* text);
    // Compiled out with TESSER_NO_UI.
    void setLabel(const char* text);
    void setUnit(const char* text);
    void setStep(double s);
    void setRange(double min, double max);
    void addHint(const char* key, UiHint::Kind kind, const char* str, float num);
    void setAccess(Access read, Access write);
    void setConstMeta(const NodeMeta* block);
    void appendHint(const UiHint& h);
    // Range check for values and numeric action arguments.
    Check checkRange(double v) const;

    const char* name_;
    // Siblings are only ever appended, published with a release store, so a
    // tree can be walked without its API's lock (Api::owner()).
    std::atomic<Node*> next_{nullptr};
    NodeMeta* meta_ = nullptr;
    NodeType type_;
    uint8_t flags_ = 0;
    // The access levels: two bits each, in the padding before generation_.
    Access readAccess_ : 2;
    Access writeAccess_ : 2;
    std::atomic<uint32_t> generation_{0};
};

// The modifiers every node type has, returning the node's own type so they
// chain with its specific ones. Description, label, unit, step and hints are
// schema metadata only (docs/DESIGN.md section 7.1).
template <class Self>
class Annotated : public Node {
public:
    using Node::Node;
    using Node::readAccess;
    using Node::writeAccess;

    // The metadata below as a constant, in flash, with the same compile-outs
    // as the modifiers below (TESSER_NO_DESCRIPTIONS, TESSER_NO_UI):
    // annotate([] { return Meta().label("Speed").unit("%"); }).
    template <class F>
    Self& annotate(F f) {
        setConstMeta(constMeta(f));
        return self();
    }
    // Schema description. Compiled out with TESSER_NO_DESCRIPTIONS.
    Self& doc(const char* text) {
        setDoc(text);
        return self();
    }
    // Human-readable name, for user interfaces. The rest of this group is
    // compiled out with TESSER_NO_UI.
    Self& label(const char* text) {
        setLabel(text);
        return self();
    }
    // Unit of a value or of an action's argument: "%", "°C", "ms".
    Self& unit(const char* text) {
        setUnit(text);
        return self();
    }
    // Input granularity. A hint: writes are not rounded or checked against it.
    Self& step(double s) {
        setStep(s);
        return self();
    }
    // Presentation hints for renderers: ui("advanced") is a flag,
    // ui("widget", "knob") a string, ui("precision", 1) a number.
    Self& ui(const char* key) {
        addHint(key, UiHint::Kind::Flag, nullptr, 0);
        return self();
    }
    Self& ui(const char* key, const char* value) {
        addHint(key, UiHint::Kind::String, value, 0);
        return self();
    }
    template <class T, std::enable_if_t<std::is_arithmetic<T>::value && !std::is_same<T, bool>::value, int> = 0>
    Self& ui(const char* key, T value) {
        addHint(key, UiHint::Kind::Number, nullptr, static_cast<float>(value));
        return self();
    }
    // The level a client needs to read this node and its subtree. Writing
    // needs at least as much.
    Self& readAccess(Access a) {
        setAccess(a, writeAccess() > a ? writeAccess() : a);
        return self();
    }
    // The level a client needs to write this node and its subtree, or to
    // call actions in it.
    Self& writeAccess(Access a) {
        setAccess(readAccess(), a > readAccess() ? a : readAccess());
        return self();
    }
    // backup(false): this node and its subtree stay out of backups
    // (Api::persistedState()), and a restore leaves them as they are; they
    // are persisted to storage as usual. For a signing key or a fleet
    // password that a backup would clone onto another device.
    Self& backup(bool included) {
        if (included)
            flags_ = static_cast<uint8_t>(flags_ & ~kNoBackup);
        else
            flags_ |= kNoBackup;
        return self();
    }

private:
    Self& self() { return static_cast<Self&>(*this); }
};

// A typed scalar. Concrete classes bind it to a variable or to functions.
class ValueNode : public Annotated<ValueNode> {
public:
    explicit ValueNode(const char* name) : Annotated(name, NodeType::Value) {}

    // Numeric bounds, checked on write and reported in the schema.
    ValueNode& range(double min, double max);
    ValueNode& readOnly();
    ValueNode& persist();
    // Samples the value periodically (Config::watchIntervalMs, while anyone
    // is subscribed) and marks it changed when it differs. For bound state
    // the application doesn't report with changed().
    ValueNode& watch();
    // A password or key: writable and persisted like any value, but read as
    // null by clients (docs/DESIGN.md section 4.1).
    ValueNode& secret();
    // A check of the application's own, run with the type and range checks
    // before anything is applied: a refused value leaves the whole write
    // unapplied, in patches, list replacements and object arguments, and
    // load() and restore() skip it. `f` takes the value as the node's type
    // (int, std::string, ...) or as a JsonVariantConst, and returns a Check,
    // a bool or a Status. On a list element it may capture the element: it
    // runs while the element exists.
    template <class F>
    ValueNode& validate(F&& f);

    bool writable() const { return canWrite() && !(flags_ & kReadOnly); }
    bool isSecret() const { return flags_ & kSecret; }

    virtual ValueKind kind() const = 0;
    virtual size_t maxLength() const { return 0; }
    // Allowed string values (enums), or null.
    virtual const EnumNames* options() const { return nullptr; }
    virtual void write(JsonWriter& w) const = 0;
    // Type and range check; a read-only node refuses any value.
    virtual Check check(JsonVariantConst v) const = 0;
    // Applies a value that passed check().
    virtual Check apply(JsonVariantConst v) = 0;

protected:
    virtual bool canWrite() const = 0;
    // The validator, for check() once the type and range passed.
    Check validated(JsonVariantConst v) const {
        NodeMeta::Validator* validator = meta_ ? meta_->validator() : nullptr;
        if (validator && *validator) return (*validator)(v);
        return Check::ok();
    }

private:
    // `argKind`: the kind the validator reads the value as (null: JSON).
    void setValidator(Fn<Check(JsonVariantConst)> v, const ValueKind* argKind);
};

namespace detail {

template <class T>
using Bare = std::remove_cv_t<std::remove_reference_t<T>>;

template <class T>
constexpr void assertSupported() {
    static_assert(ValueTraits<T>::supported,
                  "unsupported value type: use bool, integers, float, double, std::string, char[N], "
                  "const char* or String");
}

}  // namespace detail

// Bound to a variable. T may be const, which makes the value read-only.
template <class T>
class RefValue : public ValueNode {
    using U = std::remove_const_t<T>;
    using Traits = ValueTraits<U>;

public:
    RefValue(const char* name, T& ref) : ValueNode(name), ref_(ref) { detail::assertSupported<U>(); }
    ValueKind kind() const override { return Traits::kind; }
    size_t maxLength() const override { return Traits::maxLength; }
    void write(JsonWriter& w) const override { Traits::write(w, ref_); }
    Check check(JsonVariantConst v) const override {
        if constexpr (std::is_const<T>::value) {
            (void)v;
            return Check::fail(Status::ReadOnly, "read-only");
        } else {
            Check c = Traits::check(v);
            if (!c.isOk()) return c;
            if constexpr (isNumericKind<U>()) {
                U tmp{};
                Traits::read(v, tmp);
                c = checkRange(Traits::toDouble(tmp));
                if (!c.isOk()) return c;
            }
            return validated(v);
        }
    }
    Check apply(JsonVariantConst v) override {
        if constexpr (std::is_const<T>::value) {
            (void)v;
            return Check::fail(Status::ReadOnly, "read-only");
        } else {
            Traits::read(v, ref_);
            return Check::ok();
        }
    }

protected:
    bool canWrite() const override { return !std::is_const<T>::value; }

private:
    T& ref_;
};

// Constant string (string literal).
class ConstStringValue : public ValueNode {
public:
    ConstStringValue(const char* name, const char* value) : ValueNode(name), value_(value) {}
    ValueKind kind() const override { return ValueKind::String; }
    void write(JsonWriter& w) const override { ValueTraits<const char*>::write(w, value_); }
    Check check(JsonVariantConst) const override { return Check::fail(Status::ReadOnly, "read-only"); }
    Check apply(JsonVariantConst) override { return Check::fail(Status::ReadOnly, "read-only"); }

protected:
    bool canWrite() const override { return false; }

private:
    const char* value_;
};

// A C++ enum exposed as strings: names[i] is the name of the enumerator
// whose underlying value is i. Subclasses bind it to a variable or to
// functions.
class EnumNode : public ValueNode {
public:
    EnumNode(const char* name, EnumNames names) : ValueNode(name), names_(std::move(names)) {}
    ValueKind kind() const override { return ValueKind::String; }
    const EnumNames* options() const override { return &names_; }
    void write(JsonWriter& w) const override;
    Check check(JsonVariantConst v) const override;
    Check apply(JsonVariantConst v) override;

protected:
    // The current enumerator's underlying value.
    virtual int64_t current() const = 0;
    // Stores enumerator `i`, a valid index into the names.
    virtual Check store(size_t i) = 0;

private:
    size_t index(const char* s) const;
    EnumNames names_;
};

template <class E>
class EnumValue : public EnumNode {
public:
    EnumValue(const char* name, E& ref, EnumNames names) : EnumNode(name, std::move(names)), ref_(ref) {}

protected:
    bool canWrite() const override { return true; }
    int64_t current() const override { return static_cast<int64_t>(ref_); }
    Check store(size_t i) override {
        ref_ = static_cast<E>(i);
        return Check::ok();
    }

private:
    E& ref_;
};

// Getter, and optionally a setter (read-only without).
template <class E>
class FnEnumValue : public EnumNode {
public:
    using Getter = Fn<E()>;
    using Setter = Fn<Check(E)>;

    FnEnumValue(const char* name, Getter get, Setter set, EnumNames names)
        : EnumNode(name, std::move(names)), get_(std::move(get)), set_(std::move(set)) {}

protected:
    bool canWrite() const override { return static_cast<bool>(set_); }
    int64_t current() const override { return static_cast<int64_t>(get_()); }
    Check store(size_t i) override {
        return set_ ? set_(static_cast<E>(i)) : Check::fail(Status::ReadOnly, "read-only");
    }

private:
    Getter get_;
    Setter set_;
};

// Getter, and optionally a setter. R is the getter's type, P the setter's
// parameter type (void for read-only).
template <class R, class P>
class FnValue : public ValueNode {
public:
    using Getter = Fn<R()>;
    using Setter = Fn<Check(const P&)>;

    FnValue(const char* name, Getter get, Setter set) : ValueNode(name), get_(std::move(get)), set_(std::move(set)) {
        detail::assertSupported<R>();
        detail::assertSupported<P>();
    }
    ValueKind kind() const override { return ValueTraits<P>::kind; }
    size_t maxLength() const override { return ValueTraits<P>::maxLength; }
    void write(JsonWriter& w) const override { ValueTraits<R>::write(w, get_()); }
    Check check(JsonVariantConst v) const override {
        Check c = ValueTraits<P>::check(v);
        if (!c.isOk()) return c;
        if constexpr (isNumericKind<P>()) {
            P tmp{};
            ValueTraits<P>::read(v, tmp);
            c = checkRange(ValueTraits<P>::toDouble(tmp));
            if (!c.isOk()) return c;
        }
        return validated(v);
    }
    Check apply(JsonVariantConst v) override {
        P tmp{};
        ValueTraits<P>::read(v, tmp);
        return set_(tmp);
    }

protected:
    bool canWrite() const override { return true; }

private:
    Getter get_;
    Setter set_;
};

template <class R>
class FnValue<R, void> : public ValueNode {
public:
    using Getter = Fn<R()>;

    FnValue(const char* name, Getter get) : ValueNode(name), get_(std::move(get)) { detail::assertSupported<R>(); }
    ValueKind kind() const override { return ValueTraits<R>::kind; }
    size_t maxLength() const override { return ValueTraits<R>::maxLength; }
    void write(JsonWriter& w) const override { ValueTraits<R>::write(w, get_()); }
    Check check(JsonVariantConst) const override { return Check::fail(Status::ReadOnly, "read-only"); }
    Check apply(JsonVariantConst) override { return Check::fail(Status::ReadOnly, "read-only"); }

protected:
    bool canWrite() const override { return false; }

private:
    Getter get_;
};

// Something that happens: emit() pushes it to subscribers right away, never
// coalesced. Events have no value; they appear only in the schema.
class EventNode : public Annotated<EventNode> {
public:
    explicit EventNode(const char* name) : Annotated(name, NodeType::Event) {}

    void emit();  // null payload
    void emit(JsonVariantConst payload);
    template <class T>
    void emit(const T& payload) {
        emitWith([&payload](JsonWriter& w) { ValueTraits<std::remove_cv_t<T>>::write(w, payload); });
    }
    // Arbitrary JSON payload. Thread-safe; takes the API lock.
    void emitWith(const std::function<void(JsonWriter&)>& write);

private:
    // Found on the first emit(): path_ (exactly its size, not a 24-byte
    // std::string) is written once, before api_ is published, and only read
    // after.
    std::atomic<Api*> api_{nullptr};
    std::unique_ptr<char[]> path_;
};

class ActionNode : public Annotated<ActionNode> {
public:
    // Converts the argument and runs the action; the result goes through
    // call.reply() / call.fail() / call.defer(). `params` is the object
    // argument, filled from `arg`, for actions that take one (else null).
    using Invoker = Fn<void(JsonVariantConst arg, Object* params, Call& call)>;
    using ArgCheck = Check (*)(JsonVariantConst);
    // A temporary object describing a default object argument.
    using ParamsFactory = std::unique_ptr<Object> (*)();

    ActionNode(const char* name, Invoker invoker, ArgCheck argCheck, const char* argKindName,
               const char* returnKindName, bool defers, ParamsFactory makeParams = nullptr)
        : Annotated(name, NodeType::Action),
          invoke_(std::move(invoker)),
          check_(argCheck),
          params_(makeParams),
          argKind_(argKindName),
          returnKind_(returnKindName) {
        if (defers) flags_ |= kDeferring;
    }

    // Bounds for a numeric argument, checked before the action runs and
    // reported in the schema.
    ActionNode& range(double min, double max) {
        setRange(min, max);
        return *this;
    }

    Check check(JsonVariantConst arg) const {
        Check c = check_ ? check_(arg) : Check::ok();
        if (c.isOk() && arg.is<double>()) c = checkRange(arg.as<double>());
        return c;
    }
    void invoke(JsonVariantConst arg, Object* params, Call& call) { invoke_(arg, params, call); }
    bool deferring() const { return flags_ & kDeferring; }
    const char* argKind() const { return argKind_; }        // null: no argument; "object": see params()
    const char* returnKind() const { return returnKind_; }  // null: no result
    // For an object argument: a temporary object describing its default,
    // which the request handler validates and fills like a patch. Else null.
    std::unique_ptr<Object> params() const;
    bool takesObject() const { return params_ != nullptr; }

private:
    Invoker invoke_;
    ArgCheck check_;
    ParamsFactory params_;
    const char* argKind_;
    const char* returnKind_;
};

// Escape hatch: user code writes the JSON and applies incoming values.
class CustomNode : public Annotated<CustomNode> {
public:
    using Writer = Fn<void(JsonWriter&)>;
    using Applier = Fn<Status(JsonVariantConst)>;
    using Validator = Fn<Check(JsonVariantConst)>;

    CustomNode(const char* name, Writer writer, Applier applier)
        : Annotated(name, NodeType::Custom), writer_(std::move(writer)), applier_(std::move(applier)) {}

    // Kept with the node's metadata: most custom nodes have none.
    CustomNode& validate(Validator v) {
        editValidator() = std::move(v);
        return *this;
    }
    CustomNode& persist() {
        setFlag(kPersist);
        return *this;
    }
    CustomNode& readOnly() {
        setFlag(kReadOnly);
        return *this;
    }

    bool writable() const { return applier_ && !(flags_ & kReadOnly); }
    void write(JsonWriter& w) const {
        if (writer_) {
            writer_(w);
        } else {
            w.null();
        }
    }
    Check check(JsonVariantConst v) const {
        NodeMeta::Validator* validator = meta_ ? meta_->validator() : nullptr;
        if (validator && *validator) return (*validator)(v);
        return Check::ok();
    }
    Status apply(JsonVariantConst v) { return applier_ ? applier_(v) : Status::ReadOnly; }

private:
    Writer writer_;
    Applier applier_;
};

// A std::vector of described objects (docs/DESIGN.md section 4.4). Elements
// are described on demand into temporary objects, so a list costs one node
// however long it is.
class ListNode : public Annotated<ListNode> {
public:
    explicit ListNode(const char* name) : Annotated(name, NodeType::List) {}

    virtual size_t size() const = 0;
    // A temporary object describing element `i` (< size()).
    virtual std::unique_ptr<Object> element(size_t i) const = 0;
    // A temporary object describing a default element (schema, validation).
    virtual std::unique_ptr<Object> prototype() const = 0;
    virtual void resize(size_t n) = 0;
    // Rebuilds the list: element i becomes the old element from[i], or a
    // default one where from[i] < 0.
    virtual void reorder(const std::vector<int>& from) = 0;

    // Makes this a keyed list: elements are named by their `field`, a string
    // value of the element, and addressed as /list/<key> instead of by
    // index. Replacing the list matches elements by key (docs/DESIGN.md
    // section 4.4).
    ListNode& key(const char* field);
    const char* keyField() const { return key_; }
    // Keys of the elements, in order (keyed lists).
    void keys(std::vector<std::string>& out) const;
    // The index of the element whose key is `key`, other than `skip`; size()
    // if none. Stops at the first.
    size_t find(std::string_view key, size_t skip = SIZE_MAX) const;
    // A valid key: a non-empty string without '/'.
    static Check checkKey(JsonVariantConst v);

    // Longest list a write may create (default 32).
    ListNode& maxSize(size_t n) {
        maxSize_ = n;
        touch();
        return *this;
    }
    size_t maxSize() const { return maxSize_; }
    ListNode& persist() {
        setFlag(kPersist);
        return *this;
    }
    // Clients can't change the list: its size, its elements or their values
    // are refused (read_only), and the schema says so. Actions in its
    // elements still run. For state the application fills (scan results,
    // peers nearby).
    ListNode& readOnly() {
        setFlag(kReadOnly);
        return *this;
    }
    bool writable() const { return !(flags_ & kReadOnly); }

protected:
    // Marks what an element of a read-only list holds read-only, all the way
    // down.
    static void markReadOnly(Object& element);

private:
    size_t maxSize_ = 32;
    const char* key_ = nullptr;
};

// What a file node's handlers get when a transfer starts (docs/DESIGN.md
// section 4.6).
struct FileRequest {
    explicit FileRequest(const Client& c) : client(c) {}
    const Client& client;
    uint64_t size = 0;  // upload: the bytes announced (Content-Length)
    // The name the client gave (HTTP: ?filename=), empty if none; unchecked.
    // A download may change it: it is the name suggested to save the file
    // under, the node's if left empty.
    std::string filename;
    Status status = Status::Ok;
    const char* message = nullptr;
    // Refuses the transfer (the handler then returns null).
    void refuse(Status s, const char* why = nullptr) {
        status = s;
        message = why;
    }
};

// Receives an upload. Destroyed without finish() when the upload is cut
// short (the client went away, a write failed): roll back there.
class FileSink {
public:
    virtual ~FileSink() = default;
    // The next bytes, in order. A failure ends the upload.
    virtual Check write(const uint8_t* data, size_t len) = 0;
    // Every byte arrived. Writes the reply body (one JSON value, or nothing
    // for null) or fails.
    virtual Check finish(JsonWriter& reply) {
        (void)reply;
        return Check::ok();
    }
};

// Produces a download.
class FileSource {
public:
    virtual ~FileSource() = default;
    // Total bytes, or -1 if unknown (the transfer is then chunked).
    virtual int64_t size() const { return -1; }
    // Up to `cap` bytes into `buf`: the count, 0 at the end, -1 on error.
    virtual int read(uint8_t* buf, size_t cap) = 0;
};

// Binary content streamed to and from the device: firmware images, backups,
// core dumps (docs/DESIGN.md section 4.6). Transferred by HTTP, and in
// chunks by the message transports (FileSession); the handlers' transfers
// run outside the API lock. In a list element, the node is temporary: its
// handlers run while the element exists, but the sinks and sources they
// return (and a text() setter) outlive it, so they must not reference the
// element.
class FileNode : public Annotated<FileNode> {
public:
    using Upload = Fn<std::unique_ptr<FileSink>(FileRequest& request)>;
    using Download = Fn<std::unique_ptr<FileSource>(FileRequest& request)>;
    using TextGetter = Fn<std::string()>;
    using TextSetter = Fn<Check(std::string_view text, JsonWriter& reply)>;

    explicit FileNode(const char* name) : Annotated(name, NodeType::File) {}

    // Accepts uploads: `open` returns the sink of each, or null after
    // request.refuse(). It runs under the API lock; the sink doesn't.
    FileNode& upload(Upload open) {
        upload_ = std::move(open);
        touch();
        return *this;
    }
    // Serves downloads, likewise.
    FileNode& download(Download open) {
        download_ = std::move(open);
        touch();
        return *this;
    }
    // Small text files kept in memory: a download is `get()`, an upload is
    // collected (up to maxSize(), default 16 KB) and handed to `set`, which
    // may write the reply body. Either may be empty.
    FileNode& text(TextGetter get, TextSetter set);
    // Largest upload, in bytes (0: no limit).
    FileNode& maxSize(uint64_t bytes) {
        maxSize_ = bytes;
        touch();
        return *this;
    }
    // MIME type of downloads (default application/octet-stream).
    FileNode& contentType(const char* type) {
        contentType_ = type;
        touch();
        return *this;
    }
    // File types an upload form should offer, as in HTML's accept: ".bin".
    FileNode& accept(const char* types) {
        accept_ = types;
        touch();
        return *this;
    }

    bool writable() const { return static_cast<bool>(upload_); }
    bool readable() const { return static_cast<bool>(download_); }
    uint64_t maxSize() const { return maxSize_; }
    const char* contentType() const { return contentType_; }
    const char* acceptTypes() const { return accept_; }

    // Used by FileTransfer.
    std::unique_ptr<FileSink> openUpload(FileRequest& r) { return upload_ ? upload_(r) : nullptr; }
    std::unique_ptr<FileSource> openDownload(FileRequest& r) { return download_ ? download_(r) : nullptr; }

private:
    Upload upload_;
    Download download_;
    uint64_t maxSize_ = 0;
    const char* contentType_ = "application/octet-stream";
    const char* accept_ = nullptr;
};

// An array of scalars bound to a std::vector (resizable, up to maxSize()),
// a C array or a std::array (fixed size) (docs/DESIGN.md section 4.5). It is
// one value: written whole, or element by element as /name/<index>.
class ArrayNode : public Annotated<ArrayNode> {
public:
    explicit ArrayNode(const char* name) : Annotated(name, NodeType::Array) {}

    // Bounds for every element, checked on write and reported in the schema.
    ArrayNode& range(double min, double max) {
        setRange(min, max);
        return *this;
    }
    ArrayNode& readOnly() {
        setFlag(kReadOnly);
        return *this;
    }
    ArrayNode& persist() {
        setFlag(kPersist);
        return *this;
    }
    // Longest array a write may create (resizable arrays; default 64).
    ArrayNode& maxSize(size_t n) {
        maxSize_ = n;
        touch();
        return *this;
    }

    virtual size_t size() const = 0;
    virtual bool fixedSize() const = 0;
    virtual ValueKind itemKind() const = 0;
    size_t maxSize() const { return fixedSize() ? size() : maxSize_; }
    bool writable() const { return canWrite() && !(flags_ & kReadOnly); }
    // Element `i` (< size()) as a temporary value node, with the array's
    // range and writability.
    virtual std::unique_ptr<ValueNode> element(size_t i) = 0;

    void write(JsonWriter& w) const;
    // An array of valid elements, of the right length. Doesn't consider
    // writability.
    Check check(JsonVariantConst v) const;
    // An array of the right length (elements unchecked).
    Check checkLength(JsonVariantConst v) const;
    // One element: its type and the range.
    Check checkElement(JsonVariantConst v) const {
        Check c = checkItem(v);
        return c.isOk() && v.is<double>() ? checkRange(v.as<double>()) : c;
    }
    // Replaces the contents with an array that passed check().
    void apply(JsonVariantConst v);

protected:
    virtual void writeItem(JsonWriter& w, size_t i) const = 0;
    virtual Check checkItem(JsonVariantConst v) const = 0;
    virtual void applyItem(size_t i, JsonVariantConst v) = 0;
    virtual void resize(size_t n) = 0;
    virtual bool canWrite() const = 0;

private:
    size_t maxSize_ = 64;
};

namespace detail {

// How an array binding reaches its elements.
template <class C>
struct ArrayAccess;
template <class T>
struct ArrayAccess<std::vector<T>> {
    using Item = T;
    static constexpr bool fixed = false;
    static size_t size(const std::vector<T>& c) { return c.size(); }
    static void resize(std::vector<T>& c, size_t n) { c.resize(n); }
};
template <class T, size_t N>
struct ArrayAccess<T[N]> {
    using Item = T;
    static constexpr bool fixed = true;
    static size_t size(const T (&)[N]) { return N; }
    static void resize(T (&)[N], size_t) {}
};
template <class T, size_t N>
struct ArrayAccess<std::array<T, N>> {
    using Item = T;
    static constexpr bool fixed = true;
    static size_t size(const std::array<T, N>&) { return N; }
    static void resize(std::array<T, N>&, size_t) {}
};

template <class C>
class BoundArray final : public ArrayNode {
    using Bare = std::remove_const_t<C>;
    using Access = ArrayAccess<Bare>;
    using T = typename Access::Item;

public:
    BoundArray(const char* name, C& items) : ArrayNode(name), items_(items) {
        static_assert(ValueTraits<T>::supported, "array elements must be a value type");
        static_assert(!std::is_same<Bare, std::vector<bool>>::value,
                      "std::vector<bool> has no element references: use std::vector<uint8_t>");
    }
    size_t size() const override { return Access::size(items_); }
    bool fixedSize() const override { return Access::fixed; }
    ValueKind itemKind() const override { return ValueTraits<T>::kind; }
    std::unique_ptr<ValueNode> element(size_t i) override {
        std::unique_ptr<ValueNode> e(new RefValue<std::conditional_t<std::is_const<C>::value, const T, T>>(nullptr, items_[i]));
        if (const NodeMeta* m = meta(); m && m->hasRange()) e->range(m->min(), m->max());
        if (!writable()) e->readOnly();
        return e;
    }

protected:
    void writeItem(JsonWriter& w, size_t i) const override { ValueTraits<T>::write(w, items_[i]); }
    Check checkItem(JsonVariantConst v) const override { return ValueTraits<T>::check(v); }
    void applyItem(size_t i, JsonVariantConst v) override {
        if constexpr (!std::is_const<C>::value) ValueTraits<T>::read(v, items_[i]);
    }
    void resize(size_t n) override {
        if constexpr (!std::is_const<C>::value) Access::resize(items_, n);
    }
    bool canWrite() const override { return !std::is_const<C>::value; }

private:
    C& items_;
};

}  // namespace detail

namespace detail {

// Signature of a callable: return type and (at most one) argument type.
template <class F>
struct Signature : Signature<decltype(&F::operator())> {};
template <class R, class... A>
struct Signature<R (*)(A...)> {
    using Return = R;
    static constexpr size_t arity = sizeof...(A);
    using Arg = std::tuple_element_t<0, std::tuple<A..., void>>;
    using Arg2 = std::tuple_element_t<1, std::tuple<A..., void, void>>;
};
template <class R, class... A>
struct Signature<R(A...)> : Signature<R (*)(A...)> {};
template <class C, class R, class... A>
struct Signature<R (C::*)(A...)> : Signature<R (*)(A...)> {};
template <class C, class R, class... A>
struct Signature<R (C::*)(A...) const> : Signature<R (*)(A...)> {};

template <class F, class = void>
struct IsCallable : std::false_type {};
template <class F>
struct IsCallable<F, std::void_t<decltype(&F::operator())>> : std::true_type {};
template <class R, class... A>
struct IsCallable<R (*)(A...), void> : std::true_type {};
template <class R, class... A>
struct IsCallable<R(A...), void> : std::true_type {};

template <class S>
Check toCheck(S&& setterResult) {
    using T = Bare<S>;
    if constexpr (std::is_same<T, bool>::value) {
        return setterResult ? Check::ok() : Check::fail(Status::InvalidValue, "rejected");
    } else if constexpr (std::is_same<T, Status>::value) {
        return setterResult == Status::Ok ? Check::ok() : Check::fail(setterResult, "rejected");
    } else if constexpr (std::is_same<T, Check>::value) {
        return setterResult;
    } else {
        static_assert(sizeof(T) == 0, "setter must return void, bool, tesser::Status or tesser::Check");
    }
}

// A setter taking P that returns void, bool, Status or Check, as one
// returning Check.
template <class P, class S>
Fn<Check(const P&)> checkingSetter(S setter) {
    if (isEmptyCallable(setter)) return nullptr;  // read-only, as without one
    return [setter = std::move(setter)](const P& v) mutable -> Check {
        using SR = decltype(setter(v));
        if constexpr (std::is_void<SR>::value) {
            setter(v);
            return Check::ok();
        } else {
            return toCheck(setter(v));
        }
    };
}

template <class T>
Check checkArg(JsonVariantConst v) {
    return ValueTraits<T>::check(v);
}

inline Check checkNoArg(JsonVariantConst) { return Check::ok(); }

// An object argument: its fields are checked by the request handler.
inline Check checkObjectArg(JsonVariantConst v) {
    return v.isNull() || v.is<JsonObjectConst>() ? Check::ok() : Check::fail(Status::InvalidValue, "expected object");
}
using ArgCheck_t = Check (*)(JsonVariantConst);

// Converts an action's return value into the call's reply.
template <class F, class... A>
void runAndReply(F& f, Call& call, A&&... args) {
    using R = decltype(f(std::forward<A>(args)...));
    if constexpr (std::is_void<R>::value) {
        f(std::forward<A>(args)...);
    } else if constexpr (std::is_same<Bare<R>, Status>::value) {
        Status s = f(std::forward<A>(args)...);
        if (s != Status::Ok) call.fail(s);
    } else if constexpr (std::is_same<Bare<R>, Check>::value) {
        Check c = f(std::forward<A>(args)...);  // a refusal with a message
        if (!c.isOk()) call.fail(c.status, c.message);
    } else {
        assertSupported<Bare<R>>();
        call.reply(f(std::forward<A>(args)...));
    }
}

template <class R>
const char* returnKindName() {
    if constexpr (std::is_void<R>::value || std::is_same<Bare<R>, Status>::value || std::is_same<Bare<R>, Check>::value) {
        return nullptr;
    } else {
        return kindName(ValueTraits<Bare<R>>::kind);
    }
}

template <class T, class = void>
struct HasDescribeMember : std::false_type {};
template <class T>
struct HasDescribeMember<T, std::void_t<decltype(std::declval<T&>().describe(std::declval<Object&>()))>>
    : std::true_type {};
// describe(Object&, T&), found by argument-dependent lookup.
template <class T, class = void>
struct HasDescribeFree : std::false_type {};
template <class T>
struct HasDescribeFree<T, std::void_t<decltype(describe(std::declval<Object&>(), std::declval<T&>()))>>
    : std::true_type {};
// A type that describes itself: usable as an object argument.
template <class T>
constexpr bool describable() {
    return HasDescribeMember<T>::value || HasDescribeFree<T>::value;
}

template <class T>
void describeInto(Object& o, T& thing);
// A temporary object owning a default T it describes (defined below Object).
template <class T>
std::unique_ptr<Object> makeParams();
template <class T>
T& paramsValue(Object& params);

// The argument of a typed action, converted: a scalar from the JSON, an
// object argument from its filled params.
template <class B>
struct ArgReader {
    static B read(JsonVariantConst arg, Object* params) {
        if constexpr (describable<B>() && !ValueTraits<B>::supported) {
            (void)arg;
            return params ? paramsValue<B>(*params) : B{};
        } else {
            (void)params;
            B value{};
            ValueTraits<B>::read(arg, value);
            return value;
        }
    }
    static constexpr ArgCheck_t check() {
        if constexpr (describable<B>() && !ValueTraits<B>::supported) {
            return &checkObjectArg;
        } else {
            return &checkArg<B>;
        }
    }
    static const char* kind() {
        if constexpr (describable<B>() && !ValueTraits<B>::supported) {
            return "object";
        } else {
            return kindName(ValueTraits<B>::kind);
        }
    }
    static ActionNode::ParamsFactory factory() {
        if constexpr (describable<B>() && !ValueTraits<B>::supported) {
            return &makeParams<B>;
        } else {
            return nullptr;
        }
    }
};

}  // namespace detail

template <class F>
ValueNode& ValueNode::validate(F&& f) {
    using Sig = detail::Signature<std::decay_t<F>>;
    static_assert(Sig::arity == 1, "a validator takes the value");
    using A = detail::Bare<typename Sig::Arg>;
    if constexpr (std::is_same<A, JsonVariantConst>::value) {
        setValidator([f = std::forward<F>(f)](JsonVariantConst v) { return detail::toCheck(f(v)); }, nullptr);
    } else {
        detail::assertSupported<A>();
        ValueKind k = ValueTraits<A>::kind;
        setValidator(
            [f = std::forward<F>(f)](JsonVariantConst v) {
                A tmp{};
                ValueTraits<A>::read(v, tmp);
                return detail::toCheck(f(tmp));
            },
            &k);
    }
    return *this;
}

class Object : public Annotated<Object> {
public:
    explicit Object(const char* name) : Annotated(name, NodeType::Object) {}
    ~Object() override;

    // Child object; returns the existing one when the name is already an object.
    Object& object(const char* name);

    // A variable. Writable unless const or marked readOnly().
    template <class T, std::enable_if_t<!detail::IsCallable<std::decay_t<T>>::value, int> = 0>
    ValueNode& value(const char* name, T& var) {
        using V = std::remove_reference_t<T>;
        return add(new RefValue<V>(name, var));
    }

    // A constant string.
    ValueNode& value(const char* name, const char* constant) { return add(new ConstStringValue(name, constant)); }

    // An enum, as strings: `names` lists the enumerators in order of their
    // underlying values (0, 1, 2, ...), as a braced list or a static array
    // (kept without a copy). The names must outlive the API.
    template <class E, std::enable_if_t<std::is_enum<E>::value, int> = 0>
    ValueNode& value(const char* name, E& var, EnumNames names) {
        return add(new EnumValue<E>(name, var, std::move(names)));
    }

    // An enum through a getter (read-only), as strings like the above.
    template <class G, std::enable_if_t<detail::IsCallable<std::decay_t<G>>::value, int> = 0>
    ValueNode& value(const char* name, G getter, EnumNames names) {
        using E = detail::Bare<decltype(getter())>;
        static_assert(std::is_enum<E>::value, "a getter with enumerator names must return an enum");
        return add(new FnEnumValue<E>(name, std::move(getter), nullptr, std::move(names)));
    }

    // An enum through a getter and a setter. The setter may return void,
    // bool, Status or Check.
    template <class G, class S>
    ValueNode& value(const char* name, G getter, S setter, EnumNames names) {
        using E = detail::Bare<decltype(getter())>;
        static_assert(std::is_enum<E>::value, "a getter with enumerator names must return an enum");
        return add(new FnEnumValue<E>(name, std::move(getter), detail::checkingSetter<E>(std::move(setter)),
                                      std::move(names)));
    }

    // A getter: read-only.
    template <class G, std::enable_if_t<detail::IsCallable<std::decay_t<G>>::value, int> = 0>
    ValueNode& value(const char* name, G getter) {
        using R = detail::Bare<decltype(getter())>;
        return add(new FnValue<R, void>(name, std::move(getter)));
    }

    // A getter and a setter. The setter may return void, bool, Status or Check.
    template <class G, class S,
              std::enable_if_t<detail::IsCallable<std::decay_t<G>>::value && detail::IsCallable<std::decay_t<S>>::value,
                               int> = 0>
    ValueNode& value(const char* name, G getter, S setter) {
        using R = detail::Bare<decltype(getter())>;
        using P = detail::Bare<typename detail::Signature<std::decay_t<S>>::Arg>;
        static_assert(detail::Signature<std::decay_t<S>>::arity == 1, "setter must take exactly one argument");
        return add(new FnValue<R, P>(name, std::move(getter), detail::checkingSetter<P>(std::move(setter))));
    }

    // An action taking nothing, one typed value, an object argument (a type
    // with describe(), as for mount()), a JsonVariantConst, or a
    // tesser::Call& (for deferred replies). It may return void, a value or a
    // Status. A typed or object argument followed by a tesser::Call& makes a
    // typed deferred action.
    template <class F>
    ActionNode& action(const char* name, F fn) {
        using Sig = detail::Signature<std::decay_t<F>>;
        using R = typename Sig::Return;
        static_assert(Sig::arity <= 2, "actions take at most one argument, then optionally a tesser::Call&");
        if constexpr (Sig::arity == 0) {
            return add(new ActionNode(
                name,
                [fn = std::move(fn)](JsonVariantConst, Object*, Call& call) mutable { detail::runAndReply(fn, call); },
                &detail::checkNoArg, nullptr, detail::returnKindName<R>(), false));
        } else if constexpr (Sig::arity == 2) {
            using B = detail::Bare<typename Sig::Arg>;
            static_assert(std::is_same<detail::Bare<typename Sig::Arg2>, Call>::value,
                          "a two-argument action is (argument, tesser::Call&)");
            static_assert(ValueTraits<B>::supported || detail::describable<B>(),
                          "the argument of a deferred action must be a value type or have describe()");
            using Reader = detail::ArgReader<B>;
            return add(new ActionNode(
                name,
                [fn = std::move(fn)](JsonVariantConst arg, Object* params, Call& call) mutable {
                    B value = Reader::read(arg, params);
                    fn(value, call);
                },
                Reader::check(), Reader::kind(), nullptr, true, Reader::factory()));
        } else {
            using A = typename Sig::Arg;
            using B = detail::Bare<A>;
            if constexpr (std::is_same<B, Call>::value) {
                return add(new ActionNode(
                    name,
                    [fn = std::move(fn)](JsonVariantConst, Object*, Call& call) mutable {
                        detail::runAndReply(fn, call, call);
                    },
                    &detail::checkNoArg, "any", nullptr, true));
            } else if constexpr (std::is_same<B, JsonVariantConst>::value || std::is_same<B, JsonVariant>::value) {
                return add(new ActionNode(
                    name,
                    [fn = std::move(fn)](JsonVariantConst arg, Object*, Call& call) mutable {
                        detail::runAndReply(fn, call, arg);
                    },
                    &detail::checkNoArg, "any", detail::returnKindName<R>(), false));
            } else {
                static_assert(ValueTraits<B>::supported || detail::describable<B>(),
                              "unsupported argument type: use a value type, a type with describe(), "
                              "JsonVariantConst or tesser::Call&");
                using Reader = detail::ArgReader<B>;
                return add(new ActionNode(
                    name,
                    [fn = std::move(fn)](JsonVariantConst arg, Object* params, Call& call) mutable {
                        B value = Reader::read(arg, params);
                        detail::runAndReply(fn, call, value);
                    },
                    Reader::check(), Reader::kind(), detail::returnKindName<R>(), false, Reader::factory()));
            }
        }
    }

    EventNode& event(const char* name) { return add(new EventNode(name)); }

    // Binary content transferred over HTTP: see FileNode.
    FileNode& file(const char* name) { return add(new FileNode(name)); }

    // A std::vector<T>, each element described by `describe(Object&, T&)`.
    template <class T, class F>
    ListNode& list(const char* name, std::vector<T>& items, F describe);
    // Same, with the element type's own describe (member or free function, as
    // for mount()).
    template <class T>
    ListNode& list(const char* name, std::vector<T>& items);

    // An array of scalars: a std::vector (resizable, up to maxSize()), a C
    // array or a std::array (fixed size). Const makes it read-only.
    template <class T>
    ArrayNode& array(const char* name, std::vector<T>& items) {
        return add(new detail::BoundArray<std::vector<T>>(name, items));
    }
    template <class T>
    ArrayNode& array(const char* name, const std::vector<T>& items) {
        return add(new detail::BoundArray<const std::vector<T>>(name, items));
    }
    template <class T, size_t N>
    ArrayNode& array(const char* name, T (&items)[N]) {
        return add(new detail::BoundArray<T[N]>(name, items));
    }
    template <class T, size_t N>
    ArrayNode& array(const char* name, const T (&items)[N]) {
        return add(new detail::BoundArray<const T[N]>(name, items));
    }
    template <class T, size_t N>
    ArrayNode& array(const char* name, std::array<T, N>& items) {
        return add(new detail::BoundArray<std::array<T, N>>(name, items));
    }

    // Another node's tree, reached through a datagram endpoint (NowTP, ...),
    // grafted here: requests below it are forwarded. See tesser/remote.h.
    RemoteNode& remote(const char* name, DatagramEndpoint& endpoint, const PeerAddress& peer,
                       const char* remotePath = "/");
    // Same, keeping a copy of `name`: for nodes declared at run time.
    RemoteNode& remote(std::string name, DatagramEndpoint& endpoint, const PeerAddress& peer,
                       const char* remotePath = "/");

    // Writer renders the node; the optional applier accepts writes.
    CustomNode& custom(const char* name, CustomNode::Writer writer, CustomNode::Applier applier = nullptr) {
        return add(new CustomNode(name, std::move(writer), std::move(applier)));
    }

    // Creates (or reuses) a child object and lets `thing` describe itself in
    // it, through either a member `describe(tesser::Object&)` or a free
    // function `describe(tesser::Object&, T&)` found by argument-dependent
    // lookup.
    template <class T>
    Object& mount(const char* name, T& thing);

    // Persists every value below this object (see Api::persistence()).
    Object& persist() {
        setFlag(kPersist);
        return *this;
    }

    Node* first() const { return first_.load(std::memory_order_acquire); }
    Node* child(std::string_view name) const;
    size_t childCount() const;

protected:
    friend class detail::Mounter;  // mounts discovered peers, and evicts them

    template <class N>
    N& add(N* node) {
        link(node);
        return *node;
    }
    void link(Node* node);
    // Unlinks `child` and destroys it, under the API lock. Only for nodes
    // nothing else points to (docs/DESIGN.md section 14.1).
    void remove(Node* child);
    // Unlinks `child` without destroying it, under the API lock; false if
    // it isn't one. Its own next() still leads on to its old siblings, so a
    // walk standing on it carries on (Api::retire()).
    bool unlink(Node* child);

private:
    std::atomic<Node*> first_{nullptr};  // see Node::next_
    Node* last_ = nullptr;
};

namespace detail {
template <class T>
void describeInto(Object& o, T& thing) {
    if constexpr (HasDescribeMember<T>::value) {
        thing.describe(o);
    } else {
        describe(o, thing);  // argument-dependent lookup
    }
}
}  // namespace detail

namespace detail {
template <class T>
struct ParamsObject : Object {
    ParamsObject() : Object(nullptr) {}
    T value{};
};

template <class T>
std::unique_ptr<Object> makeParams() {
    std::unique_ptr<ParamsObject<T>> p(new ParamsObject<T>());
    describeInto(*p, p->value);
    return std::unique_ptr<Object>(p.release());
}

template <class T>
T& paramsValue(Object& params) {
    return static_cast<ParamsObject<T>&>(params).value;
}
}  // namespace detail

inline std::unique_ptr<Object> ActionNode::params() const { return params_ ? params_() : nullptr; }

template <class T>
Object& Object::mount(const char* name, T& thing) {
    Object& o = object(name);
    detail::describeInto(o, thing);
    return o;
}

template <class T>
class VectorList final : public ListNode {
    // Reordering move-assigns kept elements into a pre-sized vector, so
    // an element with a const or reference member cannot be used.
    static_assert(std::is_move_assignable<T>::value,
                  "list element type must be move-assignable: no const or reference member");
public:
    using Describe = Fn<void(Object&, T&)>;
    VectorList(const char* name, std::vector<T>& items, Describe describe)
        : ListNode(name), items_(items), describe_(std::move(describe)) {}

    size_t size() const override { return items_.size(); }
    std::unique_ptr<Object> element(size_t i) const override {
        std::unique_ptr<Object> o(new Object(nullptr));
        describe_(*o, items_[i]);
        if (!writable()) markReadOnly(*o);
        return o;
    }
    std::unique_ptr<Object> prototype() const override {
        std::unique_ptr<Prototype> p(new Prototype());
        describe_(*p, p->value);
        if (!writable()) markReadOnly(*p);
        return std::unique_ptr<Object>(p.release());
    }
    void resize(size_t n) override { items_.resize(n); }
    void reorder(const std::vector<int>& from) override {
        std::vector<T> next(from.size());
        for (size_t i = 0; i < from.size(); i++) {
            size_t at = static_cast<size_t>(from[i]);  // < 0: past every size
            if (at < items_.size()) next[i] = std::move(items_[at]);
        }
        items_ = std::move(next);
    }

private:
    // An object that owns the default element it describes.
    struct Prototype : Object {
        Prototype() : Object(nullptr) {}
        T value{};
    };
    std::vector<T>& items_;
    Describe describe_;
};

template <class T, class F>
ListNode& Object::list(const char* name, std::vector<T>& items, F describe) {
    return add(new VectorList<T>(name, items, std::move(describe)));
}

template <class T>
ListNode& Object::list(const char* name, std::vector<T>& items) {
    return add(new VectorList<T>(name, items, [](Object& o, T& item) { detail::describeInto(o, item); }));
}

namespace detail {
// Walks `path` from `root` through objects, a child per segment; empty
// segments are skipped ("/a//b/" is a, then b). `visit(node)` sees each node
// reached, `root` first, and returns false to stop there. Returns the node
// the whole path names, or null when the walk stopped short: a segment
// naming no child, or one past a node that isn't an object. Used by what
// looks nodes up by path outside a request (Api::changed(), belowRemote(),
// an event's access); requests resolve paths themselves, through lists,
// arrays and remote nodes.
template <class Visit>
Node* walkObjects(const Node& root, std::string_view path, Visit&& visit) {
    Node* node = const_cast<Node*>(&root);
    if (!visit(*node)) return nullptr;
    size_t pos = 0;
    while (pos < path.size()) {
        if (path[pos] == '/') {
            pos++;
            continue;
        }
        size_t slash = path.find('/', pos);
        if (slash == std::string_view::npos) slash = path.size();
        if (node->type() != NodeType::Object) return nullptr;
        node = static_cast<Object*>(node)->child(path.substr(pos, slash - pos));
        if (!node || !visit(*node)) return nullptr;
        pos = slash;
    }
    return node;
}
}  // namespace detail

}  // namespace tesser
