#pragma once

#include "value.hpp"

/// @class `CharValue`
/// @brief Represents compile-time known character values
class CharValue : public Value {
  public:
    explicit CharValue(const Hash &hash, const PosTriple &pos, const char value) :
        Value(hash, pos, Type::get_primitive_type("u8")),
        value(value) {}

    Variation get_variation() const override {
        return Variation::CHAR;
    }

    std::string to_string(const bool include_wrappers) const override {
        if (!include_wrappers) {
            return std::string(1, value);
        }
        return "'" + std::string(1, value) + "'";
    }

    /// @var `value`
    /// @brief The compile-time character value
    char value;
};
