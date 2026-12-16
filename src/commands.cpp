#include "commands.h"

#include <algorithm>
#include <cctype>
#include <limits>
#include <unordered_map>

#include "resp.h"

namespace {

using Argv = std::vector<std::string>;

// ---------------------------------------------------------------------------
// Reply helpers

void reply_wrongtype(std::string& out) {
    resp::error(out, "WRONGTYPE Operation against a key holding the wrong kind of value");
}
void reply_not_int(std::string& out) { resp::error(out, "ERR value is not an integer or out of range"); }
void reply_not_float(std::string& out) { resp::error(out, "ERR value is not a valid float"); }
void reply_syntax(std::string& out) { resp::error(out, "ERR syntax error"); }
void reply_arity(std::string& out, const std::string& name) {
    std::string lower(name);
    for (auto& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    resp::error(out, "ERR wrong number of arguments for '" + lower + "' command");
}

bool eq_nocase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++) {
        if (std::toupper(static_cast<unsigned char>(a[i])) != std::toupper(static_cast<unsigned char>(b[i])))
            return false;
    }
    return true;
}

std::string to_upper(std::string_view s) {
    std::string r(s);
    for (auto& c : r) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return r;
}

// Clamp Redis-style [start, stop] indices (negative = from the end) to a
// container of `len` items. Returns false if the range is empty.
bool normalize_range(int64_t& start, int64_t& stop, int64_t len) {
    if (start < 0) start += len;
    if (stop < 0) stop += len;
    if (start < 0) start = 0;
    if (start > stop || start >= len) return false;
    if (stop >= len) stop = len - 1;
    return true;
}

// Optional COUNT argument shared by LPOP/RPOP/SPOP/ZPOPMIN.
// Returns false (after replying with an error) if it is malformed.
bool parse_count(CommandContext& ctx, size_t idx, int64_t& count) {
    if (!resp::parse_int64(ctx.argv[idx], count) || count < 0) {
        resp::error(ctx.out, "ERR value is out of range, must be positive");
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Connection / server

void cmd_ping(CommandContext& ctx) {
    if (ctx.argv.size() > 2) return reply_arity(ctx.out, "ping");
    if (ctx.argv.size() == 2) return resp::bulk(ctx.out, ctx.argv[1]);
    resp::simple(ctx.out, "PONG");
}

void cmd_echo(CommandContext& ctx) { resp::bulk(ctx.out, ctx.argv[1]); }

void cmd_quit(CommandContext& ctx) {
    resp::ok(ctx.out);
    ctx.close_after_reply = true;
}

void cmd_select(CommandContext& ctx) {
    if (ctx.argv[1] != "0") return resp::error(ctx.out, "ERR DB index is out of range");
    resp::ok(ctx.out);
}

void cmd_command(CommandContext& ctx) {
    if (ctx.argv.size() >= 2 && eq_nocase(ctx.argv[1], "COUNT")) {
        return resp::integer(ctx.out, static_cast<int64_t>(command_count()));
    }
    // COMMAND / COMMAND DOCS: an empty reply is enough for redis-cli and redis-benchmark.
    resp::array_header(ctx.out, 0);
}

void cmd_config(CommandContext& ctx) {
    const auto& sub = ctx.argv[1];
    if (eq_nocase(sub, "GET")) {
        if (ctx.argv.size() < 3) return reply_arity(ctx.out, "config|get");
        std::vector<std::pair<std::string, std::string>> matches;
        if (ctx.server) {
            for (const auto& kv : ctx.server->config()) {
                for (size_t i = 2; i < ctx.argv.size(); i++) {
                    if (glob_match(ctx.argv[i], kv.first, true)) {
                        matches.push_back(kv);
                        break;
                    }
                }
            }
        }
        resp::array_header(ctx.out, matches.size() * 2);
        for (const auto& [k, v] : matches) {
            resp::bulk(ctx.out, k);
            resp::bulk(ctx.out, v);
        }
        return;
    }
    if (eq_nocase(sub, "SET") || eq_nocase(sub, "RESETSTAT")) {
        // Accepted for client compatibility; runtime reconfiguration is not supported.
        return resp::ok(ctx.out);
    }
    resp::error(ctx.out, "ERR unknown subcommand '" + sub + "'");
}

void cmd_info(CommandContext& ctx) {
    resp::bulk(ctx.out, ctx.server ? ctx.server->info() : std::string());
}

void cmd_dbsize(CommandContext& ctx) { resp::integer(ctx.out, static_cast<int64_t>(ctx.db.size())); }

void cmd_flushall(CommandContext& ctx) {
    ctx.db.clear();
    ctx.dirty++;
    resp::ok(ctx.out);
}

void cmd_bgrewriteaof(CommandContext& ctx) {
    std::string err;
    if (!ctx.server) return resp::error(ctx.out, "ERR not available");
    if (!ctx.server->bgrewriteaof(err)) return resp::error(ctx.out, err);
    resp::simple(ctx.out, "Background append only file rewriting started");
}

// ---------------------------------------------------------------------------
// Generic key commands

void cmd_del(CommandContext& ctx) {
    int64_t removed = 0;
    for (size_t i = 1; i < ctx.argv.size(); i++) removed += ctx.db.remove(ctx.argv[i]);
    ctx.dirty += static_cast<int>(removed);
    resp::integer(ctx.out, removed);
}

void cmd_exists(CommandContext& ctx) {
    int64_t n = 0;
    for (size_t i = 1; i < ctx.argv.size(); i++) n += ctx.db.lookup(ctx.argv[i]) != nullptr;
    resp::integer(ctx.out, n);
}

void cmd_type(CommandContext& ctx) {
    Object* obj = ctx.db.lookup(ctx.argv[1]);
    resp::simple(ctx.out, obj ? type_name(*obj) : "none");
}

void cmd_keys(CommandContext& ctx) {
    std::vector<const std::string*> keys;
    ctx.db.for_each([&](const std::string& key, const Object&, int64_t) {
        if (glob_match(ctx.argv[1], key)) keys.push_back(&key);
    });
    resp::array_header(ctx.out, keys.size());
    for (const auto* k : keys) resp::bulk(ctx.out, *k);
}

// EXPIRE / PEXPIRE / EXPIREAT / PEXPIREAT. Always logged to the AOF as an
// absolute PEXPIREAT so replaying it later yields the same deadline.
void expire_generic(CommandContext& ctx, bool absolute, int64_t unit_ms) {
    const auto& key = ctx.argv[1];
    int64_t v, when;
    if (!resp::parse_int64(ctx.argv[2], v)) return reply_not_int(ctx.out);
    int64_t now = now_ms();
    if (__builtin_mul_overflow(v, unit_ms, &when) ||
        (!absolute && __builtin_add_overflow(when, now, &when))) {
        return resp::error(ctx.out, "ERR invalid expire time in '" + to_upper(ctx.argv[0]) + "' command");
    }
    if (!ctx.db.lookup(key)) return resp::integer(ctx.out, 0);

    // A deadline in the past deletes the key now. While loading the AOF we
    // keep it instead (see Db::set_loading); it is expired once loading ends.
    if (when <= now && ctx.server) {
        ctx.db.remove(key);
        ctx.propagate.push_back({"DEL", key});
    } else {
        ctx.db.set_expire(key, when);
        ctx.propagate.push_back({"PEXPIREAT", key, std::to_string(when)});
    }
    ctx.dirty++;
    resp::integer(ctx.out, 1);
}

void cmd_expire(CommandContext& ctx) { expire_generic(ctx, false, 1000); }
void cmd_pexpire(CommandContext& ctx) { expire_generic(ctx, false, 1); }
void cmd_expireat(CommandContext& ctx) { expire_generic(ctx, true, 1000); }
void cmd_pexpireat(CommandContext& ctx) { expire_generic(ctx, true, 1); }

void ttl_generic(CommandContext& ctx, bool ms) {
    if (!ctx.db.lookup(ctx.argv[1])) return resp::integer(ctx.out, -2);
    int64_t when = ctx.db.get_expire(ctx.argv[1]);
    if (when == -1) return resp::integer(ctx.out, -1);
    int64_t left = std::max<int64_t>(0, when - now_ms());
    resp::integer(ctx.out, ms ? left : (left + 500) / 1000);
}

void cmd_ttl(CommandContext& ctx) { ttl_generic(ctx, false); }
void cmd_pttl(CommandContext& ctx) { ttl_generic(ctx, true); }

void cmd_persist(CommandContext& ctx) {
    bool removed = ctx.db.persist(ctx.argv[1]);
    ctx.dirty += removed;
    resp::integer(ctx.out, removed);
}

// ---------------------------------------------------------------------------
// Strings

// SET key value [NX|XX] [GET] [EX s|PX ms|EXAT s|PXAT ms|KEEPTTL]
void cmd_set(CommandContext& ctx) {
    const Argv& a = ctx.argv;
    bool nx = false, xx = false, get = false, keepttl = false;
    int64_t when = -1;  // absolute expiry, -1 = none

    for (size_t i = 3; i < a.size(); i++) {
        const auto& opt = a[i];
        bool has_next = i + 1 < a.size();
        if (eq_nocase(opt, "NX") && !xx) {
            nx = true;
        } else if (eq_nocase(opt, "XX") && !nx) {
            xx = true;
        } else if (eq_nocase(opt, "GET")) {
            get = true;
        } else if (eq_nocase(opt, "KEEPTTL") && when == -1) {
            keepttl = true;
        } else if ((eq_nocase(opt, "EX") || eq_nocase(opt, "PX") || eq_nocase(opt, "EXAT") ||
                    eq_nocase(opt, "PXAT")) &&
                   has_next && !keepttl && when == -1) {
            int64_t v;
            if (!resp::parse_int64(a[++i], v)) return reply_not_int(ctx.out);
            bool seconds = eq_nocase(opt, "EX") || eq_nocase(opt, "EXAT");
            bool relative = eq_nocase(opt, "EX") || eq_nocase(opt, "PX");
            if (v <= 0 || __builtin_mul_overflow(v, seconds ? 1000 : 1, &when) ||
                (relative && __builtin_add_overflow(when, now_ms(), &when))) {
                return resp::error(ctx.out, "ERR invalid expire time in 'set' command");
            }
        } else {
            return reply_syntax(ctx.out);
        }
    }

    const auto& key = a[1];
    Object* existing = ctx.db.lookup(key);
    std::string old;
    bool had_old = false;
    if (get && existing) {
        auto* s = std::get_if<std::string>(existing);
        if (!s) return reply_wrongtype(ctx.out);
        old = *s;
        had_old = true;
    }

    if ((nx && existing) || (xx && !existing)) {
        // Condition not met: nothing is written.
        if (get && had_old) return resp::bulk(ctx.out, old);
        return resp::null_bulk(ctx.out);
    }

    ctx.db.set_string(key, a[2], keepttl);
    if (when != -1) ctx.db.set_expire(key, when);
    ctx.dirty++;

    // Log a normalized, deterministic form.
    if (when != -1) {
        ctx.propagate.push_back({"SET", key, a[2], "PXAT", std::to_string(when)});
    } else if (keepttl) {
        ctx.propagate.push_back({"SET", key, a[2], "KEEPTTL"});
    } else {
        ctx.propagate.push_back({"SET", key, a[2]});
    }

    if (!get) return resp::ok(ctx.out);
    if (had_old) return resp::bulk(ctx.out, old);
    resp::null_bulk(ctx.out);
}

void cmd_get(CommandContext& ctx) {
    bool wrong;
    auto* s = ctx.db.get<std::string>(ctx.argv[1], wrong);
    if (wrong) return reply_wrongtype(ctx.out);
    if (!s) return resp::null_bulk(ctx.out);
    resp::bulk(ctx.out, *s);
}

void cmd_mset(CommandContext& ctx) {
    if (ctx.argv.size() % 2 == 0) return reply_arity(ctx.out, "mset");
    for (size_t i = 1; i < ctx.argv.size(); i += 2) ctx.db.set_string(ctx.argv[i], ctx.argv[i + 1]);
    ctx.dirty++;
    resp::ok(ctx.out);
}

void cmd_mget(CommandContext& ctx) {
    resp::array_header(ctx.out, ctx.argv.size() - 1);
    for (size_t i = 1; i < ctx.argv.size(); i++) {
        bool wrong;
        auto* s = ctx.db.get<std::string>(ctx.argv[i], wrong);
        if (s) {
            resp::bulk(ctx.out, *s);
        } else {
            resp::null_bulk(ctx.out);  // missing or wrong type
        }
    }
}

void incr_generic(CommandContext& ctx, int64_t delta) {
    bool wrong;
    auto* s = ctx.db.get<std::string>(ctx.argv[1], wrong);
    if (wrong) return reply_wrongtype(ctx.out);
    int64_t cur = 0, result;
    if (s && !resp::parse_int64(*s, cur)) return reply_not_int(ctx.out);
    if (__builtin_add_overflow(cur, delta, &result)) {
        return resp::error(ctx.out, "ERR increment or decrement would overflow");
    }
    if (s) {
        *s = std::to_string(result);  // in place: keeps any TTL, like Redis
    } else {
        ctx.db.set_string(ctx.argv[1], std::to_string(result));
    }
    ctx.dirty++;
    resp::integer(ctx.out, result);
}

void cmd_incr(CommandContext& ctx) { incr_generic(ctx, 1); }
void cmd_decr(CommandContext& ctx) { incr_generic(ctx, -1); }

void cmd_incrby(CommandContext& ctx) {
    int64_t d;
    if (!resp::parse_int64(ctx.argv[2], d)) return reply_not_int(ctx.out);
    incr_generic(ctx, d);
}

void cmd_decrby(CommandContext& ctx) {
    int64_t d;
    if (!resp::parse_int64(ctx.argv[2], d)) return reply_not_int(ctx.out);
    if (d == std::numeric_limits<int64_t>::min()) {
        return resp::error(ctx.out, "ERR decrement would overflow");
    }
    incr_generic(ctx, -d);
}

// ---------------------------------------------------------------------------
// Hashes

void cmd_hset(CommandContext& ctx) {
    if (ctx.argv.size() % 2 != 0) return reply_arity(ctx.out, "hset");
    bool wrong;
    auto* h = ctx.db.get_or_create<Hash>(ctx.argv[1], wrong);
    if (wrong) return reply_wrongtype(ctx.out);
    int64_t added = 0;
    for (size_t i = 2; i < ctx.argv.size(); i += 2) {
        auto [it, inserted] = h->insert_or_assign(ctx.argv[i], ctx.argv[i + 1]);
        added += inserted;
    }
    ctx.dirty++;
    resp::integer(ctx.out, added);
}

void cmd_hget(CommandContext& ctx) {
    bool wrong;
    auto* h = ctx.db.get<Hash>(ctx.argv[1], wrong);
    if (wrong) return reply_wrongtype(ctx.out);
    if (!h) return resp::null_bulk(ctx.out);
    auto it = h->find(ctx.argv[2]);
    if (it == h->end()) return resp::null_bulk(ctx.out);
    resp::bulk(ctx.out, it->second);
}

void cmd_hdel(CommandContext& ctx) {
    bool wrong;
    auto* h = ctx.db.get<Hash>(ctx.argv[1], wrong);
    if (wrong) return reply_wrongtype(ctx.out);
    int64_t removed = 0;
    if (h) {
        for (size_t i = 2; i < ctx.argv.size(); i++) removed += h->erase(ctx.argv[i]);
        ctx.db.remove_if_empty(ctx.argv[1]);
    }
    ctx.dirty += static_cast<int>(removed);
    resp::integer(ctx.out, removed);
}

void cmd_hgetall(CommandContext& ctx) {
    bool wrong;
    auto* h = ctx.db.get<Hash>(ctx.argv[1], wrong);
    if (wrong) return reply_wrongtype(ctx.out);
    if (!h) return resp::array_header(ctx.out, 0);
    resp::array_header(ctx.out, h->size() * 2);
    for (const auto& [f, v] : *h) {
        resp::bulk(ctx.out, f);
        resp::bulk(ctx.out, v);
    }
}

void cmd_hlen(CommandContext& ctx) {
    bool wrong;
    auto* h = ctx.db.get<Hash>(ctx.argv[1], wrong);
    if (wrong) return reply_wrongtype(ctx.out);
    resp::integer(ctx.out, h ? static_cast<int64_t>(h->size()) : 0);
}

void cmd_hexists(CommandContext& ctx) {
    bool wrong;
    auto* h = ctx.db.get<Hash>(ctx.argv[1], wrong);
    if (wrong) return reply_wrongtype(ctx.out);
    resp::integer(ctx.out, h && h->count(ctx.argv[2]) ? 1 : 0);
}

// ---------------------------------------------------------------------------
// Lists

void push_generic(CommandContext& ctx, bool left) {
    bool wrong;
    auto* l = ctx.db.get_or_create<List>(ctx.argv[1], wrong);
    if (wrong) return reply_wrongtype(ctx.out);
    for (size_t i = 2; i < ctx.argv.size(); i++) {
        if (left) {
            l->push_front(ctx.argv[i]);
        } else {
            l->push_back(ctx.argv[i]);
        }
    }
    ctx.dirty++;
    resp::integer(ctx.out, static_cast<int64_t>(l->size()));
}

void cmd_lpush(CommandContext& ctx) { push_generic(ctx, true); }
void cmd_rpush(CommandContext& ctx) { push_generic(ctx, false); }

void pop_generic(CommandContext& ctx, bool left) {
    if (ctx.argv.size() > 3) return reply_syntax(ctx.out);
    bool has_count = ctx.argv.size() == 3;
    int64_t count = 1;
    if (has_count && !parse_count(ctx, 2, count)) return;

    bool wrong;
    auto* l = ctx.db.get<List>(ctx.argv[1], wrong);
    if (wrong) return reply_wrongtype(ctx.out);
    if (!l) return has_count ? resp::null_array(ctx.out) : resp::null_bulk(ctx.out);

    size_t n = std::min<size_t>(static_cast<size_t>(count), l->size());
    if (has_count) resp::array_header(ctx.out, n);
    for (size_t i = 0; i < n; i++) {
        if (left) {
            resp::bulk(ctx.out, l->front());
            l->pop_front();
        } else {
            resp::bulk(ctx.out, l->back());
            l->pop_back();
        }
    }
    if (n > 0) ctx.dirty++;
    ctx.db.remove_if_empty(ctx.argv[1]);
}

void cmd_lpop(CommandContext& ctx) { pop_generic(ctx, true); }
void cmd_rpop(CommandContext& ctx) { pop_generic(ctx, false); }

void cmd_llen(CommandContext& ctx) {
    bool wrong;
    auto* l = ctx.db.get<List>(ctx.argv[1], wrong);
    if (wrong) return reply_wrongtype(ctx.out);
    resp::integer(ctx.out, l ? static_cast<int64_t>(l->size()) : 0);
}

void cmd_lrange(CommandContext& ctx) {
    int64_t start, stop;
    if (!resp::parse_int64(ctx.argv[2], start) || !resp::parse_int64(ctx.argv[3], stop)) {
        return reply_not_int(ctx.out);
    }
    bool wrong;
    auto* l = ctx.db.get<List>(ctx.argv[1], wrong);
    if (wrong) return reply_wrongtype(ctx.out);
    if (!l || !normalize_range(start, stop, static_cast<int64_t>(l->size()))) {
        return resp::array_header(ctx.out, 0);
    }
    resp::array_header(ctx.out, static_cast<size_t>(stop - start + 1));
    for (int64_t i = start; i <= stop; i++) resp::bulk(ctx.out, (*l)[static_cast<size_t>(i)]);
}

// ---------------------------------------------------------------------------
// Sets

void cmd_sadd(CommandContext& ctx) {
    bool wrong;
    auto* s = ctx.db.get_or_create<Set>(ctx.argv[1], wrong);
    if (wrong) return reply_wrongtype(ctx.out);
    int64_t added = 0;
    for (size_t i = 2; i < ctx.argv.size(); i++) added += s->insert(ctx.argv[i]).second;
    ctx.dirty += static_cast<int>(added);
    resp::integer(ctx.out, added);
}

void cmd_srem(CommandContext& ctx) {
    bool wrong;
    auto* s = ctx.db.get<Set>(ctx.argv[1], wrong);
    if (wrong) return reply_wrongtype(ctx.out);
    int64_t removed = 0;
    if (s) {
        for (size_t i = 2; i < ctx.argv.size(); i++) removed += s->erase(ctx.argv[i]);
        ctx.db.remove_if_empty(ctx.argv[1]);
    }
    ctx.dirty += static_cast<int>(removed);
    resp::integer(ctx.out, removed);
}

void cmd_smembers(CommandContext& ctx) {
    bool wrong;
    auto* s = ctx.db.get<Set>(ctx.argv[1], wrong);
    if (wrong) return reply_wrongtype(ctx.out);
    if (!s) return resp::array_header(ctx.out, 0);
    resp::array_header(ctx.out, s->size());
    for (const auto& m : *s) resp::bulk(ctx.out, m);
}

void cmd_sismember(CommandContext& ctx) {
    bool wrong;
    auto* s = ctx.db.get<Set>(ctx.argv[1], wrong);
    if (wrong) return reply_wrongtype(ctx.out);
    resp::integer(ctx.out, s && s->count(ctx.argv[2]) ? 1 : 0);
}

void cmd_scard(CommandContext& ctx) {
    bool wrong;
    auto* s = ctx.db.get<Set>(ctx.argv[1], wrong);
    if (wrong) return reply_wrongtype(ctx.out);
    resp::integer(ctx.out, s ? static_cast<int64_t>(s->size()) : 0);
}

// SPOP is random, so it is logged as an SREM of the members actually popped.
void cmd_spop(CommandContext& ctx) {
    if (ctx.argv.size() > 3) return reply_syntax(ctx.out);
    bool has_count = ctx.argv.size() == 3;
    int64_t count = 1;
    if (has_count && !parse_count(ctx, 2, count)) return;

    bool wrong;
    auto* s = ctx.db.get<Set>(ctx.argv[1], wrong);
    if (wrong) return reply_wrongtype(ctx.out);
    if (!s) return has_count ? resp::array_header(ctx.out, 0) : resp::null_bulk(ctx.out);

    size_t n = std::min<size_t>(static_cast<size_t>(count), s->size());
    Argv srem = {"SREM", ctx.argv[1]};
    if (has_count) resp::array_header(ctx.out, n);
    for (size_t i = 0; i < n; i++) {
        std::string member = random_element(*s, ctx.db.rng());
        s->erase(member);
        resp::bulk(ctx.out, member);
        srem.push_back(std::move(member));
    }
    ctx.db.remove_if_empty(ctx.argv[1]);
    if (n > 0) {
        ctx.dirty++;
        ctx.propagate.push_back(std::move(srem));
    }
}

// ---------------------------------------------------------------------------
// Sorted sets

// ZADD key [NX|XX] [GT|LT] [CH] score member [score member ...]
void cmd_zadd(CommandContext& ctx) {
    const Argv& a = ctx.argv;
    bool nx = false, xx = false, gt = false, lt = false, ch = false;
    size_t i = 2;
    for (; i < a.size(); i++) {
        if (eq_nocase(a[i], "NX")) nx = true;
        else if (eq_nocase(a[i], "XX")) xx = true;
        else if (eq_nocase(a[i], "GT")) gt = true;
        else if (eq_nocase(a[i], "LT")) lt = true;
        else if (eq_nocase(a[i], "CH")) ch = true;
        else break;
    }
    size_t pairs_start = i;
    if (pairs_start >= a.size() || (a.size() - pairs_start) % 2 != 0) return reply_syntax(ctx.out);
    if (nx && xx) return resp::error(ctx.out, "ERR XX and NX options at the same time are not compatible");
    if ((gt && lt) || ((gt || lt) && nx)) {
        return resp::error(ctx.out, "ERR GT, LT, and/or NX options at the same time are not compatible");
    }

    // Validate every score before touching the set, so a bad input changes nothing.
    std::vector<double> scores;
    for (i = pairs_start; i < a.size(); i += 2) {
        double d;
        if (!resp::parse_double(a[i], d)) return reply_not_float(ctx.out);
        scores.push_back(d);
    }

    bool wrong;
    ZSet* z = ctx.db.get<ZSet>(a[1], wrong);
    if (wrong) return reply_wrongtype(ctx.out);
    if (!z) {
        if (xx) return resp::integer(ctx.out, 0);  // XX never creates keys
        z = ctx.db.get_or_create<ZSet>(a[1], wrong);
    }

    int64_t added = 0, changed = 0;
    for (size_t p = 0; p < scores.size(); p++) {
        const std::string& member = a[pairs_start + 2 * p + 1];
        double score = scores[p];
        auto it = z->dict.find(member);
        if (it != z->dict.end()) {
            if (nx) continue;
            double old = it->second;
            if ((gt && score <= old) || (lt && score >= old) || score == old) continue;
            z->insert(member, score);
            changed++;
        } else {
            if (xx) continue;
            z->insert(member, score);
            added++;
        }
    }
    ctx.db.remove_if_empty(a[1]);
    ctx.dirty += static_cast<int>(added + changed);
    resp::integer(ctx.out, ch ? added + changed : added);
}

void cmd_zrem(CommandContext& ctx) {
    bool wrong;
    auto* z = ctx.db.get<ZSet>(ctx.argv[1], wrong);
    if (wrong) return reply_wrongtype(ctx.out);
    int64_t removed = 0;
    if (z) {
        for (size_t i = 2; i < ctx.argv.size(); i++) removed += z->erase(ctx.argv[i]);
        ctx.db.remove_if_empty(ctx.argv[1]);
    }
    ctx.dirty += static_cast<int>(removed);
    resp::integer(ctx.out, removed);
}

void cmd_zscore(CommandContext& ctx) {
    bool wrong;
    auto* z = ctx.db.get<ZSet>(ctx.argv[1], wrong);
    if (wrong) return reply_wrongtype(ctx.out);
    if (!z) return resp::null_bulk(ctx.out);
    auto it = z->dict.find(ctx.argv[2]);
    if (it == z->dict.end()) return resp::null_bulk(ctx.out);
    resp::bulk(ctx.out, resp::format_double(it->second));
}

void cmd_zcard(CommandContext& ctx) {
    bool wrong;
    auto* z = ctx.db.get<ZSet>(ctx.argv[1], wrong);
    if (wrong) return reply_wrongtype(ctx.out);
    resp::integer(ctx.out, z ? static_cast<int64_t>(z->size()) : 0);
}

// ZRANGE key start stop [WITHSCORES]  (by rank)
void cmd_zrange(CommandContext& ctx) {
    bool withscores = false;
    if (ctx.argv.size() == 5) {
        if (!eq_nocase(ctx.argv[4], "WITHSCORES")) return reply_syntax(ctx.out);
        withscores = true;
    } else if (ctx.argv.size() != 4) {
        return reply_syntax(ctx.out);
    }
    int64_t start, stop;
    if (!resp::parse_int64(ctx.argv[2], start) || !resp::parse_int64(ctx.argv[3], stop)) {
        return reply_not_int(ctx.out);
    }
    bool wrong;
    auto* z = ctx.db.get<ZSet>(ctx.argv[1], wrong);
    if (wrong) return reply_wrongtype(ctx.out);
    if (!z || !normalize_range(start, stop, static_cast<int64_t>(z->size()))) {
        return resp::array_header(ctx.out, 0);
    }
    size_t n = static_cast<size_t>(stop - start + 1);
    resp::array_header(ctx.out, withscores ? n * 2 : n);
    auto it = z->index.begin();
    std::advance(it, start);
    for (size_t k = 0; k < n; k++, ++it) {
        resp::bulk(ctx.out, it->second);
        if (withscores) resp::bulk(ctx.out, resp::format_double(it->first));
    }
}

void cmd_zpopmin(CommandContext& ctx) {
    if (ctx.argv.size() > 3) return reply_syntax(ctx.out);
    int64_t count = 1;
    if (ctx.argv.size() == 3 && !parse_count(ctx, 2, count)) return;

    bool wrong;
    auto* z = ctx.db.get<ZSet>(ctx.argv[1], wrong);
    if (wrong) return reply_wrongtype(ctx.out);
    if (!z) return resp::array_header(ctx.out, 0);

    size_t n = std::min<size_t>(static_cast<size_t>(count), z->size());
    resp::array_header(ctx.out, n * 2);
    for (size_t i = 0; i < n; i++) {
        auto it = z->index.begin();  // lowest (score, member): O(1) to find, O(log n) to erase
        std::string member = it->second;
        resp::bulk(ctx.out, member);
        resp::bulk(ctx.out, resp::format_double(it->first));
        z->erase(member);
    }
    if (n > 0) ctx.dirty++;
    ctx.db.remove_if_empty(ctx.argv[1]);
}

// ---------------------------------------------------------------------------
// Command table

const Command kCommands[] = {
    // Connection / server
    {"PING", -1, 0, cmd_ping},
    {"ECHO", 2, 0, cmd_echo},
    {"QUIT", -1, 0, cmd_quit},
    {"SELECT", 2, 0, cmd_select},
    {"COMMAND", -1, 0, cmd_command},
    {"CONFIG", -2, 0, cmd_config},
    {"INFO", -1, 0, cmd_info},
    {"DBSIZE", 1, 0, cmd_dbsize},
    {"FLUSHALL", -1, kCmdWrite, cmd_flushall},
    {"BGREWRITEAOF", 1, 0, cmd_bgrewriteaof},
    // Keys
    {"DEL", -2, kCmdWrite, cmd_del},
    {"EXISTS", -2, 0, cmd_exists},
    {"TYPE", 2, 0, cmd_type},
    {"KEYS", 2, 0, cmd_keys},
    {"EXPIRE", 3, kCmdWrite, cmd_expire},
    {"PEXPIRE", 3, kCmdWrite, cmd_pexpire},
    {"EXPIREAT", 3, kCmdWrite, cmd_expireat},
    {"PEXPIREAT", 3, kCmdWrite, cmd_pexpireat},
    {"TTL", 2, 0, cmd_ttl},
    {"PTTL", 2, 0, cmd_pttl},
    {"PERSIST", 2, kCmdWrite, cmd_persist},
    // Strings
    {"SET", -3, kCmdWrite, cmd_set},
    {"GET", 2, 0, cmd_get},
    {"MSET", -3, kCmdWrite, cmd_mset},
    {"MGET", -2, 0, cmd_mget},
    {"INCR", 2, kCmdWrite, cmd_incr},
    {"DECR", 2, kCmdWrite, cmd_decr},
    {"INCRBY", 3, kCmdWrite, cmd_incrby},
    {"DECRBY", 3, kCmdWrite, cmd_decrby},
    // Hashes
    {"HSET", -4, kCmdWrite, cmd_hset},
    {"HGET", 3, 0, cmd_hget},
    {"HDEL", -3, kCmdWrite, cmd_hdel},
    {"HGETALL", 2, 0, cmd_hgetall},
    {"HLEN", 2, 0, cmd_hlen},
    {"HEXISTS", 3, 0, cmd_hexists},
    // Lists
    {"LPUSH", -3, kCmdWrite, cmd_lpush},
    {"RPUSH", -3, kCmdWrite, cmd_rpush},
    {"LPOP", -2, kCmdWrite, cmd_lpop},
    {"RPOP", -2, kCmdWrite, cmd_rpop},
    {"LLEN", 2, 0, cmd_llen},
    {"LRANGE", 4, 0, cmd_lrange},
    // Sets
    {"SADD", -3, kCmdWrite, cmd_sadd},
    {"SREM", -3, kCmdWrite, cmd_srem},
    {"SMEMBERS", 2, 0, cmd_smembers},
    {"SISMEMBER", 3, 0, cmd_sismember},
    {"SCARD", 2, 0, cmd_scard},
    {"SPOP", -2, kCmdWrite, cmd_spop},
    // Sorted sets
    {"ZADD", -4, kCmdWrite, cmd_zadd},
    {"ZREM", -3, kCmdWrite, cmd_zrem},
    {"ZSCORE", 3, 0, cmd_zscore},
    {"ZCARD", 2, 0, cmd_zcard},
    {"ZRANGE", -4, 0, cmd_zrange},
    {"ZPOPMIN", -2, kCmdWrite, cmd_zpopmin},
};

const std::unordered_map<std::string, const Command*>& command_table() {
    static const auto table = [] {
        std::unordered_map<std::string, const Command*> t;
        for (const auto& c : kCommands) t.emplace(c.name, &c);
        return t;
    }();
    return table;
}

// Match one pattern token (?, [set], \x or a literal) at p[pi] against ch.
// On success, `next` is the index just past the token.
bool match_token(std::string_view p, size_t pi, char ch, bool nocase, size_t& next) {
    auto fold = [nocase](char c) {
        return nocase ? static_cast<char>(std::tolower(static_cast<unsigned char>(c))) : c;
    };
    ch = fold(ch);
    char c = p[pi];
    if (c == '?') {
        next = pi + 1;
        return true;
    }
    if (c == '[') {
        size_t j = pi + 1;
        bool negate = j < p.size() && p[j] == '^';
        if (negate) j++;
        bool matched = false;
        while (j < p.size() && p[j] != ']') {
            if (p[j] == '\\' && j + 1 < p.size()) {
                if (fold(p[j + 1]) == ch) matched = true;
                j += 2;
            } else if (j + 2 < p.size() && p[j + 1] == '-' && p[j + 2] != ']') {
                char lo = fold(p[j]), hi = fold(p[j + 2]);
                if (lo > hi) std::swap(lo, hi);
                if (ch >= lo && ch <= hi) matched = true;
                j += 3;
            } else {
                if (fold(p[j]) == ch) matched = true;
                j++;
            }
        }
        next = j < p.size() ? j + 1 : j;  // tolerate a missing ']'
        return matched != negate;
    }
    if (c == '\\' && pi + 1 < p.size()) {
        next = pi + 2;
        return fold(p[pi + 1]) == ch;
    }
    next = pi + 1;
    return fold(c) == ch;
}

}  // namespace

// Iterative matcher with single-point backtracking for '*': O(len(p) * len(s))
// worst case, so hostile patterns like "a*a*a*a*b" cannot blow up.
bool glob_match(std::string_view p, std::string_view s, bool nocase) {
    size_t pi = 0, si = 0;
    size_t star_p = std::string_view::npos, star_s = 0;
    while (si < s.size()) {
        if (pi < p.size() && p[pi] == '*') {
            star_p = pi++;
            star_s = si;
            continue;
        }
        size_t next;
        if (pi < p.size() && match_token(p, pi, s[si], nocase, next)) {
            pi = next;
            si++;
            continue;
        }
        if (star_p != std::string_view::npos) {
            pi = star_p + 1;
            si = ++star_s;
            continue;
        }
        return false;
    }
    while (pi < p.size() && p[pi] == '*') pi++;
    return pi == p.size();
}

size_t command_count() { return sizeof(kCommands) / sizeof(kCommands[0]); }

const Command* execute(CommandContext& ctx) {
    const auto& table = command_table();
    auto it = table.find(to_upper(ctx.argv[0]));
    if (it == table.end()) {
        std::string name = ctx.argv[0].substr(0, 128);
        resp::error(ctx.out, "ERR unknown command '" + name + "'");
        return nullptr;
    }
    const Command* cmd = it->second;
    int argc = static_cast<int>(ctx.argv.size());
    if ((cmd->arity > 0 && argc != cmd->arity) || (cmd->arity < 0 && argc < -cmd->arity)) {
        reply_arity(ctx.out, cmd->name);
        return nullptr;
    }
    cmd->fn(ctx);
    return cmd;
}
