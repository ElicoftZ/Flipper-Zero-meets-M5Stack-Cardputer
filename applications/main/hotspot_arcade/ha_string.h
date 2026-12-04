// Minimal Arduino String replacement for the vendored Hotspot Arcade engine
// (ha_games.h builds all of its JSON with Arduino's String class).
//
// This covers exactly the surface the engine uses: default/const char* constructor,
// integer constructors, copy/assign, reserve(), c_str(), operator+= and operator+ for
// the (String, const char*, char, int, unsigned, long, unsigned long) combinations.
// No float formatting (the engine renders floats through snprintf itself, see
// Engine::pongF), no indexing/comparison API -- anything outside the engine's usage
// is deliberately absent. Heap behavior mirrors Arduino: on allocation failure the
// String becomes the empty state and appends are dropped silently.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

class String {
public:
    String() : buf_(nullptr), capacity_(0), len_(0) {}

    String(const char* s) : buf_(nullptr), capacity_(0), len_(0) { copyFrom(s, s ? strlen(s) : 0); }

    String(const String& other) : buf_(nullptr), capacity_(0), len_(0) {
        copyFrom(other.buf_, other.len_);
    }

    String(String&& other) : buf_(other.buf_), capacity_(other.capacity_), len_(other.len_) {
        other.buf_ = nullptr;
        other.capacity_ = 0;
        other.len_ = 0;
    }

    explicit String(char c) : buf_(nullptr), capacity_(0), len_(0) {
        if(reserve(2)) {
            buf_[0] = c;
            buf_[1] = '\0';
            len_ = 1;
        }
    }

    explicit String(int v) : buf_(nullptr), capacity_(0), len_(0) { fromLong((long)v); }
    explicit String(unsigned v) : buf_(nullptr), capacity_(0), len_(0) { fromUlong((unsigned long)v); }
    explicit String(long v) : buf_(nullptr), capacity_(0), len_(0) { fromLong(v); }
    explicit String(unsigned long v) : buf_(nullptr), capacity_(0), len_(0) { fromUlong(v); }

    ~String() { free(buf_); }

    String& operator=(const String& rhs) {
        if(this != &rhs) {
            copyFrom(rhs.buf_, rhs.len_);
        }
        return *this;
    }

    String& operator=(const char* s) {
        copyFrom(s, s ? strlen(s) : 0);
        return *this;
    }

    // Extend the buffer to hold at least `size` bytes (payload + NUL, Arduino
    // semantics). Existing contents are kept.
    bool reserve(unsigned size) {
        if(buf_ && size <= capacity_) return true;
        // Arduino rounds the growth up to multiples of 16.
        size = (size + 15) & ~(unsigned)15;
        char* nb = (char*)realloc(buf_, size);
        if(!nb) return false; // allocation failure: keep the old state (may be empty)
        buf_ = nb;
        capacity_ = size;
        // A fresh buffer must look empty; a grown one must stay NUL-terminated.
        if(len_ >= size) len_ = 0;
        if(len_ == 0) buf_[0] = '\0';
        return true;
    }

    unsigned length() const { return len_; }
    const char* c_str() const { return buf_ ? buf_ : ""; }

    String& operator+=(const char* s) {
        if(!s) return *this;
        size_t n = strlen(s);
        if(appendBegin(n)) {
            memcpy(buf_ + len_, s, n);
            len_ += (unsigned)n;
            buf_[len_] = '\0';
        }
        return *this;
    }

    String& operator+=(char c) {
        if(appendBegin(1)) {
            buf_[len_] = c;
            len_ += 1;
            buf_[len_] = '\0';
        }
        return *this;
    }

    String& operator+=(const String& rhs) { return (*this += rhs.c_str()); }

    String& operator+=(int v) { return (*this += formatLong((long)v)); }
    String& operator+=(unsigned v) { return (*this += formatUlong((unsigned long)v)); }
    String& operator+=(long v) { return (*this += formatLong(v)); }
    String& operator+=(unsigned long v) { return (*this += formatUlong(v)); }

private:
    static const char* formatLong(long v) {
        static char tmp[24];
        snprintf(tmp, sizeof(tmp), "%ld", v);
        return tmp;
    }
    static const char* formatUlong(unsigned long v) {
        static char tmp[24];
        snprintf(tmp, sizeof(tmp), "%lu", v);
        return tmp;
    }

    void fromLong(long v) { (*this) += formatLong(v); }
    void fromUlong(unsigned long v) { (*this) += formatUlong(v); }

    void copyFrom(const char* s, size_t n) {
        if(!s) n = 0;
        if(!reserve((unsigned)(n + 1))) return;
        if(n) memcpy(buf_, s, n);
        len_ = (unsigned)n;
        buf_[len_] = '\0';
    }

    // Grow so that n more bytes + NUL fit; keeps len_/terminator consistent.
    bool appendBegin(size_t n) {
        if(!reserve((unsigned)(len_ + n + 1))) return false;
        if(len_ == 0) buf_[0] = '\0'; // reserve() of an empty String guarantees this
        return true;
    }

    char* buf_;
    unsigned capacity_;
    unsigned len_;
};

// Mixed-type concatenation. Non-template overloads for the String+String pair
// (the generic templates would tie on an exact match and be ambiguous), then two
// generic templates cover every other (String|literal|number) + (…|String) pair
// the engine writes, with RHS converted through operator+= / String(T) ctors.
inline String operator+(const String& a, const String& b) {
    String r(a);
    r += b;
    return r;
}

template <typename T>
inline String operator+(const String& a, const T& b) {
    String r(a);
    r += b;
    return r;
}

template <typename T>
inline String operator+(const T& b, const String& a) {
    String r(b);
    r += a;
    return r;
}
