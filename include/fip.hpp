#pragma once

#ifndef DEBUG_BUILD
#define FIP_QUIET
#endif

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#pragma GCC diagnostic ignored "-Wold-style-cast"
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#define FIP_MASTER
#include "fip.h"
#undef ERROR
#undef OPTIONAL
#undef OPAQUE
#undef INTERFACE
#undef interface
#pragma GCC diagnostic pop

#include "parser/type/type.hpp"

#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <ostream>
#include <string>
#include <vector>

class FunctionNode;

/// @class `FIP`
/// @brief Class to namespace and handle all FIP-related functionality
class FIP {
  public:
    FIP() = delete;

    /// @struct `BuildArtifacts`
    /// @brief The artifacts and linker flags reported by all extern dependencies
    struct BuildArtifacts {
        std::vector<std::filesystem::path> artifacts;
        std::vector<std::string> flags;
    };

    /// @var `is_active`
    /// @brief Whether at least one extern dependency slave is running
    static inline bool is_active = false;

    /// @var `mutex`
    /// @brief Serializes all FIP operations, as the master communicates over one stdio channel per slave
    static inline std::mutex mutex;

    /// @var `modules`
    /// @brief All spawned interop modules with their process IDs
    static inline fip_interop_modules_t modules;

    /// @function `init`
    /// @brief Spawns one slave per extern dependency declared in the package tree and generates each dependency's bindings file
    /// @return `bool` Whether initialization succeeded
    static bool init();

    /// @function `shutdown`
    /// @brief Sends the kill message to all slaves, cleans up the master and clears all generated state
    static void shutdown();

    /// @function `convert_type`
    /// @brief Converts a given type to a FIP type which other FIP modules can understand
    ///
    /// @param `dest` The destination FIP type
    /// @param `src` The source Flint type
    /// @param `is_mutable` Whether the given type is mutable
    /// @return `bool` Whether conversion was successful
    static bool convert_type(fip_type_t *dest, const std::shared_ptr<Type> &src, const bool is_mutable);

    /// @function `generate_bindings_file`
    /// @brief Generates a bindings file from a list of signatures
    ///
    /// @param `list` The list of signatures from which to generate the bindings file from
    /// @param `file` The bindings file stream file to fill
    /// @return `bool` Whether the bindings file was generated successfully
    ///
    /// @note This function frees the contents of the list as it goes, so the list will be "empty" after the call
    static bool generate_bindings_file(fip_sig_list_t *list, std::ostream &file);

    /// @function `generate_fip_type`
    /// @brief Appends the Flint source representation of a FIP type to the given stream
    ///
    /// @param `type` The type to render
    /// @param `file` The stream to append to
    /// @param `is_fn_type` Whether the type is contained inside a function signature
    static void generate_fip_type(fip_type_t *type, std::ostream &file, const bool is_fn_type);

    /// @function `send_build_request`
    /// @brief Asks every extern dependency to build its sources for the current target
    /// @return `bool` Whether every dependency built successfully
    static bool send_build_request();

    /// @function `gather_build_artifacts`
    /// @brief Returns the object paths and linker flags reported by the extern dependencies
    /// @return `std::optional<BuildArtifacts>` The artifacts, `std::nullopt` if the build failed
    static std::optional<BuildArtifacts> gather_build_artifacts();
};
