#pragma once

#include "assert.hpp"
#include "io.hpp"
#include "profiler.hpp"
#include "tomlc17.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

/// @struct `Package`
/// @brief Struct which represents a Package, both Flint and extern packages
struct Package {
    struct FlintDep;
    struct ExtDep;
    using Root = std::variant<FlintDep, ExtDep>;

    /// @struct `FlintDep`
    /// @brief If `kind` == "flint" then we are dealing with a Flint dependency. Such dependencies contain a `flint.toml` file (`root`)
    /// and potentially contain dependencies and potentially define a `lib` file
    struct FlintDep {
        /// @var `root`
        /// @brief The root of the package contianing the `flint.toml` file
        std::filesystem::path root;

        /// @var `deps`
        /// @brief A map of all dependencies declared in the `flint.toml` file
        std::unordered_map<std::string, Root *> deps;

        /// @var `lib_file`
        /// @brief The 'lib' file declared in the dependency
        std::optional<std::filesystem::path> lib_file;
    };

    /// @struct `ExtDep`
    /// @brief If `kind` != "flint" then we are dealing with extern dependencies of other languages, like `fip-c` for example. Such
    /// dependencies have a config file declared for them, and a root path
    struct ExtDep {
        /// @var `kind`
        /// @brief The kind of the extern interop module used for this extern dependency, like `fip-c` for example
        std::string kind;

        /// @var `root`
        /// @brief The root of the package containing the extern source code, this root will be the CWD of the spawned interop module
        std::filesystem::path root;

        /// @var `config`
        /// @brief Path to the configuration file of this extern dependency, located in `flint/ext/<dep_name>.toml`
        std::filesystem::path config;

        /// @var `gen`
        /// @brief Path to the auto-generated flint file located in `flint/.gen/<dep_name>.ft`
        std::filesystem::path gen;
    };

    /// @var `roots`
    /// @brief A list of all roots of this project. Every parsed file will point to one specific PackageRoot
    static inline std::vector<std::unique_ptr<Root>> roots;

    /// @function `init`
    /// @brief Initializes all packages by parsing the main `flint.toml` file
    static bool init() {
        PROFILE_SCOPE("PackageRoot::init");
        const std::filesystem::path cwd = std::filesystem::current_path();
        const std::filesystem::path main_toml_path = cwd / "flint.toml";
        if (!std::filesystem::is_regular_file(main_toml_path)) {
            // This project does not contain a 'flint.toml' file and thus does not have any dependencies
            return true;
        }

        const std::optional<FlintDep> &result = parse_toml(main_toml_path);
        if (!result.has_value()) {
            return false;
        }
        roots.insert(roots.begin(), std::make_unique<Root>(std::move(result.value())));
        return true;
    }

    /// @function `get_from_path`
    /// @brief Returns the package root of the given Flint file path
    ///
    /// @param `file_path` The path to the `.ft` file currently being looked at
    /// @return `std::optional<Root *>` A pointer to the package root if one was found for this file, nullopt if not found
    static std::optional<Root *> get_from_path(const std::filesystem::path &file_path) {
        std::optional<Root *> best_root = std::nullopt;
        size_t best_length = 0;
        for (const auto &root_ptr : roots) {
            if (std::holds_alternative<ExtDep>(*root_ptr)) {
                // Only Flint dependencies are meant to get their respective root as the `file_path` is explicitely meant to be a Flint file
                continue;
            }
            const FlintDep &dep = std::get<FlintDep>(*root_ptr);
            if (!IO::is_parent_of(dep.root, file_path)) {
                continue;
            }

            std::error_code ec;
            const std::filesystem::path canonical_root = std::filesystem::weakly_canonical(dep.root, ec);
            if (ec) {
                continue;
            }

            const size_t root_length = canonical_root.string().size();
            if (!best_root.has_value() || root_length > best_length) {
                best_root = root_ptr.get();
                best_length = root_length;
            }
        }
        return best_root;
    }

    /// @function `get_lib_file`
    /// @brief Returns the path to the 'lib' file of the dependency from the given 'file_path', to simplify library import resolving
    ///
    /// @param `file_path` The Flint file from which to get the path to one of its dependencies
    /// @param `dep_name` The dependency defined in the 'flint.toml' scoped to the 'file_path' Flint file
    /// @return `std::optional<std::filesystem::path>` The path to the 'lib' file defined in the 'flint.toml' file associated with the
    ///                                                'file_path' Flint file, nullopt of anything failed
    static std::optional<std::filesystem::path> get_lib_file(const std::filesystem::path &file_path, const std::string &dep_name) {
        const std::optional<Root *> root = get_from_path(file_path);
        if (!root.has_value()) {
            // Dependency 'dep_name' cannot be resolved because the package the file is contained in does not have a 'flint.toml' file
            // defined for it
            THROW_BASIC_ERR(ERR_PARSING);
            return std::nullopt;
        }
        ASSERT(std::holds_alternative<FlintDep>(*root.value()));
        for (const auto &[_dep_name, dep_pkg] : std::get<FlintDep>(*root.value()).deps) {
            if (_dep_name != dep_name) {
                continue;
            }
            if (std::holds_alternative<FlintDep>(*dep_pkg)) {
                const FlintDep &dep = std::get<FlintDep>(*dep_pkg);
                if (!dep.lib_file.has_value()) {
                    // Cannot import dependency which does not define a 'lib' file
                    THROW_BASIC_ERR(ERR_PARSING);
                    return std::nullopt;
                }
                return dep.lib_file.value();
            } else {
                const ExtDep &dep = std::get<ExtDep>(*dep_pkg);
                if (!std::filesystem::is_regular_file(dep.gen)) {
                    // The file should have been auto-generated by now... or should it? Maybe we need to send the auto-generation request
                    // here, we will see...
                    THROW_BASIC_ERR(ERR_PARSING);
                    return std::nullopt;
                }
                return dep.gen;
            }
        }
        // Dependency 'dep_name' not found in 'flint.toml' file of the package
        THROW_BASIC_ERR(ERR_PARSING);
        return std::nullopt;
    }

  private:
    static std::optional<FlintDep> parse_toml(const std::filesystem::path &path) {
        if (!std::filesystem::is_regular_file(path)) {
            std::cerr << RED << "Error" << DEFAULT << ": Unable to find file: " << path.string() << std::endl;
            return std::nullopt;
        }
        const std::ifstream toml_ifstream(path, std::ios::binary);
        if (!toml_ifstream.is_open()) {
            std::cerr << RED << "Error" << DEFAULT << ": Unable to open file: " << path.string() << std::endl;
            return std::nullopt;
        }

        std::stringstream ss;
        ss << toml_ifstream.rdbuf();
        const std::string toml_content = ss.str();
        const toml_result_t result = toml_parse(toml_content.data(), toml_content.length());
        if (!result.ok) {
            std::cerr << RED << "Error" << DEFAULT << ": Failed to parse file: " << path.string() << std::endl;
            return std::nullopt;
        }
        const toml_datum_t *root = &result.toptab;
        if (root->type != TOML_TABLE) {
            std::cerr << RED << "Error" << DEFAULT << ": Expected toptab to be a table in file: " << path.string() << std::endl;
            return std::nullopt;
        }

        FlintDep package = {
            .root = path.parent_path(),
            .deps = {},
            .lib_file = std::nullopt,
        };
        const auto *entries = &root->u.tab;
        if (entries->size == 0) {
            return package;
        }
        if (entries->key == NULL or entries->value == NULL) {
            std::cerr << RED << "Error" << DEFAULT << ": Cannot parse malformed toml file: " << path.string() << std::endl;
            return std::nullopt;
        }
        for (size_t i = 0; i < static_cast<size_t>(entries->size); i++) {
            const std::string name(entries->key[i]);
            const toml_datum_t *value = &entries->value[i];

            if (value->type != TOML_TABLE) {
                std::cerr << "Expected section '[" << name << "]' to be a table, but got '" << type_name(value->type) << "'" << std::endl;
                return std::nullopt;
            }
            const auto *fields = &value->u.tab;
            if (fields->size == 0) {
                continue;
            }

            if (name == "config") {
                for (size_t j = 0; j < static_cast<size_t>(fields->size); j++) {
                    const std::string field_name(fields->key[j]);
                    const toml_datum_t *field_value = &fields->value[j];

                    if (field_name == "lib") {
                        package.lib_file = package.root / std::string(field_value->u.str.ptr, field_value->u.str.len);
                    }
                }
                continue;
            } else if (name == "Core") {
                std::cerr << RED << "Error" << DEFAULT << ": The 'flint.toml' file is not allowed to contain a '[Core]' table" << std::endl;
                return std::nullopt;
            }

            std::string kind = "";
            std::optional<std::variant<std::string, std::filesystem::path>> sha256_or_path = std::nullopt;
            for (size_t j = 0; j < static_cast<size_t>(fields->size); j++) {
                const std::string field_name(fields->key[j]);
                const toml_datum_t *field_value = &fields->value[j];

                if (field_name == "kind") {
                    ASSERT(field_value->type == TOML_STRING);
                    ASSERT(kind == "");
                    kind = std::string(field_value->u.str.ptr, field_value->u.str.len);
                } else if (field_name == "sha256") {
                    ASSERT(!sha256_or_path.has_value());
                    ASSERT(field_value->type == TOML_STRING);
                    sha256_or_path = std::string(field_value->u.str.ptr, field_value->u.str.len);
                } else if (field_name == "path") {
                    ASSERT(!sha256_or_path.has_value());
                    ASSERT(field_value->type == TOML_STRING);
                    sha256_or_path = std::filesystem::current_path() / std::string(field_value->u.str.ptr, field_value->u.str.len);
                }
            }
            if (!sha256_or_path.has_value()) {
                // Missing sha256 or path field respectively
                THROW_BASIC_ERR(ERR_PARSING);
                return std::nullopt;
            }
            std::filesystem::path dep_root_dir;
            if (std::holds_alternative<std::string>(sha256_or_path.value())) {
                const std::string sha256 = std::get<std::string>(sha256_or_path.value());
                if (sha256.size() != 64) {
                    std::cerr << RED << "Error" << DEFAULT << ": Field '[" << name << "].sha256' defined in '" << path.string()
                              << "' malformed\n";
                    std::cerr << "       Expected hash to be exactly 64 characters long" << std::endl;
                    return std::nullopt;
                }
                dep_root_dir = std::filesystem::current_path() / "flint" / ".pkg" / sha256;
                if (!std::filesystem::is_directory(dep_root_dir)) {
                    std::cerr << RED << "Error" << DEFAULT << ": Dependency '" << name << "' defined in '" << path.string()
                              << "' not found\n";
                    std::cerr << "       The directory '" << dep_root_dir.string() << "' does not exist\n";
                    std::cerr << "       Have you executed 'flint fetch' yet?" << std::endl;
                    return std::nullopt;
                }
            } else {
                dep_root_dir = std::get<std::filesystem::path>(sha256_or_path.value());
                if (!std::filesystem::is_directory(dep_root_dir)) {
                    std::cerr << RED << "Error" << DEFAULT << ": Path '" << dep_root_dir.string() << "' defined in '" << path.string()
                              << "' not found" << std::endl;
                    return std::nullopt;
                }
            }

            if (kind == "flint") {
                const std::filesystem::path dep_toml_dir = dep_root_dir / "flint.toml";
                if (!std::filesystem::is_regular_file(dep_toml_dir)) {
                    std::cerr << RED << "Error" << DEFAULT << ": Dependency '" << name
                              << "' of kind 'flint' does not contain a 'flint.toml' file" << std::endl;
                    return std::nullopt;
                }
                const std::optional<FlintDep> dep = parse_toml(dep_toml_dir);
                if (!dep.has_value()) {
                    return std::nullopt;
                }
                roots.emplace_back(std::make_unique<Root>(std::move(dep.value())));
                package.deps.emplace(name, roots.back().get());
            } else {
                const std::filesystem::path dep_config_path = std::filesystem::current_path() / "flint" / "ext" / (name + ".toml");
                if (!std::filesystem::is_regular_file(dep_config_path)) {
                    std::cerr << RED << "Error" << DEFAULT << ": Dependency '" << name << "' of kind '" << kind
                              << "' is missing its configuration file at '" << dep_config_path.string() << "'" << std::endl;
                    return std::nullopt;
                }
                const ExtDep dep = {
                    .kind = kind,
                    .root = dep_root_dir,
                    .config = dep_config_path,
                    .gen = std::filesystem::current_path() / "flint" / ".gen" / (name + ".ft"),
                };
                roots.emplace_back(std::make_unique<Root>(std::move(dep)));
                package.deps.emplace(name, roots.back().get());
            }
        }
        return package;
    }

    static std::string_view type_name(const toml_type_t &toml_type) {
        switch (toml_type) {
            case TOML_STRING:
                return "string";
            case TOML_INT64:
                return "number";
            case TOML_FP64:
                return "number";
            case TOML_BOOLEAN:
                return "bool";
            case TOML_ARRAY:
                return "array";
            case TOML_TABLE:
                return "table";
            default:
                return "unknown";
        };
    }
};
