#pragma once

#include "error/error_types/base_error.hpp"
#include "types.hpp"

class ErrSwitchDefaultUnreachable : public BaseError {
  public:
    ErrSwitchDefaultUnreachable(const ErrorType error_type, const Hash &file_hash, const PosTriple &pos) :
        BaseError(error_type, file_hash, pos.line, pos.column, pos.length) {}

    [[nodiscard]]
    std::string to_string() const override {
        std::ostringstream oss;
        oss << BaseError::to_string() << "├─ Default case of switch is unreachable\n";
        oss << "└─ The switch already handles all possible cases without the default branch, it can be removed";
        return oss.str();
    }

    [[nodiscard]]
    Diagnostic to_diagnostic() const override {
        Diagnostic d = BaseError::to_diagnostic();
        d.message = "Default case of switch is unreachable";
        return d;
    }
};
