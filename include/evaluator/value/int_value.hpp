#pragma once

#include "parser/ap_int.hpp"
#include "value.hpp"

/// @class `IntValue`
/// @brief Represents compile-time integer values
class IntValue : public Value {
  public:
    explicit IntValue(const Hash &hash, const PosTriple &pos, const APInt &value) :
        Value(hash, pos, Type::get_primitive_type("int")),
        value(value) {}

    Variation get_variation() const override {
        return Variation::INT;
    }

    std::string to_string([[maybe_unused]] const bool include_wrappers) const override {
        return value.to_string();
    }

    /// @var `value`
    /// @brief The compile-time integer value
    APInt value;
};
