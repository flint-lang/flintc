#pragma once

#include "parser/ast/namespace.hpp"
#include "parser/type/group_type.hpp"
#include "value.hpp"

/// @class `GroupValue`
/// @brief Represents compile-time group values
class GroupValue : public Value {
  public:
    explicit GroupValue(const PosTriple &pos, Namespace *const ns, std::vector<std::shared_ptr<Value>> &values) :
        Value(ns->namespace_hash, pos, Type::get_primitive_type("void")),
        values(values) {
        std::vector<std::shared_ptr<Type>> types;
        for (const auto &value : this->values) {
            types.emplace_back(value->type);
        }
        std::shared_ptr<Type> group_type = std::make_shared<GroupType>(types);
        if (!ns->add_type(group_type)) {
            group_type = ns->get_type_from_str(group_type->to_string()).value();
        }
        type = group_type;
    }

    Variation get_variation() const override {
        return Variation::GROUP;
    }

    std::string to_string(const bool include_wrappers) const override {
        std::string str = "(";
        for (size_t i = 0; i < values.size(); i++) {
            if (i > 0) {
                str += ", ";
            }
            str += values.at(i)->to_string(include_wrappers);
        }
        str += ")";
        return str;
    }

    /// @var `values`
    /// @brief The compile-time group values
    std::vector<std::shared_ptr<Value>> values;
};
