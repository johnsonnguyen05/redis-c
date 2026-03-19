#pragma once
#include <string>
#include <functional>
#include <mutex>
#include <fstream>
#include <thread>
#include "resp.h"

class Aof {
public:
    Aof(const std::string& path);
    ~Aof();

    void write(const Value& value);
    void read(std::function<void(Value)> callback);
    void close();

private:
    std::string filepath;
    std::ofstream writeFile;  // dedicated write handle (append mode)
    std::mutex mu;
    std::thread syncThread;
    bool running = true;
};