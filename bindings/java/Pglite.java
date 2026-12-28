import java.lang.foreign.*;
import java.lang.invoke.MethodHandle;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import static java.lang.foreign.ValueLayout.*;
import static java.lang.foreign.MemorySegment.NULL;

/** A synchronous PostgreSQL session using the final JDK 22+ FFM API (64-bit). */
public final class Pglite implements AutoCloseable {
    public record Result(List<String> columns, List<List<String>> rows) {}

    public static final class DatabaseException extends RuntimeException {
        public final String sqlstate;
        DatabaseException(String message, String sqlstate) {
            super(message);
            this.sqlstate = sqlstate;
        }
    }

    private static final Linker LINKER = Linker.nativeLinker();
    private static final SymbolLookup LIB = SymbolLookup.libraryLookup(
        Path.of(System.getenv().getOrDefault("PGLITE_NATIVE_DIST", "dist"), "lib",
                System.mapLibraryName("pglite")).toAbsolutePath(), Arena.global());

    private static MethodHandle function(String name, MemoryLayout ret, MemoryLayout... args) {
        var desc = ret == null ? FunctionDescriptor.ofVoid(args) : FunctionDescriptor.of(ret, args);
        return LINKER.downcallHandle(LIB.find("pglite_" + name).orElseThrow(), desc);
    }

    private static final MethodHandle
        OPEN = function("open", JAVA_INT, ADDRESS, ADDRESS),
        CONNECT = function("connect", JAVA_INT, ADDRESS, ADDRESS),
        QUERY = function("query_params", JAVA_INT, ADDRESS, ADDRESS, ADDRESS,
                         JAVA_LONG, ADDRESS, ADDRESS),
        ROWS = function("result_row_count", JAVA_LONG, ADDRESS),
        COLUMNS = function("result_column_count", JAVA_INT, ADDRESS),
        NAME = function("result_column_name", ADDRESS, ADDRESS, JAVA_INT),
        VALUE = function("value_text", ADDRESS, ADDRESS, JAVA_INT, JAVA_LONG),
        SQLSTATE = function("error_sqlstate", ADDRESS, ADDRESS),
        FREE_ERROR = function("free_error", null, ADDRESS),
        DESTROY = function("destroy_result", null, ADDRESS),
        DISCONNECT = function("disconnect", null, ADDRESS),
        SHUTDOWN = function("shutdown", JAVA_INT, ADDRESS);

    private static Object call(MethodHandle fn, Object... args) {
        try {
            return fn.invokeWithArguments(args);
        } catch (RuntimeException | Error e) {
            throw e;
        } catch (Throwable e) {
            throw new IllegalStateException(e);
        }
    }

    private static MemorySegment encode(Arena arena, String s) {
        if (s.indexOf('\0') != -1) throw new IllegalArgumentException("embedded NUL");
        return arena.allocateFrom(s);
    }

    private static String decode(Object ptr) {
        MemorySegment s = (MemorySegment) ptr;
        return s.address() == 0 ? null : s.reinterpret(Integer.MAX_VALUE).getString(0);
    }

    private final Arena handles = Arena.ofShared();
    private final MemorySegment db = handles.allocate(ADDRESS);
    private final MemorySegment conn = handles.allocate(ADDRESS);

    public Pglite(String path) {
        try {
            if ((int) call(OPEN, encode(handles, path), db) != 0)
                throw new DatabaseException("cannot open " + path, null);
            if ((int) call(CONNECT, db.get(ADDRESS, 0), conn) != 0)
                throw new DatabaseException("cannot connect to database", null);
        } catch (RuntimeException | Error e) {
            close();
            throw e;
        }
    }

    /** Bind a String or null for every positional parameter; return copied rows. */
    public synchronized Result query(String sql, String... params) {
        if (!handles.scope().isAlive()) throw new IllegalStateException("database is closed");
        if (params.length > 65535) throw new IllegalArgumentException("too many parameters");
        try (Arena arena = Arena.ofConfined()) {
            var args = params.length == 0 ? NULL : arena.allocate(ADDRESS, params.length);
            for (int i = 0; i < params.length; i++)
                args.setAtIndex(ADDRESS, i, params[i] == null ? NULL : encode(arena, params[i]));
            var session = conn.get(ADDRESS, 0);
            var out = arena.allocate(ADDRESS);
            var error = arena.allocate(ADDRESS);
            try {
                if ((int) call(QUERY, session, encode(arena, sql), args,
                                (long) params.length, out, error) != 0) {
                    String message = decode(error.get(ADDRESS, 0));
                    throw new DatabaseException(message == null ? "query failed" : message,
                                                decode(call(SQLSTATE, session)));
                }
                var r = out.get(ADDRESS, 0);
                int nc = (int) call(COLUMNS, r);
                int nr = Math.toIntExact((long) call(ROWS, r));
                var columns = new ArrayList<String>(nc);
                var rows = new ArrayList<List<String>>(nr);
                for (int i = 0; i < nc; i++) columns.add(decode(call(NAME, r, i)));
                for (long i = 0; i < nr; i++) {
                    var row = new ArrayList<String>(nc);
                    for (int j = 0; j < nc; j++) row.add(decode(call(VALUE, r, j, i)));
                    rows.add(row);
                }
                return new Result(columns, rows);
            } finally {
                call(DESTROY, out);
                call(FREE_ERROR, error.get(ADDRESS, 0));
            }
        }
    }

    @Override public synchronized void close() {
        if (!handles.scope().isAlive()) return;
        try {
            call(DISCONNECT, conn);
            if (db.get(ADDRESS, 0).address() != 0 && (int) call(SHUTDOWN, db) != 0)
                throw new DatabaseException("shutdown failed", null);
        } finally {
            handles.close();
        }
    }
}
