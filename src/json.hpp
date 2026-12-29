#pragma once

#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace cm::json {

enum class Kind : uint8_t { Null, Bool, Int, Float, String, Array, Object };

struct Value {
    using Array = std::vector<Value>;
    using Member = std::pair<std::string, Value>;
    using Object = std::vector<Member>;

    Kind kind = Kind::Null;
    bool b = false;
    int64_t i = 0;
    double f = 0.0;
    std::string s;
    Array arr;
    Object obj;

    Value() = default;
    Value(std::nullptr_t) : kind(Kind::Null) {}
    Value(bool v) : kind(Kind::Bool), b(v) {}
    Value(int v) : kind(Kind::Int), i(v) {}
    Value(int64_t v) : kind(Kind::Int), i(v) {}
    Value(size_t v) : kind(Kind::Int), i(static_cast<int64_t>(v)) {}
    Value(double v) : kind(Kind::Float), f(v) {}
    Value(const char* v) : kind(Kind::String), s(v ? v : "") {}
    Value(std::string v) : kind(Kind::String), s(std::move(v)) {}
    Value(std::string_view v) : kind(Kind::String), s(v) {}
    Value(Array v) : kind(Kind::Array), arr(std::move(v)) {}
    Value(Object v) : kind(Kind::Object), obj(std::move(v)) {}

    static Value object() {
        Value v;
        v.kind = Kind::Object;
        return v;
    }
    static Value array() {
        Value v;
        v.kind = Kind::Array;
        return v;
    }

    bool is_null() const { return kind == Kind::Null; }
    bool is_bool() const { return kind == Kind::Bool; }
    bool is_number() const { return kind == Kind::Int || kind == Kind::Float; }
    bool is_string() const { return kind == Kind::String; }
    bool is_array() const { return kind == Kind::Array; }
    bool is_object() const { return kind == Kind::Object; }

    Value& set(std::string_view key, Value val) {
        if (kind != Kind::Object) {
            kind = Kind::Object;
            obj.clear();
        }
        size_t found = obj.size();
        for (size_t idx = 0; idx < obj.size();) {
            if (obj[idx].first == key) {
                if (found == obj.size()) {
                    found = idx;
                    obj[idx].second = std::move(val);
                    ++idx;
                } else {
                    obj.erase(obj.begin() + static_cast<ptrdiff_t>(idx));
                }
            } else {
                ++idx;
            }
        }
        if (found < obj.size()) return obj[found].second;
        obj.emplace_back(std::string(key), std::move(val));
        return obj.back().second;
    }

    Value& push(Value val) {
        if (kind != Kind::Array) {
            kind = Kind::Array;
            arr.clear();
        }
        arr.push_back(std::move(val));
        return arr.back();
    }

    const Value* get(std::string_view key) const {
        if (kind != Kind::Object) return nullptr;
        for (auto it = obj.rbegin(); it != obj.rend(); ++it) {
            if (it->first == key) return &it->second;
        }
        return nullptr;
    }

    std::string_view str_or(std::string_view key, std::string_view def = "") const {
        const Value* v = get(key);
        return (v && v->is_string()) ? std::string_view(v->s) : def;
    }

    std::optional<std::string> opt_str(std::string_view key) const {
        const Value* v = get(key);
        if (v && v->is_string()) return v->s;
        return std::nullopt;
    }

    std::optional<int64_t> opt_int(std::string_view key) const {
        const Value* v = get(key);
        if (!v) return std::nullopt;
        if (v->kind == Kind::Int) return v->i;
        if (v->kind == Kind::Float) {
            if (!std::isfinite(v->f) || std::trunc(v->f) != v->f) return std::nullopt;
            // Exact safe bounds for double -> int64_t conversion.
            if (v->f < -9223372036854775808.0 || v->f >= 9223372036854775808.0) return std::nullopt;
            return static_cast<int64_t>(v->f);
        }
        return std::nullopt;
    }

    int64_t int_or(std::string_view key, int64_t def = 0) const {
        return opt_int(key).value_or(def);
    }

    std::optional<bool> opt_bool(std::string_view key) const {
        const Value* v = get(key);
        if (v && v->kind == Kind::Bool) return v->b;
        return std::nullopt;
    }

    bool bool_or(std::string_view key, bool def = false) const {
        return opt_bool(key).value_or(def);
    }
};

// Non-ASCII lead byte at i. Zero means that the serializer will emit U+FFFD.
inline size_t utf8_width(std::string_view s, size_t i) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    size_t need = 0;
    uint32_t cp = 0;
    if ((c & 0xE0) == 0xC0) { need = 2; cp = c & 0x1F; }
    else if ((c & 0xF0) == 0xE0) { need = 3; cp = c & 0x0F; }
    else if ((c & 0xF8) == 0xF0) { need = 4; cp = c & 0x07; }
    bool valid = need > 0 && i + need <= s.size();
    if (valid) {
        for (size_t k = 1; k < need; ++k) {
            unsigned char cc = static_cast<unsigned char>(s[i + k]);
            if ((cc & 0xC0) != 0x80) { valid = false; break; }
            cp = (cp << 6) | (cc & 0x3F);
        }
    }
    if (valid) {
        if ((need == 2 && cp < 0x80) || (need == 3 && cp < 0x800) ||
            (need == 4 && (cp < 0x10000 || cp > 0x10FFFF)) ||
            (cp >= 0xD800 && cp <= 0xDFFF)) {
            valid = false;
        }
    }
    return valid ? need : 0;
}

// Normalize text before applying byte limits so escaping invalid bytes in JSON
// cannot expand the decoded response beyond its budget.
inline void repair_utf8(std::string& s) {
    size_t start = 0;
    std::string fixed;
    for (size_t i = 0; i < s.size();) {
        if (static_cast<unsigned char>(s[i]) < 0x80) {
            ++i;
        } else if (size_t n = utf8_width(s, i)) {
            i += n;
        } else {
            fixed.append(s, start, i - start);
            fixed += "\xEF\xBF\xBD";
            start = ++i;
        }
    }
    if (start) {
        fixed.append(s, start, s.size() - start);
        s = std::move(fixed);
    }
}

inline void append_escaped(std::string& out, std::string_view s) {
    out.push_back('"');
    for (size_t i = 0; i < s.size();) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        switch (c) {
            case '"': out += "\\\""; ++i; break;
            case '\\': out += "\\\\"; ++i; break;
            case '\b': out += "\\b"; ++i; break;
            case '\f': out += "\\f"; ++i; break;
            case '\n': out += "\\n"; ++i; break;
            case '\r': out += "\\r"; ++i; break;
            case '\t': out += "\\t"; ++i; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                    ++i;
                } else if (c < 0x80) {
                    out.push_back(static_cast<char>(c));
                    ++i;
                } else {
                    size_t need = utf8_width(s, i);
                    if (need) {
                        out.append(s.data() + i, need);
                        i += need;
                    } else {
                        out += "\xEF\xBF\xBD";
                        ++i;
                    }
                }
                break;
        }
    }
    out.push_back('"');
}

inline void dump_to(const Value& v, std::string& out) {
    switch (v.kind) {
        case Kind::Null: out += "null"; break;
        case Kind::Bool: out += v.b ? "true" : "false"; break;
        case Kind::Int: out += std::to_string(v.i); break;
        case Kind::Float: {
            if (!std::isfinite(v.f)) {
                out += "null";
                break;
            }
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.17g", v.f);
            out += buf;
            break;
        }
        case Kind::String: append_escaped(out, v.s); break;
        case Kind::Array:
            out.push_back('[');
            for (size_t idx = 0; idx < v.arr.size(); ++idx) {
                if (idx) out.push_back(',');
                dump_to(v.arr[idx], out);
            }
            out.push_back(']');
            break;
        case Kind::Object:
            out.push_back('{');
            for (size_t idx = 0; idx < v.obj.size(); ++idx) {
                if (idx) out.push_back(',');
                append_escaped(out, v.obj[idx].first);
                out.push_back(':');
                dump_to(v.obj[idx].second, out);
            }
            out.push_back('}');
            break;
    }
}

inline std::string dump(const Value& v) {
    std::string out;
    out.reserve(128);
    dump_to(v, out);
    return out;
}

class Parser {
public:
    explicit Parser(std::string_view src) : src_(src) {}

    bool parse(Value& out, std::string& err) {
        skip_ws();
        if (!parse_value(out, err, 0)) return false;
        skip_ws();
        if (pos_ != src_.size()) {
            err = "unexpected trailing characters at byte " + std::to_string(pos_);
            return false;
        }
        return true;
    }

private:
    static constexpr int kMaxDepth = 128;
    std::string_view src_;
    size_t pos_ = 0;

    void skip_ws() {
        while (pos_ < src_.size()) {
            char c = src_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++pos_;
            else break;
        }
    }

    static void append_utf8(std::string& out, uint32_t cp) {
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    bool parse_hex4(uint32_t& out) {
        if (pos_ + 4 > src_.size()) return false;
        uint32_t v = 0;
        for (int k = 0; k < 4; ++k) {
            char c = src_[pos_ + static_cast<size_t>(k)];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(10 + c - 'a');
            else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(10 + c - 'A');
            else return false;
        }
        pos_ += 4;
        out = v;
        return true;
    }

    bool parse_string(std::string& out, std::string& err) {
        if (pos_ >= src_.size() || src_[pos_] != '"') {
            err = "expected '\"'";
            return false;
        }
        ++pos_;
        out.clear();
        while (pos_ < src_.size()) {
            char c = src_[pos_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos_ >= src_.size()) {
                    err = "unterminated escape";
                    return false;
                }
                char e = src_[pos_++];
                switch (e) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        uint32_t cp = 0;
                        if (!parse_hex4(cp)) {
                            err = "invalid \\u escape";
                            return false;
                        }
                        if (cp >= 0xDC00 && cp <= 0xDFFF) {
                            err = "unpaired low surrogate";
                            return false;
                        }
                        if (cp >= 0xD800 && cp <= 0xDBFF) {
                            if (pos_ + 2 > src_.size() || src_[pos_] != '\\' || src_[pos_ + 1] != 'u') {
                                err = "unpaired high surrogate";
                                return false;
                            }
                            pos_ += 2;
                            uint32_t low = 0;
                            if (!parse_hex4(low) || low < 0xDC00 || low > 0xDFFF) {
                                err = "invalid surrogate pair";
                                return false;
                            }
                            cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                        }
                        append_utf8(out, cp);
                        break;
                    }
                    default:
                        err = "invalid escape character";
                        return false;
                }
            } else if (static_cast<unsigned char>(c) < 0x20) {
                err = "unescaped control character in string";
                return false;
            } else {
                out.push_back(c);
            }
        }
        err = "unterminated string";
        return false;
    }

    bool parse_number(Value& out, std::string& err) {
        size_t start = pos_;
        if (src_[pos_] == '-') ++pos_;
        if (pos_ >= src_.size()) {
            err = "invalid number";
            return false;
        }
        if (src_[pos_] == '0') {
            ++pos_;
        } else if (src_[pos_] >= '1' && src_[pos_] <= '9') {
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') ++pos_;
        } else {
            err = "invalid number";
            return false;
        }
        bool is_float = false;
        if (pos_ < src_.size() && src_[pos_] == '.') {
            is_float = true;
            ++pos_;
            if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9') {
                err = "invalid fractional number";
                return false;
            }
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') ++pos_;
        }
        if (pos_ < src_.size() && (src_[pos_] == 'e' || src_[pos_] == 'E')) {
            is_float = true;
            ++pos_;
            if (pos_ < src_.size() && (src_[pos_] == '+' || src_[pos_] == '-')) ++pos_;
            if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9') {
                err = "invalid exponent";
                return false;
            }
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') ++pos_;
        }
        std::string_view tok = src_.substr(start, pos_ - start);
        if (!is_float) {
            int64_t iv = 0;
            auto res = std::from_chars(tok.data(), tok.data() + tok.size(), iv);
            if (res.ec == std::errc{}) {
                out = Value(iv);
                return true;
            }
        }
        std::string tmp(tok);
        char* end = nullptr;
        errno = 0;
        double dv = std::strtod(tmp.c_str(), &end);
        // Reject overflow (!isfinite), but allow finite subnormal/underflow values (e.g. 5e-324, 1e-400).
        if (end == tmp.c_str() || !std::isfinite(dv)) {
            err = "number out of range or invalid";
            return false;
        }
        out = Value(dv);
        return true;
    }

    bool parse_value(Value& out, std::string& err, int depth) {
        if (depth > kMaxDepth) {
            err = "JSON nesting too deep";
            return false;
        }
        if (pos_ >= src_.size()) {
            err = "unexpected end of JSON input";
            return false;
        }
        char c = src_[pos_];
        if (c == 'n') {
            if (src_.substr(pos_, 4) == "null") {
                pos_ += 4;
                out = Value(nullptr);
                return true;
            }
            err = "expected null";
            return false;
        }
        if (c == 't') {
            if (src_.substr(pos_, 4) == "true") {
                pos_ += 4;
                out = Value(true);
                return true;
            }
            err = "expected true";
            return false;
        }
        if (c == 'f') {
            if (src_.substr(pos_, 5) == "false") {
                pos_ += 5;
                out = Value(false);
                return true;
            }
            err = "expected false";
            return false;
        }
        if (c == '"') {
            out.kind = Kind::String;
            return parse_string(out.s, err);
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            return parse_number(out, err);
        }
        if (c == '[') {
            ++pos_;
            out = Value::array();
            skip_ws();
            if (pos_ < src_.size() && src_[pos_] == ']') {
                ++pos_;
                return true;
            }
            for (;;) {
                skip_ws();
                Value elem;
                if (!parse_value(elem, err, depth + 1)) return false;
                out.arr.push_back(std::move(elem));
                skip_ws();
                if (pos_ >= src_.size()) {
                    err = "unterminated array";
                    return false;
                }
                if (src_[pos_] == ']') {
                    ++pos_;
                    return true;
                }
                if (src_[pos_] != ',') {
                    err = "expected ',' or ']'";
                    return false;
                }
                ++pos_;
            }
        }
        if (c == '{') {
            ++pos_;
            out = Value::object();
            skip_ws();
            if (pos_ < src_.size() && src_[pos_] == '}') {
                ++pos_;
                return true;
            }
            for (;;) {
                skip_ws();
                std::string key;
                if (!parse_string(key, err)) return false;
                skip_ws();
                if (pos_ >= src_.size() || src_[pos_] != ':') {
                    err = "expected ':' after object key";
                    return false;
                }
                ++pos_;
                skip_ws();
                Value val;
                if (!parse_value(val, err, depth + 1)) return false;
                out.obj.emplace_back(std::move(key), std::move(val));
                skip_ws();
                if (pos_ >= src_.size()) {
                    err = "unterminated object";
                    return false;
                }
                if (src_[pos_] == '}') {
                    ++pos_;
                    return true;
                }
                if (src_[pos_] != ',') {
                    err = "expected ',' or '}'";
                    return false;
                }
                ++pos_;
            }
        }
        err = std::string("unexpected character '") + c + "'";
        return false;
    }
};

inline bool parse(std::string_view src, Value& out, std::string& err) {
    Parser p(src);
    return p.parse(out, err);
}

}  // namespace cm::json
