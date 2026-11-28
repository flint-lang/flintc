#include "parser/parser.hpp"

#include "debug.hpp"
#include "globals.hpp"
#include "lexer/builtins.hpp"
#include "lexer/lexer.hpp"
#include "lexer/token.hpp"
#include "linearizer/linearizer.hpp"
#include "matcher/def_trie.hpp"
#include "matcher/expr_trie.hpp"
#include "matcher/scoped_stmt_trie.hpp"
#include "matcher/stmt_trie.hpp"
#include "package.hpp"
#include "parser/type/array_type.hpp"
#include "parser/type/comptime_type.hpp"
#include "parser/type/data_type.hpp"
#include "parser/type/enum_type.hpp"
#include "parser/type/error_set_type.hpp"
#include "parser/type/func_type.hpp"
#include "parser/type/interface_type.hpp"
#include "parser/type/object_type.hpp"
#include "parser/type/type_type.hpp"
#include "parser/type/unknown_type.hpp"
#include "parser/type/variant_type.hpp"
#include "persistent_thread_pool.hpp"
#include "profiler.hpp"

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>

std::vector<Parser> Parser::instances;
std::vector<Parser> Parser::core_instances;

std::filesystem::path Parser::get_flint_root_path() {
#ifdef _WIN32
    return std::filesystem::path(std::getenv("LOCALAPPDATA")) / "Flint";
#else
    const char *xdg_data_home = std::getenv("XDG_DATA_HOME");
    std::filesystem::path data_path;
    if (xdg_data_home != NULL) {
        data_path = std::filesystem::path(xdg_data_home) / "flint";
    } else {
        const char *home = std::getenv("HOME");
        ASSERT(home != NULL);
        data_path = std::filesystem::path(home) / ".local" / "share" / "flint";
    }
    return data_path;
#endif
}

std::filesystem::path Parser::get_core_doc_path() {
    return get_flint_root_path() / "bundles" / "active" / "Core";
}

std::filesystem::path Parser::get_target_path() {
    return get_flint_root_path() / "targets" / target_triple();
}

std::filesystem::path Parser::get_flintc_cache_path() {
#ifdef _WIN32
    std::filesystem::path cache_path = get_flint_root_path() / "cache" / "flintc";
#else
    const char *xdg_cache_home = std::getenv("XDG_CACHE_HOME");
    std::filesystem::path cache_path;
    if (xdg_cache_home != NULL) {
        cache_path = std::filesystem::path(xdg_cache_home) / "flint" / "flintc";
    } else {
        const char *home = std::getenv("HOME");
        ASSERT(home != NULL);
        cache_path = std::filesystem::path(home) / ".cache" / "flint" / "flintc";
    }
#endif
    cache_path = cache_path / target_triple();
    // Check if the cache path exists, if not create directories, like `mkdir -p`
    try {
        if (!std::filesystem::exists(cache_path)) {
            std::filesystem::create_directories(cache_path);
        }
        return cache_path;
    } catch (const std::filesystem::filesystem_error &e) {
        std::cerr << "Error: Could not create cache path: '" << cache_path.string() << "'" << std::endl;
        return std::filesystem::path();
    }
}

bool Parser::init_core_modules() {
    PROFILE_SCOPE("Parser::init_core_modules");
    core_root_namespace = std::make_unique<Namespace>(std::string("Core"));
    Resolver::namespace_map[core_root_namespace->namespace_hash] = core_root_namespace.get();

    const std::filesystem::path core_doc_path = get_core_doc_path();
    if (std::filesystem::exists(core_doc_path)) {
        for (const auto &core_file : std::filesystem::directory_iterator(core_doc_path)) {
            ASSERT(!core_file.is_directory());
            const std::filesystem::path core_file_path = core_file.path();
            const std::string file_name = core_file_path.filename().string();
            ASSERT(file_name.size() > 3 && file_name.substr(file_name.size() - 3) == ".ft");
            const std::string module_name = file_name.substr(0, file_name.size() - 3);

            core_instances.push_back(Parser(core_file_path));
            Parser &parser = core_instances.back();
            std::optional<FileNode *> file = parser.parse();
            if (!file.has_value()) {
                std::cerr << RED << "Error" << DEFAULT << ": Failed to parse Core file " << YELLOW << module_name << DEFAULT << std::endl;
                return false;
            }

            ASSERT(core_module_files.find(module_name) == core_module_files.end());
            core_module_files[module_name] = std::move(parser.file_node_ptr);
            FileNode *const core_file_node = core_module_files.at(module_name).get();

            Namespace *const core_namespace = core_file_node->file_namespace.get();
            const Hash old_hash = core_namespace->namespace_hash;
            const Hash new_hash(module_name);
            core_namespace->namespace_hash = new_hash;
            Resolver::namespace_map[core_namespace->namespace_hash] = core_namespace;
            core_root_namespace->public_symbols.aliased_imports[module_name] = core_namespace;

            // Fix up hashes and various little bits and pieces of all types
            for (auto &definition : core_namespace->public_symbols.definitions) {
                definition->file_hash = new_hash;
                switch (definition->get_variation()) {
                    default:
                        break;
                    case DefinitionNode::Variation::ERROR: {
                        auto *const err = definition->as<ErrorNode>();
                        err->error_id = new_hash.get_type_id_from_str(err->name);
                        break;
                    }
                    case DefinitionNode::Variation::FUNCTION: {
                        auto *const function = definition->as<FunctionNode>();
                        function->visibility = FunctionNode::Visibility::CORE;
                        break;
                    }
                }
            }

            Resolver::namespace_map.erase(old_hash);
            Resolver::namespace_map[new_hash] = core_namespace;
        }
        return true;
    }
    // Core docs are not installed, fall back to old internal core module "parsing"
    for (const auto &[module_name_view, overload_list] : core_module_functions) {
        const std::string module_name(module_name_view);
        ASSERT(core_module_files.find(module_name) == core_module_files.end());
        core_module_files[module_name] = std::make_unique<FileNode>();
        FileNode *const core_file_node = core_module_files.at(module_name).get();
        core_file_node->file_namespace = std::make_unique<Namespace>(module_name);
        core_file_node->file_name = "Core." + module_name + ".ft";
        Namespace *const core_namespace = core_file_node->file_namespace.get();
        core_namespace->file_node = core_file_node;
        Resolver::namespace_map[core_namespace->namespace_hash] = core_namespace;
        core_root_namespace->public_symbols.aliased_imports[module_name] = core_namespace;
        auto &types = core_namespace->public_symbols.types;
        // First go through all types the core module defines and add them to the namespace
        // - Add all error set types
        if (core_module_error_sets.find(module_name) != core_module_error_sets.end()) {
            for (const auto &error_set_type : core_module_error_sets.at(module_name)) {
                const std::string error_set_name(std::get<0>(error_set_type));
                ASSERT(types.find(error_set_name) == types.end());
                const std::string error_set_parent_name(std::get<1>(error_set_type));
                std::vector<std::string> values;
                std::vector<std::string> default_messages;
                for (const auto &[value, msg] : std::get<2>(error_set_type)) {
                    values.emplace_back(value);
                    default_messages.emplace_back(msg);
                }
                std::unique_ptr<DefinitionNode> error_set = std::make_unique<ErrorNode>(                                     //
                    core_namespace->namespace_hash, 0, 0, 0, error_set_name, error_set_parent_name, values, default_messages //
                );
                core_namespace->public_symbols.definitions.emplace_back(std::move(error_set));
                ErrorNode *const err_ptr = core_namespace->public_symbols.definitions.back()->as<ErrorNode>();
                types[error_set_name] = std::make_shared<ErrorSetType>(err_ptr);
            }
        }
        // - Add all enum types
        if (core_module_enum_types.find(module_name) != core_module_enum_types.end()) {
            for (const auto &[enum_name_view, enum_values] : core_module_enum_types.at(module_name)) {
                const std::string enum_name(enum_name_view);
                ASSERT(types.find(enum_name) == types.end());
                std::vector<std::pair<std::string, unsigned int>> values;
                for (const auto &[enum_tag, enum_value] : enum_values) {
                    values.emplace_back(enum_tag, enum_value);
                }
                std::unique_ptr<DefinitionNode> enum_node = std::make_unique<EnumNode>( //
                    core_namespace->namespace_hash, 0, 0, 0, enum_name, values          //
                );
                core_namespace->public_symbols.definitions.emplace_back(std::move(enum_node));
                EnumNode *const enum_ptr = core_namespace->public_symbols.definitions.back()->as<EnumNode>();
                types[enum_name] = std::make_shared<EnumType>(enum_ptr);
            }
        }
        // - Add all data types
        if (core_module_data_types.find(module_name) != core_module_data_types.end()) {
            for (const auto &data_type : core_module_data_types.at(module_name)) {
                const std::string data_type_name(std::get<0>(data_type));
                ASSERT(types.find(data_type_name) == types.end());
                const auto &field_pairs = std::get<1>(data_type);
                std::vector<DataNode::Field> fields;
                for (const auto &[field_type_view, field_name_view] : field_pairs) {
                    std::optional<std::shared_ptr<Type>> field_type = core_namespace->get_type_from_str(std::string(field_type_view));
                    ASSERT(field_type.has_value());
                    fields.emplace_back(DataNode::Field{
                        .name = std::string(field_name_view),
                        .type = field_type.value(),
                        .initializer_tokens = std::nullopt,
                        .initializer = std::nullopt,
                    });
                }
                const std::vector<DefinitionNode::ComptimeParameter> cpl;
                std::unique_ptr<DefinitionNode> data = std::make_unique<DataNode>( //
                    core_namespace->namespace_hash, 0, 0, 0,                       //
                    false, false, data_type_name, cpl, fields                      //
                );
                core_namespace->public_symbols.definitions.emplace_back(std::move(data));
                DataNode *const data_ptr = core_namespace->public_symbols.definitions.back()->as<DataNode>();
                types[data_type_name] = std::make_shared<DataType>(data_ptr);
            }
        }

        // Then create and add all function definitions to the public definition list of the namespace
        for (const auto &[function_name_view, overloads] : overload_list) {
            const std::string function_name(function_name_view);
            for (const auto &overload : overloads) {
                const auto &parameters_str = std::get<0>(overload);
                std::vector<FunctionNode::Parameter> parameters;
                for (const auto &[param_type_view, param_name_view] : parameters_str) {
                    const std::string param_type_str(param_type_view);
                    const std::string param_name_str(param_name_view);
                    const std::shared_ptr<Type> param_type = core_namespace->get_type_from_str(param_type_str).value();
                    parameters.emplace_back(FunctionNode::Parameter{
                        .type = param_type,
                        .name = param_name_str,
                        .is_mutable = false,
                        .pos = PosTriple{0, 0, 0},
                    });
                }

                const auto &return_types_str = std::get<1>(overload);
                std::vector<std::shared_ptr<Type>> return_types;
                for (const auto &return_view : return_types_str) {
                    const std::string return_str(return_view);
                    const std::shared_ptr<Type> return_type = core_namespace->get_type_from_str(return_str).value();
                    return_types.emplace_back(return_type);
                }

                const auto &error_types_str = std::get<2>(overload);
                std::vector<std::shared_ptr<Type>> error_types{Type::get_primitive_type("anyerror")};
                for (const auto &error_view : error_types_str) {
                    const std::string error_str(error_view);
                    const std::shared_ptr<Type> error_type = core_namespace->get_type_from_str(error_str).value();
                    error_types.emplace_back(error_type);
                }

                std::optional<std::shared_ptr<Scope>> scope = std::nullopt;
                const std::vector<DefinitionNode::ComptimeParameter> cpl;
                std::unique_ptr<DefinitionNode> function = std::make_unique<FunctionNode>(  //
                    core_namespace->namespace_hash, 0, 0, 0, std::vector<AnnotationNode>{}, //
                    false, FunctionNode::Visibility::CORE, function_name, cpl,              //
                    parameters, return_types, error_types, scope, std::nullopt              //
                );
                core_namespace->public_symbols.definitions.emplace_back(std::move(function));
            }
        }

        // Then create and add all generic function definitions. These functions are not implemented in Flint and are never specialized
        if (core_module_generic_functions.find(module_name) != core_module_generic_functions.end()) {
            for (const auto &[function_name_view, generic_function_overloads] : core_module_generic_functions.at(module_name)) {
                const std::string function_name(function_name_view);
                for (const auto &generic_function : generic_function_overloads) {
                    // All generic core module functions get `anyerror` as their error type
                    std::vector<std::shared_ptr<Type>> error_types{Type::get_primitive_type("anyerror")};
                    std::vector<DefinitionNode::ComptimeParameter> cpl;
                    for (const auto &[comptime_type_view, comptime_name_view] : generic_function.comptime_parameters) {
                        const std::string comptime_type_str(comptime_type_view);
                        ASSERT(comptime_type_str == "type");
                        const std::string comptime_name_str(comptime_name_view);
                        cpl.emplace_back(DefinitionNode::ComptimeParameter{
                            .type = std::make_shared<TypeType>(),
                            .name = comptime_name_str,
                            .applied_value = std::nullopt,
                        });
                    }
                    std::vector<FunctionNode::Parameter> parameters;
                    for (const auto &[param_type_view, param_name_view, param_is_mutable] : generic_function.parameters) {
                        const std::string param_type_str(param_type_view);
                        const std::string param_name_str(param_name_view);
                        // Comptime types need to be specialized manually. But since there only exist a fixed number of generic core module
                        // functions, this should not be a problem. This check just needs to be extended in the future if new generic
                        // functions are added
                        std::shared_ptr<Type> param_type;
                        if (param_type_str == "T") {
                            param_type = std::make_shared<ComptimeType>("T");
                        } else if (param_type_str == "T[]") {
                            param_type = std::make_shared<ArrayType>(1, std::make_shared<ComptimeType>("T"), std::nullopt);
                        } else {
                            param_type = core_namespace->get_type_from_str(param_type_str).value();
                        }
                        parameters.emplace_back(FunctionNode::Parameter{
                            .type = param_type,
                            .name = param_name_str,
                            .is_mutable = param_is_mutable,
                            .pos = PosTriple{0, 0, 0},
                        });
                    }
                    std::vector<std::shared_ptr<Type>> return_types;
                    for (const auto &return_type_view : generic_function.returns) {
                        const std::string return_type_str(return_type_view);
                        std::shared_ptr<Type> return_type;
                        if (return_type_str == "T?") {
                            return_type = std::make_shared<OptionalType>(std::make_shared<ComptimeType>("T"));
                        } else {
                            return_type = core_namespace->get_type_from_str(return_type_str).value();
                        }
                        return_types.emplace_back(return_type);
                    }
                    std::optional<std::shared_ptr<Scope>> scope = std::nullopt;
                    std::unique_ptr<DefinitionNode> function = std::make_unique<FunctionNode>(  //
                        core_namespace->namespace_hash, 0, 0, 0, std::vector<AnnotationNode>{}, //
                        false, FunctionNode::Visibility::CORE, function_name, cpl,              //
                        parameters, return_types, error_types, scope, std::nullopt              //
                    );
                    core_namespace->public_symbols.definitions.emplace_back(std::move(function));
                }
            }
        }
    }
    return true;
}

std::optional<Parser *> Parser::create(const std::filesystem::path &file) {
    try {
        instances.emplace_back(Parser(file));
        return &instances.back();
    } catch ([[maybe_unused]] const std::exception &e) { return std::nullopt; }
}

Parser *Parser::create(const std::filesystem::path &file, const std::string &file_content) {
    PROFILE_CUMULATIVE("Parser::create");
    instances.emplace_back(Parser(file, file_content));
    return &instances.back();
}

std::optional<FileNode *> Parser::parse() {
    PROFILE_SCOPE("Parse file '" + file.filename().string() + "'");
    file_node_ptr = std::make_unique<FileNode>(file);
    {
        std::lock_guard<std::shared_mutex> lock(Resolver::namespace_map_mutex);
        ASSERT(Resolver::namespace_map.find(file_node_ptr->file_namespace->namespace_hash) == Resolver::namespace_map.end());
        Resolver::namespace_map.emplace(file_node_ptr->file_namespace->namespace_hash, file_node_ptr->file_namespace.get());
    }
    file_node_ptr->file_namespace->file_node = file_node_ptr.get();
    add_implicit_alias_imports();
    Lexer lexer(file, *source_code.get());
    file_node_ptr->tokens = lexer.scan();
    if (file_node_ptr->tokens.empty()) {
        return std::nullopt;
    }
    source_code_lines = lexer.lines;
    if (DEBUG_MODE && PRINT_LINES) {
        std::cout << YELLOW << "[Debug Info] Print lines of file '" << file_name << "'" << DEFAULT << std::endl;
        unsigned int line_idx = 1;
        const size_t last_line_width = std::to_string(source_code_lines.size()).size();
        for (const auto &line : source_code_lines) {
            std::cout << std::left << std::setw(last_line_width) << std::to_string(line_idx) << " | " << std::string(line.second);
            line_idx++;
        }
        std::cout << std::endl;
    }
    if (PRINT_TOKENS) {
        const token_slice token_slice{file_node_ptr->tokens.begin(), file_node_ptr->tokens.end()};
        Debug::print_token_context_vector(token_slice, file_name);
    }
    std::optional<std::vector<Line>> lines = Linearizer::linearize(file_hash, file_node_ptr->tokens);
    if (!lines.has_value()) {
        return std::nullopt;
    }
    // Consume all tokens and convert them to nodes
    Line::update_tokens(lines.value(), file_node_ptr->tokens.begin());
    bool had_failure = false;
    while (!lines.value().empty()) {
        if (!add_next_main_node(lines.value())) {
            had_failure = true;
        }
    }
    if (had_failure) {
        return std::nullopt;
    }
    return file_node_ptr.get();
}

std::optional<std::shared_ptr<DepNode>> Parser::parse_program( //
    const std::filesystem::path &path,                         //
    const bool is_test,                                        //
    const bool parse_parallel,                                 //
    const std::optional<std::string> &libname                  //
) {
    Profiler::start_task("Parser::parse_program", true);
    Type::init_types();
    Parser::init_core_modules();
    std::optional<Parser *> parser = Parser::create(path);
    if (!parser.has_value()) {
        std::cout << RED << "Error" << DEFAULT << ": The input file " << YELLOW << path.relative_path().string() << DEFAULT
                  << " does not exist or is not readable" << std::endl;
        return std::nullopt;
    }
    std::optional<FileNode *> file = parser.value()->parse();
    if (!file.has_value()) {
        std::cerr << RED << "Error" << DEFAULT << ": Failed to parse file " << YELLOW << path.filename() << DEFAULT << std::endl;
        return std::nullopt;
    }
    const auto dep_graph = Resolver::create_dependency_graph(file.value(), parse_parallel);
    if (!dep_graph.has_value()) {
        std::cerr << RED << "Error" << DEFAULT << ": Failed to create dependency graph" << std::endl;
        return std::nullopt;
    }
    if (Parser::main_function.load() == nullptr && !is_test && !libname.has_value()) {
        // No main function found
        THROW_ERR(ErrDefNoMainFunction, ERR_PARSING, Hash(path));
        return std::nullopt;
    }
    if (!Parser::resolve_all_imports()) {
        return std::nullopt;
    }
    if (!Parser::resolve_all_unknown_types()) {
        return std::nullopt;
    }
    if (PRINT_DEPS) {
        Debug::Dep::print_dep_tree(0, dep_graph.value());
    }
    bool parsed_successful = Parser::parse_all_open_data_components(parse_parallel);
    if (!parsed_successful) {
        return std::nullopt;
    }
    parsed_successful = Parser::parse_all_open_objects(parse_parallel);
    if (!parsed_successful) {
        return std::nullopt;
    }
    parsed_successful = Parser::parse_all_open_functions(parse_parallel);
    if (!parsed_successful) {
        return std::nullopt;
    }
    if (is_test) {
        bool parsed_tests_successful = Parser::parse_all_open_tests(parse_parallel);
        if (!parsed_tests_successful) {
            return std::nullopt;
        }
    }
    // Analyze all files
    for (auto &instance : Parser::instances) {
        if (!Analyzer::analyze_file(instance)) {
            return std::nullopt;
        }
    }
    Profiler::end_task("Parser::parse_program");

    if (PRINT_AST) {
        Debug::AST::print_all_files();
    }
    if (DEBUG_MODE && PRINT_PERFORMANCE) {
        const unsigned int token_count = Lexer::total_token_count;
        const uint64_t lexing_time_ns = Lexer::total_lexing_time_ns;
        const uint64_t lexing_time_us = lexing_time_ns / 1000;

        std::cout << YELLOW << "[Debug Info] Lexer performance\n"
                  << DEFAULT << "-- Total token count: " << token_count << "\n"
                  << "-- Total lexing time: " << lexing_time_us << " µs\n"
                  << "-- Tokens per second lexing speed: " << ((token_count * 1000000000ULL) / lexing_time_ns) << " Tok/s\n"
                  << std::endl;

        const ProfileNode *const parse_node = Profiler::profiling_durations.at("Parser::parse_program");
        auto parse_duration = std::chrono::duration_cast<std::chrono::microseconds>(parse_node->end - parse_node->start);
        std::cout << YELLOW << "[Debug Info] Parser performance\n"
                  << DEFAULT << "-- Total token count: " << token_count << "\n"
                  << "-- Total parsing time: " << std::to_string(parse_duration.count()) << " µs\n"
                  << "-- Tokens per second parsing speed: " << ((token_count * 1000000) / parse_duration.count()) << " Tok/s\n"
                  << std::endl;

        DefTrie::print_hit_rates("Definition");
        ScopedStmtTrie::print_hit_rates("Scoped Statement");
        StmtTrie::print_hit_rates("Statement");
        ExprTrie::print_hit_rates("Expression");
    }
    return dep_graph;
}

bool Parser::resolve_imports(Namespace *const file_namespace, const bool alias) {
    PROFILE_CUMULATIVE("Parser::resolve_imports");
    if (alias) {
        size_t resolved_count = 0;
        return resolve_import_aliases(file_namespace, resolved_count);
    }

    for (const auto &import : file_namespace->public_symbols.imports) {
        if (import->alias.has_value()) {
            continue;
        }
        const auto imported_namespace_maybe = resolve_import_target(file_namespace, import.get());
        if (!imported_namespace_maybe.has_value()) {
            THROW_BASIC_ERR(ERR_PARSING);
            return false;
        }
        Namespace *const imported_namespace = imported_namespace_maybe.value();

        // Place all symbols of non-aliased imports to the private symbol list
        // Place all defined types in the private types map and all functions in the function map
        const Hash import_hash = imported_namespace->namespace_hash;
        auto &private_symbols = file_namespace->private_symbols;
        for (const auto &definition : imported_namespace->public_symbols.definitions) {
            switch (definition->get_variation()) {
                case DefinitionNode::Variation::DATA: {
                    auto *const node = definition->as<DataNode>();
                    if (!file_namespace->get_type_from_ptr_local(node).has_value()) {
                        std::shared_ptr<Type> data_type = std::make_shared<DataType>(node);
                        private_symbols.types[data_type->to_string()] = data_type;
                    }
                    break;
                }
                case DefinitionNode::Variation::ENUM: {
                    auto *const node = definition->as<EnumNode>();
                    if (!file_namespace->get_type_from_ptr_local(node).has_value()) {
                        std::shared_ptr<Type> enum_type = std::make_shared<EnumType>(node);
                        private_symbols.types[enum_type->to_string()] = enum_type;
                    }
                    break;
                }
                case DefinitionNode::Variation::ERROR: {
                    auto *const node = definition->as<ErrorNode>();
                    if (!file_namespace->get_type_from_ptr_local(node).has_value()) {
                        std::shared_ptr<Type> error_type = std::make_shared<ErrorSetType>(node);
                        private_symbols.types[error_type->to_string()] = error_type;
                    }
                    break;
                }
                case DefinitionNode::Variation::FUNC: {
                    auto *const node = definition->as<FuncNode>();
                    if (!file_namespace->get_type_from_ptr_local(node).has_value()) {
                        std::shared_ptr<Type> error_type = std::make_shared<FuncType>(node);
                        private_symbols.types[error_type->to_string()] = error_type;
                    }
                    break;
                }
                case DefinitionNode::Variation::FUNCTION: {
                    auto *const function = definition->as<FunctionNode>();
                    if (private_symbols.functions.find(import_hash) == private_symbols.functions.end()) {
                        private_symbols.functions[import_hash].emplace_back(function);
                    } else {
                        private_symbols.functions.at(import_hash).emplace_back(function);
                    }
                    break;
                }
                case DefinitionNode::Variation::IMPORT:
                    break;
                case DefinitionNode::Variation::INTERFACE: {
                    auto *const node = definition->as<InterfaceNode>();
                    if (!file_namespace->get_type_from_ptr_local(node).has_value()) {
                        std::shared_ptr<Type> error_type = std::make_shared<InterfaceType>(node);
                        private_symbols.types[error_type->to_string()] = error_type;
                    }
                    break;
                }
                case DefinitionNode::Variation::OBJECT: {
                    auto *const node = definition->as<ObjectNode>();
                    if (!file_namespace->get_type_from_ptr_local(node).has_value()) {
                        std::shared_ptr<Type> error_type = std::make_shared<ObjectType>(node);
                        private_symbols.types[error_type->to_string()] = error_type;
                    }
                    break;
                }
                case DefinitionNode::Variation::TEST:
                    break;
                case DefinitionNode::Variation::VARIANT: {
                    auto *const node = definition->as<VariantNode>();
                    if (!file_namespace->get_type_from_ptr_local(node).has_value()) {
                        std::shared_ptr<Type> variant_type = std::make_shared<VariantType>(node, false);
                        private_symbols.types[variant_type->to_string()] = variant_type;
                    }
                    break;
                }
            }
            // Add all named opaque types from the imported namespace to this namespaces type map. Named opaque "definitions" do not emit
            // "real" definitions, instead their types are simply added, so we need to do this to make the named opaque types accessible
            for (const auto &[type_name, type] : imported_namespace->public_symbols.types) {
                if (type->get_variation() != Type::Variation::OPAQUE) {
                    continue;
                }
                if (file_namespace->get_type_from_str(type_name).has_value()) {
                    continue;
                }
                private_symbols.types[type_name] = type;
            }
        }
        // Import shared data globals from the imported namespace into private_symbols.globals
        for (const auto &[name, variable] : imported_namespace->public_symbols.globals) {
            if (private_symbols.globals.find(name) == private_symbols.globals.end()) {
                private_symbols.globals[name] = variable;
            }
        }
    }
    return true;
}

void Parser::add_implicit_alias_imports() {
    auto &aliases = file_node_ptr->file_namespace->public_symbols.aliased_imports;
    aliases.emplace("Core", core_root_namespace.get());

    const std::optional<Package::Root *> root = Package::get_from_path(file_hash.path);
    if (!root.has_value()) {
        return;
    }
    ASSERT(std::holds_alternative<Package::FlintDep>(*root.value()));
    for (const auto &[dep_name, dep_root] : std::get<Package::FlintDep>(*root.value()).deps) {
        if (!std::holds_alternative<Package::FlintDep>(*dep_root)) {
            continue;
        }
        const Package::FlintDep &dep = std::get<Package::FlintDep>(*dep_root);
        if (!dep.lib_file.has_value() || aliases.find(dep_name) != aliases.end()) {
            continue;
        }
        aliases.emplace(dep_name, nullptr);
        ImportNode implicit_import(file_hash, 0, 0, 0, std::vector<std::string>{dep_name}, dep_name, true);
        file_node_ptr->add_import(implicit_import);
    }
}

std::optional<Namespace *> Parser::resolve_import_target(Namespace *const file_namespace, const ImportNode *import) {
    if (std::holds_alternative<Hash>(import->path)) {
        const Hash &import_hash = std::get<Hash>(import->path);
        std::shared_lock lock(Resolver::namespace_map_mutex);
        const auto it = Resolver::namespace_map.find(import_hash);
        if (it == Resolver::namespace_map.end()) {
            return std::nullopt;
        }
        return it->second;
    }

    const std::vector<std::string> &segments = std::get<std::vector<std::string>>(import->path);
    if (segments.empty()) {
        return std::nullopt;
    }

    Namespace *current = nullptr;
    if (segments.front() == "Core" && core_root_namespace != nullptr) {
        current = core_root_namespace.get();
    } else if (segments.size() == 1) {
        const std::optional<std::filesystem::path> lib = Package::get_lib_file(file_namespace->file_path, segments.front());
        if (!lib.has_value()) {
            return std::nullopt;
        }
        std::shared_lock lock(Resolver::namespace_map_mutex);
        const auto it = Resolver::namespace_map.find(Hash(lib.value()));
        if (it == Resolver::namespace_map.end()) {
            return std::nullopt;
        }
        return it->second;
    } else {
        const auto first = file_namespace->get_namespace_from_alias(segments.front());
        if (!first.has_value() || first.value() == nullptr) {
            // The alias has not been resolved yet. The caller retries after other imports have been resolved.
            return std::nullopt;
        }
        current = first.value();
    }

    std::unordered_set<Namespace *> visited;
    visited.insert(current);
    for (size_t i = 1; i < segments.size(); i++) {
        const auto next = current->get_namespace_from_alias(segments[i]);
        if (!next.has_value() || next.value() == nullptr) {
            return std::nullopt;
        }
        if (!visited.insert(next.value()).second) {
            // Cyclic alias chain
            return std::nullopt;
        }
        current = next.value();
    }
    return current;
}

bool Parser::resolve_import_aliases(Namespace *const file_namespace, size_t &resolved_count) {
    resolved_count = 0;
    auto &aliased_imports = file_namespace->public_symbols.aliased_imports;
    for (const auto &import : file_namespace->public_symbols.imports) {
        if (!import->alias.has_value()) {
            continue;
        }
        const auto it = aliased_imports.find(import->alias.value());
        if (it != aliased_imports.end() && it->second != nullptr) {
            continue;
        }
        const auto target = resolve_import_target(file_namespace, import.get());
        if (!target.has_value()) {
            continue;
        }
        aliased_imports[import->alias.value()] = target.value();
        resolved_count++;
    }
    return true;
}

bool Parser::resolve_all_imports() {
    PROFILE_CUMULATIVE("Parser::resolve_all_imports");
    // Alias targets must be filled before symbols are imported: the symbol pass recurses through aliased_imports via
    // `Namespace::get_type_from_ptr()`. Alias chains can span multiple files, so resolving them is a fixed-point loop.
    while (true) {
        size_t total_resolved = 0;
        for (const auto &instance : instances) {
            size_t resolved = 0;
            if (!resolve_import_aliases(instance.file_node_ptr->file_namespace.get(), resolved)) {
                return false;
            }
            total_resolved += resolved;
        }
        if (total_resolved == 0) {
            break;
        }
    }

    for (const auto &instance : instances) {
        for (const auto &[alias, namespace_ptr] : instance.file_node_ptr->file_namespace->public_symbols.aliased_imports) {
            if (namespace_ptr == nullptr) {
                THROW_BASIC_ERR(ERR_PARSING);
                return false;
            }
        }
    }

    for (const auto &instance : instances) {
        if (!resolve_imports(instance.file_node_ptr->file_namespace.get(), false)) {
            return false;
        }
    }
    return true;
}

bool Parser::resolve_all_unknown_types() {
    PROFILE_CUMULATIVE("Parser::resolve_all_unknown_types");
    // First go through all the parameters of the function and resolve their type if they are of unknown type
    for (auto &parser : instances) {
        Namespace *file_namespace = parser.file_node_ptr->file_namespace.get();
        for (auto &definition : file_namespace->public_symbols.definitions) {
            // Resolve all types of the definitions first
            switch (definition->get_variation()) {
                case DefinitionNode::Variation::DATA: {
                    auto *const node = definition->as<DataNode>();
                    for (auto &field : node->fields) {
                        if (!file_namespace->resolve_type(field.type)) {
                            return false;
                        }
                    }
                    break;
                }
                case DefinitionNode::Variation::ENUM:
                    break;
                case DefinitionNode::Variation::ERROR:
                    break;
                case DefinitionNode::Variation::FUNC: {
                    auto *const node = definition->as<FuncNode>();
                    for (auto &required_data : node->required_data) {
                        switch (required_data.type->get_variation()) {
                            case Type::Variation::DATA:
                                // All ok
                                break;
                            case Type::Variation::UNKNOWN: {
                                const UnknownType *unknown_type = required_data.type->as<UnknownType>();
                                auto type = file_namespace->get_type_from_str(unknown_type->type_str);
                                if (!type.has_value()) {
                                    THROW_ERR(                                                                          //
                                        ErrDefFuncRequiredTypeUnknown, ERR_PARSING, parser.file_hash,                   //
                                        required_data.pos.line, required_data.pos.column, unknown_type->type_str.size() //
                                    );
                                    return false;
                                }
                                if (type.value()->get_variation() == Type::Variation::DATA) {
                                    required_data.type = type.value();
                                    break;
                                }
                                [[fallthrough]];
                            }
                            case Type::Variation::GENERIC:
                                if (!node->cpl.empty()) {
                                    break;
                                }
                                [[fallthrough]];
                            default:
                                THROW_ERR(                                                                                   //
                                    ErrDefFuncRequiredTypeNotData, ERR_PARSING, parser.file_hash,                            //
                                    required_data.pos.line, required_data.pos.column, required_data.type->to_string().size() //
                                );
                                return false;
                        }
                    }
                    break;
                }
                case DefinitionNode::Variation::FUNCTION: {
                    auto *const node = definition->as<FunctionNode>();
                    if (node->visibility != FunctionNode::Visibility::EXTERN) {
                        break;
                    }
                    // Resolve all argument and return type aliases
                    for (auto &param : node->parameters) {
                        if (!file_namespace->resolve_type(param.type)) {
                            return false;
                        }
                    }
                    // Resolve all return types of the function
                    for (auto &ret : node->return_types) {
                        if (!file_namespace->resolve_type(ret)) {
                            return false;
                        }
                    }
                    // Resolve all error types of the function
                    for (auto &err : node->error_types) {
                        if (!file_namespace->resolve_type(err)) {
                            return false;
                        }
                    }
                    break;
                }
                case DefinitionNode::Variation::IMPORT:
                    break;
                case DefinitionNode::Variation::INTERFACE: {
                    auto *const node = definition->as<InterfaceNode>();
                    for (auto *const function : node->functions) {
                        // Resolve all argument and return type aliases
                        for (auto &param : function->parameters) {
                            if (!file_namespace->resolve_type(param.type)) {
                                return false;
                            }
                        }
                        // Resolve all return types of the function
                        for (auto &ret : function->return_types) {
                            if (!file_namespace->resolve_type(ret)) {
                                return false;
                            }
                        }
                        // Resolve all error types of the function
                        for (auto &err : function->error_types) {
                            if (!file_namespace->resolve_type(err)) {
                                return false;
                            }
                        }
                    }
                    break;
                }
                case DefinitionNode::Variation::OBJECT: {
                    auto *const object = definition->as<ObjectNode>();
                    for (auto &interface : object->interfaces) {
                        switch (interface.type->get_variation()) {
                            case Type::Variation::INTERFACE:
                                // All ok
                                break;
                            case Type::Variation::UNKNOWN: {
                                const UnknownType *unknown_type = interface.type->as<UnknownType>();
                                const auto type = file_namespace->get_type_from_str(unknown_type->type_str);
                                if (!type.has_value()) {
                                    THROW_ERR(ErrDefObjectImplementedTypeUnknown, ERR_PARSING, parser.file_hash, interface.pos);
                                    return false;
                                }
                                if (type.value()->get_variation() == Type::Variation::INTERFACE) {
                                    interface.type = type.value();
                                    break;
                                }
                                [[fallthrough]];
                            }
                            case Type::Variation::GENERIC:
                                if (!object->cpl.empty()) {
                                    break;
                                }
                                [[fallthrough]];
                            default:
                                THROW_ERR(ErrDefObjectImplementedTypeNotInterface, ERR_PARSING, parser.file_hash, interface.pos);
                                return false;
                        }
                    }
                    break;
                }
                case DefinitionNode::Variation::TEST:
                    break;
                case DefinitionNode::Variation::VARIANT: {
                    auto *const node = definition->as<VariantNode>();
                    for (auto &type : node->possible_types) {
                        if (!file_namespace->resolve_type(type.second)) {
                            return false;
                        }
                    }
                    break;
                }
            }
        }
        // Resolve the parameter and return types of all functions
        for (FunctionNode *function : parser.open_functions_list) {
            for (auto &param : function->parameters) {
                if (!file_namespace->resolve_type(param.type)) {
                    return false;
                }
            }
            // Resolve all return types of the function
            for (auto &ret : function->return_types) {
                if (!file_namespace->resolve_type(ret)) {
                    return false;
                }
            }
            // Resolve all error types of the function
            for (auto &err : function->error_types) {
                if (!file_namespace->resolve_type(err)) {
                    return false;
                }
            }
            // Don't check local variables for functions without a body
            if (!function->scope.has_value()) {
                continue;
            }
            // The parameters are added to the list of variables to the functions scope, so we need to change the types there too
            for (auto &[variable_name, variable] : function->scope.value()->variables) {
                if (!file_namespace->resolve_type(variable.type)) {
                    return false;
                }
            }
        }
    }
    return true;
}

std::vector<const ErrorNode *> Parser::get_all_errors() {
    std::vector<const ErrorNode *> errors;
    // Go through all core Modules and collect all errors they provide
    for (const auto &[module_name, module_file] : core_module_files) {
        for (const auto &definition : module_file->file_namespace->public_symbols.definitions) {
            if (definition->get_variation() == DefinitionNode::Variation::ERROR) {
                const auto *error_node = definition->as<ErrorNode>();
                errors.emplace_back(error_node);
            }
        }
    }
    // Go through all instances of the parser and collect all errors from all instances
    for (const auto &instance : Parser::instances) {
        for (const auto &definition : instance.file_node_ptr->file_namespace->public_symbols.definitions) {
            if (definition->get_variation() == DefinitionNode::Variation::ERROR) {
                const auto *error_node = definition->as<ErrorNode>();
                errors.emplace_back(error_node);
            }
        }
    }
    return errors;
}

std::vector<const FunctionNode *> Parser::get_all_functions(const bool include_core) {
    std::vector<const FunctionNode *> functions;
    if (include_core) {
        for (const auto &[module_name, module_file] : core_module_files) {
            for (const auto &definition : module_file->file_namespace->public_symbols.definitions) {
                if (definition->get_variation() == DefinitionNode::Variation::FUNCTION && !definition->is_generic_template()) {
                    const auto *function_node = definition->as<FunctionNode>();
                    functions.emplace_back(function_node);
                }
            }
        }
    }
    // Go through all instances of the parser and collect all functions from all instances
    for (const auto &instance : Parser::instances) {
        for (const auto &definition : instance.file_node_ptr->file_namespace->public_symbols.definitions) {
            if (definition->get_variation() != DefinitionNode::Variation::FUNCTION || definition->is_generic_template()) {
                continue;
            }
            const auto *function_node = definition->as<FunctionNode>();
            if (function_node->visibility == FunctionNode::Visibility::EXTERN) {
                // We do not collect extern functions, they are not TS-managed but are direct calls instead
                continue;
            }
            functions.emplace_back(function_node);
        }
    }
    return functions;
}

std::vector<const ObjectNode *> Parser::get_all_objects() {
    std::vector<const ObjectNode *> objects;
    for (const auto &instance : Parser::instances) {
        for (const auto &definition : instance.file_node_ptr->file_namespace->public_symbols.definitions) {
            if (definition->get_variation() == DefinitionNode::Variation::OBJECT && !definition->is_generic_template()) {
                objects.emplace_back(definition->as<ObjectNode>());
            }
        }
    }
    return objects;
}

std::vector<std::shared_ptr<Type>> Parser::get_all_data_types() {
    std::vector<std::shared_ptr<Type>> data_types;
    // Go through all core Modules and collect all data nodes they provide
    for (const auto &[module_name, module_file] : core_module_files) {
        for (const auto &definition : module_file->file_namespace->public_symbols.definitions) {
            if (definition->get_variation() == DefinitionNode::Variation::DATA && !definition->is_generic_template()) {
                const auto *data_node = definition->as<DataNode>();
                const auto data_type = module_file->file_namespace->get_type_from_ptr(data_node).value();
                data_types.emplace_back(data_type);
            }
        }
    }
    // Go through all instances of the parser and collect all data nodes from all instances
    for (const auto &instance : Parser::instances) {
        for (const auto &definition : instance.file_node_ptr->file_namespace->public_symbols.definitions) {
            if (definition->get_variation() == DefinitionNode::Variation::DATA && !definition->is_generic_template()) {
                const auto *data_node = definition->as<DataNode>();
                const auto data_type = instance.file_node_ptr->file_namespace->get_type_from_ptr(data_node).value();
                data_types.emplace_back(data_type);
            }
        }
    }
    return data_types;
}

std::vector<std::shared_ptr<Type>> Parser::get_all_freeable_types() {
    std::vector<std::shared_ptr<Type>> freeable_types;
    std::vector<std::string> collected_types;

    // Go through all core Modules and collect all freeable types they provide
    for (const auto &[module_name, module_file] : core_module_files) {
        for (const auto &[type_string, type] : module_file->file_namespace->public_symbols.types) {
            if (!type->is_runtime_compatible(false, false)) {
                continue;
            }
            if (!type->is_freeable()) {
                continue;
            }
            if (std::find(collected_types.begin(), collected_types.end(), type->to_string()) == collected_types.end()) {
                freeable_types.emplace_back(type);
                collected_types.emplace_back(type->to_string());
            }
        }
    }
    // Go through all instances of the parser and collect all freeable types from all instances
    for (const auto &instance : Parser::instances) {
        for (const auto &[type_string, type] : instance.file_node_ptr->file_namespace->public_symbols.types) {
            if (!type->is_runtime_compatible(false, false)) {
                continue;
            }
            if (!type->is_freeable()) {
                continue;
            }
            if (std::find(collected_types.begin(), collected_types.end(), type->to_string()) == collected_types.end()) {
                freeable_types.emplace_back(type);
                collected_types.emplace_back(type->to_string());
            }
        }
    }
    // Go through all public types and collect all freable types
    for (const auto &[type_string, type] : Type::types) {
        if (!type->is_runtime_compatible(false, false)) {
            continue;
        }
        if (!type->is_freeable()) {
            continue;
        }
        if (std::find(collected_types.begin(), collected_types.end(), type->to_string()) == collected_types.end()) {
            freeable_types.emplace_back(type);
            collected_types.emplace_back(type->to_string());
        }
    }
    return freeable_types;
}

std::vector<std::shared_ptr<Type>> Parser::get_all_nonfreeable_types() {
    std::vector<std::shared_ptr<Type>> nonfreeable_types;
    std::vector<std::string> collected_types;

    // Go through all core Modules and collect all non-freeable types they provide
    for (const auto &[module_name, module_file] : core_module_files) {
        for (const auto &[type_string, type] : module_file->file_namespace->public_symbols.types) {
            if (!type->is_runtime_compatible(false, false)) {
                continue;
            }
            if (type->get_variation() == Type::Variation::UNKNOWN) {
                continue;
            }
            if (type->get_variation() != Type::Variation::VARIANT) {
                if (type->is_freeable()) {
                    continue;
                }
                if (type->get_variation() == Type::Variation::DATA &&                                         //
                    (type->as<DataType>()->data_node->is_const || type->as<DataType>()->data_node->is_shared) //
                ) {
                    continue;
                }
            }
            if (std::find(collected_types.begin(), collected_types.end(), type->to_string()) == collected_types.end()) {
                nonfreeable_types.emplace_back(type);
                collected_types.emplace_back(type->to_string());
            }
        }
    }
    // Go through all instances of the parser and collect all non-freeable types from all instances
    for (const auto &instance : Parser::instances) {
        for (const auto &[type_string, type] : instance.file_node_ptr->file_namespace->public_symbols.types) {
            if (!type->is_runtime_compatible(false, false)) {
                continue;
            }
            if (type->get_variation() == Type::Variation::UNKNOWN) {
                continue;
            }
            if (type->get_variation() != Type::Variation::VARIANT) {
                if (type->is_freeable()) {
                    continue;
                }
                if (type->get_variation() == Type::Variation::DATA &&                                         //
                    (type->as<DataType>()->data_node->is_const || type->as<DataType>()->data_node->is_shared) //
                ) {
                    continue;
                }
            }
            if (std::find(collected_types.begin(), collected_types.end(), type->to_string()) == collected_types.end()) {
                nonfreeable_types.emplace_back(type);
                collected_types.emplace_back(type->to_string());
            }
        }
    }
    // Go through all public types and collect all freable types
    const std::vector<std::string> skipped_types = {"float", "int", "void", "void?", "type.flint.default", "type.flint.str.lit"};
    for (const auto &[type_string, type] : Type::types) {
        if (!type->is_runtime_compatible(false, false)) {
            continue;
        }
        if (type->get_variation() == Type::Variation::UNKNOWN) {
            continue;
        }
        if (type->get_variation() != Type::Variation::VARIANT) {
            if (type->is_freeable()) {
                continue;
            }
            if (std::find(skipped_types.begin(), skipped_types.end(), type_string) != skipped_types.end()) {
                continue;
            }
        }
        const auto &type_variation = type->get_variation();
        switch (type_variation) {
            default:
                break;
            case Type::Variation::RANGE:
                continue;
            case Type::Variation::GROUP: {
                const auto *group = type->as<GroupType>();
                bool contains_skipped = false;
                for (const auto &value : group->types) {
                    if (std::find(skipped_types.begin(), skipped_types.end(), value->to_string()) != skipped_types.end()) {
                        contains_skipped = true;
                        break;
                    }
                }
                if (contains_skipped) {
                    continue;
                }
                break;
            }
            case Type::Variation::FUNC: {
                const auto *func = type->as<FuncType>();
                if (func->func_node->required_data.empty()) {
                    continue;
                }
                break;
            }
        }
        if (std::find(collected_types.begin(), collected_types.end(), type->to_string()) == collected_types.end()) {
            nonfreeable_types.emplace_back(type);
            collected_types.emplace_back(type->to_string());
        }
    }
    return nonfreeable_types;
}

bool Parser::parse_open_data_component(Parser &parser, DataNode *data) {
    PROFILE_SCOPE("Process Open Data Module '" + data->name + "'");
    // Go through al default values of the data's fields and parse them
    std::shared_ptr<Scope> data_scope = std::make_shared<Scope>();
    Env env;
    Context data_context = Context{
        .env = env,
        .level = data->is_const ? ContextLevel::CONST_DATA : ContextLevel::INTERNAL,
        .scope = data_scope,
        .tokens = {},
    };
    for (auto &field : data->fields) {
        if (!field.initializer_tokens.has_value()) {
            continue;
        }
        // Clone the initializer tokens out of the data's own token list. Collapsing them in place would delete tokens and thereby shift
        // the stored initializer slices of all following fields
        token_list initializer_tokens = clone_from_slice(field.initializer_tokens.value());
        token_slice initializer_slice{initializer_tokens.begin(), initializer_tokens.end()};
        if (!parser.collapse_types_in_slice(data->cpl, initializer_slice, initializer_tokens)) {
            return false;
        }
        Context field_ctx = data_context.swap_tokens(initializer_slice);
        field.initializer = parser.create_expression(field_ctx);
        if (!field.initializer.has_value()) {
            return false;
        }
    }
    return true;
}

bool Parser::parse_all_open_data_components(const bool parse_parallel) {
    PROFILE_THREADED_SCOPE("Parse Open Data Modules", parse_parallel);

    // Collect all open data modules from all parsers and store them in two lists, the const ones and the non-const ones. We parse the const
    // ones first
    std::vector<std::pair<Parser &, DataNode *>> const_data;
    std::vector<std::pair<Parser &, DataNode *>> nonconst_data;
    for (auto &parser : instances) {
        while (auto next = parser.get_next_open_data()) {
            if (next.value()->is_const) {
                const_data.emplace_back(parser, next.value());
            } else {
                nonconst_data.emplace_back(parser, next.value());
            }
        }
    }

    bool result = true;
    if (parse_parallel) {
        // Enqueue tasks in the global thread pool
        std::vector<std::future<bool>> futures;
        // Parse all const data first, then parse the non-const data
        for (auto &[parser, data] : const_data) {
            futures.emplace_back(thread_pool.enqueue(parse_open_data_component, std::ref(parser), data));
        }
        // Collect results from all const tasks
        for (auto &future : futures) {
            result = result && future.get(); // Combine results using logical AND
        }
        futures.clear();
        for (auto &[parser, data] : nonconst_data) {
            futures.emplace_back(thread_pool.enqueue(parse_open_data_component, std::ref(parser), data));
        }
        // Collect results from all nonconst tasks
        for (auto &future : futures) {
            result = result && future.get(); // Combine results using logical AND
        }
    } else {
        // Process data sequentially, first all const data then all nonconst dat
        for (auto &[parser, data] : const_data) {
            result = result && parse_open_data_component(parser, data);
        }
        for (auto &[parser, data] : nonconst_data) {
            result = result && parse_open_data_component(parser, data);
        }
    }
    return result;
}

bool Parser::parse_open_object(Parser &parser, ObjectNode *object, std::vector<Line> body) {
    PROFILE_SCOPE("Parse Open Object '" + object->name + "'");
    if (!parser.collapse_types_in_lines(object->cpl, body, object->tokens)) {
        return false;
    }
    auto &data_components = object->data_components;
    auto &func_components = object->func_components;
    std::unordered_map<std::string, std::shared_ptr<Type>> captured_object_identifiers;

    auto line_it = body.begin();
    bool data_parsed = false;
    bool func_parsed = false;
    for (size_t i = 0; i < 2; i++) {
        if (line_it == body.end()) {
            break;
        }
        auto tok_it = line_it->tokens.first;
        switch (tok_it->token) {
            default:
                break;
            case TOK_DATA:
                if (data_parsed) {
                    // data: section defined twice
                    THROW_BASIC_ERR(ERR_PARSING);
                    return false;
                }
                ++tok_it;
                // Add all data modules defined in the `data` section of the object
                while (tok_it != line_it->tokens.second) {
                    switch (tok_it->token) {
                        default:
                            THROW_ERR(                                                                                              //
                                ErrParsUnexpectedToken, ERR_PARSING, parser.file_hash,                                              //
                                tok_it->line, tok_it->column, std::vector<Token>{TOK_COMMA, TOK_SEMICOLON, TOK_TYPE}, tok_it->token //
                            );
                            return false;
                        case TOK_COMMA:
                        case TOK_COLON:
                        case TOK_SEMICOLON:
                            break;
                        case TOK_IDENTIFIER: {
                            auto type = parser.file_node_ptr->file_namespace->get_type_from_str(std::string(tok_it->lexme));
                            if (!type.has_value()) {
                                THROW_ERR(ErrTypeUnknown, ERR_PARSING, parser.file_hash, token_slice{tok_it, tok_it + 1});
                                return false;
                            }
                            *tok_it = TokenContext(TOK_TYPE, tok_it->line, tok_it->column, tok_it->file_id, type.value());
                            [[fallthrough]];
                        }
                        case TOK_TYPE: {
                            if (tok_it->type->get_variation() != Type::Variation::DATA) {
                                THROW_ERR(ErrDefObjectProvidedTypeNotData, ERR_PARSING, parser.file_hash, token_slice{tok_it, tok_it + 1});
                                return false;
                            }
                            const auto &data_type = tok_it->type;
                            DataNode *const data_node = data_type->as<DataType>()->data_node;
                            for (const auto &pair : data_components) {
                                if (pair.first != data_node) {
                                    continue;
                                }
                                THROW_ERR(                                                    //
                                    ErrDefObjectDuplicateData, ERR_PARSING, parser.file_hash, //
                                    tok_it->line, tok_it->column, tok_it->type->to_string()   //
                                );
                                return false;
                            }
                            std::string accessor = "";
                            if (std::next(tok_it)->token == TOK_IDENTIFIER) {
                                accessor = std::string(std::next(tok_it)->lexme);
                            } else {
                                accessor = "field." + std::to_string(data_components.size());
                            }
                            if (captured_object_identifiers.find(accessor) != captured_object_identifiers.end()) {
                                tok_it++;
                                THROW_ERR(                                                        //
                                    ErrDefObjectDuplicateAccessor, ERR_PARSING, parser.file_hash, //
                                    tok_it->line, tok_it->column, accessor                        //
                                );
                                return false;
                            }
                            captured_object_identifiers[accessor] = data_type;
                            data_components.emplace_back(data_node, accessor);
                            tok_it++;
                            break;
                        }
                    }
                    tok_it++;
                }
                data_parsed = true;
                ++line_it;
                break;
            case TOK_FUNC:
                if (func_parsed) {
                    // func: section defined twice
                    THROW_BASIC_ERR(ERR_PARSING);
                    return false;
                }
                ++tok_it;
                while (tok_it != line_it->tokens.second) {
                    switch (tok_it->token) {
                        default:
                            THROW_ERR(                                                                                              //
                                ErrParsUnexpectedToken, ERR_PARSING, parser.file_hash,                                              //
                                tok_it->line, tok_it->column, std::vector<Token>{TOK_COMMA, TOK_SEMICOLON, TOK_TYPE}, tok_it->token //
                            );
                            return false;
                        case TOK_COMMA:
                        case TOK_COLON:
                        case TOK_SEMICOLON:
                            break;
                        case TOK_IDENTIFIER: {
                            auto type = parser.file_node_ptr->file_namespace->get_type_from_str(std::string(tok_it->lexme));
                            if (!type.has_value()) {
                                THROW_ERR(ErrTypeUnknown, ERR_PARSING, parser.file_hash, token_slice{tok_it, tok_it + 1});
                                return false;
                            }
                            *tok_it = TokenContext(TOK_TYPE, tok_it->line, tok_it->column, tok_it->file_id, type.value());
                            [[fallthrough]];
                        }
                        case TOK_TYPE: {
                            if (tok_it->type->get_variation() != Type::Variation::FUNC) {
                                THROW_ERR(ErrDefObjectProvidedTypeNotFunc, ERR_PARSING, parser.file_hash, token_slice{tok_it, tok_it + 1});
                                return false;
                            }
                            auto *func_node = tok_it->type->as<FuncType>()->func_node;
                            if (std::find(func_components.begin(), func_components.end(), func_node) != func_components.end()) {
                                THROW_ERR(                                                    //
                                    ErrDefObjectDuplicateFunc, ERR_PARSING, parser.file_hash, //
                                    tok_it->line, tok_it->column, tok_it->type->to_string()   //
                                );
                                return false;
                            }
                            func_components.emplace_back(func_node);
                            break;
                        }
                    }
                    tok_it++;
                }
                func_parsed = true;
                ++line_it;
                break;
        }
    }
    if (data_components.empty()) {
        THROW_ERR(ErrDefObjectNoData, ERR_PARSING, parser.file_hash, object->line, object->column, object->length);
        return false;
    }

    // Make sure that all required data from all func components is present in the object
    for (const auto &func : func_components) {
        for (const auto &required_data : func->required_data) {
            bool contains_required_data = false;
            const auto *required_data_node = required_data.type->as<DataType>()->data_node;
            for (const auto &[provided_data_node, accessor] : data_components) {
                if (provided_data_node == required_data_node) {
                    contains_required_data = true;
                    break;
                }
            }
            if (!contains_required_data) {
                THROW_ERR(                                                                             //
                    ErrDefObjectMissingData, ERR_PARSING, parser.file_hash,                            //
                    object->line, object->column, object->length, required_data_node->name, func->name //
                );
                return false;
            }
        }
    }

    // Check if there are any duplications between functions of included func components and if there is a collision a free-floating
    // function must be present, otherwise that would be an ambiguity error
    for (const auto &left_func : object->func_components) {
        for (const auto &right_func : object->func_components) {
            if (left_func == right_func) {
                continue;
            }
            for (const auto &left_fn : left_func->functions) {
                for (const auto &right_fn : right_func->functions) {
                    const std::string &left_sig = left_fn->get_signature_string(left_func->required_data.size());
                    const std::string &right_sig = right_fn->get_signature_string(right_func->required_data.size());
                    if (left_sig != right_sig) {
                        continue;
                    }
                    // The signatures match, so there needs to exist a similar free-floating object function
                    bool exists = false;
                    for (const auto &free_fn : object->functions) {
                        if (free_fn->get_signature_string(1) == left_sig) {
                            exists = true;
                            break;
                        }
                    }
                    if (!exists) {
                        // There is a collision between two func-module functions but no free-floating object-level function exists to
                        // "overwrite" them
                        THROW_BASIC_ERR(ERR_PARSING);
                        return false;
                    }
                }
            }
        }
    }
    // Set the captured identifiers list of the function
    for (const auto *free_floating_fn : object->functions) {
        free_floating_fn->scope.value()->captured_object_identifiers = captured_object_identifiers;
    }

    if (object->functions.empty() && object->func_components.empty()) {
        // An object which has neither free-floating functions nor func components does not have any behaviour and is considered a compile
        // error
        THROW_ERR(ErrDefObjectNoFunctionality, ERR_PARSING, parser.file_hash, object->line, object->column, object->length);
        return false;
    }

    // Make sure that every virtual function of every implemented interface is resolved
    for (auto &interface : object->interfaces) {
        ASSERT(interface.mapping.empty());
        ASSERT(interface.type->get_variation() == Type::Variation::INTERFACE);
        const InterfaceNode *interface_node = interface.type->as<InterfaceType>()->interface_node;
        for (const auto &src : interface_node->functions) {
            // The virtual functions of interfaces are named using the interface node's name as prefix (like `Object.method`). To match them
            // against the functions the object provides, only the member name (interface node name stripped, instead of the first dot) in
            // combination with the parameter/return/error types matters
            if (src->name.size() <= interface_node->name.size()) {
                continue;
            }
            const std::string src_sig = src->get_signature_string(0, false, true, false);
            bool added = false;
            for (const auto &dest : object->functions) {
                const std::string dest_sig = dest->get_signature_string(1, false, true, false);
                if (src_sig == dest_sig) {
                    ASSERT(interface.mapping.find(src) == interface.mapping.end());
                    interface.mapping[src] = dest;
                    added = true;
                    break;
                }
            }
            if (added) {
                continue;
            }
            for (const auto &func_component : object->func_components) {
                for (const auto &dest : func_component->functions) {
                    if (src_sig == dest->get_signature_string(func_component->required_data.size(), false, true, false)) {
                        ASSERT(interface.mapping.find(src) == interface.mapping.end());
                        interface.mapping[src] = dest;
                        added = true;
                        break;
                    }
                }
                if (added) {
                    break;
                }
            }
            if (added) {
                continue;
            }
            // Unresolved virtual function from implemented interface
            THROW_ERR(ErrDefObjectUnresolvedVirtual, ERR_PARSING, parser.file_hash, object->line, object->column, object->length, src);
            return false;
        }
    }

    return true;
}

bool Parser::parse_all_open_objects(const bool parse_parallel) {
    PROFILE_THREADED_SCOPE("Parse Open Objects", parse_parallel);

    // Collect all open objects
    Profiler::start_task("Collect all open objects");
    std::vector<std::tuple<Parser &, ObjectNode *, std::vector<Line>>> open_objects;
    for (auto &parser : Parser::instances) {
        while (auto next = parser.get_next_open_object()) {
            auto &[object, body] = next.value();
            open_objects.emplace_back(parser, object, body);
        }
    }
    Profiler::end_task("Collect all open objects");

    bool result = true;
    if (parse_parallel) {
        // Enqueue tasks in the global thread pool
        std::vector<std::future<bool>> futures;
        // Iterate through all open objects
        for (auto &[parser, object, body] : open_objects) {
            // Enqueue a task for each function
            futures.emplace_back(thread_pool.enqueue(parse_open_object, std::ref(parser), object, body));
        }
        // Collect results from all tasks
        for (auto &future : futures) {
            result = result && future.get(); // Combine results using logical AND
        }
    } else {
        // Process objects sequentially
        for (auto &[parser, object, body] : open_objects) {
            result = result && parse_open_object(parser, object, body);
        }
    }
    return result;
}

bool Parser::parse_open_function(Parser &parser, FunctionNode *function) {
    PROFILE_SCOPE("Process Open Function '" + function->name + "'");
    if (function->visibility == FunctionNode::Visibility::EXTERN) {
        // Check whether the FIP provides the searched for function in any of it's modules. We only print the error that the function
        // was unable to be resolved if the FIP is active, if the FIP is not active then the problem is not that the problem has not
        // been found but that FIP has not been able to be started / initialized properly
        if (!FIP::resolve_function(function)) {
            if (FIP::is_active) {
                THROW_ERR(ErrExternFnNotFound, ERR_PARSING, function);
            }
            return false;
        }
        return true;
    }
    if (DEBUG_MODE && PRINT_BODY_TOKENS) {
        // Debug print the definition line as well as the body lines vector as one continuous print, like when printing the token lists
        std::cout << YELLOW << "[Debug Info] Printing refined body tokens of function: " << DEFAULT << function->name << std::endl;
        const auto &body = function->scope.value()->lines;
        Debug::print_token_context_vector({body.front().tokens.first, body.back().tokens.second}, "DEFINITION");
    }
    // Inject shared data globals into the function scope
    ASSERT(function->scope.has_value());
    std::shared_ptr<Scope> &scope = function->scope.value();
    const Namespace *file_namespace = parser.file_node_ptr->file_namespace.get();
    for (const auto &[name, variable] : file_namespace->public_symbols.globals) {
        scope->add_variable(name, variable);
    }
    for (const auto &[name, variable] : file_namespace->private_symbols.globals) {
        scope->add_variable(name, variable);
    }
    // Create the body and add the body statements to the created scope
    Env env;
    Context ctx = Context{
        .env = env,
        .level = ContextLevel::INTERNAL,
        .scope = scope,
        .tokens = {},
    };
    if (!parser.parse_scope(ctx)) {
        return false;
    }
    scope->count_persistent_locals(function->persistent_count);
    return true;
}

bool Parser::parse_all_open_functions(const bool parse_parallel, const std::optional<Hash> &only_file) {
    PROFILE_THREADED_SCOPE("Parse Open Functions", parse_parallel);

    // Collect all open functions
    Profiler::start_task("Collect all open functions");
    std::vector<std::pair<Parser &, FunctionNode *>> open_functions;
    for (auto &parser : Parser::instances) {
        if (only_file.has_value() && parser.file_hash.value != only_file.value().value) {
            // Skip all functions of all files other than the provided `only_file`
            continue;
        }
        while (auto next = parser.get_next_open_function()) {
            open_functions.emplace_back(parser, next.value());
        }
    }
    Profiler::end_task("Collect all open functions");

    Profiler::start_task("Collapse all types in function bodies");
    for (auto &[parser, function] : open_functions) {
        if (function->visibility == FunctionNode::Visibility::EXTERN) {
            continue;
        }
        if (!function->scope.has_value()) {
            continue;
        }
        if (!parser.collapse_types_in_lines(function->cpl, function->scope.value()->lines, function->tokens)) {
            return false;
        }
    }
    Profiler::end_task("Collapse all types in function bodies");

    // Go through all open functions and call all values for the anonymous error set of that function
    Profiler::start_task("Create all anonymous error sets");
    for (const auto &[parser, function] : open_functions) {
        if (function->visibility == FunctionNode::Visibility::EXTERN) {
            continue;
        }
        if (!function->scope.has_value()) {
            continue;
        }
        std::vector<std::string> err_values;
        for (const auto &line : function->scope.value()->lines) {
            const auto &next_range = Matcher::get_next_match_range(line.tokens, Matcher::anonymous_error);
            if (!next_range.has_value()) {
                continue;
            }
            const token_slice range_tokens = {
                line.tokens.first + next_range.value().first,
                line.tokens.first + next_range.value().second,
            };
            ASSERT(range_tokens.first->token == TOK_ERROR);
            ASSERT((range_tokens.first + 1)->token == TOK_DOT);
            ASSERT((range_tokens.first + 2)->token == TOK_IDENTIFIER);
            const std::string err_value((range_tokens.first + 2)->lexme);
            if (std::find(err_values.begin(), err_values.end(), err_value) == err_values.end()) {
                err_values.emplace_back(err_value);
            }
        }
        if (err_values.empty()) {
            continue;
        }
        const std::vector<std::string> default_values(err_values.size(), "");
        const std::string err_type_name = "error." + std::to_string(function->get_id());
        ErrorNode error_node = ErrorNode(                                                                                               //
            parser.file_hash, function->line, function->column, function->length, err_type_name, "anyerror", err_values, default_values //
        );
        if (!parser.file_node_ptr->add_error(error_node)) {
            return false;
        }
    }
    Profiler::end_task("Create all anonymous error sets");

    bool result = true;
    if (parse_parallel) {
        // Enqueue tasks in the global thread pool
        std::vector<std::future<bool>> futures;
        // Iterate through all open functions
        for (auto &[parser, function] : open_functions) {
            // Enqueue a task for each function
            futures.emplace_back(thread_pool.enqueue(parse_open_function, std::ref(parser), function));
        }
        // Collect results from all tasks
        for (auto &future : futures) {
            result = result && future.get(); // Combine results using logical AND
        }
    } else {
        // Process functions sequentially
        for (auto &[parser, function] : open_functions) {
            result = result && parse_open_function(parser, function);
        }
    }
    return result;
}

bool Parser::parse_open_test(Parser &parser, TestNode *test) {
    PROFILE_SCOPE("Process Open Test '" + test->name + "'");
    if (!parser.collapse_types_in_lines(test->cpl, test->scope->lines, test->tokens)) {
        return false;
    }
    if (DEBUG_MODE && PRINT_BODY_TOKENS) {
        // Debug print the definition line as well as the body lines vector as one continuous print, like when printing the token lists
        std::cout << YELLOW << "[Debug Info] Printing refined body tokens of test: " << DEFAULT << test->name << std::endl;
        const auto &body = test->scope->lines;
        Debug::print_token_context_vector({body.front().tokens.first, body.back().tokens.second}, "DEFINITION");
    }
    // Inject shared data globals into the test scope
    const Namespace *file_namespace = parser.file_node_ptr->file_namespace.get();
    for (const auto &[name, variable] : file_namespace->public_symbols.globals) {
        test->scope->add_variable(name, variable);
    }
    for (const auto &[name, variable] : file_namespace->private_symbols.globals) {
        test->scope->add_variable(name, variable);
    }
    // Create the body and add the body statements to the created scope
    Env env;
    Context ctx = Context{
        .env = env,
        .level = ContextLevel::INTERNAL,
        .scope = test->scope,
        .tokens = {},
    };
    return parser.parse_scope(ctx);
}

bool Parser::parse_all_open_tests(const bool parse_parallel) {
    PROFILE_THREADED_SCOPE("Parse Open Tests", parse_parallel);

    // Collect all open tests
    Profiler::start_task("Collect all open tests");
    std::vector<std::pair<Parser &, TestNode *>> open_tests;
    for (auto &parser : Parser::instances) {
        while (auto next = parser.get_next_open_test()) {
            open_tests.emplace_back(parser, next.value());
        }
    }
    Profiler::end_task("Collect all open tests");

    bool result = true;
    if (parse_parallel) {
        // Enqueue tasks in the global thread pool
        std::vector<std::future<bool>> futures;
        // Iterate through all open tests
        for (auto &[parser, test] : open_tests) {
            // Enqueue a task for each test
            futures.emplace_back(thread_pool.enqueue(parse_open_test, std::ref(parser), test));
        }
        // Collect results from all tasks
        for (auto &future : futures) {
            result = result && future.get(); // Combine results using logical AND
        }
    } else {
        // Process tests sequentially
        for (auto &[parser, test] : open_tests) {
            result = result && parse_open_test(parser, test);
        }
    }
    return result;
}

token_list Parser::extract_from_to(unsigned int from, unsigned int to, token_list &tokens) {
    PROFILE_CUMULATIVE("Parser::extract_from_to");
    token_list extraction = clone_from_to(from, to, tokens);
    tokens.erase(tokens.begin() + from, tokens.begin() + to);
    return extraction;
}

token_list Parser::clone_from_to(unsigned int from, unsigned int to, const token_list &tokens) {
    PROFILE_CUMULATIVE("Parser::clone_from_to");
    ASSERT(to >= from);
    ASSERT(to <= tokens.size());
    token_list extraction;
    if (to == from) {
        return extraction;
    }
    extraction.reserve(to - from);
    std::copy(tokens.begin() + from, tokens.begin() + to, std::back_inserter(extraction));
    return extraction;
}

token_list Parser::clone_from_slice(const token_slice &slice) {
    PROFILE_CUMULATIVE("Parser::clone_from_slice");
    ASSERT(slice.second - slice.first > 0);
    ASSERT(slice.first != slice.second);
    token_list extraction;
    extraction.reserve(std::distance(slice.first, slice.second));
    std::copy(slice.first, slice.second, std::back_inserter(extraction));
    return extraction;
}

std::optional<const Parser *> Parser::get_instance_from_hash(const Hash &hash) {
    PROFILE_CUMULATIVE("Parser::get_instance_from_hash");
    for (const auto &instance : instances) {
        if (instance.file_node_ptr->file_namespace->namespace_hash == hash) {
            return &instance;
        }
    }
    return std::nullopt;
}
