#include "error/error.hpp"
#include "error/error_type.hpp"
#include "generator/generator.hpp"
#include "globals.hpp"
#include "lexer/builtins.hpp"

#include "parser/ast/expressions/expression_node.hpp"
#include "parser/ast/expressions/switch_match_node.hpp"
#include "parser/ast/scope.hpp"
#include "parser/ast/statements/call_node_statement.hpp"
#include "parser/ast/statements/callable_call_node_statement.hpp"
#include "parser/ast/statements/declaration_node.hpp"
#include "parser/ast/statements/do_while_node.hpp"
#include "parser/ast/statements/instance_call_node_statement.hpp"
#include "parser/ast/statements/statement_node.hpp"
#include "parser/type/alias_type.hpp"
#include "parser/type/array_type.hpp"
#include "parser/type/error_set_type.hpp"
#include "parser/type/optional_type.hpp"
#include "parser/type/tuple_type.hpp"
#include "parser/type/type.hpp"
#include "parser/type/variant_type.hpp"

#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Metadata.h>

#include <algorithm>
#include <array>
#include <filesystem>
#include <memory>
#include <string>

bool Generator::Statement::generate_statement(      //
    llvm::IRBuilder<> &builder,                     //
    GenerationContext &ctx,                         //
    const std::unique_ptr<StatementNode> &statement //
) {
    if (auto *sp = ctx.parent->getSubprogram()) {
        auto *diloc = llvm::DILocation::get(context, statement->line, statement->column, sp);
        builder.SetCurrentDebugLocation(llvm::DebugLoc(diloc));
    }

    switch (statement->get_variation()) {
        case StatementNode::Variation::ARRAY_ASSIGNMENT: {
            const auto *node = statement->as<ArrayAssignmentNode>();
            return generate_array_assignment(builder, ctx, node);
        }
        case StatementNode::Variation::ASSIGNMENT: {
            const auto *node = statement->as<AssignmentNode>();
            return generate_assignment(builder, ctx, node);
        }
        case StatementNode::Variation::BREAK: {
            const auto old_scope = ctx.scope;
            const auto &break_scope = last_break_scopes.back();
            // A break is always at the end of the scope
            ctx.scope_segment = UINT32_MAX;
            // Remember the outermost catch body which is left by this break, if any. Its trace base restores the error trace to the state
            // it had before the caught error. Only the outermost one matters, because it contains all other catch bodies
            llvm::Value *catch_trace_base = nullptr;
            while (ctx.scope != break_scope) {
                // Generate the end of scope of all nested scopes we are in, like nested if statements for example
                if (!generate_end_of_scope(builder, ctx)) {
                    return false;
                }
                ctx.scope_segment = ctx.scope->parent_scope_segment;
                // The scopes get walked from the innermost to the outermost one, so the last matching catch scope found is the outermost
                // catch body which is left by this break
                for (const auto &[catch_scope, catch_base] : ctx.catch_scopes) {
                    if (catch_scope == ctx.scope.get()) {
                        catch_trace_base = catch_base;
                    }
                }
                ASSERT(ctx.scope->parent_scope != nullptr);
                ctx.scope = ctx.scope->parent_scope;
            }
            ASSERT(ctx.scope == break_scope);
            // If the break target is a loop scope, also clean up the loop scope itself
            if (!last_loop_scopes.empty() && break_scope == last_loop_scopes.back()) {
                ctx.scope = break_scope;
                if (!generate_end_of_scope(builder, ctx)) {
                    return false;
                }
            }
            // Leaving a catch body through a break frees the trace entries of the handled error, so that a loop which repeatedly handles
            // errors does not grow the trace list endlessly
            if (catch_trace_base != nullptr) {
                llvm::Function *const trace_free_fn = Error::error_functions.at("trace_free");
                llvm::Value *const ts_root = Allocation::get(builder, ctx, "flint.stack.root");
                builder.CreateCall(trace_free_fn, {ts_root, catch_trace_base});
            }
            builder.CreateBr(last_merge_blocks.back());
            ctx.scope = old_scope;
            return true;
        }
        case StatementNode::Variation::CALL: {
            const auto *node = statement->as<CallNodeStatement>();
            group_mapping gm = Expression::generate_call(builder, ctx, static_cast<const CallNodeBase *>(node), node);
            return gm.has_value();
        }
        case StatementNode::Variation::CALLABLE_CALL: {
            const auto *node = statement->as<CallableCallNodeStatement>();
            group_mapping gm = Expression::generate_callable_call(builder, ctx, static_cast<const CallableCallNodeBase *>(node), node);
            return gm.has_value();
        }
        case StatementNode::Variation::CATCH: {
            const auto *node = statement->as<CatchNode>();
            return generate_catch_statement(builder, ctx, node);
        }
        case StatementNode::Variation::COMPTIME_DISCARD:
            return true;
        case StatementNode::Variation::CONTINUE: {
            const auto old_scope = ctx.scope;
            const auto &loop_scope = last_loop_scopes.back();
            // A continue is always at the end of the scope
            ctx.scope_segment = UINT32_MAX;
            // Remember the outermost catch body which is left by this continue, if any. Its trace base restores the error trace to the
            // state it had before the caught error. Only the outermost one matters, because it contains all other catch bodies
            llvm::Value *catch_trace_base = nullptr;
            while (ctx.scope != loop_scope) {
                // Generate the end of scope of all nested scopes we are in, like nested if statements for example
                if (!generate_end_of_scope(builder, ctx)) {
                    return false;
                }
                ctx.scope_segment = ctx.scope->parent_scope_segment;
                // The scopes get walked from the innermost to the outermost one, so the last matching catch scope found is the
                // outermost catch body which is left by this continue
                for (const auto &[catch_scope, catch_base] : ctx.catch_scopes) {
                    if (catch_scope == ctx.scope.get()) {
                        catch_trace_base = catch_base;
                    }
                }
                ASSERT(ctx.scope->parent_scope != nullptr);
                ctx.scope = ctx.scope->parent_scope;
            }
            ASSERT(ctx.scope == loop_scope);
            ctx.scope = loop_scope;
            if (!generate_end_of_scope(builder, ctx)) {
                return false;
            }
            // Leaving a catch body through a continue frees the trace entries of the handled error, so that a loop which repeatedly
            // handles errors does not grow the trace list endlessly
            if (catch_trace_base != nullptr) {
                llvm::Function *const trace_free_fn = Error::error_functions.at("trace_free");
                llvm::Value *const ts_root = Allocation::get(builder, ctx, "flint.stack.root");
                builder.CreateCall(trace_free_fn, {ts_root, catch_trace_base});
            }
            builder.CreateBr(last_looparound_blocks.back());
            ctx.scope = old_scope;
            return true;
        }
        case StatementNode::Variation::DATA_FIELD_ASSIGNMENT: {
            const auto *node = statement->as<DataFieldAssignmentNode>();
            return generate_data_field_assignment(builder, ctx, node);
        }
        case StatementNode::Variation::DECLARATION: {
            const auto *node = statement->as<DeclarationNode>();
            return generate_declaration(builder, ctx, node);
        }
        case StatementNode::Variation::DO_WHILE: {
            const auto *node = statement->as<DoWhileNode>();
            return generate_do_while_loop(builder, ctx, node);
        }
        case StatementNode::Variation::ENHANCED_FOR_LOOP: {
            const auto *node = statement->as<EnhForLoopNode>();
            return generate_enh_for_loop(builder, ctx, node);
        }
        case StatementNode::Variation::FOR_LOOP: {
            const auto *node = statement->as<ForLoopNode>();
            return generate_for_loop(builder, ctx, node);
        }
        case StatementNode::Variation::GROUP_ASSIGNMENT: {
            const auto *node = statement->as<GroupAssignmentNode>();
            return generate_group_assignment(builder, ctx, node);
        }
        case StatementNode::Variation::GROUP_DECLARATION: {
            const auto *node = statement->as<GroupDeclarationNode>();
            return generate_group_declaration(builder, ctx, node);
        }
        case StatementNode::Variation::GROUPED_ARRAY_ASSIGNMENT: {
            const auto *node = statement->as<GroupedArrayAssignmentNode>();
            return generate_grouped_array_assignment(builder, ctx, node);
        }
        case StatementNode::Variation::GROUPED_DATA_FIELD_ASSIGNMENT: {
            const auto *node = statement->as<GroupedDataFieldAssignmentNode>();
            return generate_grouped_data_field_assignment(builder, ctx, node);
        }
        case StatementNode::Variation::IF: {
            const auto *node = statement->as<IfNode>();
            std::vector<llvm::BasicBlock *> blocks;
            return generate_if_statement(builder, ctx, blocks, 0, node);
        }
        case StatementNode::Variation::INSTANCE_CALL: {
            const auto *node = statement->as<InstanceCallNodeStatement>();
            Expression::garbage_type garbage;
            group_mapping gm = Expression::generate_instance_call(                              //
                builder, ctx, garbage, 0, static_cast<const InstanceCallNodeBase *>(node), node //
            );
            if (!clear_garbage(builder, garbage)) {
                THROW_BASIC_ERR(ERR_GENERATING);
                return false;
            }
            return gm.has_value();
        }
        case StatementNode::Variation::RETURN: {
            const auto *node = statement->as<ReturnNode>();
            return generate_return_statement(builder, ctx, node);
        }
        case StatementNode::Variation::SWITCH: {
            const auto *node = statement->as<SwitchStatement>();
            return generate_switch_statement(builder, ctx, node);
        }
        case StatementNode::Variation::THROW: {
            const auto *node = statement->as<ThrowNode>();
            return generate_throw_statement(builder, ctx, node);
        }
        case StatementNode::Variation::UNARY_OP: {
            const auto *node = statement->as<UnaryOpStatement>();
            return generate_unary_op_statement(builder, ctx, node);
        }
        case StatementNode::Variation::WHILE: {
            const auto *node = statement->as<WhileNode>();
            return generate_while_loop(builder, ctx, node);
        }
    }
    UNREACHABLE();
}

bool Generator::Statement::clear_garbage(                                                                         //
    llvm::IRBuilder<> &builder,                                                                                   //
    std::unordered_map<unsigned int, std::vector<std::pair<std::shared_ptr<Type>, llvm::Value *const>>> &garbage, //
    const unsigned int depth                                                                                      //
) {
    if (garbage.empty()) {
        return true;
    }
    if (PRINT_GARBAGE) {
        std::cout << YELLOW << "[Debug Info] Garbage information:\n" << DEFAULT;
    }
    for (auto &[key, value] : garbage) {
        if (key < depth) {
            // Skip garbage at a higher depth than the requested depth
            continue;
        }
        if (PRINT_GARBAGE) {
            std::cout << "-- Level " << key << " garbage:\n";
        }
        for (auto [type, llvm_val] : value) {
            if (PRINT_GARBAGE) {
                std::cout << "  -- Type '" << type->to_string() << "' val addr: " << llvm_val << "\n";
            }
            ASSERT(type->is_freeable());
            llvm::Value *free_arg = llvm_val;
            if (!free_arg->getType()->isPointerTy()) {
                IR::aligned_store(builder, free_arg, scratchspace);
                free_arg = scratchspace;
            }
            llvm::Function *const free_fn = Memory::memory_functions.at("free");
            llvm::CallInst *const free_call = builder.CreateCall(free_fn, {free_arg, builder.getInt32(type->get_id())});
            free_call->setMetadata("comment",
                llvm::MDNode::get(context,
                    llvm::MDString ::get(context, "Clear garbage of type '" + type->to_string() + "', depth " + std::to_string(key))));
        }
    }
    if (PRINT_GARBAGE) {
        std::cout << std::endl;
    }
    garbage.clear();
    return true;
}

bool Generator::Statement::generate_body(llvm::IRBuilder<> &builder, GenerationContext &ctx) {
    bool success = true;
    for (const auto &statement : ctx.scope->body) {
        success &= generate_statement(builder, ctx, statement);
    }
    if (!success) {
        return false;
    }

    // Only generate end of scope if the last statement was not a return, throw, break or continue statement
    const auto last_variation = ctx.scope->body.back()->get_variation();
    // Set the scope segment to uint max to clear everything contained in this scope
    ctx.scope_segment = UINT32_MAX;
    if (ctx.scope->parent_scope != nullptr                      //
        && last_variation != StatementNode::Variation::RETURN   //
        && last_variation != StatementNode::Variation::THROW    //
        && last_variation != StatementNode::Variation::BREAK    //
        && last_variation != StatementNode::Variation::CONTINUE //
    ) {
        success &= generate_end_of_scope(builder, ctx);
    }
    return success;
}

bool Generator::Statement::generate_end_of_scope(llvm::IRBuilder<> &builder, GenerationContext &ctx) {
    // Get all variables of this scope that went out of scope
    auto variables = ctx.scope->get_unique_variables(ctx.scope_segment);
    if (variables.empty()) {
        // Do not generate any branches if no variables went out of scope and need to be freed
        return true;
    }
    const bool has_persistents = std::holds_alternative<FunctionNode *>(ctx.scope->function) //
        && std::get<FunctionNode *>(ctx.scope->function)->persistent_count > 0;
    llvm::BasicBlock *prev_block = builder.GetInsertBlock();
    llvm::Instruction *prev_terminator = prev_block->getTerminator();
    llvm::BasicBlock *end_of_scope_block = nullptr;
    llvm::BasicBlock *end_of_scope_persistent_block = nullptr;
    llvm::BasicBlock *merge_block = nullptr;
    bool blocks_created = false;
    for (const auto &[var_name, variable] : variables) {
        // Check if the variable is a function parameter, if it is, dont free it
        // Also check if the variable is a reference to another variable (like in variant switch branches), if it is dont free it
        // Data types are always "freed" beacause they are managed by DIMA thus need to call the `release` function of DIMA
        // Always skip if it's a pseudo-variable like `flint.return_type`, this variable does not really exist outside of compile-time so we
        // never allocate nor free it
        if (variable.is_pseudo_variable) {
            continue;
        }
        if (!variable.type->is_freeable()) {
            continue;
        }
        if (variable.is_fn_param) {
            // Only free variables which are no function parameters
            continue;
        }
        if (variable.is_reference) {
            // Variable does not need to be freed as it's an iterable, for example
            continue;
        }
        // Check if the variable is returned within this scope, if it is we do not free it
        const std::vector<unsigned int> &returned_scopes = variable.return_scope_ids;
        if (std::find(returned_scopes.begin(), returned_scopes.end(), ctx.scope->scope_id) != returned_scopes.end()) {
            continue;
        }
        // If the blocks have not been created yet, create them
        if (!blocks_created) {
            end_of_scope_block = llvm::BasicBlock::Create(                                 //
                context, "end_of_scope_" + std::to_string(ctx.scope->scope_id), ctx.parent //
            );
            if (has_persistents) {
                end_of_scope_persistent_block = llvm::BasicBlock::Create(                                           //
                    context, "end_of_scope_persistent_" + std::to_string(ctx.scope->scope_id) + "block", ctx.parent //
                );
            }
            merge_block = llvm::BasicBlock::Create(context, "end_of_scope_" + std::to_string(ctx.scope->scope_id) + "_merge");
            builder.SetInsertPoint(prev_block);
            if (has_persistents) {
                llvm::Value *const is_callable = Allocation::get(builder, ctx, "flint.stack.is_callable");
                builder.CreateCondBr(is_callable, end_of_scope_block, end_of_scope_persistent_block);
            } else {
                builder.CreateBr(end_of_scope_block);
            }
            blocks_created = true;
        }
        if (variable.is_persistent) {
            builder.SetInsertPoint(end_of_scope_persistent_block);
        } else {
            builder.SetInsertPoint(end_of_scope_block);
        }
        // Check if the variable is an alias type
        std::shared_ptr<Type> var_type = variable.type;
        if (var_type->get_variation() == Type::Variation::ALIAS) {
            const auto *alias_type = var_type->as<AliasType>();
            var_type = alias_type->type;
        }
        // Free the variable by simply calling the `memory.free` function
        const std::string alloca_name = "s" + std::to_string(variable.scope_id) + "::" + var_name;
        llvm::Value *const alloca = Allocation::get(builder, ctx, alloca_name);
        llvm::Value *variable_value = alloca;
        const IR::TypeStorageInfo &variable_type_info = IR::get_type(ctx.parent->getParent(), var_type);
        const bool var_is_array = var_type->get_variation() == Type::Variation::ARRAY && !var_type->as<ArrayType>()->sizes.has_value();
        const bool var_is_str = var_type->to_string() == "str";
        const bool var_is_opaque = var_type->get_variation() == Type::Variation::OPAQUE;
        if ((variable_type_info.is_complex || var_is_array || var_is_str || var_is_opaque) && !variable.is_fn_param) {
            llvm::Type *type_to_load = variable_type_info.is_complex ? PTR_TY : variable_type_info.type;
            variable_value = IR::aligned_load(builder, type_to_load, alloca, "variable_value");
        }
        if (var_type->is_dima_managed()) {
            llvm::Function *release_fn = Module::DIMA::dima_functions.at("release");
            builder.CreateCall(release_fn, {Module::DIMA::get_head(var_type), variable_value});
        } else {
            llvm::Function *free_fn = Memory::memory_functions.at("free");
            builder.CreateCall(free_fn, {variable_value, builder.getInt32(var_type->get_id())});
        }
    }
    if (!blocks_created) {
        // There were no variables which *actually* needed to be freed, so we can just return since we have not emitted any IR code
        return true;
    }
    if (has_persistents) {
        builder.SetInsertPoint(end_of_scope_persistent_block);
        builder.CreateBr(end_of_scope_block);
    }
    builder.SetInsertPoint(end_of_scope_block);
    builder.CreateBr(merge_block);
    merge_block->insertInto(ctx.parent);
    builder.SetInsertPoint(merge_block);
    if (prev_terminator != nullptr) {
        // Move the previous terminator to this basic block to complete the chain, letting the end of scope generation "slide" in between
        // the blocks
        prev_terminator->moveBeforePreserving(*merge_block, merge_block->end());
    }
    return true;
}

bool Generator::Statement::generate_return_statement(llvm::IRBuilder<> &builder, GenerationContext &ctx, const ReturnNode *return_node) {
    // Get the return type of the function
    llvm::Value *stack_ptr = Allocation::get(builder, ctx, "flint.stack");

    // First, always store the error code (0 for no error)
    llvm::Value *error_ptr = builder.CreateStructGEP(                                               //
        type_map.at("type.ts.function"), stack_ptr, Module::ThreadStack::FUNCTION::ERR, "error_ptr" //
    );
    IR::aligned_store(builder, llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 0), error_ptr);

    // If we have a return value, store it in the struct
    if (return_node != nullptr && return_node->return_value.has_value()) {
        // Generate the expression for the return value
        Expression::garbage_type garbage;
        auto return_value = Expression::generate_expression(builder, ctx, garbage, 0, return_node->return_value.value().get());
        if (!return_value.has_value()) {
            THROW_BASIC_ERR(ERR_GENERATING);
            return false;
        }

        // If the rhs is of type `str`, delete the last "garbage", as thats the _actual_ return value
        if (return_node->return_value.value()->type->to_string() == "str" && garbage.count(0) > 0) {
            garbage.at(0).clear();
        }
        if (!clear_garbage(builder, garbage)) {
            THROW_BASIC_ERR(ERR_GENERATING);
            return false;
        }

        // Then, save all values of the return_value in the return struct
        if (return_value.value().size() == 1) {
            llvm::Value *value_ptr = Allocation::get(builder, ctx, "flint.ret.0");
            bool needs_clone = false;
            const ExpressionNode *clone_expr = return_node->return_value.value().get();
            while (clone_expr->get_variation() == ExpressionNode::Variation::TYPE_CAST) {
                clone_expr = clone_expr->as<TypeCastNode>()->expr.get();
            }
            if (clone_expr->type->is_freeable() && clone_expr->type->get_variation() != Type::Variation::DATA) {
                if (clone_expr->get_variation() == ExpressionNode::Variation::VARIABLE           //
                    && ctx.scope->variables.at(clone_expr->as<VariableNode>()->name).is_fn_param //
                ) {
                    needs_clone = true;
                } else if (clone_expr->get_variation() == ExpressionNode::Variation::ARRAY_ACCESS) {
                    const auto *arr = clone_expr->as<ArrayAccessNode>();
                    bool index_is_range = false;
                    for (const auto &idx_expr : arr->indexing_expressions) {
                        if (idx_expr->type->get_variation() == Type::Variation::RANGE) {
                            index_is_range = true;
                            break;
                        }
                    }
                    std::shared_ptr<Type> base_type = arr->base_expr->type;
                    if (base_type->get_variation() == Type::Variation::OPTIONAL) {
                        base_type = base_type->as<OptionalType>()->base_type;
                    }
                    const bool is_slice = (arr->type->to_string() == "str" && base_type->to_string() == "str") //
                        || index_is_range                                                                      //
                        || (arr->type->get_variation() == Type::Variation::ARRAY                               //
                               && base_type->get_variation() == Type::Variation::ARRAY                         //
                               && !arr->type->equals(base_type->as<ArrayType>()->type));
                    if (!is_slice) {
                        needs_clone = true;
                    }
                }
            }
            if (needs_clone) {
                // Clone the value from the return value directly into the value_ptr
                llvm::Function *clone_fn = Memory::memory_functions.at("clone");
                llvm::Value *type_id = builder.getInt32(clone_expr->type->get_id());
                llvm::Value *ret_val = return_value.value().front();
                // If the alias was wrapped (e.g. into an optional) the inner payload is the alias
                // Store the wrapped value first, then clone the inner payload directly into the return slot's inner field
                if (clone_expr->type->get_variation() != Type::Variation::OPTIONAL && ret_val->getType()->isStructTy()) {
                    llvm::Value *inner = builder.CreateExtractValue(ret_val, 1, "ret_inner_alias");
                    IR::aligned_store(builder, ret_val, value_ptr);
                    llvm::StructType *const opt_ty = IR::add_and_or_get_type(                   //
                        ctx.parent->getParent(), return_node->return_value.value()->type, false //
                    );
                    llvm::Value *inner_ptr = builder.CreateStructGEP(opt_ty, value_ptr, 1, "ret_inner_ptr");
                    builder.CreateCall(clone_fn, {inner, inner_ptr, type_id});
                } else {
                    builder.CreateCall(clone_fn, {return_value.value().front(), value_ptr, type_id});
                }
            } else {
                llvm::Value *ret_val = return_value.value().front();
                if (return_node->return_value.value()->type->get_variation() == Type::Variation::VARIANT //
                    && ret_val->getType()->isPointerTy()                                                 //
                ) {
                    llvm::StructType *const variant_ty = IR::add_and_or_get_type(               //
                        ctx.parent->getParent(), return_node->return_value.value()->type, false //
                    );
                    ret_val = IR::aligned_load(builder, variant_ty, ret_val, "loaded_ret_variant");
                }
                llvm::StoreInst *const value_store = IR::aligned_store(builder, ret_val, value_ptr);
                value_store->setMetadata("comment",
                    llvm::MDNode::get(context, llvm::MDString::get(context, "Store result in return field")));
            }
        } else {
            // As there are multiple values being returned we need to check if the the return expression is a group expression
            std::vector<std::unique_ptr<ExpressionNode>> *exprs = nullptr;
            if (return_node->return_value.value()->get_variation() == ExpressionNode::Variation::GROUP_EXPRESSION) {
                exprs = &return_node->return_value.value()->as<GroupExpressionNode>()->expressions;
            }
            for (size_t i = 0; i < return_value.value().size(); i++) {
                llvm::Value *value_ptr = Allocation::get(builder, ctx, "flint.ret." + std::to_string(i));
                // If this return value is a variable, is freeable and is a function parameter then we clone it into the return value
                if (exprs != nullptr                                                               //
                    && exprs->at(i)->type->is_freeable()                                           //
                    && !exprs->at(i)->type->is_dima_managed()                                      //
                    && exprs->at(i)->get_variation() == ExpressionNode::Variation::VARIABLE        //
                    && ctx.scope->variables.at(exprs->at(i)->as<VariableNode>()->name).is_fn_param //
                ) {
                    // Clone the value from the return values directly into the value_ptr
                    llvm::Function *clone_fn = Memory::memory_functions.at("clone");
                    builder.CreateCall(clone_fn, {return_value.value().at(i), value_ptr, builder.getInt32(exprs->at(i)->type->get_id())});
                    continue;
                }
                llvm::Value *ret_val = return_value.value().at(i);
                if (exprs != nullptr && exprs->at(i)->type->get_variation() == Type::Variation::VARIANT //
                    && ret_val->getType()->isPointerTy()                                                //
                ) {
                    llvm::StructType *variant_ty = IR::add_and_or_get_type(ctx.parent->getParent(), exprs->at(i)->type, false);
                    ret_val = IR::aligned_load(builder, variant_ty, ret_val, "loaded_ret_variant");
                }
                llvm::StoreInst *const value_store = IR::aligned_store(builder, ret_val, value_ptr);
                value_store->setMetadata("comment",
                    llvm::MDNode::get(context, llvm::MDString::get(context, "Store result " + std::to_string(i) + " in return field")));
            }
        }
    }

    // Clean up the function's scope before returning
    const auto old_scope = ctx.scope;
    // A break is always at the end of the scope
    ctx.scope_segment = UINT32_MAX;
    while (ctx.scope->parent_scope != nullptr) {
        // Generate the end of scope of all nested scopes we are in, like nested if statements for example
        if (!generate_end_of_scope(builder, ctx)) {
            return false;
        }
        ctx.scope_segment = ctx.scope->parent_scope_segment;
        ctx.scope = ctx.scope->parent_scope;
    }
    if (!generate_end_of_scope(builder, ctx)) {
        return false;
    }
    ctx.scope = old_scope;

    // Restore the trace entries to the state of the function entry to not leak or free any entries of the parent, for example when calling
    // a function inside the catch block of the function which called this function
    if (ctx.entry_trace_depth != nullptr) {
        llvm::Function *const trace_free_fn = Error::error_functions.at("trace_free");
        llvm::Value *const ts_root = Allocation::get(builder, ctx, "flint.stack.root");
        builder.CreateCall(trace_free_fn, {ts_root, ctx.entry_trace_depth});
    }

    // Generate the return instruction and return 'false' (no error)
    builder.CreateRet(builder.getInt1(false));
    return true;
}

bool Generator::Statement::generate_throw_statement(llvm::IRBuilder<> &builder, GenerationContext &ctx, const ThrowNode *throw_node) {
    // Pointer to the error value of the current function
    llvm::Value *error_ptr = builder.CreateStructGEP(                                                                     //
        type_map.at("type.ts.function"), Allocation::get(builder, ctx, "flint.stack"), Module::ThreadStack::FUNCTION::ERR //
    );

    // Generate the expression right of the throw statement, it has to be an error set
    Expression::garbage_type garbage;
    auto expr_result = Expression::generate_expression(builder, ctx, garbage, 0, throw_node->throw_value.get());
    llvm::Value *err_value = expr_result.value().front();
    // Store the error value in the error field of the current function
    IR::aligned_store(builder, err_value, error_ptr);

    // Add a trace entry for the thrown error to the error trace of the thread stack. The file path and the name of the function the entry
    // is created in are baked into the generated code as constant strings (relative to the working directory, like the paths of the test
    // output), so the whole entry can be created without any heap allocation
    if (ctx.function_name_ptr != nullptr) {
        llvm::Function *const trace_add_fn = Error::error_functions.at("trace_add");
        llvm::Value *const ts_root = Allocation::get(builder, ctx, "flint.stack.root");
        const std::string throw_path_str = std::filesystem::relative(throw_node->file_hash.path, std::filesystem::current_path()).string();
        llvm::Value *const throw_path = IR::generate_const_string(ctx.parent->getParent(), throw_path_str);
        builder.CreateCall(trace_add_fn,                                                                                           //
            {ts_root, throw_path, ctx.function_name_ptr, builder.getInt32(throw_node->line), builder.getInt32(throw_node->column)} //
        );
    }

    // If the thrown value is not a producer, then the error slot of the current function now shares the message memory with the source
    // value. Clone the message so that the end-of-scope cleanup can free the error of this function independently of the source value
    if (!throw_node->throw_value->is_producer()) {
        llvm::StructType *const err_type = type_map.at("type.flint.err");
        llvm::Value *const dest_msg_ptr = builder.CreateStructGEP(err_type, error_ptr, 2, "dest_err_msg_ptr");
        llvm::Value *const src_msg = IR::aligned_load(builder, PTR_TY, dest_msg_ptr, "src_err_msg");
        const std::shared_ptr<Type> &str_type = Type::get_primitive_type("str");
        llvm::Function *const clone_fn = Memory::memory_functions.at("clone");
        builder.CreateCall(clone_fn, {src_msg, dest_msg_ptr, builder.getInt32(str_type->get_id())});
    }

    // Clean up the function's scope before throwing an error
    if (!clear_garbage(builder, garbage)) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    // Clean up the function's scope before throwing
    const auto old_scope = ctx.scope;
    // A break is always at the end of the scope
    ctx.scope_segment = UINT32_MAX;
    while (ctx.scope->parent_scope != nullptr) {
        // Generate the end of scope of all nested scopes we are in, like nested if statements for example
        if (!generate_end_of_scope(builder, ctx)) {
            return false;
        }
        ctx.scope_segment = ctx.scope->parent_scope_segment;
        ctx.scope = ctx.scope->parent_scope;
    }
    if (!generate_end_of_scope(builder, ctx)) {
        return false;
    }
    ctx.scope = old_scope;

    // Go through all of the return types and check if there is a string value under them, create an empty string for those
    std::vector<std::shared_ptr<Type>> return_types;
    const std::shared_ptr<Type> &throw_type = throw_node->throw_value->type;
    if (throw_type->get_variation() == Type::Variation::GROUP) {
        return_types = throw_type->as<GroupType>()->types;
    } else {
        return_types.emplace_back(throw_type);
    }

    // Don't fill the return values of the function frame, we rely on the default-values of the return values being stored within the
    // function frame
    builder.CreateRet(builder.getInt1(true));
    return true;
}

void Generator::Statement::generate_if_blocks(llvm::Function *parent, std::vector<llvm::BasicBlock *> &blocks, const IfNode *if_node) {
    // Count total number of branches and create blocks
    const IfNode *current = if_node;
    unsigned int branch_count = 0;

    while (current != nullptr) {
        if (branch_count != 0) {
            // Create then condition block (for the else if blocks)
            blocks.push_back(llvm::BasicBlock::Create(      //
                context,                                    //
                "then_cond" + std::to_string(branch_count)) //
            );
        }

        // Create then block
        blocks.push_back(llvm::BasicBlock::Create( //
            context,                               //
            "then" + std::to_string(branch_count)) //
        );

        // Check for else-if or else
        if (!current->else_scope.has_value()) {
            break;
        }

        const auto &else_scope = current->else_scope.value();
        if (std::holds_alternative<std::unique_ptr<IfNode>>(else_scope)) {
            current = std::get<std::unique_ptr<IfNode>>(else_scope).get();
            ++branch_count;
        } else {
            // If there's a final else block, create it
            const auto &else_statements = std::get<std::shared_ptr<Scope>>(else_scope)->body;
            if (else_statements.empty()) {
                // No empty body allowed
                THROW_BASIC_ERR(ERR_GENERATING);
            }
            blocks.push_back(llvm::BasicBlock::Create( //
                context,                               //
                "else" + std::to_string(branch_count), //
                parent)                                //
            );
            current = nullptr;
        }
    }

    // Create merge block (shared by all branches)
    blocks.push_back(llvm::BasicBlock::Create(context, "merge"));
}

bool Generator::Statement::generate_if_statement( //
    llvm::IRBuilder<> &builder,                   //
    GenerationContext &ctx,                       //
    std::vector<llvm::BasicBlock *> &blocks,      //
    unsigned int nesting_level,                   //
    const IfNode *if_node                         //
) {
    if (if_node == nullptr || if_node->condition == nullptr) {
        // Invalid IfNode: missing condition
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }

    // First call (nesting_level == 0): Create all blocks for entire if-chain
    if (nesting_level == 0) {
        llvm::BasicBlock *current_block = builder.GetInsertBlock();
        generate_if_blocks(ctx.parent, blocks, if_node);
        builder.SetInsertPoint(current_block);
    }

    // Index calculation for current blocks
    unsigned int next_idx;
    unsigned int then_idx;

    if (nesting_level == 0) {
        // The initial if statement, branch between the initial if scope and the merge block / the next condition check
        then_idx = 0;
        next_idx = 1;
    } else {
        // An else if statement, branch between the next if scope (nesting_level * 2) or the next check, if present, or the merge block
        // afterwards
        then_idx = nesting_level * 2;
        next_idx = then_idx + 1;
    }

    // Generate the condition
    const std::shared_ptr<Scope> current_scope = ctx.scope;
    ctx.scope = if_node->then_scope->parent_scope;
    Expression::garbage_type garbage;
    group_mapping condition_arr = Expression::generate_expression(builder, ctx, garbage, 0, if_node->condition.get());
    if (!condition_arr.has_value()) {
        // Failed to generate condition expression
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    ASSERT(condition_arr.value().size() == 1); // The condition must have a bool value type
    llvm::Value *condition = condition_arr.value().at(0);

    // Clear all garbage (temporary variables)
    if (!clear_garbage(builder, garbage)) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }

    // Create conditional branch
    llvm::BranchInst *branch = builder.CreateCondBr( //
        condition,                                   //
        blocks[then_idx],                            //
        blocks[next_idx]                             //
    );
    branch->setMetadata("comment",
        llvm::MDNode::get(context,
            llvm::MDString::get(context,
                "Branch between '" + blocks[then_idx]->getName().str() + "' and '" + blocks[next_idx]->getName().str() +
                    "' based on condition '" + condition->getName().str() + "'")));

    // Generate then branch
    blocks[then_idx]->insertInto(ctx.parent);
    builder.SetInsertPoint(blocks[then_idx]);
    ctx.scope = if_node->then_scope;
    if (!generate_body(builder, ctx)) {
        return false;
    }
    if (builder.GetInsertBlock()->getTerminator() == nullptr) {
        // Branch to merge block
        builder.CreateBr(blocks.back());
    }

    // Handle else-if or else
    if (if_node->else_scope.has_value()) {
        const auto &else_scope = if_node->else_scope.value();
        if (std::holds_alternative<std::unique_ptr<IfNode>>(else_scope)) {
            // Recursive call for else-if
            blocks[next_idx]->insertInto(ctx.parent);
            builder.SetInsertPoint(blocks[next_idx]);
            if (!generate_if_statement(                                  //
                    builder,                                             //
                    ctx,                                                 //
                    blocks,                                              //
                    nesting_level + 1,                                   //
                    std::get<std::unique_ptr<IfNode>>(else_scope).get()) //
            ) {
                THROW_BASIC_ERR(ERR_GENERATING);
                return false;
            }
        } else {
            // Handle final else, if it exists
            const auto &last_else_scope = std::get<std::shared_ptr<Scope>>(else_scope);
            if (!last_else_scope->body.empty()) {
                builder.SetInsertPoint(blocks[next_idx]);
                ctx.scope = last_else_scope;
                if (!generate_body(builder, ctx)) {
                    return false;
                }
                if (builder.GetInsertBlock()->getTerminator() == nullptr) {
                    // Branch to the merge block
                    builder.CreateBr(blocks.back());
                }
            }
        }
    }

    ctx.scope = current_scope;
    // Set the insert point to the merge block
    if (nesting_level == 0) {
        // Now add the merge block to the end of the function
        blocks.back()->insertInto(ctx.parent);
        builder.SetInsertPoint(blocks.back());
    }
    return true;
}

bool Generator::Statement::generate_do_while_loop(llvm::IRBuilder<> &builder, GenerationContext &ctx, const DoWhileNode *do_while_node) {
    llvm::BasicBlock *pred_block = builder.GetInsertBlock();

    std::array<llvm::BasicBlock *, 3> do_while_blocks{};

    do_while_blocks[0] = llvm::BasicBlock::Create(context, "do_while_body", ctx.parent);
    do_while_blocks[1] = llvm::BasicBlock::Create(context, "do_while_cond", ctx.parent);
    last_looparound_blocks.emplace_back(do_while_blocks[1]);
    do_while_blocks[2] = llvm::BasicBlock::Create(context, "merge");
    last_merge_blocks.emplace_back(do_while_blocks[2]);
    last_break_scopes.emplace_back(do_while_node->scope);
    last_loop_scopes.emplace_back(do_while_node->scope);

    builder.SetInsertPoint(pred_block);
    llvm::BranchInst *init_do_while_br = builder.CreateBr(do_while_blocks[0]);
    init_do_while_br->setMetadata("comment",
        llvm::MDNode::get(context,
            llvm::MDString::get(context, "Start the do-while loop in '" + do_while_blocks[0]->getName().str() + "'")));

    builder.SetInsertPoint(do_while_blocks[0]);
    ctx.scope = do_while_node->scope;
    if (!generate_body(builder, ctx)) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    if (builder.GetInsertBlock()->getTerminator() == nullptr) {
        builder.CreateBr(do_while_blocks[1]);
    }

    builder.SetInsertPoint(do_while_blocks[1]);
    const std::shared_ptr<Scope> current_scope = ctx.scope;
    ctx.scope = do_while_node->scope->get_parent();
    Expression::garbage_type garbage;
    group_mapping expression_arr = Expression::generate_expression(builder, ctx, garbage, 0, do_while_node->condition.get());
    llvm::Value *expression = expression_arr.value().front();
    if (!clear_garbage(builder, garbage)) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    llvm::BranchInst *branch = builder.CreateCondBr(expression, do_while_blocks[0], do_while_blocks[2]);
    branch->setMetadata("comment",
        llvm::MDNode::get(context,
            llvm::MDString::get(context,
                "Continue loop in '" + do_while_blocks[0]->getName().str() + "' based on cond '" + expression->getName().str() + "'")));

    do_while_blocks[2]->insertInto(ctx.parent);

    ctx.scope = current_scope;
    builder.SetInsertPoint(do_while_blocks[2]);

    last_looparound_blocks.pop_back();
    last_merge_blocks.pop_back();
    last_break_scopes.pop_back();
    last_loop_scopes.pop_back();
    return true;
}

bool Generator::Statement::generate_while_loop(llvm::IRBuilder<> &builder, GenerationContext &ctx, const WhileNode *while_node) {
    // Get the current block, we need to add a branch instruction to this block to point to the while condition block
    llvm::BasicBlock *pred_block = builder.GetInsertBlock();

    // Create the basic blocks for the condition check, the while body and the merge block
    std::array<llvm::BasicBlock *, 3> while_blocks{};
    // Create then condition block (for the else if blocks)
    while_blocks[0] = llvm::BasicBlock::Create(context, "while_cond", ctx.parent);
    last_looparound_blocks.emplace_back(while_blocks[0]);
    while_blocks[1] = llvm::BasicBlock::Create(context, "while_body", ctx.parent);
    while_blocks[2] = llvm::BasicBlock::Create(context, "merge");
    last_merge_blocks.emplace_back(while_blocks[2]);
    last_break_scopes.emplace_back(while_node->scope);
    last_loop_scopes.emplace_back(while_node->scope);

    // Create the branch instruction in the predecessor block to point to the while_cond block
    builder.SetInsertPoint(pred_block);
    llvm::BranchInst *init_while_br = builder.CreateBr(while_blocks[0]);
    init_while_br->setMetadata("comment",
        llvm::MDNode::get(context, llvm::MDString::get(context, "Start while loop in '" + while_blocks[0]->getName().str() + "'")));

    // Create the condition block's content
    builder.SetInsertPoint(while_blocks[0]);
    const std::shared_ptr<Scope> current_scope = ctx.scope;
    ctx.scope = while_node->scope->get_parent();
    Expression::garbage_type garbage;
    group_mapping expression_arr = Expression::generate_expression(builder, ctx, garbage, 0, while_node->condition.get());
    llvm::Value *expression = expression_arr.value().front();
    if (!clear_garbage(builder, garbage)) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    llvm::BranchInst *branch = builder.CreateCondBr(expression, while_blocks[1], while_blocks[2]);
    branch->setMetadata("comment",
        llvm::MDNode::get(context,
            llvm::MDString::get(context,
                "Continue loop in '" + while_blocks[1]->getName().str() + "' based on cond '" + expression->getName().str() + "'")));

    // Create the while block's body
    builder.SetInsertPoint(while_blocks[1]);
    ctx.scope = while_node->scope;
    if (!generate_body(builder, ctx)) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    if (builder.GetInsertBlock()->getTerminator() == nullptr) {
        // Point back to the condition block to create the loop
        builder.CreateBr(while_blocks[0]);
    }

    // Now add the merge block to the end of the function
    while_blocks[2]->insertInto(ctx.parent);

    // Finally set the builder to the merge block again
    ctx.scope = current_scope;
    builder.SetInsertPoint(while_blocks[2]);
    last_looparound_blocks.pop_back();
    last_merge_blocks.pop_back();
    last_break_scopes.pop_back();
    last_loop_scopes.pop_back();
    return true;
}

bool Generator::Statement::generate_for_loop(llvm::IRBuilder<> &builder, GenerationContext &ctx, const ForLoopNode *for_node) {
    // Get the current block, we need to add a branch instruction to this block to point to the while condition block
    llvm::BasicBlock *pred_block = builder.GetInsertBlock();
    llvm::DebugLoc loop_dbg_location = builder.getCurrentDebugLocation();

    // Generate the instructions from the definition scope (it should only contain the initializer statement, for example 'i32 i = 0')
    const std::shared_ptr<Scope> current_scope = ctx.scope;
    ctx.scope = for_node->definition_scope;
    if (!generate_statement(builder, ctx, ctx.scope->body.front())) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }

    // Create the basic blocks for the condition check, the for loop body and the merge block
    std::array<llvm::BasicBlock *, 4> for_blocks{};
    // Create then condition block (for the else if blocks)
    for_blocks[0] = llvm::BasicBlock::Create(context, "for_cond", ctx.parent);
    for_blocks[1] = llvm::BasicBlock::Create(context, "for_body", ctx.parent);
    for_blocks[2] = llvm::BasicBlock::Create(context, "for_looparound");
    last_looparound_blocks.emplace_back(for_blocks[2]);
    // Create the merge block but don't add it to the parent function yet
    for_blocks[3] = llvm::BasicBlock::Create(context, "merge");
    last_merge_blocks.emplace_back(for_blocks[3]);
    last_break_scopes.emplace_back(for_node->definition_scope);
    last_loop_scopes.emplace_back(ctx.scope);

    // Create the branch instruction in the predecessor block to point to the for_cond block
    builder.SetInsertPoint(pred_block);
    ctx.scope = for_node->definition_scope;
    if (!generate_statement(builder, ctx, ctx.scope->body.front())) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    llvm::BranchInst *init_for_br = builder.CreateBr(for_blocks[0]);
    init_for_br->setMetadata("comment",
        llvm::MDNode::get(context, llvm::MDString::get(context, "Start for loop in '" + for_blocks[0]->getName().str() + "'")));

    // Create the condition block's content
    builder.SetInsertPoint(for_blocks[0]);
    ctx.scope = for_node->definition_scope;
    Expression::garbage_type garbage;
    group_mapping expression_arr = Expression::generate_expression(builder, ctx, garbage, 0, for_node->condition.get());
    llvm::Value *expression = expression_arr.value().at(0); // Conditions only are allowed to have one type, bool
    if (!clear_garbage(builder, garbage)) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    builder.SetCurrentDebugLocation(loop_dbg_location);
    llvm::BranchInst *branch = builder.CreateCondBr(expression, for_blocks[1], for_blocks[3]);
    branch->setMetadata("comment",
        llvm::MDNode::get(context,
            llvm::MDString::get(context,
                "Continue loop in '" + for_blocks[1]->getName().str() + "' based on cond '" + expression->getName().str() + "'")));

    // Create the for loop's body
    builder.SetInsertPoint(for_blocks[1]);
    ctx.scope = for_node->body;
    if (!generate_body(builder, ctx)) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    if (builder.GetInsertBlock()->getTerminator() == nullptr) {
        // Point to the looparound block to create the loop
        builder.CreateBr(for_blocks[2]);
    }

    // Now add the looparound block to the end of the function
    for_blocks[2]->insertInto(ctx.parent);
    builder.SetInsertPoint(for_blocks[2]);
    if (!generate_statement(builder, ctx, for_node->looparound)) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    // Branch back to the loop's condition to finish the loop
    builder.SetCurrentDebugLocation(loop_dbg_location);
    builder.CreateBr(for_blocks[0]);

    // Now add the merge block to the end of the function
    for_blocks[3]->insertInto(ctx.parent);

    // Finally set the builder to the merge block again
    ctx.scope = current_scope;
    last_looparound_blocks.pop_back();
    last_merge_blocks.pop_back();
    last_break_scopes.pop_back();
    last_loop_scopes.pop_back();
    builder.SetInsertPoint(for_blocks[3]);
    return true;
}

bool Generator::Statement::generate_enh_for_loop(llvm::IRBuilder<> &builder, GenerationContext &ctx, const EnhForLoopNode *for_node) {
    llvm::BasicBlock *pred_block = builder.GetInsertBlock();
    llvm::DebugLoc loop_dbg_location = builder.getCurrentDebugLocation();

    // Create the basic blocks for the condition check, the loop body and the merge block
    std::array<llvm::BasicBlock *, 4> for_blocks{};
    // Create then condition block and the body of the loop
    for_blocks[0] = llvm::BasicBlock::Create(context, "for_cond");
    for_blocks[1] = llvm::BasicBlock::Create(context, "for_body");
    for_blocks[2] = llvm::BasicBlock::Create(context, "looparound");
    last_looparound_blocks.emplace_back(for_blocks[2]);
    // Create the merge block but don't add it to the parent function yet
    for_blocks[3] = llvm::BasicBlock::Create(context, "merge");
    last_merge_blocks.emplace_back(for_blocks[3]);
    last_break_scopes.emplace_back(for_node->body);
    last_loop_scopes.emplace_back(for_node->body);

    // Generate the iterable expression
    builder.SetInsertPoint(pred_block);
    Expression::garbage_type garbage{};
    const bool iterable_is_static =                                         //
        for_node->iterable->type->get_variation() == Type::Variation::ARRAY //
        && for_node->iterable->type->as<ArrayType>()->sizes.has_value();
    const group_mapping iterable = Expression::generate_expression(builder, ctx, garbage, 0, for_node->iterable.get(), iterable_is_static);
    if (!iterable.has_value()) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    if (iterable.value().size() > 1 && for_node->iterable->type->get_variation() != Type::Variation::RANGE) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    llvm::Value *const iterable_expr = iterable.value().front();
    llvm::Type *const str_type = IR::get_type(ctx.parent->getParent(), Type::get_primitive_type("type.flint.str")).type;
    llvm::Value *length = nullptr;
    llvm::Value *value_ptr = nullptr;
    llvm::Type *element_type = nullptr;
    llvm::Value *lower_bound = nullptr;
    llvm::Value *upper_bound = nullptr;
    const bool is_range = for_node->iterable->type->get_variation() == Type::Variation::RANGE;
    if (for_node->iterable->type->get_variation() == Type::Variation::ARRAY) {
        const auto *array_type = for_node->iterable->type->as<ArrayType>();
        if (iterable_is_static) {
            // Is a static array
            size_t length_sum = 1;
            for (const size_t len : array_type->sizes.value()) {
                length_sum *= len;
            }
            length = builder.getInt64(length_sum);
            value_ptr = builder.CreateBitCast(iterable_expr, PTR_TY);
        } else {
            // Is a dynamic array
            llvm::Value *const dim_ptr = builder.CreateStructGEP(str_type, iterable_expr, 0, "dim_ptr");
            llvm::Value *const dimensionality = IR::aligned_load(builder, builder.getInt64Ty(), dim_ptr, "dimensionality");
            IR::aligned_store(builder, builder.getInt64(1), scratchspace);
            llvm::Value *const len_ptr = builder.CreateStructGEP(str_type, iterable_expr, 1, "len_ptr");
            for (size_t i = 0; i < array_type->dimensionality; i++) {
                llvm::Value *const single_len_ptr = builder.CreateGEP(builder.getInt64Ty(), len_ptr, builder.getInt64(i));
                llvm::Value *const single_len = IR::aligned_load(builder, builder.getInt64Ty(), single_len_ptr, "len_" + std::to_string(i));
                llvm::Value *len_val = IR::aligned_load(builder, builder.getInt64Ty(), scratchspace);
                len_val = builder.CreateMul(len_val, single_len);
                IR::aligned_store(builder, len_val, scratchspace);
            }
            length = IR::aligned_load(builder, builder.getInt64Ty(), scratchspace, "length");
            // The values start right after the lengths
            value_ptr = builder.CreateGEP(builder.getInt64Ty(), len_ptr, dimensionality);
        }
        const IR::TypeStorageInfo &type_info = IR::get_type(ctx.parent->getParent(), array_type->type);
        element_type = array_type->type->is_dima_managed() ? PTR_TY : type_info.type;
    } else if (is_range) {
        ASSERT(iterable.value().size() == 2);
        lower_bound = iterable.value().front();
        upper_bound = iterable.value().back();
        llvm::Value *calculated_length = builder.CreateSub(upper_bound, lower_bound, "range_length");
        // Ensure length is positive
        llvm::Value *is_positive = builder.CreateICmpSGE(calculated_length, builder.getInt64(0), "is_positive");
        llvm::BasicBlock *range_error_block = llvm::BasicBlock::Create(context, "range_error", ctx.parent);
        llvm::BasicBlock *range_continue_block = llvm::BasicBlock::Create(context, "range_continue", ctx.parent);
        builder.CreateCondBr(is_positive, range_continue_block, range_error_block);

        builder.SetInsertPoint(range_error_block);
        // For simplicity, set length to 0 and continue
        // TODO: Print error that range is the wrong way around
        llvm::Value *error_length = builder.getInt64(0);
        llvm::Function *printf_function = c_functions.at(PRINTF);
        llvm::Value *err_format = IR::generate_const_string(ctx.parent->getParent(), "ERROR: Incorrect range used in for loop: %zu..%zu\n");
        builder.CreateCall(printf_function, {err_format, lower_bound, upper_bound});
        builder.CreateBr(range_continue_block);

        builder.SetInsertPoint(range_continue_block);
        llvm::PHINode *length_phi = builder.CreatePHI(builder.getInt64Ty(), 2, "length_phi");
        length_phi->addIncoming(calculated_length, pred_block);
        length_phi->addIncoming(error_length, range_error_block);
        length = length_phi;
        element_type = builder.getInt64Ty();
    } else {
        // Is a 'str' type
        llvm::Value *len_ptr = builder.CreateStructGEP(str_type, iterable_expr, 0, "len_ptr");
        length = IR::aligned_load(builder, builder.getInt64Ty(), len_ptr, "length");
        value_ptr = builder.CreateStructGEP(str_type, iterable_expr, 1, "value_ptr");
        element_type = builder.getInt8Ty();
    }

    std::string tuple_alloca_name;
    llvm::Type *tuple_type = nullptr;
    std::string index_alloca_name;
    if (std::holds_alternative<std::string>(for_node->iterators)) {
        const unsigned int scope_id = for_node->definition_scope->scope_id;
        tuple_alloca_name = "s" + std::to_string(scope_id) + "::" + std::get<std::string>(for_node->iterators);
        const auto tuple_var = for_node->definition_scope->variables.at(std::get<std::string>(for_node->iterators));
        tuple_type = IR::get_type(ctx.parent->getParent(), tuple_var.type).type;
        llvm::Value *idx_ptr = builder.CreateStructGEP(tuple_type, Allocation::get(builder, ctx, tuple_alloca_name), 0, "idx_ptr");
        IR::aligned_store(builder, builder.getInt64(0), idx_ptr);
    } else {
        const auto iterators = std::get<std::pair<std::optional<std::string>, std::optional<std::string>>>(for_node->iterators);
        const unsigned int scope_id = for_node->definition_scope->scope_id;
        if (iterators.first.has_value()) {
            index_alloca_name = "s" + std::to_string(scope_id) + "::" + iterators.first.value();
        } else {
            index_alloca_name = "s" + std::to_string(scope_id) + "::IDX";
        }
        IR::aligned_store(builder, builder.getInt64(0), Allocation::get(builder, ctx, index_alloca_name));
        // The second element will be handled later
    }
    builder.CreateBr(for_blocks[0]);

    for_blocks[0]->insertInto(ctx.parent);
    for_blocks[1]->insertInto(ctx.parent);

    // Create the condition
    builder.SetInsertPoint(for_blocks[0]);
    // Check if the current index is smaller than the length to iterate through
    // First, get the current index
    llvm::Value *current_index = nullptr;
    llvm::Value *idx_ptr = nullptr;
    if (std::holds_alternative<std::string>(for_node->iterators)) {
        idx_ptr = builder.CreateStructGEP(tuple_type, Allocation::get(builder, ctx, tuple_alloca_name), 0, "idx_ptr");
        current_index = IR::aligned_load(builder, builder.getInt64Ty(), idx_ptr, "current_index");
    } else {
        current_index = IR::aligned_load(builder, builder.getInt64Ty(), Allocation::get(builder, ctx, index_alloca_name), "current_index");
    }
    // Then check if the index is still smaller than the length and branch accordingly
    llvm::Value *in_range = builder.CreateICmpULT(current_index, length, "in_range");
    builder.SetCurrentDebugLocation(loop_dbg_location);
    builder.CreateCondBr(in_range, for_blocks[1], for_blocks[3]);

    // Now to the body itself. First we need to store the current element in its respective alloca / inside the tuple before we generate the
    // body
    builder.SetInsertPoint(for_blocks[1]);
    // Load the current element from the iterable
    llvm::Value *current_element_ptr = nullptr;
    llvm::Value *current_element = nullptr;
    if (is_range) {
        // For ranges, compute element = lower_bound + current_index
        current_element = builder.CreateAdd(lower_bound, current_index, "range_element");
        // If elem is stored in alloca, we'll store this value there below
    } else {
        current_element_ptr = builder.CreateGEP(element_type, value_ptr, current_index, "current_element_ptr");
        current_element = IR::aligned_load(builder, element_type, current_element_ptr, "current_element");
    }
    // We need to store the element in the tuple / in the element alloca
    if (std::holds_alternative<std::string>(for_node->iterators)) {
        llvm::Value *elem_ptr = builder.CreateStructGEP(tuple_type, Allocation::get(builder, ctx, tuple_alloca_name), 1, "elem_ptr");
        IR::aligned_store(builder, current_element, elem_ptr);
    } else {
        // If we have a elem variable the elem variable is actually just the iterable element itself
        const auto iterators = std::get<std::pair<std::optional<std::string>, std::optional<std::string>>>(for_node->iterators);
        if (iterators.second.has_value()) {
            const unsigned int scope_id = for_node->definition_scope->scope_id;
            const std::string element_alloca_name = "s" + std::to_string(scope_id) + "::" + iterators.second.value();
            if (is_range) {
                llvm::Value *const element_alloca = Allocation::get(builder, ctx, element_alloca_name);
                IR::aligned_store(builder, current_element, element_alloca);
            } else {
                // The element variable is the element of the iterable itself, so it can only be described by the pointer to it
                ASSERT(ctx.allocations.find(element_alloca_name) == ctx.allocations.end());
                ctx.allocations.erase(element_alloca_name);
                ctx.allocations.emplace(element_alloca_name, AllocationInfo::element(value_ptr, element_type, current_index));
            }
        }
    }
    // Then we generate the body itself
    auto old_scope = ctx.scope;
    ctx.scope = for_node->body;
    if (!generate_body(builder, ctx)) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    ctx.scope = old_scope;
    if (builder.GetInsertBlock()->getTerminator() == nullptr) {
        // Point to the looparound block to create the loop
        builder.CreateBr(for_blocks[2]);
    }

    // At the looparound block we increment the index and branch back to the condition
    for_blocks[2]->insertInto(ctx.parent);
    builder.SetInsertPoint(for_blocks[2]);
    llvm::Value *new_index = builder.CreateAdd(current_index, builder.getInt64(1), "new_index");
    if (std::holds_alternative<std::string>(for_node->iterators)) {
        IR::aligned_store(builder, new_index, idx_ptr);
    } else {
        IR::aligned_store(builder, new_index, Allocation::get(builder, ctx, index_alloca_name));
    }
    // Branch back to the loop's condition to finish the loop
    builder.SetCurrentDebugLocation(loop_dbg_location);
    builder.CreateBr(for_blocks[0]);

    // Finally set the insert point to the merge block and return
    for_blocks[3]->insertInto(ctx.parent);
    builder.SetInsertPoint(for_blocks[3]);
    last_looparound_blocks.pop_back();
    last_merge_blocks.pop_back();
    last_break_scopes.pop_back();
    last_loop_scopes.pop_back();
    return true;
}

bool Generator::Statement::generate_optional_switch_statement( //
    llvm::IRBuilder<> &builder,                                //
    GenerationContext &ctx,                                    //
    const SwitchStatement *switch_statement,                   //
    llvm::Value *switch_value                                  //
) {
    llvm::BasicBlock *pred_block = builder.GetInsertBlock();
    llvm::StructType *const opt_struct_type = IR::add_and_or_get_type(ctx.parent->getParent(), switch_statement->switcher->type, false);
    const std::string switch_root_name = Allocation::materialize_switch_root( //
        builder, ctx, switch_value, opt_struct_type, switch_statement         //
    );
    const std::shared_ptr<Scope> original_scope = ctx.scope;
    std::vector<llvm::BasicBlock *> branch_blocks;
    branch_blocks.reserve(switch_statement->branches.size());
    llvm::BasicBlock *default_block = nullptr;
    llvm::BasicBlock *merge_block = llvm::BasicBlock::Create(context, "merge");

    last_merge_blocks.emplace_back(merge_block);
    last_break_scopes.emplace_back(original_scope);

    int value_block_idx = -1;
    for (size_t i = 0; i < switch_statement->branches.size(); i++) {
        const auto &branch = switch_statement->branches[i];
        // Check if it's the default branch
        if (branch.matches.front()->get_variation() == ExpressionNode::Variation::SWITCH_DEFAULT) {
            if (default_block != nullptr) {
                // Two default blocks have been defined, only one is allowed
                THROW_BASIC_ERR(ERR_GENERATING);
                return false;
            }
            branch_blocks.push_back(llvm::BasicBlock::Create(context, "default", ctx.parent));
            default_block = branch_blocks[i];
        } else {
            branch_blocks.push_back(llvm::BasicBlock::Create(context, "branch_" + std::to_string(i), ctx.parent));
        }
        builder.SetInsertPoint(branch_blocks[i]);
        if (branch.matches.front()->get_variation() == ExpressionNode::Variation::SWITCH_MATCH) {
            const auto *match_node = branch.matches.front()->as<SwitchMatchNode>();
            if (match_node->name.has_value()) {
                const std::string var_str = "s" + std::to_string(branch.body->parent_scope->scope_id) + "::" + match_node->name.value();
                ctx.allocations.emplace(var_str, AllocationInfo::slot_field(switch_root_name, opt_struct_type, 1));
            }
            value_block_idx = i;
        }
        ctx.scope = branch.body;
        if (!generate_body(builder, ctx)) {
            THROW_BASIC_ERR(ERR_GENERATING);
            return false;
        }
        if (builder.GetInsertBlock()->getTerminator() == nullptr) {
            // Point to the merge block if this case branch has no terminator
            builder.CreateBr(merge_block);
        }
    }
    // Now set the insert point to the pred block to actually generate the switch itself
    builder.SetInsertPoint(pred_block);

    // Because it's a switch on an optional we can have a simple conditional branch here instead of the switch
    llvm::Value *const var_alloca = Allocation::get(builder, ctx, switch_root_name);
    // We just check for the "has_value" field and branch to our blocks depending on that field's value
    llvm::Value *const has_value_ptr = builder.CreateStructGEP(opt_struct_type, var_alloca, 0, "has_value_ptr");
    llvm::Value *const has_value_i8 = IR::aligned_load(builder, builder.getInt8Ty(), has_value_ptr, "has_value_i8");
    llvm::Value *const has_value = builder.CreateICmpNE(has_value_i8, builder.getInt8(0), "has_value");
    llvm::BasicBlock *const has_value_block = branch_blocks.at(value_block_idx);
    // If value block idx == 1 none block is 0, if it's 0 the none block is idx 1
    llvm::BasicBlock *none_block = branch_blocks.at(1 - value_block_idx);
    builder.CreateCondBr(has_value, has_value_block, none_block);

    // Set the insert point back to the merge block
    last_merge_blocks.pop_back();
    last_break_scopes.pop_back();
    ctx.scope = original_scope;
    merge_block->insertInto(ctx.parent);
    builder.SetInsertPoint(merge_block);
    return true;
}

bool Generator::Statement::generate_variant_switch_statement( //
    llvm::IRBuilder<> &builder,                               //
    GenerationContext &ctx,                                   //
    const SwitchStatement *switch_statement,                  //
    llvm::Value *switch_value                                 //
) {
    llvm::BasicBlock *pred_block = builder.GetInsertBlock();
    const std::shared_ptr<Scope> original_scope = ctx.scope;
    std::vector<llvm::BasicBlock *> branch_blocks;
    branch_blocks.reserve(switch_statement->branches.size());
    llvm::BasicBlock *default_block = nullptr;
    llvm::BasicBlock *merge_block = llvm::BasicBlock::Create(context, "merge");

    last_merge_blocks.emplace_back(merge_block);
    last_break_scopes.emplace_back(original_scope);

    // The switcher must be a variant type
    const auto *variant_type = switch_statement->switcher->type->as<VariantType>();
    llvm::StructType *variant_struct_type;
    if (variant_type->is_err_variant) {
        variant_struct_type = type_map.at("type.flint.err");
    } else {
        variant_struct_type = IR::add_and_or_get_type(ctx.parent->getParent(), switch_statement->switcher->type, false);
    }
    const std::string switch_root_name = Allocation::materialize_switch_root( //
        builder, ctx, switch_value, variant_struct_type, switch_statement     //
    );
    switch_value = IR::aligned_load(builder, variant_struct_type, Allocation::get(builder, ctx, switch_root_name), "loaded_rhs");

    for (size_t i = 0; i < switch_statement->branches.size(); i++) {
        const auto &branch = switch_statement->branches[i];
        // Check if it's the default branch
        const bool is_default = branch.matches.front()->get_variation() == ExpressionNode::Variation::SWITCH_DEFAULT;
        if (is_default) {
            if (default_block != nullptr) {
                // Two default blocks have been defined, only one is allowed
                THROW_BASIC_ERR(ERR_GENERATING);
                return false;
            }
            branch_blocks.push_back(llvm::BasicBlock::Create(context, "default", ctx.parent));
            default_block = branch_blocks[i];
        } else {
            branch_blocks.push_back(llvm::BasicBlock::Create(context, "branch_" + std::to_string(i), ctx.parent));
        }
        builder.SetInsertPoint(branch_blocks[i]);

        if (!is_default) {
            const auto *match_node = branch.matches.front()->as<SwitchMatchNode>();
            if (match_node->name.has_value()) {
                const std::string var_str = "s" + std::to_string(branch.body->parent_scope->scope_id) + "::" + match_node->name.value();
                if (variant_type->is_err_variant) {
                    if (match_node->type->to_string() == "anyerror") {
                        default_block = branch_blocks[i];
                    }
                    ctx.allocations.emplace(var_str, AllocationInfo::slot_alias(switch_root_name));
                } else {
                    ctx.allocations.emplace(var_str, AllocationInfo::slot_field(switch_root_name, variant_struct_type, 1));
                }
            }
        }

        ctx.scope = branch.body;
        if (!generate_body(builder, ctx)) {
            THROW_BASIC_ERR(ERR_GENERATING);
            return false;
        }
        if (builder.GetInsertBlock()->getTerminator() == nullptr) {
            // Point to the merge block if this case branch has no terminator
            builder.CreateBr(merge_block);
        }
    }
    // Now set the insert point to the pred block to actually generate the switch itself
    builder.SetInsertPoint(pred_block);

    // Create the switch instruction. Branch to the default block, if one exists, when no default block exists we jump to the merge
    // block
    llvm::SwitchInst *switch_inst = nullptr;
    switch_value = builder.CreateExtractValue(switch_value, {0}, "variant_flag");
    if (default_block == nullptr) {
        switch_inst = builder.CreateSwitch(switch_value, merge_block, switch_statement->branches.size());
    } else {
        switch_inst = builder.CreateSwitch(switch_value, default_block, switch_statement->branches.size() - 1);
    }

    // Add the cases to the switch instruction
    for (size_t i = 0; i < switch_statement->branches.size(); i++) {
        const auto &branch = switch_statement->branches[i];
        // Skip the default node, this block is not targetted directly by any switch expression
        if (branch_blocks[i] == default_block) {
            continue;
        }
        const auto *match_node = branch.matches.front()->as<SwitchMatchNode>();
        if (variant_type->is_err_variant) {
            const auto *err_set_type = match_node->type->as<ErrorSetType>();
            switch_inst->addCase(builder.getInt32(err_set_type->error_node->error_id), branch_blocks[i]);
        } else {
            switch_inst->addCase(builder.getInt8(match_node->id), branch_blocks[i]);
        }
    }

    // Set the insert point back to the merge block
    last_merge_blocks.pop_back();
    last_break_scopes.pop_back();
    ctx.scope = original_scope;
    merge_block->insertInto(ctx.parent);
    builder.SetInsertPoint(merge_block);
    return true;
}

bool Generator::Statement::generate_switch_statement( //
    llvm::IRBuilder<> &builder,                       //
    GenerationContext &ctx,                           //
    const SwitchStatement *switch_statement           //
) {
    const auto switcher_type_variation = switch_statement->switcher->type->get_variation();
    const bool is_reference = (switcher_type_variation == Type::Variation::OPTIONAL       //
                                  || switcher_type_variation == Type::Variation::VARIANT) //
        && Expression::is_switcher_lvalue(switch_statement->switcher.get());

    // Generate the switch expression
    Expression::garbage_type garbage;
    group_mapping expr_result = Expression::generate_expression(builder, ctx, garbage, 0, switch_statement->switcher.get(), is_reference);
    if (!expr_result.has_value() || expr_result.value().empty()) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    llvm::Value *switch_value = expr_result.value().front();
    if (!clear_garbage(builder, garbage)) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }

    // Generate the switch branches specially if we switch on various types
    if (switcher_type_variation == Type::Variation::OPTIONAL) {
        return generate_optional_switch_statement(builder, ctx, switch_statement, switch_value);
    }
    if (switcher_type_variation == Type::Variation::VARIANT) {
        return generate_variant_switch_statement(builder, ctx, switch_statement, switch_value);
    }

    // Create the basic blocks for the switch branches and fill those basic blocks at the same time, e.g. generate the body of the switch
    // branches right here as well
    llvm::BasicBlock *pred_block = builder.GetInsertBlock();
    std::vector<llvm::BasicBlock *> branch_blocks;
    branch_blocks.reserve(switch_statement->branches.size());
    const std::shared_ptr<Scope> original_scope = ctx.scope;
    llvm::BasicBlock *default_block = nullptr;
    llvm::BasicBlock *merge_block = llvm::BasicBlock::Create(context, "merge");

    last_merge_blocks.emplace_back(merge_block);
    last_break_scopes.emplace_back(original_scope);

    // It's a "normal" switch
    for (size_t i = 0; i < switch_statement->branches.size(); i++) {
        const auto &branch = switch_statement->branches[i];
        // Check if it's the default branch
        if (branch.matches.front()->get_variation() == ExpressionNode::Variation::SWITCH_DEFAULT) {
            if (default_block != nullptr) {
                // Two default blocks have been defined, only one is allowed
                THROW_BASIC_ERR(ERR_GENERATING);
                return false;
            }
            branch_blocks.push_back(llvm::BasicBlock::Create(context, "default", ctx.parent));
            default_block = branch_blocks[i];
        } else {
            branch_blocks.push_back(llvm::BasicBlock::Create(context, "branch_" + std::to_string(i), ctx.parent));
        }
        builder.SetInsertPoint(branch_blocks[i]);
        ctx.scope = branch.body;
        if (!generate_body(builder, ctx)) {
            THROW_BASIC_ERR(ERR_GENERATING);
            return false;
        }
        if (builder.GetInsertBlock()->getTerminator() == nullptr) {
            // Point to the merge block if this case branch has no terminator
            builder.CreateBr(merge_block);
        }
    }
    // Now set the insert point to the pred block to actually generate the switch itself
    builder.SetInsertPoint(pred_block);

    // Create the switch instruction. Branch to the default block, if one exists, when no default block exists we jump to the merge
    // block
    if (switch_statement->switcher->type->get_variation() == Type::Variation::ERROR_SET) {
        switch_value = builder.CreateExtractValue(switch_value, {1}, "error_value");
    }
    llvm::SwitchInst *switch_inst = nullptr;
    if (default_block == nullptr) {
        switch_inst = builder.CreateSwitch(switch_value, merge_block, switch_statement->branches.size());
    } else {
        switch_inst = builder.CreateSwitch(switch_value, default_block, switch_statement->branches.size() - 1);
    }

    // Add the cases to the switch instruction
    for (size_t i = 0; i < switch_statement->branches.size(); i++) {
        const auto &branch = switch_statement->branches[i];
        // Skip the default node, this block is not targetted directly by any switch expression
        if (branch.matches.front()->get_variation() == ExpressionNode::Variation::SWITCH_DEFAULT) {
            continue;
        }

        // Generate the case values
        for (auto &match : branch.matches) {
            if (match->get_variation() == ExpressionNode::Variation::LITERAL) {
                const auto *literal_node = match->as<LiteralNode>();
                if (std::holds_alternative<LitError>(literal_node->value)) {
                    const LitError &lit_err = std::get<LitError>(literal_node->value);
                    const auto *error_type = lit_err.error_type->as<ErrorSetType>();
                    const auto pair = error_type->error_node->get_id_msg_pair_of_value(lit_err.value);
                    ASSERT(pair.has_value());
                    switch_inst->addCase(builder.getInt32(pair.value().first), branch_blocks[i]);
                    continue;
                }
            }
            Expression::garbage_type case_garbage;
            group_mapping case_expr = Expression::generate_expression(builder, ctx, case_garbage, 0, match.get());
            llvm::Value *case_value = case_expr.value().front();
            if (!clear_garbage(builder, case_garbage)) {
                THROW_BASIC_ERR(ERR_GENERATING);
                return false;
            }

            // Add the case to the switch
            llvm::ConstantInt *const_case = llvm::dyn_cast<llvm::ConstantInt>(case_value);
            if (!const_case) {
                // Switch case value must be a constant integer
                THROW_BASIC_ERR(ERR_GENERATING);
                return false;
            }

            switch_inst->addCase(const_case, branch_blocks[i]);
        }
    }

    // Set the insert point back to the merge block
    last_merge_blocks.pop_back();
    last_break_scopes.pop_back();
    ctx.scope = original_scope;
    merge_block->insertInto(ctx.parent);
    builder.SetInsertPoint(merge_block);
    return true;
}

bool Generator::Statement::generate_catch_statement(llvm::IRBuilder<> &builder, GenerationContext &ctx, const CatchNode *catch_node) {
    // The catch statement is basically just an if check if the err value of the function return is != 0 or not
    const CallNodeBase *call_node = catch_node->call_node;
    std::string fn_name;
    if (call_node->function == nullptr) {
        // It's a callable
        const auto *callable = static_cast<const CallableCallNodeBase *>(call_node);
        fn_name = callable->callable_variable;
    } else {
        fn_name = call_node->function->name;
    }

    llvm::BasicBlock *last_block = &ctx.parent->back();
    llvm::BasicBlock *first_block = &ctx.parent->front();
    // Create basic block for the catch block
    llvm::BasicBlock *current_block = builder.GetInsertBlock();

    // Check if the current block is the last block, if it is not, insert right after the current block
    bool will_insert_after = current_block == last_block || current_block != first_block;
    llvm::BasicBlock *insert_before = will_insert_after ? (current_block->getNextNode()) : current_block;

    llvm::BasicBlock *catch_block = llvm::BasicBlock::Create(          //
        context,                                                       //
        fn_name + "_" + std::to_string(call_node->call_id) + "_catch", //
        ctx.parent,                                                    //
        insert_before                                                  //
    );
    llvm::BasicBlock *merge_block = llvm::BasicBlock::Create(          //
        context,                                                       //
        fn_name + "_" + std::to_string(call_node->call_id) + "_merge", //
        nullptr,                                                       //
        insert_before                                                  //
    );
    builder.SetInsertPoint(current_block);

    // Create the branching operation
    builder.CreateCondBr(last_err_values.first, catch_block, merge_block)
        ->setMetadata("comment",
            llvm::MDNode::get(context,
                llvm::MDString::get(context, "Branch to '" + catch_block->getName().str() + "' if '" + fn_name + "' returned error")));

    const std::shared_ptr<Scope> current_scope = ctx.scope;
    ctx.scope = catch_node->scope;
    builder.SetInsertPoint(catch_block);

    // The error trace depth the thread stack had right before the call of the caught function. It is taken at the very start of
    // the catch block (before the body is generated, which may itself contain nested calls with catches), so it is independent of any
    // `last_err_base` changes made while generating the catch body. The depth is pushed onto the active catch scopes, so that leaving
    // the catch body through a break of a continue can restore the trace as well
    ASSERT(last_err_base != nullptr);
    ctx.catch_scopes.emplace_back(catch_node->scope.get(), last_err_base);

    // Load the error value
    llvm::Value *const stack_frame = last_err_values.second;
    llvm::Value *const err_ptr = builder.CreateStructGEP(                                           //
        type_map.at("type.ts.function"), stack_frame, Module::ThreadStack::FUNCTION::ERR, "err_ptr" //
    );
    llvm::LoadInst *err_val = IR::aligned_load(builder,             //
        llvm::Type::getInt32Ty(context),                            //
        err_ptr,                                                    //
        fn_name + "_" + std::to_string(call_node->call_id) + "_err" //
    );
    err_val->setMetadata("comment",
        llvm::MDNode::get(context,
            llvm::MDString::get(context, "Load err val of call '" + fn_name + "::" + std::to_string(call_node->call_id) + "'")));
    if (catch_node->var_name.has_value()) {
        // Add the error variable to the list of allocations (temporarily)
        const std::string err_alloca_name = "s" + std::to_string(catch_node->scope->scope_id) + "::" + catch_node->var_name.value();
        ctx.allocations.insert({err_alloca_name, AllocationInfo::plain_value(err_ptr)});

        // Emit debug info for the catch variable if in debug mode
        if (OPTIMIZE_MODE == OptimizeMode::DEBUG) {
            llvm::DISubprogram *const subprogram = ctx.parent->getSubprogram();
            ASSERT(subprogram != nullptr);
            llvm::DIFile *file_meta = nullptr;
            if (Debug::debug_files.find(catch_node->file_hash) != Debug::debug_files.end()) {
                file_meta = Debug::debug_files.at(catch_node->file_hash);
            }
            if (Debug::DCU != nullptr) {
                file_meta = Debug::DCU->getFile();
            }
            ASSERT(file_meta != nullptr);
            const std::string &vname = catch_node->var_name.value();
            llvm::DIType *const debug_type = Debug::get_or_create_debug_type(        //
                ctx.parent->getParent(), catch_node->scope->variables.at(vname).type //
            );
            llvm::DILocalVariable *const catch_variable = Debug::DIB->createAutoVariable( //
                subprogram, vname, file_meta, catch_node->line, debug_type, true          //
            );
            llvm::DIExpression *const catch_expr = Debug::DIB->createExpression({llvm::dwarf::DW_OP_deref});
            llvm::DILocation *const catch_expr_location = llvm::DILocation::get(context, catch_node->line, 0, subprogram);
            Debug::DIB->insertDbgValueIntrinsic(err_ptr, catch_variable, catch_expr, catch_expr_location, builder.GetInsertBlock()->end());
        }

        // Generate the body of the catch block
        if (!generate_body(builder, ctx)) {
            THROW_BASIC_ERR(ERR_GENERATING);
            return false;
        }
        // Remove the error variable from the list of allocations
        ctx.allocations.erase(err_alloca_name);
    } else {
        // Generate the implicit switch on the error value
        ASSERT(catch_node->scope->body.size() == 1);
        const auto *switch_statement = catch_node->scope->body.front()->as<SwitchStatement>();
        // The parser registers a synthetic `flint.value_err` scope variable for implicit catches, end-of-scope unwinding resolves scope
        // variables by name, so this allocation must exist while the switch body is generated
        const std::string err_alloca_name = "s" + std::to_string(catch_node->scope->scope_id) + "::flint.value_err";
        ctx.allocations.insert({err_alloca_name, AllocationInfo::plain_value(err_ptr)});
        if (!generate_variant_switch_statement(builder, ctx, switch_statement, err_ptr)) {
            THROW_BASIC_ERR(ERR_GENERATING);
            return false;
        }
        ctx.allocations.erase(err_alloca_name);
    }

    // Add branch to the merge block from the catch block if it does not contain a terminator (return or throw)
    // If the catch block has its own blocks, we actually dont need to check the catch block but the second last block in the function
    // (the last one is the merge block)
    if (builder.GetInsertBlock()->getTerminator() == nullptr) {
        // Leaving the catch body through the fall-through frees the trace entries of the handled error and restores the trace to the state
        // it had before the caught function was called
        llvm::Function *const trace_free_fn = Error::error_functions.at("trace_free");
        llvm::Value *const ts_root = Allocation::get(builder, ctx, "flint.stack.root");
        builder.CreateCall(trace_free_fn, {ts_root, ctx.catch_scopes.back().second});
        builder.CreateBr(merge_block);
    }
    ctx.catch_scopes.pop_back();

    // Now add the merge block to the end of the function
    merge_block->insertInto(ctx.parent);

    // Set the insert block to the merge block again
    ctx.scope = current_scope;
    builder.SetInsertPoint(merge_block);
    return true;
}

bool Generator::Statement::generate_group_declaration( //
    llvm::IRBuilder<> &builder,                        //
    GenerationContext &ctx,                            //
    const GroupDeclarationNode *declaration_node       //
) {
    Expression::garbage_type garbage;
    auto expression = Expression::generate_expression(builder, ctx, garbage, 0, declaration_node->initializer.get());
    if (!expression.has_value()) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    ASSERT(declaration_node->variables.size() == expression.value().size());

    // Delete all level-0 garbage, as thats the "garbage" thats saved on the variables
    if (garbage.count(0) > 0) {
        garbage.at(0).clear();
    }
    if (!clear_garbage(builder, garbage)) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }

    unsigned int elem_idx = 0;
    for (const auto &variable : declaration_node->variables) {
        llvm::Value *elem_value = expression.value().at(elem_idx);
        if (variable.second.empty()) {
            // The expression result is discarded, so we free it if it is freeable
            if (variable.first->is_freeable()) {
                if (variable.first->is_dima_managed()) {
                    llvm::Function *release_fn = Module::DIMA::dima_functions.at("release");
                    builder.CreateCall(release_fn, {Module::DIMA::get_head(variable.first), elem_value});
                } else {
                    llvm::Function *free_fn = Memory::memory_functions.at("free");
                    builder.CreateCall(free_fn, {elem_value, builder.getInt32(variable.first->get_id())});
                }
            }
            elem_idx++;
            continue;
        }
        // Store the expression result in an variable
        const std::string variable_name = "s" + std::to_string(ctx.scope->scope_id) + "::" + variable.second;
        llvm::Value *const variable_alloca = Allocation::get(builder, ctx, variable_name);
        IR::aligned_store(builder, elem_value, variable_alloca);
        elem_idx++;
    }
    return true;
}

bool Generator::Statement::generate_declaration( //
    llvm::IRBuilder<> &builder,                  //
    GenerationContext &ctx,                      //
    const DeclarationNode *declaration_node      //
) {
    // If the declaration is persistent, then we need to check if the call is a callable context. If the call is a callable context then we
    // need to branch to check whether we actually execute the initializer, if the persistent local is already initialized then the
    // declaration is skipped entirely
    llvm::BasicBlock *is_callable_block = nullptr;
    llvm::BasicBlock *declaration_block = nullptr;
    llvm::BasicBlock *decl_finished_block = nullptr;
    llvm::BasicBlock *merge_block = nullptr;
    llvm::Value *const is_callable = Allocation::get(builder, ctx, "flint.stack.is_callable");
    if (declaration_node->is_persistent) {
        llvm::BasicBlock *current_block = builder.GetInsertBlock();
        is_callable_block = llvm::BasicBlock::Create(context, "pers_decl_is_callable_" + declaration_node->name, ctx.parent);
        declaration_block = llvm::BasicBlock::Create(context, "pers_decl_declaration_" + declaration_node->name, ctx.parent);
        decl_finished_block = llvm::BasicBlock::Create(context, "pers_decl_decl_finished_" + declaration_node->name, ctx.parent);
        merge_block = llvm::BasicBlock::Create(context, "pers_decl_merge_" + declaration_node->name, ctx.parent);

        // Check if we are a callable at all, branch accordingly
        builder.SetInsertPoint(current_block);
        builder.CreateCondBr(is_callable, is_callable_block, declaration_block);

        // Check if the persistent variable has already been initialized
        builder.SetInsertPoint(is_callable_block);
        llvm::Value *const persistence_flags = Allocation::get(builder, ctx, "flint.stack.persistence_flags");
        llvm::Value *const persistence_id = builder.getInt64(declaration_node->persistence_id);
        llvm::Value *is_init_ptr = builder.CreateGEP(builder.getInt8Ty(), persistence_flags, persistence_id, "is_init_ptr");
        llvm::Value *const is_initialized = IR::aligned_load(builder, builder.getInt8Ty(), is_init_ptr, "is_initialized");
        llvm::Value *const is_init_bool = builder.CreateICmpEQ(is_initialized, builder.getInt8(1), "is_init_bool");
        builder.CreateCondBr(is_init_bool, merge_block, declaration_block);

        // The decl finished block essentially just stores a '1' in the is_init_ptr field
        builder.SetInsertPoint(decl_finished_block);
        llvm::Value *const persistence_flags_finished = Allocation::get(builder, ctx, "flint.stack.persistence_flags");
        llvm::Value *is_init_ptr_finished = builder.CreateGEP(                             //
            builder.getInt8Ty(), persistence_flags_finished, persistence_id, "is_init_ptr" //
        );
        IR::aligned_store(builder, builder.getInt8(1), is_init_ptr_finished);
        builder.CreateBr(merge_block);

        builder.SetInsertPoint(declaration_block);
    }
    const unsigned int scope_id = ctx.scope->variables.at(declaration_node->name).scope_id;
    const std::string var_name = "s" + std::to_string(scope_id) + "::" + declaration_node->name;
    llvm::Value *const alloca = Allocation::get(builder, ctx, var_name);

    const auto init_variation = declaration_node->initializer->get_variation();
    const bool is_const_array_init =                                                    //
        declaration_node->type->get_variation() == Type::Variation::ARRAY               //
        && declaration_node->type->as<ArrayType>()->sizes.has_value()                   //
        && (init_variation == ExpressionNode::Variation::ARRAY_INITIALIZER              //
               || init_variation == ExpressionNode::Variation::INLINE_ARRAY_INITIALIZER //
               || init_variation == ExpressionNode::Variation::COMPTIME);
    if (is_const_array_init) {
        ctx.dest = alloca;
    }
    const bool is_reference = declaration_node->type->get_variation() == Type::Variation::ERROR_SET //
        || declaration_node->type->get_variation() == Type::Variation::VARIANT;
    Expression::garbage_type garbage;
    auto expr_val = Expression::generate_expression(                                //
        builder, ctx, garbage, 0, declaration_node->initializer.get(), is_reference //
    );
    if (!expr_val.has_value()) {
        return false;
    }
    ctx.dest = nullptr;
    if (is_const_array_init) {
        if (garbage.count(0) > 0) {
            garbage.at(0).clear();
        }
        if (!clear_garbage(builder, garbage)) {
            THROW_BASIC_ERR(ERR_GENERATING);
            return false;
        }
        if (declaration_node->is_persistent) {
            builder.CreateCondBr(is_callable, decl_finished_block, merge_block);
            decl_finished_block->moveAfter(builder.GetInsertBlock());
            merge_block->moveAfter(decl_finished_block);
            builder.SetInsertPoint(merge_block);
        }
        return true;
    }
    // Delete all level-0 garbage, as thats the "garbage" thats saved on the variables
    if (garbage.count(0) > 0) {
        garbage.at(0).clear();
    }
    if (!clear_garbage(builder, garbage)) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    switch (declaration_node->type->get_variation()) {
        default:
            break;
        case Type::Variation::TUPLE: {
            ASSERT(expr_val.value().size() == 1);
            IR::aligned_store(builder, expr_val.value().front(), alloca);
            if (declaration_node->is_persistent) {
                builder.CreateCondBr(is_callable, decl_finished_block, merge_block);
                decl_finished_block->moveAfter(builder.GetInsertBlock());
                merge_block->moveAfter(decl_finished_block);
                builder.SetInsertPoint(merge_block);
            }
            return true;
        }
        case Type::Variation::OPTIONAL: {
            if (declaration_node->initializer->get_variation() == ExpressionNode::Variation::TYPE_CAST) {
                const auto *typecast_node = declaration_node->initializer->as<TypeCastNode>();
                if (typecast_node->expr->type->to_string() == "void?") {
                    break;
                }
            }
            // We do not execute this branch if the rhs is a 'none' literal, as this would cause problems (zero-initializer of T? being
            // stored on the 'value' property of the optional struct, leading to the byte next to the struct being overwritten, e.g. UB)
            // Furthermore, if the RHS already is the correct optional type we also do not execute this branch as this would also lead
            // to a double-store of the optional value. Luckily, we can detect whether the RHS is already a complete optional by just
            // checking whether the LLVM type of the expression's type matches our expected optional type
            llvm::StructType *var_type = IR::add_and_or_get_type(ctx.parent->getParent(), declaration_node->type, false);
            const bool types_match = expr_val.value().front()->getType() == var_type;
            if (types_match) {
                break;
            }
            // Get the pointer to the i1 element of the optional variable and set it to 1
            llvm::Value *var_has_value_ptr = builder.CreateStructGEP(var_type, alloca, 0, declaration_node->name + "_has_value_ptr");
            llvm::StoreInst *store = IR::aligned_store(builder, builder.getInt8(1), var_has_value_ptr);
            store->setMetadata("comment",
                llvm::MDNode::get(context,
                    llvm::MDString::get(context, "Set 'has_value' property of optional '" + declaration_node->name + "' to 1")));
            llvm::Value *var_value_ptr = builder.CreateStructGEP(var_type, alloca, 1, declaration_node->name + "_value_ptr");
            store = IR::aligned_store(builder, expr_val.value().front(), var_value_ptr);
            store->setMetadata("comment",
                llvm::MDNode::get(context, llvm::MDString::get(context, "Store result of expr in var '" + declaration_node->name + "'")));
            if (declaration_node->is_persistent) {
                builder.CreateCondBr(is_callable, decl_finished_block, merge_block);
                decl_finished_block->moveAfter(builder.GetInsertBlock());
                merge_block->moveAfter(decl_finished_block);
                builder.SetInsertPoint(merge_block);
            }
            return true;
        }
        case Type::Variation::VARIANT: {
            const auto *var_type = declaration_node->type->as<VariantType>();
            // We first check of which type the rhs really is. If it's a typecast, then we know it's one of the "inner" variations of
            // the variant, if it's a variant directly then we can store the variant in the variable as is. This means we dont need to
            // do anything if the typecast is a nullptr
            if (declaration_node->initializer->get_variation() != ExpressionNode::Variation::TYPE_CAST) {
                break;
            }
            const auto *typecast_node = declaration_node->initializer->as<TypeCastNode>();
            // First, we need to get the ID of the type within the variant
            std::optional<unsigned int> index = var_type->get_idx_of_type(typecast_node->expr->type);
            if (!index.has_value()) {
                // Rhs has wrong type
                THROW_BASIC_ERR(ERR_GENERATING);
                return false;
            }
            llvm::StructType *variant_type = IR::add_and_or_get_type(ctx.parent->getParent(), declaration_node->type, false);
            llvm::Value *flag_ptr = builder.CreateStructGEP(variant_type, alloca, 0, declaration_node->name + "_flag_ptr");
            llvm::StoreInst *store = IR::aligned_store(builder, builder.getInt8(index.value()), flag_ptr);
            store->setMetadata("comment",
                llvm::MDNode::get(context,
                    llvm::MDString::get(context,
                        "Set 'flag' property of variant '" + declaration_node->name + "' to '" + std::to_string(index.value()) +
                            "' for type '" + typecast_node->expr->type->to_string() + "'")));
            llvm::Value *value_ptr = builder.CreateStructGEP(variant_type, alloca, 1, declaration_node->name + "_value_ptr");
            const std::shared_ptr<Type> &payload_type = typecast_node->expr->type;
            llvm::Value *payload_val = expr_val.value().front();
            if (payload_type->is_freeable() && !typecast_node->expr->is_producer()) {
                llvm::Value *clone_src = payload_val;
                if (!clone_src->getType()->isPointerTy()) {
                    IR::aligned_store(builder, clone_src, scratchspace);
                    clone_src = scratchspace;
                }
                llvm::Function *clone_fn = Memory::memory_functions.at("clone");
                builder.CreateCall(clone_fn, {clone_src, value_ptr, builder.getInt32(payload_type->get_id())});
            } else {
                store = IR::aligned_store(builder, payload_val, value_ptr);
                store->setMetadata("comment",
                    llvm::MDNode::get(context,
                        llvm::MDString::get(context, "Store actual variant value in var '" + declaration_node->name + "'")));
            }
            if (declaration_node->is_persistent) {
                builder.CreateCondBr(is_callable, decl_finished_block, merge_block);
                decl_finished_block->moveAfter(builder.GetInsertBlock());
                merge_block->moveAfter(decl_finished_block);
                builder.SetInsertPoint(merge_block);
            }
            return true;
        }
    }
    llvm::Value *expression = expr_val.value().front();

    if (declaration_node->type->to_string() == "str") {
        expression = Module::String::generate_string_declaration(builder, expression, declaration_node->initializer.get());
    }
    if (declaration_node->type->is_freeable()) {
        const std::shared_ptr<Type> initializer_type = declaration_node->initializer->type;
        const bool is_optional = initializer_type->get_variation() == Type::Variation::OPTIONAL;
        if (!declaration_node->initializer->is_producer()) {
            // If it's a producer then it does not need to be cloned and can be stored directly, however if it's not a producer then we need
            // to clone it
            const std::shared_ptr<Type> lhs_type = declaration_node->type;
            llvm::Value *type_id = builder.getInt32(lhs_type->get_id());
            llvm::Function *clone_fn = Memory::memory_functions.at("clone");
            builder.CreateCall(clone_fn, {expression, alloca, type_id});
            if (declaration_node->is_persistent) {
                builder.CreateCondBr(is_callable, decl_finished_block, merge_block);
                decl_finished_block->moveAfter(builder.GetInsertBlock());
                merge_block->moveAfter(decl_finished_block);
                builder.SetInsertPoint(merge_block);
            }
            return true;
        } else if (is_optional && initializer_type->as<OptionalType>()->base_type->is_dima_managed()) {
            llvm::BasicBlock *current_block = builder.GetInsertBlock();
            llvm::BasicBlock *retain_block = llvm::BasicBlock::Create(context, "opt_retain_rhs", ctx.parent);
            llvm::BasicBlock *opt_merge_block = llvm::BasicBlock::Create(context, "opt_retain_merge", ctx.parent);

            builder.SetInsertPoint(current_block);
            llvm::Value *const has_value_i8 = builder.CreateExtractValue(expression, 0, "rhs_has_value_i8");
            llvm::Value *const has_value = builder.CreateICmpNE(has_value_i8, builder.getInt8(0), "rhs_has_value");
            builder.CreateCondBr(has_value, retain_block, opt_merge_block);

            builder.SetInsertPoint(retain_block);
            llvm::Value *value = builder.CreateExtractValue(expression, 1, "rhs_value");
            llvm::Function *retain_fn = Module::DIMA::dima_functions.at("retain");
            builder.CreateCall(retain_fn, {value});
            builder.CreateBr(opt_merge_block);

            builder.SetInsertPoint(opt_merge_block);
        }
    }
    // If it's an initializer, not complex or an opt literal we can directly store it in the variable
    if (declaration_node->type->get_variation() == Type::Variation::VARIANT && expression->getType()->isPointerTy()) {
        llvm::StructType *const variant_ty = IR::add_and_or_get_type(ctx.parent->getParent(), declaration_node->type, false);
        expression = IR::aligned_load(builder, variant_ty, expression, "loaded_variant");
    }
    llvm::StoreInst *store = IR::aligned_store(builder, expression, alloca);
    store->setMetadata("comment",
        llvm::MDNode::get(context, llvm::MDString::get(context, "Store the actual val of '" + declaration_node->name + "'")));
    if (declaration_node->is_persistent) {
        builder.CreateCondBr(is_callable, decl_finished_block, merge_block);
        decl_finished_block->moveAfter(builder.GetInsertBlock());
        merge_block->moveAfter(decl_finished_block);
        builder.SetInsertPoint(merge_block);
    }
    return true;
}

bool Generator::Statement::generate_assign_to_lvalue( //
    llvm::IRBuilder<> &builder,                       //
    GenerationContext &ctx,                           //
    llvm::Value *const lhs,                           //
    llvm::Value **const rhs,                          //
    std::shared_ptr<Type> lhs_type,                   //
    ExpressionNode *rhs_expr,                         //
    const std::optional<size_t> &idx                  //
) {
    bool is_producer = rhs_expr->is_producer();
    std::shared_ptr<Type> rhs_type = rhs_expr->type;
    if (idx.has_value()) {
        ASSERT(rhs_type->get_variation() == Type::Variation::GROUP);
        rhs_type = rhs_type->as<GroupType>()->types.at(idx.value());
        if (rhs_expr->get_variation() == ExpressionNode::Variation::GROUP_EXPRESSION) {
            is_producer = rhs_expr->as<GroupExpressionNode>()->expressions.at(idx.value())->is_producer();
        }
    }
    if (lhs_type->is_freeable() && lhs_type->get_variation() != Type::Variation::OPAQUE) {
        // We first need to free whatever was in the variable we assign the new value at before we can assign the new value to it
        if (lhs_type->get_variation() == Type::Variation::ALIAS) {
            const auto *alias_type = lhs_type->as<AliasType>();
            lhs_type = alias_type->type;
        }
        const Type::Variation expression_type_variation = rhs_type->get_variation();
        const bool is_optional = expression_type_variation == Type::Variation::OPTIONAL;
        llvm::Value *type_id = builder.getInt32(lhs_type->get_id());
        if (is_optional && rhs_type->as<OptionalType>()->base_type->is_dima_managed()) {
            llvm::BasicBlock *current_block = builder.GetInsertBlock();
            llvm::BasicBlock *retain_block = llvm::BasicBlock::Create(context, "opt_retain_rhs", ctx.parent);
            llvm::BasicBlock *merge_block = llvm::BasicBlock::Create(context, "opt_retain_merge", ctx.parent);

            builder.SetInsertPoint(current_block);
            llvm::Value *const has_value_i8 = builder.CreateExtractValue(*rhs, 0, "rhs_has_value_i8");
            llvm::Value *const has_value = builder.CreateICmpNE(has_value_i8, builder.getInt8(0), "rhs_has_value");
            builder.CreateCondBr(has_value, retain_block, merge_block);

            builder.SetInsertPoint(retain_block);
            llvm::Value *value = builder.CreateExtractValue(*rhs, 1, "rhs_value");
            llvm::Function *retain_fn = Module::DIMA::dima_functions.at("retain");
            builder.CreateCall(retain_fn, {value});
            builder.CreateBr(merge_block);

            builder.SetInsertPoint(merge_block);
        }
        // Free the lhs before assigning
        llvm::Value *lhs_value = lhs;
        const IR::TypeStorageInfo &var_type_info = IR::get_type(ctx.parent->getParent(), lhs_type);
        const bool var_is_array = lhs_type->get_variation() == Type::Variation::ARRAY && !lhs_type->as<ArrayType>()->sizes.has_value();
        const bool var_is_str = lhs_type->to_string() == "str";
        if (var_type_info.is_complex || var_is_array || var_is_str) {
            llvm::Type *type_to_load = var_type_info.is_complex ? PTR_TY : var_type_info.type;
            lhs_value = IR::aligned_load(builder, type_to_load, lhs_value, "variable_value");
        }
        if (lhs_type->is_dima_managed()) {
            // We need to call `dima.release` on the lhs expression before assigning anything to it. The lhs is a pointer to the memory,
            // however, which means we first need to load the data pointer from it
            // llvm::Value *data_ptr = IR::aligned_load(builder, PTR_TY, lhs_value, "data_ptr");
            auto data_head = Module::DIMA::get_head(lhs_type);
            llvm::Function *release_fn = Module::DIMA::dima_functions.at("release");
            builder.CreateCall(release_fn, {data_head, lhs_value});
        } else {
            // We need to call the `flint.free` function on the lhs before assigning anything to it
            llvm::Function *free_fn = Memory::memory_functions.at("free");
            builder.CreateCall(free_fn, {lhs_value, type_id});
        }
        if (!is_producer) {
            // It's not a producer and thus needs to be cloned when assigning the value
            // `flint.clone` takes a pointer to the source, but non-complex freeable types (like tuples) are materialized as raw SSA values,
            // so we need to store them in the scratchspace first
            llvm::Value *clone_src = *rhs;
            if (!clone_src->getType()->isPointerTy()) {
                IR::aligned_store(builder, clone_src, scratchspace);
                clone_src = scratchspace;
            }
            llvm::Function *const clone_fn = Memory::memory_functions.at("clone");
            builder.CreateCall(clone_fn, {clone_src, lhs, type_id});
            return true;
        }
    }
    // If it's an initializer, not complex or an opt literal we can directly store it in the lhs of the assignment
    if (lhs_type->get_variation() == Type::Variation::VARIANT && (*rhs)->getType()->isPointerTy()) {
        llvm::StructType *const variant_ty = IR::add_and_or_get_type(ctx.parent->getParent(), lhs_type, false);
        *rhs = IR::aligned_load(builder, variant_ty, *rhs, "loaded_variant");
    }
    llvm::StoreInst *store = IR::aligned_store(builder, *rhs, lhs);
    store->setMetadata("comment", llvm::MDNode::get(context, llvm::MDString::get(context, "Store result of expr in lvalue")));
    return true;
}

bool Generator::Statement::generate_assignment(llvm::IRBuilder<> &builder, GenerationContext &ctx, const AssignmentNode *assignment_node) {
    Expression::garbage_type garbage;
    const bool is_discarded = assignment_node->name == "_";
    // There is some special-casing for assignments of fixed arrays here. Because const arrays are stored on the TS inline, we need to set
    // the `ctx.dest`, then generate the expression which already stores the RHS directly into the fixed array.
    const bool is_fixed_array_assign = assignment_node->type->get_variation() == Type::Variation::ARRAY //
        && assignment_node->type->as<ArrayType>()->sizes.has_value();
    const bool is_reference = !is_fixed_array_assign //
        && (is_discarded || assignment_node->type->get_variation() == Type::Variation::ERROR_SET);
    if (is_fixed_array_assign) {
        if (ctx.scope->variables.find(assignment_node->name) == ctx.scope->variables.end()) {
            THROW_BASIC_ERR(ERR_GENERATING);
            return false;
        }
        const unsigned int variable_decl_scope = ctx.scope->variables.at(assignment_node->name).scope_id;
        llvm::Value *const lhs = Allocation::get(builder, ctx, "s" + std::to_string(variable_decl_scope) + "::" + assignment_node->name);
        ctx.dest = lhs;
    }
    auto expr = Expression::generate_expression(builder, ctx, garbage, 0, assignment_node->expression.get(), is_reference);
    if (is_fixed_array_assign) {
        ctx.dest = nullptr;
    }
    if (!expr.has_value()) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    // If the rhs is of type `str`, delete the last "garbage", as thats the _actual_ value
    if (assignment_node->expression->type->to_string() == "str" && garbage.count(0) > 0) {
        garbage.at(0).clear();
    }
    if (!clear_garbage(builder, garbage)) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    // Fixed arrays need to stop here as the code below would try to assign a pointer to the RHS to the LHS which overwrites the first 8
    // bytes of the fixed array, which is incorrect.
    if (is_fixed_array_assign) {
        return true;
    }

    // Handle discard assignment `_ = expr`
    if (is_discarded) {
        // Check if the RHS expression is a freeable producer, if it is then we need to free it
        if (assignment_node->expression->is_producer() && assignment_node->expression->type->is_freeable()) {
            if (expr.value().size() > 1) {
                // Write group assignments when discarding group expressions, not a single `_ =`
                THROW_BASIC_ERR(ERR_GENERATING);
                return false;
            }
            const auto &expr_type = assignment_node->expression->type;
            if (expr_type->is_dima_managed()) {
                llvm::Function *release_fn = Module::DIMA::dima_functions.at("release");
                builder.CreateCall(release_fn, {Module::DIMA::get_head(expr_type), expr.value().front()});
            } else {
                llvm::Function *free_fn = Memory::memory_functions.at("free");
                builder.CreateCall(free_fn, {expr.value().front(), builder.getInt32(expr_type->get_id())});
            }
        }
        return true;
    }

    // Check if the variable is declared
    if (ctx.scope->variables.find(assignment_node->name) == ctx.scope->variables.end()) {
        // Error: Undeclared Variable
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    // Get the allocation of the lhs
    const std::shared_ptr<Type> &variable_type = ctx.scope->variables.at(assignment_node->name).type;
    const unsigned int variable_decl_scope = ctx.scope->variables.at(assignment_node->name).scope_id;
    llvm::Value *const lhs = Allocation::get(builder, ctx, "s" + std::to_string(variable_decl_scope) + "::" + assignment_node->name);

    // If its a group type we have to handle it differently than when its a single value
    if (assignment_node->expression->type->get_variation() == Type::Variation::GROUP) {
        const auto *group_type = assignment_node->expression->type->as<GroupType>();
        if (assignment_node->type->get_variation() != Type::Variation::TUPLE) {
            THROW_BASIC_ERR(ERR_GENERATING);
            return false;
        }
        const auto *tuple_type = assignment_node->type->as<TupleType>();
        if (group_type->types != tuple_type->types) {
            THROW_BASIC_ERR(ERR_GENERATING);
            return false;
        }
        llvm::StructType *tuple_struct_type = IR::add_and_or_get_type(ctx.parent->getParent(), assignment_node->type, false);
        for (size_t i = 0; i < tuple_type->types.size(); i++) {
            llvm::Value *element_ptr = builder.CreateStructGEP(tuple_struct_type, lhs, i, "tuple_elem_" + std::to_string(i));
            IR::aligned_store(builder, expr.value()[i], element_ptr);
        }
        return true;
    } else if (variable_type->get_variation() == Type::Variation::OPTIONAL) {
        const auto *optional_type = variable_type->as<OptionalType>();
        llvm::StructType *var_type = IR::add_and_or_get_type(ctx.parent->getParent(), variable_type, false);
        if (!optional_type->is_freeable()) {
            // We do not execute this branch if the rhs is a 'none' literal, as this would cause problems (zero-initializer of T? being
            // stored on the 'value' property of the optional struct, leading to the byte next to the struct being overwritten, e.g. UB)
            // Furthermore, if the RHS already is the correct optional type we also do not execute this branch as this would also lead to a
            // double-store of the optional value. Luckily, we can detect whether the RHS is already a complete optional by just checking
            // whether the LLVM type of the expression's type matches our expected optional type
            const bool types_match = expr.value().front()->getType() == var_type;
            const TypeCastNode *rhs_cast = dynamic_cast<const TypeCastNode *>(assignment_node->expression.get());
            if (!types_match && (rhs_cast == nullptr || rhs_cast->expr->type->to_string() != "void?")) {
                // Get the pointer to the i1 element of the optional variable and set it to 1
                llvm::Value *var_has_value_ptr = builder.CreateStructGEP(var_type, lhs, 0, assignment_node->name + "_has_value_ptr");
                llvm::StoreInst *store = IR::aligned_store(builder, builder.getInt8(1), var_has_value_ptr);
                store->setMetadata("comment",
                    llvm::MDNode::get(context,
                        llvm::MDString::get(context, "Set 'has_value' property of optional '" + assignment_node->name + "' to 1")));

                // The base type definitely is not complex, so we can just store the base value directly
                llvm::Value *var_value_ptr = builder.CreateStructGEP(var_type, lhs, 1, assignment_node->name + "value_ptr");
                store = IR::aligned_store(builder, expr.value().front(), var_value_ptr);
                store->setMetadata("comment",
                    llvm::MDNode::get(context,
                        llvm::MDString::get(context, "Store result of expr in var '" + assignment_node->name + "'")));
                return true;
            }
        } else {
            // Check if RHS is already a "true" optional (no type-cast or literal) and if so, store it directly
            // If the RHS, however, is a "cast" to an optional then we need to insert the "real" value in a new optional struct
            // llvm::Value *opt_type_size = builder.getInt64(Allocation::get_type_size(ctx.parent->getParent(), var_type));
            ASSERT(assignment_node->expression->type->get_variation() == Type::Variation::OPTIONAL);
            const bool is_type_cast = assignment_node->expression->get_variation() == ExpressionNode::Variation::TYPE_CAST;
            const bool is_opt_literal = is_type_cast && //
                assignment_node->expression->as<TypeCastNode>()->expr->get_variation() == ExpressionNode::Variation::LITERAL;
            const bool types_match = expr.value().front()->getType() == var_type;
            if (is_type_cast && !is_opt_literal && !types_match) {
                llvm::Value *opt_aggregate = IR::get_default_value_of_type(builder, ctx.parent->getParent(), variable_type);
                opt_aggregate = builder.CreateInsertValue(opt_aggregate, builder.getInt8(1), 0, "opt_agg_has_value");
                opt_aggregate = builder.CreateInsertValue(opt_aggregate, expr.value().front(), 1, "opt_agg_value");
                expr.value().front() = opt_aggregate;
            }
        }
    } else if (assignment_node->type->get_variation() == Type::Variation::VARIANT) {
        const auto *var_type = assignment_node->type->as<VariantType>();
        // We first check of which type the rhs really is. If it's a typecast, then we know it's one of the "inner" variations of the
        // variant, if it's a variant directly then we can store the variant in the variable as is. This means we dont need to do
        // anything if the typecast is a nullptr
        if (assignment_node->expression->get_variation() == ExpressionNode::Variation::TYPE_CAST) {
            const auto *typecast_node = assignment_node->expression->as<TypeCastNode>();
            // First, we need to get the ID of the type within the variant
            std::optional<unsigned int> index = var_type->get_idx_of_type(typecast_node->expr->type);
            if (!index.has_value()) {
                // Rhs has wrong type
                THROW_BASIC_ERR(ERR_GENERATING);
                return false;
            }
            llvm::StructType *variant_type = IR::add_and_or_get_type(ctx.parent->getParent(), assignment_node->type, false);
            llvm::Value *flag_ptr = builder.CreateStructGEP(variant_type, lhs, 0, assignment_node->name + "_flag_ptr");
            llvm::StoreInst *store = IR::aligned_store(builder, builder.getInt8(index.value()), flag_ptr);
            store->setMetadata("comment",
                llvm::MDNode::get(context,
                    llvm::MDString::get(context,
                        "Set 'flag' property of variant '" + assignment_node->name + "' to '" + std::to_string(index.value()) +
                            "' for type '" + typecast_node->expr->type->to_string() + "'")));
            llvm::Value *const value_ptr = builder.CreateStructGEP(variant_type, lhs, 1, assignment_node->name + "_value_ptr");
            const std::shared_ptr<Type> &payload_type = typecast_node->expr->type;
            if (payload_type->is_freeable() && !typecast_node->expr->is_producer()) {
                llvm::Value *clone_src = expr.value().front();
                if (!clone_src->getType()->isPointerTy()) {
                    IR::aligned_store(builder, clone_src, scratchspace);
                    clone_src = scratchspace;
                }
                llvm::Function *const clone_fn = Memory::memory_functions.at("clone");
                builder.CreateCall(clone_fn, {clone_src, value_ptr, builder.getInt32(payload_type->get_id())});
            } else {
                store = IR::aligned_store(builder, expr.value().front(), value_ptr);
                store->setMetadata("comment",
                    llvm::MDNode::get(context,
                        llvm::MDString::get(context, "Store actual variant value in var '" + assignment_node->name + "'")));
            }
            return true;
        }
    }
    // Its definitely a single value
    llvm::Value *expression = expr.value().front();
    if (assignment_node->type->to_string() == "str") {
        // Only generate the string assignment if its not a shorthand
        if (!assignment_node->is_shorthand) {
            Module::String::generate_string_assignment(builder, lhs, assignment_node->expression.get(), expression);
        }
        return true;
    }
    return generate_assign_to_lvalue(builder, ctx, lhs, &expression, assignment_node->type, assignment_node->expression.get());
}

bool Generator::Statement::generate_group_assignment( //
    llvm::IRBuilder<> &builder,                       //
    GenerationContext &ctx,                           //
    const GroupAssignmentNode *group_assignment       //
) {
    Expression::garbage_type garbage;
    ExpressionNode *const rhs_expr = group_assignment->expression.get();
    auto expression = Expression::generate_expression(builder, ctx, garbage, 0, rhs_expr);
    if (!expression.has_value()) {
        return false;
    }

    // Delete all level-0 garbage, as thats the "garbage" thats saved on the variables
    if (garbage.count(0) > 0) {
        garbage.at(0).clear();
    }
    if (!clear_garbage(builder, garbage)) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }

    // Increment all ARCs of DIMA-managed values to prevent potential use-after-free bugs
    for (size_t i = 0; i < group_assignment->assignees.size(); i++) {
        const auto &assignee = group_assignment->assignees.at(i);
        if (assignee->type->is_dima_managed()) {
            llvm::Function *retain_fn = Module::DIMA::dima_functions.at("retain");
            builder.CreateCall(retain_fn, {expression.value().at(i)});
        }
    }

    for (size_t i = 0; i < group_assignment->assignees.size(); i++) {
        const auto &assignee = group_assignment->assignees.at(i);
        auto assign_expr = Expression::generate_expression(builder, ctx, garbage, 0, assignee.get(), true);
        if (!assign_expr.has_value()) {
            return false;
        }
        llvm::Value *elem_value = expression.value().at(i);
        if (!generate_assign_to_lvalue(builder, ctx, assign_expr.value().front(), &elem_value, assignee->type, rhs_expr, i)) {
            return false;
        }
    }

    // Decrement all previously incremented ARCs of DIMA-managed values again to keep the ARCs valid
    for (size_t i = 0; i < group_assignment->assignees.size(); i++) {
        const auto &assignee = group_assignment->assignees.at(i);
        if (assignee->type->is_dima_managed()) {
            llvm::Function *release_fn = Module::DIMA::dima_functions.at("release");
            llvm::Value *head = Module::DIMA::get_head(assignee->type);
            builder.CreateCall(release_fn, {head, expression.value().at(i)});
        }
    }
    return true;
}

bool Generator::Statement::generate_data_field_assignment( //
    llvm::IRBuilder<> &builder,                            //
    GenerationContext &ctx,                                //
    const DataFieldAssignmentNode *data_field_assignment   //
) {
    // TODO: This function shares a lot of code with the `generate_assignment` function, they should probably be merged in some way

    // Just save the result of the expression in the field of the data
    Expression::garbage_type garbage;
    const bool is_reference = data_field_assignment->field_type->get_variation() == Type::Variation::OPTIONAL;
    group_mapping expression = Expression::generate_expression(                         //
        builder, ctx, garbage, 0, data_field_assignment->expression.get(), is_reference //
    );
    if (!expression.has_value()) {
        return false;
    }
    // Delete all level-0 garbage, as thats the "garbage" thats saved on the variables
    if (garbage.count(0) > 0) {
        garbage.at(0).clear();
    }
    if (!clear_garbage(builder, garbage)) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    llvm::Value *expr_val = expression.value().front();
    const auto &base_expr_type = data_field_assignment->base_expr->type;
    const bool is_bool8 = base_expr_type->to_string() == "bool8";
    const bool is_tuple = base_expr_type->get_variation() == Type::Variation::TUPLE;
    const bool is_vector = base_expr_type->get_variation() == Type::Variation::VECTOR;
    auto base_expr = Expression::generate_expression(                                                       //
        builder, ctx, garbage, 0, data_field_assignment->base_expr.get(), is_bool8 || is_tuple || is_vector //
    );
    if (!base_expr.has_value()) {
        return false;
    }
    if (base_expr.value().size() > 1) {
        // Base expression of field access not allowed to be a group
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    llvm::Value *const var_alloca = base_expr.value().front();

    if (is_bool8) {
        // The 'field access' is actually the bit at the given field index
        // Load the current value of the bool8 (i8)
        llvm::Value *current_value = IR::aligned_load(builder, builder.getInt8Ty(), var_alloca, "current_field_val");
        // Get the boolean value from the expression
        llvm::Value *bool_value = expression.value().front();
        // Set or clear the specific bit based on the bool value
        unsigned int bit_index = data_field_assignment->field_id;
        // Get the new value of the bool8 value
        llvm::Value *new_value = Expression::set_bool8_element_at(builder, current_value, bool_value, bit_index);
        // Store the new value back
        llvm::StoreInst *store = IR::aligned_store(builder, new_value, var_alloca);
        store->setMetadata("comment",
            llvm::MDNode::get(context,
                llvm::MDString::get(context, "Store result of expr in field '$" + std::to_string(data_field_assignment->field_id) + "'")));
        return true;
    }

    // Get the type of the field we're assigning to
    const std::shared_ptr<Type> &field_type = data_field_assignment->field_type;
    const IR::TypeStorageInfo &data_type_info = IR::get_type(ctx.parent->getParent(), data_field_assignment->base_expr->type);
    llvm::Value *field_ptr = builder.CreateStructGEP(data_type_info.type, var_alloca, data_field_assignment->field_id);

    // Check if the field is an optional type
    if (field_type->get_variation() == Type::Variation::OPTIONAL) {
        const auto *optional_type = field_type->as<OptionalType>();
        const TypeCastNode *rhs_cast = nullptr;
        if (data_field_assignment->expression->get_variation() == ExpressionNode::Variation::TYPE_CAST) {
            rhs_cast = data_field_assignment->expression->as<TypeCastNode>();
        }
        llvm::StructType *field_optional_type = IR::add_and_or_get_type(ctx.parent->getParent(), field_type, false);

        // Optional fields generate their RHS as a reference, so a data access to an optional yields a pointer to the optional. Load it to
        // get the optional value itself, otherwise the pointer would end up in the optional's value field and `types_match` would never
        // hit.
        const bool rhs_is_same_optional = data_field_assignment->expression->type->get_variation() == Type::Variation::OPTIONAL &&
            data_field_assignment->expression->type->equals(field_type);
        if (rhs_is_same_optional && expr_val->getType()->isPointerTy()) {
            expr_val = IR::aligned_load(builder, field_optional_type, expr_val, "loaded_optional_rhs");
        }

        // Handle special cases (like str cleanup)
        if (optional_type->base_type->to_string() == "str") {
            llvm::Value *field_value_ptr = builder.CreateStructGEP(field_optional_type, field_ptr, 1, "field_value_ptr");
            llvm::Value *actual_str_ptr = IR::aligned_load(builder, PTR_TY, field_value_ptr, "actual_str_ptr");
            builder.CreateCall(c_functions.at(FREE), {actual_str_ptr});
        }

        // Check if we need to handle optional conversion
        const bool types_match = expr_val->getType() == field_optional_type;
        if (!types_match && (rhs_cast == nullptr || rhs_cast->expr->type->to_string() != "void?")) {
            // Set has_value to true
            llvm::Value *field_has_value_ptr = builder.CreateStructGEP(field_optional_type, field_ptr, 0, "field_has_value_ptr");
            llvm::StoreInst *store = IR::aligned_store(builder, builder.getInt8(1), field_has_value_ptr);
            store->setMetadata("comment",
                llvm::MDNode::get(context, llvm::MDString::get(context, "Set 'has_value' property of optional field to 1")));

            // Store the value in the optional
            llvm::Value *field_value_ptr = builder.CreateStructGEP(field_optional_type, field_ptr, 1, "field_value_ptr");
            store = IR::aligned_store(builder, expr_val, field_value_ptr);

            if (data_field_assignment->field_name.has_value()) {
                store->setMetadata("comment",
                    llvm::MDNode::get(context,
                        llvm::MDString::get(context,
                            "Store result of expr in optional field '" + data_field_assignment->field_name.value() + "'")));
            } else {
                store->setMetadata("comment",
                    llvm::MDNode::get(context,
                        llvm::MDString::get(context,
                            "Store result of expr in optional field '$" + std::to_string(data_field_assignment->field_id) + "'")));
            }
            return true;
        }
    }

    // Check if we need to call "retain" or "clone" on the rhs value (e.g. if it's not a producer)
    if (data_field_assignment->field_type->is_freeable() && data_field_assignment->field_type->get_variation() != Type::Variation::OPAQUE) {
        const Type::Variation expression_type_variation = data_field_assignment->expression->type->get_variation();
        const bool is_optional = expression_type_variation == Type::Variation::OPTIONAL;
        llvm::Value *type_id = builder.getInt32(data_field_assignment->expression->type->get_id());
        if (!data_field_assignment->expression->is_producer()) {
            // It's not a producer and thus needs to be cloned on assignment
            // It's a complex type and needs to be cloned which means we need to clone the expression's result now and place it into the
            // field we assign the value to
            llvm::Function *clone_fn = Memory::memory_functions.at("clone");
            builder.CreateCall(clone_fn, {expr_val, field_ptr, type_id});
            return true;
        } else if (is_optional && data_field_assignment->expression->type->as<OptionalType>()->base_type->is_dima_managed()) {
            llvm::BasicBlock *current_block = builder.GetInsertBlock();
            llvm::BasicBlock *retain_block = llvm::BasicBlock::Create(context, "opt_retain_rhs", ctx.parent);
            llvm::BasicBlock *merge_block = llvm::BasicBlock::Create(context, "opt_retain_merge", ctx.parent);

            builder.SetInsertPoint(current_block);
            llvm::Value *const has_value_i8 = builder.CreateExtractValue(expr_val, 0, "rhs_has_value_i8");
            llvm::Value *const has_value = builder.CreateICmpNE(has_value_i8, builder.getInt8(0), "rhs_has_value");
            builder.CreateCondBr(has_value, retain_block, merge_block);

            builder.SetInsertPoint(retain_block);
            llvm::Value *value = builder.CreateExtractValue(expr_val, 1, "rhs_value");
            llvm::Function *retain_fn = Module::DIMA::dima_functions.at("retain");
            builder.CreateCall(retain_fn, {value});
            builder.CreateBr(merge_block);

            builder.SetInsertPoint(merge_block);
        }
    }

    if (data_field_assignment->field_type->get_variation() == Type::Variation::VARIANT && expr_val->getType()->isPointerTy()) {
        llvm::StructType *const variant_ty = IR::add_and_or_get_type(ctx.parent->getParent(), data_field_assignment->field_type, false);
        expr_val = IR::aligned_load(builder, variant_ty, expr_val, "loaded_variant");
    }
    llvm::StoreInst *const store = IR::aligned_store(builder, expr_val, field_ptr);
    if (data_field_assignment->field_name.has_value()) {
        store->setMetadata("comment",
            llvm::MDNode::get(context,
                llvm::MDString::get(context, "Store result of expr in field '" + data_field_assignment->field_name.value() + "'")));
    } else {
        store->setMetadata("comment",
            llvm::MDNode::get(context,
                llvm::MDString::get(context, "Store result of expr in field '$" + std::to_string(data_field_assignment->field_id) + "'")));
    }
    return true;
}

bool Generator::Statement::generate_grouped_data_field_assignment( //
    llvm::IRBuilder<> &builder,                                    //
    GenerationContext &ctx,                                        //
    const GroupedDataFieldAssignmentNode *grouped_field_assignment //
) {
    // Just save the result of the expression in the field of the data
    Expression::garbage_type garbage;
    group_mapping expression = Expression::generate_expression(builder, ctx, garbage, 0, grouped_field_assignment->expression.get());
    if (!expression.has_value()) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    // Delete all level-0 garbage, as thats the "garbage" thats saved on the variables
    if (garbage.count(0) > 0) {
        garbage.at(0).clear();
    }
    if (!clear_garbage(builder, garbage)) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    const auto &base_expr_type = grouped_field_assignment->base_expr->type;
    const bool is_bool8 = base_expr_type->to_string() == "bool8";
    const bool is_tuple = base_expr_type->get_variation() == Type::Variation::TUPLE;
    const bool is_vector = base_expr_type->get_variation() == Type::Variation::VECTOR;
    auto base_expr = Expression::generate_expression(                                                          //
        builder, ctx, garbage, 0, grouped_field_assignment->base_expr.get(), is_bool8 || is_tuple || is_vector //
    );
    if (!base_expr.has_value()) {
        return false;
    }
    if (base_expr.value().size() > 1) {
        // Base expression of field access not allowed to be a group
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    llvm::Value *const var_alloca = base_expr.value().front();

    if (is_bool8) {
        // Load the current value of the bool8 (i8)
        llvm::Value *current_value = IR::aligned_load(builder, builder.getInt8Ty(), var_alloca, "grouped_field_access_val");
        llvm::Value *new_value = current_value;

        // Process each field in the grouped assignment
        for (size_t i = 0; i < grouped_field_assignment->field_ids.size(); i++) {
            unsigned int bit_index = grouped_field_assignment->field_ids.at(i);
            llvm::Value *bool_value = expression.value().at(i);
            new_value = Expression::set_bool8_element_at(builder, new_value, bool_value, bit_index);
        }

        // Store the final value back
        llvm::StoreInst *store = IR::aligned_store(builder, new_value, var_alloca);

        // Add metadata comment
        std::string fields_str;
        for (size_t i = 0; i < grouped_field_assignment->field_ids.size(); i++) {
            if (i > 0)
                fields_str += ", ";
            fields_str += "$" + std::to_string(grouped_field_assignment->field_ids.at(i));
        }
        store->setMetadata("comment",
            llvm::MDNode::get(context, llvm::MDString::get(context, "Store result of expr in fields '(" + fields_str + ")'")));
        return true;
    }

    const IR::TypeStorageInfo &data_type = IR::get_type(ctx.parent->getParent(), grouped_field_assignment->base_expr->type);
    for (size_t i = 0; i < expression.value().size(); i++) {
        llvm::Value *field_ptr = builder.CreateStructGEP(data_type.type, var_alloca, grouped_field_assignment->field_ids.at(i));
        llvm::StoreInst *store = IR::aligned_store(builder, expression.value().at(i), field_ptr);
        store->setMetadata("comment",
            llvm::MDNode::get(context,
                llvm::MDString::get(context, "Store result of expr in field '" + grouped_field_assignment->field_names.at(i) + "'")));
    }
    return true;
}

bool Generator::Statement::generate_array_assignment( //
    llvm::IRBuilder<> &builder,                       //
    GenerationContext &ctx,                           //
    const ArrayAssignmentNode *array_assignment       //
) {
    // Generate the main expression
    Expression::garbage_type garbage;
    group_mapping expression_result = Expression::generate_expression(builder, ctx, garbage, 0, array_assignment->expression.get());
    if (!expression_result.has_value()) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    if (expression_result.value().size() > 1) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    llvm::Value *expression = expression_result.value().front();

    // Generate all the indexing expressions
    std::vector<llvm::Value *> idx_expressions;
    for (auto &idx_expression : array_assignment->indexing_expressions) {
        group_mapping idx_expr = Expression::generate_expression(builder, ctx, garbage, 0, idx_expression.get());
        if (!idx_expr.has_value()) {
            THROW_BASIC_ERR(ERR_GENERATING);
            return false;
        }
        if (idx_expr.value().size() > 1) {
            THROW_BASIC_ERR(ERR_GENERATING);
            return false;
        }
        idx_expressions.emplace_back(idx_expr.value().front());
    }
    // Get the array value
    const bool is_const_array =                                                      //
        array_assignment->base_expr->type->get_variation() == Type::Variation::ARRAY //
        && array_assignment->base_expr->type->as<ArrayType>()->sizes.has_value();
    Generator::group_mapping base_expr = Expression::generate_expression(           //
        builder, ctx, garbage, 0, array_assignment->base_expr.get(), is_const_array //
    );
    if (!base_expr.has_value()) {
        return false;
    }
    if (base_expr.value().size() > 1) {
        // Group expression not allowed as base of array assignment
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    llvm::Value *array_ptr = base_expr.value().front();
    if (array_assignment->base_expr->type->to_string() == "str" && array_assignment->expression->type->to_string() == "u8") {
        // We assign a single u8 value in a string
        ASSERT(idx_expressions.size() == 1);
        llvm::Function *const assign_str_at_fn = Module::String::string_manip_functions.at("assign_str_at");
        builder.CreateCall(assign_str_at_fn, {array_ptr, idx_expressions.front(), expression});
        return true;
    }

    // Store all the results of the index expressions in the indices array
    llvm::Value *const indices = Allocation::get(                                                  //
        builder, ctx, "arr::idx::" + std::to_string(array_assignment->indexing_expressions.size()) //
    );
    for (size_t i = 0; i < idx_expressions.size(); i++) {
        llvm::Value *idx_ptr = builder.CreateGEP(builder.getInt64Ty(), indices, builder.getInt64(i), "idx_ptr_" + std::to_string(i));
        IR::aligned_store(builder, idx_expressions[i], idx_ptr);
    }
    ASSERT(array_assignment->base_expr->type->get_variation() == Type::Variation::ARRAY);
    const ArrayType *array_type = array_assignment->base_expr->type->as<ArrayType>();
    const std::shared_ptr<Type> &base_type = array_type->type;
    const IR::TypeStorageInfo &elem_type_info = IR::get_type(ctx.parent->getParent(), array_type->type);
    llvm::Type *const element_type = elem_type_info.is_complex ? PTR_TY : elem_type_info.type;
    const size_t element_size_in_bytes = Allocation::get_type_size(ctx.parent->getParent(), element_type);
    llvm::Function *const access_arr_fn = Module::Array::array_manip_functions.at("access_arr");
    llvm::Value *const arr_element_size = builder.getInt64(element_size_in_bytes);
    llvm::Value *arr_dim = nullptr;
    llvm::Value *arr_dim_lengths = nullptr;
    llvm::Value *arr_data = nullptr;
    if (is_const_array) {
        const auto &sizes = array_type->sizes.value();
        arr_dim = builder.getInt64(sizes.size());
        for (size_t j = 0; j < sizes.size(); j++) {
            llvm::Value *const arr_len_j_ptr = builder.CreateGEP(                                                //
                builder.getInt64Ty(), scratchspace, builder.getInt64(j), "arr_len_" + std::to_string(j) + "_ptr" //
            );
            IR::aligned_store(builder, builder.getInt64(sizes.at(j)), arr_len_j_ptr);
        }
        arr_dim_lengths = scratchspace;
        arr_data = builder.CreateBitCast(array_ptr, PTR_TY, "arr_data");
    } else {
        llvm::Type *const str_type = IR::get_type(ctx.parent->getParent(), Type::get_primitive_type("type.flint.str")).type;
        llvm::Value *const len_ptr = builder.CreateStructGEP(str_type, array_ptr, 0, "len_ptr");
        arr_dim = IR::aligned_load(builder, builder.getInt64Ty(), len_ptr, "arr_dim");
        arr_dim_lengths = builder.CreateStructGEP(str_type, array_ptr, 1, "arr_dim_lengths");
        arr_data = builder.CreateGEP(builder.getInt64Ty(), arr_dim_lengths, arr_dim, "arr_data");
    }
    llvm::Value *const arr_value_ptr = builder.CreateCall(                                               //
        access_arr_fn, {arr_element_size, arr_data, arr_dim, arr_dim_lengths, indices}, "access_arr_ptr" //
    );
    if (!base_type->is_freeable()) {
        // Direct store for non-freeable types
        IR::aligned_store(builder, expression, arr_value_ptr);
        return true;
    }
    // Free the value stored in the array before assigning the new value
    const IR::TypeStorageInfo &base_type_info = IR::get_type(ctx.parent->getParent(), base_type);
    const bool var_is_array = base_type->get_variation() == Type::Variation::ARRAY && !base_type->as<ArrayType>()->sizes.has_value();
    const bool var_is_str = base_type->to_string() == "str";
    const bool var_is_opaque = base_type->get_variation() == Type::Variation::OPAQUE;
    llvm::Value *arr_value = arr_value_ptr;
    if (base_type_info.is_complex || var_is_array || var_is_str || var_is_opaque) {
        llvm::Type *type_to_load = base_type_info.is_complex ? PTR_TY : base_type_info.type;
        arr_value = IR::aligned_load(builder, type_to_load, arr_value_ptr, "arr_value");
    }
    if (base_type->is_dima_managed()) {
        llvm::Function *release_fn = Module::DIMA::dima_functions.at("release");
        builder.CreateCall(release_fn, {Module::DIMA::get_head(base_type), arr_value});
    } else {
        llvm::Function *free_fn = Memory::memory_functions.at("free");
        builder.CreateCall(free_fn, {arr_value, builder.getInt32(base_type->get_id())});
    }
    // Call 'flint.clone' on the freeable type to clone the expression into the array element
    llvm::Value *clone_src = expression;
    if (!expression->getType()->isPointerTy()) {
        IR::aligned_store(builder, expression, scratchspace);
        clone_src = scratchspace;
    }
    llvm::Function *const clone_fn = Memory::memory_functions.at("clone");
    llvm::Value *type_id = builder.getInt32(base_type->get_id());
    builder.CreateCall(clone_fn, {clone_src, arr_value_ptr, type_id});
    return true;
}

bool Generator::Statement::generate_grouped_array_assignment( //
    llvm::IRBuilder<> &builder,                               //
    GenerationContext &ctx,                                   //
    const GroupedArrayAssignmentNode *array_assignment        //
) {
    // Generate the main expression
    Expression::garbage_type garbage;
    group_mapping expression_result = Expression::generate_expression(builder, ctx, garbage, 0, array_assignment->expression.get());
    if (!expression_result.has_value()) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    if (expression_result.value().size() != array_assignment->indexing_expressions.size()) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }

    // Generate the base expression for the grouped array assignment
    std::optional<ArrayType *> array_type;
    if (array_assignment->base_expr->type->to_string() != "str") {
        array_type = array_assignment->base_expr->type->as<ArrayType>();
    }
    const bool is_const_array = array_type.has_value() && array_type.value()->sizes.has_value();
    Generator::group_mapping base_expr = Expression::generate_expression(           //
        builder, ctx, garbage, 0, array_assignment->base_expr.get(), is_const_array //
    );
    if (!base_expr.has_value()) {
        return false;
    }
    if (base_expr.value().size() > 1) {
        // Group expression not allowed as base of array assignment
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    llvm::Value *array_ptr = base_expr.value().front();

    // Assign all results of the expression result on their respective index in the array
    const GroupType *expr_type = array_assignment->expression->type->as<GroupType>();
    for (size_t i = 0; i < array_assignment->indexing_expressions.size(); i++) {
        llvm::Value *const expression = expression_result.value().at(i);
        const auto &indexing_expression = array_assignment->indexing_expressions.at(i);
        // Generate all the indexing expressions
        group_mapping idx_expressions = Expression::generate_expression(builder, ctx, garbage, 0, indexing_expression.get());
        if (!idx_expressions.has_value()) {
            THROW_BASIC_ERR(ERR_GENERATING);
            return false;
        }
        if (!array_type.has_value() && idx_expressions.value().size() != 1) {
            // Grouped access on a string but indexing expressions are multi-dimensional (not possible, strings are always one-dimensional)
            THROW_BASIC_ERR(ERR_GENERATING);
            return false;
        }

        if (!array_type.has_value() && expr_type->types.at(i)->to_string() == "u8") {
            // We assign a single u8 value in a string
            ASSERT(idx_expressions.value().size() == 1);
            llvm::Function *const assign_str_at_fn = Module::String::string_manip_functions.at("assign_str_at");
            builder.CreateCall(assign_str_at_fn, {array_ptr, idx_expressions.value().front(), expression});
            continue;
        }
        ASSERT(array_type.has_value());
        if (idx_expressions.value().size() != array_type.value()->dimensionality) {
            THROW_BASIC_ERR(ERR_GENERATING);
            return false;
        }

        // Store all the results of the index expressions in the indices array
        llvm::Value *const indices = Allocation::get(builder, ctx, "arr::idx::" + std::to_string(idx_expressions.value().size()));
        for (size_t j = 0; j < idx_expressions.value().size(); j++) {
            llvm::Value *idx_ptr = builder.CreateGEP(builder.getInt64Ty(), indices, builder.getInt64(j), "idx_ptr_" + std::to_string(j));
            IR::aligned_store(builder, idx_expressions.value().at(j), idx_ptr);
        }
        const ArrayType *const_arr_type = array_assignment->base_expr->type->as<ArrayType>();
        const std::shared_ptr<Type> &base_type = const_arr_type->type;
        const IR::TypeStorageInfo &elem_type_info = IR::get_type(ctx.parent->getParent(), const_arr_type->type);
        llvm::Type *const element_type = elem_type_info.is_complex ? PTR_TY : elem_type_info.type;
        const size_t element_size_in_bytes = Allocation::get_type_size(ctx.parent->getParent(), element_type);
        llvm::Function *const access_arr_fn = Module::Array::array_manip_functions.at("access_arr");
        llvm::Value *const arr_element_size = builder.getInt64(element_size_in_bytes);
        llvm::Value *arr_dim = nullptr;
        llvm::Value *arr_dim_lengths = nullptr;
        llvm::Value *arr_data = nullptr;
        if (is_const_array) {
            const auto &sizes = array_type.value()->sizes.value();
            arr_dim = builder.getInt64(sizes.size());
            for (size_t j = 0; j < sizes.size(); j++) {
                llvm::Value *const arr_len_j_ptr = builder.CreateGEP(                                                //
                    builder.getInt64Ty(), scratchspace, builder.getInt64(j), "arr_len_" + std::to_string(j) + "_ptr" //
                );
                IR::aligned_store(builder, builder.getInt64(sizes.at(j)), arr_len_j_ptr);
            }
            arr_dim_lengths = scratchspace;
            arr_data = builder.CreateBitCast(array_ptr, PTR_TY, "arr_data");
        } else {
            llvm::Type *const str_type = IR::get_type(ctx.parent->getParent(), Type::get_primitive_type("type.flint.str")).type;
            llvm::Value *const len_ptr = builder.CreateStructGEP(str_type, array_ptr, 0, "len_ptr");
            arr_dim = IR::aligned_load(builder, builder.getInt64Ty(), len_ptr, "arr_dim");
            arr_dim_lengths = builder.CreateStructGEP(str_type, array_ptr, 1, "arr_dim_lengths");
            arr_data = builder.CreateGEP(builder.getInt64Ty(), arr_dim_lengths, arr_dim, "arr_data");
        }
        llvm::Value *const arr_value_ptr = builder.CreateCall(                                               //
            access_arr_fn, {arr_element_size, arr_data, arr_dim, arr_dim_lengths, indices}, "access_arr_ptr" //
        );
        if (base_type->is_freeable()) {
            // Call 'flint.clone' on the freeable type to clone the expression into the array element
            llvm::Function *const clone_fn = Memory::memory_functions.at("clone");
            llvm::Value *type_id = builder.getInt32(base_type->get_id());
            builder.CreateCall(clone_fn, {expression, arr_value_ptr, type_id});
        } else {
            // Direct store for non-freeable types
            IR::aligned_store(builder, expression, arr_value_ptr);
        }
    }
    return true;
}

bool Generator::Statement::generate_unary_op_statement( //
    llvm::IRBuilder<> &builder,                         //
    GenerationContext &ctx,                             //
    const UnaryOpStatement *unary_op                    //
) {
    if (unary_op->operand->get_variation() != ExpressionNode::Variation::VARIABLE) {
        // Expression is not a variable
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    const auto *var_node = unary_op->operand->as<VariableNode>();
    const unsigned int scope_id = ctx.scope->variables.at(var_node->name).scope_id;
    const std::string var_name = "s" + std::to_string(scope_id) + "::" + var_node->name;
    llvm::Value *const alloca = Allocation::get(builder, ctx, var_name);

    llvm::LoadInst *var_value = IR::aligned_load(builder,           //
        IR::get_type(ctx.parent->getParent(), var_node->type).type, //
        alloca,                                                     //
        var_node->name + "_val"                                     //
    );
    var_value->setMetadata("comment", llvm::MDNode::get(context, llvm::MDString::get(context, "Load val of var '" + var_node->name + "'")));
    llvm::Value *operation_result = nullptr;

    if (var_node->type->get_variation() == Type::Variation::GROUP) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    const std::string var_type = var_node->type->to_string();
    switch (unary_op->operator_token) {
        default:
            // Unknown unary operator
            THROW_BASIC_ERR(ERR_GENERATING);
            return false;
        case TOK_INCREMENT:
            if (var_type == "u8" || var_type == "u16" || var_type == "u32" || var_type == "u64"    //
                || var_type == "i8" || var_type == "i16" || var_type == "i32" || var_type == "i64" //
            ) {
                llvm::Value *one = llvm::ConstantInt::get(var_value->getType(), 1);
                operation_result = overflow_mode == ArithmeticOverflowMode::UNSAFE
                    ? builder.CreateAdd(var_value, one)
                    : builder.CreateCall(                                                                                       //
                          Module::Arithmetic::arithmetic_functions.at(var_type + "_safe_add"), {var_value, one}, "safe_add_res" //
                      );
            } else if (var_type == "f32" || var_type == "f64") {
                llvm::Value *one = llvm::ConstantFP::get(var_value->getType(), 1.0);
                operation_result = builder.CreateFAdd(var_value, one);
            } else {
                // Type not allowed for increment operator
                THROW_BASIC_ERR(ERR_GENERATING);
                return false;
            }
            break;
        case TOK_DECREMENT:
            if (var_type == "u8" || var_type == "u16" || var_type == "u32" || var_type == "u64"    //
                || var_type == "i8" || var_type == "i16" || var_type == "i32" || var_type == "i64" //
            ) {
                llvm::Value *one = llvm::ConstantInt::get(var_value->getType(), 1);
                operation_result = overflow_mode == ArithmeticOverflowMode::UNSAFE
                    ? builder.CreateSub(var_value, one)
                    : builder.CreateCall(                                                                                       //
                          Module::Arithmetic::arithmetic_functions.at(var_type + "_safe_sub"), {var_value, one}, "safe_sub_res" //
                      );
            } else if (var_type == "f32" || var_type == "f64") {
                llvm::Value *one = llvm::ConstantFP::get(var_value->getType(), 1.0);
                operation_result = builder.CreateFSub(var_value, one);
            } else {
                // Type not allowed for decrement operator
                THROW_BASIC_ERR(ERR_GENERATING);
                return false;
            }
            break;
    }
    llvm::StoreInst *operation_store = IR::aligned_store(builder, operation_result, alloca);
    operation_store->setMetadata("comment",
        llvm::MDNode::get(context, llvm::MDString::get(context, "Store result of unary operation on '" + var_node->name + "'")));
    return true;
}
