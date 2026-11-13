#include "json.hpp"
#include "util.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>

namespace ve {

const Json& Json::operator[](const std::string& k) const {
    static Json n;
    if (t_ != Object) return n;
    for (auto& kv : obj_) if (kv.first == k) return kv.second;
    return n;
}
Json& Json::operator[](const std::string& k) {
    if (t_ != Object) *this = object();
    for (auto& kv : obj_) if (kv.first == k) return kv.second;
    obj_.emplace_back(k, Json());
    return obj_.back().second;
}
bool Json::has(const std::string& k) const {
    if (t_ != Object) return false;
    for (auto& kv : obj_) if (kv.first == k) return true;
    return false;
}
void Json::erase(const std::string& k) {
    for (size_t i = 0; i < obj_.size(); i++) if (obj_[i].first == k) { obj_.erase(obj_.begin() + i); return; }
}

namespace {
struct Parser {
    const char* p; const char* end; const char* begin; std::string err;
    void ws() {
        for (;;) {
            while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
            // allow // comments for hand/AI-written files
            if (p + 1 < end && p[0] == '/' && p[1] == '/') { while (p < end && *p != '\n') p++; continue; }
            break;
        }
    }
    bool fail(const char* m) {
        if (err.empty()) {
            int line = 1, col = 1;
            for (const char* q = begin; q < p; q++) { if (*q == '\n') { line++; col = 1; } else col++; }
            err = std::string(m) + " at line " + std::to_string(line) + ", col " + std::to_string(col);
        }
        return false;
    }
    bool str(std::string& o) {
        if (*p != '"') return fail("expected string");
        p++;
        while (p < end && *p != '"') {
            char c = *p++;
            if (c == '\\') {
                if (p >= end) return fail("bad escape");
                char e = *p++;
                switch (e) {
                    case 'n': o += '\n'; break; case 't': o += '\t'; break; case 'r': o += '\r'; break;
                    case 'b': o += '\b'; break; case 'f': o += '\f'; break;
                    case 'u': {
                        if (end - p < 4) return fail("bad \\u");
                        unsigned cp = (unsigned)strtoul(std::string(p, 4).c_str(), nullptr, 16); p += 4;
                        if (cp >= 0xD800 && cp < 0xDC00 && end - p >= 6 && p[0] == '\\' && p[1] == 'u') {
                            unsigned lo = (unsigned)strtoul(std::string(p + 2, 4).c_str(), nullptr, 16);
                            p += 6; cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        }
                        if (cp < 0x80) o += (char)cp;
                        else if (cp < 0x800) { o += (char)(0xC0 | (cp >> 6)); o += (char)(0x80 | (cp & 63)); }
                        else if (cp < 0x10000) { o += (char)(0xE0 | (cp >> 12)); o += (char)(0x80 | ((cp >> 6) & 63)); o += (char)(0x80 | (cp & 63)); }
                        else { o += (char)(0xF0 | (cp >> 18)); o += (char)(0x80 | ((cp >> 12) & 63)); o += (char)(0x80 | ((cp >> 6) & 63)); o += (char)(0x80 | (cp & 63)); }
                        break;
                    }
                    default: o += e;
                }
            } else o += c;
        }
        if (p >= end) return fail("unterminated string");
        p++;
        return true;
    }
    bool val(Json& o, int depth) {
        if (depth > 200) return fail("too deep");
        ws();
        if (p >= end) return fail("unexpected end");
        char c = *p;
        if (c == '{') {
            p++; o = Json::object(); ws();
            if (p < end && *p == '}') { p++; return true; }
            for (;;) {
                ws(); std::string k;
                if (!str(k)) return false;
                ws(); if (p >= end || *p != ':') return fail("expected ':'");
                p++;
                Json v; if (!val(v, depth + 1)) return false;
                o[k] = std::move(v);
                ws();
                if (p < end && *p == ',') { p++; ws(); if (p < end && *p == '}') { p++; return true; } continue; }
                if (p < end && *p == '}') { p++; return true; }
                return fail("expected ',' or '}'");
            }
        }
        if (c == '[') {
            p++; o = Json::array(); ws();
            if (p < end && *p == ']') { p++; return true; }
            for (;;) {
                Json v; if (!val(v, depth + 1)) return false;
                o.push(std::move(v));
                ws();
                if (p < end && *p == ',') { p++; ws(); if (p < end && *p == ']') { p++; return true; } continue; }
                if (p < end && *p == ']') { p++; return true; }
                return fail("expected ',' or ']'");
            }
        }
        if (c == '"') { std::string s; if (!str(s)) return false; o = Json(std::move(s)); return true; }
        if (!strncmp(p, "true", 4)) { p += 4; o = Json(true); return true; }
        if (!strncmp(p, "false", 5)) { p += 5; o = Json(false); return true; }
        if (!strncmp(p, "null", 4)) { p += 4; o = Json(); return true; }
        if (c == '-' || c == '+' || c == '.' || (c >= '0' && c <= '9')) {
            char* e; double d = strtod(p, &e);
            if (e == p) return fail("bad number");
            if (!std::isfinite(d)) return fail("number must be finite");  // strtod also accepts inf/nan
            p = e; o = Json(d); return true;
        }
        return fail("unexpected character");
    }
};

void escapeTo(std::string& o, const std::string& s) {
    o += '"';
    for (unsigned char c : s) {
        switch (c) {
            case '"': o += "\\\""; break; case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break; case '\r': o += "\\r"; break; case '\t': o += "\\t"; break;
            default:
                if (c < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); o += b; }
                else o += (char)c;
        }
    }
    o += '"';
}
bool isFlat(const Json& j) {  // arrays of scalars / small arrays printed on one line
    if (!j.isArr()) return false;
    for (auto& v : j.items()) {
        if (v.isObj()) return false;
        if (v.isArr()) { for (auto& w : v.items()) if (w.isArr() || w.isObj()) return false; }
    }
    return true;
}
}  // namespace

bool Json::parse(const std::string& text, Json& out, std::string* err) {
    Parser ps{text.data(), text.data() + text.size(), text.data(), {}};
    if (!ps.val(out, 0)) { if (err) *err = ps.err; return false; }
    ps.ws();
    if (ps.p != ps.end) { ps.fail("trailing characters"); if (err) *err = ps.err; return false; }
    return true;
}

void Json::dumpTo(std::string& o, int indent, int depth) const {
    auto nl = [&](int d) { if (indent > 0) { o += '\n'; o.append((size_t)d * indent, ' '); } };
    switch (t_) {
        case Null: o += "null"; break;
        case Bool: o += b_ ? "true" : "false"; break;
        case Number: {
            if (!std::isfinite(n_)) { o += "0"; break; }
            o += fmtNum(n_);
            break;
        }
        case String: escapeTo(o, s_); break;
        case Array: {
            if (arr_.empty()) { o += "[]"; break; }
            bool flat = indent <= 0 || isFlat(*this);
            o += '[';
            for (size_t i = 0; i < arr_.size(); i++) {
                if (i) o += flat && indent > 0 ? ", " : ",";
                if (!flat) nl(depth + 1);
                arr_[i].dumpTo(o, flat ? 0 : indent, depth + 1);
            }
            if (!flat) nl(depth);
            o += ']';
            break;
        }
        case Object: {
            if (obj_.empty()) { o += "{}"; break; }
            o += '{';
            for (size_t i = 0; i < obj_.size(); i++) {
                if (i) o += ',';
                nl(depth + 1);
                escapeTo(o, obj_[i].first);
                o += indent > 0 ? ": " : ":";
                obj_[i].second.dumpTo(o, indent, depth + 1);
            }
            nl(depth);
            o += '}';
            break;
        }
    }
}
std::string Json::dump(int indent) const {
    std::string o;
    dumpTo(o, indent, 0);
    return o;
}

}  // namespace ve
