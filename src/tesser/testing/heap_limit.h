// A heap with a size, for host tests: what operator new holds is counted,
// and an allocation past the limit aborts, as it does on ESP-IDF, where
// exceptions are off and a failed new is the end of the device. On the
// host, direct malloc()/calloc()/realloc() calls are counted too
// (mallocAllocations(), mallocUsed(), mallocPeak()): ArduinoJson's pools
// allocate with malloc(), so a parse's churn is invisible to operator new
// alone. That interposition is glibc-only and only where no sanitizer
// runtime claims malloc() itself (an ASan or MSan build, where defining
// malloc() stops the runtime starting); there the counters are inert.
//
// Standalone (no TesserAPI include), so NowTP's and TesserKIT's tests can use
// it too. In exactly one translation unit of a test program:
//
//   #define TESSER_HEAP_LIMIT_IMPLEMENTATION
//   #include "tesser/testing/heap_limit.h"
//
// which replaces the global operator new and delete. Everywhere else, the
// header declares the controls:
//
//   tesser::testing::HeapLimit limit(4096);   // 4 KB more than is held now
//   ...                                       // an allocation past it aborts
//   { tesser::testing::HeapExempt client; ... }  // the test's own: not counted
//
// A test that wants to know rather than abort sets onExceeded(): the
// allocation then goes ahead, and the hook gets its size.
//
// On target (ESP_PLATFORM) the heap is the real one: the controls are
// inline no-ops and the implementation compiles to nothing, so test cases
// shared with an on-target test firmware build there unchanged.
// Guards of its own rather than #pragma once: a file that included it
// already can include it again with the implementation macro.
#ifndef TESSER_TESTING_HEAP_LIMIT_H
#define TESSER_TESTING_HEAP_LIMIT_H

#include <stddef.h>
#include <stdint.h>

// ThreadSanitizer's runtime replaces the global operator new/delete itself,
// so the counting replacement below cannot be emitted in a TSan build (a
// duplicate definition at link); the controls become no-ops there, as on
// target, and heap-limit cases are skipped there.
#if defined(__has_feature)
#  if __has_feature(thread_sanitizer)
#    define TESSER_HEAP_LIMIT_TSAN 1
#  endif
#elif defined(__SANITIZE_THREAD__)
#  define TESSER_HEAP_LIMIT_TSAN 1
#endif

// A sanitizer runtime that replaces malloc() itself (ASan, MSan) cannot
// share the symbol with an interposing definition in the test program:
// under ASan the runtime refuses to start at all. The malloc counters
// are therefore inert there, as they are on target and under TSan.
// __malloc_hook, the older route, was removed in glibc 2.34.
#if defined(__has_feature)
#  if __has_feature(address_sanitizer) || __has_feature(memory_sanitizer)
#    define TESSER_HEAP_LIMIT_SANITIZED_ALLOC 1
#  endif
#elif defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_MEMORY__)
#  define TESSER_HEAP_LIMIT_SANITIZED_ALLOC 1
#endif

// malloc()/free() are interposed only on glibc, where __libc_malloc()
// and friends give the real allocator to delegate to. Defining malloc()
// and calling it again (or going through operator new) would recurse
// without bound; operator new below uses the real allocator directly
// instead, so the two counters stay separate.
#if defined(ESP_PLATFORM) || defined(TESSER_HEAP_LIMIT_TSAN) || !defined(__GLIBC__) || \
    defined(TESSER_HEAP_LIMIT_SANITIZED_ALLOC)
#  define TESSER_HEAP_LIMIT_NO_MALLOC_COUNTING 1
#endif

namespace tesser {
namespace testing {

#if defined(ESP_PLATFORM) || defined(TESSER_HEAP_LIMIT_TSAN)
inline size_t heapUsed() { return 0; }
inline size_t heapPeak() { return 0; }
inline void resetHeapPeak() {}
inline size_t heapAllocations() { return 0; }
inline size_t mallocAllocations() { return 0; }
inline size_t mallocUsed() { return 0; }
inline size_t mallocPeak() { return 0; }
inline void resetMallocPeak() {}
inline void setHeapLimit(size_t) {}
inline size_t heapLimit() { return 0; }
inline size_t heapLeft() { return SIZE_MAX; }
inline void setHeapFloorRule(size_t, size_t = 256) {}
using Exceeded = void (*)(size_t bytes, size_t used, size_t limit);
inline void onExceeded(Exceeded) {}
inline void setHeapExempt(bool) {}
inline bool heapExempt() { return false; }
#else
// Bytes operator new holds now, and the most it has held since
// resetHeapPeak().
size_t heapUsed();
size_t heapPeak();
void resetHeapPeak();
// How many counted allocations operator new has made since the program
// started (never decreases): a declaration's churn is the difference across
// it minus the blocks it keeps.
size_t heapAllocations();
// The same for direct malloc()/calloc()/realloc() calls (host glibc only,
// and inert under a sanitizer that claims malloc() itself): how many
// successful calls since the program started, the requested bytes held
// now, and the most held since resetMallocPeak(). operator new is not
// counted here: it goes to the real allocator directly, so a parse's
// ArduinoJson pools show up here and its operator-new churn in
// heapAllocations(), never both.
size_t mallocAllocations();
size_t mallocUsed();
size_t mallocPeak();
void resetMallocPeak();
// The most operator new may hold; 0, the default, for no limit.
void setHeapLimit(size_t bytes);
size_t heapLimit();
// What is left below the limit (SIZE_MAX without one): a free-heap probe
// for the code under test.
size_t heapLeft();
// With a floor, an allocation larger than `small` that leaves less than
// `floor` below the limit counts as past it too. Code that checks the free
// heap against a floor before a large allocation (TesserAPI's byte
// accountant) never does that, so this finds the large allocations made
// without a check, whatever the heap's size; small ones live on the floor.
// 0 (the default) for none.
void setHeapFloorRule(size_t floor, size_t small = 256);

// Called, instead of aborting, for an allocation of `bytes` past the
// limit, which then goes ahead; nullptr (the default) aborts. Runs inside
// operator new: it must not allocate through it (write to stderr with
// fprintf, keep counts).
using Exceeded = void (*)(size_t bytes, size_t used, size_t limit);
void onExceeded(Exceeded hook);

// While set on a thread, its allocations are neither counted nor limited:
// for what a test's own client or simulated link holds (a client is another
// machine; a link's buffers are malloc()ed on target, and the code under
// test accounts for them itself).
void setHeapExempt(bool exempt);
bool heapExempt();
#endif

class HeapExempt {
public:
    HeapExempt() : previous_(heapExempt()) { setHeapExempt(true); }
    ~HeapExempt() { setHeapExempt(previous_); }
    HeapExempt(const HeapExempt&) = delete;
    HeapExempt& operator=(const HeapExempt&) = delete;

private:
    bool previous_;
};

// A limit `above` what is held now, for its scope; the previous one after.
class HeapLimit {
public:
    explicit HeapLimit(size_t above) : previous_(heapLimit()) { setHeapLimit(heapUsed() + above); }
    ~HeapLimit() { setHeapLimit(previous_); }
    HeapLimit(const HeapLimit&) = delete;
    HeapLimit& operator=(const HeapLimit&) = delete;

private:
    size_t previous_;
};

}  // namespace testing
}  // namespace tesser

#endif  // TESSER_TESTING_HEAP_LIMIT_H

#if defined(TESSER_HEAP_LIMIT_IMPLEMENTATION) && !defined(TESSER_HEAP_LIMIT_IMPLEMENTED) && !defined(ESP_PLATFORM) && !defined(TESSER_HEAP_LIMIT_TSAN)
#define TESSER_HEAP_LIMIT_IMPLEMENTED

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <new>

namespace tesser {
namespace testing {
namespace heap_limit_detail {

// Each block carries its size in front, so an unsized delete knows it, and
// whether it was counted.
constexpr size_t kHeader = alignof(max_align_t) > 2 * sizeof(size_t) ? alignof(max_align_t) : 2 * sizeof(size_t);

inline std::atomic<size_t> g_used{0};
inline std::atomic<size_t> g_peak{0};
inline std::atomic<size_t> g_allocations{0};
inline std::atomic<size_t> g_limit{0};
inline std::atomic<Exceeded> g_hook{nullptr};
inline thread_local bool g_exempt = false;
inline std::atomic<size_t> g_floor{0};
inline std::atomic<size_t> g_small{256};

#if !defined(TESSER_HEAP_LIMIT_NO_MALLOC_COUNTING)
// The real allocator, below the interposing malloc()/free() defined at
// the end of this file. glibc's own functions call internal aliases,
// not the PLT symbols, so delegating here neither recurses nor counts
// the allocator's own work; and operator new goes here too, so its
// blocks are not counted as malloc() calls.
extern "C" void* __libc_malloc(size_t);
extern "C" void* __libc_calloc(size_t, size_t);
extern "C" void* __libc_realloc(void*, size_t);
extern "C" void __libc_free(void*);
inline void* realMalloc(size_t n) { return __libc_malloc(n); }
inline void realFree(void* p) { __libc_free(p); }
#else
inline void* realMalloc(size_t n) { return malloc(n); }
inline void realFree(void* p) { free(p); }
#endif

inline void* allocate(size_t n, bool nothrow) {
    if (g_exempt) {
        void* p = realMalloc(kHeader + (n ? n : 1));
        if (!p) {
            if (nothrow) return nullptr;
            abort();
        }
        static_cast<size_t*>(p)[0] = 0;
        static_cast<size_t*>(p)[1] = 0;  // not counted
        return static_cast<char*>(p) + kHeader;
    }
    size_t limit = g_limit.load();
    size_t used = g_used.fetch_add(n) + n;
    size_t floor = g_floor.load();
    bool belowFloor = limit && floor && n > g_small.load() && (used > limit || limit - used < floor);
    if (limit && (used > limit || belowFloor)) {
        Exceeded hook = g_hook.load();
        if (!hook) {
            fprintf(stderr, "heap_limit: operator new(%zu) past the limit%s: %zu held of %zu\n", n,
                    used > limit ? "" : " (under the floor, unchecked)", used - n, limit);
            abort();  // as ESP-IDF does: no exceptions, no way back
        }
        hook(n, used - n, limit);
    }
    size_t peak = g_peak.load();
    while (used > peak && !g_peak.compare_exchange_weak(peak, used)) {
    }
    void* p = realMalloc(kHeader + (n ? n : 1));
    if (!p) {
        g_used.fetch_sub(n);
        if (nothrow) return nullptr;
        abort();
    }
    g_allocations.fetch_add(1);
    static_cast<size_t*>(p)[0] = n;
    static_cast<size_t*>(p)[1] = 1;  // counted
    return static_cast<char*>(p) + kHeader;
}

inline void release(void* p) {
    if (!p) return;
    char* block = static_cast<char*>(p) - kHeader;
    size_t* header = reinterpret_cast<size_t*>(block);
    if (header[1]) g_used.fetch_sub(header[0]);
    realFree(block);
}

#if !defined(TESSER_HEAP_LIMIT_NO_MALLOC_COUNTING)
// Direct malloc()/calloc()/realloc() calls, counted. Each counted block
// carries its requested size and a magic in front, as operator new's
// blocks do, so free() and realloc() know what they hold; a block made
// while exempt, or by the allocator itself, carries no magic and is
// freed or reallocated through __libc_* without accounting. Counting
// never allocates and never calls malloc() again: the guard keeps a
// PLT call made from inside __libc_* from counting twice.
constexpr size_t kMallocMagic = static_cast<size_t>(0x4D414C4C);  // "MALL"
inline std::atomic<size_t> g_mallocUsed{0};
inline std::atomic<size_t> g_mallocPeak{0};
inline std::atomic<size_t> g_mallocAllocations{0};
inline thread_local bool g_mallocInHook = false;

inline void noteMallocPeak(size_t used) {
    size_t peak = g_mallocPeak.load();
    while (used > peak && !g_mallocPeak.compare_exchange_weak(peak, used)) {
    }
}

inline void* countMalloc(size_t n) {
    if (g_mallocInHook || g_exempt) return __libc_malloc(n ? n : 1);
    if (n > SIZE_MAX - kHeader) return nullptr;
    g_mallocInHook = true;
    void* block = __libc_malloc(kHeader + (n ? n : 1));
    g_mallocInHook = false;
    if (!block) return nullptr;
    static_cast<size_t*>(block)[0] = n;
    static_cast<size_t*>(block)[1] = kMallocMagic;
    noteMallocPeak(g_mallocUsed.fetch_add(n) + n);
    g_mallocAllocations.fetch_add(1);
    return static_cast<char*>(block) + kHeader;
}

inline void countFree(void* p) {
    if (!p) return;
    if (g_mallocInHook) {
        __libc_free(p);
        return;
    }
    char* block = static_cast<char*>(p) - kHeader;
    size_t* header = reinterpret_cast<size_t*>(block);
    if (header[1] != kMallocMagic) {
        __libc_free(p);  // exempt or foreign: no header to account
        return;
    }
    g_mallocUsed.fetch_sub(header[0]);
    g_mallocInHook = true;
    __libc_free(block);
    g_mallocInHook = false;
}

inline void* countCalloc(size_t nmemb, size_t size) {
    if (nmemb != 0 && size > SIZE_MAX / nmemb) return nullptr;
    void* p = countMalloc(nmemb * size);
    if (p) memset(p, 0, nmemb * size);
    return p;
}

inline void* countRealloc(void* p, size_t n) {
    if (p == nullptr) return countMalloc(n);
    if (g_mallocInHook) return __libc_realloc(p, n);
    char* block = static_cast<char*>(p) - kHeader;
    size_t* header = reinterpret_cast<size_t*>(block);
    // A counted block stays counted even while exempt; an unheadered one
    // (allocated exempt, or by another allocator) goes straight to libc.
    if (header[1] != kMallocMagic) return __libc_realloc(p, n);
    if (n == 0) {  // as glibc: frees the block, returns null
        countFree(p);
        return nullptr;
    }
    if (n > SIZE_MAX - kHeader) return nullptr;
    size_t old = header[0];
    g_mallocInHook = true;
    void* fresh = __libc_malloc(kHeader + (n ? n : 1));
    g_mallocInHook = false;
    if (!fresh) return nullptr;  // the old block stands
    memcpy(static_cast<char*>(fresh) + kHeader, p, old < n ? old : n);
    static_cast<size_t*>(fresh)[0] = n;
    static_cast<size_t*>(fresh)[1] = kMallocMagic;
    g_mallocUsed.fetch_sub(old);
    noteMallocPeak(g_mallocUsed.fetch_add(n) + n);
    g_mallocAllocations.fetch_add(1);
    __libc_free(block);
    return static_cast<char*>(fresh) + kHeader;
}
#endif  // !TESSER_HEAP_LIMIT_NO_MALLOC_COUNTING

}  // namespace heap_limit_detail

size_t heapUsed() { return heap_limit_detail::g_used.load(); }
size_t heapPeak() { return heap_limit_detail::g_peak.load(); }
void resetHeapPeak() { heap_limit_detail::g_peak = heap_limit_detail::g_used.load(); }
size_t heapAllocations() { return heap_limit_detail::g_allocations.load(); }
#if !defined(TESSER_HEAP_LIMIT_NO_MALLOC_COUNTING)
size_t mallocAllocations() { return heap_limit_detail::g_mallocAllocations.load(); }
size_t mallocUsed() { return heap_limit_detail::g_mallocUsed.load(); }
size_t mallocPeak() { return heap_limit_detail::g_mallocPeak.load(); }
void resetMallocPeak() { heap_limit_detail::g_mallocPeak = heap_limit_detail::g_mallocUsed.load(); }
#else
size_t mallocAllocations() { return 0; }
size_t mallocUsed() { return 0; }
size_t mallocPeak() { return 0; }
void resetMallocPeak() {}
#endif
void setHeapLimit(size_t bytes) { heap_limit_detail::g_limit = bytes; }
size_t heapLimit() { return heap_limit_detail::g_limit.load(); }
size_t heapLeft() {
    size_t limit = heapLimit(), used = heapUsed();
    if (!limit) return SIZE_MAX;
    return used < limit ? limit - used : 0;
}
void onExceeded(Exceeded hook) { heap_limit_detail::g_hook = hook; }
void setHeapExempt(bool exempt) { heap_limit_detail::g_exempt = exempt; }
void setHeapFloorRule(size_t floor, size_t small) {
    heap_limit_detail::g_floor = floor;
    heap_limit_detail::g_small = small;
}
bool heapExempt() { return heap_limit_detail::g_exempt; }

}  // namespace testing
}  // namespace tesser

void* operator new(size_t n) { return tesser::testing::heap_limit_detail::allocate(n, false); }
void* operator new[](size_t n) { return tesser::testing::heap_limit_detail::allocate(n, false); }
void* operator new(size_t n, const std::nothrow_t&) noexcept {
    return tesser::testing::heap_limit_detail::allocate(n, true);
}
void* operator new[](size_t n, const std::nothrow_t&) noexcept {
    return tesser::testing::heap_limit_detail::allocate(n, true);
}
void operator delete(void* p) noexcept { tesser::testing::heap_limit_detail::release(p); }
void operator delete[](void* p) noexcept { tesser::testing::heap_limit_detail::release(p); }
void operator delete(void* p, size_t) noexcept { tesser::testing::heap_limit_detail::release(p); }
void operator delete[](void* p, size_t) noexcept { tesser::testing::heap_limit_detail::release(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { tesser::testing::heap_limit_detail::release(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { tesser::testing::heap_limit_detail::release(p); }

#if !defined(TESSER_HEAP_LIMIT_NO_MALLOC_COUNTING)
// Interposing malloc()/free() (and calloc()/realloc(), which ArduinoJson's
// DefaultAllocator also calls): every definition below delegates to the
// __libc_* allocator, never to malloc() or operator new, so there is no
// recursion. Only this one translation unit emits them, as it does the
// operator new replacement. Other allocators (posix_memalign(),
// aligned_alloc(), ...) are not interposed; free() recognises them by
// the missing magic header and passes them through.
extern "C" void* malloc(size_t n) { return tesser::testing::heap_limit_detail::countMalloc(n); }
extern "C" void free(void* p) { tesser::testing::heap_limit_detail::countFree(p); }
extern "C" void* calloc(size_t nmemb, size_t size) {
    return tesser::testing::heap_limit_detail::countCalloc(nmemb, size);
}
extern "C" void* realloc(void* p, size_t n) {
    return tesser::testing::heap_limit_detail::countRealloc(p, n);
}
#endif  // !TESSER_HEAP_LIMIT_NO_MALLOC_COUNTING

#endif  // TESSER_HEAP_LIMIT_IMPLEMENTATION
