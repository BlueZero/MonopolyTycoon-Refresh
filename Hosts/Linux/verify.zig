const std = @import("std");

// Same SHA-256 implementation as the build-time retail profile check.
export fn verify_image(image: [*]const u8, size: usize, expected: *const [32]u8) bool {
    var digest: [32]u8 = undefined;
    std.crypto.hash.sha2.Sha256.hash(image[0..size], &digest, .{});
    return std.mem.eql(u8, &digest, expected);
}
