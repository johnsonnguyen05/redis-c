// RESP (REdis Serialization Protocol) request parsing and reply encoding.
//
// The parser is incremental: it is fed whatever bytes have arrived on a
// socket so far, consumes as much as it can, and remembers where it stopped.
// This is what lets a single-threaded server handle thousands of clients
// whose requests arrive in arbitrary fragments, and many pipelined requests
// arriving in a single read.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace resp {

// Hard limits that protect the server from hostile or broken clients.
constexpr int64_t kMaxBulkLen = 512LL * 1024 * 1024;  // 512 MB, same as Redis
constexpr int64_t kMaxMultibulkLen = 1024 * 1024;     // max arguments per command
constexpr size_t kMaxInlineLen = 64 * 1024;           // max inline command / header line

class RequestParser {
public:
    enum class Status { Ok, Incomplete, Error };

    // Parse at most one command out of buf[0, len).
    //
    //   Ok         - a full command was parsed into argv; `consumed` bytes used.
    //                argv may be empty (e.g. a blank inline line); callers skip it.
    //   Incomplete - need more bytes. `consumed` bytes were used and their
    //                progress is kept inside the parser; pass the remaining bytes
    //                (plus new ones) on the next call.
    //   Error      - protocol violation; error() describes it. The connection
    //                should be closed after replying.
    Status parse(const char* buf, size_t len, size_t& consumed,
                 std::vector<std::string>& argv);

    const std::string& error() const { return error_; }

    // True if the parser holds partial state from an earlier Incomplete.
    bool mid_request() const { return multibulk_remaining_ > 0 || !argv_.empty(); }

private:
    Status parse_inline(const char* buf, size_t len, size_t& consumed,
                        std::vector<std::string>& argv);
    Status fail(std::string msg);
    void reset();

    int64_t multibulk_remaining_ = 0;  // >0 while inside a *N array
    int64_t bulk_len_ = -1;            // length of the next $ bulk, once its header is read
    std::vector<std::string> argv_;
    std::string error_;
};

// ---- Reply encoding: append RESP directly into a client's output buffer. ----

void simple(std::string& out, std::string_view s);   // +OK
void error(std::string& out, std::string_view s);    // -ERR ...
void integer(std::string& out, int64_t n);           // :42
void bulk(std::string& out, std::string_view s);     // $3\r\nfoo
void null_bulk(std::string& out);                    // $-1
void array_header(std::string& out, size_t n);       // *N
void null_array(std::string& out);                   // *-1

inline void ok(std::string& out) { out.append("+OK\r\n", 5); }

// Encode a command as a RESP array of bulk strings (used for the AOF).
void command(std::string& out, const std::vector<std::string>& argv);

// Strict integer / float parsing, matching Redis's rules (no whitespace,
// no trailing garbage, overflow is an error).
bool parse_int64(std::string_view s, int64_t& out);
bool parse_double(std::string_view s, double& out);

// Shortest decimal text that round-trips back to exactly `d`.
std::string format_double(double d);

}  // namespace resp
