// Minimal JSON DOM for LBF manifests (no exceptions: a parse error leaves a message in err).
#pragma once

#include <stddef.h>

#include <string>
#include <utility>
#include <vector>

namespace lumen {

struct Json {
    enum Type { Null, Bool, Number, String, Array, Object };
    Type type = Null;
    bool b = false;
    double n = 0;
    std::string s;
    std::vector<Json> items;                             // Array
    std::vector<std::pair<std::string, Json>> members;   // Object, in file order

    // Lookups return a shared null value when the key, index or type does not match.
    const Json& operator[](const char* key) const;
    const Json& operator[](size_t i) const;
    size_t size() const { return type == Array ? items.size() : type == Object ? members.size() : 0; }
    bool is_null() const { return type == Null; }
    double num(double fallback = 0) const { return type == Number ? n : fallback; }
    long long integer(long long fallback = 0) const { return type == Number ? static_cast<long long>(n) : fallback; }
    const std::string& str() const;
    // A [numerator, denominator] pair as a double (Camera2 Rational).
    double rational(double fallback = 0) const;

    static const Json& null_value();
};

// Parses text[0..len). Returns false with a message in *err on malformed input.
bool parse_json(const char* text, size_t len, Json* out, std::string* err);

}  // namespace lumen
