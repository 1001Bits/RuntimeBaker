// Faster Objects baker: a small JSON reader (UTF-8 in, values out) for bake plans.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace fobj::bake {

class JsonError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class Json {
public:
    using Array = std::vector<Json>;
    using Object = std::map<std::string, Json, std::less<>>;

    Json() = default;
    explicit Json(bool b) : value_(b) {}
    explicit Json(double d) : value_(d) {}
    explicit Json(std::string s) : value_(std::move(s)) {}
    explicit Json(Array a) : value_(std::make_shared<Array>(std::move(a))) {}
    explicit Json(Object o) : value_(std::make_shared<Object>(std::move(o))) {}

    static Json Parse(std::string_view text);  // throws JsonError

    bool IsNull() const noexcept { return value_.index() == 0; }
    bool IsBool() const noexcept { return value_.index() == 1; }
    bool IsNumber() const noexcept { return value_.index() == 2; }
    bool IsString() const noexcept { return value_.index() == 3; }
    bool IsArray() const noexcept { return value_.index() == 4; }
    bool IsObject() const noexcept { return value_.index() == 5; }

    bool AsBool() const;
    double AsNumber() const;
    const std::string& AsString() const;
    const Array& AsArray() const;
    const Object& AsObject() const;

    // Object member access; Get returns nullptr when absent.
    const Json* Get(std::string_view key) const;
    const Json& At(std::string_view key) const;  // throws when absent
    double NumberOr(std::string_view key, double fallback) const;
    bool BoolOr(std::string_view key, bool fallback) const;
    std::string StringOr(std::string_view key, std::string fallback) const;

private:
    std::variant<std::monostate, bool, double, std::string, std::shared_ptr<Array>, std::shared_ptr<Object>> value_;
};

// JSON string literal (quoted, escaped) for writers.
std::string JsonQuote(std::string_view s);

// Parses a hex string such as "0000DB08" (form ids and keys are written as hex strings in plans).
std::uint32_t ParseHex32(std::string_view s);

}  // namespace fobj::bake
