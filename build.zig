const std = @import("std");
const builtin = @import("builtin");
const manifest = @import("build.zig.zon");
const linux = @import("Hosts/Linux/build.zig");
const windows = @import("Hosts/Windows/build.zig");

fn supportedCompiler(version: std.SemanticVersion) bool {
    const minimum = std.SemanticVersion.parse(manifest.minimum_zig_version) catch unreachable;
    return version.pre == null and version.order(minimum) != .lt;
}

comptime {
    if (!supportedCompiler(builtin.zig_version))
        @compileError("Refresh requires stable Zig " ++ manifest.minimum_zig_version ++ " or newer, not a development snapshot");
}

test "stable floor, future releases and development snapshots" {
    const floor = try std.SemanticVersion.parse(manifest.minimum_zig_version);
    try std.testing.expect(supportedCompiler(floor));
    try std.testing.expect(!supportedCompiler(try std.SemanticVersion.parse("0.15.2")));
    var next = std.SemanticVersion{ .major = floor.major, .minor = floor.minor + 1, .patch = 0 };
    try std.testing.expect(supportedCompiler(next));
    next.pre = "dev.1";
    try std.testing.expect(!supportedCompiler(next));
    next.pre = "rc.1";
    try std.testing.expect(!supportedCompiler(next));
}

pub fn build(b: *std.Build) !void {
    const target = b.standardTargetOptions(.{
        .default_target = if (builtin.os.tag == .windows) .{ .abi = .gnu } else .{},
    }).result;
    const game = b.option([]const u8, "game-dir", "Folder containing the original build 543 mc.exe (default: ..)") orelse "..";
    const generator = b.addExecutable(.{
        .name = "refresh-bindings",
        .root_module = b.createModule(.{
            .root_source_file = b.path("Hosts/Common/generate.zig"),
            .target = b.graph.host,
            .optimize = .ReleaseSafe,
        }),
    });
    const generate = b.addRunArtifact(generator);
    generate.addFileArg(b.graph.cwdRelativePath(b.pathJoin(&.{ game, "mc.exe" })));
    const generated = generate.addOutputDirectoryArg("bindings");
    const bindings = b.step("bindings", "Verify mc.exe and generate the retail ABI headers only");
    bindings.dependOn(&b.addInstallDirectory(.{
        .source_dir = generated,
        .install_dir = .prefix,
        .install_subdir = "bindings",
    }).step);

    // The matching source kit can relink a modified FFmpeg without the game.
    // Only the small adapter which consumes the verified link map is prebuilt.
    const relink = b.option(bool, "relink", "Use the matching release kit's local sources and adapter") orelse false;
    const embedded = b.option(bool, "libav", "Build the in-process FFmpeg decoders") orelse true;
    if (relink and !embedded) return error.RelinkRequiresEmbeddedCodecs;
    const inputs = if (relink) null else b.step("relink-inputs", "Stage adapter objects for the corresponding-source kit");
    const headers = if (relink) b.path("relink") else generated;
    const av = if (relink) b.path("ffmpeg") else if (embedded) (try b.dependencyLazy("ffmpeg", .{})).path("") else null;
    if (target.cpu.arch == .x86_64 and target.os.tag == .windows and target.abi == .gnu) {
        const sdl = if (relink) b.path("sdl") else if (b.option([]const u8, "sdl-root", "Local SDL2 MinGW development tree instead of the pinned download")) |root|
            b.graph.cwdRelativePath(root)
        else
            (try b.dependencyLazy("sdl_windows", .{})).path("");
        const mpeg = if (av == null) (try b.dependencyLazy("pl_mpeg", .{})).path("") else null;
        windows.build(b, headers, sdl, mpeg, av, inputs);
    } else if (target.cpu.arch == .x86_64 and target.os.tag == .linux and target.abi == .gnu and
        builtin.os.tag == .linux and builtin.cpu.arch == .x86_64)
    {
        linux.build(b, headers, av, inputs);
    } else {
        b.getInstallStep().dependOn(&b.addFail("Supported targets: native x86-64 Linux (glibc) and x86_64-windows-gnu").step);
    }
    if (inputs) |step| {
        const folder = if (target.os.tag == .windows) "Windows64" else "Linux64";
        step.dependOn(&b.addInstallFile(generated.path(b, "identity.h"), b.pathJoin(&.{ "relink", folder, "identity.h" })).step);
    }
}
