#include "parser/ast/namespace.hpp"

#include "error/error.hpp"
#include "lexer/lexer.hpp"
#include "lexer/token.hpp"
#include "lexer/token_context.hpp"
#include "matcher/matcher.hpp"
#include "parser/parser.hpp"
#include "parser/type/alias_type.hpp"
#include "parser/type/array_type.hpp"
#include "parser/type/comptime_type.hpp"
#include "parser/type/enum_type.hpp"
#include "parser/type/error_set_type.hpp"
#include "parser/type/fn_type.hpp"
#include "parser/type/func_type.hpp"
#include "parser/type/generic_type.hpp"
#include "parser/type/group_type.hpp"
#include "parser/type/interface_type.hpp"
#include "parser/type/object_type.hpp"
#include "parser/type/opaque_type.hpp"
#include "parser/type/optional_type.hpp"
#include "parser/type/pointer_type.hpp"
#include "parser/type/type_type.hpp"
#include "parser/type/unknown_type.hpp"
#include "parser/type/variant_type.hpp"
#include "parser/type/vector_type.hpp"
#include "specializer/specializer.hpp"

#include <algorithm>
#include <unordered_set>

std::optional<std::shared_ptr<Type>> Namespace::get_type_from_str(const std::string &type_str) const {
    // First check the global types since they are the most common
    if (const auto type = Type::get_type_from_str(type_str)) {
        return type;
    }
    // Check the public types of this namespace
    if (public_symbols.types.find(type_str) != public_symbols.types.end()) {
        return public_symbols.types.at(type_str);
    }
    // If it's not a public type maybe it's a private type
    if (private_symbols.types.find(type_str) != private_symbols.types.end()) {
        return private_symbols.types.at(type_str);
    }
    return std::nullopt;
}

static std::optional<std::shared_ptr<Type>> get_type_from_ptr_map(     //
    const std::unordered_map<std::string, std::shared_ptr<Type>> &map, //
    const ASTNode *node_ptr                                            //
) {
    for (const auto &[type_name, _type] : map) {
        std::shared_ptr<Type> type = _type;
        while (type->get_variation() == Type::Variation::ALIAS) {
            type = type->as<AliasType>()->type;
        }
        switch (type->get_variation()) {
            default:
                break;
            case Type::Variation::DATA:
                if (type->as<DataType>()->data_node == node_ptr) {
                    return type;
                }
                break;
            case Type::Variation::ENUM:
                if (type->as<EnumType>()->enum_node == node_ptr) {
                    return type;
                }
                break;
            case Type::Variation::ERROR_SET:
                if (type->as<ErrorSetType>()->error_node == node_ptr) {
                    return type;
                }
                break;
            case Type::Variation::FUNC:
                if (type->as<FuncType>()->func_node == node_ptr) {
                    return type;
                }
                break;
            case Type::Variation::INTERFACE:
                if (type->as<InterfaceType>()->interface_node == node_ptr) {
                    return type;
                }
                break;
            case Type::Variation::OBJECT:
                if (type->as<ObjectType>()->object_node == node_ptr) {
                    return type;
                }
                break;
            case Type::Variation::VARIANT: {
                const auto &var_or_list = type->as<VariantType>()->var_or_list;
                if (std::holds_alternative<VariantNode *const>(var_or_list)) {
                    if (std::get<VariantNode *const>(var_or_list) == node_ptr) {
                        return type;
                    }
                }
                break;
            }
        }
    }
    return std::nullopt;
}

static std::optional<std::shared_ptr<Type>> get_type_from_ptr_in_namespace( //
    const Namespace *name_space,                                            //
    const ASTNode *node_ptr,                                                //
    std::unordered_set<const Namespace *> &visited                          //
) {
    if (!name_space || !visited.insert(name_space).second) {
        return std::nullopt;
    }
    if (const auto &type = get_type_from_ptr_map(name_space->public_symbols.types, node_ptr)) {
        return type;
    }
    if (const auto &type = get_type_from_ptr_map(name_space->private_symbols.types, node_ptr)) {
        return type;
    }
    for (const auto &[alias, aliased_namespace] : name_space->public_symbols.aliased_imports) {
        if (const auto &type = get_type_from_ptr_in_namespace(aliased_namespace, node_ptr, visited)) {
            return type;
        }
    }
    return std::nullopt;
}

std::optional<std::shared_ptr<Type>> Namespace::get_type_from_ptr_local(const ASTNode *node_ptr) const {
    if (const auto &type = get_type_from_ptr_map(public_symbols.types, node_ptr)) {
        return type;
    }
    if (const auto &type = get_type_from_ptr_map(private_symbols.types, node_ptr)) {
        return type;
    }
    return std::nullopt;
}

std::optional<std::shared_ptr<Type>> Namespace::get_type_from_ptr(const ASTNode *node_ptr) const {
    // Node-types never are global types so the global type check can be skipped
    std::unordered_set<const Namespace *> visited;
    return get_type_from_ptr_in_namespace(this, node_ptr, visited);
}

std::optional<Namespace *> Namespace::get_namespace_from_alias(const std::string &alias) const {
    if (public_symbols.aliased_imports.find(alias) == public_symbols.aliased_imports.end()) {
        return std::nullopt;
    }
    return public_symbols.aliased_imports.at(alias);
}

std::vector<FunctionNode *> Namespace::get_functions_from_call_types( //
    const std::string &fn_name,                                       //
    const std::vector<std::shared_ptr<Type>> &arg_types,              //
    const bool is_aliased,                                            //
    const std::vector<std::shared_ptr<Type>> &cvl                     //
) const {
    std::vector<FunctionNode *> available_functions;

    // Collect all available functions from public and private symbols
    for (const auto &definition : public_symbols.definitions) {
        if (definition->get_variation() == DefinitionNode::Variation::FUNCTION) {
            available_functions.emplace_back(definition->as<FunctionNode>());
        }
    }
    if (!is_aliased) {
        for (const auto &[hash, fn_vec] : private_symbols.functions) {
            for (auto *fn : fn_vec) {
                available_functions.emplace_back(fn);
            }
        }
    }

    std::vector<FunctionNode *> found_functions;
    // Filter functions based on name, parameter count, and either on whether they are generic or on type compatibility otherwise
    for (auto *fn : available_functions) {
        // Check if function name matches
        if (fn->name != fn_name) {
            continue;
        }

        // Check if parameter count matches
        if (fn->parameters.size() != arg_types.size()) {
            continue;
        }

        // Add all generic functions whose counts match up exactly
        if (!cvl.empty()) {
            if (fn->cpl.size() != cvl.size()) {
                continue;
            }
            found_functions.emplace_back(fn);
            continue;
        }

        // Check if all argument types are compatible with parameter types
        bool all_params_match = true;
        for (size_t i = 0; i < arg_types.size(); i++) {
            std::shared_ptr<Type> &param_type = fn->parameters[i].type;
            if (param_type->get_variation() == Type::Variation::ALIAS) {
                param_type = param_type->as<AliasType>()->type;
            }
            const std::shared_ptr<Type> &arg_type = arg_types[i]->get_variation() == Type::Variation::ALIAS //
                ? arg_types[i]->as<AliasType>()->type                                                       //
                : arg_types[i];

            // Check if types are equal
            if (arg_type->equals(param_type)) {
                continue;
            }

            // Check if argument can be implicitly cast to parameter type
            const Analyzer::Castability::CastDirection castability = Analyzer::Castability::check_castability(arg_type, param_type);
            const std::string arg_type_str = arg_type->to_string();
            if (castability.kind != Analyzer::Castability::CastDirection::Kind::CAST_LHS_TO_RHS) {
                all_params_match = false;
                break;
            }
        }

        if (all_params_match) {
            found_functions.emplace_back(fn);
        }
    }
    if (!cvl.empty()) {
        if (found_functions.empty()) {
            return {};
        }
        if (found_functions.size() > 1) {
            // Unable to resolve generic if two functions have the same number of comptime parameters and "real" parameters
            // TODO: Make this an error at definition-side instead maybe?
            THROW_BASIC_ERR(ERR_PARSING);
            return {};
        }
        auto cvl_copy = cvl;
        const auto &specialized = Specializer::specialize_function(found_functions.front(), arg_types, cvl_copy);
        if (!specialized.has_value()) {
            THROW_ERR(                                                                                               //
                ErrFnSpecializationFailed, ERR_PARSING,                                                              //
                found_functions.front()->file_hash, found_functions.front()->get_pos(), found_functions.front()->cpl //
            );
            return {};
        }
        found_functions.front() = specialized.value();
    }
    return found_functions;
}
std::vector<const FunctionNode *> Namespace::get_functions_with_name( //
    const std::string &fn_name,                                       //
    const bool is_aliased,                                            //
    const bool exclude_core                                           //
) const {
    std::vector<const FunctionNode *> found_functions;

    // Collect all available functions from public and private symbols. Core module functions cannot be part of the public symbols of any
    // file, ever. They are always part of the private section of the file namespace
    for (const auto &definition : public_symbols.definitions) {
        if (definition->get_variation() == DefinitionNode::Variation::FUNCTION) {
            const FunctionNode *fn = definition->as<FunctionNode>();
            if (fn->name != fn_name) {
                continue;
            }
            found_functions.emplace_back(fn);
        }
    }
    if (!is_aliased) {
        for (const auto &[hash, fn_vec] : private_symbols.functions) {
            for (const auto *fn : fn_vec) {
                if (fn->name != fn_name) {
                    continue;
                }
                if (fn->visibility == FunctionNode::Visibility::CORE && exclude_core) {
                    continue;
                }
                found_functions.emplace_back(fn);
            }
        }
    }
    return found_functions;
}

std::optional<Namespace::TypeResult> Namespace::get_type(     //
    const token_slice &tokens,                                //
    const std::vector<DefinitionNode::ComptimeParameter> &cpl //
) {
    ASSERT(tokens.first != tokens.second);
    const size_t token_count = std::distance(tokens.first, tokens.second);
    std::string type_str = Lexer::to_string(tokens);
    // Check if the map already contains the given key
    if (const std::optional<std::shared_ptr<Type>> type = get_type_from_str(type_str)) {
        return TypeResult{.type = type.value(), .consumed_tokens = token_count};
    }
    // Create the type
    const auto &type = create_type(tokens, cpl);
    if (!type.has_value()) {
        return std::nullopt;
    }
    if (type.value().consumed_tokens == 0) {
        return type;
    }
    if (type.value().type->get_variation() == Type::Variation::COMPTIME) {
        return type.value();
    }
    // Re-create the string based on how many tokens were part of the creation. Since the type string now changed we need to call
    // `get_type_from_str` again to see if the type was already present in the map and then return that type instead
    type_str = Lexer::to_string(token_slice{tokens.first, tokens.first + type.value().consumed_tokens});
    if (const std::optional<std::shared_ptr<Type>> type_maybe = get_type_from_str(type_str)) {
        return TypeResult{.type = type_maybe.value(), .consumed_tokens = type.value().consumed_tokens};
    }
    if (contains_comptime(type.value().type)) {
        // Do not cache types containing comtpime types
        return type.value();
    }
    if (type.value().type->get_variation() == Type::Variation::UNKNOWN) {
        public_symbols.unknown_types[type_str] = type.value().type;
        return TypeResult{
            .type = public_symbols.unknown_types.at(type_str),
            .consumed_tokens = type.value().consumed_tokens,
        };
    }
    if (can_be_global(type.value().type)) {
        Type::add_type(type.value().type);
        return type.value();
    }
    // Key the entry by its resolved string rather than the source text. The same parameterized source (e.g. `Node[T]`) can resolve to
    // different concrete types depending on the active comptime list, so those instantiations must not overwrite each other
    public_symbols.types[type.value().type->to_string()] = type.value().type;
    return TypeResult{
        .type = public_symbols.types.at(type.value().type->to_string()),
        .consumed_tokens = type.value().consumed_tokens,
    };
}

bool Namespace::add_type(const std::shared_ptr<Type> &type) {
    if (is_generic_template(type)) {
        // Templates must never be published by name (see `is_generic_template`). They are only consumed in-place by definition nodes.
        return true;
    }
    // First we check if the type already exists in the global type map
    const std::string type_string = type->to_string();
    if (const auto global_type = Type::get_type_from_str(type_string)) {
        // Type already existed
        return false;
    }

    // Then check if the type contains any user-defined types. If not it will definitely be stored in the global type map
    if (can_be_global(type)) {
        std::unique_lock<std::shared_mutex> lock(Type::types_mutex);
        return Type::types.emplace(type->to_string(), type).second;
    }

    // If it contains user-defined types we check if it's already present in the public type section of this file and if it's not
    // contained yet we add it
    if (public_symbols.types.find(type_string) != public_symbols.types.end()) {
        return false;
    }

    // Add the type to the public section of the namespace
    public_symbols.types[type_string] = type;
    return true;
}

bool Namespace::resolve_type(std::shared_ptr<Type> &type) {
    switch (type->get_variation()) {
        default:
            // No need to resolve the other types since they cannot contain unknown types
            break;
        case Type::Variation::ALIAS: {
            auto *alias_type = type->as<AliasType>();
            type = alias_type->type;
            if (!resolve_type(type)) {
                return false;
            }
            break;
        }
        case Type::Variation::ARRAY: {
            auto *array_type = type->as<ArrayType>();
            if (!resolve_type(array_type->type)) {
                return false;
            }
            break;
        }
        case Type::Variation::FN: {
            auto *fn_type = type->as<FnType>();
            for (auto &[param_type, param_is_mutable] : fn_type->params) {
                if (!resolve_type(param_type)) {
                    return false;
                }
            }
            for (auto &return_type : fn_type->return_types) {
                if (!resolve_type(return_type)) {
                    return false;
                }
            }
            for (auto &error_type : fn_type->error_types) {
                if (!resolve_type(error_type)) {
                    return false;
                }
                if (error_type->to_string() != "anyerror" && error_type->get_variation() != Type::Variation::ERROR_SET) {
                    THROW_BASIC_ERR(ERR_PARSING);
                    return false;
                }
            }
            break;
        }
        case Type::Variation::GROUP: {
            auto *group_type = type->as<GroupType>();
            for (auto &elem_type : group_type->types) {
                if (!resolve_type(elem_type)) {
                    return false;
                }
            }
            break;
        }
        case Type::Variation::OPTIONAL: {
            auto *optional_type = type->as<OptionalType>();
            if (!resolve_type(optional_type->base_type)) {
                return false;
            }
            break;
        }
        case Type::Variation::POINTER: {
            auto *pointer_type = type->as<PointerType>();
            if (!resolve_type(pointer_type->base_type)) {
                return false;
            }
            break;
        }
        case Type::Variation::TUPLE: {
            auto *tuple_type = type->as<TupleType>();
            for (auto &elem_type : tuple_type->types) {
                if (!resolve_type(elem_type)) {
                    return false;
                }
            }
            break;
        }
        case Type::Variation::UNKNOWN: {
            const auto *unknown_type = type->as<UnknownType>();
            // Check if the type string contains dots (e.g., "rl.Color"), indicating an import alias chain
            const auto dot_pos = unknown_type->type_str.find('.');
            if (dot_pos != std::string::npos) {
                std::string remaining = unknown_type->type_str;
                Namespace *current_ns = this;
                std::optional<std::shared_ptr<Type>> resolved;
                size_t start = 0;
                while (start < remaining.size()) {
                    const auto next_dot = remaining.find('.', start);
                    const std::string segment = remaining.substr(start, next_dot - start);
                    if (next_dot == std::string::npos) {
                        // Last segment — look up as a type
                        if (current_ns != nullptr) {
                            resolved = current_ns->get_type_from_str(segment);
                        }
                        break;
                    }
                    // Intermediate segment — should be a namespace alias
                    if (current_ns != nullptr) {
                        auto next_alias = current_ns->get_namespace_from_alias(segment);
                        if (next_alias.has_value() && next_alias.value() != nullptr) {
                            current_ns = next_alias.value();
                        } else {
                            current_ns = nullptr;
                        }
                    }
                    start = next_dot + 1;
                }
                if (resolved.has_value()) {
                    type = resolved.value();
                    break;
                }
                THROW_BASIC_ERR(ERR_PARSING);
                return false;
            }
            auto type_maybe = get_type_from_str(unknown_type->type_str);
            if (!type_maybe.has_value()) {
                THROW_BASIC_ERR(ERR_PARSING);
                return false;
            }
            type = type_maybe.value();
            if (!resolve_type(type)) {
                return false;
            }
            break;
        }
        case Type::Variation::VARIANT: {
            const auto *variant_type = type->as<VariantType>();
            for (auto &[_, var_type] : variant_type->get_possible_types()) {
                if (!resolve_type(var_type)) {
                    return false;
                }
            }
            break;
        }
    }
    return true;
}

std::optional<Namespace::TypeResult> Namespace::create_type(  //
    const token_slice &tokens,                                //
    const std::vector<DefinitionNode::ComptimeParameter> &cpl //
) {
    const size_t token_count = std::distance(tokens.first, tokens.second);
    token_slice tokens_mut = tokens;
    // If the size of the token type list is 1, its definitely a simple type
    if (std::next(tokens_mut.first) == tokens_mut.second) {
        if (tokens_mut.first->token == TOK_TYPE_KEYWORD) {
            return TypeResult{.type = std::make_shared<TypeType>(), .consumed_tokens = 1};
        } else if (Matcher::token_match(tokens_mut.first->token, Matcher::type_prim)) {
            // Its definitely a primitive type, but all primitive types should have been created by default annyway, so this should not be
            // possible
            UNREACHABLE();
        } else if (Matcher::token_match(tokens_mut.first->token, Matcher::type_prim_vec)) {
            const std::string type_string(tokens_mut.first->lexme);
            // The last character should be a number
            const char width_char = type_string.back();
            ASSERT(width_char >= '0' && width_char <= '9');
            // Skip the last character (being the number) as well as the `x`, if the last character is an 'x'
            const bool ends_with_x = type_string.at(type_string.size() - 2) == 'x';
            const std::string type_str = type_string.substr(0, type_string.size() - (ends_with_x ? 2 : 1));
            const std::shared_ptr<Type> base_type = get_type_from_str(type_str).value();
            const unsigned int width = width_char - '0';
            return TypeResult{.type = std::make_shared<VectorType>(base_type, width), .consumed_tokens = 1};
        }
        if (tokens_mut.first->token == TOK_TYPE) {
            return TypeResult{.type = tokens_mut.first->type, .consumed_tokens = 1};
        }
        // Check if it's part of the cpl, if part of the cpl and the comptime parameter is of type `type` then this type is a comptime type
        const std::string type_string(tokens_mut.first->lexme);
        for (const auto &param : cpl) {
            if (param.type->get_variation() != Type::Variation::TYPE) {
                continue;
            }
            if (param.name != type_string) {
                continue;
            }
            if (param.applied_value.has_value()) {
                return TypeResult{.type = param.applied_value.value(), .consumed_tokens = 1};
            }
            return TypeResult{.type = std::make_shared<ComptimeType>(type_string), .consumed_tokens = 1};
        }
        // Its a data, object or any other type that only has one string as its descriptor, and this type has not been added yet. This means
        // that its an up until now unknown type. This should only happen in the definition phase.
        return TypeResult{.type = std::make_shared<UnknownType>(type_string), .consumed_tokens = 1};
    }
    if (std::prev(tokens_mut.second)->token == TOK_QUESTION) {
        // It's an optional type
        if (tokens_mut.first == std::prev(tokens_mut.second)) {
            // A single trailing ? which is not part of any other type, a ? cannot stand alone
            THROW_BASIC_ERR(ERR_PARSING);
            return std::nullopt;
        }
        // Everything to the left of the question mark is the base type of the optional
        const token_slice base_tokens{tokens_mut.first, std::prev(tokens_mut.second)};
        const std::optional<TypeResult> base_type = get_type(base_tokens, cpl);
        if (!base_type.has_value()) {
            THROW_BASIC_ERR(ERR_PARSING);
            return std::nullopt;
        }
        if (base_type.value().consumed_tokens == 0) {
            return base_type;
        }
        if (base_type.value().consumed_tokens != static_cast<size_t>(std::distance(base_tokens.first, base_tokens.second))) {
            THROW_BASIC_ERR(ERR_PARSING);
            return std::nullopt;
        }
        return TypeResult{.type = std::make_shared<OptionalType>(base_type.value().type), .consumed_tokens = token_count};
    } else if (std::prev(tokens_mut.second)->token == TOK_MULT) {
        // It's a pointer type
        if (tokens_mut.first == std::prev(tokens_mut.second)) {
            // A single * without anything before it, this should not be possible
            THROW_BASIC_ERR(ERR_PARSING);
            return std::nullopt;
        }
        // Everything to the left of the * is the base type of the pointer
        const token_slice base_tokens{tokens_mut.first, std::prev(tokens_mut.second)};
        const std::optional<TypeResult> base_type = get_type(base_tokens, cpl);
        if (!base_type.has_value()) {
            THROW_BASIC_ERR(ERR_PARSING);
            return std::nullopt;
        }
        if (base_type.value().consumed_tokens == 0) {
            return base_type;
        }
        if (base_type.value().consumed_tokens != static_cast<size_t>(std::distance(base_tokens.first, base_tokens.second))) {
            THROW_BASIC_ERR(ERR_PARSING);
            return std::nullopt;
        }
        return TypeResult{.type = std::make_shared<PointerType>(base_type.value().type), .consumed_tokens = token_count};
    }

    // If the type ends with a ], we need to check the "base type" to either detect it is a generic type or one of these tokens:
    //   - `variant`, `data`, `fn`
    // If not one of these tokens and if not an generic type, it's an array type, otherwise it's a CPL application
    if (std::prev(tokens_mut.second)->token != TOK_RIGHT_BRACKET) {
        // The type can not be parsed and does not exist yet
        token_list toks = Parser::clone_from_slice(tokens);
        THROW_BASIC_ERR(ERR_NOT_IMPLEMENTED_YET);
        return std::nullopt;
    }

    /// The tokens which are present in-between the trailing brackets. For generic or CPL types these should only be types
    /// themselves, for array types they only should contain the lengths
    token_slice bracket_tokens = {tokens_mut.second - 2, tokens_mut.second - 1};
    {
        size_t depth = 1;
        while (bracket_tokens.first != tokens_mut.first) {
            if (bracket_tokens.first->token == TOK_LEFT_BRACKET) {
                depth--;
                if (depth == 0) {
                    break;
                }
            } else if (bracket_tokens.first->token == TOK_RIGHT_BRACKET) {
                depth++;
            }
            bracket_tokens.first--;
        }
    }
    ASSERT(bracket_tokens.first->token == TOK_LEFT_BRACKET);
    tokens_mut.second = bracket_tokens.first;
    bracket_tokens.first++;

    // Check if this type is inline-defined variant, data or fn type, if not get the base type
    std::optional<std::shared_ptr<Type>> base_type;
    const size_t tokens_mut_len = std::distance(tokens_mut.first, tokens_mut.second);
    switch (tokens_mut.first->token) {
        case TOK_VARIANT: {
            if (tokens_mut_len > 1) {
                goto regular_type;
            }
            // Get all the possible types of the variant, but we need to check them all for uniqueness too
            std::vector<std::shared_ptr<Type>> possible_types;
            while (bracket_tokens.first != bracket_tokens.second) {
                if (bracket_tokens.first->token == TOK_COMMA) {
                    bracket_tokens.first++;
                }
                const std::optional<uint2> next_range = Matcher::get_next_match_range(bracket_tokens, Matcher::type);
                if (!next_range.has_value()) {
                    THROW_BASIC_ERR(ERR_PARSING);
                    return std::nullopt;
                }
                ASSERT(next_range.value().first == 0);
                const token_slice type_tokens = {bracket_tokens.first, bracket_tokens.first + next_range.value().second};
                bracket_tokens.first = type_tokens.second;
                const std::optional<TypeResult> type = get_type(type_tokens, cpl);
                if (!type.has_value()) {
                    THROW_BASIC_ERR(ERR_PARSING);
                    return std::nullopt;
                }
                if (type.value().consumed_tokens == 0) {
                    return type;
                }
                if (type.value().consumed_tokens != static_cast<size_t>(std::distance(type_tokens.first, type_tokens.second))) {
                    THROW_BASIC_ERR(ERR_PARSING);
                    return std::nullopt;
                }
                if (std::find(possible_types.begin(), possible_types.end(), type.value().type) != possible_types.end()) {
                    THROW_BASIC_ERR(ERR_PARSING);
                    return std::nullopt;
                }
                possible_types.emplace_back(type.value().type);
            }
            std::variant<VariantNode *const, std::vector<std::shared_ptr<Type>>> variant_type = possible_types;
            return TypeResult{.type = std::make_shared<VariantType>(variant_type, false), .consumed_tokens = token_count};
        }
        case TOK_DATA: {
            if (tokens_mut_len > 1) {
                goto regular_type;
            }
            // Get all sub-types balancedly
            std::vector<std::shared_ptr<Type>> subtypes;
            while (bracket_tokens.first != bracket_tokens.second) {
                if (bracket_tokens.first->token == TOK_COMMA) {
                    bracket_tokens.first++;
                }
                const std::optional<uint2> next_range = Matcher::get_next_match_range(bracket_tokens, Matcher::type);
                if (!next_range.has_value()) {
                    THROW_BASIC_ERR(ERR_PARSING);
                    return std::nullopt;
                }
                ASSERT(next_range.value().first == 0);
                const token_slice type_tokens = {bracket_tokens.first, bracket_tokens.first + next_range.value().second};
                bracket_tokens.first = type_tokens.second;
                const std::optional<TypeResult> type = get_type(type_tokens, cpl);
                if (!type.has_value()) {
                    THROW_BASIC_ERR(ERR_PARSING);
                    return std::nullopt;
                }
                if (type.value().consumed_tokens == 0) {
                    return type;
                }
                if (type.value().consumed_tokens != static_cast<size_t>(std::distance(type_tokens.first, type_tokens.second))) {
                    THROW_BASIC_ERR(ERR_PARSING);
                    return std::nullopt;
                }
                subtypes.emplace_back(type.value().type);
            }
            if (subtypes.empty()) {
                // Empty tuples are not allowed
                THROW_BASIC_ERR(ERR_PARSING);
                return std::nullopt;
            } else if (subtypes.size() == 1) {
                // Tuples of size 1 are not allowed
                THROW_BASIC_ERR(ERR_PARSING);
                return std::nullopt;
            }
            // Check if the tuple is the same type as a vector-type, such tuples are not allowed either
            const std::shared_ptr<Type> &first_type = subtypes.front();
            const std::string front_type_str = first_type->to_string();
            if (front_type_str == "bool" || front_type_str == "u8" || front_type_str == "i8" || front_type_str == "u16" ||
                front_type_str == "i16" || front_type_str == "u32" || front_type_str == "i32" || front_type_str == "u64" ||
                front_type_str == "i64" || front_type_str == "f32" || front_type_str == "f64") {
                const size_t subtypes_size = subtypes.size();
                if (subtypes_size == 2 || subtypes_size == 3 || subtypes_size == 4 || subtypes_size == 8) {
                    // Now check if all types are equal
                    bool all_types_same = true;
                    for (const auto &subtype : subtypes) {
                        if (!subtype->equals(first_type)) {
                            all_types_same = false;
                            break;
                        }
                    }
                    if (all_types_same) {
                        // Its a vector-type but defined as a tuple, which is not valid
                        const Hash &file_hash = Resolver::file_ids.at(bracket_tokens.first->file_id);
                        THROW_ERR(ErrTypeTupleVectorOverlap, ERR_PARSING, file_hash, tokens);
                        return std::nullopt;
                    }
                }
            }
            return TypeResult{.type = std::make_shared<TupleType>(subtypes), .consumed_tokens = token_count};
        }
        case TOK_FN: {
            if (tokens_mut_len > 1) {
                goto regular_type;
            }
            // We search for the arrow token. Everything to the left of it are the parameter types, everything to the right of it the return
            // types
            std::vector<std::pair<std::shared_ptr<Type>, bool>> params;
            std::vector<std::shared_ptr<Type>> return_types;
            std::vector<std::shared_ptr<Type>> error_types;
            const std::optional<uint2> param_range = Matcher::get_next_match_range(bracket_tokens, Matcher::until_arrow);
            token_slice param_tokens;
            token_slice return_tokens;
            token_slice *error_set_tokens = &return_tokens;
            if (param_range.has_value()) {
                param_tokens = token_slice{
                    bracket_tokens.first + param_range.value().first,
                    bracket_tokens.first + param_range.value().second - 1,
                };
                return_tokens = token_slice{bracket_tokens.first + param_range.value().second, bracket_tokens.second};
                ASSERT(std::prev(return_tokens.first)->token == TOK_ARROW);
                ASSERT(param_tokens.second->token == TOK_ARROW);
            } else {
                // There is no `->` token in the fn definiton, which means everything between the `[]` are paramters and the return type is
                // of type void, e.g. empty return_types
                param_tokens = bracket_tokens;
                return_tokens = {bracket_tokens.first, bracket_tokens.first};
                error_set_tokens = &param_tokens;
            }
            // Check if the return tokens end with a `}`, signifying that there are error sets defined in the fn type
            if (std::prev(error_set_tokens->second)->token == TOK_RIGHT_BRACE) {
                error_set_tokens->second -= 2;
                // Get all error types
                while (error_set_tokens->second->token != TOK_LEFT_BRACE) {
                    switch (error_set_tokens->second->token) {
                        default:
                            // Not allowed token inside of error set list
                            THROW_BASIC_ERR(ERR_PARSING);
                            return std::nullopt;
                        case TOK_COMMA:
                            break;
                        case TOK_IDENTIFIER: {
                            // Check if this identifier is an error set type and replace it with a type token
                            const auto type = file_node->file_namespace->get_type_from_str(std::string(error_set_tokens->second->lexme));
                            auto &tok = *error_set_tokens->second;
                            if (type.has_value()) {
                                tok = TokenContext(TOK_TYPE, tok.line, tok.column, tok.file_id, type.value());
                            } else {
                                const std::string type_string(tok.lexme);
                                std::shared_ptr<Type> unknown_type = std::make_shared<UnknownType>(type_string);
                                if (const auto &real_type = file_node->file_namespace->get_type_from_str(type_string)) {
                                    unknown_type = real_type.value();
                                }
                                tok = TokenContext(TOK_TYPE, tok.line, tok.column, tok.file_id, unknown_type);
                            }
                            [[fallthrough]];
                        }
                        case TOK_TYPE:
                            if (error_set_tokens->second->type->get_variation() != Type::Variation::ERROR_SET &&
                                error_set_tokens->second->type->get_variation() != Type::Variation::UNKNOWN) {
                                // Type in error set list is not an error set type
                                THROW_BASIC_ERR(ERR_PARSING);
                                return std::nullopt;
                            }
                            error_types.emplace_back(error_set_tokens->second->type);
                            break;
                    }
                    error_set_tokens->second--;
                }
            }
            error_types.emplace_back(Type::get_primitive_type("anyerror"));
            // Reverse the error types to keep the definition ordering intact
            std::reverse(error_types.begin(), error_types.end());
            // Check if the "param types" is just a `()`, signifying empty parameter list, skip them if that's the case
            if (std::distance(param_tokens.first, param_tokens.second) != 2 //
                || param_tokens.first->token != TOK_LEFT_PAREN              //
                || std::next(param_tokens.first)->token != TOK_RIGHT_PAREN  //
            ) {
                while (param_tokens.first != param_tokens.second) {
                    if (param_tokens.first->token == TOK_COMMA) {
                        param_tokens.first++;
                    }
                    const bool is_mutable = param_tokens.first->token == TOK_MUT;
                    if (is_mutable || param_tokens.first->token == TOK_CONST) {
                        param_tokens.first++;
                    }
                    const std::optional<uint2> next_range = Matcher::get_next_match_range(param_tokens, Matcher::type);
                    if (!next_range.has_value()) {
                        THROW_BASIC_ERR(ERR_PARSING);
                        return std::nullopt;
                    }
                    ASSERT(next_range.value().first == 0);
                    const token_slice type_tokens = {param_tokens.first, param_tokens.first + next_range.value().second};
                    const std::optional<TypeResult> type = get_type(type_tokens, cpl);
                    if (!type.has_value()) {
                        THROW_BASIC_ERR(ERR_PARSING);
                        return std::nullopt;
                    }
                    if (type.value().consumed_tokens == 0) {
                        return type;
                    }
                    if (type.value().consumed_tokens != static_cast<size_t>(std::distance(type_tokens.first, type_tokens.second))) {
                        THROW_BASIC_ERR(ERR_PARSING);
                        return std::nullopt;
                    }
                    params.emplace_back(type.value().type, is_mutable);
                    param_tokens.first = type_tokens.second;
                }
            }
            while (return_tokens.first != return_tokens.second) {
                if (return_tokens.first->token == TOK_COMMA) {
                    return_tokens.first++;
                }
                const std::optional<uint2> next_range = Matcher::get_next_match_range(return_tokens, Matcher::type);
                if (!next_range.has_value()) {
                    THROW_BASIC_ERR(ERR_PARSING);
                    return std::nullopt;
                }
                ASSERT(next_range.value().first == 0);
                const token_slice type_tokens = {return_tokens.first, return_tokens.first + next_range.value().second};
                const std::optional<TypeResult> type = get_type(type_tokens, cpl);
                if (!type.has_value()) {
                    THROW_BASIC_ERR(ERR_PARSING);
                    return std::nullopt;
                }
                if (type.value().consumed_tokens == 0) {
                    return type;
                }
                if (type.value().consumed_tokens != static_cast<size_t>(std::distance(type_tokens.first, type_tokens.second))) {
                    THROW_BASIC_ERR(ERR_PARSING);
                    return std::nullopt;
                }
                return_types.emplace_back(type.value().type);
                return_tokens.first = type_tokens.second;
            }
            if (return_types.size() == 1 && return_types.front()->to_string() == "void") {
                return_types.clear();
            }
            return TypeResult{.type = std::make_shared<FnType>(params, return_types, error_types), .consumed_tokens = token_count};
        }
        default: {
        regular_type:
            const std::optional<TypeResult> type = get_type(tokens_mut, cpl);
            if (!type.has_value()) {
                THROW_BASIC_ERR(ERR_PARSING);
                return std::nullopt;
            }
            if (type.value().consumed_tokens == 0) {
                return type;
            }
            if (type.value().consumed_tokens != static_cast<size_t>(std::distance(tokens_mut.first, tokens_mut.second))) {
                THROW_BASIC_ERR(ERR_PARSING);
                return std::nullopt;
            }
            base_type = type.value().type;
            break;
        }
    }
    ASSERT(base_type.has_value());
    std::vector<std::shared_ptr<Type>> cvl;
    for (auto it = bracket_tokens.first; it != bracket_tokens.second;) {
        if (it->token == TOK_COMMA) {
            it++;
        }
        const std::optional<uint2> next_range = Matcher::get_next_match_range(token_slice{it, bracket_tokens.second}, Matcher::type);
        if (!next_range.has_value()) {
            cvl.clear();
            break;
        }
        if (next_range.value().first != 0) {
            cvl.clear();
            break;
        }
        const token_slice type_tokens = {it, it + next_range.value().second};
        it = type_tokens.second;
        const std::optional<TypeResult> type = get_type(type_tokens, cpl);
        if (!type.has_value()) {
            cvl.clear();
            break;
        }
        if (type.value().consumed_tokens == 0) {
            return type;
        }
        if (type.value().type->get_variation() == Type::Variation::UNKNOWN) {
            cvl.clear();
            break;
        }
        if (type.value().consumed_tokens != static_cast<size_t>(std::distance(type_tokens.first, type_tokens.second))) {
            cvl.clear();
            break;
        }
        cvl.emplace_back(type.value().type);
    }

    if (base_type.value()->get_variation() == Type::Variation::UNKNOWN) {
        const std::string &function_name = base_type.value()->as<UnknownType>()->type_str;
        const auto functions = file_node->file_namespace->get_functions_with_name(function_name, false, false);
        if (!functions.empty()) {
            return TypeResult{.type = nullptr, .consumed_tokens = 0};
        }
    }

    // We only try to specialize if the type list is non-empty
    if (!cvl.empty()) {
        const std::optional<std::shared_ptr<Type>> specialized = Specializer::specialize( //
            file_node->file_namespace.get(), base_type.value(), cvl                       //
        );
        if (!specialized.has_value()) {
            // Specialization failed
            THROW_BASIC_ERR(ERR_PARSING);
            return std::nullopt;
        }
        return TypeResult{.type = specialized.value(), .consumed_tokens = token_count};
    }

    std::vector<size_t> sizes;
    size_t dimensionality = 1;
    while (bracket_tokens.first != bracket_tokens.second) {
        switch (bracket_tokens.first->token) {
            default:
                // Unknown token, just return base type as this does not seem to be an array type
                return TypeResult{.type = base_type.value(), .consumed_tokens = tokens_mut_len};
            case TOK_COMMA:
                dimensionality++;
                break;
            case TOK_INT_VALUE:
                sizes.emplace_back(std::stoull(std::string(bracket_tokens.first->lexme)));
                break;
        }
        bracket_tokens.first++;
    }
    if (sizes.size() == dimensionality) {
        return TypeResult{
            .type = std::make_shared<ArrayType>(dimensionality, base_type.value(), sizes),
            .consumed_tokens = token_count,
        };
    } else {
        return TypeResult{
            .type = std::make_shared<ArrayType>(dimensionality, base_type.value(), std::nullopt),
            .consumed_tokens = token_count,
        };
    }
}

bool Namespace::can_be_global(const std::shared_ptr<Type> &type) {
    switch (type->get_variation()) {
        case Type::Variation::ALIAS: {
            return can_be_global(type->as<AliasType>()->type);
        }
        case Type::Variation::ARRAY: {
            const auto *array_type = type->as<ArrayType>();
            return can_be_global(array_type->type);
        }
        case Type::Variation::COMPTIME:
            return false;
        case Type::Variation::DATA:
            // Data is always user-defined
            return false;
        case Type::Variation::ENUM:
            // Enums are always user-defined
            return false;
        case Type::Variation::ERROR_SET:
            // Error Sets are always user-defined
            return false;
        case Type::Variation::FUNC:
            // Func components are always user-defined
            return false;
        case Type::Variation::FN: {
            const auto *fn_type = type->as<FnType>();
            for (const auto &param : fn_type->params) {
                if (!can_be_global(param.first)) {
                    return false;
                }
            }
            for (const auto &ret : fn_type->return_types) {
                if (!can_be_global(ret)) {
                    return false;
                }
            }
            for (const auto &err : fn_type->error_types) {
                if (!can_be_global(err)) {
                    return false;
                }
            }
            return true;
        }
        case Type::Variation::GENERIC:
            return false;
        case Type::Variation::GROUP: {
            const auto *group_type = type->as<GroupType>();
            for (const auto &elem_type : group_type->types) {
                if (!can_be_global(elem_type)) {
                    return false;
                }
            }
            return true;
        }
        case Type::Variation::INTERFACE:
            // Interfaces are always user-defined
            return false;
        case Type::Variation::OBJECT:
            // Objects are always user-defined
            return false;
        case Type::Variation::OPAQUE:
            // Opaque types are user-defined if they are named
            return !type->as<OpaqueType>()->name.has_value();
        case Type::Variation::OPTIONAL: {
            const auto *optional_type = type->as<OptionalType>();
            return can_be_global(optional_type->base_type);
        }
        case Type::Variation::POINTER: {
            const auto *pointer_type = type->as<PointerType>();
            return can_be_global(pointer_type->base_type);
        }
        case Type::Variation::PRIMITIVE:
            return true;
        case Type::Variation::RANGE:
            return true;
        case Type::Variation::TUPLE: {
            const auto *tuple_type = type->as<TupleType>();
            for (const auto &elem_type : tuple_type->types) {
                if (!can_be_global(elem_type)) {
                    return false;
                }
            }
            return true;
        }
        case Type::Variation::TYPE:
            return true;
        case Type::Variation::UNKNOWN:
            return false;
        case Type::Variation::VARIANT: {
            const auto *variant_type = type->as<VariantType>();
            if (std::holds_alternative<VariantNode *const>(variant_type->var_or_list)) {
                // User-defined variants can never be global
                return false;
            } else {
                const auto &type_list = std::get<std::vector<std::shared_ptr<Type>>>(variant_type->var_or_list);
                for (const auto &possible_type : type_list) {
                    if (!can_be_global(possible_type)) {
                        return false;
                    }
                }
                return true;
            }
        }
        case Type::Variation::VECTOR:
            return true;
    }
    UNREACHABLE();
}

std::optional<FunctionNode *> Namespace::find_core_function( //
    const std::string &module_name,                          //
    const std::string &fn_name,                              //
    const std::vector<std::shared_ptr<Type>> &arg_types      //
) const {
    auto &functions_map = private_symbols.functions;
    const Hash module_hash(module_name);
    if (functions_map.find(module_hash) == functions_map.end()) {
        THROW_BASIC_ERR(ERR_PARSING);
        return std::nullopt;
    }
    std::vector<FunctionNode *> functions = functions_map.at(module_hash);
    for (auto &fn : functions) {
        if (fn->name != fn_name) {
            continue;
        }
        if (fn->parameters.size() != arg_types.size()) {
            continue;
        }
        bool match = true;
        for (size_t i = 0; i < arg_types.size(); i++) {
            if (!fn->parameters[i].type->equals(arg_types[i])) {
                match = false;
                break;
            }
        }
        if (match) {
            return fn;
        }
    }
    return std::nullopt;
}

std::optional<DefinitionNode *> Namespace::get_definition_from_name(const std::string &name) const {
    const auto existing = get_type_from_str(name);
    if (!existing.has_value()) {
        return std::nullopt;
    }
    switch (existing.value()->get_variation()) {
        default:
            return std::nullopt;
        case Type::Variation::DATA: {
            return existing.value()->as<DataType>()->data_node;
        }
        case Type::Variation::ENUM: {
            return existing.value()->as<EnumType>()->enum_node;
        }
        case Type::Variation::ERROR_SET: {
            return existing.value()->as<ErrorSetType>()->error_node;
        }
        case Type::Variation::FUNC: {
            return existing.value()->as<FuncType>()->func_node;
        }
        case Type::Variation::INTERFACE: {
            return existing.value()->as<InterfaceType>()->interface_node;
        }
        case Type::Variation::OBJECT: {
            return existing.value()->as<ObjectType>()->object_node;
        }
        case Type::Variation::VARIANT: {
            return std::get<VariantNode *const>(existing.value()->as<VariantType>()->var_or_list);
        }
    }
}

bool Namespace::is_generic_template(const std::shared_ptr<Type> &type) {
    if (type->get_variation() != Type::Variation::GENERIC) {
        return false;
    }
    for (const auto &cvl_arg : type->as<GenericType>()->cvl) {
        if (contains_comptime(cvl_arg)) {
            return true;
        }
    }
    return false;
}

bool Namespace::contains_comptime(const std::shared_ptr<Type> &type) {
    switch (type->get_variation()) {
        default:
            return false;
        case Type::Variation::COMPTIME:
            return true;
        case Type::Variation::ALIAS:
            return contains_comptime(type->as<AliasType>()->type);
        case Type::Variation::ARRAY:
            return contains_comptime(type->as<ArrayType>()->type);
        case Type::Variation::FN: {
            const auto *const fn_type = type->as<FnType>();
            for (const auto &[param_type, _] : fn_type->params) {
                if (contains_comptime(param_type)) {
                    return true;
                }
            }
            for (const auto &return_type : fn_type->return_types) {
                if (contains_comptime(return_type)) {
                    return true;
                }
            }
            for (const auto &error_type : fn_type->error_types) {
                if (contains_comptime(error_type)) {
                    return true;
                }
            }
            return false;
        }
        case Type::Variation::GROUP: {
            for (const auto &elem_type : type->as<GroupType>()->types) {
                if (contains_comptime(elem_type)) {
                    return true;
                }
            }
            return false;
        }
        case Type::Variation::TUPLE: {
            for (const auto &elem_type : type->as<TupleType>()->types) {
                if (contains_comptime(elem_type)) {
                    return true;
                }
            }
            return false;
        }
        case Type::Variation::OPTIONAL:
            return contains_comptime(type->as<OptionalType>()->base_type);
        case Type::Variation::POINTER:
            return contains_comptime(type->as<PointerType>()->base_type);
        case Type::Variation::GENERIC: {
            for (const auto &cvl_arg : type->as<GenericType>()->cvl) {
                if (contains_comptime(cvl_arg)) {
                    return true;
                }
            }
            return false;
        }
        case Type::Variation::VARIANT: {
            const auto *const variant = type->as<VariantType>();
            if (std::holds_alternative<VariantNode *const>(variant->var_or_list)) {
                return false;
            }
            for (const auto &possible_type : std::get<std::vector<std::shared_ptr<Type>>>(variant->var_or_list)) {
                if (contains_comptime(possible_type)) {
                    return true;
                }
            }
            return false;
        }
    }
}
