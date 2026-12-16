// 의존성 없는 최소 JSON (파싱 + 직렬화).
// MCP 요청/응답과 known_mappings.json 읽기에 필요한 범위만 지원한다.
#pragma once
#include <cctype>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

struct Json {
    using Object = std::map<std::string, Json>;
    using Array = std::vector<Json>;
    std::variant<std::nullptr_t, bool, double, std::string, Array, Object> v;

    Json() : v(nullptr) {}
    Json(std::nullptr_t) : v(nullptr) {}
    Json(bool b) : v(b) {}
    Json(int i) : v((double)i) {}
    Json(long long i) : v((double)i) {}
    Json(double d) : v(d) {}
    Json(const char *s) : v(std::string(s)) {}
    Json(std::string s) : v(std::move(s)) {}
    Json(Array a) : v(std::move(a)) {}
    Json(Object o) : v(std::move(o)) {}

    bool is_null() const { return std::holds_alternative<std::nullptr_t>(v); }
    bool is_obj() const { return std::holds_alternative<Object>(v); }
    bool is_arr() const { return std::holds_alternative<Array>(v); }
    bool is_str() const { return std::holds_alternative<std::string>(v); }
    bool is_num() const { return std::holds_alternative<double>(v); }
    bool is_bool() const { return std::holds_alternative<bool>(v); }

    const Object &obj() const { return std::get<Object>(v); }
    Object &obj() { return std::get<Object>(v); }
    const Array &arr() const { return std::get<Array>(v); }
    Array &arr() { return std::get<Array>(v); }
    const std::string &str() const { return std::get<std::string>(v); }
    double num() const { return std::get<double>(v); }
    bool boolean() const { return std::get<bool>(v); }

    const Json &get(const std::string &key) const {
        static const Json null_value;
        if (!is_obj()) return null_value;
        auto it = obj().find(key);
        return it == obj().end() ? null_value : it->second;
    }
    std::string get_str(const std::string &key, const std::string &def = "") const {
        const Json &j = get(key);
        return j.is_str() ? j.str() : def;
    }
    long long get_int(const std::string &key, long long def = 0) const {
        const Json &j = get(key);
        return j.is_num() ? (long long)j.num() : def;
    }
    bool get_bool(const std::string &key, bool def = false) const {
        const Json &j = get(key);
        return j.is_bool() ? j.boolean() : def;
    }
    void set(const std::string &key, Json value) { obj()[key] = std::move(value); }
};

class JsonParser {
public:
    explicit JsonParser(const std::string &s) : s_(s) {}

    Json parse() {
        Json j = value();
        ws();
        if (i_ != s_.size()) throw std::runtime_error("trailing data");
        return j;
    }

private:
    const std::string &s_;
    size_t i_ = 0;

    char peek() const { return i_ < s_.size() ? s_[i_] : '\0'; }
    char next() { return i_ < s_.size() ? s_[i_++] : '\0'; }
    void ws() { while (i_ < s_.size() && std::isspace((unsigned char)s_[i_])) ++i_; }
    bool lit(const char *w) {
        size_t n = std::char_traits<char>::length(w);
        if (s_.compare(i_, n, w) == 0) { i_ += n; return true; }
        return false;
    }

    Json value() {
        ws();
        char c = peek();
        if (c == '{') return object();
        if (c == '[') return array();
        if (c == '"') return Json(string());
        if (lit("true")) return Json(true);
        if (lit("false")) return Json(false);
        if (lit("null")) return Json();
        return number();
    }

    Json object() {
        Json::Object o;
        next(); // {
        ws();
        if (peek() == '}') { next(); return Json(std::move(o)); }
        for (;;) {
            ws();
            std::string key = string();
            ws();
            if (next() != ':') throw std::runtime_error("expected :");
            o[key] = value();
            ws();
            char c = next();
            if (c == '}') break;
            if (c != ',') throw std::runtime_error("expected , or }");
        }
        return Json(std::move(o));
    }

    Json array() {
        Json::Array a;
        next(); // [
        ws();
        if (peek() == ']') { next(); return Json(std::move(a)); }
        for (;;) {
            a.push_back(value());
            ws();
            char c = next();
            if (c == ']') break;
            if (c != ',') throw std::runtime_error("expected , or ]");
        }
        return Json(std::move(a));
    }

    std::string string() {
        if (next() != '"') throw std::runtime_error("expected string");
        std::string out;
        while (i_ < s_.size()) {
            char c = next();
            if (c == '"') return out;
            if (c != '\\') { out += c; continue; }
            char e = next();
            switch (e) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    unsigned cp = (unsigned)std::stoul(s_.substr(i_, 4), nullptr, 16);
                    i_ += 4;
                    // UTF-16 서로게이트
                    if (cp >= 0xD800 && cp <= 0xDBFF && s_.compare(i_, 2, "\\u") == 0) {
                        unsigned lo = (unsigned)std::stoul(s_.substr(i_ + 2, 4), nullptr, 16);
                        i_ += 6;
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    }
                    append_utf8(out, cp);
                    break;
                }
                default: throw std::runtime_error("bad escape");
            }
        }
        throw std::runtime_error("unterminated string");
    }

    Json number() {
        size_t start = i_;
        while (i_ < s_.size() && (std::isdigit((unsigned char)s_[i_]) || s_[i_] == '-' || s_[i_] == '+' ||
                                 s_[i_] == '.' || s_[i_] == 'e' || s_[i_] == 'E'))
            ++i_;
        if (start == i_) throw std::runtime_error("expected value");
        return Json(std::stod(s_.substr(start, i_ - start)));
    }

    static void append_utf8(std::string &out, unsigned cp) {
        if (cp < 0x80) out += (char)cp;
        else if (cp < 0x800) {
            out += (char)(0xC0 | (cp >> 6));
            out += (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += (char)(0xE0 | (cp >> 12));
            out += (char)(0x80 | ((cp >> 6) & 0x3F));
            out += (char)(0x80 | (cp & 0x3F));
        } else {
            out += (char)(0xF0 | (cp >> 18));
            out += (char)(0x80 | ((cp >> 12) & 0x3F));
            out += (char)(0x80 | ((cp >> 6) & 0x3F));
            out += (char)(0x80 | (cp & 0x3F));
        }
    }
};

inline std::string json_escape(const std::string &s) {
    std::string out = "\"";
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof buf, "\\u%04x", c);
                    out += buf;
                } else {
                    out += (char)c;
                }
        }
    }
    out += '"';
    return out;
}

inline std::string json_dump(const Json &j, int indent = -1, int level = 0) {
    auto pad = [&](int lv) { return indent < 0 ? std::string() : std::string((size_t)(lv * indent), ' '); };
    auto nl = [&]() { return indent < 0 ? std::string() : "\n"; };
    if (j.is_null()) return "null";
    if (j.is_bool()) return j.boolean() ? "true" : "false";
    if (j.is_num()) {
        double d = j.num();
        if (d == (long long)d) return std::to_string((long long)d);
        char buf[64];
        std::snprintf(buf, sizeof buf, "%.10g", d);
        return buf;
    }
    if (j.is_str()) return json_escape(j.str());
    if (j.is_arr()) {
        const auto &a = j.arr();
        if (a.empty()) return "[]";
        std::string out = "[" + nl();
        for (size_t i = 0; i < a.size(); ++i) {
            out += pad(level + 1) + json_dump(a[i], indent, level + 1);
            if (i + 1 < a.size()) out += ",";
            out += nl();
        }
        return out + pad(level) + "]";
    }
    const auto &o = j.obj();
    if (o.empty()) return "{}";
    std::string out = "{" + nl();
    size_t i = 0;
    for (auto &[k, val] : o) {
        out += pad(level + 1) + json_escape(k) + (indent < 0 ? ":" : ": ") + json_dump(val, indent, level + 1);
        if (++i < o.size()) out += ",";
        out += nl();
    }
    return out + pad(level) + "}";
}
