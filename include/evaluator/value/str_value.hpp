#pragma once

#include "value.hpp"

/// @class `StrValue`
/// @brief Represents compile-time known string values
class StrValue : public Value {
  public:
    explicit StrValue(const Hash &hash, const PosTriple &pos, const std::string &value) :
        Value(hash, pos, Type::get_primitive_type("type.flint.str.lit")),
        value(value) {}

    Variation get_variation() const override {
        return Variation::STR;
    }

    std::string to_string(const bool include_wrappers) const override {
        if (!include_wrappers) {
            return value;
        }
        return "\"" + value + "\"";
    }

    /// @var `value`
    /// @brief The compile-time string value
    std::string value;
};
