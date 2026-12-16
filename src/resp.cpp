#include "resp.h"

#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace resp {

namespace {

// Find the "\r\n" that ends a header line starting at buf[from].
// Returns the index of '\r', or -1 if the line is not complete yet,
// or -2 if a '\r' is followed by something other than '\n'.
long find_crlf(const char* buf, size_t from, size_t len) {
    const void* p = std::memchr(buf + from, '\r', len - from);
    if (!p) return -1;
    size_t cr = static_cast<const char*>(p) - buf;
    if (cr + 1 >= len) return -1;
    if (buf[cr + 1] != '\n') return -2;
    return static_cast<long>(cr);
}

}  // namespace

void RequestParser::reset() {
    multibulk_remaining_ = 0;
    bulk_len_ = -1;
    argv_.clear();
}

RequestParser::Status RequestParser::fail(std::string msg) {
    error_ = std::move(msg);
    reset();
    return Status::Error;
}

RequestParser::Status RequestParser::parse(const char* buf, size_t len, size_t& consumed,
                                           std::vector<std::string>& argv) {
    consumed = 0;
    size_t pos = 0;

    if (multibulk_remaining_ == 0) {
        if (len == 0) return Status::Incomplete;
        if (buf[0] != '*') return parse_inline(buf, len, consumed, argv);

        long cr = find_crlf(buf, 0, len);
        if (cr == -2) return fail("Protocol error: invalid multibulk header terminator");
        if (cr == -1) {
            if (len > kMaxInlineLen) return fail("Protocol error: too big mbulk count string");
            return Status::Incomplete;
        }

        int64_t n;
        if (!parse_int64(std::string_view(buf + 1, cr - 1), n) || n > kMaxMultibulkLen) {
            return fail("Protocol error: invalid multibulk length");
        }
        pos = cr + 2;
        if (n <= 0) {  // "*0" and "*-1" are valid no-op requests
            argv.clear();
            consumed = pos;
            return Status::Ok;
        }
        multibulk_remaining_ = n;
        argv_.reserve(static_cast<size_t>(n < 1024 ? n : 1024));
    }

    while (multibulk_remaining_ > 0) {
        if (bulk_len_ < 0) {
            if (pos >= len) break;
            if (buf[pos] != '$') {
                char c = buf[pos];
                return fail(std::string("Protocol error: expected '$', got '") +
                            (c >= 32 && c < 127 ? c : '?') + "'");
            }
            long cr = find_crlf(buf, pos, len);
            if (cr == -2) return fail("Protocol error: invalid bulk header terminator");
            if (cr == -1) {
                if (len - pos > kMaxInlineLen) return fail("Protocol error: too big bulk count string");
                break;
            }
            int64_t n;
            if (!parse_int64(std::string_view(buf + pos + 1, cr - pos - 1), n) || n < 0 ||
                n > kMaxBulkLen) {
                return fail("Protocol error: invalid bulk length");
            }
            bulk_len_ = n;
            pos = cr + 2;
        }

        size_t need = static_cast<size_t>(bulk_len_) + 2;
        if (len - pos < need) break;  // wait for the rest of the payload
        if (buf[pos + bulk_len_] != '\r' || buf[pos + bulk_len_ + 1] != '\n') {
            return fail("Protocol error: invalid bulk terminator");
        }
        argv_.emplace_back(buf + pos, static_cast<size_t>(bulk_len_));
        pos += need;
        bulk_len_ = -1;
        multibulk_remaining_--;
    }

    consumed = pos;
    if (multibulk_remaining_ > 0) return Status::Incomplete;

    argv = std::move(argv_);
    argv_.clear();
    return Status::Ok;
}

// Inline commands are plain text lines like "PING\r\n" or "SET k v\n".
// They make the server usable from telnet / nc.
RequestParser::Status RequestParser::parse_inline(const char* buf, size_t len, size_t& consumed,
                                                  std::vector<std::string>& argv) {
    size_t scan = len < kMaxInlineLen + 1 ? len : kMaxInlineLen + 1;
    const void* p = std::memchr(buf, '\n', scan);
    if (!p) {
        if (len > kMaxInlineLen) return fail("Protocol error: too big inline request");
        return Status::Incomplete;
    }
    size_t nl = static_cast<const char*>(p) - buf;
    size_t end = (nl > 0 && buf[nl - 1] == '\r') ? nl - 1 : nl;

    argv.clear();
    size_t i = 0;
    while (i < end) {
        while (i < end && (buf[i] == ' ' || buf[i] == '\t')) i++;
        size_t start = i;
        while (i < end && buf[i] != ' ' && buf[i] != '\t') i++;
        if (i > start) argv.emplace_back(buf + start, i - start);
    }
    consumed = nl + 1;
    return Status::Ok;
}

// ---------------------------------------------------------------------------
// Encoding

namespace {

void append_int(std::string& out, int64_t n) {
    char tmp[24];
    auto res = std::to_chars(tmp, tmp + sizeof(tmp), n);
    out.append(tmp, res.ptr - tmp);
}

inline void crlf(std::string& out) { out.append("\r\n", 2); }

}  // namespace

void simple(std::string& out, std::string_view s) {
    out.push_back('+');
    out.append(s);
    crlf(out);
}

void error(std::string& out, std::string_view s) {
    out.push_back('-');
    out.append(s);
    crlf(out);
}

void integer(std::string& out, int64_t n) {
    out.push_back(':');
    append_int(out, n);
    crlf(out);
}

void bulk(std::string& out, std::string_view s) {
    out.push_back('$');
    append_int(out, static_cast<int64_t>(s.size()));
    crlf(out);
    out.append(s);
    crlf(out);
}

void null_bulk(std::string& out) { out.append("$-1\r\n", 5); }

void array_header(std::string& out, size_t n) {
    out.push_back('*');
    append_int(out, static_cast<int64_t>(n));
    crlf(out);
}

void null_array(std::string& out) { out.append("*-1\r\n", 5); }

void command(std::string& out, const std::vector<std::string>& argv) {
    array_header(out, argv.size());
    for (const auto& a : argv) bulk(out, a);
}

// ---------------------------------------------------------------------------
// Number parsing / formatting

bool parse_int64(std::string_view s, int64_t& out) {
    if (s.empty() || s.size() > 20) return false;
    // from_chars rejects leading '+' and whitespace, which is what we want.
    auto res = std::from_chars(s.data(), s.data() + s.size(), out);
    return res.ec == std::errc() && res.ptr == s.data() + s.size();
}

bool parse_double(std::string_view s, double& out) {
    if (s.empty() || s.size() > 256 || s[0] == ' ' || s[0] == '\t') return false;
    std::string tmp(s);  // strtod needs a NUL-terminated buffer
    char* end = nullptr;
    errno = 0;
    double d = std::strtod(tmp.c_str(), &end);
    if (end != tmp.c_str() + tmp.size() || std::isnan(d)) return false;
    if (errno == ERANGE && !std::isinf(d) && d != 0) return false;
    out = d;
    return true;
}

std::string format_double(double d) {
    if (std::isinf(d)) return d > 0 ? "inf" : "-inf";
    char buf[64];
    // Try the shortest precision that survives a round trip; 17 always does.
    for (int prec = 15; prec <= 17; prec++) {
        int n = std::snprintf(buf, sizeof(buf), "%.*g", prec, d);
        if (prec == 17 || std::strtod(buf, nullptr) == d) return std::string(buf, n);
    }
    return std::string(buf);  // unreachable
}

}  // namespace resp
