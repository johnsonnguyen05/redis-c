#pragma once
#include <string>
#include <unordered_map>
#include <functional>
#include "resp.h"

// Command handler type: takes a list of args, returns a Value
using HandlerFunc = std::function<Value(std::vector<Value>)>;

// Registry of all supported commands
extern std::unordered_map<std::string, HandlerFunc> Handlers;