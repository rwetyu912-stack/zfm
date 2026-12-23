const std = @import("std");

pub fn build(b: *std.Build) void {
    const target = b.standardTargetOptions(.{});
    const optimize = b.standardOptimizeOption(.{});

    const root_module = b.createModule(.{
        .root_source_file = b.path("src/main.zig"),
        .target = target,
        .optimize = optimize,
    });
    root_module.link_libc = true;
    root_module.linkSystemLibrary("gtk4", .{});
    root_module.addCSourceFile(.{
        .file = b.path("src/shim.c"),
        .flags = &.{ "-std=c11", "-D_GNU_SOURCE", "-Wall", "-Wextra" },
    });

    const exe = b.addExecutable(.{
        .name = "zfm",
        .root_module = root_module,
    });
    b.installArtifact(exe);

    const run_cmd = b.addRunArtifact(exe);
    run_cmd.step.dependOn(b.getInstallStep());
    run_cmd.addPassthruArgs();
    const run_step = b.step("run", "Run zfm");
    run_step.dependOn(&run_cmd.step);
}
