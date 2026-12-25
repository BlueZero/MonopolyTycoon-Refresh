const std = @import("std");
const Build = std.Build;
const Path = Build.LazyPath;
const flags = [_][]const u8{ "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Wno-unused-parameter" };

// Only this object targets i386. It uses the host's development headers for
// declarations, but must never acquire a guest CRT, loader or shared library.
fn adapter(b: *Build, headers: Path, libav: bool) Path {
    const guest = b.createModule(.{
        .target = b.resolveTargetQuery(.{ .cpu_arch = .x86, .os_tag = .linux, .abi = .gnu }),
        .optimize = .ReleaseFast,
        .link_libc = false,
        .strip = true,
        .pic = false,
        .stack_protector = false,
        .stack_check = false,
    });
    guest.addIncludePath(headers);
    if (libav) guest.addCMacro("REFRESH_LIBAV", "1");
    guest.addIncludePath(b.path("Hosts/Common"));
    guest.addIncludePath(b.path("Hosts/Linux/amd64/freestanding"));
    if (b.option([]const u8, "wine-headers", "Wine SDK directory containing windows.h")) |wine| {
        guest.addSystemIncludePath(b.graph.cwdRelativePath(wine));
    } else {
        guest.addSystemIncludePath(b.graph.cwdRelativePath("/usr/include/wine/windows"));
        guest.addSystemIncludePath(b.graph.cwdRelativePath("/usr/include/wine/wine/windows"));
    }
    const include = b.run(&.{ "pkg-config", "--variable=includedir", "sdl2" });
    guest.addSystemIncludePath(b.graph.cwdRelativePath(b.pathJoin(&.{ std.mem.trimEnd(u8, include, "\r\n"), "SDL2" })));
    guest.addSystemIncludePath(b.graph.cwdRelativePath("/usr/include/x86_64-linux-gnu"));
    guest.addSystemIncludePath(b.graph.cwdRelativePath("/usr/include"));
    guest.addCSourceFiles(.{
        .root = b.path("Hosts/Linux"),
        .files = &.{ "main.c", "kernel.c", "locale.c", "files.c", "window.c", "window_input.c", "video.c", "audio.c", "media.c", "settings.c", "widescreen.c", "auction.c", "crash.c" },
        .flags = &(flags ++ [_][]const u8{ "-ffreestanding", "-fno-asynchronous-unwind-tables", "-fno-strict-aliasing", "-fshort-wchar", "-mstackrealign", "-Wno-ignored-attributes", "-D_GNU_SOURCE", "-D_REENTRANT", "-DREFRESH_GUEST", "-D_FILE_OFFSET_BITS=64", "-U_TIME_BITS", "-U_FORTIFY_SOURCE" }),
    });
    const object = b.addObject(.{ .name = "adapter", .root_module = guest });
    object.bundle_compiler_rt = false;
    const link = b.addSystemCommand(&.{"python3"});
    link.addFileArg(b.path("Hosts/Linux/amd64/link.py"));
    link.addFileArg(object.getEmittedBin());
    link.addFileArg(b.path("Hosts/Linux/amd64/guest.ld"));
    return link.addOutputDirectoryArg("bridge");
}

fn program(b: *Build, name: []const u8, desktop_libs: Path) *Build.Module {
    // Use Zig's versioned glibc headers and linker stubs, not the build
    // machine's libc. The embedded codec module inherits this target.
    const host = b.createModule(.{
        .target = b.resolveTargetQuery(.{
            .cpu_arch = .x86_64,
            .cpu_model = .baseline,
            .os_tag = .linux,
            .abi = .gnu,
            .glibc_version = .{ .major = 2, .minor = 35, .patch = 0 },
        }),
        .optimize = .ReleaseFast,
        .link_libc = true,
        .strip = true,
    });
    host.addLibraryPath(desktop_libs);
    host.linkSystemLibrary("sdl2", .{ .use_pkg_config = .force });
    host.linkSystemLibrary("GL", .{ .use_pkg_config = .no });
    const exe = b.addExecutable(.{ .name = name, .root_module = host });
    exe.pie = true;
    b.getInstallStep().dependOn(&b.addInstallArtifact(exe, .{ .dest_dir = .{ .override = .{ .custom = "Linux64" } } }).step);
    return host;
}

pub fn build(b: *Build, headers: Path, av: ?Path, inputs: ?*Build.Step) void {
    const bridge = if (inputs) |step| blk: {
        const dir = adapter(b, headers, av != null);
        for ([_][]const u8{ "image.o", "calls.inc", "exports.h" }) |name| {
            step.dependOn(&b.addInstallFile(dir.path(b, name), b.pathJoin(&.{ "relink/Linux64", name })).step);
        }
        break :blk dir;
    } else headers;
    // pkg-config normally omits the system library directory. Zig does not
    // search it implicitly when targeting an explicit glibc version.
    const libdir = b.run(&.{ "pkg-config", "--variable=libdir", "sdl2" });
    const desktop_libs = b.graph.cwdRelativePath(std.mem.trimEnd(u8, libdir, "\r\n"));
    const player = program(b, "monopoly-tycoon-linux", desktop_libs);
    if (av) |src| {
        player.addIncludePath(b.path("Hosts/Common"));
        @import("../Common/libav.zig").link(b, player, src);
    }
    player.addIncludePath(bridge);
    player.addObjectFile(bridge.path(b, "image.o"));
    player.addAssemblyFile(b.path("Hosts/Linux/amd64/switch.S"));
    player.addCSourceFiles(.{
        .root = b.path("Hosts/Linux"),
        .files = &.{ "amd64/runtime.c", "amd64/heap.c", "amd64/libc.c", "amd64/threads.c", "amd64/io.c", "amd64/graphics.c", "amd64/sdl.c", "settings.c", "media.c", "crash.c" },
        .flags = &(flags ++ [_][]const u8{ "-DREFRESH_NATIVE", "-D_GNU_SOURCE" }),
    });
    const verifier = b.addObject(.{
        .name = "verify",
        .root_module = b.createModule(.{
            .root_source_file = b.path("Hosts/Linux/verify.zig"),
            .target = player.resolved_target.?,
            .optimize = .ReleaseSmall,
            .pic = true,
            .strip = true,
        }),
    });
    player.addObject(verifier);
    for ([_][]const u8{ "m", "pthread" }) |lib| player.linkSystemLibrary(lib, .{ .use_pkg_config = .no });

    const launcher = program(b, "monopoly-tycoon-launcher", desktop_libs);
    if (av != null) launcher.addCMacro("REFRESH_LIBAV", "1");
    launcher.addIncludePath(headers);
    launcher.linkSystemLibrary("gtk+-3.0", .{ .use_pkg_config = .force });
    launcher.addCSourceFiles(.{
        .root = b.path("Hosts/Linux"),
        .files = &.{ "launcher.c", "configuration.c", "diagnostics.c", "settings.c" },
        .flags = &(flags ++ [_][]const u8{ "-Os", "-DREFRESH_NATIVE" }),
    });
}
