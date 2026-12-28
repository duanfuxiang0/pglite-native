#ifndef PGLITE_PROTOCOL_H
#define PGLITE_PROTOCOL_H

/*
 * Minimal FE/BE protocol API.
 *
 * This is the stable, byte-oriented layer that the convenience pglite.h API
 * and language bindings can build on.  It speaks the real PostgreSQL wire
 * protocol to the embedded backend; it does not implement SQL or type
 * decoding.
 */

#include "pglite.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct pglite_protocol_conn pglite_protocol_conn;

/*
 * Called once per DataRow.  values[i] is NUL-terminated for convenience, but
 * binary values may contain embedded NULs: use lengths[i] for the real size.
 * formats[i] is 0 for text and 1 for binary.
 */
typedef int (*pglite_protocol_row_callback)(
    void *arg,
    int32_t column_count,
    const char *const *column_names,
    const uint32_t *type_oids,
    const char *const *values,
    const int32_t *lengths,
    const int16_t *formats);

/*
 * Owns a managed root for this process, just like pglite_open + connect.
 * Serialize calls externally, including callbacks. Do not mix with the
 * high-level session API. Closing this connection is terminal. Connections
 * from pglite_protocol_attach_fd() instead own only their socket.
 */
PGLITE_API int pglite_protocol_open(const char *path,
                                    const char *dbname,
                                    pglite_protocol_conn **out_conn);

typedef int (*pglite_protocol_command_callback)(
    void *arg, const char *command_tag);

typedef int (*pglite_protocol_columns_callback)(
    void *arg,
    int32_t column_count,
    const char *const *column_names,
    const uint32_t *type_oids);

typedef int (*pglite_protocol_copy_out_callback)(
    void *arg, const char *data, int32_t len);

/*
 * COPY FROM STDIN source: fill data/len and return >0 for a chunk, 0 for EOF,
 * <0 to abort with CopyFail.
 */
typedef int (*pglite_protocol_copy_in_source)(
    void *arg, const char **data, int32_t *len);

typedef struct pglite_protocol_param
{
    const char *value;      /* NULL means SQL NULL */
    int32_t     len;        /* bytes; ignored when value is NULL */
    int16_t     format;     /* 0 = text, 1 = binary */
    uint32_t    oid;        /* 0 = let the server infer (text only) */
} pglite_protocol_param;

/*
 * Extended query protocol: Parse/Bind/Execute/Sync with parameters.
 * result_format is 0 for text and 1 for binary.
 */
PGLITE_API int pglite_protocol_exec_params(
    pglite_protocol_conn *conn,
    const char *sql,
    const pglite_protocol_param *params,
    int32_t param_count,
    int16_t result_format,
    pglite_protocol_columns_callback columns_cb,
    void *columns_arg,
    pglite_protocol_row_callback row_cb,
    void *row_arg,
    char **out_error);

PGLITE_API int pglite_protocol_copy_out(pglite_protocol_conn *conn,
                                        const char *sql,
                                        pglite_protocol_copy_out_callback callback,
                                        void *arg,
                                        char **out_error);

PGLITE_API int pglite_protocol_copy_in(pglite_protocol_conn *conn,
                                       const char *sql,
                                       pglite_protocol_copy_in_source source,
                                       void *arg,
                                       char **out_error);

PGLITE_API int pglite_protocol_query_ex2(
    pglite_protocol_conn *conn,
    const char *sql,
    pglite_protocol_columns_callback columns_cb,
    void *columns_arg,
    pglite_protocol_row_callback row_cb,
    void *row_arg,
    pglite_protocol_command_callback command_cb,
    void *command_arg,
    char **out_error);

PGLITE_API int pglite_protocol_query_ex(pglite_protocol_conn *conn,
                                        const char *sql,
                                        pglite_protocol_columns_callback columns_cb,
                                        void *columns_arg,
                                        pglite_protocol_row_callback callback,
                                        void *arg,
                                        char **out_error);

PGLITE_API int pglite_protocol_query(pglite_protocol_conn *conn,
                                     const char *sql,
                                     pglite_protocol_row_callback callback,
                                     void *arg,
                                     char **out_error);

PGLITE_API const char *pglite_protocol_command_tag(pglite_protocol_conn *conn);

/*
 * Asynchronous notifications.  Notifications are delivered by the backend
 * between commands; poll returns 1 when one was dequeued, 0 when the queue is
 * empty.
 */
PGLITE_API int pglite_protocol_notify_poll(pglite_protocol_conn *conn,
                                           char **out_channel,
                                           char **out_payload);

PGLITE_API const char *pglite_protocol_sqlstate(pglite_protocol_conn *conn);

/* ErrorResponse fields: 'C' sqlstate, 'M' message, 'S' severity, 'D' detail,
 * 'H' hint.  Empty string when unset. */
PGLITE_API const char *pglite_protocol_error_field(pglite_protocol_conn *conn,
                                                   char field);
PGLITE_API int32_t pglite_protocol_error_position(pglite_protocol_conn *conn);

PGLITE_API void pglite_protocol_free_error(char *error);

/*
 * Advanced: attach an existing FE socket.  The connection does not own the
 * embedded backend and pglite_protocol_close() only closes the fd.
 */
PGLITE_API pglite_protocol_conn *pglite_protocol_attach_fd(int fd);

/*
 * Read one response from an attached socket (or after sending a raw request).
 * Used by wire mode and by parser tests.
 */
PGLITE_API int pglite_protocol_read_response_ex(
    pglite_protocol_conn *conn,
    pglite_protocol_columns_callback columns_cb,
    void *columns_arg,
    pglite_protocol_row_callback row_cb,
    void *row_arg,
    pglite_protocol_command_callback command_cb,
    void *command_arg,
    char **out_error);

PGLITE_API int pglite_protocol_read_response(
    pglite_protocol_conn *conn,
    pglite_protocol_columns_callback columns_cb,
    void *columns_arg,
    pglite_protocol_row_callback row_cb,
    void *row_arg,
    char **out_error);

PGLITE_API int pglite_protocol_close(pglite_protocol_conn **conn);

#ifdef __cplusplus
}
#endif

#endif /* PGLITE_PROTOCOL_H */
