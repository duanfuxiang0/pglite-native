import sys
from pglite_native import Database, DatabaseError

with Database(sys.argv[1]) as db:
    db.query("CREATE TABLE IF NOT EXISTS visits (id serial, name text, note text)")
    result = db.query("INSERT INTO visits(name,note) VALUES ($1,$2) RETURNING id,name,note",
                      ["O'Reilly 🐘", None])
    assert result.columns == ["id", "name", "note"]
    print(*("NULL" if v is None else v for v in result.rows[0]), sep="\t")
    try:
        db.query("SELECT 1/0")
    except DatabaseError as error:
        assert error.sqlstate == "22012"
    else:
        raise AssertionError("expected division by zero")
    assert db.query("SELECT $1::text", [""]).rows == [[""]]
