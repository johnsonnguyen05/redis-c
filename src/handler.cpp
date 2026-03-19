#include "handler.h"
#include <mutex>
#include <deque>
#include <unordered_set>
#include <map>

static std::unordered_map<std::string, std::string> SETs;
static std::mutex SETsMu;

static std::unordered_map<std::string, std::unordered_map<std::string, std::string>> HSETs;
static std::mutex HSETsMu;

static std::unordered_map<std::string, std::deque<std::string>> LISTs;
static std::mutex LISTsMu;

static std::unordered_map<std::string, std::unordered_set<std::string>> SETs_set;
static std::mutex SETs_set_mu;

static std::unordered_map<std::string, std::map<std::string, double>> ZSETs;
static std::mutex ZSETsMu;

Value ping(std::vector<Value> args) {
    if (args.empty()) {
        return Value{"string", "PONG", 0, "", {}};
    }
    return Value{"string", args[0].bulk, 0, "", {}};
}

Value set(std::vector<Value> args) {
    if (args.size() != 2) {
        return Value{"error", "ERR wrong number of arguments for 'set' command", 0, "", {}};
    }

    std::string key   = args[0].bulk;
    std::string value = args[1].bulk;

    std::lock_guard<std::mutex> lock(SETsMu);
    SETs[key] = value;

    return Value{"string", "OK", 0, "", {}};
}

Value mset(std::vector<Value> args) {
    if (args.empty() || (args.size() % 2) != 0) {
        return Value{"error", "ERR wrong number of arguments for 'mset' command", 0, "", {}};
    }

    std::lock_guard<std::mutex> lock(SETsMu);
    
    // Set all key-value pairs
    for (size_t i = 0; i < args.size(); i += 2) {
        std::string key = args[i].bulk;
        std::string value = args[i + 1].bulk;
        SETs[key] = value;
    }

    return Value{"string", "OK", 0, "", {}};
}

Value get(std::vector<Value> args) {
    if (args.size() != 1) {
        return Value{"error", "ERR wrong number of arguments for 'get' command", 0, "", {}};
    }

    std::string key = args[0].bulk;

    std::lock_guard<std::mutex> lock(SETsMu);
    auto it = SETs.find(key);
    if (it == SETs.end()) {
        return Value{"null", "", 0, "", {}};
    }

    return Value{"bulk", "", 0, it->second, {}};
}

Value hset(std::vector<Value> args) {
    if (args.size() != 3) {
        return Value{"error", "ERR wrong number of arguments for 'hset' command", 0, "", {}};
    }

    std::string hash  = args[0].bulk;
    std::string key   = args[1].bulk;
    std::string value = args[2].bulk;

    std::lock_guard<std::mutex> lock(HSETsMu);
    HSETs[hash][key] = value;

    return Value{"string", "OK", 0, "", {}};
}

Value hget(std::vector<Value> args) {
    if (args.size() != 2) {
        return Value{"error", "ERR wrong number of arguments for 'hget' command", 0, "", {}};
    }

    std::string hash = args[0].bulk;
    std::string key  = args[1].bulk;

    std::lock_guard<std::mutex> lock(HSETsMu);
    auto hashIt = HSETs.find(hash);
    if (hashIt == HSETs.end()) {
        return Value{"null", "", 0, "", {}};
    }

    auto keyIt = hashIt->second.find(key);
    if (keyIt == hashIt->second.end()) {
        return Value{"null", "", 0, "", {}};
    }

    return Value{"bulk", "", 0, keyIt->second, {}};
}

Value hgetall(std::vector<Value> args) {
    if (args.size() != 1) {
        return Value{"error", "ERR wrong number of arguments for 'hgetall' command", 0, "", {}};
    }

    std::string hash = args[0].bulk;

    std::lock_guard<std::mutex> lock(HSETsMu);
    auto hashIt = HSETs.find(hash);
    if (hashIt == HSETs.end()) {
        return Value{"null", "", 0, "", {}};
    }

    // Return flat array: key, value, key, value ...
    Value result;
    result.typ = "array";
    for (const auto& [k, v] : hashIt->second) {
        result.array.push_back(Value{"bulk", "", 0, k, {}});
        result.array.push_back(Value{"bulk", "", 0, v, {}});
    }

    return result;
}

Value config(std::vector<Value> args) {
    if (args.empty()) {
        return Value{"error", "ERR wrong number of arguments for 'config' command", 0, "", {}};
    }

    std::string subcommand = args[0].bulk;
    std::transform(subcommand.begin(), subcommand.end(), subcommand.begin(), ::toupper);

    if (subcommand == "GET") {
        if (args.size() < 2) {
            return Value{"error", "ERR wrong number of arguments for 'config|get' command", 0, "", {}};
        }
        
        std::string param = args[1].bulk;
        std::transform(param.begin(), param.end(), param.begin(), ::toupper);

        // Return common config parameters that redis-benchmark might ask for
        Value result;
        result.typ = "array";

        if (param == "TIMEOUT" || param == "*") {
            result.array.push_back(Value{"bulk", "", 0, "timeout", {}});
            result.array.push_back(Value{"bulk", "", 0, "0", {}});
        }
        if (param == "DATABASES" || param == "*") {
            result.array.push_back(Value{"bulk", "", 0, "databases", {}});
            result.array.push_back(Value{"bulk", "", 0, "16", {}});
        }
        if (param == "MAXCLIENTS" || param == "*") {
            result.array.push_back(Value{"bulk", "", 0, "maxclients", {}});
            result.array.push_back(Value{"bulk", "", 0, "10000", {}});
        }

        if (result.array.empty()) {
            // Parameter not found, return empty array
            result.array = {};
        }

        return result;
    } else if (subcommand == "SET") {
        // CONFIG SET - just return OK without actually storing
        return Value{"string", "OK", 0, "", {}};
    } else if (subcommand == "RESETSTAT") {
        return Value{"string", "OK", 0, "", {}};
    }

    return Value{"error", "ERR Unknown CONFIG subcommand", 0, "", {}};
}

Value command(std::vector<Value> args) {
    // Return empty array for COMMAND - minimal implementation
    // redis-benchmark will normally work with just an empty response
    Value result;
    result.typ = "array";
    result.array = {};
    return result;
}

Value incr(std::vector<Value> args) {
    if (args.size() != 1) {
        return Value{"error", "ERR wrong number of arguments for 'incr' command", 0, "", {}};
    }

    std::string key = args[0].bulk;

    std::lock_guard<std::mutex> lock(SETsMu);
    auto it = SETs.find(key);
    
    int value = 0;
    if (it != SETs.end()) {
        try {
            value = std::stoi(it->second);
        } catch (const std::exception& e) {
            return Value{"error", "ERR value is not an integer or out of range", 0, "", {}};
        }
    }
    
    value++;
    SETs[key] = std::to_string(value);
    
    return Value{"integer", "", value, "", {}};
}

Value lpush(std::vector<Value> args) {
    if (args.size() < 2) {
        return Value{"error", "ERR wrong number of arguments for 'lpush' command", 0, "", {}};
    }

    std::string key = args[0].bulk;

    std::lock_guard<std::mutex> lock(LISTsMu);
    auto& list = LISTs[key];
    
    // Push all values to the left (front)
    for (size_t i = 1; i < args.size(); i++) {
        list.push_front(args[i].bulk);
    }
    
    return Value{"integer", "", static_cast<int>(list.size()), "", {}};
}

Value lpop(std::vector<Value> args) {
    if (args.size() != 1) {
        return Value{"error", "ERR wrong number of arguments for 'lpop' command", 0, "", {}};
    }

    std::string key = args[0].bulk;

    std::lock_guard<std::mutex> lock(LISTsMu);
    auto it = LISTs.find(key);
    
    if (it == LISTs.end() || it->second.empty()) {
        return Value{"null", "", 0, "", {}};
    }
    
    std::string value = it->second.front();
    it->second.pop_front();
    
    return Value{"bulk", "", 0, value, {}};
}

Value lrange(std::vector<Value> args) {
    if (args.size() != 3) {
        return Value{"error", "ERR wrong number of arguments for 'lrange' command", 0, "", {}};
    }

    std::string key = args[0].bulk;
    int start, stop;
    
    try {
        start = std::stoi(args[1].bulk);
        stop = std::stoi(args[2].bulk);
    } catch (const std::exception& e) {
        return Value{"error", "ERR value is not an integer or out of range", 0, "", {}};
    }

    std::lock_guard<std::mutex> lock(LISTsMu);
    auto it = LISTs.find(key);
    
    Value result;
    result.typ = "array";
    
    if (it == LISTs.end() || it->second.empty()) {
        return result;  // Empty array
    }
    
    auto& list = it->second;
    int len = static_cast<int>(list.size());
    
    // Handle negative indices
    if (start < 0) start = len + start;
    if (stop < 0) stop = len + stop;
    
    // Clamp to valid ranges
    if (start < 0) start = 0;
    if (stop >= len) stop = len - 1;
    
    if (start > stop || start >= len) {
        return result;  // Empty array
    }
    
    // Extract elements
    for (int i = start; i <= stop && i < len; i++) {
        result.array.push_back(Value{"bulk", "", 0, list[i], {}});
    }
    
    return result;
}

Value rpop(std::vector<Value> args) {
    if (args.size() != 1) {
        return Value{"error", "ERR wrong number of arguments for 'rpop' command", 0, "", {}};
    }

    std::string key = args[0].bulk;

    std::lock_guard<std::mutex> lock(LISTsMu);
    auto it = LISTs.find(key);
    
    if (it == LISTs.end() || it->second.empty()) {
        return Value{"null", "", 0, "", {}};
    }
    
    std::string value = it->second.back();
    it->second.pop_back();
    
    return Value{"bulk", "", 0, value, {}};
}

Value rpush(std::vector<Value> args) {
    if (args.size() < 2) {
        return Value{"error", "ERR wrong number of arguments for 'rpush' command", 0, "", {}};
    }

    std::string key = args[0].bulk;

    std::lock_guard<std::mutex> lock(LISTsMu);
    auto& list = LISTs[key];
    
    // Push all values to the right (back)
    for (size_t i = 1; i < args.size(); i++) {
        list.push_back(args[i].bulk);
    }
    
    return Value{"integer", "", static_cast<int>(list.size()), "", {}};
}

Value sadd(std::vector<Value> args) {
    if (args.size() < 2) {
        return Value{"error", "ERR wrong number of arguments for 'sadd' command", 0, "", {}};
    }

    std::string key = args[0].bulk;

    std::lock_guard<std::mutex> lock(SETs_set_mu);
    auto& set = SETs_set[key];
    
    int added = 0;
    // Add all members to the set
    for (size_t i = 1; i < args.size(); i++) {
        auto result = set.insert(args[i].bulk);
        if (result.second) {
            added++;  // Count newly added elements
        }
    }
    
    return Value{"integer", "", added, "", {}};
}

Value spop(std::vector<Value> args) {
    if (args.size() != 1) {
        return Value{"error", "ERR wrong number of arguments for 'spop' command", 0, "", {}};
    }

    std::string key = args[0].bulk;

    std::lock_guard<std::mutex> lock(SETs_set_mu);
    auto it = SETs_set.find(key);
    
    if (it == SETs_set.end() || it->second.empty()) {
        return Value{"null", "", 0, "", {}};
    }
    
    auto& set = it->second;
    // Get the first element (unordered_set doesn't guarantee order, so just pop any)
    std::string value = *set.begin();
    set.erase(set.begin());
    
    return Value{"bulk", "", 0, value, {}};
}

Value zadd(std::vector<Value> args) {
    if (args.size() < 3 || (args.size() % 2) == 0) {
        return Value{"error", "ERR wrong number of arguments for 'zadd' command", 0, "", {}};
    }

    std::string key = args[0].bulk;

    std::lock_guard<std::mutex> lock(ZSETsMu);
    auto& zset = ZSETs[key];
    
    int added = 0;
    // Parse score-member pairs
    for (size_t i = 1; i < args.size(); i += 2) {
        try {
            double score = std::stod(args[i].bulk);
            std::string member = args[i + 1].bulk;
            
            if (zset.find(member) == zset.end()) {
                added++;
            }
            zset[member] = score;
        } catch (const std::exception& e) {
            return Value{"error", "ERR value is not a valid float", 0, "", {}};
        }
    }
    
    return Value{"integer", "", added, "", {}};
}

Value zpopmin(std::vector<Value> args) {
    if (args.size() != 1) {
        return Value{"error", "ERR wrong number of arguments for 'zpopmin' command", 0, "", {}};
    }

    std::string key = args[0].bulk;

    std::lock_guard<std::mutex> lock(ZSETsMu);
    auto it = ZSETs.find(key);
    
    if (it == ZSETs.end() || it->second.empty()) {
        Value result;
        result.typ = "array";
        result.array = {};
        return result;
    }
    
    auto& zset = it->second;
    // Find the element with minimum score
    auto min_it = zset.begin();
    for (auto iter = zset.begin(); iter != zset.end(); ++iter) {
        if (iter->second < min_it->second) {
            min_it = iter;
        }
    }
    
    Value result;
    result.typ = "array";
    result.array.push_back(Value{"bulk", "", 0, min_it->first, {}});
    result.array.push_back(Value{"bulk", "", 0, std::to_string((int)min_it->second), {}});
    
    zset.erase(min_it);
    return result;
}

std::unordered_map<std::string, HandlerFunc> Handlers = {
    {"PING",    ping},
    {"SET",     set},
    {"MSET",    mset},
    {"GET",     get},
    {"HSET",    hset},
    {"HGET",    hget},
    {"HGETALL", hgetall},
    {"CONFIG",  config},
    {"COMMAND", command},
    {"INCR",    incr},
    {"LPUSH",   lpush},
    {"LPOP",    lpop},
    {"RPOP",    rpop},
    {"RPUSH",   rpush},
    {"LRANGE",  lrange},
    {"SADD",    sadd},
    {"SPOP",    spop},
    {"ZADD",    zadd},
    {"ZPOPMIN", zpopmin},
};