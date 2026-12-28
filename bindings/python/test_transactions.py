"""One backend per test process. Keep the schema and roll back each test."""
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest

from pglite_native import Database, DatabaseError


class RepositoryTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        root = TemporaryDirectory()
        cls.addClassCleanup(root.cleanup)
        cls.db = Database(Path(root.name) / "test-db")
        cls.addClassCleanup(cls.db.close)
        cls.db.query("CREATE TABLE notes (id integer PRIMARY KEY, body jsonb NOT NULL)")

    def setUp(self):
        self.db.query("BEGIN")
        self.addCleanup(self.db.query, "ROLLBACK")
        self.assertEqual(self.db.query("SELECT count(*) FROM notes").rows, [["0"]])

    def test_json_upsert(self):
        sql = """INSERT INTO notes VALUES ($1, $2::jsonb)
                 ON CONFLICT (id) DO UPDATE SET body = EXCLUDED.body
                 RETURNING body->>'text'"""
        self.db.query(sql, ["1", '{"text":"before"}'])
        self.assertEqual(self.db.query(sql, ["1", '{"text":"after"}']).rows, [["after"]])

    def test_unique_constraint(self):
        sql = "INSERT INTO notes VALUES ($1, '{}'::jsonb)"
        self.db.query(sql, ["1"])
        with self.assertRaises(DatabaseError) as failure:
            self.db.query(sql, ["1"])
        self.assertEqual(failure.exception.sqlstate, "23505")
        # A failed transaction stays aborted until the cleanup issues ROLLBACK.


if __name__ == "__main__":
    unittest.main()
