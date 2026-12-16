#include "db.h"

#include <chrono>
#include <type_traits>

int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

// ---------------------------------------------------------------------------
// ZSet

bool ZSet::insert(const std::string& member, double score) {
    auto it = dict.find(member);
    if (it != dict.end()) {
        if (it->second != score) {
            index.erase({it->second, member});
            index.emplace(score, member);
            it->second = score;
        }
        return false;
    }
    dict.emplace(member, score);
    index.emplace(score, member);
    return true;
}

bool ZSet::erase(const std::string& member) {
    auto it = dict.find(member);
    if (it == dict.end()) return false;
    index.erase({it->second, member});
    dict.erase(it);
    return true;
}

// ---------------------------------------------------------------------------
// Db

const char* type_name(const Object& obj) {
    switch (obj.index()) {
        case 0: return "string";
        case 1: return "list";
        case 2: return "set";
        case 3: return "hash";
        case 4: return "zset";
    }
    return "none";
}

Db::Db() : rng_(std::random_device{}()) {}

bool Db::expire_if_needed(const std::string& key) {
    if (loading_ || expires_.empty()) return false;
    auto it = expires_.find(key);
    if (it == expires_.end() || it->second > now_ms()) return false;
    expires_.erase(it);
    data_.erase(key);
    return true;
}

Object* Db::lookup(const std::string& key) {
    if (expire_if_needed(key)) return nullptr;  // lazy expiry
    auto it = data_.find(key);
    return it == data_.end() ? nullptr : &it->second;
}

void Db::set_string(const std::string& key, std::string value, bool keep_ttl) {
    auto it = data_.find(key);
    if (it == data_.end()) {
        data_.emplace(key, Object(std::in_place_type<std::string>, std::move(value)));
    } else {
        it->second = std::move(value);
    }
    if (!keep_ttl) expires_.erase(key);
}

bool Db::remove(const std::string& key) {
    if (expire_if_needed(key)) return false;
    if (data_.erase(key) == 0) return false;
    expires_.erase(key);
    return true;
}

void Db::remove_if_empty(const std::string& key) {
    auto it = data_.find(key);
    if (it == data_.end()) return;
    bool empty = std::visit(
        [](const auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, std::string>) {
                return false;
            } else {
                return v.size() == 0;
            }
        },
        it->second);
    if (empty) {
        data_.erase(it);
        expires_.erase(key);
    }
}

bool Db::set_expire(const std::string& key, int64_t when_ms) {
    if (!lookup(key)) return false;
    expires_[key] = when_ms;
    return true;
}

bool Db::persist(const std::string& key) {
    if (!lookup(key)) return false;
    return expires_.erase(key) > 0;
}

int64_t Db::get_expire(const std::string& key) const {
    auto it = expires_.find(key);
    return it == expires_.end() ? -1 : it->second;
}

void Db::clear() {
    data_.clear();
    expires_.clear();
}

size_t Db::active_expire_cycle(int64_t budget_us) {
    constexpr size_t kSampleSize = 20;
    auto start = std::chrono::steady_clock::now();
    size_t removed = 0;

    while (!expires_.empty()) {
        int64_t now = now_ms();
        size_t sampled = 0, expired = 0;
        size_t n = expires_.size() < kSampleSize ? expires_.size() : kSampleSize;
        for (size_t i = 0; i < n && !expires_.empty(); i++) {
            const auto& entry = random_element(expires_, rng_);
            sampled++;
            if (entry.second <= now) {
                std::string key = entry.first;  // copy: erasing invalidates `entry`
                expires_.erase(key);
                data_.erase(key);
                expired++;
            }
        }
        removed += expired;

        auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - start);
        if (elapsed.count() > budget_us) break;
        if (expired * 4 <= sampled) break;  // <=25% stale: not worth another round
    }
    return removed;
}
