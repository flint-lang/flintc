const std = @import("std");

pub fn build(
    b: *std.Build,
    target: std.Build.ResolvedTarget,
    optimize: std.builtin.OptimizeMode,
    tomlc17_source: ?[]const u8,
) !*std.Build.Step.Compile {
    var toml_src_dir: std.Build.LazyPath = undefined;
    var toml_source: std.Build.LazyPath = undefined;
    var toml_header: std.Build.LazyPath = undefined;
    if (tomlc17_source) |source| {
        toml_src_dir = b.graph.cwdRelativePath(source);
        toml_source = b.graph.cwdRelativePath(b.fmt("{s}/src/tomlc17.c", .{source}));
        toml_header = b.graph.cwdRelativePath(b.fmt("{s}/src/tomlc17.h", .{source}));
    } else {
        const dep = b.dependency("tomlc17", .{});
        toml_src_dir = dep.path("src");
        toml_source = dep.path("src/tomlc17.c");
        toml_header = dep.path("src/tomlc17.h");
    }

    const lib = b.addLibrary(.{
        .name = "tomlc17",
        .root_module = b.createModule(.{
            .target = target,
            .optimize = optimize,
            .link_libc = true,
            .pic = true,
        }),
        .linkage = .static,
    });
    lib.root_module.addIncludePath(toml_src_dir);
    lib.root_module.addCSourceFile(.{ .file = toml_source });
    lib.installHeader(toml_header, "tomlc17.h");
    return lib;
}
