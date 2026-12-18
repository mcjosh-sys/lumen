#include "json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace lumen {

const Json& Json::null_value() {
    static const Json v;
    return v;
}

const Json& Json::operator[](const char* key) const {
    if (type != Object) return null_value();
    for (const auto& m : members) {
        if (m.first == key) return m.second;
    }
    return null_value();
}

const Json& Json::operator[](size_t i) const {
    if (type != Array || i >= items.size()) return null_value();
    return items[i];
}

const std::string& Json::str() const {
    static const std::string empty;
    return type == String ? s : empty;
}

double Json::rational(double fallback) const {
    if (type != Array || items.size() != 2 || items[1].num() == 0) return fallback;
    return items[0].num() / items[1].num();
}

namespace {

struct Parser {
    const char* p;
    const char* end;
    std::string* err;
    const char* start;
    int depth = 0;

    bool fail(const char* what) {
        if (err && err->empty()) {
            char buf[96];
            snprintf(buf, sizeof buf, "%s at byte %ld", what, static_cast<long>(p - start));
            *err = buf;
        }
        return false;
    }

    void ws() {
        while (p < end && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')) p++;
    }

    bool lit(const char* word) {
        size_t n = strlen(word);
        if (static_cast<size_t>(end - p) < n || memcmp(p, word, n) != 0) return fail("bad literal");
        p += n;
        return true;
    }

    static void utf8(std::string& out, unsigned cp) {
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }

    bool hex4(unsigned* v) {
        if (end - p < 4) return fail("short \\u escape");
        *v = 0;
        for (int i = 0; i < 4; i++) {
            char c = *p++;
            *v <<= 4;
            if (c >= '0' && c <= '9') *v |= c - '0';
            else if (c >= 'a' && c <= 'f') *v |= c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') *v |= c - 'A' + 10;
            else return fail("bad \\u escape");
        }
        return true;
    }

    bool string(std::string& out) {
        if (p >= end || *p != '"') return fail("expected string");
        p++;
        while (p < end && *p != '"') {
            char c = *p++;
            if (c != '\\') { out += c; continue; }
            if (p >= end) return fail("bad escape");
            char e = *p++;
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
                    unsigned cp;
                    if (!hex4(&cp)) return false;
                    if (cp >= 0xD800 && cp < 0xDC00 && end - p >= 6 && p[0] == '\\' && p[1] == 'u') {
                        p += 2;
                        unsigned lo;
                        if (!hex4(&lo)) return false;
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    }
                    utf8(out, cp);
                    break;
                }
                default: return fail("bad escape");
            }
        }
        if (p >= end) return fail("unterminated string");
        p++;
        return true;
    }

    bool value(Json& v) {
        if (++depth > 64) return fail("nesting too deep");
        ws();
        if (p >= end) return fail("unexpected end");
        bool ok;
        switch (*p) {
            case '{': ok = object(v); break;
            case '[': ok = array(v); break;
            case '"': v.type = Json::String; ok = string(v.s); break;
            case 't': v.type = Json::Bool; v.b = true; ok = lit("true"); break;
            case 'f': v.type = Json::Bool; v.b = false; ok = lit("false"); break;
            case 'n': v.type = Json::Null; ok = lit("null"); break;
            default: ok = number(v); break;
        }
        depth--;
        return ok;
    }

    bool number(Json& v) {
        char buf[64];
        size_t n = 0;
        while (p + n < end && n < sizeof buf - 1 && strchr("+-0123456789.eE", p[n])) n++;
        if (n == 0) return fail("unexpected character");
        memcpy(buf, p, n);
        buf[n] = 0;
        char* e;
        v.type = Json::Number;
        v.n = strtod(buf, &e);
        if (e != buf + n) return fail("bad number");
        p += n;
        return true;
    }

    bool array(Json& v) {
        v.type = Json::Array;
        p++;
        ws();
        if (p < end && *p == ']') { p++; return true; }
        for (;;) {
            v.items.emplace_back();
            if (!value(v.items.back())) return false;
            ws();
            if (p < end && *p == ',') { p++; continue; }
            if (p < end && *p == ']') { p++; return true; }
            return fail("expected , or ]");
        }
    }

    bool object(Json& v) {
        v.type = Json::Object;
        p++;
        ws();
        if (p < end && *p == '}') { p++; return true; }
        for (;;) {
            ws();
            v.members.emplace_back();
            if (!string(v.members.back().first)) return false;
            ws();
            if (p >= end || *p != ':') return fail("expected :");
            p++;
            if (!value(v.members.back().second)) return false;
            ws();
            if (p < end && *p == ',') { p++; continue; }
            if (p < end && *p == '}') { p++; return true; }
            return fail("expected , or }");
        }
    }
};

}  // namespace

bool parse_json(const char* text, size_t len, Json* out, std::string* err) {
    Parser ps{text, text + len, err, text};
    *out = Json();
    if (!ps.value(*out)) return false;
    ps.ws();
    if (ps.p != ps.end) return ps.fail("trailing data");
    return true;
}

}  // namespace lumen
