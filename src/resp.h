#pragma once
#include <string>
#include <vector>
#include <istream>

const char STRING = '+';
const char ERROR = '-';
const char INTEGER = ':';
const char BULK = '$';
const char ARRAY = '*';

struct Value {
    std::string typ;
    std::string str;
    int num = 0;
    std::string bulk;
    std::vector<Value> array;

    std::vector<uint8_t> marshal() const;
};

class Reader {
public:
    Reader(std::istream& stream) : reader(stream) {}

    Value read();
private:
    std::istream& reader;

    struct LineResult {
        std::vector<char> line;
        int n = 0;
    };
    
    struct IntResult {
        int x = 0;
        int n = 0;
    };

    LineResult readLine();
    IntResult readInteger();
    Value readArray();
    Value readBulk();
    Value readInline();
};

class Writer {
public:
    Writer(std::ostream& stream) : writer(stream) {}
    void write(const Value& v);
private:
    std::ostream& writer;
};