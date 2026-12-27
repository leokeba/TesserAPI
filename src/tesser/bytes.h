#pragma once

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <string_view>

#include "tesser/platform.h"

namespace tesser {

// A message in a buffer free() frees, which a link can take over whole
// (release()) rather than copy: NowTP's sendBuffer() (docs/DESIGN.md section
// 15). From Pool::Large (PSRAM when the chip has it) unless told otherwise;
// a growth the heap can't give fails instead of aborting. Move-only.
class Bytes {
public:
    Bytes() = default;
    Bytes(Bytes&& o) noexcept : data_(o.data_), len_(o.len_), cap_(o.cap_) { o.data_ = nullptr, o.len_ = o.cap_ = 0; }
    Bytes& operator=(Bytes&& o) noexcept {
        if (this != &o) {
            free(data_);
            data_ = o.data_;
            len_ = o.len_;
            cap_ = o.cap_;
            o.data_ = nullptr;
            o.len_ = o.cap_ = 0;
        }
        return *this;
    }
    Bytes(const Bytes&) = delete;
    Bytes& operator=(const Bytes&) = delete;
    ~Bytes() { free(data_); }

    // Takes over a malloc()ed buffer of `cap` bytes, `len` of them used.
    static Bytes adopt(char* data, size_t len, size_t cap) {
        Bytes b;
        b.data_ = data;
        b.len_ = len;
        b.cap_ = cap;
        return b;
    }

    const char* data() const { return data_; }
    size_t size() const { return len_; }
    size_t capacity() const { return cap_; }
    bool empty() const { return len_ == 0; }
    std::string_view view() const { return std::string_view(data_ ? data_ : "", len_); }

    // At least `cap` bytes of room, in `pool`: false, unchanged, if the
    // heap can't.
    bool reserve(size_t cap, Pool pool = Pool::Large) {
        if (cap <= cap_) return true;
        char* p = static_cast<char*>(reallocate(data_, cap, pool));
        if (!p) return false;
        data_ = p;
        cap_ = cap;
        return true;
    }
    // Appends within the capacity reserved (false if it doesn't fit).
    bool append(const char* data, size_t len) {
        if (len_ + len > cap_) return false;
        memcpy(data_ + len_, data, len);
        len_ += len;
        return true;
    }
    bool append(std::string_view s) { return append(s.data(), s.size()); }
    void clear() { len_ = 0; }
    // Frees the memory.
    void reset() {
        free(data_);
        data_ = nullptr;
        len_ = cap_ = 0;
    }
    // Hands the buffer over (to free() when done); the Bytes is empty after.
    char* release() {
        char* p = data_;
        data_ = nullptr;
        len_ = cap_ = 0;
        return p;
    }

private:
    char* data_ = nullptr;
    size_t len_ = 0;
    size_t cap_ = 0;
};

// Room for `need` bytes in `b`, grown by half again at a time through the
// byte accountant, like growFor() for strings (docs/DESIGN.md section 15).
bool growFor(Bytes& b, size_t need);

// A message a relay takes over instead of copying (docs/DESIGN.md section
// 15): the buffer the link reassembled it in -- malloc()ed (NowTP's
// receiveOwned()) or a string (the host tests' receive()) -- and where the
// "body" value sits inside it. Move-only; frees what it holds. A raw
// handler (DatagramEndpoint::RawHandler) is handed one so the relay keeps
// the peer's buffer after the handler returns, and a line writes its body
// from it without a second whole copy.
class OwnedBody {
public:
    OwnedBody() = default;
    OwnedBody(OwnedBody&& o) noexcept
        : text_(std::move(o.text_)),
          owned_(o.owned_),
          ownedLen_(o.ownedLen_),
          body_(o.body_),
          hasBody_(o.hasBody_) {
        o.owned_ = nullptr;
        o.ownedLen_ = 0;
    }
    OwnedBody& operator=(OwnedBody&& o) noexcept {
        if (this != &o) {
            free(owned_);
            text_ = std::move(o.text_);
            owned_ = o.owned_;
            ownedLen_ = o.ownedLen_;
            body_ = o.body_;
            hasBody_ = o.hasBody_;
            o.owned_ = nullptr;
            o.ownedLen_ = 0;
        }
        return *this;
    }
    OwnedBody(const OwnedBody&) = delete;
    OwnedBody& operator=(const OwnedBody&) = delete;
    ~OwnedBody() { free(owned_); }

    // The whole message, as the link reassembled it.
    std::string_view view() const {
        return owned_ ? std::string_view(owned_, ownedLen_) : std::string_view(text_);
    }
    // The "body" value within it; "null" when the reply had none. A view
    // into view(): valid while this lives.
    std::string_view body() const { return hasBody_ ? body_ : std::string_view("null"); }
    bool empty() const { return view().empty(); }

    // Takes the buffer over. setBody() locates the body value (a span of
    // the buffer); call it once the buffer is in.
    void setString(std::string&& s) {
        free(owned_);
        owned_ = nullptr;
        ownedLen_ = 0;
        text_ = std::move(s);
    }
    void setOwned(char* p, size_t len) {
        text_.clear();
        owned_ = p;
        ownedLen_ = len;
    }
    void setBody(std::string_view body) {
        body_ = body;
        hasBody_ = true;
    }

private:
    std::string text_;
    char* owned_ = nullptr;
    size_t ownedLen_ = 0;
    std::string_view body_;
    bool hasBody_ = false;
};

}  // namespace tesser
