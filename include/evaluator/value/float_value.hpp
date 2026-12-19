#pragma once

#include "parser/ap_float.hpp"
#include "value.hpp"

/// @class `FloatValue`
/// @brief Represents compile-time floating point values
class FloatValue : public Value {
  public:
    explicit FloatValue(const Hash &hash, const PosTriple &pos, const APFloat &value) :
        Value(hash, pos, Type::get_primitive_type("float")),
        value(value) {}

    Variation get_variation() const override {
        return Variation::FLOAT;
    }

    std::string to_string([[maybe_unused]] const bool include_wrappers) const override {
        return value.to_string();
    }

    /// @var `value`
    /// @brief The compile-time floating point value
    APFloat value;
};
