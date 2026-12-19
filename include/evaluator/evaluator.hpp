#pragma once

#include "evaluator/env.hpp"
#include "parser/ast/definitions/function_node.hpp"
#include "parser/ast/expressions/binary_op_node.hpp"
#include "parser/ast/expressions/expression_node.hpp"
#include "parser/ast/expressions/literal_node.hpp"
#include "parser/ast/scope.hpp"
#include "parser/ast/statements/statement_node.hpp"
#include "parser/parser.hpp"
#include "value/value.hpp"

/// @class `Evaluator`
/// @brief The class which is responsible for evaluating all compile-time expressions
/// @note This class cannot be initialized and all functions within this class are static
/// @note None of the functions inside this class throw any errors, to make it also act as a check on comptime evaluation. It evaluates as
///       much as it can and if it cannot evaluate the whole thing the functions return a nullopt. For example when evaluating `foo(10 + 20,
///       30)` the call `foo` is not compile-time evaluatable as its not a comptime call `@foo`, but the parameter `10 + 20` is evaluatable.
///       So, eve, if the result of the eval functions is nullopt the eval functions *may* evaluated deeper nested expressions if they were
///       evaluatable
class Evaluator {
  public:
    Evaluator() = delete;

    /// @enum `Mode`
    /// @brief The evaluation mode, needed for expression evaluation
    enum class Mode {
        // When evaluating the expression the result is an rvalue, e.g. an explicit value. In this mode the result of the expression is
        // *stored* in the `env.result` field
        RVALUE,
        // When evaluating the expression the result is an lvalue, e.g. an *address*. When this mode is active the result *address* (not
        // loading the result) is pushed onto the `env.lvalue_stack` field
        LVALUE,
        // When evaluating the expression the result is both an rvalue and an lvalue, so the value is both loaded and stored in `env.result`
        // and its address is stored in the `env.lvalue_stack` as well
        RLVALUE,
    };

    /// @function `eval_function`
    /// @brief Evaluates the given function and returns the compile-time value resulting from it
    ///
    /// @param `parser` The parser instance in which to evaluate the given functions scope. Needed for on-demand parsing
    /// @param `caller` The environment of the caller which calls the given function
    /// @param `function` The function to evaluate
    /// @param `call_hash` The hash of the file the call is located in
    /// @param `call_pos` The position of the call inside the caller's file
    /// @param `args` The arguments with which to call the given function at comptime
    /// @return `std::pair<std::optional<std::shared_ptr<Value>>, bool>` A pair holding:
    ///   - The result of evaluating the function, if there even is a result at all
    ///   - Whether the function was fully evaluated (true) or failed (false)
    [[nodiscard]] static std::pair<std::optional<std::shared_ptr<Value>>, bool> eval_function( //
        Parser &parser,                                                                        //
        Env &caller,                                                                           //
        FunctionNode *const function,                                                          //
        const Hash &call_hash,                                                                 //
        const PosTriple &call_pos,                                                             //
        const std::vector<std::shared_ptr<Value>> &args                                        //
    );

    /// @function `eval_scope`
    /// @brief Evaluates the given scope and returns the compile-time value resulting from it. A scope not returning a value is *not* an
    /// error, as a scope could strictly be non-returning.
    ///
    /// @param `parser` The parser instance in which to evaluate the given scope. Needed for on-demand parsing
    /// @param `env` The environment of the evaluation containing variables etc
    /// @param `scope` The scope to evaluate
    /// @return `bool` Whether the scope was fully evaluated or failed
    [[nodiscard]] static bool eval_scope(Parser &parser, Env &env, std::shared_ptr<Scope> &scope);

    /// @function `eval_stmt`
    /// @brief Evaluates the given statement and returns the compile-time value resulting from it
    ///
    /// @param `parser` The parser instance in which to evaluate the given statement. Needed for on-demand parsing
    /// @param `env` The environment of the evaluation containing variables etc
    /// @param `stmt` The statement to evaluate
    /// @return `bool` Whether the statement was fully evaluated or failed
    [[nodiscard]] static bool eval_stmt(Parser &parser, Env &env, StatementNode *const stmt);

    /// @function `eval_expr`
    /// @brief Evaluates the given expression and returns the compile-time value resulting from it
    ///
    /// @param `parser` The parser instance in which to evaluate the given expression. Needed for on-demand parsing
    /// @param `env` The environment of the evaluation containing variables etc
    /// @param `expr` The expression to evaluate
    /// @param `mode` The mode in which to evaluate the expression
    /// @return `bool` Whether the expression was fully evaluated or failed
    [[nodiscard]] static bool eval_expr(Parser &parser, Env &env, ExpressionNode *const expr, const Mode mode);

    /// @function `eval_string_interpolation`
    /// @brief Evaluates the given string interpolation expression and returns the interpolated string literal resulting from it
    ///
    /// @param `parser` The parser instance in which to evaluate the given string interpolation. Needed for on-demand parsing
    /// @param `env` The environment of the evaluation containing variables etc
    /// @param `interpol` The string interpolation to evaluate
    /// @return `bool` Whether the string interpolation was fully evaluated or failed
    [[nodiscard]] static bool eval_string_interpolation(Parser &parser, Env &env, StringInterpolationNode *const interpol);

    /// @function `eval_unary_op`
    /// @brief Evaluates the given unary operator and returns the compile-time value resulting from it
    ///
    /// @param `parser` The parser instance in which to evaluate the given unary operation. Needed for on-demand parsing
    /// @param `env` The environment of the evaluation containing variables etc
    /// @param `unary_op` The unary operator expression to evaluate
    /// @param `unary_node` The base ASTNode needed for positional information, as the `unary_op` is the abstract base class which does not
    ///                     inherit from `ASTNode`
    /// @return `bool` Whether the unary operation was fully evaluated or failed
    [[nodiscard]] static bool eval_unary_op(Parser &parser, Env &env, UnaryOpBase *const unary_op, ASTNode *const unary_node);

    /// @function `eval_binop`
    /// @brief Evaluates the given binary operator expression and returns the compile-time value resulting from it
    ///
    /// @param `parser` The parser instance in which to evaluate the given binary operation. Needed for on-demand parsing
    /// @param `env` The environment of the evaluation containing variables etc
    /// @param `binop` The binary operator expression to evaluate
    /// @return `bool` Whether the binary operation was fully evaluated or failed
    [[nodiscard]] static bool eval_binop(Parser &parser, Env &env, BinaryOpNode *const binop);

    /// @function `eval_literal`
    /// @brief Evaluates the given literal expression and returns the compile-time value resulting from it
    ///
    /// @param `env` The environment of the evaluation containing variables etc
    /// @param `literal` The literal expression to evaluate
    /// @return `bool` Whether the literal was fully evaluated or failed
    [[nodiscard]] static bool eval_literal(Env &env, LiteralNode *const literal);

    /// @function `throw_comptime_error`
    /// @brief Throws an comptime error and prints the evaluation stack trace alongside it
    ///
    /// @param `env` The environment needed to print the comptime error
    /// @param `name` The compile error name to print
    /// @param `message` The compile error message to print
    static void throw_comptime_error(const Env &env, const std::string &name, const std::string &message);

    /// @class `Core`
    /// @brief The class which holds all other Core module sub-classes
    /// @note This class cannot be initialized and all functions within this class are static
    class Core {
      public:
        // The constructor is deleted to make this class non-initializable
        Core() = delete;

        /// @alias `Result`
        using Result = std::optional<std::vector<std::shared_ptr<Value>>>;

        /// @function `eval`
        /// @brief Evaluates a Core function call from the given function and its args, dispatches to the actual Core function in their
        /// respective subclasses
        ///
        /// @param `parser`
        /// @param `env`
        /// @param `function`
        /// @param `args`
        /// @return `Result` The result of the evaluation, nullopt if evaluating the function led to a compile error
        [[nodiscard]] static Result eval(Parser &parser, Env &env, FunctionNode *const function, std::vector<std::shared_ptr<Value>> args);

        /// @struct `Array`
        /// @brief The class contains the evaluation functions for all functions of the `Core.array` module
        /// @note This class cannot be initialized and all functions within this class are static
        struct Array {
            // The constructor is deleted to make this class non-initializable
            Array() = delete;

            /// @function `eval`
            /// @brief Evaluates a Core.array function call from the given function and its args
            ///
            /// @param `parser`
            /// @param `env`
            /// @param `function`
            /// @param `args`
            /// @return `Result` The result of the evaluation, nullopt if evaluating the function led to a compile error
            [[nodiscard]] static Result eval(            //
                Parser &parser,                          //
                Env &env,                                //
                FunctionNode *const function,            //
                std::vector<std::shared_ptr<Value>> args //
            );
        };

        /// @struct `Assert`
        /// @brief The class contains the evaluation functions for all functions of the `Core.assert` module
        /// @note This class cannot be initialized and all functions within this class are static
        struct Assert {
            // The constructor is deleted to make this class non-initializable
            Assert() = delete;

            /// @function `eval`
            /// @brief Evaluates a Core.assert function call from the given function and its args
            ///
            /// @param `parser` The instance of the parser the Core.assert function is evaluated in
            /// @param `env` The environment of the call to the Core.assert function
            /// @param `args` The arguments passed to the called Core.assert function
            /// @return `Result` The result of the evaluation, nullopt if evaluating the function led to a compile error
            [[nodiscard]] static Result eval(Parser &parser, Env &env, std::vector<std::shared_ptr<Value>> args);
        };

        /// @struct `EnvModule`
        /// @brief The class contains the evaluation functions for all functions of the `Core.env` module
        /// @note This class cannot be initialized and all functions within this class are static
        /// @note Named `EnvModule` to avoid clashing with the top-level `Env` class of the evaluator...
        struct EnvModule {
            // The constructor is deleted to make this class non-initializable
            EnvModule() = delete;

            /// @function `eval`
            /// @brief Evaluates a Core.env function call from the given function and its args
            ///
            /// @param `parser`
            /// @param `env`
            /// @param `function`
            /// @param `args`
            /// @return `Result` The result of the evaluation, nullopt if evaluating the function led to a compile error
            [[nodiscard]] static Result eval(            //
                Parser &parser,                          //
                Env &env,                                //
                FunctionNode *const function,            //
                std::vector<std::shared_ptr<Value>> args //
            );
        };

        /// @struct `Filesystem`
        /// @brief The class contains the evaluation functions for all functions of the `Core.filesystem` module
        /// @note This class cannot be initialized and all functions within this class are static
        struct Filesystem {
            // The constructor is deleted to make this class non-initializable
            Filesystem() = delete;

            /// @function `eval`
            /// @brief Evaluates a Core.filesystem function call from the given function and its args
            ///
            /// @param `parser`
            /// @param `env`
            /// @param `function`
            /// @param `args`
            /// @return `Result` The result of the evaluation, nullopt if evaluating the function led to a compile error
            [[nodiscard]] static Result eval(            //
                Parser &parser,                          //
                Env &env,                                //
                FunctionNode *const function,            //
                std::vector<std::shared_ptr<Value>> args //
            );
        };

        /// @struct `Math`
        /// @brief The class contains the evaluation functions for all functions of the `Core.math` module
        /// @note This class cannot be initialized and all functions within this class are static
        struct Math {
            // The constructor is deleted to make this class non-initializable
            Math() = delete;

            /// @function `eval`
            /// @brief Evaluates a Core.math function call from the given function and its args
            ///
            /// @param `parser`
            /// @param `env`
            /// @param `function`
            /// @param `args`
            /// @return `Result` The result of the evaluation, nullopt if evaluating the function led to a compile error
            [[nodiscard]] static Result eval(            //
                Parser &parser,                          //
                Env &env,                                //
                FunctionNode *const function,            //
                std::vector<std::shared_ptr<Value>> args //
            );
        };

        /// @struct `Parse`
        /// @brief The class contains the evaluation functions for all functions of the `Core.parse` module
        /// @note This class cannot be initialized and all functions within this class are static
        struct Parse {
            // The constructor is deleted to make this class non-initializable
            Parse() = delete;

            /// @function `eval`
            /// @brief Evaluates a Core.parse function call from the given function and its args
            ///
            /// @param `parser`
            /// @param `env`
            /// @param `function`
            /// @param `args`
            /// @return `Result` The result of the evaluation, nullopt if evaluating the function led to a compile error
            [[nodiscard]] static Result eval(            //
                Parser &parser,                          //
                Env &env,                                //
                FunctionNode *const function,            //
                std::vector<std::shared_ptr<Value>> args //
            );
        };

        /// @struct `Print`
        /// @brief The class contains the evaluation functions for all functions of the `Core.print` module
        /// @note This class cannot be initialized and all functions within this class are static
        struct Print {
            // The constructor is deleted to make this class non-initializable
            Print() = delete;

            /// @function `eval`
            /// @brief Evaluates a Core.print function call from the given function and its args
            ///
            /// @param `parser`
            /// @param `env`
            /// @param `function`
            /// @param `args`
            /// @return `Result` The result of the evaluation, nullopt if evaluating the function led to a compile error
            [[nodiscard]] static Result eval(            //
                Parser &parser,                          //
                Env &env,                                //
                FunctionNode *const function,            //
                std::vector<std::shared_ptr<Value>> args //
            );
        };

        /// @struct `Read`
        /// @brief The class contains the evaluation functions for all functions of the `Core.read` module
        /// @note This class cannot be initialized and all functions within this class are static
        struct Read {
            // The constructor is deleted to make this class non-initializable
            Read() = delete;

            /// @function `eval`
            /// @brief Evaluates a Core.read function call from the given function and its args
            ///
            /// @param `parser`
            /// @param `env`
            /// @param `function`
            /// @param `args`
            /// @return `Result` The result of the evaluation, nullopt if evaluating the function led to a compile error
            [[nodiscard]] static Result eval(            //
                Parser &parser,                          //
                Env &env,                                //
                FunctionNode *const function,            //
                std::vector<std::shared_ptr<Value>> args //
            );
        };

        /// @struct `System`
        /// @brief The class contains the evaluation functions for all functions of the `Core.system` module
        /// @note This class cannot be initialized and all functions within this class are static
        struct System {
            // The constructor is deleted to make this class non-initializable
            System() = delete;

            /// @function `eval`
            /// @brief Evaluates a Core.system function call from the given function and its args
            ///
            /// @param `parser`
            /// @param `env`
            /// @param `function`
            /// @param `args`
            /// @return `Result` The result of the evaluation, nullopt if evaluating the function led to a compile error
            [[nodiscard]] static Result eval(            //
                Parser &parser,                          //
                Env &env,                                //
                FunctionNode *const function,            //
                std::vector<std::shared_ptr<Value>> args //
            );
        };

        /// @struct `Time`
        /// @brief The class contains the evaluation functions for all functions of the `Core.time` module
        /// @note This class cannot be initialized and all functions within this class are static
        struct Time {
            // The constructor is deleted to make this class non-initializable
            Time() = delete;

            /// @function `eval`
            /// @brief Evaluates a Core.time function call from the given function and its args
            ///
            /// @param `parser`
            /// @param `env`
            /// @param `function`
            /// @param `args`
            /// @return `Result` The result of the evaluation, nullopt if evaluating the function led to a compile error
            [[nodiscard]] static Result eval(            //
                Parser &parser,                          //
                Env &env,                                //
                FunctionNode *const function,            //
                std::vector<std::shared_ptr<Value>> args //
            );
        };
    };
};
