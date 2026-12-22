#ifndef PGLITE_H
#define PGLITE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef PGLITE_API
#if defined(_WIN32)
#ifdef PGLITE_BUILD_SHARED
#define PGLITE_API __declspec(dllexport)
#elif defined(PGLITE_USE_SHARED)
#define PGLITE_API __declspec(dllimport)
#else
#define PGLITE_API
#endif
#else
#define PGLITE_API __attribute__((visibility("default")))
#endif
#endif /* PGLITE_API */

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Threading contract: one connection is used by one host thread at a time;
 * all calls are serialized.  The only cross-thread call allowed is
 * pglite_cancel() while a query is in flight on that connection.
 */
typedef struct pglite_db_internal *pglite_database;
typedef struct pglite_conn_internal *pglite_connection;
typedef struct pglite_result_internal *pglite_result;
typedef struct pglite_stmt_internal *pglite_statement;

typedef enum pglite_state {
    PGLITE_SUCCESS = 0,
    PGLITE_ERROR = 1
} pglite_state;

typedef enum pglite_value_kind {
    /* Native C API currently supports text values only. */
    PGLITE_VALUE_TEXT = 0
} pglite_value_kind;

typedef int (*pglite_exec_callback)(
    void *user_data,
    int32_t column_count,
    const char *const *column_values,
    const char *const *column_names);

PGLITE_API const char *pglite_engine_name(void);

/*
 * Signal policy for the embedded backend:
 * - host handlers for SIGUSR1/SIGUSR2/SIGINT/SIGTERM/SIGHUP/SIGCHLD are
 *   restored after backend startup and remain the host's;
 * - SIGALRM is reserved by statement_timeout while the database is open.
 *   This is an explicit profile constraint: hosts that need SIGALRM must
 *   either not use statement_timeout or multiplex through their own handler
 *   before pglite_open();
 * - SIGPIPE is left ignored by the backend to avoid killing the host on a
 *   closed FE socket.
 */

/*
 * Lifecycle:
 * - pglite_open() takes a data-directory lock (one process per prefix).
 * - pglite_close() is a logical close: the backend stays resident and a
 *   compatible pglite_open() may reuse it.
 * - pglite_shutdown() is terminal: backend stops, checkpoint runs, the lock
 *   is released, and no further pglite_open() is possible in this process.
 */
PGLITE_API pglite_state pglite_open(const char *path, pglite_database *out_db);
PGLITE_API void pglite_close(pglite_database *db);

/*
 * Terminal shutdown: stops the resident backend, writes a shutdown
 * checkpoint, releases the data-directory lock and restores host signals.
 * This is a one-way door: pglite_open() fails for the rest of the process.
 * pglite_close() remains the logical close (backend stays resident).
 */
PGLITE_API pglite_state pglite_shutdown(pglite_database *db);

PGLITE_API pglite_state pglite_connect(pglite_database db, pglite_connection *out_conn);
PGLITE_API void pglite_disconnect(pglite_connection *conn);

PGLITE_API pglite_state pglite_cancel(pglite_connection conn);

typedef int (*pglite_copy_out_callback)(void *user_data,
                                        const char *data,
                                        size_t len);

/* Returns >0 for a chunk, 0 for EOF, <0 to abort with COPY fail. */
typedef int (*pglite_copy_in_source)(void *user_data,
                                     const char **data,
                                     size_t *len);

/*
 * Streaming COPY.  pglite_copy_out() invokes callback per CopyData chunk;
 * pglite_copy_in() pulls chunks from source until it returns 0 (EOF) or <0
 * (CopyFail).  Neither API buffers the whole stream.
 */
/*
 * Batched query: server-side cursor + FETCH FORWARD batch_size.
 * callback is invoked per row; out_batches (optional) receives the number of
 * FETCH batches executed.  Runs inside its own transaction and commits on
 * success, rolls back on error.
 */
PGLITE_API pglite_state pglite_query_batch(
    pglite_connection conn,
    const char *sql,
    const char *const *params,
    size_t param_count,
    int32_t batch_size,
    pglite_exec_callback callback,
    void *user_data,
    size_t *out_batches,
    char **out_error);

PGLITE_API pglite_state pglite_copy_out(pglite_connection conn,
                                        const char *sql,
                                        pglite_copy_out_callback callback,
                                        void *user_data,
                                        char **out_error);

PGLITE_API pglite_state pglite_copy_in(pglite_connection conn,
                                       const char *sql,
                                       pglite_copy_in_source source,
                                       void *user_data,
                                       char **out_error);

PGLITE_API pglite_state pglite_query(
    pglite_connection conn,
    const char *sql,
    pglite_result *out_result);
PGLITE_API pglite_state pglite_query_ex(
    pglite_connection conn,
    const char *sql,
    pglite_result *out_result,
    char **out_error);

/*
 * query_ex2: result_format 0 = text (same as pglite_query_ex), 1 = binary.
 * Binary mode executes a single statement through the extended protocol.
 */
PGLITE_API pglite_state pglite_query_ex2(
    pglite_connection conn,
    const char *sql,
    int result_format,
    pglite_result *out_result,
    char **out_error);

/*
 * Structured error fields for the most recent failed operation on conn.
 * All return NULL when unset; fields are cleared when a new operation
 * starts.
 */
PGLITE_API const char *pglite_error_sqlstate(pglite_connection conn);
PGLITE_API const char *pglite_error_message(pglite_connection conn);
PGLITE_API const char *pglite_error_detail(pglite_connection conn);
PGLITE_API const char *pglite_error_hint(pglite_connection conn);
PGLITE_API int32_t pglite_error_position(pglite_connection conn);

/*
 * Multi-statement query: returns one pglite_result per statement.  The array
 * is owned by the caller and released with pglite_free_results().
 */
PGLITE_API pglite_state pglite_query_all(pglite_connection conn,
                                         const char *sql,
                                         pglite_result **out_results,
                                         size_t *out_count,
                                         char **out_error);

PGLITE_API void pglite_free_results(pglite_result *results, size_t count);

PGLITE_API pglite_state pglite_exec(
    pglite_connection conn,
    const char *sql,
    pglite_exec_callback callback,
    void *user_data,
    char **out_error);

PGLITE_API pglite_state pglite_prepare(
    pglite_connection conn,
    const char *statement_name,
    const char *sql,
    pglite_statement *out_stmt);

/*
 * Prepared statements: pglite_prepare() validates the SQL with a server-side
 * PREPARE; pglite_execute_prepared() binds parameters through the extended
 * protocol (text parameters, no SQL literal quoting).  Binary parameters are
 * available through pglite-protocol.h.
 */
PGLITE_API pglite_state pglite_execute_prepared(
    pglite_statement stmt,
    const char *const *params,
    size_t param_count,
    pglite_result *out_result);

/* Full parameter control: text/binary per parameter, optional type OID. */
typedef struct pglite_param
{
    const void *value;      /* NULL means SQL NULL */
    size_t      len;        /* bytes; ignored for NULL */
    int16_t     format;     /* 0 = text, 1 = binary */
    uint32_t    type_oid;   /* 0 = let the server infer (text only) */
} pglite_param;

PGLITE_API pglite_state pglite_execute_prepared_params(
    pglite_statement stmt,
    const pglite_param *params,
    size_t param_count,
    int result_format,
    pglite_result *out_result);

PGLITE_API void pglite_statement_close(pglite_statement *stmt);

PGLITE_API void pglite_destroy_result(pglite_result *result);

PGLITE_API int64_t pglite_result_row_count(pglite_result result);
PGLITE_API int32_t pglite_result_column_count(pglite_result result);
PGLITE_API const char *pglite_result_column_name(pglite_result result, int32_t column_index);
PGLITE_API uint32_t pglite_result_column_type(pglite_result result, int32_t column_index);
PGLITE_API const char *pglite_result_command_tag(pglite_result result);

/* Byte length of the value (text or binary); -1 when NULL. */
PGLITE_API int32_t pglite_value_length(
    pglite_result result,
    int32_t column_index,
    int64_t row_index);

/* Binary-safe value pointer (not necessarily NUL-terminated semantics). */
PGLITE_API const void *pglite_value_bytes(
    pglite_result result,
    int32_t column_index,
    int64_t row_index);

/* 0 = text, 1 = binary. */
PGLITE_API int16_t pglite_result_column_format(
    pglite_result result,
    int32_t column_index);

PGLITE_API bool pglite_value_is_null(
    pglite_result result,
    int32_t column_index,
    int64_t row_index);

PGLITE_API const char *pglite_value_text(
    pglite_result result,
    int32_t column_index,
    int64_t row_index);

PGLITE_API int32_t pglite_value_int32(
    pglite_result result,
    int32_t column_index,
    int64_t row_index);

PGLITE_API int64_t pglite_value_int64(
    pglite_result result,
    int32_t column_index,
    int64_t row_index);

PGLITE_API double pglite_value_double(
    pglite_result result,
    int32_t column_index,
    int64_t row_index);

PGLITE_API const char *pglite_result_error_message(pglite_result result);
typedef void (*pglite_notify_callback)(void *user_data,
                                       const char *channel,
                                       const char *payload);

/*
 * LISTEN/NOTIFY (same session; cross-session needs wire/server mode).
 * pglite_notify_listen()/unlisten() use SQL LISTEN/UNLISTEN; notifications
 * are queued until a query completes (callback) or pglite_notify_poll() is
 * called.  callback may be NULL to poll manually.
 */
PGLITE_API pglite_state pglite_notify_listen(pglite_connection conn,
                                             const char *channel,
                                             pglite_notify_callback callback,
                                             void *user_data,
                                             char **out_error);

PGLITE_API pglite_state pglite_notify_unlisten(pglite_connection conn,
                                               const char *channel,
                                               char **out_error);

PGLITE_API int pglite_notify_poll(pglite_connection conn,
                                  pglite_notify_callback callback,
                                  void *user_data);

/*
 * Signal ownership: while a database is open (from pglite_open until the
 * backend exits at pglite_shutdown), the embedded backend owns the
 * PostgreSQL signal set process-wide: SIGUSR1, SIGUSR2, SIGALRM, SIGINT,
 * SIGTERM, SIGHUP, SIGCHLD, SIGPIPE.  The host must not install or rely on
 * handlers for these signals in that window (SIGALRM is additionally
 * reserved for statement_timeout even conceptually).  The host's previous
 * handlers are saved at open and restored when the backend exits.
 */
/*
 * Wire mode: listen on a Unix domain socket and serve standard PostgreSQL
 * clients (psql/libpq) on the resident backend, one at a time.  The socket
 * path is used as-is; psql expects a directory containing .s.PGSQL.<port>,
 * so a future convenience entry point may create that layout.
 */
PGLITE_API pglite_state pglite_wire_start(pglite_connection conn,
                                          const char *socket_path,
                                          char **out_error);

PGLITE_API void pglite_wire_stop(pglite_connection conn);

PGLITE_API void pglite_free_error(char *error_message);

#ifdef __cplusplus
}
#endif

#endif /* PGLITE_H */
