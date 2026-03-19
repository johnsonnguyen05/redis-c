#include "resp.h"
#include <stdexcept>
#include <iostream>
#include <sstream>

Reader::LineResult Reader::readLine() {
    LineResult result;
    char b;

    while(this->reader.get(b)) {
        result.n++;
        result.line.push_back(b);
        int len = result.line.size();
        // check for CRLF pair, not CR
        if (len >= 2 && result.line[len - 2] == '\r') {
            break;
        }

    }
    
    if (!this->reader && result.line.empty()) {
        throw std::runtime_error("failed to read line");
    }

    // remove \r\n
    result.line.resize(result.line.size() - 2);
    return result;
}

Reader::IntResult Reader::readInteger() {
    LineResult line = readLine();
    IntResult result;
    result.n = line.n;
    result.x = std::stoi(std::string(line.line.begin(), line.line.end()));
    return result;
}

Value Reader::read() {
    char type;
    if (!this->reader.get(type)) {
        throw std::runtime_error("failed to read type byte");
    }

    switch (type) {
        case ARRAY: return readArray();
        case BULK: return readBulk();
        default:
            // Not a RESP type byte, treat as inline command
            // Put the character back and read as inline
            this->reader.putback(type);
            return readInline();
    }
}

Value Reader::readArray() {
    Value v;
    v.typ = "array";

    IntResult len = readInteger();

    for (int i = 0; i < len.x; i++) {
        Value val = read();
        v.array.push_back(val);
    }

    return v;
}

Value Reader::readBulk() {
    Value v;
    v.typ = "bulk";

    IntResult len = readInteger();

    std::string bulk(len.x, '\0');
    this->reader.read(&bulk[0], len.x);
    v.bulk = bulk;

    readLine();

    return v;
}

Value Reader::readInline() {
    // Read inline command: command arg1 arg2 ...\r\n
    // Convert to array of bulk strings
    LineResult line = readLine();
    std::string cmd_line(line.line.begin(), line.line.end());

    Value result;
    result.typ = "array";

    // Split by whitespace
    std::istringstream iss(cmd_line);
    std::string token;
    while (iss >> token) {
        result.array.push_back(Value{"bulk", "", 0, token, {}});
    }

    return result;
}

static inline void appendCRLF(std::vector<uint8_t>& out) {
    out.push_back('\r');
    out.push_back('\n');
}

std::vector<uint8_t> Value::marshal() const {
    if (this->typ == "string") {
        std::vector<uint8_t> out;
        out.reserve(1 + str.size() + 2);
        out.push_back(STRING);
        out.insert(out.end(), str.begin(), str.end());
        appendCRLF(out);
        return out;
    }
    if (this->typ == "bulk") {
        std::vector<uint8_t> out;
        std::string lenStr = std::to_string(bulk.size());
        out.reserve(1 + lenStr.size() + 2 + bulk.size() + 2);
        out.push_back(BULK);
        out.insert(out.end(), lenStr.begin(), lenStr.end());
        out.push_back('\r'); out.push_back('\n');
        out.insert(out.end(), bulk.begin(), bulk.end());
        appendCRLF(out);
        return out;
    }
    if (this->typ == "array") {
        std::vector<uint8_t> out;
        std::string lenStr = std::to_string(array.size());
        out.push_back(ARRAY);
        out.insert(out.end(), lenStr.begin(), lenStr.end());
        out.push_back('\r'); out.push_back('\n');
        for (const auto& elem : array) {
            auto bytes = elem.marshal(); // recursive
            out.insert(out.end(), bytes.begin(), bytes.end());
        }
        return out;
    }
    if (this->typ == "error") {
        std::vector<uint8_t> out;
        out.reserve(1 + str.size() + 2);
        out.push_back(ERROR);
        out.insert(out.end(), str.begin(), str.end());
        appendCRLF(out);
        return out;
    }
    if (this->typ == "integer") {
        std::vector<uint8_t> out;
        std::string numStr = std::to_string(num);
        out.reserve(1 + numStr.size() + 2);
        out.push_back(INTEGER);
        out.insert(out.end(), numStr.begin(), numStr.end());
        appendCRLF(out);
        return out;
    }
    if (this->typ == "null") {
        const char* s = "$-1\r\n";
        return std::vector<uint8_t>(s, s + 5);
    }
    return {}; // unknown type
}

void Writer::write(const Value& v) {
    auto bytes = v.marshal();
    writer.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    if (!writer) {
        throw std::runtime_error("failed to write RESP bytes");
    }
}