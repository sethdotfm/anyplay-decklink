#include "json.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace {

constexpr int kMaxDepth = 16;

struct Parser {
    const std::string& s;
    size_t i = 0;

    [[noreturn]] void fail() const { throw JsonError("The command is not valid JSON."); }
    void space() {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
    }
    char peek() const { return i < s.size() ? s[i] : '\0'; }
    bool take(char c) {
        if (peek() != c) return false;
        ++i;
        return true;
    }
    void word(const char* w) {
        for (; *w; ++w)
            if (!take(*w)) fail();
    }

    uint32_t hex4() {
        uint32_t v = 0;
        for (int n = 0; n < 4; ++n, ++i) {
            const char c = peek();
            if (c >= '0' && c <= '9') v = v * 16 + static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') v = v * 16 + static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v = v * 16 + static_cast<uint32_t>(c - 'A' + 10);
            else fail();
        }
        return v;
    }

    static void utf8(std::string& out, uint32_t c) {
        const auto put = [&](uint32_t b) { out += static_cast<char>(b); };
        if (c < 0x80) {
            put(c);
        } else if (c < 0x800) {
            put(0xC0 | c >> 6);
            put(0x80 | (c & 63));
        } else if (c < 0x10000) {
            put(0xE0 | c >> 12);
            put(0x80 | (c >> 6 & 63));
            put(0x80 | (c & 63));
        } else {
            put(0xF0 | c >> 18);
            put(0x80 | (c >> 12 & 63));
            put(0x80 | (c >> 6 & 63));
            put(0x80 | (c & 63));
        }
    }

    std::string text() {
        if (!take('"')) fail();
        std::string out;
        for (;;) {
            if (i >= s.size()) fail();
            const char c = s[i++];
            if (c == '"') return out;
            if (static_cast<unsigned char>(c) < 0x20) fail();
            if (c != '\\') {
                out += c;
                continue;
            }
            if (i >= s.size()) fail();
            switch (s[i++]) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    uint32_t c1 = hex4();
                    if (c1 >= 0xD800 && c1 < 0xDC00) {
                        if (!take('\\') || !take('u')) fail();
                        const uint32_t c2 = hex4();
                        if (c2 < 0xDC00 || c2 > 0xDFFF) fail();
                        c1 = 0x10000 + ((c1 - 0xD800) << 10) + (c2 - 0xDC00);
                    } else if (c1 >= 0xDC00 && c1 < 0xE000) {
                        fail();
                    }
                    utf8(out, c1);
                    break;
                }
                default: fail();
            }
        }
    }

    double number() {
        const size_t from = i;
        const auto digits = [&] {
            const size_t first = i;
            while (peek() >= '0' && peek() <= '9') ++i;
            if (i == first) fail();
        };
        take('-');
        digits();
        if (take('.')) digits();
        if (take('e') || take('E')) {
            if (!take('+')) take('-');
            digits();
        }
        return std::strtod(s.substr(from, i - from).c_str(), nullptr);
    }

    Json value(int depth) {
        if (depth > kMaxDepth) fail();
        space();
        Json v;
        switch (peek()) {
            case '{':
                v.kind = Json::Kind::object;
                ++i;
                space();
                if (take('}')) break;
                do {
                    space();
                    std::string key = text();
                    space();
                    if (!take(':')) fail();
                    v.object[key] = value(depth + 1);
                    space();
                } while (take(','));
                if (!take('}')) fail();
                break;
            case '[':
                v.kind = Json::Kind::array;
                ++i;
                space();
                if (take(']')) break;
                do {
                    v.array.push_back(value(depth + 1));
                    space();
                } while (take(','));
                if (!take(']')) fail();
                break;
            case '"':
                v.kind = Json::Kind::string;
                v.string = text();
                break;
            case 't':
                word("true");
                v.kind = Json::Kind::boolean;
                v.boolean = true;
                break;
            case 'f':
                word("false");
                v.kind = Json::Kind::boolean;
                break;
            case 'n': word("null"); break;
            default:
                v.kind = Json::Kind::number;
                v.number = number();
        }
        return v;
    }
};

}  // namespace

Json Json::parse(const std::string& text) {
    Parser p{text};
    Json v = p.value(0);
    p.space();
    if (p.i != text.size()) p.fail();
    return v;
}

const Json& Json::at(const std::string& key, Kind want) const {
    const auto it = object.find(key);
    if (it == object.end() || it->second.kind != want) {
        throw JsonError("The command has no valid field \"" + key + "\".");
    }
    return it->second;
}

const std::string& Json::str(const std::string& key) const { return at(key, Kind::string).string; }
bool Json::flag(const std::string& key) const { return at(key, Kind::boolean).boolean; }
uint32_t Json::u32(const std::string& key) const {
    const double n = at(key, Kind::number).number;
    if (!(n >= 0 && n <= 4294967295.0) || n != std::floor(n)) {
        throw JsonError("The command has no valid field \"" + key + "\".");
    }
    return static_cast<uint32_t>(n);
}

std::string json_quote(const std::string& s) {
    std::string out = "\"";
    for (const char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        if (c == '"' || c == '\\') {
            out += '\\';
            out += ch;
        } else if (c < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned>(c));
            out += buf;
        } else {
            out += ch;
        }
    }
    return out + "\"";
}
