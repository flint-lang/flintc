#include "evaluator/evaluator.hpp"

#include "evaluator/value/bool_value.hpp"
#include "lexer/lexer.hpp"
#include <string>

Evaluator::Core::Result Evaluator::Core::Assert::eval(Parser &parser, Env &env, std::vector<std::shared_ptr<Value>> args) {
    ASSERT(args.size() == 1);
    const std::shared_ptr<Value> &condition = args.front();
    ASSERT(condition->get_variation() == Value::Variation::BOOL);
    if (!condition->as<BoolValue>()->value) {
        std::string_view line = parser.source_code->data();
        size_t line_count = 1;
        while (!line.empty()) {
            if (line.front() == '\n') {
                line_count++;
            }
            line = line.substr(1);
            if (line_count == condition->pos.line) {
                break;
            }
        }
        // For every hard-tab before the column, decrement column by TAB_SIZE - 1
        uint32_t column = condition->pos.column - 1;
        for (size_t i = 0; i < column; i++) {
            if (line.at(i) == '\t') {
                column -= Lexer::TAB_SIZE - 1;
            }
        }
        uint32_t length = condition->pos.length;
        for (size_t i = 0; i < length; i++) {
            if (line.at(column + i) == '\t') {
                length -= Lexer::TAB_SIZE - 1;
            }
        }
        const std::string slice(line.substr(column, length));
        throw_comptime_error(env, "Comptime assertion failed", "Failed condition: " + YELLOW + slice + DEFAULT);
        return std::nullopt;
    }
    return std::vector<std::shared_ptr<Value>>{};
}
