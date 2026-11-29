#include "cli_parser_main.hpp"
#include "fip.hpp"
#include "generator/generator.hpp"
#include "globals.hpp"
#include "package.hpp"
#include "parser/parser.hpp"
#include "profiler.hpp"
#include "resolver/resolver.hpp"

#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/raw_ostream.h>

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>

std::filesystem::path main_file_path;

int main(int argc, char *argv[]) {
    // Parse all the cli arguments
    CLIParserMain clp(argc, argv);
    int result = clp.parse();
    if (result != 0) {
        return result;
    }
#ifdef _WIN32
    // Setting the console output to UTF-8 that the tree characters render correctly
    SetConsoleOutputCP(CP_UTF8);
#endif

    // Print the version if requested
    if (clp.print_version) {
        std::cout << "flintc v" << VERSION << " (" << COMMIT_HASH << ", " << BUILD_DATE << ")";
        if (DEBUG_MODE) {
            std::cout << " [debug]";
        }
        std::cout << std::endl;
        std::cout << " └─ Flint Interop Protocol v" << FIP_MAJOR << "." << FIP_MINOR << "." << FIP_PATCH << std::endl;
        return 0;
    }

    main_file_path = clp.source_file_path;

    Profiler::start_task("ALL");
    if (!Package::init()) {
        Profiler::end_task("ALL");
        return 1;
    }
    if (!FIP::init()) {
        Profiler::end_task("ALL");
        FIP::shutdown();
        return 1;
    }
    const auto &dep_graph = Parser::parse_program(clp.source_file_path, clp.test, clp.parallel, clp.libname);
    if (!dep_graph.has_value()) {
        Parser::clear_instances();
        Profiler::end_task("ALL");
        FIP::shutdown();
        return 1;
    }

    // Generate the C header for the exported functions of a library
    if (clp.libname.has_value() && !Generator::generate_header(std::filesystem::path(clp.libname.value()))) {
        Parser::clear_instances();
        Profiler::end_task("ALL");
        FIP::shutdown();
        return 1;
    }

    // Skip generation if requested
    if (DEBUG_MODE && NO_GENERATION) {
        FIP::shutdown();
        Profiler::end_task("ALL");
        if (PRINT_PROFILE) {
            Profiler::print_results(Profiler::TimeUnit::MICS);
        }
        if (PRINT_CUMULATIVE_PROFILE_RESULTS) {
            Profiler::print_cumulative_stats("total");
        }
        return 0;
    }

    // Ask all extern dependencies to build their sources for the current target
    if (!FIP::send_build_request()) {
        Parser::clear_instances();
        Profiler::end_task("ALL");
        FIP::shutdown();
        return 1;
    }

    // Generate the whole program
    auto program = Generator::generate_program_ir(clp.test ? "test" : "main", dep_graph.value(), clp.test, clp.libname);
    if (!program.has_value()) {
        Parser::clear_instances();
        Profiler::end_task("ALL");
        FIP::shutdown();
        return 1;
    }
    Parser::clear_instances();

    if (clp.emit_ir) {
        PROFILE_SCOPE("Write the ll file");
        std::error_code EC;
        llvm::raw_fd_ostream ll_file(clp.ir_file_path.string(), EC);
        if (!EC) {
            ll_file << Generator::resolve_ir_comments(Generator::get_module_ir_string(program.value().get()));
            ll_file.close();
        }
    } else {
        // Compile the program and output the binary
        if (!NO_BINARY                                                                                                              //
            && !Generator::compile_program(clp.out_file_path, program.value().get(), clp.compile_flags, clp.is_static, clp.libname) //
        ) {
            Resolver::clear();
            FIP::shutdown();
            Profiler::end_task("ALL");
            program.value()->dropAllReferences();
            program.value().reset();
            return 1;
        }
    }

    Resolver::clear();
    FIP::shutdown();
    Profiler::end_task("ALL");
    if (DEBUG_MODE && PRINT_PROFILE) {
        Profiler::print_results(Profiler::TimeUnit::MICS);
    }
    if (PRINT_CUMULATIVE_PROFILE_RESULTS) {
        Profiler::print_cumulative_stats("total");
    }
    program.value()->dropAllReferences();
    program.value().reset();

    if (clp.run) {
        if (DEBUG_MODE) {
            std::cout << "\n"
                      << YELLOW << "[Debug Info] Running the executable '" << clp.out_file_path.string() << "'" << DEFAULT << std::endl;
        }
        std::string system_command = "";
        switch (COMPILATION_TARGET) {
            case Target::x86_64_linux_musl:
                if (!clp.is_static) {
                    const std::string target_path = Parser::get_target_path().string();
                    system_command = target_path + "/ld-musl-x86-64.so.1 --library-path " + target_path + " ";
                }
                system_command += "./" + clp.out_file_path.string();
                break;
            case Target::x86_64_linux_gnu:
                // We only use the dynamic linker from the 'target_path' if we are NOT on NixOS
                // On NixOS, executing `./main` directly is sufficient because: NT_INTERP is /lib64/ld-linux-x86-64.so.2 -> nix-ld shim
                // So by just executing the binary directly it all should work as intended
                if (!clp.is_static && std::getenv("NIX_LD") == nullptr) {
                    const std::string target_path = Parser::get_target_path().string();
                    system_command = target_path + "/ld-linux-x86-64.so.2 --library-path " + target_path + " ";
                }
                system_command += "./" + clp.out_file_path.string();
                break;
            case Target::x86_64_windows_gnu:
                [[fallthrough]];
            case Target::x86_64_windows_msvc:
                system_command = ".\\" + clp.out_file_path.string() + ".exe";
                break;
        }
        if (DEBUG_MODE) {
            std::cout << YELLOW << "[Debug Info] Executing command '" << system_command << "'" << DEFAULT << std::endl;
        }
        return system(system_command.c_str());
    }
    return 0;
}
