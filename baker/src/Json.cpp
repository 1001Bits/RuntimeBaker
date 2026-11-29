// Faster Objects baker: a small JSON reader (UTF-8 in, values out) for bake plans.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "Json.h"

#include <charconv>
#include <cstdint>
#include <cstdio>

namespace fobj::bake {

namespace {

class Parser {
public:
    explicit Parser(std::string_view text) : s_(text) {}

    Json Document() {
        Json v = Value();
        Skip();
        if (p_ != s_.size()) {
            Fail("trailing characters");
        }
        return v;
    }

private:
    [[noreturn]] void Fail(const char* what) const {
        throw JsonError(std::string("JSON: ") + what + " at offset " + std::to_string(p_));
    }

    void Skip() {
        while (p_ < s_.size() && (s_[p_] == ' ' || s_[p_] == '\t' || s_[p_] == '\n' || s_[p_] == '\r')) {
            ++p_;
        }
    }

    bool Literal(std::string_view word) {
        if (s_.substr(p_, word.size()) == word) {
            p_ += word.size();
            return true;
        }
        return false;
    }

    Json Value() {
        if (++depth_ > 256) {
            Fail("nesting too deep");
        }
        Skip();
        if (p_ >= s_.size()) {
            Fail("unexpected end");
        }
        Json out;
        const char c = s_[p_];
        if (c == '{') {
            out = ObjectValue();
        } else if (c == '[') {
            out = ArrayValue();
        } else if (c == '"') {
            out = Json(StringValue());
        } else if (Literal("true")) {
            out = Json(true);
        } else if (Literal("false")) {
            out = Json(false);
        } else if (Literal("null")) {
            out = Json();
        } else {
            out = Json(Number());
        }
        --depth_;
        return out;
    }

    Json ObjectValue() {
        ++p_;
        Json::Object obj;
        Skip();
        if (p_ < s_.size() && s_[p_] == '}') {
            ++p_;
            return Json(std::move(obj));
        }
        for (;;) {
            Skip();
            if (p_ >= s_.size() || s_[p_] != '"') {
                Fail("expected key");
            }
            std::string key = StringValue();
            Skip();
            if (p_ >= s_.size() || s_[p_] != ':') {
                Fail("expected ':'");
            }
            ++p_;
            obj.insert_or_assign(std::move(key), Value());
            Skip();
            if (p_ < s_.size() && s_[p_] == ',') {
                ++p_;
                continue;
            }
            if (p_ < s_.size() && s_[p_] == '}') {
                ++p_;
                return Json(std::move(obj));
            }
            Fail("expected ',' or '}'");
        }
    }

    Json ArrayValue() {
        ++p_;
        Json::Array arr;
        Skip();
        if (p_ < s_.size() && s_[p_] == ']') {
            ++p_;
            return Json(std::move(arr));
        }
        for (;;) {
            arr.push_back(Value());
            Skip();
            if (p_ < s_.size() && s_[p_] == ',') {
                ++p_;
                continue;
            }
            if (p_ < s_.size() && s_[p_] == ']') {
                ++p_;
                return Json(std::move(arr));
            }
            Fail("expected ',' or ']'");
        }
    }

    static void PutUtf8(std::string& out, std::uint32_t cp) {
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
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

    std::uint32_t Hex4() {
        if (p_ + 4 > s_.size()) {
            Fail("short \\u escape");
        }
        std::uint32_t v = 0;
        const auto r = std::from_chars(s_.data() + p_, s_.data() + p_ + 4, v, 16);
        if (r.ptr != s_.data() + p_ + 4) {
            Fail("bad \\u escape");
        }
        p_ += 4;
        return v;
    }

    std::string StringValue() {
        ++p_;
        std::string out;
        while (p_ < s_.size()) {
            const char c = s_[p_++];
            if (c == '"') {
                return out;
            }
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (p_ >= s_.size()) {
                break;
            }
            const char e = s_[p_++];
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
                std::uint32_t cp = Hex4();
                if (cp >= 0xD800 && cp < 0xDC00 && p_ + 6 <= s_.size() && s_[p_] == '\\' && s_[p_ + 1] == 'u') {
                    p_ += 2;
                    const std::uint32_t lo = Hex4();
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                }
                PutUtf8(out, cp);
                break;
            }
            default: Fail("bad escape");
            }
        }
        Fail("unterminated string");
    }

    double Number() {
        const std::size_t start = p_;
        while (p_ < s_.size()) {
            const char c = s_[p_];
            if ((c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.' || c == 'e' || c == 'E') {
                ++p_;
            } else {
                break;
            }
        }
        double v = 0.0;
        const auto r = std::from_chars(s_.data() + start, s_.data() + p_, v);
        if (start == p_ || r.ptr != s_.data() + p_) {
            p_ = start;
            Fail("bad value");
        }
        return v;
    }

    std::string_view s_;
    std::size_t p_ = 0;
    int depth_ = 0;
};

}  // namespace

Json Json::Parse(std::string_view text) { return Parser(text).Document(); }

bool Json::AsBool() const {
    if (!IsBool()) {
        throw JsonError("JSON: expected bool");
    }
    return std::get<bool>(value_);
}

double Json::AsNumber() const {
    if (!IsNumber()) {
        throw JsonError("JSON: expected number");
    }
    return std::get<double>(value_);
}

const std::string& Json::AsString() const {
    if (!IsString()) {
        throw JsonError("JSON: expected string");
    }
    return std::get<std::string>(value_);
}

const Json::Array& Json::AsArray() const {
    if (!IsArray()) {
        throw JsonError("JSON: expected array");
    }
    return *std::get<std::shared_ptr<Array>>(value_);
}

const Json::Object& Json::AsObject() const {
    if (!IsObject()) {
        throw JsonError("JSON: expected object");
    }
    return *std::get<std::shared_ptr<Object>>(value_);
}

const Json* Json::Get(std::string_view key) const {
    if (!IsObject()) {
        return nullptr;
    }
    const Object& o = AsObject();
    const auto it = o.find(key);
    return it == o.end() ? nullptr : &it->second;
}

const Json& Json::At(std::string_view key) const {
    const Json* v = Get(key);
    if (!v) {
        throw JsonError("JSON: missing member '" + std::string(key) + "'");
    }
    return *v;
}

double Json::NumberOr(std::string_view key, double fallback) const {
    const Json* v = Get(key);
    return v && v->IsNumber() ? v->AsNumber() : fallback;
}

bool Json::BoolOr(std::string_view key, bool fallback) const {
    const Json* v = Get(key);
    return v && v->IsBool() ? v->AsBool() : fallback;
}

std::string Json::StringOr(std::string_view key, std::string fallback) const {
    const Json* v = Get(key);
    return v && v->IsString() ? v->AsString() : fallback;
}

std::string JsonQuote(std::string_view s) {
    std::string out = "\"";
    for (const char c : s) {
        if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back(c);
        } else if (static_cast<unsigned char>(c) < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned>(static_cast<unsigned char>(c)));
            out += buf;
        } else {
            out.push_back(c);
        }
    }
    out.push_back('"');
    return out;
}

std::uint32_t ParseHex32(std::string_view s) {
    if (s.starts_with("0x") || s.starts_with("0X")) {
        s.remove_prefix(2);
    }
    std::uint32_t v = 0;
    const auto r = std::from_chars(s.data(), s.data() + s.size(), v, 16);
    if (s.empty() || r.ptr != s.data() + s.size()) {
        throw JsonError("bad hex value '" + std::string(s) + "'");
    }
    return v;
}

}  // namespace fobj::bake
