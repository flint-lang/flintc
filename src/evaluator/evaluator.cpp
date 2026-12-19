#include "evaluator/evaluator.hpp"

#include "assert.hpp"
#include "evaluator/value/array_value.hpp"
#include "evaluator/value/bool_value.hpp"
#include "evaluator/value/char_value.hpp"
#include "evaluator/value/float_value.hpp"
#include "evaluator/value/group_value.hpp"
#include "evaluator/value/int_value.hpp"
#include "evaluator/value/str_value.hpp"
#include "parser/ast/expressions/array_access_node.hpp"
#include "parser/ast/expressions/call_node_expression.hpp"
#include "parser/ast/expressions/comptime_node.hpp"
#include "parser/ast/expressions/variable_node.hpp"
#include "parser/ast/statements/assignment_node.hpp"
#include "parser/ast/statements/call_node_statement.hpp"
#include "parser/ast/statements/declaration_node.hpp"
#include "parser/ast/statements/return_node.hpp"
#include "parser/ast/statements/statement_node.hpp"

#include "types.hpp"
#include <cstddef>
#include <filesystem>
#include <memory>
#include <variant>

std::pair<std::optional<std::shared_ptr<Value>>, bool> Evaluator::eval_function( //
    Parser &parser,                                                              //
    Env &caller,                                                                 //
    FunctionNode *const function,                                                //
    const Hash &call_hash,                                                       //
    const PosTriple &call_pos,                                                   //
    const std::vector<std::shared_ptr<Value>> &args                              //
) {
    if (!function->scope.has_value() || function->visibility == FunctionNode::Visibility::EXTERN) {
        return {std::nullopt, false};
    }
    if (args.size() != function->parameters.size()) {
        return {std::nullopt, false};
    }
    Env env;
    env.parent = &caller;
    env.function = function;
    env.call_hash = call_hash;
    env.call_pos = call_pos;
    for (size_t i = 0; i < args.size(); i++) {
        env.declare(function->parameters.at(i).name, args.at(i));
    }
    if (!eval_scope(parser, env, function->scope.value())) {
        return {std::nullopt, false};
    }
    return {env.result, true};
}

void Evaluator::throw_comptime_error(const Env &env, const std::string &name, const std::string &message) {
    std::cerr << RED << "Comptime Error" << DEFAULT << ": " << name << std::endl;
    std::cerr << "  │ » " << message << std::endl;

#define name_header " Name"
#define location_header " Location of Call"
    size_t max_name_len = sizeof(name_header);
    size_t max_location_len = sizeof(location_header);
    const Env *parent = &env;
    while (parent != nullptr) {
        const bool is_last = parent->parent == nullptr;
        const std::string frame_name = parent->function != nullptr ? parent->function->name : parent->frame_name;
        if (frame_name.size() > max_name_len) {
            max_name_len = frame_name.size();
        }
        const Hash &hash = is_last ? parent->function->file_hash : parent->call_hash;
        const uint32_t line = is_last ? parent->function->line : parent->call_pos.line;
        const uint32_t column = is_last ? parent->function->column : parent->call_pos.column;
        const std::filesystem::path &rel_path = std::filesystem::relative(hash.path);
        const std::string &normalized_path = Hash::normalize_file_path_string(rel_path.string());
        const std::string location_string = normalized_path + ":" + std::to_string(line) + ":" + std::to_string(column);
        if (location_string.size() > max_location_len) {
            max_location_len = location_string.size();
        }
        parent = parent->parent;
    }
    if (max_name_len % 2 != 0) {
        max_name_len++;
    }
    if (max_location_len % 2 != 0) {
        max_location_len++;
    }

    std::cerr << "  └─┬─";
    for (size_t i = 0; i < (max_name_len - sizeof(name_header)) / 2; i++) {
        std::cerr << "─";
    }
    std::cerr << name_header " ";
    for (size_t i = 0; i < (max_name_len - sizeof(name_header)) / 2; i++) {
        std::cerr << "─";
    }
    std::cerr << "─┬─";
    for (size_t i = 0; i < (max_location_len - sizeof(location_header)) / 2; i++) {
        std::cerr << "─";
    }
    std::cerr << location_header " ";
    for (size_t i = 0; i < (max_location_len - sizeof(location_header)) / 2; i++) {
        std::cerr << "─";
    }
    std::cerr << "─┐" << std::endl;

    parent = &env;
    while (parent != nullptr) {
        const bool is_last = parent->parent == nullptr;
        const std::string frame_name = parent->function != nullptr ? parent->function->name : parent->frame_name;
        const Hash &hash = is_last ? parent->function->file_hash : parent->call_hash;
        const uint32_t line = is_last ? parent->function->line : parent->call_pos.line;
        const uint32_t column = is_last ? parent->function->column : parent->call_pos.column;
        const std::filesystem::path &rel_path = std::filesystem::relative(hash.path);
        const std::string &normalized_path = Hash::normalize_file_path_string(rel_path.string());
        const std::string location_string = normalized_path + ":" + std::to_string(line) + ":" + std::to_string(column);
        if (is_last) {
            std::cerr << "    └ ";
        } else {
            std::cerr << "    ├ ";
        }
        std::cerr << frame_name << std::string(max_name_len - frame_name.size(), ' ') << "   ";
        std::cerr << location_string << std::string(max_location_len - location_string.size(), ' ');
        if (is_last) {
            std::cerr << " ┘";
        } else {
            std::cerr << " ┤";
        }
        std::cerr << std::endl;
        parent = parent->parent;
    }
}

bool Evaluator::eval_scope(Parser &parser, Env &env, std::shared_ptr<Scope> &scope) {
    Parser::Context ctx = Parser::Context{
        .env = env,
        .level = ContextLevel::COMPTIME,
        .scope = scope,
        .tokens = {},
    };
    return parser.parse_scope(ctx);
}

bool Evaluator::eval_stmt(Parser &parser, Env &env, StatementNode *const stmt) {
    switch (stmt->get_variation()) {
        case StatementNode::Variation::ARRAY_ASSIGNMENT: {
            auto *const node = stmt->as<ArrayAssignmentNode>();
            std::vector<size_t> indices;
            for (const auto &index_expr : node->indexing_expressions) {
                if (!eval_expr(parser, env, index_expr.get(), Mode::RVALUE)) {
                    return false;
                }
                if (!env.result.has_value()) {
                    return false;
                }
                ASSERT(env.result.value()->get_variation() == Value::Variation::INT);
                indices.emplace_back(                                                                                             //
                    env.result.value()->as<IntValue>()->value.to_uN<size_t>(index_expr->file_hash, index_expr->get_pos()).value() //
                );
            }
            if (!eval_expr(parser, env, node->expression.get(), Evaluator::Mode::RVALUE)) {
                return false;
            }
            if (!env.result.has_value()) {
                return false;
            }
            const std::shared_ptr<Value> rhs_value = env.result.value();
            env.result = std::nullopt;
            if (!eval_expr(parser, env, node->base_expr.get(), Evaluator::Mode::RVALUE)) {
                return false;
            }
            if (!env.result.has_value()) {
                return false;
            }
            ArrayValue *base = env.result.value()->as<ArrayValue>();
            std::optional<std::shared_ptr<Value> *> target = base->get_value_at(indices);
            if (!target.has_value()) {
                return false;
            }
            *(target.value()) = rhs_value;
            break;
        }
        case StatementNode::Variation::ASSIGNMENT: {
            auto *const node = stmt->as<AssignmentNode>();
            if (!eval_expr(parser, env, node->expression.get(), Mode::RVALUE) || !env.result.has_value()) {
                return false;
            }
            env.assign(node->name, env.result.value());
            break;
        }
        case StatementNode::Variation::BREAK:
            // TODO
            UNREACHABLE();
            break;
        case StatementNode::Variation::CALL: {
            // TODO: mut arguments currently only propagate writes through shared values (arrays). Once non-array mut values (data) exist,
            // arguments need to be evaluated as RLVALUEs so the callee can write back into the caller's slot
            auto *const node = stmt->as<CallNodeStatement>();
            std::vector<std::shared_ptr<Value>> args;
            for (size_t i = 0; i < node->arguments.size(); i++) {
                if (!eval_expr(parser, env, node->arguments.at(i).first.get(), Mode::RVALUE)) {
                    return false;
                }
                if (!env.result.has_value()) {
                    return false;
                }
                args.emplace_back(env.result.value());
            }
            if (node->function->visibility == FunctionNode::Visibility::CORE) {
                Env core_env;
                core_env.parent = &env;
                core_env.function = node->function;
                core_env.call_hash = node->file_hash;
                core_env.call_pos = node->get_pos();
                Core::Result result = Core::eval(parser, core_env, node->function, args);
                if (!result.has_value()) {
                    return false;
                }
                switch (result.value().size()) {
                    case 0:
                        env.result = std::nullopt;
                        break;
                    case 1:
                        env.result = result.value().front();
                        break;
                    default: {
                        env.result = std::make_shared<GroupValue>(                                      //
                            stmt->get_pos(), parser.file_node_ptr->file_namespace.get(), result.value() //
                        );
                        break;
                    }
                }
                return true;
            }
            const auto &[result, evaluated] = eval_function(parser, env, node->function, node->file_hash, node->get_pos(), args);
            if (!evaluated) {
                return false;
            }
            // A statement call is allowed to have no result, e.g. when calling a void function
            env.result = result;
            break;
        }
        case StatementNode::Variation::CALLABLE_CALL:
            // TODO
            UNREACHABLE();
            break;
        case StatementNode::Variation::CATCH:
            // TODO
            UNREACHABLE();
            break;
        case StatementNode::Variation::COMPTIME_DISCARD:
            // The wrapped statement was already fully evaluated at comptime, never evaluate it again
            break;
        case StatementNode::Variation::CONTINUE:
            // TODO
            UNREACHABLE();
            break;
        case StatementNode::Variation::DATA_FIELD_ASSIGNMENT:
            // TODO
            UNREACHABLE();
            break;
        case StatementNode::Variation::DECLARATION: {
            auto *const node = stmt->as<DeclarationNode>();
            if (!eval_expr(parser, env, node->initializer.get(), Mode::RVALUE) || !env.result.has_value()) {
                return false;
            }
            env.declare(node->name, env.result.value());
            break;
        }
        case StatementNode::Variation::DO_WHILE:
            // TODO
            UNREACHABLE();
            break;
        case StatementNode::Variation::ENHANCED_FOR_LOOP:
            // TODO
            UNREACHABLE();
            break;
        case StatementNode::Variation::FOR_LOOP:
            // TODO
            UNREACHABLE();
            break;
        case StatementNode::Variation::GROUP_ASSIGNMENT: {
            auto *const node = stmt->as<GroupAssignmentNode>();
            if (!eval_expr(parser, env, node->expression.get(), Mode::RVALUE) || !env.result.has_value()) {
                return false;
            }
            ASSERT(env.result.value()->get_variation() == Value::Variation::GROUP);
            const std::vector<std::shared_ptr<Value>> values = env.result.value()->as<GroupValue>()->values;
            env.result = std::nullopt;
            ASSERT(values.size() == node->assignees.size());
            for (size_t i = 0; i < values.size(); i++) {
                if (!eval_expr(parser, env, node->assignees.at(i).get(), Mode::LVALUE) || env.lvalue_stack.empty()) {
                    return false;
                }
                std::shared_ptr<Value> *const slot = env.lvalue_stack.top();
                env.lvalue_stack.pop();
                *slot = values.at(i);
            }
            break;
        }
        case StatementNode::Variation::GROUP_DECLARATION:
            // TODO
            UNREACHABLE();
            break;
        case StatementNode::Variation::GROUPED_ARRAY_ASSIGNMENT:
            // TODO
            UNREACHABLE();
            break;
        case StatementNode::Variation::GROUPED_DATA_FIELD_ASSIGNMENT:
            // TODO
            UNREACHABLE();
            break;
        case StatementNode::Variation::IF: {
            auto *const node = stmt->as<IfNode>();
            if (!eval_expr(parser, env, node->condition.get(), Mode::RVALUE) || !env.result.has_value()) {
                return false;
            }
            ASSERT(env.result.value()->get_variation() == Value::Variation::BOOL);
            if (env.result.value()->as<BoolValue>()->value) {
                env.result = std::nullopt;
                return eval_scope(parser, env, node->then_scope);
            }

            std::optional<std::variant<std::unique_ptr<IfNode>, std::shared_ptr<Scope>>> *else_scope = &node->else_scope;
            while (else_scope->has_value()) {
                env.result = std::nullopt;
                if (std::holds_alternative<std::shared_ptr<Scope>>(else_scope->value())) {
                    return eval_scope(parser, env, std::get<std::shared_ptr<Scope>>(else_scope->value()));
                }

                auto &else_if = std::get<std::unique_ptr<IfNode>>(else_scope->value());
                if (!eval_expr(parser, env, else_if->condition.get(), Mode::RVALUE) || !env.result.has_value()) {
                    return false;
                }
                ASSERT(env.result.value()->get_variation() == Value::Variation::BOOL);
                if (env.result.value()->as<BoolValue>()->value) {
                    env.result = std::nullopt;
                    return eval_scope(parser, env, else_if->then_scope);
                }
                else_scope = &else_if->else_scope;
            }
            break;
        } break;
        case StatementNode::Variation::INSTANCE_CALL:
            // TODO
            UNREACHABLE();
            break;
        case StatementNode::Variation::RETURN: {
            const auto *node = stmt->as<ReturnNode>();
            env.mode = Env::Mode::RETURN;
            env.result = std::nullopt;
            if (node->return_value.has_value()) {
                return eval_expr(parser, env, node->return_value.value().get(), Mode::RVALUE);
            }
            break;
        }
        case StatementNode::Variation::SWITCH:
            // TODO
            UNREACHABLE();
            break;
        case StatementNode::Variation::THROW:
            // TODO
            UNREACHABLE();
            break;
        case StatementNode::Variation::UNARY_OP:
            return eval_unary_op(parser, env, stmt->as<UnaryOpStatement>(), stmt->as<UnaryOpStatement>());
        case StatementNode::Variation::WHILE:
            // TODO
            UNREACHABLE();
            break;
    }
    return true;
}

bool Evaluator::eval_expr(Parser &parser, Env &env, ExpressionNode *const expr, const Mode mode) {
    switch (expr->get_variation()) {
        case ExpressionNode::Variation::ARRAY_ACCESS: {
            auto *const node = expr->as<ArrayAccessNode>();
            std::vector<size_t> indices;
            for (const auto &index_expr : node->indexing_expressions) {
                if (!eval_expr(parser, env, index_expr.get(), Mode::RVALUE)) {
                    return false;
                }
                if (!env.result.has_value()) {
                    return false;
                }
                ASSERT(env.result.value()->get_variation() == Value::Variation::INT);
                indices.emplace_back(                                                                                             //
                    env.result.value()->as<IntValue>()->value.to_uN<size_t>(index_expr->file_hash, index_expr->get_pos()).value() //
                );
            }
            env.result = std::nullopt;
            if (!eval_expr(parser, env, node->base_expr.get(), Evaluator::Mode::RVALUE)) {
                return false;
            }
            if (!env.result.has_value()) {
                return false;
            }
            ArrayValue *base = env.result.value()->as<ArrayValue>();
            std::optional<std::shared_ptr<Value> *> target = base->get_value_at(indices);
            if (!target.has_value()) {
                return false;
            }
            switch (mode) {
                case Mode::RVALUE:
                    env.result = *target.value();
                    break;
                case Mode::LVALUE:
                    env.lvalue_stack.emplace(target.value());
                    break;
                case Mode::RLVALUE:
                    env.result = *target.value();
                    env.lvalue_stack.emplace(target.value());
                    break;
            }
            break;
        }
        case ExpressionNode::Variation::ARRAY_INITIALIZER: {
            ASSERT(mode == Mode::RVALUE);
            auto *const node = expr->as<ArrayInitializerNode>();
            std::vector<size_t> sizes;
            for (const auto &length_expr : node->length_expressions) {
                if (!eval_expr(parser, env, length_expr.get(), Mode::RVALUE)) {
                    return false;
                }
                if (!env.result.has_value()) {
                    return false;
                }
                ASSERT(env.result.value()->get_variation() == Value::Variation::INT);
                sizes.emplace_back(                                                                                                 //
                    env.result.value()->as<IntValue>()->value.to_uN<size_t>(length_expr->file_hash, length_expr->get_pos()).value() //
                );
            }
            if (!eval_expr(parser, env, node->initializer_value.get(), Mode::RVALUE)) {
                return false;
            }
            if (!env.result.has_value()) {
                return false;
            }
            std::shared_ptr<Type> array_type = std::make_shared<ArrayType>(sizes.size(), node->element_type, sizes);
            if (!parser.file_node_ptr->file_namespace->add_type(array_type)) {
                array_type = parser.file_node_ptr->file_namespace->get_type_from_str(array_type->to_string()).value();
            }
            env.result = make_shared<ArrayValue>(expr->file_hash, expr->get_pos(), env.result.value(), array_type);
            break;
        }
        case ExpressionNode::Variation::BINARY_OP:
            ASSERT(mode == Mode::RVALUE);
            return eval_binop(parser, env, expr->as<BinaryOpNode>());
        case ExpressionNode::Variation::CALL: {
            ASSERT(mode == Mode::RVALUE);
            // TODO: mut arguments currently only propagate writes through shared values (arrays). Once non-array mut values (data) exist,
            // arguments need to be evaluated as RLVALUEs so the callee can write back into the caller's slot
            auto *const node = expr->as<CallNodeExpression>();
            std::vector<std::shared_ptr<Value>> args;
            for (size_t i = 0; i < node->arguments.size(); i++) {
                if (!eval_expr(parser, env, node->arguments.at(i).first.get(), Mode::RVALUE)) {
                    return false;
                }
                if (!env.result.has_value()) {
                    return false;
                }
                args.emplace_back(env.result.value());
            }
            if (node->function->visibility == FunctionNode::Visibility::CORE) {
                Env core_env;
                core_env.parent = &env;
                core_env.function = node->function;
                core_env.call_hash = node->file_hash;
                core_env.call_pos = node->get_pos();
                Core::Result result = Core::eval(parser, core_env, node->function, args);
                if (!result.has_value()) {
                    return false;
                }
                switch (result.value().size()) {
                    case 0:
                        env.result = std::nullopt;
                        break;
                    case 1:
                        env.result = result.value().front();
                        break;
                    default: {
                        env.result =
                            std::make_shared<GroupValue>(expr->get_pos(), parser.file_node_ptr->file_namespace.get(), result.value());
                        break;
                    }
                }
                return true;
            }
            const auto &[result, evaluated] = eval_function(parser, env, node->function, node->file_hash, node->get_pos(), args);
            if (!evaluated) {
                return false;
            }
            if (!result.has_value()) {
                return false;
            }
            env.result = result;
            break;
        }
        case ExpressionNode::Variation::CALLABLE_CALL:
            // TODO
            UNREACHABLE();
            break;
        case ExpressionNode::Variation::COMPTIME:
            ASSERT(mode == Mode::RVALUE);
            env.result = expr->as<ComptimeNode>()->value;
            return true;
        case ExpressionNode::Variation::DATA_ACCESS:
            // TODO
            UNREACHABLE();
            break;
        case ExpressionNode::Variation::GROUP_EXPRESSION: {
            ASSERT(mode == Mode::RVALUE);
            auto *const node = expr->as<GroupExpressionNode>();
            std::vector<std::shared_ptr<Value>> results;
            for (const auto &e : node->expressions) {
                if (!eval_expr(parser, env, e.get(), mode) || !env.result.has_value()) {
                    return false;
                }
                results.emplace_back(env.result.value());
            }
            env.result = std::make_shared<GroupValue>(expr->get_pos(), expr->file_hash.get_namespace(), results);
            break;
        }
        case ExpressionNode::Variation::GROUPED_ARRAY_ACCESS:
            // TODO
            UNREACHABLE();
            break;
        case ExpressionNode::Variation::GROUPED_DATA_ACCESS:
            // TODO
            UNREACHABLE();
            break;
        case ExpressionNode::Variation::FUNCTION_REFERENCE:
            // TODO
            UNREACHABLE();
            break;
        case ExpressionNode::Variation::INITIALIZER:
            // TODO
            UNREACHABLE();
            break;
        case ExpressionNode::Variation::INLINE_ARRAY_INITIALIZER:
            UNREACHABLE();
            break;
        case ExpressionNode::Variation::INSTANCE_CALL:
            // TODO
            UNREACHABLE();
            break;
        case ExpressionNode::Variation::LITERAL:
            ASSERT(mode == Mode::RVALUE);
            return eval_literal(env, expr->as<LiteralNode>());
        case ExpressionNode::Variation::OPTIONAL_CHAIN:
            // TODO
            UNREACHABLE();
            break;
        case ExpressionNode::Variation::OPTIONAL_UNWRAP:
            // TODO
            UNREACHABLE();
            break;
        case ExpressionNode::Variation::RANGE_EXPRESSION:
            // TODO
            UNREACHABLE();
            break;
        case ExpressionNode::Variation::STRING_INTERPOLATION:
            return eval_string_interpolation(parser, env, expr->as<StringInterpolationNode>());
        case ExpressionNode::Variation::SWITCH_EXPRESSION:
            // TODO
            UNREACHABLE();
            break;
        case ExpressionNode::Variation::SWITCH_DEFAULT:
            // TODO
            UNREACHABLE();
            break;
        case ExpressionNode::Variation::SWITCH_MATCH:
            // TODO
            UNREACHABLE();
            break;
        case ExpressionNode::Variation::TYPE_CAST:
            return eval_expr(parser, env, expr->as<TypeCastNode>()->expr.get(), mode);
        case ExpressionNode::Variation::TYPE:
            // TODO
            UNREACHABLE();
            break;
        case ExpressionNode::Variation::UNARY_OP:
            ASSERT(mode == Mode::RVALUE);
            return eval_unary_op(parser, env, expr->as<UnaryOpExpression>(), expr->as<UnaryOpExpression>());
        case ExpressionNode::Variation::VARIABLE: {
            std::optional<std::shared_ptr<Value> *> addr = env.lookup(expr->as<VariableNode>()->name);
            if (!addr.has_value()) {
                return false;
            }
            switch (mode) {
                case Mode::RVALUE:
                    env.result = *addr.value();
                    break;
                case Mode::LVALUE:
                    env.lvalue_stack.emplace(addr.value());
                    break;
                case Mode::RLVALUE:
                    env.result = *addr.value();
                    env.lvalue_stack.emplace(addr.value());
                    break;
            }
            return true;
        }
        case ExpressionNode::Variation::VARIANT_EXTRACTION:
            // TODO
            UNREACHABLE();
            break;
        case ExpressionNode::Variation::VARIANT_UNWRAP:
            // TODO
            UNREACHABLE();
            break;
    }
    return true;
}

bool Evaluator::eval_string_interpolation(Parser &parser, Env &env, StringInterpolationNode *const interpol) {
    std::stringstream built_string;
    for (const auto &elem : interpol->string_content) {
        if (std::holds_alternative<std::unique_ptr<LiteralNode>>(elem)) {
            const auto &lit = std::get<std::unique_ptr<LiteralNode>>(elem);
            ASSERT(std::holds_alternative<LitStr>(lit->value));
            built_string << std::get<LitStr>(lit->value).value;
        } else {
            const auto &expr_ptr = std::get<std::unique_ptr<ExpressionNode>>(elem);
            const bool expr_evaluated = eval_expr(parser, env, expr_ptr.get(), Mode::RVALUE);
            const auto expr = env.result;
            env.result = std::nullopt;

            if (!expr_evaluated || !expr.has_value()) {
                return false;
            }
            built_string << expr.value()->to_string(false);
        }
    }
    env.result = std::make_shared<StrValue>(interpol->file_hash, interpol->get_pos(), built_string.str());
    return true;
}

bool Evaluator::eval_unary_op(Parser &parser, Env &env, UnaryOpBase *const unary_op, ASTNode *const unary_node) {
    const bool mutates = unary_op->operator_token == TOK_INCREMENT || unary_op->operator_token == TOK_DECREMENT;
    const bool operand_evaluated = eval_expr(parser, env, unary_op->operand.get(), mutates ? Mode::RLVALUE : Mode::RVALUE);
    const auto operand = env.result;
    env.result = std::nullopt;

    if (!operand_evaluated || !operand.has_value()) {
        return false;
    }
    switch (unary_op->operator_token) {
        default:
            // Unsupported folding operation of literals
            break;
        case TOK_NOT: {
            // Not is only allowed to be placed at the left of the expression
            if (!unary_op->is_left) {
                THROW_BASIC_ERR(ERR_EVAL);
                return false;
            }
            if (operand.value()->get_variation() != Value::Variation::BOOL) {
                THROW_BASIC_ERR(ERR_EVAL);
                return false;
            }
            const bool value = operand.value()->as<BoolValue>()->value;
            env.result = std::make_shared<BoolValue>(unary_node->file_hash, unary_node->get_pos(), !value);
            return true;
        }
        case TOK_INCREMENT:
            [[fallthrough]];
        case TOK_DECREMENT: {
            if (env.lvalue_stack.empty()) {
                THROW_BASIC_ERR(ERR_EVAL);
                return false;
            }
            std::shared_ptr<Value> *const slot = env.lvalue_stack.top();
            env.lvalue_stack.pop();
            const bool increment = unary_op->operator_token == TOK_INCREMENT;
            std::shared_ptr<Value> new_value;
            switch (operand.value()->get_variation()) {
                default:
                    THROW_BASIC_ERR(ERR_EVAL);
                    return false;
                case Value::Variation::INT: {
                    const APInt value = operand.value()->as<IntValue>()->value;
                    const APInt new_int = increment ? (value + APInt("1")) : (value - APInt("1"));
                    new_value = std::make_shared<IntValue>(unary_node->file_hash, unary_node->get_pos(), new_int);
                    break;
                }
                case Value::Variation::FLOAT: {
                    const APFloat value = operand.value()->as<FloatValue>()->value;
                    const APFloat new_float = increment ? (value + APInt("1")) : (value - APInt("1"));
                    new_value = std::make_shared<FloatValue>(unary_node->file_hash, unary_node->get_pos(), new_float);
                    break;
                }
            }
            *slot = new_value;
            // Prefix yields the new value, postfix the old one
            env.result = unary_op->is_left ? new_value : operand.value();
            return true;
        }
        case TOK_MINUS:
            switch (operand.value()->get_variation()) {
                default:
                    THROW_BASIC_ERR(ERR_EVAL);
                    return false;
                case Value::Variation::INT: {
                    APInt value = operand.value()->as<IntValue>()->value;
                    value.is_negative = !value.is_negative;
                    env.result = std::make_shared<IntValue>(unary_node->file_hash, unary_node->get_pos(), value);
                    break;
                }
                case Value::Variation::FLOAT: {
                    APFloat value = operand.value()->as<FloatValue>()->value;
                    value.is_negative = !value.is_negative;
                    env.result = std::make_shared<FloatValue>(unary_node->file_hash, unary_node->get_pos(), value);
                    break;
                }
            }
            return true;
        case TOK_BIT_AND:
            // Cannot take the address of anything at comptime
            THROW_BASIC_ERR(ERR_EVAL);
            return false;
    }
    env.result = std::nullopt;
    return true;
}

bool Evaluator::eval_binop(Parser &parser, Env &env, BinaryOpNode *const binop) {
    const bool lhs_evaluated = eval_expr(parser, env, binop->left.get(), Mode::RVALUE);
    const auto lhs = env.result;
    env.result = std::nullopt;

    const bool rhs_evaluated = eval_expr(parser, env, binop->right.get(), Mode::RVALUE);
    const auto rhs = env.result;
    env.result = std::nullopt;

    if (!lhs_evaluated || !lhs.has_value() || !rhs_evaluated || !rhs.has_value()) {
        return false;
    }
    switch (binop->operator_token) {
        default:
            // Unsupported folding operation of literals
            break;
        case TOK_PLUS:
            switch (lhs.value()->get_variation()) {
                case Value::Variation::CHAR: {
                    const CharValue *lhs_char = lhs.value()->as<CharValue>();
                    switch (rhs.value()->get_variation()) {
                        case Value::Variation::CHAR: {
                            const APInt lhs_int = APInt(std::to_string(static_cast<uint32_t>(lhs_char->value)));
                            const APInt rhs_int = APInt(std::to_string(static_cast<uint32_t>(rhs.value()->as<CharValue>()->value)));
                            const APInt result_int = lhs_int + rhs_int;
                            const auto result = result_int.to_uN<uint8_t>(binop->file_hash, binop->get_pos());
                            if (!result.has_value()) {
                                return false;
                            }
                            env.result = std::make_shared<CharValue>(binop->file_hash, binop->get_pos(), result.value());
                            return true;
                        }
                        case Value::Variation::INT: {
                            APInt lhs_int = APInt(std::to_string(static_cast<uint32_t>(lhs_char->value)));
                            lhs_int += rhs.value()->as<IntValue>()->value;
                            const auto result = lhs_int.to_uN<uint8_t>(binop->file_hash, binop->get_pos());
                            if (!result.has_value()) {
                                return false;
                            }
                            env.result = std::make_shared<CharValue>(binop->file_hash, binop->get_pos(), result.value());
                            return true;
                        }
                        case Value::Variation::STR:
                            env.result = std::make_shared<StrValue>(                                                                     //
                                binop->file_hash, binop->get_pos(), std::string(1, lhs_char->value) + rhs.value()->as<StrValue>()->value //
                            );
                            return true;
                        default:
                            break;
                    }
                    break;
                }
                case Value::Variation::FLOAT: {
                    const FloatValue *lhs_float = lhs.value()->as<FloatValue>();
                    switch (rhs.value()->get_variation()) {
                        case Value::Variation::FLOAT:
                            env.result = std::make_shared<FloatValue>(                                                      //
                                binop->file_hash, binop->get_pos(), lhs_float->value + rhs.value()->as<FloatValue>()->value //
                            );
                            return true;
                        case Value::Variation::INT:
                            env.result = std::make_shared<FloatValue>(                                                    //
                                binop->file_hash, binop->get_pos(), lhs_float->value + rhs.value()->as<IntValue>()->value //
                            );
                            return true;
                        default:
                            break;
                    }
                    break;
                }
                case Value::Variation::INT: {
                    const IntValue *lhs_int = lhs.value()->as<IntValue>();
                    switch (rhs.value()->get_variation()) {
                        case Value::Variation::FLOAT:
                            env.result = std::make_shared<FloatValue>(                                                             //
                                binop->file_hash, binop->get_pos(), APFloat(lhs_int->value) + rhs.value()->as<FloatValue>()->value //
                            );
                            return true;
                        case Value::Variation::INT:
                            env.result = std::make_shared<IntValue>(                                                    //
                                binop->file_hash, binop->get_pos(), lhs_int->value + rhs.value()->as<IntValue>()->value //
                            );
                            return true;
                        default:
                            break;
                    }
                    break;
                }
                case Value::Variation::STR: {
                    const StrValue *lhs_str = lhs.value()->as<StrValue>();
                    switch (rhs.value()->get_variation()) {
                        case Value::Variation::CHAR:
                            env.result = std::make_shared<StrValue>(                                                                     //
                                binop->file_hash, binop->get_pos(), lhs_str->value + std::string(1, rhs.value()->as<CharValue>()->value) //
                            );
                            return true;
                        case Value::Variation::FLOAT:
                            env.result = std::make_shared<StrValue>(                                                                  //
                                binop->file_hash, binop->get_pos(), lhs_str->value + rhs.value()->as<FloatValue>()->value.to_string() //
                            );
                            return true;
                        case Value::Variation::INT:
                            env.result = std::make_shared<StrValue>(                                                                //
                                binop->file_hash, binop->get_pos(), lhs_str->value + rhs.value()->as<IntValue>()->value.to_string() //
                            );
                            return true;
                        case Value::Variation::STR:
                            env.result = std::make_shared<StrValue>(                                                    //
                                binop->file_hash, binop->get_pos(), lhs_str->value + rhs.value()->as<StrValue>()->value //
                            );
                            return true;
                        default:
                            break;
                    }
                    break;
                }
                default:
                    break;
            }
            break;
        case TOK_MINUS:
            switch (lhs.value()->get_variation()) {
                case Value::Variation::CHAR: {
                    const CharValue *lhs_char = lhs.value()->as<CharValue>();
                    switch (rhs.value()->get_variation()) {
                        case Value::Variation::CHAR: {
                            const APInt lhs_int = APInt(std::to_string(static_cast<uint32_t>(lhs_char->value)));
                            const APInt rhs_int = APInt(std::to_string(static_cast<uint32_t>(rhs.value()->as<CharValue>()->value)));
                            const APInt result_int = lhs_int - rhs_int;
                            const auto result = result_int.to_uN<uint8_t>(binop->file_hash, binop->get_pos());
                            if (!result.has_value()) {
                                env.result = std::nullopt;
                                return false;
                            }
                            env.result = std::make_shared<CharValue>(binop->file_hash, binop->get_pos(), result.value());
                            return true;
                        }
                        case Value::Variation::INT: {
                            APInt lhs_int = APInt(std::to_string(static_cast<uint32_t>(lhs_char->value)));
                            lhs_int -= rhs.value()->as<IntValue>()->value;
                            const auto result = lhs_int.to_uN<uint8_t>(binop->file_hash, binop->get_pos());
                            if (!result.has_value()) {
                                env.result = std::nullopt;
                                return false;
                            }
                            env.result = std::make_shared<CharValue>(binop->file_hash, binop->get_pos(), result.value());
                            return true;
                        }
                        default:
                            break;
                    }
                    break;
                }
                case Value::Variation::FLOAT: {
                    const FloatValue *lhs_float = lhs.value()->as<FloatValue>();
                    switch (rhs.value()->get_variation()) {
                        case Value::Variation::FLOAT:
                            env.result = std::make_shared<FloatValue>(                                                      //
                                binop->file_hash, binop->get_pos(), lhs_float->value - rhs.value()->as<FloatValue>()->value //
                            );
                            return true;
                        case Value::Variation::INT:
                            env.result = std::make_shared<FloatValue>(                                                    //
                                binop->file_hash, binop->get_pos(), lhs_float->value - rhs.value()->as<IntValue>()->value //
                            );
                            return true;
                        default:
                            break;
                    }
                    break;
                }
                case Value::Variation::INT: {
                    const IntValue *lhs_int = lhs.value()->as<IntValue>();
                    switch (rhs.value()->get_variation()) {
                        case Value::Variation::FLOAT:
                            env.result = std::make_shared<FloatValue>(                                                             //
                                binop->file_hash, binop->get_pos(), APFloat(lhs_int->value) - rhs.value()->as<FloatValue>()->value //
                            );
                            return true;
                        case Value::Variation::INT:
                            env.result = std::make_shared<IntValue>(                                                    //
                                binop->file_hash, binop->get_pos(), lhs_int->value - rhs.value()->as<IntValue>()->value //
                            );
                            return true;
                        default:
                            break;
                    }
                    break;
                }
                default:
                    break;
            }
            break;
        case TOK_MULT:
            switch (lhs.value()->get_variation()) {
                case Value::Variation::CHAR: {
                    const CharValue *lhs_char = lhs.value()->as<CharValue>();
                    switch (rhs.value()->get_variation()) {
                        case Value::Variation::CHAR: {
                            const APInt lhs_int = APInt(std::to_string(static_cast<uint32_t>(lhs_char->value)));
                            const APInt rhs_int = APInt(std::to_string(static_cast<uint32_t>(rhs.value()->as<CharValue>()->value)));
                            const APInt result_int = lhs_int * rhs_int;
                            const auto result = result_int.to_uN<uint8_t>(binop->file_hash, binop->get_pos());
                            if (!result.has_value()) {
                                env.result = std::nullopt;
                                return false;
                            }
                            env.result = std::make_shared<CharValue>(binop->file_hash, binop->get_pos(), result.value());
                            return true;
                        }
                        case Value::Variation::INT: {
                            const APInt lhs_int = APInt(std::to_string(static_cast<uint32_t>(lhs_char->value)));
                            const APInt rhs_int = rhs.value()->as<IntValue>()->value;
                            const APInt result_int = lhs_int * rhs_int;
                            const auto result = result_int.to_uN<uint8_t>(binop->file_hash, binop->get_pos());
                            if (!result.has_value()) {
                                env.result = std::nullopt;
                                return false;
                            }
                            env.result = std::make_shared<CharValue>(binop->file_hash, binop->get_pos(), result.value());
                            return true;
                        }
                        default:
                            break;
                    }
                    break;
                }
                case Value::Variation::FLOAT: {
                    const FloatValue *lhs_float = lhs.value()->as<FloatValue>();
                    switch (rhs.value()->get_variation()) {
                        case Value::Variation::FLOAT:
                            env.result = std::make_shared<FloatValue>(                                                      //
                                binop->file_hash, binop->get_pos(), lhs_float->value * rhs.value()->as<FloatValue>()->value //
                            );
                            return true;
                        case Value::Variation::INT:
                            env.result = std::make_shared<FloatValue>(                                                    //
                                binop->file_hash, binop->get_pos(), lhs_float->value * rhs.value()->as<IntValue>()->value //
                            );
                            return true;
                        default:
                            break;
                    }
                    break;
                }
                case Value::Variation::INT: {
                    const IntValue *lhs_int = lhs.value()->as<IntValue>();
                    switch (rhs.value()->get_variation()) {
                        case Value::Variation::FLOAT:
                            env.result = std::make_shared<FloatValue>(                                                             //
                                binop->file_hash, binop->get_pos(), APFloat(lhs_int->value) * rhs.value()->as<FloatValue>()->value //
                            );
                            return true;
                        case Value::Variation::INT:
                            env.result = std::make_shared<IntValue>(                                                    //
                                binop->file_hash, binop->get_pos(), lhs_int->value * rhs.value()->as<IntValue>()->value //
                            );
                            return true;
                        default:
                            break;
                    }
                    break;
                }
                default:
                    break;
            }
            break;
        case TOK_DIV:
            switch (lhs.value()->get_variation()) {
                case Value::Variation::CHAR: {
                    const CharValue *lhs_char = lhs.value()->as<CharValue>();
                    switch (rhs.value()->get_variation()) {
                        case Value::Variation::CHAR: {
                            const APInt lhs_int = APInt(std::to_string(static_cast<uint32_t>(lhs_char->value)));
                            const APInt rhs_int = APInt(std::to_string(static_cast<uint32_t>(rhs.value()->as<CharValue>()->value)));
                            const APInt result_int = lhs_int / rhs_int;
                            const auto result = result_int.to_uN<uint8_t>(binop->file_hash, binop->get_pos());
                            if (!result.has_value()) {
                                env.result = std::nullopt;
                                return false;
                            }
                            env.result = std::make_shared<CharValue>(binop->file_hash, binop->get_pos(), result.value());
                            return true;
                        }
                        case Value::Variation::INT: {
                            const APInt lhs_int = APInt(std::to_string(static_cast<uint32_t>(lhs_char->value)));
                            const APInt rhs_int = rhs.value()->as<IntValue>()->value;
                            const APInt result_int = lhs_int / rhs_int;
                            const auto result = result_int.to_uN<uint8_t>(binop->file_hash, binop->get_pos());
                            if (!result.has_value()) {
                                env.result = std::nullopt;
                                return false;
                            }
                            env.result = std::make_shared<CharValue>(binop->file_hash, binop->get_pos(), result.value());
                            return true;
                        }
                        default:
                            break;
                    }
                    break;
                }
                case Value::Variation::FLOAT: {
                    const FloatValue *lhs_float = lhs.value()->as<FloatValue>();
                    switch (rhs.value()->get_variation()) {
                        case Value::Variation::FLOAT:
                            env.result = std::make_shared<FloatValue>(                                                      //
                                binop->file_hash, binop->get_pos(), lhs_float->value / rhs.value()->as<FloatValue>()->value //
                            );
                            return true;
                        case Value::Variation::INT:
                            env.result = std::make_shared<FloatValue>(                                                    //
                                binop->file_hash, binop->get_pos(), lhs_float->value / rhs.value()->as<IntValue>()->value //
                            );
                            return true;
                        default:
                            break;
                    }
                    break;
                }
                case Value::Variation::INT: {
                    const IntValue *lhs_int = lhs.value()->as<IntValue>();
                    switch (rhs.value()->get_variation()) {
                        case Value::Variation::FLOAT: {
                            env.result = std::make_shared<FloatValue>(                                                             //
                                binop->file_hash, binop->get_pos(), APFloat(lhs_int->value) / rhs.value()->as<FloatValue>()->value //
                            );
                            return true;
                        }
                        case Value::Variation::INT:
                            env.result = std::make_shared<IntValue>(                                                    //
                                binop->file_hash, binop->get_pos(), lhs_int->value / rhs.value()->as<IntValue>()->value //
                            );
                            return true;
                        default:
                            break;
                    }
                    break;
                }
                default:
                    break;
            }
            break;
        case TOK_POW:
            switch (lhs.value()->get_variation()) {
                case Value::Variation::CHAR: {
                    const CharValue *lhs_char = lhs.value()->as<CharValue>();
                    switch (rhs.value()->get_variation()) {
                        case Value::Variation::CHAR: {
                            const APInt lhs_int = APInt(std::to_string(static_cast<uint32_t>(lhs_char->value)));
                            const APInt rhs_int = APInt(std::to_string(static_cast<uint32_t>(rhs.value()->as<CharValue>()->value)));
                            const APInt result_int = lhs_int ^ rhs_int;
                            const auto result = result_int.to_uN<uint8_t>(binop->file_hash, binop->get_pos());
                            if (!result.has_value()) {
                                env.result = std::nullopt;
                                return false;
                            }
                            env.result = std::make_shared<CharValue>(binop->file_hash, binop->get_pos(), result.value());
                            return true;
                        }
                        case Value::Variation::INT: {
                            const APInt lhs_int = APInt(std::to_string(static_cast<uint32_t>(lhs_char->value)));
                            const APInt rhs_int = rhs.value()->as<IntValue>()->value;
                            const APInt result_int = lhs_int ^ rhs_int;
                            const auto result = result_int.to_uN<uint8_t>(binop->file_hash, binop->get_pos());
                            if (!result.has_value()) {
                                env.result = std::nullopt;
                                return false;
                            }
                            env.result = std::make_shared<CharValue>(binop->file_hash, binop->get_pos(), result.value());
                            return true;
                        }
                        default:
                            break;
                    }
                    break;
                }
                case Value::Variation::FLOAT: {
                    const FloatValue *lhs_float = lhs.value()->as<FloatValue>();
                    switch (rhs.value()->get_variation()) {
                        case Value::Variation::FLOAT:
                            env.result = std::make_shared<FloatValue>(                                                      //
                                binop->file_hash, binop->get_pos(), lhs_float->value ^ rhs.value()->as<FloatValue>()->value //
                            );
                            return true;
                        case Value::Variation::INT:
                            env.result = std::make_shared<FloatValue>(                                                    //
                                binop->file_hash, binop->get_pos(), lhs_float->value ^ rhs.value()->as<IntValue>()->value //
                            );
                            return true;
                        default:
                            break;
                    }
                    break;
                }
                case Value::Variation::INT: {
                    const IntValue *lhs_int = lhs.value()->as<IntValue>();
                    switch (rhs.value()->get_variation()) {
                        case Value::Variation::FLOAT:
                            env.result = std::make_shared<FloatValue>(                                                             //
                                binop->file_hash, binop->get_pos(), APFloat(lhs_int->value) ^ rhs.value()->as<FloatValue>()->value //
                            );
                            return true;
                        case Value::Variation::INT:
                            env.result = std::make_shared<IntValue>(                                                    //
                                binop->file_hash, binop->get_pos(), lhs_int->value ^ rhs.value()->as<IntValue>()->value //
                            );
                            return true;
                        default:
                            break;
                    }
                    break;
                }
                default:
                    break;
            }
            break;
        case TOK_AND:
            if (lhs.value()->get_variation() != Value::Variation::BOOL) {
                env.result = std::nullopt;
                return false;
            }
            if (rhs.value()->get_variation() != Value::Variation::BOOL) {
                env.result = std::nullopt;
                return false;
            }
            env.result = std::make_shared<BoolValue>(                                                                          //
                binop->file_hash, binop->get_pos(), lhs.value()->as<BoolValue>()->value && rhs.value()->as<BoolValue>()->value //
            );
            return true;
        case TOK_OR:
            if (lhs.value()->get_variation() != Value::Variation::BOOL) {
                env.result = std::nullopt;
                return false;
            }
            if (rhs.value()->get_variation() != Value::Variation::BOOL) {
                env.result = std::nullopt;
                return false;
            }
            env.result = std::make_shared<BoolValue>(                                                                          //
                binop->file_hash, binop->get_pos(), lhs.value()->as<BoolValue>()->value || rhs.value()->as<BoolValue>()->value //
            );
            return true;
        case TOK_EQUAL_EQUAL:
        case TOK_NOT_EQUAL:
        case TOK_LESS:
        case TOK_LESS_EQUAL:
        case TOK_GREATER:
        case TOK_GREATER_EQUAL: {
            const Value::Variation lhs_var = lhs.value()->get_variation();
            const Value::Variation rhs_var = rhs.value()->get_variation();
            if (lhs_var == Value::Variation::STR && rhs_var == Value::Variation::STR) {
                const std::string &lhs_str = lhs.value()->as<StrValue>()->value;
                const std::string &rhs_str = rhs.value()->as<StrValue>()->value;
                switch (binop->operator_token) {
                    case TOK_EQUAL_EQUAL:
                        env.result = std::make_shared<BoolValue>(binop->file_hash, binop->get_pos(), lhs_str == rhs_str);
                        return true;
                    case TOK_NOT_EQUAL:
                        env.result = std::make_shared<BoolValue>(binop->file_hash, binop->get_pos(), lhs_str != rhs_str);
                        return true;
                    case TOK_LESS:
                        env.result = std::make_shared<BoolValue>(binop->file_hash, binop->get_pos(), lhs_str < rhs_str);
                        return true;
                    case TOK_LESS_EQUAL:
                        env.result = std::make_shared<BoolValue>(binop->file_hash, binop->get_pos(), lhs_str <= rhs_str);
                        return true;
                    case TOK_GREATER:
                        env.result = std::make_shared<BoolValue>(binop->file_hash, binop->get_pos(), lhs_str > rhs_str);
                        return true;
                    case TOK_GREATER_EQUAL:
                        env.result = std::make_shared<BoolValue>(binop->file_hash, binop->get_pos(), lhs_str >= rhs_str);
                        return true;
                    default:
                        break;
                }
                UNREACHABLE();
            }

            if (lhs_var == Value::Variation::BOOL && rhs_var == Value::Variation::BOOL) {
                const bool lhs_bool = lhs.value()->as<BoolValue>()->value;
                const bool rhs_bool = rhs.value()->as<BoolValue>()->value;
                switch (binop->operator_token) {
                    case TOK_EQUAL_EQUAL:
                        env.result = std::make_shared<BoolValue>(binop->file_hash, binop->get_pos(), lhs_bool == rhs_bool);
                        return true;
                    case TOK_NOT_EQUAL:
                        env.result = std::make_shared<BoolValue>(binop->file_hash, binop->get_pos(), lhs_bool != rhs_bool);
                        return true;
                    default:
                        break;
                }
                UNREACHABLE();
            }

            APFloat lhs_float = APFloat("0");
            switch (lhs_var) {
                case Value::Variation::CHAR:
                    lhs_float = APFloat(std::to_string(static_cast<uint32_t>(lhs.value()->as<CharValue>()->value)));
                    break;
                case Value::Variation::FLOAT:
                    lhs_float = lhs.value()->as<FloatValue>()->value;
                    break;
                case Value::Variation::INT:
                    lhs_float = APFloat(lhs.value()->as<IntValue>()->value);
                    break;
                default:
                    UNREACHABLE();
            }
            APFloat rhs_float = APFloat("0");
            switch (rhs_var) {
                case Value::Variation::CHAR:
                    rhs_float = APFloat(std::to_string(static_cast<uint32_t>(rhs.value()->as<CharValue>()->value)));
                    break;
                case Value::Variation::FLOAT:
                    rhs_float = rhs.value()->as<FloatValue>()->value;
                    break;
                case Value::Variation::INT:
                    rhs_float = APFloat(rhs.value()->as<IntValue>()->value);
                    break;
                default:
                    UNREACHABLE();
            }
            const APFloat diff = lhs_float - rhs_float;
            const bool is_zero = diff.digits.size() == 1 && diff.digits[0] == 0;
            const bool is_less = !is_zero && diff.is_negative;
            switch (binop->operator_token) {
                case TOK_EQUAL_EQUAL:
                    env.result = std::make_shared<BoolValue>(binop->file_hash, binop->get_pos(), is_zero);
                    return true;
                case TOK_NOT_EQUAL:
                    env.result = std::make_shared<BoolValue>(binop->file_hash, binop->get_pos(), !is_zero);
                    return true;
                case TOK_LESS:
                    env.result = std::make_shared<BoolValue>(binop->file_hash, binop->get_pos(), is_less);
                    return true;
                case TOK_LESS_EQUAL:
                    env.result = std::make_shared<BoolValue>(binop->file_hash, binop->get_pos(), is_less || is_zero);
                    return true;
                case TOK_GREATER:
                    env.result = std::make_shared<BoolValue>(binop->file_hash, binop->get_pos(), !is_zero && !is_less);
                    return true;
                case TOK_GREATER_EQUAL:
                    env.result = std::make_shared<BoolValue>(binop->file_hash, binop->get_pos(), is_zero || !is_less);
                    return true;
                default:
                    break;
            }
            UNREACHABLE();
        }
    }
    env.result = std::nullopt;
    return true;
}

bool Evaluator::eval_literal([[maybe_unused]] Env &env, LiteralNode *const literal) {
    if (std::holds_alternative<LitEnum>(literal->value)) {
        env.result = std::nullopt;
        return false;
    } else if (std::holds_alternative<LitError>(literal->value)) {
        env.result = std::nullopt;
        return false;
    } else if (std::holds_alternative<LitVariantTag>(literal->value)) {
        env.result = std::nullopt;
        return false;
    } else if (std::holds_alternative<LitVariant>(literal->value)) {
        env.result = std::nullopt;
        return false;
    } else if (std::holds_alternative<LitOptional>(literal->value)) {
        env.result = std::nullopt;
        return false;
    } else if (std::holds_alternative<LitPtr>(literal->value)) {
        env.result = std::nullopt;
        return false;
    } else if (std::holds_alternative<LitInt>(literal->value)) {
        const auto &lit = std::get<LitInt>(literal->value);
        env.result = std::make_shared<IntValue>(literal->file_hash, literal->get_pos(), lit.value);
        return true;
    } else if (std::holds_alternative<LitFloat>(literal->value)) {
        const auto &lit = std::get<LitFloat>(literal->value);
        env.result = std::make_shared<FloatValue>(literal->file_hash, literal->get_pos(), lit.value);
        return true;
    } else if (std::holds_alternative<LitU8>(literal->value)) {
        const auto &lit = std::get<LitU8>(literal->value);
        env.result = std::make_shared<CharValue>(literal->file_hash, literal->get_pos(), lit.value);
        return true;
    } else if (std::holds_alternative<LitBool>(literal->value)) {
        const auto &lit = std::get<LitBool>(literal->value);
        env.result = std::make_shared<BoolValue>(literal->file_hash, literal->get_pos(), lit.value);
        return true;
    } else if (std::holds_alternative<LitStr>(literal->value)) {
        const auto &lit = std::get<LitStr>(literal->value);
        env.result = std::make_shared<StrValue>(literal->file_hash, literal->get_pos(), lit.value);
        return true;
    } else {
        UNREACHABLE();
    }
}

Evaluator::Core::Result Evaluator::Core::eval( //
    Parser &parser,                            //
    Env &env,                                  //
    FunctionNode *const function,              //
    std::vector<std::shared_ptr<Value>> args   //
) {
    ASSERT(function->visibility == FunctionNode::Visibility::CORE);
    const Namespace *const fn_ns = function->file_hash.get_namespace();
    for (const auto &mod : parser.core_root_namespace->public_symbols.aliased_imports) {
        if (mod.second != fn_ns) {
            continue;
        }
        if (mod.first == "array") {
            return Array::eval(parser, env, function, args);
        } else if (mod.first == "assert") {
            return Assert::eval(parser, env, args);
        } else if (mod.first == "env") {
            return EnvModule::eval(parser, env, function, args);
        } else if (mod.first == "filesystem") {
            return Filesystem::eval(parser, env, function, args);
        } else if (mod.first == "math") {
            return Math::eval(parser, env, function, args);
        } else if (mod.first == "parse") {
            return Parse::eval(parser, env, function, args);
        } else if (mod.first == "print") {
            return Print::eval(parser, env, function, args);
        } else if (mod.first == "read") {
            return Read::eval(parser, env, function, args);
        } else if (mod.first == "system") {
            return System::eval(parser, env, function, args);
        } else if (mod.first == "time") {
            return Time::eval(parser, env, function, args);
        }
        break;
    }
    UNREACHABLE();
}
