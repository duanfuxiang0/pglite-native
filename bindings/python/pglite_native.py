"""Synchronous text bindings for libpglite. One Database per process."""
import ctypes as c
import os
from pathlib import Path
import sys
from threading import Lock
from typing import List, NamedTuple, Optional


class DatabaseError(RuntimeError):
    def __init__(self, message, sqlstate=None):
        super().__init__(message)
        self.sqlstate = sqlstate


class Result(NamedTuple):
    columns: List[str]
    rows: List[List[Optional[str]]]


def _load():
    default = Path(__file__).resolve().parents[2] / "dist"
    dist = Path(os.environ.get("PGLITE_NATIVE_DIST", default))
    suffix = "dylib" if sys.platform == "darwin" else "so"
    library = c.CDLL(str((dist / "lib" / f"libpglite.{suffix}").resolve()))
    ptr, text = c.c_void_p, c.c_char_p
    output = c.POINTER(ptr)

    def declare(name, returns, *args):
        fn = getattr(library, "pglite_" + name)
        fn.restype = returns
        fn.argtypes = args
        return fn

    declare("open", c.c_int, text, output)
    declare("connect", c.c_int, ptr, output)
    declare("disconnect", None, output)
    declare("shutdown", c.c_int, output)
    declare("query_params", c.c_int, ptr, text, c.POINTER(text), c.c_size_t, output, output)
    declare("error_sqlstate", text, ptr)
    declare("free_error", None, ptr)
    declare("destroy_result", None, output)
    declare("result_row_count", c.c_int64, ptr)
    declare("result_column_count", c.c_int32, ptr)
    declare("result_column_name", text, ptr, c.c_int32)
    declare("value_text", text, ptr, c.c_int32, c.c_int64)
    return library


_lib = _load()


def _encode(value):
    if not isinstance(value, str):
        raise TypeError("expected a string")
    if "\0" in value:
        raise ValueError("embedded NUL")
    return value.encode("utf-8")


def _decode(value):
    return None if value is None else value.decode("utf-8")


class Database:
    def __init__(self, path):
        self._lock = Lock()
        self._db, self._conn = c.c_void_p(), c.c_void_p()
        if _lib.pglite_open(_encode(os.fspath(path)), c.byref(self._db)):
            raise DatabaseError(f"cannot open {path}")
        if _lib.pglite_connect(self._db, c.byref(self._conn)):
            self.close()
            raise DatabaseError("cannot connect to embedded PostgreSQL")

    def query(self, sql, params=()):
        """Run one statement. Bind strings or None to $1, $2, ... in order."""
        if isinstance(params, (str, bytes)):
            raise TypeError("params must be a sequence of strings or None")
        values = [None if v is None else _encode(v) for v in params]
        args = (c.c_char_p * len(values))(*values)
        result, error = c.c_void_p(), c.c_void_p()
        with self._lock:
            if not self._conn:
                raise DatabaseError("database is closed")
            try:
                if _lib.pglite_query_params(self._conn, _encode(sql), args, len(args),
                                            c.byref(result), c.byref(error)):
                    code = _decode(_lib.pglite_error_sqlstate(self._conn))
                    msg = c.string_at(error).decode("utf-8", "replace") if error else "query failed"
                    raise DatabaseError(msg, code)
                columns = [_decode(_lib.pglite_result_column_name(result, i))
                           for i in range(_lib.pglite_result_column_count(result))]
                rows = [[_decode(_lib.pglite_value_text(result, i, row))
                         for i in range(len(columns))]
                        for row in range(_lib.pglite_result_row_count(result))]
                return Result(columns, rows)
            finally:
                _lib.pglite_destroy_result(c.byref(result))
                _lib.pglite_free_error(error)

    def close(self):
        with self._lock:
            _lib.pglite_disconnect(c.byref(self._conn))
            if self._db and _lib.pglite_shutdown(c.byref(self._db)):
                raise DatabaseError("shutdown failed")

    def __enter__(self):
        return self

    def __exit__(self, exc_type, exc, traceback):
        self.close()
