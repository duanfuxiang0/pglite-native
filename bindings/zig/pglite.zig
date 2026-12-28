//! Zig 0.16. Text returned by Result is borrowed until Result.deinit().
const std = @import("std");
const c = @cImport({
    @cInclude("pglite.h");
});

fn valid(s: [:0]const u8) bool {
    return std.mem.indexOfScalar(u8, s, 0) == null and std.unicode.utf8ValidateSlice(s);
}

pub const Result = struct {
    handle: c.pglite_result,

    pub fn deinit(self: *Result) void {
        c.pglite_destroy_result(&self.handle);
    }

    pub fn rowCount(self: Result) i64 {
        return c.pglite_result_row_count(self.handle);
    }

    pub fn columnCount(self: Result) i32 {
        return c.pglite_result_column_count(self.handle);
    }

    pub fn column(self: Result, index: i32) ?[:0]const u8 {
        const name = c.pglite_result_column_name(self.handle, index);
        return if (name == null) null else std.mem.span(name);
    }

    pub fn value(self: Result, row: i64, col: i32) ?[:0]const u8 {
        const text = c.pglite_value_text(self.handle, col, row);
        return if (text == null) null else std.mem.span(text);
    }
};

pub const Database = struct {
    db: c.pglite_database = null,
    conn: c.pglite_connection = null,

    pub fn open(path: [:0]const u8) !Database {
        if (!valid(path)) return error.InvalidText;
        var self: Database = .{};
        if (c.pglite_open(path.ptr, &self.db) != c.PGLITE_SUCCESS) return error.Open;
        errdefer self.deinit();
        if (c.pglite_connect(self.db, &self.conn) != c.PGLITE_SUCCESS) return error.Connect;
        return self;
    }

    pub fn deinit(self: *Database) void {
        c.pglite_disconnect(&self.conn);
        if (self.db != null) _ = c.pglite_shutdown(&self.db);
    }

    /// Borrowed until the next call on this session.
    pub fn sqlstate(self: Database) ?[:0]const u8 {
        const code = c.pglite_error_sqlstate(self.conn);
        return if (code == null) null else std.mem.span(code);
    }

    pub fn message(self: Database) ?[:0]const u8 {
        const msg = c.pglite_error_message(self.conn);
        return if (msg == null) null else std.mem.span(msg);
    }

    pub fn query(self: *Database, sql: [:0]const u8, params: []const ?[:0]const u8) !Result {
        if (self.conn == null) return error.Closed;
        if (!valid(sql)) return error.InvalidText;
        if (params.len > 65535) return error.TooManyParameters;
        const alloc = std.heap.c_allocator;
        const args = try alloc.alloc([*c]const u8, params.len);
        defer alloc.free(args);
        for (params, 0..) |p, i| {
            if (p) |v| {
                if (!valid(v)) return error.InvalidText;
                args[i] = v.ptr;
            } else args[i] = null;
        }
        var result = Result{ .handle = null };
        if (c.pglite_query_params(self.conn, sql.ptr, args.ptr, args.len, &result.handle, null) != c.PGLITE_SUCCESS)
            return error.Query;
        return result;
    }
};
