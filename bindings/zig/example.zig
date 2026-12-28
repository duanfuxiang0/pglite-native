const std = @import("std");
const Database = @import("pglite.zig").Database;

pub fn main(init: std.process.Init) !void {
    const args = try init.minimal.args.toSlice(init.arena.allocator());
    if (args.len != 2) return error.MissingPath;
    var db = try Database.open(args[1]);
    defer db.deinit();
    var create = try db.query("CREATE TABLE IF NOT EXISTS visits (id serial, name text, note text)", &.{});
    create.deinit();
    var r = try db.query("INSERT INTO visits(name,note) VALUES ($1,$2) RETURNING id,name,note", &.{ "O'Reilly 🐘", null });
    defer r.deinit();
    if (r.rowCount() != 1 or r.columnCount() != 3 or r.value(0, 2) != null) return error.BadRow;
    _ = std.c.printf("%s\t%s\tNULL\n", r.value(0, 0).?.ptr, r.value(0, 1).?.ptr);
    if (db.query("SELECT 1/0", &.{})) |unexpected| {
        var result = unexpected;
        result.deinit();
        return error.ExpectedError;
    } else |err| {
        if (err != error.Query or !std.mem.eql(u8, db.sqlstate() orelse "", "22012")) return err;
    }
}
