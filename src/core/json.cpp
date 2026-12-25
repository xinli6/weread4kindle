#include "core/json.hpp"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <sstream>

namespace wr {

namespace {

void encode_utf8(uint32_t cp, std::string& out) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

void dump_string(const std::string& s, std::string& out) {
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    out.push_back('"');
}

void dump_impl(const Json& j, std::string& out, int indent, int depth) {
    auto nl = [&]() {
        if (indent >= 0) {
            out.push_back('\n');
            out.append(static_cast<size_t>(indent * depth), ' ');
        }
    };
    switch (j.type()) {
        case Json::Type::Null:
            out += "null";
            break;
        case Json::Type::Bool:
            out += j.as_bool() ? "true" : "false";
            break;
        case Json::Type::Number: {
            double v = j.as_double();
            if (std::isfinite(v) && std::floor(v) == v && std::fabs(v) < 9007199254740992.0) {
                out += std::to_string(static_cast<int64_t>(v));
            } else {
                char buf[64];
                std::snprintf(buf, sizeof(buf), "%.15g", v);
                out += buf;
            }
            break;
        }
        case Json::Type::String:
            dump_string(j.as_string(), out);
            break;
        case Json::Type::Array: {
            const auto& arr = j.as_array();
            out.push_back('[');
            for (size_t i = 0; i < arr.size(); ++i) {
                if (i > 0) out.push_back(',');
                if (indent >= 0) {
                    out.push_back('\n');
                    out.append(static_cast<size_t>(indent * (depth + 1)), ' ');
                }
                dump_impl(arr[i], out, indent, depth + 1);
            }
            if (!arr.empty() && indent >= 0) nl();
            out.push_back(']');
            break;
        }
        case Json::Type::Object: {
            const auto& obj = j.as_object();
            out.push_back('{');
            bool first = true;
            for (const auto& kv : obj) {
                if (!first) out.push_back(',');
                first = false;
                if (indent >= 0) {
                    out.push_back('\n');
                    out.append(static_cast<size_t>(indent * (depth + 1)), ' ');
                }
                dump_string(kv.first, out);
                out += (indent >= 0) ? ": " : ":";
                dump_impl(kv.second, out, indent, depth + 1);
            }
            if (!obj.empty() && indent >= 0) nl();
            out.push_back('}');
            break;
        }
    }
}

class Parser {
public:
    explicit Parser(const std::string& s) : s_(s) {}

    bool parse(Json& out, std::string* err) {
        skip_ws();
        if (!parse_value(out)) {
            if (err) *err = err_.empty() ? "JSON parse error" : err_;
            return false;
        }
        skip_ws();
        if (pos_ != s_.size()) {
            if (err) *err = "Trailing characters after JSON value";
            return false;
        }
        return true;
    }

private:
    const std::string& s_;
    size_t pos_ = 0;
    std::string err_;

    void skip_ws() {
        while (pos_ < s_.size() && (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\r' || s_[pos_] == '\n')) {
            ++pos_;
        }
    }

    bool parse_value(Json& out) {
        skip_ws();
        if (pos_ >= s_.size()) { err_ = "Unexpected EOF"; return false; }
        char c = s_[pos_];
        if (c == 'n') return parse_literal("null", Json(nullptr), out);
        if (c == 't') return parse_literal("true", Json(true), out);
        if (c == 'f') return parse_literal("false", Json(false), out);
        if (c == '"') {
            std::string str;
            if (!parse_string(str)) return false;
            out = Json(std::move(str));
            return true;
        }
        if (c == '[') return parse_array(out);
        if (c == '{') return parse_object(out);
        if (c == '-' || (c >= '0' && c <= '9')) return parse_number(out);
        err_ = std::string("Unexpected character: ") + c;
        return false;
    }

    bool parse_literal(const char* lit, Json val, Json& out) {
        size_t i = 0;
        while (lit[i]) {
            if (pos_ >= s_.size() || s_[pos_] != lit[i]) {
                err_ = std::string("Expected ") + lit;
                return false;
            }
            ++pos_;
            ++i;
        }
        out = std::move(val);
        return true;
    }

    bool parse_hex4(uint32_t& code) {
        if (pos_ + 4 > s_.size()) return false;
        code = 0;
        for (int i = 0; i < 4; ++i) {
            char c = s_[pos_++];
            code <<= 4;
            if (c >= '0' && c <= '9') code |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') code |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') code |= static_cast<uint32_t>(c - 'A' + 10);
            else return false;
        }
        return true;
    }

    bool parse_string(std::string& out) {
        if (pos_ >= s_.size() || s_[pos_] != '"') return false;
        ++pos_;
        out.clear();
        while (pos_ < s_.size()) {
            char c = s_[pos_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos_ >= s_.size()) { err_ = "Unterminated escape"; return false; }
                char e = s_[pos_++];
                switch (e) {
                    case '"':  out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/':  out.push_back('/'); break;
                    case 'b':  out.push_back('\b'); break;
                    case 'f':  out.push_back('\f'); break;
                    case 'n':  out.push_back('\n'); break;
                    case 'r':  out.push_back('\r'); break;
                    case 't':  out.push_back('\t'); break;
                    case 'u': {
                        uint32_t cp = 0;
                        if (!parse_hex4(cp)) { err_ = "Invalid \\u escape"; return false; }
                        if (cp >= 0xD800 && cp <= 0xDBFF && pos_ + 6 <= s_.size() && s_[pos_] == '\\' && s_[pos_ + 1] == 'u') {
                            pos_ += 2;
                            uint32_t low = 0;
                            if (!parse_hex4(low)) { err_ = "Invalid surrogate pair"; return false; }
                            cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                        }
                        encode_utf8(cp, out);
                        break;
                    }
                    default:
                        err_ = "Invalid escape sequence";
                        return false;
                }
            } else {
                out.push_back(c);
            }
        }
        err_ = "Unterminated string";
        return false;
    }

    bool parse_number(Json& out) {
        const char* start = s_.c_str() + pos_;
        char* end = nullptr;
        double v = std::strtod(start, &end);
        if (end == start) { err_ = "Invalid number"; return false; }
        pos_ = static_cast<size_t>(end - s_.c_str());
        out = Json(v);
        return true;
    }

    bool parse_array(Json& out) {
        ++pos_; // '['
        Json::Array arr;
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == ']') {
            ++pos_;
            out = Json(std::move(arr));
            return true;
        }
        while (true) {
            Json elem;
            if (!parse_value(elem)) return false;
            arr.push_back(std::move(elem));
            skip_ws();
            if (pos_ >= s_.size()) { err_ = "Unterminated array"; return false; }
            if (s_[pos_] == ']') { ++pos_; break; }
            if (s_[pos_] != ',') { err_ = "Expected ',' or ']'"; return false; }
            ++pos_;
        }
        out = Json(std::move(arr));
        return true;
    }

    bool parse_object(Json& out) {
        ++pos_; // '{'
        Json::Object obj;
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == '}') {
            ++pos_;
            out = Json(std::move(obj));
            return true;
        }
        while (true) {
            skip_ws();
            std::string key;
            if (!parse_string(key)) { err_ = "Expected object key"; return false; }
            skip_ws();
            if (pos_ >= s_.size() || s_[pos_] != ':') { err_ = "Expected ':'"; return false; }
            ++pos_;
            Json val;
            if (!parse_value(val)) return false;
            obj[std::move(key)] = std::move(val);
            skip_ws();
            if (pos_ >= s_.size()) { err_ = "Unterminated object"; return false; }
            if (s_[pos_] == '}') { ++pos_; break; }
            if (s_[pos_] != ',') { err_ = "Expected ',' or '}'"; return false; }
            ++pos_;
        }
        out = Json(std::move(obj));
        return true;
    }
};

} // namespace

std::string Json::dump(int indent) const {
    std::string out;
    dump_impl(*this, out, indent, 0);
    return out;
}

bool Json::parse(const std::string& text, Json& out, std::string* err) {
    Parser p(text);
    return p.parse(out, err);
}

} // namespace wr
