const std = @import("std");

const alloc = std.heap.c_allocator;

// UI bridge (GTK is in shim.c; core logic and filesystem flow in Zig)
extern fn ui_run() c_int;
extern fn ui_set_title(title: [*:0]const u8) void;
extern fn ui_set_path_text(path: [*:0]const u8) void;
extern fn ui_set_status(text: [*:0]const u8) void;
extern fn ui_set_nav_state(can_back: c_int, can_forward: c_int, can_up: c_int) void;
extern fn ui_focus_path_entry() void;
extern fn ui_focus_list() void;
extern fn ui_toggle_hidden() void;
extern fn ui_clear_places() void;
extern fn ui_add_place(icon: [*:0]const u8, label: [*:0]const u8) void;
extern fn ui_clear_list() void;
extern fn ui_add_row(icon: [*:0]const u8, name: [*:0]const u8, size_text: [*:0]const u8, mtime_text: [*:0]const u8) void;
extern fn ui_show_prompt(title: [*:0]const u8, initial: [*:0]const u8, ok_label: [*:0]const u8) void;

// OS / filesystem helpers (small C wrappers so Zig uses libc directly)
const FsInfo = extern struct {
    is_dir: c_int,
    is_file: c_int,
    is_link: c_int,
    size: c_longlong,
    mtime: c_longlong,
};

extern fn fs_opendir(path: [*:0]const u8) ?*anyopaque;
extern fn fs_readdir(handle: *anyopaque) ?[*:0]const u8;
extern fn fs_closedir(handle: *anyopaque) void;
extern fn fs_stat_info(path: [*:0]const u8, out: *FsInfo) c_int;
extern fn fs_realpath(path: [*:0]const u8, out: [*]u8, cap: usize) c_int;
extern fn fs_exists(path: [*:0]const u8) c_int;
extern fn fs_is_text(path: [*:0]const u8) c_int;
extern fn fs_getcwd(out: [*]u8, cap: usize) c_int;
extern fn fs_home() [*c]const u8;
extern fn fs_mkdir(path: [*:0]const u8) c_int;
extern fn fs_create_file(path: [*:0]const u8) c_int;
extern fn fs_rename_path(old_path: [*:0]const u8, new_path: [*:0]const u8) c_int;
extern fn fs_trash(path: [*:0]const u8) c_int;
extern fn fs_spawn_detached(argv: [*]const ?[*:0]const u8) c_int;
extern fn fs_spawn_wait(argv: [*]const ?[*:0]const u8) c_int;
extern fn fs_format_time(mtime: c_longlong, out: [*]u8, cap: usize) void;

const Entry = struct {
    name: [:0]u8,
    name_lower: [:0]u8,
    path: [:0]u8,
    is_dir: bool,
    is_symlink: bool,
    size_text: [24]u8,
    time_text: [24]u8,
};

const Place = struct {
    path: [:0]u8,
};

const PromptKind = enum { none, new_folder, new_file, rename };

var entries: std.ArrayList(Entry) = .empty;
var visible: std.ArrayList(usize) = .empty;
var places: std.ArrayList(Place) = .empty;
var history: std.ArrayList([:0]u8) = .empty;
var clip_paths: std.ArrayList([:0]u8) = .empty;

var initial_path: ?[]const u8 = null;
var current_dir: ?[:0]u8 = null;
var filter_buf: ?[:0]u8 = null;
var hist_index: usize = 0;
var show_hidden: bool = false;
var selected_idx: i32 = -1;
var clip_cut: bool = false;
var prompt_kind: PromptKind = .none;
var prompt_target: ?[:0]u8 = null;

fn dupeZ(s: []const u8) ![:0]u8 {
    const buf = try alloc.allocSentinel(u8, s.len, 0);
    @memcpy(buf, s);
    return buf;
}

fn cstr(p: [*c]const u8) []const u8 {
    if (p == null) return "";
    return std.mem.span(@as([*:0]const u8, @ptrCast(p)));
}

fn homeSlice() []const u8 {
    return cstr(fs_home());
}

fn setStatus(comptime fmt: []const u8, args: anytype) void {
    var buf: [1024]u8 = undefined;
    const msg = std.fmt.bufPrint(buf[0 .. buf.len - 1], fmt, args) catch return;
    buf[msg.len] = 0;
    ui_set_status(@ptrCast(&buf));
}

fn updateTitle() void {
    if (current_dir) |d| {
        var buf: [1024]u8 = undefined;
        const msg = std.fmt.bufPrint(buf[0 .. buf.len - 1], "zfm — {s}", .{d}) catch {
            ui_set_title("zfm");
            return;
        };
        buf[msg.len] = 0;
        ui_set_title(@ptrCast(&buf));
    } else {
        ui_set_title("zfm");
    }
}

fn updateNav() void {
    const can_back: c_int = if (hist_index > 0) 1 else 0;
    const can_forward: c_int = if (hist_index + 1 < history.items.len) 1 else 0;
    const can_up: c_int = if (current_dir) |d| (if (d.len > 1) 1 else 0) else 0;
    ui_set_nav_state(can_back, can_forward, can_up);
}

fn clearEntries() void {
    for (entries.items) |*e| {
        alloc.free(e.name);
        alloc.free(e.name_lower);
        alloc.free(e.path);
    }
    entries.clearRetainingCapacity();
    visible.clearRetainingCapacity();
    selected_idx = -1;
}

fn clearPlaces() void {
    for (places.items) |p| alloc.free(p.path);
    places.clearRetainingCapacity();
}

fn clearClip() void {
    for (clip_paths.items) |p| alloc.free(p);
    clip_paths.clearRetainingCapacity();
}

fn freeFilter() void {
    if (filter_buf) |f| {
        alloc.free(f);
        filter_buf = null;
    }
}

fn freePromptTarget() void {
    if (prompt_target) |p| {
        alloc.free(p);
        prompt_target = null;
    }
}

fn joinPath(dir: []const u8, name: []const u8) ![:0]u8 {
    if (std.mem.eql(u8, dir, "/")) {
        return std.fmt.allocPrintSentinel(alloc, "/{s}", .{name}, 0);
    }
    return std.fmt.allocPrintSentinel(alloc, "{s}/{s}", .{ dir, name }, 0);
}

fn parentPath(path: []const u8) []const u8 {
    if (path.len <= 1) return "/";
    var i: usize = path.len;
    while (i > 1) {
        i -= 1;
        if (path[i] == '/') return path[0..i];
    }
    return "/";
}

fn baseName(path: []const u8) []const u8 {
    if (path.len == 0) return "";
    var end = path.len;
    while (end > 0 and path[end - 1] == '/') end -= 1;
    var start = end;
    while (start > 0 and path[start - 1] != '/') start -= 1;
    return path[start..end];
}

fn fileExt(name: []const u8) []const u8 {
    var i: usize = name.len;
    while (i > 0) {
        i -= 1;
        if (name[i] == '/') return "";
        if (name[i] == '.') {
            if (i == 0) return "";
            return name[i..];
        }
    }
    return "";
}

fn entryLess(_: void, a: Entry, b: Entry) bool {
    if (a.is_dir != b.is_dir) return a.is_dir;
    var i: usize = 0;
    while (i < a.name.len and i < b.name.len) : (i += 1) {
        const ca = std.ascii.toLower(a.name[i]);
        const cb = std.ascii.toLower(b.name[i]);
        if (ca != cb) return ca < cb;
    }
    return a.name.len < b.name.len;
}

fn loadDir(path: []const u8) bool {
    clearEntries();
    const pz = dupeZ(path) catch return false;
    defer alloc.free(pz);

    const handle = fs_opendir(pz.ptr) orelse return false;
    defer fs_closedir(handle);

    while (fs_readdir(handle)) |name_ptr| {
        const name = std.mem.span(name_ptr);
        const name_z = dupeZ(name) catch continue;
        const name_lower = alloc.allocSentinel(u8, name.len, 0) catch {
            alloc.free(name_z);
            continue;
        };
        for (name, 0..) |ch, idx| name_lower[idx] = std.ascii.toLower(ch);
        const full = joinPath(path, name) catch {
            alloc.free(name_z);
            alloc.free(name_lower);
            continue;
        };
        var info: FsInfo = undefined;
        if (fs_stat_info(full.ptr, &info) != 0) {
            alloc.free(name_z);
            alloc.free(name_lower);
            alloc.free(full);
            continue;
        }
        const size_val: u64 = if (info.size < 0) 0 else @intCast(info.size);
        var size_text = std.mem.zeroes([24]u8);
        const size_s = formatSize(size_text[0 .. size_text.len - 1], size_val, info.is_dir != 0);
        size_text[size_s.len] = 0;
        var time_text = std.mem.zeroes([24]u8);
        fs_format_time(info.mtime, &time_text, time_text.len);
        entries.append(alloc, .{
            .name = name_z,
            .name_lower = name_lower,
            .path = full,
            .is_dir = info.is_dir != 0,
            .is_symlink = info.is_link != 0,
            .size_text = size_text,
            .time_text = time_text,
        }) catch {
            alloc.free(name_z);
            alloc.free(name_lower);
            alloc.free(full);
        };
    }

    std.mem.sort(Entry, entries.items, {}, entryLess);
    return true;
}

fn formatSize(buf: []u8, size: u64, is_dir: bool) []const u8 {
    if (is_dir) return "-";
    if (size < 1024) return std.fmt.bufPrint(buf, "{d} B", .{size}) catch "?";
    const units = [_][]const u8{ "KiB", "MiB", "GiB", "TiB" };
    var val: f64 = @floatFromInt(size);
    var idx: usize = 0;
    while (val >= 1024.0 and idx < units.len) : (idx += 1) val /= 1024.0;
    return std.fmt.bufPrint(buf, "{d:.1} {s}", .{ val, units[idx - 1] }) catch "?";
}

fn iconFor(name: []const u8, is_dir: bool) [*:0]const u8 {
    if (is_dir) return "folder-symbolic";
    const ext = fileExt(name);
    if (ext.len == 0) return "text-x-generic-symbolic";
    if (std.ascii.eqlIgnoreCase(ext, ".png") or std.ascii.eqlIgnoreCase(ext, ".jpg") or
        std.ascii.eqlIgnoreCase(ext, ".jpeg") or std.ascii.eqlIgnoreCase(ext, ".webp") or
        std.ascii.eqlIgnoreCase(ext, ".gif") or std.ascii.eqlIgnoreCase(ext, ".svg") or
        std.ascii.eqlIgnoreCase(ext, ".bmp") or std.ascii.eqlIgnoreCase(ext, ".ico"))
        return "image-x-generic-symbolic";
    if (std.ascii.eqlIgnoreCase(ext, ".mp4") or std.ascii.eqlIgnoreCase(ext, ".mkv") or
        std.ascii.eqlIgnoreCase(ext, ".webm") or std.ascii.eqlIgnoreCase(ext, ".mov") or
        std.ascii.eqlIgnoreCase(ext, ".avi"))
        return "video-x-generic-symbolic";
    if (std.ascii.eqlIgnoreCase(ext, ".mp3") or std.ascii.eqlIgnoreCase(ext, ".flac") or
        std.ascii.eqlIgnoreCase(ext, ".wav") or std.ascii.eqlIgnoreCase(ext, ".ogg") or
        std.ascii.eqlIgnoreCase(ext, ".m4a") or std.ascii.eqlIgnoreCase(ext, ".opus"))
        return "audio-x-generic-symbolic";
    if (std.ascii.eqlIgnoreCase(ext, ".zip") or std.ascii.eqlIgnoreCase(ext, ".tar") or
        std.ascii.eqlIgnoreCase(ext, ".gz") or std.ascii.eqlIgnoreCase(ext, ".zst") or
        std.ascii.eqlIgnoreCase(ext, ".xz") or std.ascii.eqlIgnoreCase(ext, ".7z") or
        std.ascii.eqlIgnoreCase(ext, ".rar"))
        return "package-x-generic-symbolic";
    if (std.ascii.eqlIgnoreCase(ext, ".pdf") or std.ascii.eqlIgnoreCase(ext, ".odt") or
        std.ascii.eqlIgnoreCase(ext, ".doc") or std.ascii.eqlIgnoreCase(ext, ".xls"))
        return "x-office-document-symbolic";
    if (isExecutableExt(ext)) return "application-x-executable-symbolic";
    return "text-x-generic-symbolic";
}

fn isExecutableExt(ext: []const u8) bool {
    return std.ascii.eqlIgnoreCase(ext, ".sh") or std.ascii.eqlIgnoreCase(ext, ".fish") or
        std.ascii.eqlIgnoreCase(ext, ".bash") or std.ascii.eqlIgnoreCase(ext, ".zsh") or
        std.ascii.eqlIgnoreCase(ext, ".AppImage");
}

fn isTextFile(path: [:0]const u8, name: []const u8) bool {
    const ext = fileExt(name);
    if (ext.len > 0) {
        const text_exts = [_][]const u8{
            ".txt", ".md", ".rst", ".rs", ".zig", ".c", ".h", ".cpp", ".hpp", ".py",
            ".js", ".ts", ".tsx", ".jsx", ".json", ".toml", ".yaml", ".yml", ".ini",
            ".conf", ".cfg", ".sh", ".fish", ".bash", ".zsh", ".css", ".scss", ".html",
            ".htm", ".xml", ".csv", ".log", ".lock", ".nix", ".lua", ".go", ".java",
            ".kt", ".sql", ".diff", ".patch",
        };
        for (text_exts) |te| {
            if (std.ascii.eqlIgnoreCase(ext, te)) return true;
        }
        const binary_exts = [_][]const u8{
            ".png", ".jpg", ".jpeg", ".webp", ".gif", ".bmp", ".ico", ".pdf",
            ".mp3", ".flac", ".wav", ".ogg", ".m4a", ".opus", ".mp4", ".mkv",
            ".webm", ".mov", ".avi", ".zip", ".tar", ".gz", ".zst", ".xz",
            ".7z", ".rar", ".so", ".a", ".o", ".bin", ".exe", ".wasm",
        };
        for (binary_exts) |be| {
            if (std.ascii.eqlIgnoreCase(ext, be)) return false;
        }
    }
    return fs_is_text(path) != 0;
}

fn rebuildRows() void {
    ui_clear_list();
    visible.clearRetainingCapacity();
    selected_idx = -1;

    const filter_raw: []const u8 = if (filter_buf) |f| f else "";
    var filter_buf_lower: [1024]u8 = undefined;
    const filter_len = @min(filter_raw.len, filter_buf_lower.len);
    for (filter_raw[0..filter_len], 0..) |ch, idx| {
        filter_buf_lower[idx] = std.ascii.toLower(ch);
    }
    const filter = filter_buf_lower[0..filter_len];

    visible.ensureTotalCapacity(alloc, entries.items.len) catch {};

    if (filter.len == 0) {
        for (entries.items, 0..) |*e, i| {
            if (!show_hidden and e.name.len > 0 and e.name[0] == '.') continue;
            visible.append(alloc, i) catch continue;
        }
    } else {
        // Prefix matches first, then the rest of substring matches.
        for (entries.items, 0..) |*e, i| {
            if (!show_hidden and e.name.len > 0 and e.name[0] == '.') continue;
            if (std.mem.startsWith(u8, e.name_lower, filter)) {
                visible.append(alloc, i) catch continue;
            }
        }
        for (entries.items, 0..) |*e, i| {
            if (!show_hidden and e.name.len > 0 and e.name[0] == '.') continue;
            if (std.mem.startsWith(u8, e.name_lower, filter)) continue;
            if (std.mem.indexOf(u8, e.name_lower, filter) == null) continue;
            visible.append(alloc, i) catch continue;
        }
    }

    for (visible.items) |ei| {
        const e = &entries.items[ei];
        const size_txt: [*:0]const u8 = @ptrCast(&e.size_text);
        const time_txt: [*:0]const u8 = @ptrCast(&e.time_text);
        ui_add_row(iconFor(e.name, e.is_dir), e.name.ptr, size_txt, time_txt);
    }
    setStatus("{d} item", .{visible.items.len});
}

fn applyResolvedPath(resolved: []const u8, add_history: bool) bool {
    const rz = dupeZ(resolved) catch return false;
    var info: FsInfo = undefined;
    if (fs_stat_info(rz.ptr, &info) != 0 or info.is_dir == 0) {
        alloc.free(rz);
        setStatus("Bukan folder: {s}", .{resolved});
        return false;
    }
    if (!loadDir(rz)) {
        alloc.free(rz);
        setStatus("Gagal membuka folder: {s}", .{resolved});
        return false;
    }
    if (current_dir) |old| alloc.free(old);
    current_dir = rz;

    if (add_history) {
        const hz: ?[:0]u8 = dupeZ(rz) catch null;
        if (hz) |h| {
            if (hist_index + 1 < history.items.len) {
                var i = hist_index + 1;
                while (i < history.items.len) : (i += 1) alloc.free(history.items[i]);
                history.shrinkRetainingCapacity(hist_index + 1);
            }
            history.append(alloc, h) catch alloc.free(h);
            if (history.items.len > 0) hist_index = history.items.len - 1;
        }
    }

    ui_set_path_text(current_dir.?.ptr);
    updateTitle();
    updateNav();
    rebuildRows();
    return true;
}

fn navigateTo(input_raw: []const u8, add_history: bool) bool {
    const trimmed = std.mem.trim(u8, input_raw, " \t\r\n");
    if (trimmed.len == 0) return false;

    var expanded_buf: [4096]u8 = undefined;
    var expanded: []const u8 = trimmed;
    const home = homeSlice();
    if (trimmed[0] == '~') {
        if (trimmed.len == 1) {
            expanded = home;
        } else if (trimmed[1] == '/') {
            expanded = std.fmt.bufPrint(&expanded_buf, "{s}{s}", .{ home, trimmed[1..] }) catch {
                setStatus("Path terlalu panjang", .{});
                return false;
            };
        } else {
            setStatus("Path tidak ditemukan: {s}", .{trimmed});
            return false;
        }
    } else if (trimmed[0] != '/') {
        const base: []const u8 = if (current_dir) |d| d else home;
        expanded = std.fmt.bufPrint(&expanded_buf, "{s}/{s}", .{ base, trimmed }) catch {
            setStatus("Path terlalu panjang", .{});
            return false;
        };
    }

    const ez = dupeZ(expanded) catch return false;
    defer alloc.free(ez);
    var out_buf: [4096]u8 = undefined;
    if (fs_realpath(ez.ptr, &out_buf, out_buf.len) != 0) {
        setStatus("Path tidak ditemukan: {s}", .{trimmed});
        return false;
    }
    const resolved = std.mem.sliceTo(&out_buf, 0);
    return applyResolvedPath(resolved, add_history);
}

fn reloadCurrent() void {
    if (current_dir) |d| {
        _ = applyResolvedPath(d, false);
    }
}

fn openEntry(e: *const Entry) void {
    if (e.is_dir) {
        _ = navigateTo(e.path, true);
        return;
    }
    if (isTextFile(e.path, e.name)) {
        const argv = [_:null]?[*:0]const u8{ "foot", "-e", "micro", e.path.ptr };
        _ = fs_spawn_detached(&argv);
    } else {
        const argv = [_:null]?[*:0]const u8{ "xdg-open", e.path.ptr };
        _ = fs_spawn_detached(&argv);
    }
}

fn selectedEntry() ?*Entry {
    if (selected_idx < 0) return null;
    const vi: usize = @intCast(selected_idx);
    if (vi >= visible.items.len) return null;
    const ei = visible.items[vi];
    if (ei >= entries.items.len) return null;
    return &entries.items[ei];
}

fn uniqueTarget(dir: []const u8, name: []const u8) ![:0]u8 {
    const first = try joinPath(dir, name);
    if (fs_exists(first.ptr) == 0) return first;
    alloc.free(first);

    const ext = fileExt(name);
    const stem = name[0 .. name.len - ext.len];
    var n: usize = 1;
    while (n < 10000) : (n += 1) {
        var buf: [512]u8 = undefined;
        const cand_name = if (n == 1)
            std.fmt.bufPrint(&buf, "{s} (copy){s}", .{ stem, ext }) catch return error.NameTooLong
        else
            std.fmt.bufPrint(&buf, "{s} (copy {d}){s}", .{ stem, n, ext }) catch return error.NameTooLong;
        const cand = try joinPath(dir, cand_name);
        if (fs_exists(cand.ptr) == 0) return cand;
        alloc.free(cand);
    }
    return error.NameTooLong;
}

fn pasteOne(src: [:0]u8, cut: bool) bool {
    const dir = current_dir orelse return false;
    const name = baseName(src);
    const dst = uniqueTarget(dir, name) catch {
        setStatus("Nama terlalu panjang", .{});
        return false;
    };
    defer alloc.free(dst);
    if (std.mem.eql(u8, src, dst)) {
        setStatus("Sumber dan tujuan sama", .{});
        return false;
    }
    const rc: c_int = if (cut) blk: {
        const argv = [_:null]?[*:0]const u8{ "mv", "--", src.ptr, dst.ptr };
        break :blk fs_spawn_wait(&argv);
    } else blk: {
        const argv = [_:null]?[*:0]const u8{ "cp", "-a", "--", src.ptr, dst.ptr };
        break :blk fs_spawn_wait(&argv);
    };
    if (rc == 0) {
        setStatus("{s}: {s}", .{ if (cut) "Dipindah" else "Disalin", baseName(dst) });
        return true;
    }
    setStatus("Gagal {s}: {s}", .{ if (cut) "memindah" else "menyalin", name });
    return false;
}

fn addPlaceIfExists(sub: []const u8, icon: [*:0]const u8, label: [*:0]const u8) void {
    const home = homeSlice();
    const pz: [:0]u8 = if (sub.len == 0)
        (dupeZ(home) catch return)
    else
        (std.fmt.allocPrintSentinel(alloc, "{s}/{s}", .{ home, sub }, 0) catch return);
    if (fs_exists(pz.ptr) == 0) {
        alloc.free(pz);
        return;
    }
    places.append(alloc, .{ .path = pz }) catch {
        alloc.free(pz);
        return;
    };
    ui_add_place(icon, label);
}

// Exported callbacks called by GTK shim
export fn zig_start() callconv(.c) void {
    clearPlaces();
    ui_clear_places();
    addPlaceIfExists("", "user-home-symbolic", "Home");
    addPlaceIfExists("Documents", "folder-documents-symbolic", "Documents");
    addPlaceIfExists("Downloads", "folder-download-symbolic", "Downloads");
    addPlaceIfExists("Pictures", "folder-pictures-symbolic", "Pictures");
    addPlaceIfExists("Videos", "folder-videos-symbolic", "Videos");
    addPlaceIfExists("Music", "folder-music-symbolic", "Music");
    addPlaceIfExists("Desktop", "user-desktop-symbolic", "Desktop");
    const root_z = dupeZ("/") catch null;
    if (root_z) |r| {
        places.append(alloc, .{ .path = r }) catch alloc.free(r);
        ui_add_place("drive-harddisk-symbolic", "Filesystem");
    }

    if (initial_path) |p| {
        if (navigateTo(p, true)) {
            ui_focus_list();
            return;
        }
    }
    var cwd_buf: [4096]u8 = undefined;
    if (fs_getcwd(&cwd_buf, cwd_buf.len) == 0) {
        const cwd = std.mem.sliceTo(&cwd_buf, 0);
        if (navigateTo(cwd, true)) {
            ui_focus_list();
            return;
        }
    }
    _ = navigateTo(homeSlice(), true);
    ui_focus_list();
}

export fn zig_navigate_requested(path_c: [*c]const u8) callconv(.c) void {
    if (navigateTo(cstr(path_c), true)) {
        ui_focus_list();
    } else if (current_dir) |d| {
        ui_set_path_text(d.ptr);
    }
}

export fn zig_cancel_path_edit() callconv(.c) void {
    if (current_dir) |d| ui_set_path_text(d.ptr);
    ui_focus_list();
}

export fn zig_back() callconv(.c) void {
    if (hist_index == 0) return;
    const old = hist_index;
    hist_index -= 1;
    if (!applyResolvedPath(history.items[hist_index], false)) {
        hist_index = old;
        return;
    }
    ui_focus_list();
}

export fn zig_forward() callconv(.c) void {
    if (hist_index + 1 >= history.items.len) return;
    const old = hist_index;
    hist_index += 1;
    if (!applyResolvedPath(history.items[hist_index], false)) {
        hist_index = old;
        return;
    }
    ui_focus_list();
}

export fn zig_up() callconv(.c) void {
    const d = current_dir orelse return;
    if (d.len <= 1) return;
    const parent = parentPath(d);
    if (navigateTo(parent, true)) ui_focus_list();
}

export fn zig_home() callconv(.c) void {
    if (navigateTo(homeSlice(), true)) ui_focus_list();
}

export fn zig_refresh() callconv(.c) void {
    reloadCurrent();
}

export fn zig_hidden_toggled(active: c_int) callconv(.c) void {
    show_hidden = active != 0;
    rebuildRows();
}

export fn zig_filter_changed(text_c: [*c]const u8) callconv(.c) void {
    const t = cstr(text_c);
    if (filter_buf) |f| {
        if (std.mem.eql(u8, f, t)) return;
    } else if (t.len == 0) {
        return;
    }
    freeFilter();
    if (t.len > 0) filter_buf = dupeZ(t) catch null;
    rebuildRows();
}

export fn zig_place_clicked(idx: c_int) callconv(.c) void {
    if (idx < 0) return;
    const i: usize = @intCast(idx);
    if (i >= places.items.len) return;
    if (navigateTo(places.items[i].path, true)) ui_focus_list();
}

export fn zig_row_activated(idx: c_int) callconv(.c) void {
    if (idx < 0) return;
    const vi: usize = @intCast(idx);
    if (vi >= visible.items.len) return;
    const ei = visible.items[vi];
    if (ei >= entries.items.len) return;
    openEntry(&entries.items[ei]);
}

export fn zig_selection_changed(idx: c_int) callconv(.c) void {
    if (idx < 0) {
        selected_idx = -1;
        setStatus("{d} item", .{visible.items.len});
        return;
    }
    const vi: usize = @intCast(idx);
    if (vi >= visible.items.len) {
        selected_idx = -1;
        return;
    }
    selected_idx = idx;
    const e = &entries.items[visible.items[vi]];
    const sz = std.mem.sliceTo(&e.size_text, 0);
    const kind: []const u8 = if (e.is_dir) "Folder" else if (e.is_symlink) "Symlink" else "File";
    setStatus("{s}  •  {s}  •  {s}", .{ e.name, kind, sz });
}

export fn zig_activate_selected() callconv(.c) void {
    if (selectedEntry()) |e| openEntry(e);
}

export fn zig_new_folder() callconv(.c) void {
    prompt_kind = .new_folder;
    freePromptTarget();
    ui_show_prompt("Folder baru", "folder-baru", "Buat");
}

export fn zig_new_file() callconv(.c) void {
    prompt_kind = .new_file;
    freePromptTarget();
    ui_show_prompt("File baru", "file-baru", "Buat");
}

export fn zig_rename() callconv(.c) void {
    const e = selectedEntry() orelse {
        setStatus("Pilih item dulu", .{});
        return;
    };
    freePromptTarget();
    prompt_target = dupeZ(e.path) catch null;
    prompt_kind = .rename;
    ui_show_prompt("Ganti nama", e.name.ptr, "Simpan");
}

fn copyOrCut(cut: bool) void {
    const e = selectedEntry() orelse {
        setStatus("Pilih item dulu", .{});
        return;
    };
    clearClip();
    const cp = dupeZ(e.path) catch return;
    clip_paths.append(alloc, cp) catch {
        alloc.free(cp);
        return;
    };
    clip_cut = cut;
    setStatus("{s}: {s}", .{ if (cut) "Dipotong" else "Disalin", e.name });
}

export fn zig_copy() callconv(.c) void {
    copyOrCut(false);
}

export fn zig_cut() callconv(.c) void {
    copyOrCut(true);
}

export fn zig_paste() callconv(.c) void {
    if (clip_paths.items.len == 0) {
        setStatus("Clipboard kosong", .{});
        return;
    }
    if (current_dir == null) return;
    var any_ok = false;
    var all_ok = true;
    const cut = clip_cut;
    for (clip_paths.items) |src| {
        if (pasteOne(src, cut)) any_ok = true else all_ok = false;
    }
    if (any_ok) reloadCurrent();
    if (cut and all_ok) {
        clearClip();
        clip_cut = false;
    }
}

export fn zig_trash() callconv(.c) void {
    const e = selectedEntry() orelse {
        setStatus("Pilih item dulu", .{});
        return;
    };
    const nm = dupeZ(e.name) catch null;
    defer if (nm) |n| alloc.free(n);
    if (fs_trash(e.path) == 0) {
        setStatus("Dibuang ke trash: {s}", .{if (nm) |n| n else "?"});
        reloadCurrent();
    } else {
        setStatus("Gagal membuang: {s}", .{if (nm) |n| n else "?"});
    }
}

export fn zig_terminal() callconv(.c) void {
    const d = current_dir orelse return;
    const opt = std.fmt.allocPrintSentinel(alloc, "--working-directory={s}", .{d}, 0) catch return;
    defer alloc.free(opt);
    const argv = [_:null]?[*:0]const u8{ "foot", opt.ptr };
    _ = fs_spawn_detached(&argv);
}

export fn zig_prompt_ok(text_c: [*c]const u8) callconv(.c) c_int {
    if (prompt_kind == .none) return 1;
    const raw = std.mem.trim(u8, cstr(text_c), " \t\r\n");
    if (raw.len == 0) {
        setStatus("Nama tidak boleh kosong", .{});
        return 0;
    }
    var has_slash = false;
    for (raw) |ch| {
        if (ch == '/') {
            has_slash = true;
            break;
        }
    }
    if (has_slash) {
        setStatus("Nama tidak boleh mengandung '/'", .{});
        return 0;
    }
    const dir = current_dir orelse return 1;
    const target = joinPath(dir, raw) catch return 0;

    const ok: bool = switch (prompt_kind) {
        .new_folder => fs_mkdir(target.ptr) == 0,
        .new_file => fs_create_file(target.ptr) == 0,
        .rename => blk: {
            const old = prompt_target orelse {
                alloc.free(target);
                return 1;
            };
            if (std.mem.eql(u8, old, target)) {
                alloc.free(target);
                freePromptTarget();
                prompt_kind = .none;
                return 1;
            }
            break :blk fs_rename_path(old.ptr, target.ptr) == 0;
        },
        .none => true,
    };
    alloc.free(target);

    if (!ok) {
        setStatus("{s} gagal: {s}", .{ switch (prompt_kind) {
            .new_folder => "Buat folder",
            .new_file => "Buat file",
            .rename => "Ganti nama",
            .none => "",
        }, raw });
        return 0;
    }

    const done_msg: []const u8 = switch (prompt_kind) {
        .new_folder => "Folder dibuat",
        .new_file => "File dibuat",
        .rename => "Nama diganti",
        .none => "",
    };
    setStatus("{s}: {s}", .{ done_msg, raw });
    freePromptTarget();
    prompt_kind = .none;
    reloadCurrent();
    return 1;
}

export fn zig_prompt_cancel() callconv(.c) void {
    freePromptTarget();
    prompt_kind = .none;
}

pub fn main(init: std.process.Init) !void {
    const args = try init.minimal.args.toSlice(init.arena.allocator());
    if (args.len > 1) initial_path = args[1];
    _ = ui_run();
}
