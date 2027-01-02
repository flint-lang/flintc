#pragma once

#include "error/error_types/base_error.hpp"
#include "types.hpp"

class ErrSwitchVariantNonexhaustive : public BaseError {
  public:
    ErrSwitchVariantNonexhaustive(                                                                        //
        const ErrorType error_type,                                                                       //
        const Hash &file_hash,                                                                            //
        const token_slice &tokens,                                                                        //
        const std::string &variant_type_string,                                                           //
        const std::vector<std::pair<std::optional<std::string>, std::shared_ptr<Type>>> &nonmatched_types //
        ) :
        BaseError(error_type, file_hash, tokens),
        variant_type_string(variant_type_string),
        nonmatched_types(nonmatched_types) {}

    [[nodiscard]]
    std::string to_string() const override {
        std::ostringstream oss;
        oss << BaseError::to_string() << "├─ Nonexhaustive variant switch detected. These cases are not handled:\n";
        for (auto it = nonmatched_types.begin(); it != nonmatched_types.end(); ++it) {
            const auto &[tag, type] = *it;
            if (it + 1 == nonmatched_types.end()) {
                oss << "│   └─ ";
            } else {
                oss << "│   ├─ ";
            }
            if (tag.has_value()) {
                oss << variant_type_string << "." << tag.value();
            } else {
                oss << type->to_string();
            }
            oss << "(value):\n";
        }
        oss << "└─ To resolve this, either add a default 'else:' case as a switch branch or handle all possible cases";
        return oss.str();
    }

    [[nodiscard]]
    Diagnostic to_diagnostic() const override {
        Diagnostic d = BaseError::to_diagnostic();
        d.message = "Nonexhaustive variant switch detected";
        return d;
    }

  private:
    std::string variant_type_string;
    std::vector<std::pair<std::optional<std::string>, std::shared_ptr<Type>>> nonmatched_types;
};
