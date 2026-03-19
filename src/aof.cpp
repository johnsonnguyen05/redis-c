#include "aof.h"
#include <iostream>
#include <chrono>

Aof::Aof(const std::string& path) : filepath(path) {
    // Open a dedicated write handle in append mode
    writeFile.open(path, std::ios::out | std::ios::app);
    if (!writeFile.is_open()) {
        throw std::runtime_error("Failed to open AOF file for writing: " + path);
    }

    // Sync to disk every 1 second in a background thread
    syncThread = std::thread([this]() {
        while (running) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            std::lock_guard<std::mutex> lock(mu);
            writeFile.flush();
        }
    });
}

Aof::~Aof() {
    close();
}

void Aof::close() {
    running = false;
    if (syncThread.joinable()) {
        syncThread.join();
    }
    std::lock_guard<std::mutex> lock(mu);
    if (writeFile.is_open()) {
        writeFile.flush();
        writeFile.close();
    }
}

void Aof::write(const Value& value) {
    std::lock_guard<std::mutex> lock(mu);
    auto bytes = value.marshal();
    writeFile.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    // writeFile.flush(); // flush immediately so it's visible on disk
}

void Aof::read(std::function<void(Value)> callback) {
    // Use a separate read handle so it doesn't interfere with the write handle
    std::ifstream readFile(filepath);
    if (!readFile.is_open()) {
        return; // no AOF file yet, nothing to replay
    }

    Reader reader(readFile);
    while (true) {
        try {
            Value value = reader.read();
            callback(value);
        } catch (const std::exception&) {
            break; // EOF or parse error — stop replaying
        }
    }
}