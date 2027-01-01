#include "generator/generator.hpp"

#include "error/error.hpp"
#include "error/error_type.hpp"
#include "evaluator/value/array_value.hpp"
#include "evaluator/value/group_value.hpp"
#include "parser/ast/expressions/call_node_expression.hpp"
#include "parser/ast/expressions/callable_call_node_expression.hpp"
#include "parser/ast/expressions/instance_call_node_expression.hpp"
#include "parser/ast/scope.hpp"
#include "parser/ast/statements/call_node_statement.hpp"
#include "parser/ast/statements/callable_call_node_statement.hpp"
#include "parser/ast/statements/do_while_node.hpp"
#include "parser/ast/statements/grouped_array_assignment_node.hpp"
#include "parser/ast/statements/instance_call_node_statement.hpp"
#include "parser/ast/statements/statement_node.hpp"
#include "parser/type/array_type.hpp"

#include <string>

llvm::Value *Generator::Allocation::get(llvm::IRBuilder<> &builder, const GenerationContext &ctx, const std::string &name) {
    const auto entry = ctx.allocations.find(name);
    if (entry != ctx.allocations.end() && entry->second.base == AllocationInfo::Base::VALUE) {
        return entry->second.value;
    }

    // The thread stack values are regenerated at every use instead of being kept alive in the entry block. Only the callable flag is part
    // of the state the function was entered in, the header word it is read from is overwritten right after, so it is the one of them which
    // is stored instead of regenerated.
    if (name == "flint.stack.root") {
        return IR::aligned_load(builder, PTR_TY, get(builder, ctx, "flint.stack"), "ts_ptr");
    }
    if (name == "flint.stack.persistence_flags") {
        return builder.CreateGEP(ctx.stack_type, get(builder, ctx, "flint.stack"), builder.getInt32(1), "next_stack_frame");
    }
    if (name == "flint.stack.next") {
        llvm::Value *const ts_stack_ptr_ptr = builder.CreateStructGEP( //
            type_map.at("type.ts.stack"), get(builder, ctx, "flint.stack.root"), Module::ThreadStack::STACK::STACK_PTR, "ts_stack_ptr_ptr");
        llvm::Value *const ts_stack_ptr = IR::aligned_load(builder, PTR_TY, ts_stack_ptr_ptr, "ts_stack_ptr");
        llvm::Value *const next_stack_frame =
            builder.CreateGEP(ctx.stack_type, get(builder, ctx, "flint.stack"), builder.getInt32(1), "next_stack_frame");
        return builder.CreateSelect(get(builder, ctx, "flint.stack.is_callable"), ts_stack_ptr, next_stack_frame, "real_next_stack_frame");
    }
    if (name == "flint.stack.remaining") {
        llvm::Type *const stack_ty = type_map.at("type.ts.stack");
        llvm::Value *const ts_ptr = get(builder, ctx, "flint.stack.root");
        llvm::Value *const stack_data_start = builder.CreateStructGEP(                      //
            stack_ty, ts_ptr, Module::ThreadStack::STACK::STACK_DATA, "ts_stack_data_start" //
        );
        llvm::Value *const ts_capacity_ptr = builder.CreateStructGEP(                 //
            stack_ty, ts_ptr, Module::ThreadStack::STACK::CAPACITY, "ts_capacity_ptr" //
        );
        llvm::Value *const ts_capacity = IR::aligned_load(builder, builder.getInt64Ty(), ts_capacity_ptr, "ts_capacity");
        llvm::Value *const next_frame_int =
            builder.CreatePtrToInt(get(builder, ctx, "flint.stack.next"), builder.getInt64Ty(), "next_frame_int");
        llvm::Value *const data_start_int = builder.CreatePtrToInt(stack_data_start, builder.getInt64Ty(), "data_start_int");
        llvm::Value *const bytes_used = builder.CreateSub(next_frame_int, data_start_int, "bytes_used");
        return builder.CreateSub(ts_capacity, bytes_used, "flint_stack_remaining");
    }

    ASSERT(entry != ctx.allocations.end());
    const AllocationInfo &alloc = entry->second;
    llvm::Value *base = nullptr;
    switch (alloc.base) {
        case AllocationInfo::Base::FRAME:
            base = get(builder, ctx, "flint.stack");
            break;
        case AllocationInfo::Base::NEXT_FRAME:
            base = get(builder, ctx, "flint.stack.next");
            break;
        case AllocationInfo::Base::SLOT:
            base = get(builder, ctx, alloc.base_name);
            break;
        case AllocationInfo::Base::POINTER:
            base = alloc.value;
            break;
        case AllocationInfo::Base::VALUE:
            UNREACHABLE();
    }
    if (alloc.container == nullptr) {
        return base;
    }
    if (alloc.index_value != nullptr) {
        return builder.CreateInBoundsGEP(alloc.container, base, alloc.index_value, name);
    }
    return builder.CreateStructGEP(alloc.container, base, alloc.index, name);
}

std::string Generator::Allocation::materialize_switch_root( //
    llvm::IRBuilder<> &builder,                             //
    GenerationContext &ctx,                                 //
    llvm::Value *switch_value,                              //
    llvm::StructType *struct_type,                          //
    const ASTNode *switch_node                              //
) {
    const std::string root_name = "flint.switch." + std::to_string(reinterpret_cast<uintptr_t>(switch_node));
    llvm::Value *root_ptr = switch_value;
    if (!switch_value->getType()->isPointerTy()) {
        ASSERT(switch_value->getType() == struct_type);
        llvm::IRBuilder<> entry_builder(&ctx.parent->getEntryBlock(), ctx.parent->getEntryBlock().begin());
        llvm::AllocaInst *const slot = entry_builder.CreateAlloca(struct_type, nullptr, root_name);
        slot->setAlignment(llvm::Align(calculate_type_alignment(struct_type)));
        IR::aligned_store(builder, switch_value, slot);
        root_ptr = slot;
    }
    ctx.allocations.emplace(root_name, AllocationInfo::plain_value(root_ptr, struct_type));
    return root_name;
}

std::optional<llvm::StructType *> Generator::Allocation::generate_function_allocations( //
    llvm::IRBuilder<> &builder,                                                         //
    llvm::Function *parent,                                                             //
    const FunctionNode *function,                                                       //
    std::unordered_map<std::string, AllocationInfo> &allocations                        //
) {
    ASSERT(function->scope.has_value());
    ASSERT(function->visibility != FunctionNode::Visibility::EXTERN);
    ASSERT(function->visibility != FunctionNode::Visibility::COMPTIME);
    std::vector<std::pair<std::string, llvm::Type *const>> types_list;

    // We start with all the return values of the function for the type list for the function frame
    llvm::StructType *const ts_fn_ty = type_map.at("type.ts.function");
    for (size_t ret_id = 0; ret_id < function->return_types.size(); ret_id++) {
        const auto &ret_type = function->return_types.at(ret_id);
        const IR::TypeStorageInfo &ret_ty_info = IR::get_type(parent->getParent(), ret_type);
        const std::string ret_name = "flint.ret." + std::to_string(ret_id);
        types_list.emplace_back(ret_name, ret_ty_info.is_complex ? PTR_TY : ret_ty_info.type);
    }

    // Then we move on to the function parameters for the allocation map
    for (size_t param_id = 0; param_id < function->parameters.size(); param_id++) {
        const auto &param = function->parameters.at(param_id);
        const std::string param_name = "s" + std::to_string(function->scope.value()->scope_id) + "::" + param.name;
        const IR::TypeStorageInfo &param_type_info = IR::get_type(parent->getParent(), function->parameters.at(param_id).type);
        ASSERT(param_type_info.type != nullptr);
        types_list.emplace_back(param_name, param_type_info.is_complex ? PTR_TY : param_type_info.type);
    }

    std::string frame_type_name = function->file_hash.to_string() + ".type.ts." + function->name;
    if (!generate_allocations(builder, parent, function->scope.value(), types_list)) {
        return std::nullopt;
    }
    std::vector<llvm::Type *> type_list = {ts_fn_ty};
    for (const auto &[_, type] : types_list) {
        type_list.emplace_back(type);
    }

    for (size_t i = 0; i < function->parameters.size(); i++) {
        if (i == 0) {
            frame_type_name += ".";
        }
        if (i > 0) {
            frame_type_name += "_";
        }
        frame_type_name += function->parameters.at(i).type->to_string();
    }
    llvm::StructType *frame_type = IR::create_struct_type(frame_type_name, type_list);
    const size_t fn_id = function->get_id();

    // Add the frame type to the `ts_frames` map
    ASSERT(Module::ThreadStack::ts_frames.find(fn_id) == Module::ThreadStack::ts_frames.end());
    Module::ThreadStack::ts_frames[fn_id] = frame_type;

    // Create the default frame of the function frame
    ASSERT(Module::ThreadStack::ts_defaults.find(fn_id) == Module::ThreadStack::ts_defaults.end());
    llvm::Constant *ts_fn_default = llvm::ConstantStruct::get(ts_fn_ty,
        {
            llvm::ConstantPointerNull::get(PTR_TY),
            builder.getInt64(fn_id),
            llvm::Constant::getNullValue(type_map.at("type.flint.err")),
        });
    std::vector<llvm::Constant *> frame_elems = {ts_fn_default};
    for (auto type_it = types_list.begin(); type_it != types_list.end(); ++type_it) {
        frame_elems.push_back(IR::get_default_value_of_type(type_it->second));
    }
    llvm::Constant *frame_default = llvm::ConstantStruct::get(frame_type, frame_elems);
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmismatched-new-delete"
    Module::ThreadStack::ts_defaults[fn_id] = new llvm::GlobalVariable(                            //
        *parent->getParent(), frame_type, false, llvm::GlobalValue::WeakODRLinkage, frame_default, //
        function->file_hash.to_string() + ".default.ts." + function->name                          //
    );
#pragma GCC diagnostic pop

    // Finally add the description of every allocation to the map. The addresses themselves are not created here, they are generated at
    // every use instead, so nothing of the frame is kept alive over the whole function.
    allocations.emplace("flint.stack", AllocationInfo::plain_value(parent->arg_begin(), PTR_TY));
    for (auto type_it = types_list.begin(); type_it != types_list.end(); ++type_it) {
        const std::string &alloca_name = type_it->first;
        ASSERT(allocations.find(alloca_name) == allocations.end());
        const size_t idx = std::distance(types_list.begin(), type_it);
        allocations.emplace(alloca_name, AllocationInfo::frame_field(frame_type, idx + 1, type_it->second));
    }

    // The callable flag is the only thread stack value which is part of the state the function was entered in, so it is read here and
    // stored for the uses which need it. All the other thread stack values are regenerated in `Allocation::get`.
    llvm::Value *const ts_ptr = IR::aligned_load(builder, PTR_TY, parent->arg_begin(), "ts_ptr");
    llvm::Value *const ts_flags_ptr = builder.CreateStructGEP(                                  //
        type_map.at("type.ts.stack"), ts_ptr, Module::ThreadStack::STACK::FLAGS, "ts_flags_ptr" //
    );
    llvm::Value *const ts_flags = IR::aligned_load(builder, builder.getInt32Ty(), ts_flags_ptr, "ts_flags");
    llvm::Value *const is_callable_flag = builder.getInt32(Module::ThreadStack::STACK::FLAG::TS_FLAG_CALLABLE);
    llvm::Value *const is_callable_ctx = builder.CreateICmpEQ(ts_flags, is_callable_flag, "is_callable_ctx");
    allocations.emplace("flint.stack.is_callable", AllocationInfo::plain_value(is_callable_ctx, builder.getInt1Ty()));

    // Reset the TS flags to the default (USED)
    IR::aligned_store(builder, builder.getInt32(Module::ThreadStack::STACK::FLAG::TS_FLAG_USED), ts_flags_ptr);

    return frame_type;
}

bool Generator::Allocation::generate_allocations(                        //
    llvm::IRBuilder<> &builder,                                          //
    llvm::Function *parent,                                              //
    const std::shared_ptr<Scope> scope,                                  //
    std::vector<std::pair<std::string, llvm::Type *const>> &struct_types //
) {
    for (const auto &statement : scope->body) {
        switch (statement->get_variation()) {
            case StatementNode::Variation::ARRAY_ASSIGNMENT: {
                const auto *node = statement->as<ArrayAssignmentNode>();
                if (!generate_expression_allocations(builder, parent, scope, struct_types, node->base_expr.get())) {
                    THROW_BASIC_ERR(ERR_PARSING);
                    return false;
                }
                generate_array_indexing_allocation(builder, struct_types, node->indexing_expressions);
                if (!generate_expression_allocations(builder, parent, scope, struct_types, node->expression.get())) {
                    THROW_BASIC_ERR(ERR_PARSING);
                    return false;
                }
                break;
            }
            case StatementNode::Variation::ASSIGNMENT: {
                const auto *node = statement->as<AssignmentNode>();
                if (!generate_expression_allocations(builder, parent, scope, struct_types, node->expression.get())) {
                    THROW_BASIC_ERR(ERR_GENERATING);
                    return false;
                }
                break;
            }
            case StatementNode::Variation::BREAK:
                break;
            case StatementNode::Variation::CALL: {
                const auto *node = statement->as<CallNodeStatement>();
                if (!generate_call_allocations(builder, parent, scope, struct_types, static_cast<const CallNodeBase *>(node))) {
                    THROW_BASIC_ERR(ERR_GENERATING);
                    return false;
                }
                break;
            }
            case StatementNode::Variation::CALLABLE_CALL: {
                const auto *node = statement->as<CallableCallNodeStatement>();
                if (!generate_call_allocations(builder, parent, scope, struct_types, static_cast<const CallNodeBase *>(node))) {
                    THROW_BASIC_ERR(ERR_GENERATING);
                    return false;
                }
                break;
            }
            case StatementNode::Variation::CATCH: {
                const auto *node = statement->as<CatchNode>();
                if (!generate_allocations(builder, parent, node->scope, struct_types)) {
                    THROW_BASIC_ERR(ERR_GENERATING);
                    return false;
                }
                break;
            }
            case StatementNode::Variation::COMPTIME_DISCARD:
                break;
            case StatementNode::Variation::CONTINUE:
                break;
            case StatementNode::Variation::DATA_FIELD_ASSIGNMENT: {
                const auto *node = statement->as<DataFieldAssignmentNode>();
                if (!generate_expression_allocations(builder, parent, scope, struct_types, node->base_expr.get())) {
                    THROW_BASIC_ERR(ERR_PARSING);
                    return false;
                }
                if (!generate_expression_allocations(builder, parent, scope, struct_types, node->expression.get())) {
                    THROW_BASIC_ERR(ERR_PARSING);
                    return false;
                }
                break;
            }
            case StatementNode::Variation::DECLARATION: {
                const auto *node = statement->as<DeclarationNode>();
                if (!generate_declaration_allocations(builder, parent, scope, struct_types, node)) {
                    THROW_BASIC_ERR(ERR_GENERATING);
                    return false;
                }
                break;
            }
            case StatementNode::Variation::DO_WHILE: {
                const auto *node = statement->as<DoWhileNode>();
                if (!generate_expression_allocations(builder, parent, scope, struct_types, node->condition.get())) {
                    THROW_BASIC_ERR(ERR_GENERATING);
                    return false;
                }
                if (!generate_allocations(builder, parent, node->scope, struct_types)) {
                    THROW_BASIC_ERR(ERR_GENERATING);
                    return false;
                }
                break;
            }
            case StatementNode::Variation::ENHANCED_FOR_LOOP: {
                const auto *node = statement->as<EnhForLoopNode>();
                if (!generate_enh_for_allocations(builder, parent, struct_types, node)) {
                    THROW_BASIC_ERR(ERR_GENERATING);
                    return false;
                }
                break;
            }
            case StatementNode::Variation::FOR_LOOP: {
                const auto *node = statement->as<ForLoopNode>();
                if (!generate_expression_allocations(builder, parent, node->definition_scope, struct_types, node->condition.get()) //
                ) {
                    THROW_BASIC_ERR(ERR_GENERATING);
                    return false;
                }
                if (!generate_allocations(builder, parent, node->definition_scope, struct_types)) {
                    THROW_BASIC_ERR(ERR_GENERATING);
                    return false;
                }
                if (!generate_allocations(builder, parent, node->body, struct_types)) {
                    THROW_BASIC_ERR(ERR_GENERATING);
                    return false;
                }
                break;
            }
            case StatementNode::Variation::GROUP_ASSIGNMENT: {
                const auto *node = statement->as<GroupAssignmentNode>();
                for (const auto &assignee : node->assignees) {
                    if (!generate_expression_allocations(builder, parent, scope, struct_types, assignee.get())) {
                        THROW_BASIC_ERR(ERR_GENERATING);
                        return false;
                    }
                }
                if (!generate_expression_allocations(builder, parent, scope, struct_types, node->expression.get())) {
                    THROW_BASIC_ERR(ERR_GENERATING);
                    return false;
                }
                break;
            }
            case StatementNode::Variation::GROUP_DECLARATION: {
                const auto *node = statement->as<GroupDeclarationNode>();
                if (!generate_group_declaration_allocations(builder, parent, scope, struct_types, node)) {
                    THROW_BASIC_ERR(ERR_GENERATING);
                    return false;
                }
                break;
            }
            case StatementNode::Variation::GROUPED_ARRAY_ASSIGNMENT: {
                const auto *node = statement->as<GroupedArrayAssignmentNode>();
                if (!generate_expression_allocations(builder, parent, scope, struct_types, node->base_expr.get())) {
                    THROW_BASIC_ERR(ERR_GENERATING);
                    return false;
                }
                // For grouped array assignments, the "indexing expressions" are actually N groups where each group is a list of indexing
                // expressions by itself, but only one of the groups is needed at the same time, so we iterate through the "indexing
                // expressions" and call the `generate_array_indexing_allocation` on all of them.
                const auto &base_expr_ty = node->base_expr->type;
                const uint32_t dimensionality = base_expr_ty->to_string() == "str" ? 1 : base_expr_ty->as<ArrayType>()->dimensionality;
                for (const auto &expr : node->indexing_expressions) {
                    switch (expr->type->get_variation()) {
                        default:
                            THROW_BASIC_ERR(ERR_GENERATING);
                            return false;
                        case Type::Variation::GROUP:
                            ASSERT(expr->get_variation() == ExpressionNode::Variation::GROUP_EXPRESSION);
                            generate_array_indexing_allocation(builder, struct_types, expr->as<GroupExpressionNode>()->expressions);
                            break;
                        case Type::Variation::PRIMITIVE:
                            // It must be a one-dimensional array in this case
                            if (dimensionality != 1) {
                                THROW_BASIC_ERR(ERR_GENERATING);
                                return false;
                            }
                            generate_array_indexing_allocation(builder, struct_types, expr);
                            if (!generate_expression_allocations(builder, parent, scope, struct_types, expr.get())) {
                                return false;
                            }
                            break;
                        case Type::Variation::VECTOR:
                            // Vector types are allowed as indexing expressions of multi-dimensional grouped array accesses
                            THROW_BASIC_ERR(ERR_NOT_IMPLEMENTED_YET);
                            return false;
                    }
                }
                break;
            }
            case StatementNode::Variation::GROUPED_DATA_FIELD_ASSIGNMENT: {
                const auto *node = statement->as<GroupedDataFieldAssignmentNode>();
                if (!generate_expression_allocations(builder, parent, scope, struct_types, node->base_expr.get())) {
                    THROW_BASIC_ERR(ERR_PARSING);
                    return false;
                }
                if (!generate_expression_allocations(builder, parent, scope, struct_types, node->expression.get())) {
                    THROW_BASIC_ERR(ERR_PARSING);
                    return false;
                }
                break;
            }
            case StatementNode::Variation::IF: {
                const auto *node = statement->as<IfNode>();
                if (!generate_if_allocations(builder, parent, struct_types, node)) {
                    THROW_BASIC_ERR(ERR_GENERATING);
                    return false;
                }
                break;
            }
            case StatementNode::Variation::INSTANCE_CALL: {
                const auto *node = statement->as<InstanceCallNodeStatement>();
                if (!generate_call_allocations(builder, parent, scope, struct_types, static_cast<const CallNodeBase *>(node))) {
                    THROW_BASIC_ERR(ERR_GENERATING);
                    return false;
                }
                break;
            }
            case StatementNode::Variation::RETURN: {
                const auto *node = statement->as<ReturnNode>();
                if (!node->return_value.has_value()) {
                    continue;
                }
                if (!generate_expression_allocations(                                           //
                        builder, parent, scope, struct_types, node->return_value.value().get()) //
                ) {
                    THROW_BASIC_ERR(ERR_GENERATING);
                    return false;
                }
                break;
            }
            case StatementNode::Variation::SWITCH: {
                const auto *node = statement->as<SwitchStatement>();
                if (!generate_switch_statement_allocations(builder, parent, scope, struct_types, node)) {
                    THROW_BASIC_ERR(ERR_GENERATING);
                    return false;
                }
                break;
            }
            case StatementNode::Variation::THROW:
                break;
            case StatementNode::Variation::UNARY_OP:
                break;
            case StatementNode::Variation::WHILE: {
                const auto *node = statement->as<WhileNode>();
                if (!generate_expression_allocations(builder, parent, scope, struct_types, node->condition.get())) {
                    THROW_BASIC_ERR(ERR_GENERATING);
                    return false;
                }
                if (!generate_allocations(builder, parent, node->scope, struct_types)) {
                    THROW_BASIC_ERR(ERR_GENERATING);
                    return false;
                }
                break;
            }
        }
    }
    return true;
}

bool Generator::Allocation::generate_call_allocations(                    //
    llvm::IRBuilder<> &builder,                                           //
    llvm::Function *parent,                                               //
    const std::shared_ptr<Scope> scope,                                   //
    std::vector<std::pair<std::string, llvm::Type *const>> &struct_types, //
    const CallNodeBase *call_node                                         //
) {
    // Generate the allocations of all the parameter expressions of the call node
    for (const auto &arg : call_node->arguments) {
        if (!generate_expression_allocations(builder, parent, scope, struct_types, arg.first.get())) {
            THROW_BASIC_ERR(ERR_GENERATING);
            return false;
        }
    }

    // The sret buffer and the buffers for aggregate arguments of extern functions are not allocated on the function frame but are located
    // inside the global scratchspace, sized by `Generator::generate` for all extern functions
    return true;
}

bool Generator::Allocation::generate_if_allocations(                      //
    llvm::IRBuilder<> &builder,                                           //
    llvm::Function *parent,                                               //
    std::vector<std::pair<std::string, llvm::Type *const>> &struct_types, //
    const IfNode *if_node                                                 //
) {
    while (if_node != nullptr) {
        if (!generate_expression_allocations(                                                               //
                builder, parent, if_node->then_scope->parent_scope, struct_types, if_node->condition.get()) //
        ) {
            THROW_BASIC_ERR(ERR_GENERATING);
            return false;
        }
        if (!generate_allocations(builder, parent, if_node->then_scope, struct_types)) {
            THROW_BASIC_ERR(ERR_GENERATING);
            return false;
        }
        if (if_node->else_scope.has_value()) {
            if (std::holds_alternative<std::unique_ptr<IfNode>>(if_node->else_scope.value())) {
                if_node = std::get<std::unique_ptr<IfNode>>(if_node->else_scope.value()).get();
            } else {
                std::shared_ptr<Scope> else_scope = std::get<std::shared_ptr<Scope>>(if_node->else_scope.value());
                if (!generate_allocations(builder, parent, else_scope, struct_types)) {
                    THROW_BASIC_ERR(ERR_GENERATING);
                    return false;
                }
                if_node = nullptr;
            }
        } else {
            if_node = nullptr;
        }
    }
    return true;
}

bool Generator::Allocation::generate_enh_for_allocations(                 //
    llvm::IRBuilder<> &builder,                                           //
    llvm::Function *parent,                                               //
    std::vector<std::pair<std::string, llvm::Type *const>> &struct_types, //
    const EnhForLoopNode *for_node                                        //
) {
    if (!generate_expression_allocations(builder, parent, for_node->definition_scope, struct_types, for_node->iterable.get())) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    if (std::holds_alternative<std::string>(for_node->iterators)) {
        const std::string it_name = std::get<std::string>(for_node->iterators);
        const auto it_variable = for_node->definition_scope->variables.at(it_name);
        llvm::Type *const it_type = IR::get_type(parent->getParent(), it_variable.type).type;
        const unsigned int scope_id = for_node->definition_scope->scope_id;
        std::string alloca_name = "s" + std::to_string(scope_id) + "::" + it_name;
        struct_types.emplace_back(alloca_name, it_type);
    } else {
        const auto iterators = std::get<std::pair<std::optional<std::string>, std::optional<std::string>>>(for_node->iterators);
        const unsigned int scope_id = for_node->definition_scope->scope_id;
        if (iterators.first.has_value()) {
            const std::string index_name = iterators.first.value();
            const std::string index_alloca_name = "s" + std::to_string(scope_id) + "::" + index_name;
            struct_types.emplace_back(index_alloca_name, builder.getInt64Ty());
        } else {
            const std::string index_alloca_name = "s" + std::to_string(scope_id) + "::IDX";
            struct_types.emplace_back(index_alloca_name, builder.getInt64Ty());
        }
        if (iterators.second.has_value()) {
            const std::string element_name = iterators.second.value();
            const std::string element_alloca_name = "s" + std::to_string(scope_id) + "::" + element_name;
            if (for_node->iterable->type->get_variation() == Type::Variation::RANGE) {
                struct_types.emplace_back(element_alloca_name, builder.getInt64Ty());
            }
        }
    }
    if (!generate_allocations(builder, parent, for_node->body, struct_types)) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    return true;
}

bool Generator::Allocation::generate_switch_statement_allocations(        //
    llvm::IRBuilder<> &builder,                                           //
    llvm::Function *parent,                                               //
    const std::shared_ptr<Scope> scope,                                   //
    std::vector<std::pair<std::string, llvm::Type *const>> &struct_types, //
    const SwitchStatement *switch_statement                               //
) {
    if (!generate_expression_allocations(builder, parent, scope, struct_types, switch_statement->switcher.get())) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    for (const auto &branch : switch_statement->branches) {
        for (const auto &match : branch.matches) {
            if (!generate_expression_allocations(builder, parent, branch.body, struct_types, match.get())) {
                THROW_BASIC_ERR(ERR_GENERATING);
                return false;
            }
        }
        if (!generate_allocations(builder, parent, branch.body, struct_types)) {
            THROW_BASIC_ERR(ERR_GENERATING);
            return false;
        }
    }
    return true;
}

bool Generator::Allocation::generate_switch_expression_allocations(       //
    llvm::IRBuilder<> &builder,                                           //
    llvm::Function *parent,                                               //
    const std::shared_ptr<Scope> scope,                                   //
    std::vector<std::pair<std::string, llvm::Type *const>> &struct_types, //
    const SwitchExpression *switch_expression                             //
) {
    if (!generate_expression_allocations(builder, parent, scope, struct_types, switch_expression->switcher.get())) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }
    for (const auto &branch : switch_expression->branches) {
        for (const auto &match : branch.matches) {
            if (!generate_expression_allocations(builder, parent, branch.scope, struct_types, match.get())) {
                THROW_BASIC_ERR(ERR_GENERATING);
                return false;
            }
        }
        if (!generate_expression_allocations(builder, parent, branch.scope, struct_types, branch.expr.get())) {
            THROW_BASIC_ERR(ERR_GENERATING);
            return false;
        }
    }
    return true;
}

bool Generator::Allocation::generate_declaration_allocations(             //
    llvm::IRBuilder<> &builder,                                           //
    llvm::Function *parent,                                               //
    const std::shared_ptr<Scope> scope,                                   //
    std::vector<std::pair<std::string, llvm::Type *const>> &struct_types, //
    const DeclarationNode *declaration_node                               //
) {
    CallNodeExpression *call_node_expr = dynamic_cast<CallNodeExpression *>(declaration_node->initializer.get());
    if (call_node_expr == nullptr) {
        if (!generate_expression_allocations(                                              //
                builder, parent, scope, struct_types, declaration_node->initializer.get()) //
        ) {
            THROW_BASIC_ERR(ERR_GENERATING);
            return false;
        }
    }
    if (call_node_expr != nullptr) {
        if (!generate_call_allocations(builder, parent, scope, struct_types, call_node_expr)) {
            THROW_BASIC_ERR(ERR_GENERATING);
            return false;
        }
    }

    // Add the persistent local for later use in the `free.callable` code generation code if the variable is freeable
    if (declaration_node->is_persistent && declaration_node->type->is_freeable()) {
        // Test scopes are not allowed to contain any persistent locals
        ASSERT(std::holds_alternative<FunctionNode *>(scope->function));
        const auto &pl =
            Module::ThreadStack::PersistentLocal{struct_types.size(), declaration_node->persistence_id, declaration_node->type};
        const size_t fn_id = std::get<FunctionNode *>(scope->function)->get_id();
        auto &locals = Module::ThreadStack::persistent_locals[fn_id];
        locals.emplace_back(pl);
    }

    const std::string var_name = "s" + std::to_string(scope->scope_id) + "::" + declaration_node->name;
    const IR::TypeStorageInfo &type_info = IR::get_type(parent->getParent(), declaration_node->type);
    struct_types.emplace_back(var_name, type_info.is_complex ? PTR_TY : type_info.type);

    return true;
}

bool Generator::Allocation::generate_group_declaration_allocations(       //
    llvm::IRBuilder<> &builder,                                           //
    llvm::Function *parent,                                               //
    const std::shared_ptr<Scope> scope,                                   //
    std::vector<std::pair<std::string, llvm::Type *const>> &struct_types, //
    const GroupDeclarationNode *group_declaration_node                    //
) {
    if (!generate_expression_allocations(builder, parent, scope, struct_types, group_declaration_node->initializer.get())) {
        THROW_BASIC_ERR(ERR_GENERATING);
        return false;
    }

    for (const auto &variable : group_declaration_node->variables) {
        if (variable.second.empty()) {
            // Skipping discarded result "variables"
            continue;
        }
        const std::string var_name = "s" + std::to_string(scope->scope_id) + "::" + variable.second;
        const IR::TypeStorageInfo &type_info = IR::get_type(parent->getParent(), variable.first);
        struct_types.emplace_back(var_name, type_info.is_complex ? PTR_TY : type_info.type);
    }
    return true;
}

void Generator::Allocation::generate_array_indexing_allocation(               //
    llvm::IRBuilder<> &builder,                                               //
    std::vector<std::pair<std::string, llvm::Type *const>> &struct_types,     //
    const std::vector<std::unique_ptr<ExpressionNode>> &indexing_expressions, //
    const bool is_slice                                                       //
) {
    size_t idx_size = indexing_expressions.size();
    bool needs_double = is_slice;
    if (!needs_double) {
        for (const auto &idx_expr : indexing_expressions) {
            if (idx_expr->get_variation() == ExpressionNode::Variation::RANGE_EXPRESSION) {
                needs_double = true;
                break;
            }
        }
    }
    if (needs_double) {
        idx_size *= 2;
    }
    const std::string alloca_name = "arr::idx::" + std::to_string(idx_size);
    if (std::find_if(struct_types.begin(), struct_types.end(), [&](const auto &p) { return p.first == alloca_name; }) //
        != struct_types.end()                                                                                         //
    ) {
        return;
    }
    llvm::Type *length_array_type = llvm::ArrayType::get(builder.getInt64Ty(), idx_size);
    struct_types.emplace_back(alloca_name, length_array_type);
}

void Generator::Allocation::generate_array_indexing_allocation(           //
    llvm::IRBuilder<> &builder,                                           //
    std::vector<std::pair<std::string, llvm::Type *const>> &struct_types, //
    const std::unique_ptr<ExpressionNode> &indexing_expression,           //
    const bool is_slice                                                   //
) {
    size_t idx_size = 1;
    if (is_slice || indexing_expression->get_variation() == ExpressionNode::Variation::RANGE_EXPRESSION) {
        idx_size *= 2;
    }
    const std::string alloca_name = "arr::idx::" + std::to_string(idx_size);
    if (std::find_if(struct_types.begin(), struct_types.end(), [&](const auto &p) { return p.first == alloca_name; }) //
        != struct_types.end()                                                                                         //
    ) {
        return;
    }
    llvm::Type *length_array_type = llvm::ArrayType::get(builder.getInt64Ty(), idx_size);
    struct_types.emplace_back(alloca_name, length_array_type);
}

bool Generator::Allocation::generate_expression_allocations(              //
    llvm::IRBuilder<> &builder,                                           //
    llvm::Function *parent,                                               //
    const std::shared_ptr<Scope> scope,                                   //
    std::vector<std::pair<std::string, llvm::Type *const>> &struct_types, //
    const ExpressionNode *expression                                      //
) {
    switch (expression->get_variation()) {
        case ExpressionNode::Variation::ARRAY_ACCESS: {
            const auto *node = expression->as<ArrayAccessNode>();
            if (!generate_expression_allocations(builder, parent, scope, struct_types, node->base_expr.get())) {
                THROW_BASIC_ERR(ERR_GENERATING);
                return false;
            }
            std::shared_ptr<Type> base_type = node->base_expr->type;
            if (base_type->get_variation() == Type::Variation::OPTIONAL) {
                base_type = base_type->as<OptionalType>()->base_type;
            }

            bool index_is_range = false;
            for (const auto &index : node->indexing_expressions) {
                if (index->get_variation() == ExpressionNode::Variation::RANGE_EXPRESSION) {
                    index_is_range = true;
                    break;
                }
            }
            const bool is_slice = (node->type->to_string() == "str" && base_type->to_string() == "str") //
                || index_is_range                                                                       //
                || (node->type->get_variation() == Type::Variation::ARRAY                               //
                       && base_type->get_variation() == Type::Variation::ARRAY                          //
                       && !node->type->equals(base_type->as<ArrayType>()->type));

            generate_array_indexing_allocation(builder, struct_types, node->indexing_expressions, is_slice);
            break;
        }
        case ExpressionNode::Variation::ARRAY_INITIALIZER: {
            const auto *node = expression->as<ArrayInitializerNode>();
            generate_array_indexing_allocation(builder, struct_types, node->length_expressions);
            if (!generate_expression_allocations(builder, parent, scope, struct_types, node->initializer_value.get())) {
                return false;
            }
            break;
        }
        case ExpressionNode::Variation::BINARY_OP: {
            const auto *node = expression->as<BinaryOpNode>();
            if (!generate_expression_allocations(builder, parent, scope, struct_types, node->left.get())) {
                THROW_BASIC_ERR(ERR_GENERATING);
                return false;
            }
            if (!generate_expression_allocations(builder, parent, scope, struct_types, node->right.get())) {
                THROW_BASIC_ERR(ERR_GENERATING);
                return false;
            }
            break;
        }
        case ExpressionNode::Variation::CALL: {
            const auto *node = expression->as<CallNodeExpression>();
            if (!generate_call_allocations(builder, parent, scope, struct_types, static_cast<const CallNodeBase *>(node))) {
                THROW_BASIC_ERR(ERR_GENERATING);
                return false;
            }
            break;
        }
        case ExpressionNode::Variation::CALLABLE_CALL: {
            const auto *node = expression->as<CallableCallNodeExpression>();
            if (!generate_call_allocations(builder, parent, scope, struct_types, static_cast<const CallNodeBase *>(node))) {
                THROW_BASIC_ERR(ERR_GENERATING);
                return false;
            }
            break;
        }
        case ExpressionNode::Variation::COMPTIME: {
            const auto *const node = expression->as<ComptimeNode>();
            // The comptime value tree may contain arrays, which need their lengths temp array in the frame
            std::vector<const Value *> pending = {node->value.get()};
            while (!pending.empty()) {
                const Value *const value = pending.back();
                pending.pop_back();
                switch (value->get_variation()) {
                    case Value::Variation::ARRAY: {
                        const auto *const array = value->as<ArrayValue>();
                        const std::string alloca_name = "arr::idx::" + std::to_string(array->sizes.size());
                        bool found = false;
                        for (const auto &p : struct_types) {
                            if (p.first == alloca_name) {
                                found = true;
                                break;
                            }
                        }
                        if (!found) {
                            struct_types.emplace_back(alloca_name, llvm::ArrayType::get(builder.getInt64Ty(), array->sizes.size()));
                        }
                        break;
                    }
                    case Value::Variation::GROUP: {
                        for (const auto &elem : value->as<GroupValue>()->values) {
                            pending.push_back(elem.get());
                        }
                        break;
                    }
                    default:
                        break;
                }
            }
            break;
        }
        case ExpressionNode::Variation::DATA_ACCESS: {
            const auto *node = expression->as<DataAccessNode>();
            if (!generate_expression_allocations(builder, parent, scope, struct_types, node->base_expr.get())) {
                THROW_BASIC_ERR(ERR_GENERATING);
                return false;
            }
            break;
        }
        case ExpressionNode::Variation::FUNCTION_REFERENCE:
            break;
        case ExpressionNode::Variation::GROUP_EXPRESSION: {
            const auto *node = expression->as<GroupExpressionNode>();
            for (const auto &expr : node->expressions) {
                if (!generate_expression_allocations(builder, parent, scope, struct_types, expr.get())) {
                    THROW_BASIC_ERR(ERR_GENERATING);
                    return false;
                }
            }
            break;
        }
        case ExpressionNode::Variation::GROUPED_ARRAY_ACCESS: {
            const auto *node = expression->as<GroupedArrayAccessNode>();
            if (!generate_expression_allocations(builder, parent, scope, struct_types, node->base_expr.get())) {
                THROW_BASIC_ERR(ERR_GENERATING);
                return false;
            }
            // For grouped array accesses, the "indexing expressions" are actually N groups where each group is a list of indexing
            // expressions by itself, but only one of the groups is needed at the same time, so we iterate through the "indexing
            // expressions" and call the `generate_array_indexing_allocation` on all of them.
            const auto &base_expr_ty = node->base_expr->type;
            const uint32_t dimensionality = base_expr_ty->to_string() == "str" ? 1 : base_expr_ty->as<ArrayType>()->dimensionality;
            for (const auto &expr : node->indexing_expressions) {
                switch (expr->type->get_variation()) {
                    default:
                        THROW_BASIC_ERR(ERR_GENERATING);
                        return false;
                    case Type::Variation::GROUP:
                        ASSERT(expr->get_variation() == ExpressionNode::Variation::GROUP_EXPRESSION);
                        generate_array_indexing_allocation(builder, struct_types, expr->as<GroupExpressionNode>()->expressions);
                        break;
                    case Type::Variation::PRIMITIVE:
                        // It must be a one-dimensional array in this case
                        if (dimensionality != 1) {
                            THROW_BASIC_ERR(ERR_GENERATING);
                            return false;
                        }
                        generate_array_indexing_allocation(builder, struct_types, expr);
                        if (!generate_expression_allocations(builder, parent, scope, struct_types, expr.get())) {
                            return false;
                        }
                        break;
                    case Type::Variation::VECTOR:
                        // Vector types are allowed as indexing expressions of multi-dimensional grouped array accesses
                        THROW_BASIC_ERR(ERR_NOT_IMPLEMENTED_YET);
                        return false;
                }
            }
            break;
        }
        case ExpressionNode::Variation::GROUPED_DATA_ACCESS: {
            const auto *node = expression->as<GroupedDataAccessNode>();
            if (!generate_expression_allocations(builder, parent, scope, struct_types, node->base_expr.get())) {
                THROW_BASIC_ERR(ERR_GENERATING);
                return false;
            }
            break;
        }
        case ExpressionNode::Variation::INITIALIZER: {
            const auto *node = expression->as<InitializerNode>();
            for (const auto &field : node->fields) {
                if (!generate_expression_allocations(builder, parent, scope, struct_types, field.value.get())) {
                    THROW_BASIC_ERR(ERR_GENERATING);
                    return false;
                }
            }
            if (node->type->get_variation() == Type::Variation::TUPLE && node->type->is_freeable()) {
                const std::string slot_name = "flint.tuple.init." + std::to_string(reinterpret_cast<std::uintptr_t>(node));
                bool already_present = false;
                for (const auto &[name, type] : struct_types) {
                    if (name == slot_name) {
                        already_present = true;
                        break;
                    }
                }
                if (!already_present) {
                    llvm::Type *const tuple_ty = IR::get_type(parent->getParent(), node->type).type;
                    struct_types.emplace_back(slot_name, tuple_ty);
                }
            }
            break;
        }
        case ExpressionNode::Variation::INLINE_ARRAY_INITIALIZER: {
            const auto *node = expression->as<InlineArrayInitializerNode>();
            generate_array_indexing_allocation(builder, struct_types, node->length_expressions);
            break;
        }
        case ExpressionNode::Variation::INSTANCE_CALL: {
            const auto *node = expression->as<InstanceCallNodeExpression>();
            if (!generate_call_allocations(builder, parent, scope, struct_types, static_cast<const CallNodeBase *>(node))) {
                THROW_BASIC_ERR(ERR_GENERATING);
                return false;
            }
            break;
        }
        case ExpressionNode::Variation::LITERAL: {
            const auto *literal_node = expression->as<LiteralNode>();
            if (!std::holds_alternative<LitVariant>(literal_node->value)) {
                break;
            }
            const auto &variant_literal = std::get<LitVariant>(literal_node->value);
            // The payload of a variant literal can itself contain another freeable variant literal, so it needs to be visited as well
            if (variant_literal.expr.has_value()) {
                if (!generate_expression_allocations(builder, parent, scope, struct_types, variant_literal.expr.value().get())) {
                    THROW_BASIC_ERR(ERR_GENERATING);
                    return false;
                }
            }
            if (!variant_literal.variant_type->is_freeable()) {
                break;
            }
            // Freeable variant literals are returned as pointers and can be alive at the same time as other variant literals, so each one
            // gets its own slot in the Thread Stack frame instead of all of them sharing the global scratchspace
            const std::string slot_name = "flint.variant.literal." + std::to_string(reinterpret_cast<std::uintptr_t>(literal_node));
            bool already_present = false;
            for (const auto &[name, type] : struct_types) {
                if (name == slot_name) {
                    already_present = true;
                    break;
                }
            }
            if (!already_present) {
                llvm::StructType *const variant_ty = IR::add_and_or_get_type(parent->getParent(), variant_literal.variant_type, false);
                struct_types.emplace_back(slot_name, variant_ty);
            }
            break;
        }
        case ExpressionNode::Variation::OPTIONAL_CHAIN: {
            const auto *node = expression->as<OptionalChainNode>();
            if (!generate_expression_allocations(builder, parent, scope, struct_types, node->base_expr.get())) {
                THROW_BASIC_ERR(ERR_GENERATING);
                return false;
            }
            break;
        }
        case ExpressionNode::Variation::OPTIONAL_UNWRAP: {
            const auto *node = expression->as<OptionalUnwrapNode>();
            if (!generate_expression_allocations(builder, parent, scope, struct_types, node->base_expr.get())) {
                THROW_BASIC_ERR(ERR_GENERATING);
                return false;
            }
            break;
        }
        case ExpressionNode::Variation::RANGE_EXPRESSION: {
            const auto *node = expression->as<RangeExpressionNode>();
            if (!generate_expression_allocations(builder, parent, scope, struct_types, node->lower_bound.get())) {
                THROW_BASIC_ERR(ERR_GENERATING);
                return false;
            }
            if (!generate_expression_allocations(builder, parent, scope, struct_types, node->upper_bound.get())) {
                THROW_BASIC_ERR(ERR_GENERATING);
                return false;
            }
            break;
        }
        case ExpressionNode::Variation::STRING_INTERPOLATION: {
            const auto *node = expression->as<StringInterpolationNode>();
            for (const auto &val : node->string_content) {
                if (!std::holds_alternative<std::unique_ptr<ExpressionNode>>(val)) {
                    continue;
                }
                const ExpressionNode *expr = std::get<std::unique_ptr<ExpressionNode>>(val).get();
                if (!generate_expression_allocations(builder, parent, scope, struct_types, expr)) {
                    THROW_BASIC_ERR(ERR_GENERATING);
                    return false;
                }
            }
            break;
        }
        case ExpressionNode::Variation::SWITCH_EXPRESSION: {
            const auto *node = expression->as<SwitchExpression>();
            if (!generate_switch_expression_allocations(builder, parent, scope, struct_types, node)) {
                THROW_BASIC_ERR(ERR_GENERATING);
                return false;
            }
            break;
        }
        case ExpressionNode::Variation::SWITCH_DEFAULT:
            break;
        case ExpressionNode::Variation::SWITCH_MATCH:
            break;
        case ExpressionNode::Variation::TYPE_CAST: {
            const auto *node = expression->as<TypeCastNode>();
            if (!generate_expression_allocations(builder, parent, scope, struct_types, node->expr.get())) {
                THROW_BASIC_ERR(ERR_GENERATING);
                return false;
            }
            break;
        }
        case ExpressionNode::Variation::TYPE:
            break;
        case ExpressionNode::Variation::UNARY_OP: {
            const auto *node = expression->as<UnaryOpExpression>();
            if (!generate_expression_allocations(builder, parent, scope, struct_types, node->operand.get())) {
                THROW_BASIC_ERR(ERR_GENERATING);
                return false;
            }
            break;
        }
        case ExpressionNode::Variation::VARIABLE:
            break;
        case ExpressionNode::Variation::VARIANT_EXTRACTION: {
            const auto *node = expression->as<VariantExtractionNode>();
            if (!generate_expression_allocations(builder, parent, scope, struct_types, node->base_expr.get())) {
                THROW_BASIC_ERR(ERR_GENERATING);
                return false;
            }
            break;
        }
        case ExpressionNode::Variation::VARIANT_UNWRAP: {
            const auto *node = expression->as<VariantUnwrapNode>();
            if (!generate_expression_allocations(builder, parent, scope, struct_types, node->base_expr.get())) {
                THROW_BASIC_ERR(ERR_GENERATING);
                return false;
            }
            break;
        }
    }
    return true;
}

unsigned int Generator::Allocation::calculate_type_alignment(llvm::Type *type) {
    // Default alignment
    unsigned int alignment = 8;

    if (type->isVectorTy()) {
        // For vector types, always use the alignment of the base element of the vector
        llvm::VectorType *vectorType = llvm::cast<llvm::VectorType>(type);
        llvm::Type *elemType = vectorType->getElementType();
        alignment = calculate_type_alignment(elemType);
    } else if (type->isStructTy()) {
        llvm::StructType *structType = llvm::cast<llvm::StructType>(type);

        // For struct types, calculate the maximum alignment needed by any of its elements
        for (unsigned i = 0; i < structType->getNumElements(); i++) {
            llvm::Type *elemType = structType->getElementType(i);
            alignment = std::max(alignment, calculate_type_alignment(elemType));
        }
    } else if (type->isArrayTy()) {
        // For array types, check the element type
        llvm::Type *elemType = type->getArrayElementType();
        alignment = calculate_type_alignment(elemType);
    } else if (type->isIntegerTy()) {
        // For integer types check the bit width
        alignment = type->getIntegerBitWidth() / 8;
        if (alignment == 0) {
            alignment = 1;
        }
    } else if (type->isFloatTy()) {
        // For float types the alignment is 4
        alignment = 4;
    }

    return alignment;
}

size_t Generator::Allocation::get_type_size(llvm::Module *module, llvm::Type *type) {
    const llvm::DataLayout &data_layout = module->getDataLayout();
    return data_layout.getTypeAllocSize(type);
}

llvm::AllocaInst *Generator::Allocation::generate_default_struct( //
    llvm::IRBuilder<> &builder,                                   //
    llvm::StructType *type,                                       //
    const std::string &name,                                      //
    bool ignore_first                                             //
) {
    llvm::AllocaInst *alloca = builder.CreateAlloca(type, nullptr, name);
    alloca->setAlignment(llvm::Align(calculate_type_alignment(type)));

    for (unsigned int i = (ignore_first ? 1 : 0); i < type->getNumElements(); ++i) {
        llvm::Type *field_type = type->getElementType(i);
        llvm::Value *default_value = IR::get_default_value_of_type(field_type);
        llvm::Value *field_ptr = builder.CreateStructGEP(type, alloca, i);
        IR::aligned_store(builder, default_value, field_ptr);
    }

    return alloca;
}
