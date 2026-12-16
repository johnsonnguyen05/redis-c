// Command table and dispatch.
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "db.h"

// What commands need from the server beyond the keyspace. Kept as an
// interface so commands.cpp does not depend on the networking code.
class ServerApi {
public:
    virtual ~ServerApi() = default;
    virtual std::string info() = 0;
    virtual bool bgrewriteaof(std::string& err) = 0;
    virtual std::vector<std::pair<std::string, std::string>> config() = 0;
};

struct CommandContext {
    CommandContext(Db& d, const std::vector<std::string>& args, std::string& reply, ServerApi* srv)
        : db(d), argv(args), out(reply), server(srv) {}

    Db& db;
    const std::vector<std::string>& argv;
    std::string& out;           // the reply is appended here
    ServerApi* server;          // nullptr while replaying the AOF

    int dirty = 0;              // handlers bump this when they change the dataset
    // If non-empty, these commands go to the AOF instead of argv. Used to turn
    // non-deterministic or relative commands into deterministic ones
    // (e.g. EXPIRE -> PEXPIREAT, SPOP -> SREM).
    std::vector<std::vector<std::string>> propagate;
    bool close_after_reply = false;  // QUIT
};

using CommandFn = void (*)(CommandContext&);

enum CommandFlags : uint32_t {
    kCmdWrite = 1 << 0,  // may modify the dataset: logged to the AOF when dirty
};

struct Command {
    const char* name;
    int arity;           // >0: exact argc (including the name); <0: at least -arity
    uint32_t flags;
    CommandFn fn;
};

// Execute ctx.argv, appending exactly one reply to ctx.out. Returns the
// command that ran, or nullptr if it was unknown or had the wrong arity.
const Command* execute(CommandContext& ctx);

size_t command_count();

// Redis-style glob matching (*, ?, [abc], [^a-z], \x), used by KEYS and CONFIG GET.
bool glob_match(std::string_view pattern, std::string_view str, bool nocase = false);
