// The keyspace: one map from key to a typed value, plus key expiry.
//
// The server is single-threaded, so nothing here needs locking.
#pragma once

#include <cstdint>
#include <deque>
#include <iterator>
#include <random>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>

// Wall-clock time in milliseconds since the Unix epoch. Expiry deadlines are
// stored as absolute wall-clock times so they survive a restart via the AOF.
int64_t now_ms();

// Sorted set: a hash table for O(1) member -> score lookups, plus an ordered
// index of (score, member) for O(log n) insertion, removal and pop-min.
struct ZSet {
    std::unordered_map<std::string, double> dict;
    std::set<std::pair<double, std::string>> index;

    // Returns true if `member` was newly added (false if its score was updated).
    bool insert(const std::string& member, double score);
    bool erase(const std::string& member);
    size_t size() const { return dict.size(); }
};

using List = std::deque<std::string>;
using Set = std::unordered_set<std::string>;
using Hash = std::unordered_map<std::string, std::string>;
using Object = std::variant<std::string, List, Set, Hash, ZSet>;

const char* type_name(const Object& obj);

class Db {
public:
    Db();

    // Returns nullptr if the key does not exist (or has just expired).
    Object* lookup(const std::string& key);

    // Typed lookup. Sets `wrongtype` if the key holds a different type.
    template <class T>
    T* get(const std::string& key, bool& wrongtype) {
        wrongtype = false;
        Object* obj = lookup(key);
        if (!obj) return nullptr;
        T* typed = std::get_if<T>(obj);
        if (!typed) wrongtype = true;
        return typed;
    }

    // Like get(), but creates an empty value of type T if the key is missing.
    template <class T>
    T* get_or_create(const std::string& key, bool& wrongtype) {
        T* typed = get<T>(key, wrongtype);
        if (typed || wrongtype) return typed;
        auto it = data_.emplace(key, Object(std::in_place_type<T>)).first;
        return &std::get<T>(it->second);
    }

    // SET semantics: overwrite any existing value; clears the TTL unless keep_ttl.
    void set_string(const std::string& key, std::string value, bool keep_ttl = false);

    bool remove(const std::string& key);
    // Collections never exist empty: callers invoke this after removing elements.
    void remove_if_empty(const std::string& key);

    // Expiry, as absolute Unix milliseconds.
    bool set_expire(const std::string& key, int64_t when_ms);  // false if key missing
    bool persist(const std::string& key);                      // true if a TTL was removed
    int64_t get_expire(const std::string& key) const;          // -1 if none

    size_t size() const { return data_.size(); }
    size_t expires_size() const { return expires_.size(); }
    void clear();

    // Redis-style active expiry: sample random keys that have a TTL and delete
    // the expired ones; keep going while more than 25% of a sample was expired
    // and the time budget allows. Returns the number of keys deleted.
    size_t active_expire_cycle(int64_t budget_us);

    // While replaying the AOF, keys must not expire on access: wall-clock time
    // has moved on since the commands originally ran, and expiring a key in
    // the middle of replay would change the outcome of later commands.
    void set_loading(bool loading) { loading_ = loading; }

    // Visit every live (non-expired) key: f(key, object, expire_ms_or_-1).
    template <class F>
    void for_each(F&& f) const {
        int64_t now = now_ms();
        for (const auto& [key, obj] : data_) {
            int64_t when = get_expire(key);
            if (when != -1 && when <= now) continue;
            f(key, obj, when);
        }
    }

    std::mt19937_64& rng() { return rng_; }

private:
    bool expire_if_needed(const std::string& key);

    std::unordered_map<std::string, Object> data_;
    std::unordered_map<std::string, int64_t> expires_;
    bool loading_ = false;
    std::mt19937_64 rng_;
};

// Pick a uniformly random-ish element of an unordered container in O(1)
// expected time by probing random hash buckets (the same idea Redis uses).
// The container must not be empty.
template <class Container>
const typename Container::value_type& random_element(const Container& c, std::mt19937_64& rng) {
    std::uniform_int_distribution<size_t> pick_bucket(0, c.bucket_count() - 1);
    for (int attempt = 0; attempt < 64; attempt++) {
        size_t b = pick_bucket(rng);
        size_t n = c.bucket_size(b);
        if (n == 0) continue;
        auto it = c.begin(b);
        std::advance(it, std::uniform_int_distribution<size_t>(0, n - 1)(rng));
        return *it;
    }
    // Very sparse table: fall back to a linear walk.
    auto it = c.begin();
    std::advance(it, std::uniform_int_distribution<size_t>(0, c.size() - 1)(rng));
    return *it;
}
