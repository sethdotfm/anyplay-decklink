// A small JSON reader for the commands, and string escape for the events.
#pragma once

#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

struct JsonError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct Json {
    enum class Kind { null, boolean, number, string, array, object };
    Kind kind = Kind::null;
    bool boolean = false;
    double number = 0;
    std::string string;
    std::vector<Json> array;
    std::map<std::string, Json> object;

    // Throws JsonError.
    static Json parse(const std::string& text);

    // A field of an object with the wanted type. Throws JsonError with the name of the field.
    const std::string& str(const std::string& key) const;
    bool flag(const std::string& key) const;
    uint32_t u32(const std::string& key) const;
    const Json& at(const std::string& key, Kind want) const;
};

// The text with its quotes.
std::string json_quote(const std::string& s);
