const std = @import("std");

pub fn build(b: *std.Build, generated: std.Build.LazyPath, sdl: std.Build.LazyPath, mpeg: ?std.Build.LazyPath, av: ?std.Build.LazyPath, inputs: ?*std.Build.Step) void {
    const flags = [_][]const u8{
        "-std=gnu11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Wno-unused-parameter",
        b.fmt("-ffile-prefix-map={f}=.", .{b.root}),
    };
    const worker_flags = flags ++ [_][]const u8{
        "-mstackrealign",
        "-fno-strict-aliasing",
    };

    const launcher = executable(b, generated, "MonopolyTycoon-Launcher", .x86_64, &.{
        "Hosts/Windows/launcher.c",
        "Hosts/Windows/platform.c",
    }, &flags);
    linkSdl(b, launcher, sdl.path(b, "x86_64-w64-mingw32"));

    _ = executable(b, generated, "MonopolyTycoon-Refresh", .x86_64, &.{
        "Hosts/Windows/player.c",
        "Hosts/Windows/platform.c",
    }, &flags);

    const engine = executable(b, generated, "MonopolyTycoon-Engine", .x86, &.{
        "Hosts/Windows/platform.c",
        "Hosts/Windows/files.c",
        "Hosts/Windows/win_gl.c",
        "Hosts/Linux/locale.c",
        "Hosts/Linux/window.c",
        "Hosts/Linux/window_input.c",
        "Hosts/Linux/video.c",
        "Hosts/Linux/audio.c",
        "Hosts/Linux/media.c",
        "Hosts/Linux/auction.c",
        "Hosts/Linux/widescreen.c",
    }, &worker_flags);
    if (av) |src| {
        @import("../Common/libav.zig").link(b, engine.root_module, src);
    } else {
        engine.root_module.addCSourceFile(.{ .file = b.path("Hosts/Windows/media.c"), .flags = &worker_flags });
        engine.root_module.addSystemIncludePath(mpeg.?);
        engine.root_module.linkSystemLibrary("mfplat", .{ .use_pkg_config = .no });
        engine.root_module.linkSystemLibrary("mfreadwrite", .{ .use_pkg_config = .no });
    }
    // Leave room below the retail image at 4 MiB for statically linked codecs.
    const base: u32 = if (av != null) 0x40000 else 0x100000;
    engine.image_base = base;
    const adapter = if (inputs) |step| blk: {
        const core = moduleFor(b, generated, .x86);
        core.addSystemIncludePath(sdl.path(b, "i686-w64-mingw32/include/SDL2"));
        core.addCMacro("REFRESH_ENGINE_BASE", b.fmt("0x{x}", .{base}));
        if (av != null) core.addCMacro("REFRESH_LIBAV", "1");
        core.addCSourceFile(.{ .file = b.path("Hosts/Windows/engine.c"), .flags = &worker_flags });
        const object = b.addObject(.{ .name = "engine", .root_module = core });
        object.bundle_compiler_rt = false;
        const file = object.getEmittedBin();
        step.dependOn(&b.addInstallFile(file, "relink/Windows64/engine.obj").step);
        break :blk file;
    } else generated.path(b, "engine.obj");
    engine.root_module.addObjectFile(adapter);
    engine.stack_size = 8388608;
    engine.linker_dynamicbase = false;
    engine.pie = false;
    // Zig's MinGW libc supplies the pthread implementation statically.
    engine.root_module.linkSystemLibrary("pthread", .{ .use_pkg_config = .no });
    linkSdl(b, engine, sdl.path(b, "i686-w64-mingw32"));
}

fn moduleFor(b: *std.Build, generated: std.Build.LazyPath, arch: std.Target.Cpu.Arch) *std.Build.Module {
    const module = b.createModule(.{
        .target = b.resolveTargetQuery(.{
            .cpu_arch = arch,
            .os_tag = .windows,
            .abi = .gnu,
        }),
        .optimize = .ReleaseFast,
        .link_libc = true,
        .strip = true,
        .sanitize_c = .off,
    });
    module.addIncludePath(b.path("Hosts/Windows"));
    module.addIncludePath(b.path("Hosts/Linux"));
    module.addIncludePath(b.path("Hosts/Common"));
    module.addIncludePath(generated);
    module.addCMacro("_WIN32_WINNT", "0x0a00");
    module.addCMacro("SDL_MAIN_HANDLED", "1");
    module.addCMacro("NDEBUG", "1");
    return module;
}

fn executable(
    b: *std.Build,
    generated: std.Build.LazyPath,
    name: []const u8,
    arch: std.Target.Cpu.Arch,
    sources: []const []const u8,
    flags: []const []const u8,
) *std.Build.Step.Compile {
    const module = moduleFor(b, generated, arch);
    module.addCSourceFiles(.{ .files = sources, .flags = flags });
    for ([_][]const u8{
        "bcrypt", "shell32", "ole32", "uuid", "gdi32", "comctl32", "user32",
    }) |library| module.linkSystemLibrary(library, .{ .use_pkg_config = .no });

    const exe = b.addExecutable(.{
        .name = name,
        .root_module = module,
        .linkage = .static,
    });
    exe.subsystem = .windows;
    exe.mingw_unicode_entry_point = true;
    // Zig's PE linker identifies reproducible builds with IMAGE_DEBUG_TYPE_REPRO.
    b.getInstallStep().dependOn(&b.addInstallFile(
        exe.getEmittedBin(),
        b.fmt("Windows64/{s}.exe", .{name}),
    ).step);
    return exe;
}

fn linkSdl(b: *std.Build, exe: *std.Build.Step.Compile, root: std.Build.LazyPath) void {
    exe.root_module.addSystemIncludePath(root.path(b, "include/SDL2"));
    exe.root_module.addObjectFile(root.path(b, "lib/libSDL2.a"));
    for ([_][]const u8{
        "opengl32", "dinput8",  "dxguid",  "dxerr8",   "winmm", "imm32",
        "oleaut32", "setupapi", "version", "advapi32",
    }) |library| exe.root_module.linkSystemLibrary(library, .{ .use_pkg_config = .no });
}
