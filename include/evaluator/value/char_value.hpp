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

    std::string to_string() const override {
        return "'" + std::string(value, 1) + "'";
    }

    /// @var `value`
    /// @brief The compile-time character value
    char value;
};
