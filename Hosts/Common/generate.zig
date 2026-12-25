const std = @import("std");
const Io = std.Io;
const Writer = Io.Writer;

// This profile is deliberately tied to the player's unmodified v1.4 build 543.
const retail_sha256 = "c1e17f4c85ab5e1663d5f5c247ca19b489804c204ed06373c8fda01394804a47";
const image_base = 0x400000;

fn integer(comptime T: type, bytes: []const u8, offset: usize) T {
    return std.mem.readInt(T, bytes[offset..][0..@sizeOf(T)], .little);
}

const Image = struct {
    bytes: []const u8,
    optional: usize,
    section_table: usize,
    section_count: usize,

    fn init(bytes: []const u8) !Image {
        const coff = integer(u32, bytes, 0x3c) + 4;
        const optional = coff + 20;
        if (integer(u16, bytes, optional) != 0x10b or
            integer(u32, bytes, optional + 28) != image_base or
            integer(u32, bytes, optional + 16) != 0x110a88)
            return error.UnsupportedReleaseLayout;
        return .{
            .bytes = bytes,
            .optional = optional,
            .section_table = optional + integer(u16, bytes, coff + 16),
            .section_count = integer(u16, bytes, coff + 2),
        };
    }

    fn rvaOffset(image: Image, rva: u32) usize {
        if (rva < image.headerSize()) return rva;
        for (0..image.section_count) |index| {
            const section = image.section_table + index * 40;
            const start = integer(u32, image.bytes, section + 12);
            const raw_size = integer(u32, image.bytes, section + 16);
            if (rva >= start and rva - start < raw_size)
                return integer(u32, image.bytes, section + 20) + (rva - start);
        }
        // All addresses below come from the already fingerprinted image.
        unreachable;
    }

    fn word(image: Image, va: u32) u32 {
        return integer(u32, image.bytes, image.rvaOffset(va - image_base));
    }

    fn byte(image: Image, va: u32) u8 {
        return image.bytes[image.rvaOffset(va - image_base)];
    }

    fn call(image: Image, va: u32) u32 {
        return va +% 5 +% image.word(va + 1);
    }

    fn string(image: Image, rva: u32) []const u8 {
        return std.mem.sliceTo(image.bytes[image.rvaOffset(rva)..], 0);
    }

    fn headerSize(image: Image) u32 {
        return integer(u32, image.bytes, image.optional + 60);
    }

    fn imports(image: Image, out: *Writer, bindings: bool) !void {
        const import_rva = integer(u32, image.bytes, image.optional + 104);
        var descriptor = image.rvaOffset(import_rva);
        while (integer(u32, image.bytes, descriptor + 12) != 0) : (descriptor += 20) {
            const dll = image.string(integer(u32, image.bytes, descriptor + 12));
            const stem = dll[0 .. std.mem.indexOfScalar(u8, dll, '.') orelse dll.len];
            const lookup = integer(u32, image.bytes, descriptor);
            const iat = integer(u32, image.bytes, descriptor + 16);
            const table = image.rvaOffset(if (lookup == 0) iat else lookup);
            var index: u32 = 0;
            while (true) : (index += 1) {
                const entry = integer(u32, image.bytes, table + index * 4);
                if (entry == 0) break;
                var ordinal_name: [256]u8 = undefined;
                const name = if (entry & 0x80000000 != 0)
                    try std.fmt.bufPrint(&ordinal_name, "{s}_{d}", .{ stem, entry & 0xffff })
                else
                    image.string(entry + 2);
                if (bindings) {
                    try out.print("    {{\"{s}\", 0x{x}, missing_{s}}},\n", .{ name, image_base + iat + index * 4, name });
                } else {
                    try out.print("static void missing_{s}(void) {{ host_fail(\"Unsupported service: {s} at %p\", __builtin_return_address(0)); }}\n", .{ name, name });
                }
            }
        }
    }

    fn release(image: Image, out: *Writer, digest: *const [32]u8) !void {
        try out.print("enum {{ BASE = {d}, IMAGE_SIZE = {d}, SOURCE_SIZE = {d},\n       ENTRY = {d}, HEADER_SIZE = {d} }};\n", .{
            image_base,
            integer(u32, image.bytes, image.optional + 56),
            image.bytes.len,
            image_base + integer(u32, image.bytes, image.optional + 16),
            image.headerSize(),
        });
        try out.writeAll("static const unsigned char digest[] = { ");
        for (digest, 0..) |value, index| {
            if (index != 0) try out.writeByte(',');
            try out.print("{d}", .{value});
        }
        try out.writeAll(" };\nstatic const struct Section sections[] = {\n");
        for (0..image.section_count) |index| {
            const section = image.section_table + index * 40;
            if (std.mem.eql(u8, std.mem.sliceTo(image.bytes[section..][0..8], 0), ".reloc")) continue;
            const flags = integer(u32, image.bytes, section + 36);
            const protection = if (flags & 0x20000000 != 0) " | PROT_EXEC" else if (flags & 0x80000000 != 0) " | PROT_WRITE" else "";
            try out.print("    {{0x{x}, 0x{x}, 0x{x}, 0x{x}, PROT_READ{s}}},\n", .{
                image_base + integer(u32, image.bytes, section + 12),
                integer(u32, image.bytes, section + 20),
                integer(u32, image.bytes, section + 16),
                integer(u32, image.bytes, section + 8),
                protection,
            });
        }
        try out.writeAll("};\n");
        try image.imports(out, false);
        try out.writeAll("static const struct Binding bindings[] = {\n");
        try image.imports(out, true);
        try out.writeAll("};\n");
    }
};

fn constant(out: *Writer, name: []const u8, value: u32) !void {
    try out.print("enum {{ {s} = 0x{x} }};\n", .{ name, value });
}

// Fixed operand locations describe this one verified release, not an x86
// decoder. The small semantic handlers live in menu.h; only their retail
// receivers, call destinations, fields and control tables are extracted here.
fn live(image: Image, out: *Writer) !void {
    const main_panel = image.word(0x495692);
    const single_panel = image.word(0x4958b2);
    if (main_panel - image.word(0x4919c6) != single_panel - image.word(0x491b80) or
        image.word(0x499206) != main_panel)
        return error.InconsistentFrontendReceivers;
    try constant(out, "MAIN_PANEL", main_panel);
    try constant(out, "SINGLE_PANEL", single_panel);

    const menu_vtable = image.word(0x490803);
    const single_vtable = image.word(0x4913ea);
    const menu_event = image.word(menu_vtable + 0x18);
    const single_event = image.word(single_vtable + 0x18);
    const menu_count = @as(u32, image.byte(menu_event + 0x1a)) + 1;
    const single_count = @as(u32, image.byte(single_event + 0x11)) + 1;
    const menu_ids = [_]u32{ 0x157, 0x165, 0x177, 0x187, 0x195, 0x1a7, 0x1b7 };
    const single_ids = [_]u32{ 0x0b, 0x19, 0x2b, 0x3b, 0x49 };
    if (menu_count != menu_ids.len or single_count != single_ids.len)
        return error.InconsistentFrontendControls;
    const menu_init = image.word(menu_vtable + 4);
    const single_init = image.word(single_vtable + 4);
    for (menu_ids, 0..) |operand, index| {
        if (image.byte(menu_init + operand) != index or
            image.call(menu_init + 0x158 + @as(u32, @intCast(index)) * 16) != 0x4953e0)
            return error.InconsistentFrontendControls;
    }
    for (single_ids, 0..) |operand, index| {
        if (image.byte(single_init + operand) != index or
            image.call(single_init + 0x0c + @as(u32, @intCast(index)) * 16) != 0x498fe0)
            return error.InconsistentFrontendControls;
    }
    try constant(out, "MENU_EVENT_SLOT", menu_vtable + 0x18);
    try constant(out, "SINGLE_EVENT_SLOT", single_vtable + 0x18);
    try constant(out, "MENU_BUTTONS", menu_count);
    try constant(out, "SINGLE_BUTTONS", single_count);

    const menu_table = image.word(menu_event + 0x24);
    const single_table = image.word(single_event + 0x1b);
    if (image.word(0x495884) != menu_table or image.word(0x49917b) != single_table)
        return error.InconsistentFrontendControls;
    try out.writeAll("static const uint32_t menu_panels[] = {\n");
    for (0..menu_count - 1) |index| {
        const branch = image.word(menu_table + @as(u32, @intCast(index)) * 4);
        try out.print("    0x{x},\n", .{image.word(branch + 6)});
    }
    try out.writeAll("};\nstatic const uint32_t single_panels[] = {\n");
    for (0..single_count) |index| {
        const branch = image.word(single_table + @as(u32, @intCast(index)) * 4);
        try out.print("    0x{x},\n", .{image.word(branch + @as(u32, if (index == 2) 0x17 else 6))});
    }
    try out.writeAll("};\nstatic const uint32_t single_modes[] = {\n");
    for (0..single_count - 1) |index| {
        const branch = image.word(single_table + @as(u32, @intCast(index)) * 4);
        try out.print("    0x{x},\n", .{image.word(branch + @as(u32, if (index == 2) 0x21 else 0x10))});
    }
    try out.writeAll("};\n");

    const Operand = struct { name: []const u8, address: u32, kind: enum { word, byte, call } = .word };
    const operands = [_]Operand{
        .{ .name = "MENU_HIDE", .address = 0x495888, .kind = .call },
        .{ .name = "MENU_SHOW", .address = 0x495892, .kind = .call },
        .{ .name = "MENU_DIALOG_INIT", .address = 0x4958fd, .kind = .call },
        .{ .name = "MENU_DIALOG_RESET", .address = 0x495907, .kind = .call },
        .{ .name = "MENU_DIALOG_TITLE", .address = 0x495924, .kind = .call },
        .{ .name = "MENU_DIALOG_COUNT", .address = 0x495930, .kind = .call },
        .{ .name = "MENU_DIALOG_CHOICE", .address = 0x495941, .kind = .call },
        .{ .name = "MENU_TEXT_RESET", .address = 0x495962, .kind = .call },
        .{ .name = "MENU_TEXT_SET", .address = 0x495978, .kind = .call },
        .{ .name = "MENU_DIALOG_SELECT", .address = 0x495990, .kind = .call },
        .{ .name = "MENU_MODAL_SHOW", .address = 0x49599f, .kind = .call },
        .{ .name = "MENU_IDLE_RUN", .address = 0x4959cc, .kind = .call },
        .{ .name = "SINGLE_SETUP", .address = 0x4991c8, .kind = .call },
        .{ .name = "MENU_DIALOG", .address = 0x4958f9 },
        .{ .name = "MENU_DIALOG_SLOT", .address = 0x495958 },
        .{ .name = "MENU_TEXT_OFFSET", .address = 0x49595e },
        .{ .name = "MENU_QUIT_TITLE", .address = 0x495919 },
        .{ .name = "MENU_QUIT_CHOICES", .address = 0x49592a, .kind = .byte },
        .{ .name = "MENU_QUIT_YES", .address = 0x495936 },
        .{ .name = "MENU_QUIT_NO", .address = 0x495947 },
        .{ .name = "MENU_QUIT_TEXT", .address = 0x49596e },
        .{ .name = "MENU_REPLY", .address = 0x49598c },
        .{ .name = "MENU_MANAGER", .address = 0x49599b },
        .{ .name = "MENU_TICK_OFFSET", .address = 0x4959a9 },
        .{ .name = "MENU_IDLE_TICKS", .address = 0x4959b7 },
        .{ .name = "MENU_IDLE_SCRIPT", .address = 0x4959c3 },
        .{ .name = "MENU_IDLE_RECEIVER", .address = 0x4959c8 },
        .{ .name = "SINGLE_MODE", .address = 0x49918b },
        .{ .name = "SINGLE_SETUP_RECEIVER", .address = 0x4991c4 },
        .{ .name = "SINGLE_SETUP_ID", .address = 0x4991bf },
    };
    for (operands) |operand| try constant(out, operand.name, switch (operand.kind) {
        .word => image.word(operand.address),
        .byte => image.byte(operand.address),
        .call => image.call(operand.address),
    });
    try out.writeAll("#include \"menu.h\"\n");
}

fn usage() error{InvalidArguments} {
    std.debug.print("Usage: generate <mc.exe> <output-directory>\n", .{});
    return error.InvalidArguments;
}

pub fn main(init: std.process.Init) !void {
    var args = try init.minimal.args.iterateAllocator(init.gpa);
    defer args.deinit();
    _ = args.skip();
    const executable = args.next() orelse return usage();
    const output = args.next() orelse return usage();
    if (args.next() != null) return usage();

    const bytes = try Io.Dir.cwd().readFileAlloc(init.io, executable, init.gpa, .unlimited);
    defer init.gpa.free(bytes);
    var expected: [32]u8 = undefined;
    _ = try std.fmt.hexToBytes(&expected, retail_sha256);
    var actual: [32]u8 = undefined;
    std.crypto.hash.sha2.Sha256.hash(bytes, &actual, .{});
    if (!std.mem.eql(u8, &expected, &actual)) {
        std.log.err("{s}: not the Monopoly Tycoon mc.exe build supported by this profile", .{executable});
        return error.UnsupportedRetailImage;
    }
    const image = try Image.init(bytes);
    var release = Writer.Allocating.init(init.gpa);
    defer release.deinit();
    try image.release(&release.writer, &expected);
    var menu = Writer.Allocating.init(init.gpa);
    defer menu.deinit();
    try live(image, &menu.writer);
    var identity_buffer: [160]u8 = undefined;
    const identity = try std.fmt.bufPrint(&identity_buffer, "#define RETAIL_SIZE {d}\n#define RETAIL_SHA256 \"{s}\"\n", .{ bytes.len, retail_sha256 });

    var directory = try Io.Dir.cwd().createDirPathOpen(init.io, output, .{});
    defer directory.close(init.io);
    try directory.writeFile(init.io, .{ .sub_path = "release.inc", .data = release.written() });
    try directory.writeFile(init.io, .{ .sub_path = "identity.h", .data = identity });
    try directory.writeFile(init.io, .{ .sub_path = "live.inc", .data = menu.written() });
}
