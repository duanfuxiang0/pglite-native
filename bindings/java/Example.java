public class Example {
    public static void main(String[] args) {
        try (var db = new Pglite(args[0])) {
            db.query("CREATE TABLE IF NOT EXISTS visits (id serial, name text, note text)");
            var result = db.query("INSERT INTO visits(name,note) VALUES ($1,$2) RETURNING id,name,note",
                                  "O'Reilly 🐘", null);
            var row = result.rows().getFirst();
            if (row.get(2) != null) throw new AssertionError("expected SQL NULL");
            System.out.println(row.get(0) + "\t" + row.get(1) + "\tNULL");
            try {
                db.query("SELECT 1/0");
                throw new AssertionError("expected database error");
            } catch (Pglite.DatabaseException e) {
                if (!"22012".equals(e.sqlstate)) throw e;
            }
        }
    }
}
