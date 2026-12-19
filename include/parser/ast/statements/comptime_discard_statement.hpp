#pragma once

#include "evaluator/value/value.hpp"
#include "statement_node.hpp"
#include <optional>
#include <utility>

/// class `ComptimeDiscardStatement`
/// @brief Represents statements which were evaluated at comptime and now no longer need to have code generated for them, but we still want
/// to keep them so that we can visually see the evaluated + discarded statements in the AST
class ComptimeDiscardStatement : public StatementNode {
  public:
    ComptimeDiscardStatement(                               //
        const Hash &hash,                                   //
        const token_slice &tokens,                          //
        std::unique_ptr<StatementNode> &&original,          //
        const std::optional<std::shared_ptr<Value>> &result //
        ) :
        StatementNode(hash, tokens),
        original(std::move(original)),
        result(result) {}

    // constructor
    ComptimeDiscardStatement() = delete;
    // deconstructor
    ~ComptimeDiscardStatement() override = default;
    // copy operations - deleted because of unique_ptr member
    ComptimeDiscardStatement(const ComptimeDiscardStatement &) = delete;
    ComptimeDiscardStatement &operator=(const ComptimeDiscardStatement &) = delete;
    // move operations
    ComptimeDiscardStatement(ComptimeDiscardStatement &&) = default;
    ComptimeDiscardStatement &operator=(ComptimeDiscardStatement &&) = default;

    Variation get_variation() const override {
        return Variation::COMPTIME_DISCARD;
    }

    /// @var `original`
    /// @brief The original statement which was "discarded" because it was fully evaluated at comptime already
    std::unique_ptr<StatementNode> original;

    /// @var `result`
    /// @brief The result of evaluating the original statement, if it had one
    std::optional<std::shared_ptr<Value>> result;
};
