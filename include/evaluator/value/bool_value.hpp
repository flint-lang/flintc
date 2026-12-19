#pragma once

#include "value.hpp"

/// @class `BoolValue`
/// @brief Represents compile-time known boolean values
class BoolValue : public Value {
  public:
    explicit BoolValue(const Hash &hash, const PosTriple &pos, const bool value) :
        Value(hash, pos, Type::get_primitive_type("bool")),
        value(value) {}

    Variation get_variation() const override {
        return Variation::BOOL;
    }

    std::string to_string([[maybe_unused]] const bool include_wrappers) const override {
        return value ? "true" : "false";
    }

    /// @var `value`
    /// @brief The compile-time boolean value
    bool value;
};
