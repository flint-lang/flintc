#define FIP_IMPLEMENTATION
#include "fip.hpp"

#ifdef DEBUG_BUILD
fip_log_level_e LOG_LEVEL = FIP_DEBUG;
#else
fip_log_level_e LOG_LEVEL = FIP_ERROR;
#endif
fip_master_state_t master_state;

#include "assert.hpp"
#include "error/error.hpp"
#include "globals.hpp"
#include "lexer/lexer_utils.hpp"
#include "package.hpp"
#include "parser/type/data_type.hpp"
#include "parser/type/enum_type.hpp"
#include "parser/type/opaque_type.hpp"
#include "parser/type/pointer_type.hpp"
#include "parser/type/primitive_type.hpp"
#include "parser/type/vector_type.hpp"
#include "profiler.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#ifndef _WIN32
#include <time.h>
#endif

/// @var `generated_types`
/// @brief A small map used to map all the types which have been generated up until now. This is needed for function parameters or type
///        definitions, to detect whether to emit pointers or not. Data is stored as a pointer in Flint anyways so in a data type definition
///        a value does not need to be typed as a `Data*` but should be typed just as `Data` instead
static std::unordered_map<std::string, Type::Variation> generated_types;

/// @const `MAX_CONVERSION_DEPTH`
/// @brief Maximum nesting depth of data definitions during a single type conversion
constexpr size_t MAX_CONVERSION_DEPTH = 256;

/// @var `conversion_stack`
/// @brief Ancestor stack for cycle detection in `FIP::convert_type`: holds the `DataNode`s of all data definitions currently being
///        expanded, so self-references can be turned into `FIP_TYPE_RECURSIVE` markers instead of recursing infinitely.
static const DataNode *conversion_stack[MAX_CONVERSION_DEPTH];

/// @var `conversion_depth`
/// @brief The current conversion depth
static size_t conversion_depth = 0;

/// @struct `ConversionFrame`
/// @brief RAII push/pop guard for the `convert_type` ancestor stack, so every early `return false` inside a conversion unwinds the stack
///        correctly
struct ConversionFrame {
    explicit ConversionFrame(const DataNode *node) {
        conversion_stack[conversion_depth++] = node;
    }
    ~ConversionFrame() {
        conversion_depth--;
    }
    ConversionFrame(const ConversionFrame &) = delete;
    ConversionFrame &operator=(const ConversionFrame &) = delete;
};

/// @struct `DependencySlave`
/// @brief Associates one declared extern dependency with the slave which owns it
struct DependencySlave {
    const Package::ExtDep *dep;
    uint32_t id;
};

static std::vector<DependencySlave> dependency_slaves;
static fip_build_results_t build_results = {};

// Helper: Split string by delimiter (':' on Unix, ';' on Windows)
static std::vector<std::string> split_path(const std::string &path, const char delimiter) {
    std::vector<std::string> parts;
    auto start = path.begin();
    auto it = path.begin();
    for (; it != path.end(); ++it) {
        if (*it == delimiter) {
            parts.emplace_back(start, it);
            start = std::next(it);
        }
    }
    if (start != it) {
        parts.emplace_back(start, it);
    }
    return parts;
}

static std::optional<std::filesystem::path> get_full_path_of_module(const std::string &command) {
    const char *path_env = std::getenv("PATH");
    if (!path_env) {
        return std::nullopt;
    }

    const std::string path_str(path_env);
#ifdef _WIN32
    const std::vector<std::string> dirs = split_path(path_str, ';');
#else
    const std::vector<std::string> dirs = split_path(path_str, ':');
#endif

    for (const std::string &dir : dirs) {
        std::filesystem::path full_path = dir;
        full_path = full_path / command;

        // On Windows, append .exe if not already present
#ifdef _WIN32
        if (command.substr(command.size() - 4) != ".exe") {
            full_path += ".exe";
        }
#endif

        if (access(full_path.string().data(), X_OK) == 0) {
            return full_path;
        }
    }
    return std::nullopt;
}

/// @function `collect_ext_deps`
/// @brief Collects every extern dependency reachable from the package tree, deduplicated by `ExtDep` pointer
static void collect_ext_deps(const Package::Root *root, std::vector<const Package::ExtDep *> &deps) {
    if (std::holds_alternative<Package::ExtDep>(*root)) {
        return;
    }
    for (const auto &[_name, dep_root] : std::get<Package::FlintDep>(*root).deps) {
        if (std::holds_alternative<Package::ExtDep>(*dep_root)) {
            const Package::ExtDep *const ext_dep = &std::get<Package::ExtDep>(*dep_root);
            if (std::find(deps.begin(), deps.end(), ext_dep) == deps.end()) {
                deps.emplace_back(ext_dep);
            }
        } else {
            collect_ext_deps(dep_root, deps);
        }
    }
}

bool FIP::init() {
    if (!FIP_ENABLED) {
        return true;
    }
    if (is_active) {
        // Initializing an active FIP is considered an error case as this should not happen, but it's a me-problem, not a user problem
        UNREACHABLE();
        return false;
    }
    PROFILE_SCOPE("FIP init");
    std::lock_guard<std::mutex> lock(mutex);

    std::vector<const Package::ExtDep *> deps;
    for (const auto &root : Package::roots) {
        collect_ext_deps(root.get(), deps);
    }
    if (deps.empty()) {
        // No extern dependencies declared, so there is nothing to spawn
        return true;
    }

    modules = {};
    dependency_slaves.clear();
    dependency_slaves.reserve(deps.size());
    for (const Package::ExtDep *dep : deps) {
        std::string module_name = dep->kind;
#ifdef _WIN32
        module_name += ".exe";
#endif
        const std::optional<std::filesystem::path> module_path = get_full_path_of_module(module_name);
        if (!module_path.has_value()) {
            fip_print(MASTER_ID, FIP_ERROR, "Interop module '%s' for extern dependency not found in PATH", module_name.c_str());
            THROW_BASIC_ERR(ERR_PARSING);
            return false;
        }

        std::string module_str = module_path->string();
        std::string dep_root_str = std::filesystem::absolute(dep->root).string();
        std::string config_str = std::filesystem::absolute(dep->config).string();
        uint32_t id = 0;
        if (!fip_spawn_interop_module(&modules, module_str.data(), dep_root_str.data(), config_str.data(), &id)) {
            fip_print(MASTER_ID, FIP_ERROR, "Failed to spawn interop module '%s'", module_name.c_str());
            THROW_BASIC_ERR(ERR_PARSING);
            return false;
        }
        dependency_slaves.push_back({dep, id});
    }

    if (!fip_master_init(&modules)) {
        fip_print(MASTER_ID, FIP_ERROR, "Failed to initialize FIP master");
        THROW_BASIC_ERR(ERR_PARSING);
        return false;
    }

    uint32_t response_count = 0;
    const uint8_t wrong_count = fip_master_await_responses(master_state.responses, &response_count, FIP_MSG_CONNECT_REQUEST);
    if (wrong_count > 0 || response_count != dependency_slaves.size()) {
        fip_print(MASTER_ID, FIP_ERROR, "Failed to receive connect requests from all extern dependencies");
        for (uint32_t i = 0; i < response_count; i++) {
            fip_free_msg(&master_state.responses[i]);
        }
        master_state.response_count = 0;
        THROW_BASIC_ERR(ERR_PARSING);
        return false;
    }
    for (uint32_t i = 0; i < response_count; i++) {
        const fip_msg_t *const response = &master_state.responses[i];
        ASSERT(response->tag == FIP_MSG_CONNECT_REQUEST);
        const fip_msg_connect_request_t *const request = &response->u.con_req;
        if (request->version.major != FIP_MAJOR    //
            || request->version.minor != FIP_MINOR //
            || request->version.patch != FIP_PATCH //
            || !request->setup_ok                  //
        ) {
            fip_print(                                                                                                //
                MASTER_ID, FIP_ERROR, "Extern dependency slave '%s' has an incompatible FIP version or failed setup", //
                request->module_name                                                                                  //
            );
            for (uint32_t j = 0; j < response_count; j++) {
                fip_free_msg(&master_state.responses[j]);
            }
            master_state.response_count = 0;
            THROW_BASIC_ERR(ERR_PARSING);
            return false;
        }
    }
    for (uint32_t i = 0; i < response_count; i++) {
        fip_free_msg(&master_state.responses[i]);
    }
    master_state.response_count = 0;
    Type::init_types();

    // Generate all bindings files up front so that `use <dep>` can be resolved during parsing
    for (const DependencySlave &slave : dependency_slaves) {
        fip_msg_t request{};
        request.tag = FIP_MSG_BINDINGS_REQUEST;
        fip_bindings_result_t result{};
        if (!fip_master_bindings_request(&request, slave.id, &result)) {
            if (result.list != nullptr) {
                fip_free_sig_list(result.list);
                free(result.list);
            }
            THROW_BASIC_ERR(ERR_PARSING);
            return false;
        }

        std::error_code ec;
        std::filesystem::create_directories(slave.dep->gen.parent_path(), ec);
        // Write in binary mode so `\n` is not translated to `\r\n` on Windows
        std::ofstream file(slave.dep->gen, std::ios::binary);
        const bool ok = file.is_open() && generate_bindings_file(result.list, file);
        file.close();
        fip_free_sig_list(result.list);
        free(result.list);
        if (!ok) {
            THROW_BASIC_ERR(ERR_PARSING);
            return false;
        }
    }

    is_active = true;
    return true;
}

void FIP::shutdown() {
    if (!is_active && modules.active_count == 0) {
        return;
    }
    PROFILE_SCOPE("FIP shutdown");
    std::lock_guard<std::mutex> lock(mutex);

    if (modules.active_count > 0) {
        fip_msg_t message{};
        message.tag = FIP_MSG_KILL;
        message.u.kill.reason = FIP_KILL_FINISH;
        fip_master_broadcast_message(&message);
#ifndef _WIN32
        const timespec sleep_100ms = {.tv_sec = 0, .tv_nsec = 100000000};
        nanosleep(&sleep_100ms, NULL);
#endif
        fip_master_cleanup();
        fip_terminate_all_slaves(&modules);
        modules = {};
    }
    if (build_results.count > 0) {
        fip_free_build_results(&build_results);
    }
    dependency_slaves.clear();
    generated_types.clear();
    is_active = false;
    fip_print(MASTER_ID, FIP_INFO, "Master shutting down");
}

bool FIP::convert_type(fip_type_t *dest, const std::shared_ptr<Type> &src, const bool is_mutable) {
    dest->is_mutable = is_mutable;
    switch (src->get_variation()) {
        default:
            // Unsupported type, return false
            return false;
        case Type::Variation::ARRAY: {
            const auto *type = src->as<ArrayType>();
            if (!type->sizes.has_value()) {
                // Only static arrays are allowed, dynamic arrays are not allowed
                return false;
            }
            size_t size = 1;
            for (const size_t len : type->sizes.value()) {
                size *= len;
            }
            dest->tag = FIP_TYPE_ARRAY;
            dest->u.array.size = size;
            dest->u.array.base_type = static_cast<fip_type_t *>(malloc(sizeof(fip_type_t)));
            if (!convert_type(dest->u.array.base_type, type->type, is_mutable)) {
                return false;
            }
            break;
        }
        case Type::Variation::PRIMITIVE: {
            const auto *type = src->as<PrimitiveType>();
            dest->tag = FIP_TYPE_PRIMITIVE;

            // Map primitive type string to enum
            const std::string type_str = type->to_string();
            if (type_str == "u8") {
                dest->u.prim = FIP_U8;
            } else if (type_str == "u16") {
                dest->u.prim = FIP_U16;
            } else if (type_str == "u32") {
                dest->u.prim = FIP_U32;
            } else if (type_str == "u64") {
                dest->u.prim = FIP_U64;
            } else if (type_str == "i8") {
                dest->u.prim = FIP_I8;
            } else if (type_str == "i16") {
                dest->u.prim = FIP_I16;
            } else if (type_str == "i32") {
                dest->u.prim = FIP_I32;
            } else if (type_str == "i64") {
                dest->u.prim = FIP_I64;
            } else if (type_str == "f32") {
                dest->u.prim = FIP_F32;
            } else if (type_str == "f64") {
                dest->u.prim = FIP_F64;
            } else if (type_str == "bool") {
                dest->u.prim = FIP_BOOL;
            } else if (type_str == "str") {
                dest->u.prim = FIP_STR;
            } else {
                // Unknown primitive type
                return false;
            }
            break;
        }
        case Type::Variation::DATA: {
            const auto *type = src->as<DataType>();
            // A data-type is just a struct and will be handled as such
            const DataNode *data_node = type->data_node;

            // If this data definition is already being expanded further up the tree then this is a self-reference: emit a
            // `recursive(levels_back)` marker pointing at the ancestor frame instead of recursing forever.
            for (size_t i = 0; i < conversion_depth; i++) {
                if (conversion_stack[i] == data_node) {
                    const size_t levels_back = conversion_depth - i;
                    if (levels_back > 255) {
                        // Too deeply nested to be representable on the wire
                        return false;
                    }
                    dest->tag = FIP_TYPE_RECURSIVE;
                    dest->u.recursive.levels_back = static_cast<uint8_t>(levels_back);
                    return true;
                }
            }
            if (conversion_depth >= MAX_CONVERSION_DEPTH) {
                return false;
            }
            const ConversionFrame frame(data_node);

            dest->tag = FIP_TYPE_STRUCT;
            std::memset(dest->u.struct_t.name, 0, sizeof(dest->u.struct_t.name));
            std::strncpy(dest->u.struct_t.name, data_node->name.c_str(), sizeof(dest->u.struct_t.name) - 1);
            dest->u.struct_t.field_count = static_cast<uint8_t>(data_node->fields.size());
            dest->u.struct_t.fields = static_cast<fip_type_t *>(malloc(sizeof(fip_type_t) * data_node->fields.size()));
            for (uint8_t i = 0; i < dest->u.struct_t.field_count; i++) {
                if (!convert_type(&dest->u.struct_t.fields[i], data_node->fields.at(i).type, true)) {
                    return false;
                }
            }
            break;
        }
        case Type::Variation::TUPLE: {
            const auto *type = src->as<TupleType>();
            // A tuple-type is just a struct under the hood annyway
            dest->tag = FIP_TYPE_STRUCT;
            std::memset(dest->u.struct_t.name, 0, sizeof(dest->u.struct_t.name));
            dest->u.struct_t.field_count = static_cast<uint8_t>(type->types.size());
            dest->u.struct_t.fields = static_cast<fip_type_t *>(malloc(sizeof(fip_type_t) * type->types.size()));
            for (uint8_t i = 0; i < dest->u.struct_t.field_count; i++) {
                if (!convert_type(&dest->u.struct_t.fields[i], type->types.at(i), true)) {
                    return false;
                }
            }
            break;
        }
        case Type::Variation::OPAQUE: {
            const auto *type = src->as<OpaqueType>();
            if (type->name.has_value()) {
                dest->tag = FIP_TYPE_OPAQUE;
                memcpy(dest->u.opaque.name, type->name.value().data(), type->name.value().size());
                dest->u.opaque.name[type->name.value().size()] = '\0';
            } else {
                dest->tag = FIP_TYPE_PTR;
                dest->u.ptr.base_type = static_cast<fip_type_t *>(malloc(sizeof(fip_type_t)));
                dest->u.ptr.base_type->tag = FIP_TYPE_PRIMITIVE;
                dest->u.ptr.base_type->is_mutable = true;
                dest->u.ptr.base_type->u.prim = FIP_VOID;
            }
            break;
        }
        case Type::Variation::POINTER: {
            const auto *type = src->as<PointerType>();
            // A pointer type is essentially just the base type encoded but with a pointer type tag.
            dest->tag = FIP_TYPE_PTR;
            dest->u.ptr.base_type = static_cast<fip_type_t *>(malloc(sizeof(fip_type_t)));
            if (!convert_type(dest->u.ptr.base_type, type->base_type, is_mutable)) {
                return false;
            }
            break;
        }
        case Type::Variation::ENUM: {
            const auto *type = src->as<EnumType>();
            const EnumNode *enum_node = type->enum_node;
            dest->tag = FIP_TYPE_ENUM;
            std::memset(dest->u.enum_t.name, 0, sizeof(dest->u.enum_t.name));
            std::strncpy(dest->u.enum_t.name, enum_node->name.c_str(), sizeof(dest->u.enum_t.name) - 1);
            // TODO: For now all enums in Flint are i32
            dest->u.enum_t.bit_width = 32;
            dest->u.enum_t.is_signed = true;
            ASSERT(enum_node->values.size() <= 255);
            dest->u.enum_t.value_count = type->enum_node->values.size();
            dest->u.enum_t.values = static_cast<fip_type_enum_value_t *>(          //
                malloc(sizeof(fip_type_enum_value_t) * dest->u.enum_t.value_count) //
            );
            for (size_t i = 0; i < enum_node->values.size(); i++) {
                dest->u.enum_t.values[i].is_signed = false;
                dest->u.enum_t.values[i].value = enum_node->values.at(i).second;
            }
            break;
        }
        case Type::Variation::VECTOR: {
            const auto *type = src->as<VectorType>();
            // A vector-type will be handled just as a struct type and nothing more
            dest->tag = FIP_TYPE_STRUCT;
            std::memset(dest->u.struct_t.name, 0, sizeof(dest->u.struct_t.name));
            dest->u.struct_t.field_count = static_cast<uint8_t>(type->width);
            dest->u.struct_t.fields = static_cast<fip_type_t *>(malloc(sizeof(fip_type_t) * type->width));
            for (uint8_t i = 0; i < dest->u.struct_t.field_count; i++) {
                if (!convert_type(&dest->u.struct_t.fields[i], type->base_type, true)) {
                    return false;
                }
            }
            break;
        }
    }
    return true;
}

bool FIP::generate_bindings_file(fip_sig_list_t *list, std::ostream &file) {
    for (size_t i = 0; i < list->count; i++) {
        switch (list->sigs[i].tag) {
            case FIP_SIG_UNKNOWN:
                THROW_BASIC_ERR(ERR_PARSING);
                break;
            case FIP_SIG_ALIAS: {
                fip_sig_alias_t *const alias = &list->sigs[i].u.alias;
                if (alias->type.tag == FIP_TYPE_NAMED && strcmp(alias->name, alias->type.u.named.name) == 0) {
                    // That would be an aliased alias of itself so it doesn't make any sense, so something like 'type ABC ABC'
                    break;
                }
                std::stringstream base_stream;
                FIP::generate_fip_type(&alias->type, base_stream, false);
                const std::string base_type_str = base_stream.str();
                if (base_type_str == "opaque") {
                    // Opaque aliases are emitted as named opaques
                    file << "opaque " << alias->name << ";\n";
                    break;
                }
                file << "type " << alias->name << " " << base_type_str << "\n";
                break;
            }
            case FIP_SIG_FUNCTION: {
                fip_sig_fn_t *const fn = &list->sigs[i].u.fn;
                file << "extern def " << fn->name << "(";
                for (size_t j = 0; j < fn->args_len; j++) {
                    if (j > 0) {
                        file << ", ";
                    }
                    if (fn->args[j].type.is_mutable) {
                        file << "mut ";
                    } else {
                        file << "const ";
                    }
                    FIP::generate_fip_type(&fn->args[j].type, file, true);
                    if (keywords.find(fn->args[j].name) != keywords.end()) {
                        file << " _" << fn->args[j].name;
                    } else {
                        file << " " << fn->args[j].name;
                    }
                }
                file << ")";
                if (fn->rets_len > 0) {
                    file << " -> ";
                }
                if (fn->rets_len > 1) {
                    file << "(";
                }
                for (size_t j = 0; j < fn->rets_len; j++) {
                    if (j > 0) {
                        file << ", ";
                    }
                    FIP::generate_fip_type(&fn->rets[j], file, true);
                }
                if (fn->rets_len > 1) {
                    file << ")";
                }
                file << ";\n";
                break;
            }
            case FIP_SIG_DATA: {
                fip_sig_data_t *const data = &list->sigs[i].u.data;
                // Check if the data could be a vector-type instead, emit a type alias for that case
                if (data->field_count > 0 && data->fields[0].type.tag == FIP_TYPE_PRIMITIVE) {
                    bool is_vector = true;
                    const fip_type_prim_e prim_type = data->fields[0].type.u.prim;
                    for (size_t j = 1; j < data->field_count; j++) {
                        if (data->fields[j].type.tag != FIP_TYPE_PRIMITIVE) {
                            is_vector = false;
                            break;
                        }
                        if (data->fields[j].type.u.prim != prim_type) {
                            is_vector = false;
                            break;
                        }
                    }
                    if (is_vector &&                //
                        (prim_type == FIP_U8        //
                            || prim_type == FIP_I32 //
                            || prim_type == FIP_I64 //
                            || prim_type == FIP_F32 //
                            || prim_type == FIP_F64 //
                            )                       //
                    ) {
                        std::string type_str;
                        bool is_valid = true;
                        switch (prim_type) {
                            default:
                                break;
                            case FIP_U8:
                                type_str = "u8x";
                                break;
                            case FIP_I32:
                                type_str = "i32x";
                                break;
                            case FIP_I64:
                                type_str = "i64x";
                                break;
                            case FIP_F32:
                                type_str = "f32x";
                                break;
                            case FIP_F64:
                                type_str = "f64x";
                                break;
                        }
                        type_str += std::to_string(data->field_count);
                        if (is_valid && !type_str.empty() && Type::get_type_from_str(type_str).has_value()) {
                            file << "type " << data->name << " " << type_str << "\n";
                            break;
                        }
                        generated_types[data->name] = Type::Variation::VECTOR;
                    }
                }
                file << "data " << data->name << ":\n";
                for (size_t j = 0; j < data->field_count; j++) {
                    fip_sig_data_field_t *const field = &data->fields[j];
                    file << "\t";
                    FIP::generate_fip_type(&field->type, file, false);
                    if (keywords.find(field->name) != keywords.end()) {
                        file << " _" << field->name << ";\n";
                    } else {
                        file << " " << field->name << ";\n";
                    }
                }
                file << "\n";
                generated_types[data->name] = Type::Variation::DATA;
                break;
            }
            case FIP_SIG_ENUM: {
                fip_sig_enum_t *const enum_t = &list->sigs[i].u.enum_t;
                file << "enum " << enum_t->name << ":\n";
                for (size_t j = 0; j < enum_t->value_count; j++) {
                    fip_sig_enum_value_t *const value = &enum_t->values[j];
                    file << "\t" << value->tag << " = ";
                    if (value->value.is_signed) {
                        file << "-";
                    }
                    file << std::to_string(value->value.value);
                    if (j + 1 == enum_t->value_count) {
                        file << ";\n";
                    } else {
                        file << ",\n";
                    }
                }
                file << "\n";
                generated_types[enum_t->name] = Type::Variation::ENUM;
                break;
            }
            case FIP_SIG_OPAQUE: {
                fip_sig_opaque_t *const opaque = &list->sigs[i].u.opaque;
                file << "opaque " << opaque->name << ";\n";
                break;
            }
        }
    }
    return true;
}

void FIP::generate_fip_type(fip_type_t *type, std::ostream &file, const bool is_fn_type) {
    switch (type->tag) {
        case FIP_TYPE_PRIMITIVE:
            switch (type->u.prim) {
                case FIP_VOID:
                    file << "void";
                    break;
                case FIP_U8:
                    file << "u8";
                    break;
                case FIP_U16:
                    file << "u16";
                    break;
                case FIP_U32:
                    file << "u32";
                    break;
                case FIP_U64:
                    file << "u64";
                    break;
                case FIP_I8:
                    file << "i8";
                    break;
                case FIP_I16:
                    file << "i16";
                    break;
                case FIP_I32:
                    file << "i32";
                    break;
                case FIP_I64:
                    file << "i64";
                    break;
                case FIP_F32:
                    file << "f32";
                    break;
                case FIP_F64:
                    file << "f64";
                    break;
                case FIP_BOOL:
                    file << "bool";
                    break;
                case FIP_STR:
                    file << "str";
                    break;
            }
            break;
        case FIP_TYPE_PTR:
            if (type->u.ptr.base_type->tag == FIP_TYPE_PTR) {
                FIP::generate_fip_type(type->u.ptr.base_type->u.ptr.base_type, file, is_fn_type);
                file << "[]";
            } else if (type->u.ptr.base_type->tag == FIP_TYPE_PRIMITIVE && type->u.ptr.base_type->u.prim == FIP_VOID) {
                // The `void*` type resolves to `opaque` in Flint
                file << "opaque";
            } else if (is_fn_type) {
                FIP::generate_fip_type(type->u.ptr.base_type, file, is_fn_type);
                file << "*";
            } else if (type->u.ptr.base_type->tag == FIP_TYPE_STRUCT) {
                // Just emit the base type itself and nothing more
                FIP::generate_fip_type(type->u.ptr.base_type, file, is_fn_type);
            } else {
                file << "opaque";
            }
            break;
        case FIP_TYPE_STRUCT: {
            const fip_type_struct_t *struct_t = &type->u.struct_t;
            const size_t type_len = strlen(struct_t->name);
            if (type_len > 0) {
                file << struct_t->name;
                break;
            }
            file << "data[";
            for (size_t i = 0; i < struct_t->field_count; i++) {
                if (i > 0) {
                    file << ", ";
                }
                FIP::generate_fip_type(&struct_t->fields[i], file, false);
            }
            file << "]";
            break;
        }
        case FIP_TYPE_RECURSIVE: {
            // A recursive marker has no Flint source representation in a bindings file
            THROW_BASIC_ERR(ERR_PARSING);
            break;
        }
        case FIP_TYPE_NAMED: {
            const fip_type_named_t *named = &type->u.named;
            file << named->name;
            break;
        }
        case FIP_TYPE_ENUM: {
            const fip_type_enum_t *enum_t = &type->u.enum_t;
            const size_t type_len = strlen(enum_t->name);
            if (type_len > 0) {
                file << enum_t->name;
                break;
            }
            file << "enum(";
            file << (enum_t->is_signed ? "i" : "u");
            file << std::to_string(enum_t->bit_width);
            file << "){";
            for (size_t i = 0; i < enum_t->value_count; i++) {
                if (i > 0) {
                    file << ", ";
                }
                if (enum_t->values[i].is_signed) {
                    file << "-";
                }
                file << std::to_string(enum_t->values[i].value);
            }
            file << "}";
            break;
        }
        case FIP_TYPE_ARRAY: {
            const fip_type_array_t *a = &type->u.array;
            FIP::generate_fip_type(a->base_type, file, false);
            file << "[";
            file << std::to_string(a->size);
            file << "]";
            break;
        }
        case FIP_TYPE_OPAQUE: {
            const fip_type_opaque_t *o = &type->u.opaque;
            file << o->name;
            break;
        }
    }
}

bool FIP::send_build_request() {
    if (!FIP_ENABLED || !is_active) {
        return true;
    }
    PROFILE_SCOPE("FIP build request");
    std::lock_guard<std::mutex> lock(mutex);

    if (build_results.count > 0) {
        fip_free_build_results(&build_results);
    }

    fip_msg_t request{};
    request.tag = FIP_MSG_BUILD_REQUEST;
    fip_msg_build_request_t *build_request = &request.u.build_req;

    // Split `target_triple()` (e.g. "x86_64-linux-gnu") into the FIP target fields
    const std::string triple(target_triple());
    const size_t first_sep = triple.find('-');
    const size_t second_sep = first_sep == std::string::npos ? std::string::npos : triple.find('-', first_sep + 1);
    const std::string arch = triple.substr(0, first_sep);
    const std::string sys = first_sep == std::string::npos ? "" : triple.substr(first_sep + 1, second_sep - first_sep - 1);
    const std::string abi = second_sep == std::string::npos ? "" : triple.substr(second_sep + 1);
    std::strncpy(build_request->target.arch, arch.data(), sizeof(build_request->target.arch) - 1);
    std::strncpy(build_request->target.sys, sys.data(), sizeof(build_request->target.sys) - 1);
    std::strncpy(build_request->target.abi, abi.data(), sizeof(build_request->target.abi) - 1);

    if (!fip_master_build_request(&request, &build_results)) {
        fip_free_build_results(&build_results);
        THROW_ERR(ErrExternCompilationFailed, ERR_GENERATING);
        return false;
    }
    return true;
}

std::optional<FIP::BuildArtifacts> FIP::gather_build_artifacts() {
    if (!FIP_ENABLED || !is_active) {
        return BuildArtifacts{};
    }
    std::lock_guard<std::mutex> lock(mutex);

    BuildArtifacts artifacts;
    for (uint32_t i = 0; i < build_results.count; i++) {
        const fip_build_result_t &result = build_results.results[i];
        for (uint32_t j = 0; j < result.artifact_count; j++) {
            artifacts.artifacts.emplace_back(result.artifacts[j]);
        }
        for (uint32_t j = 0; j < result.flag_count; j++) {
            artifacts.flags.emplace_back(result.flags[j]);
        }
    }
    return artifacts;
}
