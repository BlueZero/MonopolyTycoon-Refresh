const std = @import("std");
const profile = @import("libav_profile.zig");
const Build = std.Build;

// The package has no Zig build. Use upstream's selected C objects and feature
// probes for our two targets, without running a POSIX configure script on Windows.
fn configure(b: *Build, win: bool) Build.LazyPath {
    const files = b.addWriteFiles();
    var config: std.ArrayList(u8) = .empty;
    const allocator = b.allocator;
    config.appendSlice(allocator,
        \\#pragma once
        \\#define FFMPEG_CONFIGURATION "Refresh: file, asf/mpegps, wmav2/mp2/mpeg1video, small, C only"
        \\#define FFMPEG_LICENSE "LGPL version 2.1 or later"
        \\#define CONFIG_THIS_YEAR 2026
        \\#define CC_IDENT __clang_version__
        \\#define BUILDSUF ""
        \\#define SWS_MAX_FILTER_SIZE 256
        \\#ifdef _WIN32
        \\#define OS_NAME mingw32
        \\#define EXTERN_PREFIX "_"
        \\#define EXTERN_ASM _
        \\#define SLIBSUF ".dll"
        \\#else
        \\#define OS_NAME linux
        \\#define EXTERN_PREFIX ""
        \\#define EXTERN_ASM
        \\#define SLIBSUF ".so"
        \\#endif
        \\
    ) catch @panic("OOM");
    for ([_][]const u8{ profile.enabled, profile.disabled, profile.posix, profile.win32 }, [_]bool{ true, false, !win, win }) |group, enabled| {
        var tokens = std.mem.tokenizeAny(u8, group, " \n");
        while (tokens.next()) |name| config.print(allocator, "#define {s} {d}\n", .{ name, @intFromBool(enabled) }) catch @panic("OOM");
    }
    _ = files.add("config.h", config.items);
    _ = files.add("config_components.h", "#include \"config.h\"\n");
    _ = files.add("libavutil/avconfig.h", "#define AV_HAVE_BIGENDIAN 0\n#define AV_HAVE_FAST_UNALIGNED 0\n");
    _ = files.add("libavutil/ffversion.h", "#define FFMPEG_VERSION \"9.1\"\n");
    _ = files.add("libavcodec/codec_list.c", "static const FFCodec *const codec_list[] = {&ff_mpeg1video_decoder, &ff_mp2_decoder, &ff_wmav2_decoder, NULL};\n");
    _ = files.add("libavcodec/parser_list.c", "static const FFCodecParser *const parser_list[] = {&ff_mpegaudio_parser, &ff_mpegvideo_parser, NULL};\n");
    _ = files.add("libavcodec/bsf_list.c", "static const FFBitStreamFilter *const bitstream_filters[] = {&ff_source_bsf, &ff_sink_bsf, NULL};\n");
    // MPEG-PS probes the elementary video stream before choosing the parser.
    _ = files.add("libavformat/demuxer_list.c", "static const FFInputFormat *const demuxer_list[] = {&ff_asf_demuxer, &ff_mpegps_demuxer, &ff_mpegvideo_demuxer, NULL};\n");
    _ = files.add("libavformat/muxer_list.c", "static const FFOutputFormat *const muxer_list[] = {NULL};\n");
    _ = files.add("libavformat/protocol_list.c", "static const URLProtocol *const url_protocols[] = {&ff_file_protocol, NULL};\n");
    return files.getDirectory();
}

pub fn link(b: *Build, player: *Build.Module, src: Build.LazyPath) void {
    const target = player.resolved_target.?;
    const win = target.result.os.tag == .windows;
    const headers = configure(b, win);
    const codec = b.createModule(.{
        .target = target,
        .optimize = .ReleaseSmall,
        .strip = true,
        .pic = !win,
        .link_libc = true,
        .sanitize_c = .off,
    });
    codec.addIncludePath(headers);
    codec.addIncludePath(src);
    if (win) codec.addIncludePath(src.path(b, "compat/stdbit"));
    const flags = [_][]const u8{
        "-std=gnu17",
        "-DHAVE_AV_CONFIG_H",
        "-fno-strict-aliasing",
        "-ffunction-sections",
        "-fdata-sections",
        "-fno-math-errno",
        "-D_ISOC11_SOURCE",
        "-D_FILE_OFFSET_BITS=64",
        "-D_LARGEFILE_SOURCE",
        "-D_POSIX_C_SOURCE=200112",
        "-D_XOPEN_SOURCE=600",
        "-Wno-deprecated-declarations",
        "-Wno-pointer-sign",
        "-Wno-implicit-const-int-float-conversion",
        "-Wno-switch",
        "-Wno-parentheses",
        b.fmt("-ffile-prefix-map={f}=.", .{b.root}),
    };
    const windows_flags = flags ++ [_][]const u8{ "-DWIN32_LEAN_AND_MEAN", "-mstackrealign", "-D_WIN32_WINNT=0x0a00" };
    var sources: std.ArrayList([]const u8) = .empty;
    var names = std.mem.tokenizeAny(u8, profile.sources, " \n");
    while (names.next()) |name| sources.append(b.allocator, name) catch @panic("OOM");
    codec.addCSourceFiles(.{ .root = src, .files = sources.items, .flags = if (win) &windows_flags else &flags });
    const lib = b.addLibrary(.{ .name = "refresh-av", .root_module = codec });
    player.linkLibrary(lib);
    player.addCMacro("REFRESH_LIBAV", "1");
    player.addIncludePath(headers);
    player.addIncludePath(src);
    player.addCSourceFile(.{ .file = b.path("Hosts/Common/av.c"), .flags = &.{ "-std=gnu11", "-O2", "-Wall", "-Wextra" } });
}
