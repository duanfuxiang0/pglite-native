#include "postgres.h"

#include "lib/stringinfo.h"
#include "miscadmin.h"
#include "storage/ipc.h"
#include "tcop/utility.h"
#include "utils/builtins.h"
#include "utils/memutils.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <unistd.h>

#include "../pglite/includes/pglite.h"
#include "../pglite/includes/pglite-native.h"
#include "../pglite/includes/pglite-protocol.h"

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

/* pglite-native error cleanup helper (see pglite-native/pgl_error.c). */
extern void clear_error(void);

typedef struct pglite_db_internal {
    MemoryContext ctx;
    char *prefix;
    char *pgdata;
    char *default_dbname;
    char *default_username;
    uint64 generation;
    bool initialized;
} pglite_db_internal;

typedef struct pglite_conn_internal pglite_conn_internal;

typedef struct pglite_conn_internal {
    MemoryContext ctx;
    pglite_database owner;
    char *dbname;
    char *username;
    uint64 generation;
    pglite_protocol_conn *proto;
    /*
     * Set by pglite_cancel() before it raises QueryCancelPending, and
     * consumed by pglite_proto_run_query()/pglite_proto_run_exec() after the
     * in-flight query has returned.  This prevents an unconsumed cancel from
     * poisoning a later query.
     */
    volatile bool cancel_requested;
    int wire_fd;
    char wire_path[108];
    pglite_notify_callback notify_callback;
    void *notify_user_data;
    char *err_sqlstate;
    char *err_message;
    char *err_detail;
    char *err_hint;
    int32_t err_position;
} pglite_conn_internal;

static void
pglite_notify_drain(pglite_conn_internal *conn)
{
	char	   *channel = NULL;
	char	   *payload = NULL;

	if (conn == NULL || conn->proto == NULL)
		return;

	while (pglite_protocol_notify_poll(conn->proto, &channel, &payload))
	{
		if (conn->notify_callback != NULL)
			conn->notify_callback(conn->notify_user_data, channel, payload);
		free(channel);
		free(payload);
		channel = NULL;
		payload = NULL;
	}
}

typedef struct PgliteResultField
{
    char *name;
    uint32 table_oid;
    int32 column_attno;
    uint32 type_oid;
    int16 type_len;
    int32 type_mod;
    int16 format_code;
} PgliteResultField;

typedef struct pglite_result_internal {
    MemoryContext ctx;
    int32 column_count;
    int64_t row_count;
    int64_t row_capacity;
    PgliteResultField *columns;
    char **values;
    int *lengths;
    bool *is_null;
    char *command_tag;
    char *error_message;
} pglite_result_internal;

typedef struct pglite_stmt_internal {
    MemoryContext ctx;
    pglite_connection connection;
    char *name;
    char *sql;
    uint64 generation;
} pglite_stmt_internal;

static uint32 pglite_stmt_counter = 0;

typedef enum PgliteRuntimeState {
    PGLITE_RUNTIME_CLOSED = 0,
    PGLITE_RUNTIME_OPENING,
    PGLITE_RUNTIME_BOOTSTRAPPING,
    PGLITE_RUNTIME_READY,
    PGLITE_RUNTIME_EXECUTING,
    PGLITE_RUNTIME_BROKEN,
    PGLITE_RUNTIME_CLOSING
} PgliteRuntimeState;

typedef enum PgliteResultClass {
    PGLITE_RESULT_SUCCESS = 0,
    PGLITE_RESULT_OPERATION_ERROR,
    PGLITE_RESULT_RUNTIME_BROKEN,
    PGLITE_RESULT_API_MISUSE
} PgliteResultClass;

static PgliteRuntimeState pglite_runtime_state = PGLITE_RUNTIME_CLOSED;
static PgliteResultClass pglite_last_result_class = PGLITE_RESULT_SUCCESS;
static volatile uint32 pglite_operation_in_flight = 0;
static uint64 pglite_runtime_generation = 0;
static pglite_db_internal *pglite_active_db = NULL;
static pglite_conn_internal *pglite_active_conn = NULL;
static void pglite_notify_drain(pglite_conn_internal *conn);
static pglite_protocol_conn *pglite_resident_proto = NULL;
static int pglite_root_lock_fd = -1;
static bool pglite_terminal_closed = false;

static void pglite_set_error(char **out_error, const char *message);

static int
pglite_root_lock_acquire(const char *prefix, char **out_error)
{
	char		path[PATH_MAX];
	int			fd;

	if (pglite_root_lock_fd >= 0)
		return 0;

	snprintf(path, sizeof(path), "%s/.pglite.lock", prefix);
	fd = open(path, O_CREAT | O_RDWR, 0600);
	if (fd < 0)
	{
		pglite_set_error(out_error, "cannot create data directory lock file");
		return -1;
	}
	if (flock(fd, LOCK_EX | LOCK_NB) != 0)
	{
		close(fd);
		pglite_set_error(out_error,
						 "database directory is locked by another process");
		return -1;
	}
	pglite_root_lock_fd = fd;
	return 0;
}

static void
pglite_root_lock_release(void)
{
	if (pglite_root_lock_fd >= 0)
	{
		(void) flock(pglite_root_lock_fd, LOCK_UN);
		close(pglite_root_lock_fd);
		pglite_root_lock_fd = -1;
	}
}

static MemoryContext
pglite_api_context(void)
{
    static MemoryContext api_ctx = NULL;

    /*
     * With the out-of-process initdb helper the host process has not run
     * main_post() yet, so TopMemoryContext may still be NULL.  Create the
     * basic memory system before any palloc/initStringInfo call in the API.
     */
    if (TopMemoryContext == NULL)
        MemoryContextInit();

    if (api_ctx == NULL)
        api_ctx = AllocSetContextCreate(TopMemoryContext,
                                        "pglite_api",
                                        ALLOCSET_DEFAULT_SIZES);
    return api_ctx;
}

static void
pglite_set_result_class(PgliteResultClass result_class)
{
    pglite_last_result_class = result_class;
}

static void
pglite_set_error(char **out_error, const char *message)
{
    if (!out_error || *out_error != NULL || !message)
        return;

    *out_error = MemoryContextStrdup(pglite_api_context(), message);
}

static bool
pglite_begin_operation(char **out_error)
{
    uint32 expected = 0;

    if (!__atomic_compare_exchange_n(&pglite_operation_in_flight,
                                     &expected,
                                     1,
                                     false,
                                     __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE))
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        pglite_set_error(out_error, "pglite operation already in progress");
        return false;
    }
    return true;
}

static void
pglite_end_operation(void)
{
    __atomic_store_n(&pglite_operation_in_flight, 0, __ATOMIC_RELEASE);
}

static bool
pglite_require_runtime_ready(char **out_error)
{
    if (pglite_runtime_state == PGLITE_RUNTIME_BROKEN)
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        pglite_set_error(out_error, "runtime is BROKEN; only disconnect/close are allowed");
        return false;
    }

    if (pglite_runtime_state != PGLITE_RUNTIME_READY)
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        pglite_set_error(out_error, "runtime is not READY");
        return false;
    }

    return true;
}

static bool
pglite_conn_is_active(const pglite_conn_internal *conn)
{
    if (conn == NULL)
        return false;

    return conn->generation == pglite_runtime_generation;
}

/*
 * ---------------------------------------------------------------------------
 * Protocol-engine result builders
 * ---------------------------------------------------------------------------
 */

static void
pglite_proto_atexit(void)
{
    if (pglite_resident_proto != NULL)
        (void) pglite_protocol_close(&pglite_resident_proto);
}


static bool
pglite_result_ensure_capacity(pglite_result_internal *result, int64_t required_rows)
{
    if (result->column_count <= 0)
        return true;

    if (required_rows <= result->row_capacity)
        return true;

    int64_t new_capacity = result->row_capacity > 0 ? result->row_capacity : 16;
    while (new_capacity < required_rows)
        new_capacity *= 2;

    int64_t total_cells = new_capacity * result->column_count;

    result->values = result->values
        ? (char **) repalloc(result->values, sizeof(char *) * total_cells)
        : (char **) palloc(sizeof(char *) * total_cells);
    result->lengths = result->lengths
        ? (int *) repalloc(result->lengths, sizeof(int) * total_cells)
        : (int *) palloc(sizeof(int) * total_cells);
    result->is_null = result->is_null
        ? (bool *) repalloc(result->is_null, sizeof(bool) * total_cells)
        : (bool *) palloc(sizeof(bool) * total_cells);

    int64_t old_cells = result->row_capacity * result->column_count;
    for (int64_t i = old_cells; i < total_cells; i++)
    {
        result->values[i] = NULL;
        result->lengths[i] = 0;
        result->is_null[i] = true;
    }

    result->row_capacity = new_capacity;
    return true;
}

static bool
pglite_sql_starts_with_copy(const char *sql)
{
	const unsigned char *p = (const unsigned char *) sql;

	if (p == NULL)
		return false;

	while (*p != '\0')
	{
		while (isspace(*p))
			p++;

		if (p[0] == '-' && p[1] == '-')
		{
			p += 2;
			while (*p != '\0' && *p != '\n')
				p++;
			continue;
		}

		if (p[0] == '/' && p[1] == '*')
		{
			p += 2;
			while (*p != '\0')
			{
				if (p[0] == '*' && p[1] == '/')
				{
					p += 2;
					break;
				}
				p++;
			}
			continue;
		}

		if (p[0] == ';')
		{
			p++;
			continue;
		}

		break;
	}

	if (pg_strncasecmp((const char *) p, "copy", 4) != 0)
		return false;

	return p[4] == '\0' || isspace(p[4]) || p[4] == '(';
}

static int
pglite_proto_columns_cb(void *arg, int32_t column_count,
                        const char *const *names, const uint32_t *oids)
{
    pglite_result_internal *result = (pglite_result_internal *) arg;
    MemoryContext old;

    old = MemoryContextSwitchTo(result->ctx);
    result->column_count = column_count;
    if (column_count > 0)
    {
        result->columns = (PgliteResultField *)
            palloc0(sizeof(PgliteResultField) * column_count);
        for (int32_t i = 0; i < column_count; i++)
        {
            result->columns[i].name = pstrdup(names && names[i] ? names[i] : "");
            result->columns[i].type_oid = oids ? oids[i] : 0;
            result->columns[i].format_code = 0;
        }
    }
    MemoryContextSwitchTo(old);
    return 0;
}

static int
pglite_proto_row_cb(void *arg, int32_t column_count,
                    const char *const *names, const uint32_t *oids,
                    const char *const *values, const int32_t *lengths,
                    const int16_t *formats)
{
    pglite_result_internal *result = (pglite_result_internal *) arg;
    MemoryContext old;
    int64_t base;

    (void) names;
    (void) oids;

    old = MemoryContextSwitchTo(result->ctx);
    if (!pglite_result_ensure_capacity(result, result->row_count + 1))
    {
        MemoryContextSwitchTo(old);
        return 1;
    }

    base = result->row_count * result->column_count;
    for (int32_t i = 0; i < result->column_count; i++)
    {
        int64_t idx = base + i;

        if (i >= column_count || values[i] == NULL || lengths[i] < 0)
        {
            result->values[idx] = NULL;
            result->lengths[idx] = 0;
            result->is_null[idx] = true;
            continue;
        }

        char *copy = (char *) palloc((size_t) lengths[i] + 1);
        memcpy(copy, values[i], (size_t) lengths[i]);
        copy[lengths[i]] = '\0';

        result->values[idx] = copy;
        result->lengths[idx] = lengths[i];
        result->is_null[idx] = false;
        if (result->columns != NULL && formats != NULL)
            result->columns[i].format_code = formats[i];
    }

    result->row_count++;
    MemoryContextSwitchTo(old);
    return 0;
}

static bool
pglite_backend_died(void)
{
    return pglite_resident_proto != NULL && !pgl_native_embedded_alive();
}

static void
pglite_conn_clear_error_fields(pglite_conn_internal *conn)
{
    if (conn == NULL)
        return;
    if (conn->err_sqlstate) { pfree(conn->err_sqlstate); conn->err_sqlstate = NULL; }
    if (conn->err_message) { pfree(conn->err_message); conn->err_message = NULL; }
    if (conn->err_detail) { pfree(conn->err_detail); conn->err_detail = NULL; }
    if (conn->err_hint) { pfree(conn->err_hint); conn->err_hint = NULL; }
    conn->err_position = 0;
}

static void
pglite_conn_capture_error_fields(pglite_conn_internal *conn)
{
    const char *v;

    if (conn == NULL || conn->proto == NULL)
        return;
    pglite_conn_clear_error_fields(conn);

    v = pglite_protocol_error_field(conn->proto, 'C');
    if (v != NULL && v[0] != '\0')
        conn->err_sqlstate = MemoryContextStrdup(conn->ctx, v);
    v = pglite_protocol_error_field(conn->proto, 'M');
    if (v != NULL && v[0] != '\0')
        conn->err_message = MemoryContextStrdup(conn->ctx, v);
    v = pglite_protocol_error_field(conn->proto, 'D');
    if (v != NULL && v[0] != '\0')
        conn->err_detail = MemoryContextStrdup(conn->ctx, v);
    v = pglite_protocol_error_field(conn->proto, 'H');
    if (v != NULL && v[0] != '\0')
        conn->err_hint = MemoryContextStrdup(conn->ctx, v);
    conn->err_position = pglite_protocol_error_position(conn->proto);
}

static pglite_state
pglite_proto_fail(pglite_connection conn, char *proto_error,
                  char **out_error, const char *fallback)
{
    pglite_conn_capture_error_fields(conn);
    if (pglite_backend_died())
    {
        pglite_runtime_state = PGLITE_RUNTIME_BROKEN;
        pglite_set_result_class(PGLITE_RESULT_RUNTIME_BROKEN);
        pglite_set_error(out_error, "embedded backend terminated unexpectedly");
        pglite_protocol_free_error(proto_error);
        return PGLITE_ERROR;
    }
    if (out_error)
        *out_error = MemoryContextStrdup(pglite_api_context(),
                                         proto_error ? proto_error : fallback);
    pglite_protocol_free_error(proto_error);
    pglite_set_result_class(PGLITE_RESULT_OPERATION_ERROR);
    return PGLITE_ERROR;
}

static pglite_state
pglite_proto_run_query(pglite_connection conn, const char *sql,
                       pglite_result *out_result, char **out_error)
{
    char *proto_error = NULL;

    if (out_error)
        *out_error = NULL;
    if (out_result)
        *out_result = NULL;

    if (pglite_sql_starts_with_copy(sql))
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        pglite_set_error(out_error,
                         "COPY is not supported in pglite native host ABI yet");
        return PGLITE_ERROR;
    }

    /* Consume any stale cancel before the new query starts. */
    __atomic_store_n(&conn->cancel_requested, false, __ATOMIC_RELEASE);
    pglite_conn_clear_error_fields(conn);

    pglite_runtime_state = PGLITE_RUNTIME_EXECUTING;

    if (!out_result)
    {
        int rc = pglite_protocol_query(conn->proto, sql, NULL, NULL,
                                       &proto_error);

        if (rc != 0)
        {
            pglite_state fail = pglite_proto_fail(conn, proto_error, out_error,
                                                  "pglite error");

            if (pglite_runtime_state != PGLITE_RUNTIME_BROKEN)
                pglite_runtime_state = PGLITE_RUNTIME_READY;
            return fail;
        }

        pglite_runtime_state = PGLITE_RUNTIME_READY;
        pglite_notify_drain(conn);
        pglite_set_result_class(PGLITE_RESULT_SUCCESS);
        if (__atomic_exchange_n(&conn->cancel_requested, false, __ATOMIC_ACQ_REL))
        {
            (void) pglite_protocol_query(conn->proto, "SELECT 1;",
                                         NULL, NULL, NULL);
        }
        return PGLITE_SUCCESS;
    }

    MemoryContext ctx = AllocSetContextCreate(pglite_api_context(),
                                              "pglite_result",
                                              ALLOCSET_DEFAULT_SIZES);
    pglite_result_internal *result = (pglite_result_internal *)
        MemoryContextAllocZero(ctx, sizeof(pglite_result_internal));
    result->ctx = ctx;

    int rc = pglite_protocol_query_ex(conn->proto, sql,
                                      pglite_proto_columns_cb, result,
                                      pglite_proto_row_cb, result,
                                      &proto_error);
    if (rc != 0)
    {
        pglite_state fail = pglite_proto_fail(conn, proto_error, out_error,
                                              "pglite error");

        MemoryContextDelete(ctx);
        if (pglite_runtime_state != PGLITE_RUNTIME_BROKEN)
            pglite_runtime_state = PGLITE_RUNTIME_READY;
        return fail;
    }

    const char *tag = pglite_protocol_command_tag(conn->proto);
    if (tag != NULL && tag[0] != '\0')
    {
        MemoryContext old = MemoryContextSwitchTo(ctx);

        result->command_tag = pstrdup(tag);
        MemoryContextSwitchTo(old);
    }

    *out_result = result;
    pglite_runtime_state = PGLITE_RUNTIME_READY;
    pglite_notify_drain(conn);
    pglite_set_result_class(PGLITE_RESULT_SUCCESS);
    if (__atomic_exchange_n(&conn->cancel_requested, false, __ATOMIC_ACQ_REL))
    {
        (void) pglite_protocol_query(conn->proto, "SELECT 1;",
                                     NULL, NULL, NULL);
    }
    return PGLITE_SUCCESS;
}

static pglite_state
pglite_proto_run_params(pglite_connection conn, const char *sql,
                        const char *const *params, size_t param_count,
                        pglite_result *out_result, char **out_error)
{
    char *proto_error = NULL;
    pglite_protocol_param *pp = NULL;
    int32_t pcount = (int32_t) param_count;

    if (out_error)
        *out_error = NULL;
    if (out_result)
        *out_result = NULL;

    if (param_count > (size_t) INT32_MAX)
    {
        pglite_set_error(out_error, "too many parameters");
        return PGLITE_ERROR;
    }

    if (pglite_sql_starts_with_copy(sql))
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        pglite_set_error(out_error,
                         "COPY is not supported in pglite native host ABI yet");
        return PGLITE_ERROR;
    }

    if (pcount > 0)
    {
        MemoryContext old = MemoryContextSwitchTo(pglite_api_context());

        pp = (pglite_protocol_param *)
            palloc0(sizeof(pglite_protocol_param) * pcount);
        for (int32_t i = 0; i < pcount; i++)
        {
            if (params != NULL && params[i] != NULL)
            {
                pp[i].value = params[i];
                pp[i].len = (int32_t) strlen(params[i]);
                pp[i].format = 0;
                pp[i].oid = 0;
            }
            else
            {
                pp[i].value = NULL;
                pp[i].len = 0;
                pp[i].format = 0;
                pp[i].oid = 0;
            }
        }
        MemoryContextSwitchTo(old);
    }

    __atomic_store_n(&conn->cancel_requested, false, __ATOMIC_RELEASE);
    pglite_conn_clear_error_fields(conn);
    pglite_runtime_state = PGLITE_RUNTIME_EXECUTING;

    if (!out_result)
    {
        int rc = pglite_protocol_exec_params(conn->proto, sql, pp, pcount, 0,
                                             NULL, NULL, NULL, NULL,
                                             &proto_error);

        if (pp)
            pfree(pp);
        pglite_runtime_state = PGLITE_RUNTIME_READY;
        if (rc != 0)
            return pglite_proto_fail(conn, proto_error, out_error, "pglite error");
        pglite_set_result_class(PGLITE_RESULT_SUCCESS);
        return PGLITE_SUCCESS;
    }

    MemoryContext ctx = AllocSetContextCreate(pglite_api_context(),
                                              "pglite_result",
                                              ALLOCSET_DEFAULT_SIZES);
    pglite_result_internal *result = (pglite_result_internal *)
        MemoryContextAllocZero(ctx, sizeof(pglite_result_internal));
    result->ctx = ctx;

    int rc = pglite_protocol_exec_params(conn->proto, sql, pp, pcount, 0,
                                         pglite_proto_columns_cb, result,
                                         pglite_proto_row_cb, result,
                                         &proto_error);
    if (pp)
        pfree(pp);

    if (rc != 0)
    {
        pglite_state fail = pglite_proto_fail(conn, proto_error, out_error,
                                              "pglite error");

        MemoryContextDelete(ctx);
        if (pglite_runtime_state != PGLITE_RUNTIME_BROKEN)
            pglite_runtime_state = PGLITE_RUNTIME_READY;
        return fail;
    }

    const char *tag = pglite_protocol_command_tag(conn->proto);
    if (tag != NULL && tag[0] != '\0')
    {
        MemoryContext old = MemoryContextSwitchTo(ctx);

        result->command_tag = pstrdup(tag);
        MemoryContextSwitchTo(old);
    }

    *out_result = result;
    pglite_runtime_state = PGLITE_RUNTIME_READY;
    pglite_notify_drain(conn);
    pglite_set_result_class(PGLITE_RESULT_SUCCESS);
    return PGLITE_SUCCESS;
}

typedef struct PgliteProtoExecCtx
{
    pglite_exec_callback callback;
    void *user_data;
} PgliteProtoExecCtx;

static int
pglite_proto_exec_row_cb(void *arg, int32_t column_count,
                         const char *const *names, const uint32_t *oids,
                         const char *const *values, const int32_t *lengths,
                         const int16_t *formats)
{
    PgliteProtoExecCtx *ctx = (PgliteProtoExecCtx *) arg;

    (void) oids;
    (void) lengths;
    (void) formats;

    if (ctx->callback == NULL)
        return 0;

    return ctx->callback(ctx->user_data, column_count, values, names) != 0
        ? 1 : 0;
}

static pglite_state
pglite_proto_run_exec(pglite_connection conn, const char *sql,
                      pglite_exec_callback callback, void *user_data,
                      char **out_error)
{
    PgliteProtoExecCtx ctx = { .callback = callback, .user_data = user_data };
    char *proto_error = NULL;

    if (out_error)
        *out_error = NULL;

    if (pglite_sql_starts_with_copy(sql))
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        pglite_set_error(out_error,
                         "COPY is not supported in pglite native host ABI yet");
        return PGLITE_ERROR;
    }

    __atomic_store_n(&conn->cancel_requested, false, __ATOMIC_RELEASE);
    pglite_conn_clear_error_fields(conn);

    pglite_runtime_state = PGLITE_RUNTIME_EXECUTING;
    int rc = pglite_protocol_query(conn->proto, sql,
                                   pglite_proto_exec_row_cb, &ctx,
                                   &proto_error);
    pglite_runtime_state = PGLITE_RUNTIME_READY;
    if (__atomic_exchange_n(&conn->cancel_requested, false, __ATOMIC_ACQ_REL))
    {
        (void) pglite_protocol_query(conn->proto, "SELECT 1;",
                                     NULL, NULL, NULL);
    }

    if (rc != 0)
        return pglite_proto_fail(conn, proto_error, out_error,
                                 "pglite_exec callback requested abort");

    pglite_notify_drain(conn);
    pglite_set_result_class(PGLITE_RESULT_SUCCESS);
    return PGLITE_SUCCESS;
}

/*
 * COPY stream validator: pglite_copy_out() requires COPY ... TO STDOUT,
 * pglite_copy_in() requires COPY ... FROM STDIN.  Server-side file paths and
 * PROGRAM are rejected outright: the embedded backend runs with the host's
 * privileges, so file/program COPY is a host-security boundary.
 *
 * The scan skips quoted strings and dollar quotes so a literal containing
 * "TO '/x'" inside data cannot confuse the check.
 */
static bool
pglite_sql_copy_stream_only(const char *sql, bool want_out)
{
    bool in_squote = false;
    bool saw_direction = false;
    bool saw_stream = false;
    const char *p = sql;

    while (*p != '\0')
    {
        if (in_squote)
        {
            if (*p == '\'')
            {
                if (p[1] == '\'')
                    p += 2;
                else
                {
                    in_squote = false;
                    p++;
                }
                continue;
            }
            p++;
            continue;
        }
        if (*p == '\'')
        {
            /* Quoted string right after TO/FROM means a file path. */
            if (saw_direction && !saw_stream)
                return false;
            in_squote = true;
            p++;
            continue;
        }
        if ((p[0] == 'T' || p[0] == 't') &&
            (p[1] == 'O' || p[1] == 'o') &&
            (p == sql || isspace((unsigned char) p[-1])))
        {
            saw_direction = want_out;
            p += 2;
            continue;
        }
        if ((p[0] == 'F' || p[0] == 'f') &&
            (p[1] == 'R' || p[1] == 'r') &&
            (p[2] == 'O' || p[2] == 'o') &&
            (p[3] == 'M' || p[3] == 'm') &&
            (p == sql || isspace((unsigned char) p[-1])))
        {
            saw_direction = !want_out;
            p += 4;
            continue;
        }
        if ((p[0] == 'P' || p[0] == 'p') &&
            pg_strncasecmp(p, "program", 7) == 0 &&
            (p == sql || isspace((unsigned char) p[-1])) &&
            (p[7] == '\0' || isspace((unsigned char) p[7])))
            return false;
        if ((p[0] == 'S' || p[0] == 's') &&
            pg_strncasecmp(p, "stdout", 6) == 0 &&
            (p == sql || isspace((unsigned char) p[-1])))
        {
            if (want_out && saw_direction)
                saw_stream = true;
            p += 6;
            continue;
        }
        if ((p[0] == 'S' || p[0] == 's') &&
            pg_strncasecmp(p, "stdin", 5) == 0 &&
            (p == sql || isspace((unsigned char) p[-1])))
        {
            if (!want_out && saw_direction)
                saw_stream = true;
            p += 5;
            continue;
        }
        p++;
    }

    return saw_direction && saw_stream;
}

static pglite_state
pglite_run_sql_boundary_owned(pglite_connection conn, const char *sql,
                              pglite_result *out_result, char **out_error)
{
    return pglite_proto_run_query(conn, sql, out_result, out_error);
}

static const char *
pglite_default_user(void)
{
    const char *env = getenv("PGUSER");
    return (env && *env) ? env : "postgres";
}

static const char *
pglite_default_db(void)
{
    const char *env = getenv("PGDATABASE");

    /*
     * Boot into "postgres", not template1: template1 has CREATE/TEMP revoked
     * from PUBLIC (stock security default), which breaks non-superuser temp
     * tables and surprises every client that expects a normal database.
     */
    return (env && *env) ? env : "postgres";
}

static const char *
pglite_normalize_prefix(const char *prefix, char *buf, size_t buflen)
{
    size_t cwd_len;
    size_t prefix_len;

    if (!prefix || !*prefix)
        return prefix;

    if (prefix[0] == '/')
        return prefix;

    if (!buf || buflen == 0)
        return prefix;

    if (!getcwd(buf, buflen))
        return prefix;

    cwd_len = strlen(buf);
    prefix_len = strlen(prefix);
    if (cwd_len + 1 + prefix_len + 1 > buflen)
        return prefix;

    buf[cwd_len] = '/';
    memcpy(buf + cwd_len + 1, prefix, prefix_len + 1);
    return buf;
}

static void
pglite_apply_prefix(const char *prefix)
{
    char normalized_prefix[PATH_MAX];
    const char *effective_prefix;
    if (!prefix || !*prefix)
        return;

    effective_prefix = pglite_normalize_prefix(prefix,
                                               normalized_prefix,
                                               sizeof(normalized_prefix));

    char data_dir[PATH_MAX];
    snprintf(data_dir, sizeof(data_dir), "%s/base", effective_prefix);

    setenv("PREFIX", effective_prefix, 1);
    setenv("PGSYSCONFDIR", effective_prefix, 1);
    setenv("PGDATA", data_dir, 1);
    setenv("PGUSER", "postgres", 1);
    /*
     * Do not set PGDATABASE here: pglite_default_db() reads it, and forcing
     * "template1" made the embedded backend boot into a database where TEMP
     * is revoked from PUBLIC.  The database is chosen by pglite_default_db()
     * (env override, else "postgres") and passed explicitly.
     */
    setenv("PGCLIENTENCODING", "UTF8", 1);
    setenv("LC_ALL", "C", 1);
}

/*
 * ---------------------------------------------------------------------------
 * Managed-root descriptor
 * ---------------------------------------------------------------------------
 *
 * A pglite-managed data directory carries a pglite.json descriptor written
 * after a successful initdb.  pglite_open() validates it (plus PG_VERSION,
 * pg_control and pg_wal) and refuses directories it did not create.  The
 * descriptor is deliberately byte-exact: we are the only writer.
 */

static bool
pglite_read_pg_major(const char *prefix, int *major)
{
	char		path[PATH_MAX];
	char		buf[32];
	FILE	   *f;

	snprintf(path, sizeof(path), "%s/base/PG_VERSION", prefix);
	f = fopen(path, "r");
	if (f == NULL)
		return false;
	if (fgets(buf, sizeof(buf), f) == NULL)
	{
		fclose(f);
		return false;
	}
	fclose(f);
	*major = atoi(buf);
	return *major > 0;
}

static int
pglite_descriptor_expected(const char *prefix, char *buf, size_t len)
{
	int			major;

	if (!pglite_read_pg_major(prefix, &major))
		return -1;
	return snprintf(buf, len,
					"{\n"
					"  \"schema\": \"pglite-root-v1\",\n"
					"  \"engineFamily\": \"native\",\n"
					"  \"pgdata\": \"base\",\n"
					"  \"postgresMajor\": %d,\n"
					"  \"physicalFormat\": \"native-pg%d-v1\"\n"
					"}\n",
					major, major);
}

static int
pglite_write_descriptor(const char *prefix)
{
	char		path[PATH_MAX];
	char		tmp[PATH_MAX];
	char		content[512];
	int			n;
	FILE	   *f;

	n = pglite_descriptor_expected(prefix, content, sizeof(content));
	if (n < 0 || (size_t) n >= sizeof(content))
		return -1;

	snprintf(tmp, sizeof(tmp), "%s/pglite.json.tmp", prefix);
	snprintf(path, sizeof(path), "%s/pglite.json", prefix);

	f = fopen(tmp, "w");
	if (f == NULL)
		return -1;
	if (fwrite(content, 1, (size_t) n, f) != (size_t) n || fclose(f) != 0)
	{
		remove(tmp);
		return -1;
	}
	if (rename(tmp, path) != 0)
	{
		remove(tmp);
		return -1;
	}
	return 0;
}

static void
pglite_remove_tree(const char *path)
{
	DIR		   *dir = opendir(path);
	struct dirent *ent;

	if (dir == NULL)
	{
		remove(path);
		return;
	}
	while ((ent = readdir(dir)) != NULL)
	{
		char		child[PATH_MAX];
		struct stat st;

		if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
			continue;
		snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
		if (lstat(child, &st) != 0)
			continue;
		if (S_ISDIR(st.st_mode))
			pglite_remove_tree(child);
		else
			remove(child);
	}
	closedir(dir);
	rmdir(path);
}

static bool
pglite_validate_root(const char *prefix)
{
	char		path[PATH_MAX];
	char		expected[512];
	char		actual[512];
	struct stat st;
	int			major;
	int			n;
	FILE	   *f;
	size_t		got;

	snprintf(path, sizeof(path), "%s/base", prefix);
	if (lstat(path, &st) != 0 || !S_ISDIR(st.st_mode))
	{
		fprintf(stderr, "[pglite] open refused: %s is not a real directory\n",
				path);
		return false;
	}

	if (!pglite_read_pg_major(prefix, &major) ||
		major != atoi(PG_MAJORVERSION))
	{
		fprintf(stderr, "[pglite] open refused: PG_VERSION mismatch "
				"(engine is %s)\n", PG_MAJORVERSION);
		return false;
	}

	snprintf(path, sizeof(path), "%s/base/global/pg_control", prefix);
	if (stat(path, &st) != 0 || st.st_size <= 0)
	{
		fprintf(stderr, "[pglite] open refused: pg_control missing or empty\n");
		return false;
	}

	snprintf(path, sizeof(path), "%s/base/pg_wal", prefix);
	if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode))
	{
		fprintf(stderr, "[pglite] open refused: pg_wal missing\n");
		return false;
	}

	n = pglite_descriptor_expected(prefix, expected, sizeof(expected));
	if (n < 0)
		return false;

	snprintf(path, sizeof(path), "%s/pglite.json", prefix);
	f = fopen(path, "r");
	if (f == NULL)
	{
		fprintf(stderr, "[pglite] open refused: not a pglite-managed "
				"directory (pglite.json missing)\n");
		return false;
	}
	got = fread(actual, 1, sizeof(actual) - 1, f);
	fclose(f);
	actual[got] = '\0';

	if (got != (size_t) n || memcmp(actual, expected, (size_t) n) != 0)
	{
		fprintf(stderr, "[pglite] open refused: pglite.json does not match "
				"this engine\n");
		return false;
	}
	return true;
}

static bool
pglite_bootstrap_engine(const char *path)
{
    static bool initialized = false;
    static char active_prefix[PATH_MAX];
    char normalized_prefix[PATH_MAX];
    const char *effective_path;

    effective_path = pglite_normalize_prefix(path,
                                             normalized_prefix,
                                             sizeof(normalized_prefix));

	if (initialized)
	{
		if (strcmp(active_prefix, effective_path) != 0)
		{
			pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
			return false;
		}
		return true;
	}

    pglite_apply_prefix(path);

	{
		char		pg_version[PATH_MAX];
		bool		fresh;

		snprintf(pg_version, sizeof(pg_version), "%s/base/PG_VERSION",
				 effective_path);
		fresh = (access(pg_version, F_OK) != 0);

		if (!fresh && !pglite_validate_root(effective_path))
		{
			pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
			return false;
		}

		pglite_runtime_state = PGLITE_RUNTIME_OPENING;

		if (pgl_native_startup(effective_path, pglite_default_db()) != 0)
			return false;

		pglite_runtime_state = PGLITE_RUNTIME_BOOTSTRAPPING;

		if (pgl_native_run_initdb_helper(effective_path,
										 pglite_default_db()) != 0)
		{
			/*
			 * A failed initdb must not leave a partial cluster behind;
			 * only remove directories this call created.
			 */
			if (fresh)
			{
				char		base[PATH_MAX];

				snprintf(base, sizeof(base), "%s/base", effective_path);
				pglite_remove_tree(base);
			}
			return false;
		}

		if (fresh && pglite_write_descriptor(effective_path) != 0)
		{
			fprintf(stderr, "[pglite] failed to write pglite.json\n");
			return false;
		}
	}

	strlcpy(active_prefix, effective_path, sizeof(active_prefix));
	initialized = true;
	return true;
}

PGLITE_API pglite_state
pglite_open(const char *path, pglite_database *out_db)
{
    char normalized_prefix[PATH_MAX];
    const char *effective_path;
    bool bootstrap_ok = false;

    if (!path || !out_db)
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        return PGLITE_ERROR;
    }

	*out_db = NULL;

	/*
	 * initdb/bootstrap can run with ExitOnAnyError=true, but host-side open
	 * validations must not inherit that sticky mode.
	 */
	ExitOnAnyError = false;

	if (pglite_terminal_closed)
	{
		pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
		return PGLITE_ERROR;
	}

	if (!pglite_begin_operation(NULL))
		return PGLITE_ERROR;

    if (pglite_runtime_state != PGLITE_RUNTIME_CLOSED)
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        pglite_end_operation();
        return PGLITE_ERROR;
    }

    effective_path = pglite_normalize_prefix(path,
                                             normalized_prefix,
                                             sizeof(normalized_prefix));

    {
        char	   *lock_error = NULL;

        if (pglite_root_lock_acquire(effective_path, &lock_error) != 0)
        {
            pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
            if (lock_error != NULL)
            {
                fprintf(stderr, "[pglite] open refused: %s\n", lock_error);
                pfree(lock_error);
            }
            pglite_end_operation();
            return PGLITE_ERROR;
        }
    }

    MemoryContext ctx = pglite_api_context();

    PG_TRY();
    {
        bootstrap_ok = pglite_bootstrap_engine(effective_path);
    }
    PG_CATCH();
    {
        bootstrap_ok = false;
        clear_error();
        pglite_set_result_class(PGLITE_RESULT_OPERATION_ERROR);
    }
    PG_END_TRY();

    if (!bootstrap_ok)
    {
        pglite_root_lock_release();
        if (pglite_runtime_state != PGLITE_RUNTIME_BROKEN)
            pglite_runtime_state = PGLITE_RUNTIME_CLOSED;
        pglite_end_operation();
        return PGLITE_ERROR;
    }

    pglite_db_internal *db = (pglite_db_internal *)
        MemoryContextAllocZero(ctx, sizeof(pglite_db_internal));

    db->ctx = ctx;
    db->prefix = MemoryContextStrdup(ctx, effective_path);

    {
        char data_dir[PATH_MAX];
        snprintf(data_dir, sizeof(data_dir), "%s/base", effective_path);
        db->pgdata = MemoryContextStrdup(ctx, data_dir);
    }

    db->default_dbname = MemoryContextStrdup(ctx, pglite_default_db());
    db->default_username = MemoryContextStrdup(ctx, pglite_default_user());
    db->generation = ++pglite_runtime_generation;
    db->initialized = true;
    *out_db = db;
    pglite_active_db = db;
    pglite_active_conn = NULL;
    pglite_runtime_state = PGLITE_RUNTIME_READY;
    pglite_set_result_class(PGLITE_RESULT_SUCCESS);
    pglite_end_operation();
    return PGLITE_SUCCESS;
}

PGLITE_API void
pglite_close(pglite_database *db_ptr)
{
    if (!db_ptr || !*db_ptr)
        return;

    if (!pglite_begin_operation(NULL))
        return;

    if (pglite_runtime_state != PGLITE_RUNTIME_READY &&
        pglite_runtime_state != PGLITE_RUNTIME_BROKEN &&
        pglite_runtime_state != PGLITE_RUNTIME_CLOSED)
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        pglite_end_operation();
        return;
    }

    pglite_db_internal *db = *db_ptr;
    pglite_runtime_state = PGLITE_RUNTIME_CLOSING;
    pglite_active_conn = NULL;

    if (db->prefix)
        pfree(db->prefix);
    if (db->pgdata)
        pfree(db->pgdata);
    if (db->default_dbname)
        pfree(db->default_dbname);
    if (db->default_username)
        pfree(db->default_username);

    pfree(db);
    *db_ptr = NULL;
    pglite_active_db = NULL;
    pglite_runtime_state = PGLITE_RUNTIME_CLOSED;
    pglite_set_result_class(PGLITE_RESULT_SUCCESS);
    pglite_end_operation();
}

PGLITE_API pglite_state
pglite_connect(pglite_database db, pglite_connection *out_conn)
{
    if (!db || !out_conn)
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        return PGLITE_ERROR;
    }

    *out_conn = NULL;

    if (!pglite_begin_operation(NULL))
        return PGLITE_ERROR;

    if (!pglite_require_runtime_ready(NULL))
    {
        pglite_end_operation();
        return PGLITE_ERROR;
    }

    if (db != pglite_active_db || db->generation != pglite_runtime_generation)
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        pglite_end_operation();
        return PGLITE_ERROR;
    }

    if (pglite_active_conn != NULL &&
        pglite_conn_is_active(pglite_active_conn))
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        pglite_end_operation();
        return PGLITE_ERROR;
    }

    if (pglite_resident_proto == NULL)
    {
        if (pglite_protocol_open(db->prefix, db->default_dbname,
                                 &pglite_resident_proto) != 0)
        {
            pglite_set_result_class(PGLITE_RESULT_OPERATION_ERROR);
            pglite_end_operation();
            return PGLITE_ERROR;
        }
        atexit(pglite_proto_atexit);
    }

    MemoryContext ctx = pglite_api_context();

    pglite_conn_internal *conn = (pglite_conn_internal *)
        MemoryContextAllocZero(ctx, sizeof(pglite_conn_internal));

    conn->ctx = ctx;
    conn->owner = db;
    conn->dbname = MemoryContextStrdup(ctx, db->default_dbname);
    conn->username = MemoryContextStrdup(ctx, db->default_username);
    conn->generation = db->generation;
    conn->proto = pglite_resident_proto;
    conn->wire_fd = -1;

    *out_conn = conn;
    pglite_active_conn = conn;
    pglite_set_result_class(PGLITE_RESULT_SUCCESS);
    pglite_end_operation();
    return PGLITE_SUCCESS;
}

PGLITE_API void
pglite_disconnect(pglite_connection *conn_ptr)
{
    if (!conn_ptr || !*conn_ptr)
        return;

    if (!pglite_begin_operation(NULL))
        return;

    pglite_conn_internal *conn = *conn_ptr;

    /*
     * Reset session-scoped state before releasing the handle.  The resident
     * backend is reused by the next pglite_open()/pglite_connect() pair, so a
     * plain handle free would leak TEMP tables, prepared statements, cursors
     * and session GUCs across the logical close/reopen boundary.
     *
     * DISCARD ALL cannot run inside a transaction block, hence the ROLLBACK.
     * ROLLBACK outside a transaction is a WARNING, not an error.
     */
    if (pglite_runtime_state == PGLITE_RUNTIME_READY &&
        pglite_conn_is_active(conn))
    {
        /*
         * ROLLBACK and DISCARD ALL must be separate simple queries: a
         * multi-statement simple query runs inside an implicit transaction
         * block, and DISCARD ALL is not allowed there.
         */
        (void) pglite_protocol_query(conn->proto, "ROLLBACK;",
                                     NULL, NULL, NULL);
        (void) pglite_protocol_query(conn->proto, "DISCARD ALL;",
                                     NULL, NULL, NULL);
    }

    if (conn->wire_fd >= 0)
    {
        (void) pgl_native_wire_stop();
        close(conn->wire_fd);
        unlink(conn->wire_path);
        conn->wire_fd = -1;
    }

    if (pglite_active_conn == conn)
        pglite_active_conn = NULL;

    if (conn->dbname)
        pfree(conn->dbname);
    if (conn->username)
        pfree(conn->username);
    pfree(conn);
    *conn_ptr = NULL;
    pglite_set_result_class(PGLITE_RESULT_SUCCESS);
    pglite_end_operation();
}

PGLITE_API pglite_state
pglite_exec(pglite_connection conn, const char *sql,
            pglite_exec_callback callback, void *user_data, char **out_error)
{
    if (!conn || !sql)
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        return PGLITE_ERROR;
    }

    if (out_error)
        *out_error = NULL;

    if (!pglite_begin_operation(out_error))
        return PGLITE_ERROR;

    if (!pglite_require_runtime_ready(out_error))
    {
        pglite_end_operation();
        return PGLITE_ERROR;
    }

	if (!pglite_conn_is_active(conn))
	{
		pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
		pglite_set_error(out_error, "connection handle is not active");
		pglite_end_operation();
		return PGLITE_ERROR;
	}

	if (pglite_sql_starts_with_copy(sql))
	{
		pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
		pglite_set_error(out_error,
						 "COPY is not supported in pglite native host ABI yet");
		pglite_end_operation();
		return PGLITE_ERROR;
	}

    pglite_state state = pglite_proto_run_exec(conn, sql, callback,
                                               user_data, out_error);
    pglite_end_operation();
    return state;
}

typedef struct PgliteMultiBuilder
{
    pglite_result_internal **items;
    size_t count;
    size_t capacity;
    pglite_result_internal *current;
} PgliteMultiBuilder;

static pglite_result_internal *
pglite_multi_new_result(PgliteMultiBuilder *b)
{
    MemoryContext ctx = AllocSetContextCreate(pglite_api_context(),
                                              "pglite_result",
                                              ALLOCSET_DEFAULT_SIZES);
    pglite_result_internal *result = (pglite_result_internal *)
        MemoryContextAllocZero(ctx, sizeof(pglite_result_internal));

    result->ctx = ctx;

    if (b->count == b->capacity)
    {
        size_t new_cap = b->capacity == 0 ? 4 : b->capacity * 2;
        pglite_result_internal **items = (pglite_result_internal **)
            realloc(b->items, new_cap * sizeof(*items));

        if (items == NULL)
        {
            MemoryContextDelete(ctx);
            return NULL;
        }
        b->items = items;
        b->capacity = new_cap;
    }

    b->items[b->count++] = result;
    b->current = result;
    return result;
}

static int
pglite_multi_columns_cb(void *arg, int32_t column_count,
                        const char *const *names, const uint32_t *oids)
{
    PgliteMultiBuilder *b = (PgliteMultiBuilder *) arg;
    pglite_result_internal *result = pglite_multi_new_result(b);
    MemoryContext old;

    if (result == NULL)
        return 1;

    old = MemoryContextSwitchTo(result->ctx);
    result->column_count = column_count;
    if (column_count > 0)
    {
        result->columns = (PgliteResultField *)
            palloc0(sizeof(PgliteResultField) * column_count);
        for (int32_t i = 0; i < column_count; i++)
        {
            result->columns[i].name = pstrdup(names && names[i] ? names[i] : "");
            result->columns[i].type_oid = oids ? oids[i] : 0;
            result->columns[i].format_code = 0;
        }
    }
    MemoryContextSwitchTo(old);
    return 0;
}

static int
pglite_multi_row_cb(void *arg, int32_t column_count,
                    const char *const *names, const uint32_t *oids,
                    const char *const *values, const int32_t *lengths,
                    const int16_t *formats)
{
    PgliteMultiBuilder *b = (PgliteMultiBuilder *) arg;
    pglite_result_internal *result = b->current;
    MemoryContext old;
    int64_t base;

    (void) names;
    (void) oids;

    if (result == NULL)
    {
        result = pglite_multi_new_result(b);
        if (result == NULL)
            return 1;
    }

    old = MemoryContextSwitchTo(result->ctx);
    if (!pglite_result_ensure_capacity(result, result->row_count + 1))
    {
        MemoryContextSwitchTo(old);
        return 1;
    }

    base = result->row_count * result->column_count;
    for (int32_t i = 0; i < result->column_count; i++)
    {
        int64_t idx = base + i;

        if (i >= column_count || values[i] == NULL || lengths[i] < 0)
        {
            result->values[idx] = NULL;
            result->lengths[idx] = 0;
            result->is_null[idx] = true;
            continue;
        }

        char *copy = (char *) palloc((size_t) lengths[i] + 1);
        memcpy(copy, values[i], (size_t) lengths[i]);
        copy[lengths[i]] = '\0';
        result->values[idx] = copy;
        result->lengths[idx] = lengths[i];
        result->is_null[idx] = false;
        if (result->columns != NULL && formats != NULL)
            result->columns[i].format_code = formats[i];
    }
    result->row_count++;
    MemoryContextSwitchTo(old);
    return 0;
}

static int
pglite_multi_command_cb(void *arg, const char *command_tag)
{
    PgliteMultiBuilder *b = (PgliteMultiBuilder *) arg;
    pglite_result_internal *result = b->current;
    MemoryContext old;

    /*
     * A command-only statement creates a fresh result; a SELECT result is the
     * current one (created by RowDescription) and receives its tag here.
     */
    if (result == NULL || result->command_tag != NULL)
    {
        result = pglite_multi_new_result(b);
        if (result == NULL)
            return 1;
    }

    old = MemoryContextSwitchTo(result->ctx);
    result->command_tag = pstrdup(command_tag ? command_tag : "");
    MemoryContextSwitchTo(old);
    return 0;
}

PGLITE_API pglite_state
pglite_query_all(pglite_connection conn, const char *sql,
                 pglite_result **out_results, size_t *out_count,
                 char **out_error)
{
    PgliteMultiBuilder b = {0};
    char *proto_error = NULL;

    if (out_error)
        *out_error = NULL;
    if (out_results)
        *out_results = NULL;
    if (out_count)
        *out_count = 0;
    if (!conn || !sql || !out_results || !out_count)
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        return PGLITE_ERROR;
    }

    if (!pglite_begin_operation(out_error))
        return PGLITE_ERROR;
    if (!pglite_require_runtime_ready(out_error) ||
        !pglite_conn_is_active(conn))
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        pglite_set_error(out_error, "connection handle is not active");
        pglite_end_operation();
        return PGLITE_ERROR;
    }

    if (pglite_sql_starts_with_copy(sql))
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        pglite_set_error(out_error,
                         "COPY is not supported in pglite_query_all; "
                         "use pglite_copy_out/in");
        pglite_end_operation();
        return PGLITE_ERROR;
    }

    pglite_runtime_state = PGLITE_RUNTIME_EXECUTING;
    int rc = pglite_protocol_query_ex2(conn->proto, sql,
                                       pglite_multi_columns_cb, &b,
                                       pglite_multi_row_cb, &b,
                                       pglite_multi_command_cb, &b,
                                       &proto_error);
    pglite_runtime_state = PGLITE_RUNTIME_READY;

    if (rc != 0)
    {
        if (out_error)
            *out_error = MemoryContextStrdup(pglite_api_context(),
                                             proto_error ? proto_error
                                                         : "pglite error");
        pglite_protocol_free_error(proto_error);
        for (size_t i = 0; i < b.count; i++)
            pglite_destroy_result(&b.items[i]);
        free(b.items);
        pglite_set_result_class(PGLITE_RESULT_OPERATION_ERROR);
        pglite_end_operation();
        return PGLITE_ERROR;
    }

    *out_results = (pglite_result *) b.items;
    *out_count = b.count;
    pglite_notify_drain(conn);
    pglite_set_result_class(PGLITE_RESULT_SUCCESS);
    pglite_end_operation();
    return PGLITE_SUCCESS;
}

PGLITE_API void
pglite_free_results(pglite_result *results, size_t count)
{
    if (results == NULL)
        return;
    for (size_t i = 0; i < count; i++)
        pglite_destroy_result(&results[i]);
    free(results);
}

typedef struct PgliteBatchCtx
{
    pglite_exec_callback callback;
    void *user_data;
    int64_t rows;
} PgliteBatchCtx;

static int
pglite_batch_row_cb(void *arg, int32_t column_count,
                    const char *const *names, const uint32_t *oids,
                    const char *const *values, const int32_t *lengths,
                    const int16_t *formats)
{
    PgliteBatchCtx *ctx = (PgliteBatchCtx *) arg;

    (void) oids;
    (void) lengths;
    (void) formats;

    ctx->rows++;
    if (ctx->callback == NULL)
        return 0;
    return ctx->callback(ctx->user_data, column_count, values, names) != 0
        ? 1 : 0;
}

static pglite_state
pglite_batch_command(pglite_connection conn, const char *sql,
                     const char *const *params, size_t param_count,
                     char **out_error)
{
    if (param_count > 0)
        return pglite_proto_run_params(conn, sql, params, param_count,
                                       NULL, out_error);
    return pglite_proto_run_query(conn, sql, NULL, out_error);
}

PGLITE_API pglite_state
pglite_query_batch(pglite_connection conn, const char *sql,
                   const char *const *params, size_t param_count,
                   int32_t batch_size, pglite_exec_callback callback,
                   void *user_data, size_t *out_batches, char **out_error)
{
    static uint32 batch_counter = 0;
    char cursor[64];
    char *declare_sql = NULL;
    char *fetch_sql = NULL;
    char *close_sql = NULL;
    PgliteBatchCtx ctx = { .callback = callback, .user_data = user_data };
    size_t batches = 0;
    pglite_state state = PGLITE_ERROR;

    if (out_error)
        *out_error = NULL;
    if (out_batches)
        *out_batches = 0;
    if (!conn || !sql || batch_size <= 0)
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        pglite_set_error(out_error, "invalid pglite_query_batch arguments");
        return PGLITE_ERROR;
    }

    if (!pglite_begin_operation(out_error))
        return PGLITE_ERROR;
    if (!pglite_require_runtime_ready(out_error) ||
        !pglite_conn_is_active(conn))
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        pglite_set_error(out_error, "connection handle is not active");
        pglite_end_operation();
        return PGLITE_ERROR;
    }

    if (pglite_sql_starts_with_copy(sql))
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        pglite_set_error(out_error,
                         "COPY is not supported in pglite_query_batch");
        pglite_end_operation();
        return PGLITE_ERROR;
    }

    snprintf(cursor, sizeof(cursor), "pglite_batch_%u", ++batch_counter);

    {
        MemoryContext old = MemoryContextSwitchTo(pglite_api_context());
        StringInfoData buf;

        initStringInfo(&buf);
        appendStringInfo(&buf, "DECLARE %s NO SCROLL CURSOR FOR %s",
                         quote_identifier(cursor), sql);
        declare_sql = buf.data;

        initStringInfo(&buf);
        appendStringInfo(&buf, "FETCH FORWARD %d FROM %s",
                         batch_size, quote_identifier(cursor));
        fetch_sql = buf.data;

        initStringInfo(&buf);
        appendStringInfo(&buf, "CLOSE %s", quote_identifier(cursor));
        close_sql = buf.data;
        MemoryContextSwitchTo(old);
    }

    if (pglite_proto_run_query(conn, "BEGIN;", NULL, out_error) !=
        PGLITE_SUCCESS)
        goto done;

    if (pglite_batch_command(conn, declare_sql, params, param_count,
                             out_error) != PGLITE_SUCCESS)
    {
        (void) pglite_proto_run_query(conn, "ROLLBACK;", NULL, NULL);
        goto done;
    }

    for (;;)
    {
        char *proto_error = NULL;

        ctx.rows = 0;
        pglite_runtime_state = PGLITE_RUNTIME_EXECUTING;
        int rc = pglite_protocol_query_ex(conn->proto, fetch_sql,
                                          NULL, NULL,
                                          pglite_batch_row_cb, &ctx,
                                          &proto_error);
        pglite_runtime_state = PGLITE_RUNTIME_READY;

        if (rc != 0)
        {
            if (out_error)
                *out_error = MemoryContextStrdup(pglite_api_context(),
                                                 proto_error ? proto_error
                                                             : "pglite_query_batch callback aborted");
            pglite_protocol_free_error(proto_error);
            (void) pglite_proto_run_query(conn, "ROLLBACK;", NULL, NULL);
            goto done;
        }

        batches++;
        if (ctx.rows < (int64_t) batch_size)
            break;
    }

    if (pglite_batch_command(conn, close_sql, NULL, 0, out_error) !=
        PGLITE_SUCCESS ||
        pglite_proto_run_query(conn, "COMMIT;", NULL, out_error) !=
        PGLITE_SUCCESS)
    {
        (void) pglite_proto_run_query(conn, "ROLLBACK;", NULL, NULL);
        goto done;
    }

    if (out_batches)
        *out_batches = batches;
    pglite_set_result_class(PGLITE_RESULT_SUCCESS);
    state = PGLITE_SUCCESS;

done:
    if (declare_sql)
        pfree(declare_sql);
    if (fetch_sql)
        pfree(fetch_sql);
    if (close_sql)
        pfree(close_sql);
    pglite_end_operation();
    return state;
}

typedef struct PgliteCopyOutShim
{
    pglite_copy_out_callback callback;
    void *user_data;
} PgliteCopyOutShim;

static int
pglite_copy_out_shim(void *arg, const char *data, int32_t len)
{
    PgliteCopyOutShim *shim = (PgliteCopyOutShim *) arg;

    if (shim->callback == NULL)
        return 0;
    return shim->callback(shim->user_data, data, (size_t) len);
}

typedef struct PgliteCopyInShim
{
    pglite_copy_in_source source;
    void *user_data;
} PgliteCopyInShim;

static int
pglite_copy_in_shim(void *arg, const char **data, int32_t *len)
{
    PgliteCopyInShim *shim = (PgliteCopyInShim *) arg;
    size_t      size = 0;
    int         rc;

    rc = shim->source(shim->user_data, data, &size);
    *len = (int32_t) size;
    return rc;
}

PGLITE_API pglite_state
pglite_copy_out(pglite_connection conn, const char *sql,
                pglite_copy_out_callback callback, void *user_data,
                char **out_error)
{
    PgliteCopyOutShim shim = { .callback = callback, .user_data = user_data };
    char *proto_error = NULL;

    if (!conn || !sql)
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        return PGLITE_ERROR;
    }
    if (out_error)
        *out_error = NULL;

    if (!pglite_begin_operation(out_error))
        return PGLITE_ERROR;
    if (!pglite_require_runtime_ready(out_error) ||
        !pglite_conn_is_active(conn))
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        pglite_set_error(out_error, "connection handle is not active");
        pglite_end_operation();
        return PGLITE_ERROR;
    }

    if (!pglite_sql_starts_with_copy(sql) ||
        !pglite_sql_copy_stream_only(sql, true))
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        pglite_set_error(out_error,
                         "pglite_copy_out requires COPY ... TO STDOUT; "
                         "server-side files and PROGRAM are not allowed");
        pglite_end_operation();
        return PGLITE_ERROR;
    }

    pglite_runtime_state = PGLITE_RUNTIME_EXECUTING;
    int rc = pglite_protocol_copy_out(conn->proto, sql,
                                      pglite_copy_out_shim, &shim,
                                      &proto_error);
    pglite_runtime_state = PGLITE_RUNTIME_READY;

    if (rc != 0)
    {
        if (out_error)
            *out_error = MemoryContextStrdup(pglite_api_context(),
                                             proto_error ? proto_error
                                                         : "COPY OUT failed");
        pglite_protocol_free_error(proto_error);
        pglite_set_result_class(PGLITE_RESULT_OPERATION_ERROR);
        pglite_end_operation();
        return PGLITE_ERROR;
    }

    pglite_set_result_class(PGLITE_RESULT_SUCCESS);
    pglite_end_operation();
    return PGLITE_SUCCESS;
}

PGLITE_API pglite_state
pglite_copy_in(pglite_connection conn, const char *sql,
               pglite_copy_in_source source, void *user_data,
               char **out_error)
{
    PgliteCopyInShim shim = { .source = source, .user_data = user_data };
    char *proto_error = NULL;

    if (!conn || !sql || !source)
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        return PGLITE_ERROR;
    }
    if (out_error)
        *out_error = NULL;

    if (!pglite_begin_operation(out_error))
        return PGLITE_ERROR;
    if (!pglite_require_runtime_ready(out_error) ||
        !pglite_conn_is_active(conn))
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        pglite_set_error(out_error, "connection handle is not active");
        pglite_end_operation();
        return PGLITE_ERROR;
    }

    if (!pglite_sql_starts_with_copy(sql) ||
        !pglite_sql_copy_stream_only(sql, false))
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        pglite_set_error(out_error,
                         "pglite_copy_in requires COPY ... FROM STDIN; "
                         "server-side files and PROGRAM are not allowed");
        pglite_end_operation();
        return PGLITE_ERROR;
    }

    pglite_runtime_state = PGLITE_RUNTIME_EXECUTING;
    int rc = pglite_protocol_copy_in(conn->proto, sql,
                                     pglite_copy_in_shim, &shim,
                                     &proto_error);
    pglite_runtime_state = PGLITE_RUNTIME_READY;

    if (rc != 0)
    {
        if (out_error)
            *out_error = MemoryContextStrdup(pglite_api_context(),
                                             proto_error ? proto_error
                                                         : "COPY IN failed");
        pglite_protocol_free_error(proto_error);
        pglite_set_result_class(PGLITE_RESULT_OPERATION_ERROR);
        pglite_end_operation();
        return PGLITE_ERROR;
    }

    pglite_set_result_class(PGLITE_RESULT_SUCCESS);
    pglite_end_operation();
    return PGLITE_SUCCESS;
}

PGLITE_API pglite_state
pglite_prepare(pglite_connection conn, const char *statement_name,
               const char *sql, pglite_statement *out_stmt)
{
    if (!conn || !sql || !out_stmt)
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        return PGLITE_ERROR;
    }

    *out_stmt = NULL;

    if (!pglite_begin_operation(NULL))
        return PGLITE_ERROR;

    if (!pglite_require_runtime_ready(NULL))
    {
        pglite_end_operation();
        return PGLITE_ERROR;
    }

	if (!pglite_conn_is_active(conn))
	{
		pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
		pglite_end_operation();
		return PGLITE_ERROR;
	}

	if (pglite_sql_starts_with_copy(sql))
	{
		pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
		pglite_end_operation();
		return PGLITE_ERROR;
	}

    char generated_name[64];
    const char *effective_name = statement_name;

    if (!effective_name || !*effective_name)
    {
        snprintf(generated_name, sizeof(generated_name),
                 "pglite_stmt_%u", ++pglite_stmt_counter);
        effective_name = generated_name;
    }

    MemoryContext old_ctx = MemoryContextSwitchTo(pglite_api_context());
    StringInfoData buf;
    initStringInfo(&buf);

    appendStringInfo(&buf, "PREPARE %s AS %s",
                     quote_identifier(effective_name),
                     sql);
    MemoryContextSwitchTo(old_ctx);

    pglite_state state = pglite_proto_run_query(conn, buf.data, NULL, NULL);

    pfree(buf.data);

    if (state != PGLITE_SUCCESS)
    {
        pglite_end_operation();
        return state;
    }

    pglite_stmt_internal *stmt = (pglite_stmt_internal *)
        MemoryContextAllocZero(pglite_api_context(), sizeof(pglite_stmt_internal));

    stmt->ctx = pglite_api_context();
    stmt->connection = conn;
    stmt->name = MemoryContextStrdup(stmt->ctx, effective_name);
    stmt->sql = MemoryContextStrdup(stmt->ctx, sql);
    stmt->generation = conn->generation;

    *out_stmt = stmt;
    pglite_set_result_class(PGLITE_RESULT_SUCCESS);
    pglite_end_operation();
    return PGLITE_SUCCESS;
}

PGLITE_API pglite_state
pglite_execute_prepared(pglite_statement handle, const char *const *params,
                        size_t param_count, pglite_result *out_result)
{
    pglite_stmt_internal *stmt;
    pglite_state state;

    if (out_result)
        *out_result = NULL;

    if (!handle)
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        return PGLITE_ERROR;
    }

    if (!pglite_begin_operation(NULL))
        return PGLITE_ERROR;

    if (!pglite_require_runtime_ready(NULL))
    {
        pglite_end_operation();
        return PGLITE_ERROR;
    }

    stmt = (pglite_stmt_internal *) handle;
    if (!stmt->connection ||
        stmt->generation != pglite_runtime_generation ||
        !pglite_conn_is_active(stmt->connection))
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        pglite_end_operation();
        return PGLITE_ERROR;
    }

    state = pglite_proto_run_params(stmt->connection, stmt->sql,
                                    params, param_count,
                                    out_result, NULL);
    pglite_end_operation();
    return state;
}

PGLITE_API void
pglite_statement_close(pglite_statement *stmt_ptr)
{
    if (!stmt_ptr || !*stmt_ptr)
        return;

    if (!pglite_begin_operation(NULL))
        return;

    pglite_stmt_internal *stmt = *stmt_ptr;

    if (pglite_runtime_state == PGLITE_RUNTIME_READY &&
        stmt->generation == pglite_runtime_generation &&
        pglite_conn_is_active(stmt->connection))
    {
        MemoryContext old_ctx = MemoryContextSwitchTo(pglite_api_context());
        StringInfoData buf;
        initStringInfo(&buf);
        appendStringInfo(&buf, "DEALLOCATE %s", quote_identifier(stmt->name));
        MemoryContextSwitchTo(old_ctx);

        pglite_proto_run_query(stmt->connection, buf.data, NULL, NULL);
        pfree(buf.data);
    }

    if (stmt->name)
        pfree(stmt->name);
    if (stmt->sql)
        pfree(stmt->sql);
    pfree(stmt);
    *stmt_ptr = NULL;
    pglite_set_result_class(PGLITE_RESULT_SUCCESS);
    pglite_end_operation();
}

PGLITE_API pglite_state
pglite_notify_listen(pglite_connection conn, const char *channel,
                     pglite_notify_callback callback, void *user_data,
                     char **out_error)
{
    char *sql = NULL;

    if (!conn || !channel || channel[0] == '\0')
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        pglite_set_error(out_error, "invalid notify channel");
        return PGLITE_ERROR;
    }

    {
        MemoryContext old = MemoryContextSwitchTo(pglite_api_context());
        StringInfoData buf;

        initStringInfo(&buf);
        appendStringInfo(&buf, "LISTEN %s", quote_identifier(channel));
        sql = buf.data;
        MemoryContextSwitchTo(old);
    }

    pglite_state state = pglite_proto_run_query(conn, sql, NULL, out_error);

    pfree(sql);
    if (state == PGLITE_SUCCESS)
    {
        conn->notify_callback = callback;
        conn->notify_user_data = user_data;
    }
    return state;
}

PGLITE_API pglite_state
pglite_notify_unlisten(pglite_connection conn, const char *channel,
                       char **out_error)
{
    char *sql = NULL;

    if (!conn || !channel || channel[0] == '\0')
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        pglite_set_error(out_error, "invalid notify channel");
        return PGLITE_ERROR;
    }

    {
        MemoryContext old = MemoryContextSwitchTo(pglite_api_context());
        StringInfoData buf;

        initStringInfo(&buf);
        appendStringInfo(&buf, "UNLISTEN %s", quote_identifier(channel));
        sql = buf.data;
        MemoryContextSwitchTo(old);
    }

    pglite_state state = pglite_proto_run_query(conn, sql, NULL, out_error);

    pfree(sql);
    if (state == PGLITE_SUCCESS)
    {
        conn->notify_callback = NULL;
        conn->notify_user_data = NULL;
    }
    return state;
}

PGLITE_API int
pglite_notify_poll(pglite_connection conn, pglite_notify_callback callback,
                   void *user_data)
{
    int         delivered = 0;
    char       *channel = NULL;
    char       *payload = NULL;

    if (conn == NULL || conn->proto == NULL)
        return 0;

    while (pglite_protocol_notify_poll(conn->proto, &channel, &payload))
    {
        if (callback != NULL)
            callback(user_data, channel, payload);
        delivered++;
        free(channel);
        free(payload);
        channel = NULL;
        payload = NULL;
    }
    return delivered;
}

PGLITE_API pglite_state
pglite_cancel(pglite_connection conn)
{
    /*
     * Deliberately no pglite_begin_operation(): cancel must be callable from
     * another host thread while a query is in flight.
     */
    if (conn == NULL || !pglite_conn_is_active(conn) || conn->proto == NULL)
        return PGLITE_ERROR;

    /*
     * A cancel request only makes sense while a query is in flight.  Without
     * this check an idle cancel would poison the next query.
     */
    if (__atomic_load_n(&pglite_operation_in_flight, __ATOMIC_ACQUIRE) == 0)
        return PGLITE_ERROR;

    __atomic_store_n(&conn->cancel_requested, true, __ATOMIC_RELEASE);

    if (pgl_native_embedded_cancel() != 0)
    {
        __atomic_store_n(&conn->cancel_requested, false, __ATOMIC_RELEASE);
        return PGLITE_ERROR;
    }
    return PGLITE_SUCCESS;
}

PGLITE_API const char *
pglite_engine_name(void)
{
    if (pglite_resident_proto != NULL)
        return "protocol";
    return "single-user";
}

PGLITE_API pglite_state
pglite_query(pglite_connection conn, const char *sql, pglite_result *out_result)
{
    return pglite_query_ex(conn, sql, out_result, NULL);
}

PGLITE_API pglite_state
pglite_query_ex(pglite_connection conn, const char *sql, pglite_result *out_result,
                char **out_error)
{
    pglite_state state;

    if (out_error)
        *out_error = NULL;
    if (out_result)
        *out_result = NULL;

    if (!conn || !sql)
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        return PGLITE_ERROR;
    }

    if (!pglite_begin_operation(out_error))
        return PGLITE_ERROR;

    if (!pglite_require_runtime_ready(out_error))
    {
        pglite_end_operation();
        return PGLITE_ERROR;
    }

    if (!pglite_conn_is_active(conn))
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        pglite_set_error(out_error, "connection handle is not active");
        pglite_end_operation();
        return PGLITE_ERROR;
    }

    state = pglite_run_sql_boundary_owned(conn, sql, out_result, out_error);
    pglite_end_operation();
    return state;
}

PGLITE_API void
pglite_destroy_result(pglite_result *result_ptr)
{
    if (!result_ptr || !*result_ptr)
        return;

    pglite_result_internal *result = *result_ptr;
    MemoryContext ctx = result->ctx;
    MemoryContextDelete(ctx);
    *result_ptr = NULL;
}

PGLITE_API int64_t
pglite_result_row_count(pglite_result handle)
{
    pglite_result_internal *result = (pglite_result_internal *) handle;
    return result ? result->row_count : 0;
}

PGLITE_API int32_t
pglite_result_column_count(pglite_result handle)
{
    pglite_result_internal *result = (pglite_result_internal *) handle;
    return result ? result->column_count : 0;
}

PGLITE_API const char *
pglite_result_column_name(pglite_result handle, int32_t column_index)
{
    pglite_result_internal *result = (pglite_result_internal *) handle;
    if (!result || column_index < 0 || column_index >= result->column_count)
        return NULL;
    return result->columns[column_index].name;
}

PGLITE_API uint32_t
pglite_result_column_type(pglite_result handle, int32_t column_index)
{
    pglite_result_internal *result = (pglite_result_internal *) handle;
    if (!result || column_index < 0 || column_index >= result->column_count)
        return 0;
    return result->columns[column_index].type_oid;
}

PGLITE_API const char *
pglite_result_command_tag(pglite_result handle)
{
    pglite_result_internal *result = (pglite_result_internal *) handle;
    return result ? result->command_tag : NULL;
}

static inline int64_t
pglite_result_cell_offset(const pglite_result_internal *result,
                          int32_t column_index, int64_t row_index)
{
    if (!result || column_index < 0 || column_index >= result->column_count)
        return -1;
    if (row_index < 0 || row_index >= result->row_count)
        return -1;
    return row_index * result->column_count + column_index;
}

PGLITE_API bool
pglite_value_is_null(pglite_result handle, int32_t column_index, int64_t row_index)
{
    pglite_result_internal *result = (pglite_result_internal *) handle;
    int64_t offset = pglite_result_cell_offset(result, column_index, row_index);
    if (!result || offset < 0)
        return true;
    return result->is_null[offset];
}

PGLITE_API const char *
pglite_value_text(pglite_result handle, int32_t column_index, int64_t row_index)
{
    pglite_result_internal *result = (pglite_result_internal *) handle;
    int64_t offset = pglite_result_cell_offset(result, column_index, row_index);
    if (!result || offset < 0 || result->is_null[offset])
        return NULL;
    return result->values[offset];
}

PGLITE_API int32_t
pglite_value_int32(pglite_result handle, int32_t column_index, int64_t row_index)
{
    const char *text = pglite_value_text(handle, column_index, row_index);
    if (!text)
        return 0;
    return (int32) strtol(text, NULL, 10);
}

PGLITE_API int64_t
pglite_value_int64(pglite_result handle, int32_t column_index, int64_t row_index)
{
    const char *text = pglite_value_text(handle, column_index, row_index);
    if (!text)
        return 0;
    return (int64) strtoll(text, NULL, 10);
}

PGLITE_API double
pglite_value_double(pglite_result handle, int32_t column_index, int64_t row_index)
{
    const char *text = pglite_value_text(handle, column_index, row_index);
    if (!text)
        return 0.0;
    return strtod(text, NULL);
}

PGLITE_API const char *
pglite_result_error_message(pglite_result handle)
{
    pglite_result_internal *result = (pglite_result_internal *) handle;
    return result ? result->error_message : NULL;
}

PGLITE_API pglite_state
pglite_shutdown(pglite_database *db_ptr)
{
    if (!pglite_begin_operation(NULL))
        return PGLITE_ERROR;

    if (pglite_runtime_state != PGLITE_RUNTIME_READY &&
        pglite_runtime_state != PGLITE_RUNTIME_BROKEN &&
        pglite_runtime_state != PGLITE_RUNTIME_CLOSED)
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        pglite_end_operation();
        return PGLITE_ERROR;
    }

    pglite_active_conn = NULL;
    pglite_active_db = NULL;

    /* Stop the resident backend: Terminate -> checkpoint -> join thread. */
    if (pglite_resident_proto != NULL)
        (void) pglite_protocol_close(&pglite_resident_proto);

    pglite_root_lock_release();
    pglite_terminal_closed = true;
    pglite_runtime_state = PGLITE_RUNTIME_CLOSED;

    if (db_ptr != NULL && *db_ptr != NULL)
    {
        pglite_db_internal *db = *db_ptr;

        if (db->prefix)
            pfree(db->prefix);
        if (db->pgdata)
            pfree(db->pgdata);
        if (db->default_dbname)
            pfree(db->default_dbname);
        if (db->default_username)
            pfree(db->default_username);
        pfree(db);
        *db_ptr = NULL;
    }

    pglite_set_result_class(PGLITE_RESULT_SUCCESS);
    pglite_end_operation();
    return PGLITE_SUCCESS;
}

PGLITE_API pglite_state
pglite_wire_start(pglite_connection conn, const char *socket_path,
                  char **out_error)
{
    struct sockaddr_un addr;
    int fd;

    if (out_error)
        *out_error = NULL;
    if (!conn || !socket_path || socket_path[0] == '\0' ||
        strlen(socket_path) >= sizeof(addr.sun_path))
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        pglite_set_error(out_error, "invalid wire socket path");
        return PGLITE_ERROR;
    }
    if (!pglite_conn_is_active(conn) || conn->proto == NULL ||
        conn->wire_fd >= 0)
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        pglite_set_error(out_error, "wire mode already active or connection invalid");
        return PGLITE_ERROR;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", socket_path);
    unlink(socket_path);

    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
    {
        pglite_set_error(out_error, "wire socket() failed");
        return PGLITE_ERROR;
    }
    if (bind(fd, (struct sockaddr *) &addr, sizeof(addr)) != 0 ||
        listen(fd, 1) != 0)
    {
        close(fd);
        unlink(socket_path);
        pglite_set_error(out_error, "wire bind/listen failed");
        return PGLITE_ERROR;
    }

    if (pgl_native_wire_start(fd) != 0)
    {
        close(fd);
        unlink(socket_path);
        pglite_set_error(out_error, "wire start failed");
        return PGLITE_ERROR;
    }

    conn->wire_fd = fd;
    snprintf(conn->wire_path, sizeof(conn->wire_path), "%s", socket_path);
    pglite_set_result_class(PGLITE_RESULT_SUCCESS);
    return PGLITE_SUCCESS;
}

PGLITE_API void
pglite_wire_stop(pglite_connection conn)
{
    if (!conn || conn->wire_fd < 0)
        return;
    (void) pgl_native_wire_stop();
    close(conn->wire_fd);
    unlink(conn->wire_path);
    conn->wire_fd = -1;
}

PGLITE_API const char *
pglite_error_sqlstate(pglite_connection conn)
{
    return (conn && conn->err_sqlstate) ? conn->err_sqlstate : NULL;
}

PGLITE_API const char *
pglite_error_message(pglite_connection conn)
{
    return (conn && conn->err_message) ? conn->err_message : NULL;
}

PGLITE_API const char *
pglite_error_detail(pglite_connection conn)
{
    return (conn && conn->err_detail) ? conn->err_detail : NULL;
}

PGLITE_API const char *
pglite_error_hint(pglite_connection conn)
{
    return (conn && conn->err_hint) ? conn->err_hint : NULL;
}

PGLITE_API int32_t
pglite_error_position(pglite_connection conn)
{
    return conn ? conn->err_position : 0;
}

PGLITE_API int32_t
pglite_value_length(pglite_result result, int32_t column_index, int64_t row_index)
{
    pglite_result_internal *r = result;
    int64_t idx;

    if (r == NULL || column_index < 0 || column_index >= r->column_count ||
        row_index < 0 || row_index >= r->row_count)
        return -1;
    idx = row_index * r->column_count + column_index;
    if (r->is_null[idx])
        return -1;
    return (int32_t) r->lengths[idx];
}

PGLITE_API const void *
pglite_value_bytes(pglite_result result, int32_t column_index, int64_t row_index)
{
    pglite_result_internal *r = result;
    int64_t idx;

    if (r == NULL || column_index < 0 || column_index >= r->column_count ||
        row_index < 0 || row_index >= r->row_count)
        return NULL;
    idx = row_index * r->column_count + column_index;
    return r->values[idx];
}

PGLITE_API int16_t
pglite_result_column_format(pglite_result result, int32_t column_index)
{
    pglite_result_internal *r = result;

    if (r == NULL || column_index < 0 || column_index >= r->column_count ||
        r->columns == NULL)
        return 0;
    return r->columns[column_index].format_code;
}

PGLITE_API pglite_state
pglite_query_ex2(pglite_connection conn, const char *sql, int result_format,
                 pglite_result *out_result, char **out_error)
{
    if (result_format == 0)
        return pglite_query_ex(conn, sql, out_result, out_error);

    if (out_result)
        *out_result = NULL;
    if (out_error)
        *out_error = NULL;
    if (!conn || !sql)
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        return PGLITE_ERROR;
    }
    if (!pglite_begin_operation(out_error))
        return PGLITE_ERROR;
    if (!pglite_require_runtime_ready(out_error) ||
        !pglite_conn_is_active(conn))
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        pglite_set_error(out_error, "connection handle is not active");
        pglite_end_operation();
        return PGLITE_ERROR;
    }
    if (pglite_sql_starts_with_copy(sql))
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        pglite_set_error(out_error,
                         "COPY is not supported in the result API; use pglite_copy_out/in");
        pglite_end_operation();
        return PGLITE_ERROR;
    }

    pglite_conn_clear_error_fields(conn);
    __atomic_store_n(&conn->cancel_requested, false, __ATOMIC_RELEASE);

    {
        MemoryContext ctx = AllocSetContextCreate(pglite_api_context(),
                                                  "pglite_result",
                                                  ALLOCSET_DEFAULT_SIZES);
        pglite_result_internal *result = (pglite_result_internal *)
            MemoryContextAllocZero(ctx, sizeof(pglite_result_internal));
        char *proto_error = NULL;

        result->ctx = ctx;
        pglite_runtime_state = PGLITE_RUNTIME_EXECUTING;
        int rc = pglite_protocol_exec_params(conn->proto, sql,
                                             NULL, 0,
                                             (int16_t) (result_format ? 1 : 0),
                                             pglite_proto_columns_cb, result,
                                             pglite_proto_row_cb, result,
                                             &proto_error);
        pglite_runtime_state = PGLITE_RUNTIME_READY;
        if (rc != 0)
        {
            pglite_state fail = pglite_proto_fail(conn, proto_error, out_error,
                                                  "pglite error");

            MemoryContextDelete(ctx);
            if (pglite_runtime_state != PGLITE_RUNTIME_BROKEN)
                pglite_runtime_state = PGLITE_RUNTIME_READY;
            pglite_end_operation();
            return fail;
        }

        const char *tag = pglite_protocol_command_tag(conn->proto);
        if (tag != NULL && tag[0] != '\0')
        {
            MemoryContext old = MemoryContextSwitchTo(ctx);

            result->command_tag = pstrdup(tag);
            MemoryContextSwitchTo(old);
        }
        *out_result = result;
    }

    pglite_notify_drain(conn);
    pglite_set_result_class(PGLITE_RESULT_SUCCESS);
    pglite_end_operation();
    return PGLITE_SUCCESS;
}

PGLITE_API pglite_state
pglite_execute_prepared_params(pglite_statement handle,
                               const pglite_param *params, size_t param_count,
                               int result_format, pglite_result *out_result)
{
    pglite_stmt_internal *stmt;
    pglite_state state;
    pglite_protocol_param *pp = NULL;

    if (out_result)
        *out_result = NULL;
    if (!handle || (param_count > 0 && params == NULL))
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        return PGLITE_ERROR;
    }
    if (!pglite_begin_operation(NULL))
        return PGLITE_ERROR;
    if (!pglite_require_runtime_ready(NULL))
    {
        pglite_end_operation();
        return PGLITE_ERROR;
    }

    stmt = (pglite_stmt_internal *) handle;
    if (!stmt->connection ||
        stmt->generation != pglite_runtime_generation ||
        !pglite_conn_is_active(stmt->connection))
    {
        pglite_set_result_class(PGLITE_RESULT_API_MISUSE);
        pglite_end_operation();
        return PGLITE_ERROR;
    }

    if (param_count > 0)
    {
        MemoryContext old = MemoryContextSwitchTo(pglite_api_context());

        pp = (pglite_protocol_param *)
            palloc0(sizeof(pglite_protocol_param) * param_count);
        for (size_t i = 0; i < param_count; i++)
        {
            pp[i].value = (const char *) params[i].value;
            pp[i].len = (int32_t) params[i].len;
            pp[i].format = params[i].format;
            pp[i].oid = params[i].type_oid;
        }
        MemoryContextSwitchTo(old);
    }

    {
        pglite_connection conn = stmt->connection;
        MemoryContext ctx = AllocSetContextCreate(pglite_api_context(),
                                                  "pglite_result",
                                                  ALLOCSET_DEFAULT_SIZES);
        pglite_result_internal *result = (pglite_result_internal *)
            MemoryContextAllocZero(ctx, sizeof(pglite_result_internal));
        char *proto_error = NULL;

        result->ctx = ctx;
        pglite_conn_clear_error_fields(conn);
        pglite_runtime_state = PGLITE_RUNTIME_EXECUTING;
        int rc = pglite_protocol_exec_params(conn->proto, stmt->sql,
                                             pp, (int32_t) param_count,
                                             (int16_t) (result_format ? 1 : 0),
                                             pglite_proto_columns_cb, result,
                                             pglite_proto_row_cb, result,
                                             &proto_error);
        if (pp)
            pfree(pp);
        pglite_runtime_state = PGLITE_RUNTIME_READY;
        if (rc != 0)
        {
            pglite_state fail = pglite_proto_fail(conn, proto_error, NULL,
                                                  "pglite error");

            MemoryContextDelete(ctx);
            if (pglite_runtime_state != PGLITE_RUNTIME_BROKEN)
                pglite_runtime_state = PGLITE_RUNTIME_READY;
            pglite_end_operation();
            return fail;
        }

        const char *tag = pglite_protocol_command_tag(conn->proto);
        if (tag != NULL && tag[0] != '\0')
        {
            MemoryContext old = MemoryContextSwitchTo(ctx);

            result->command_tag = pstrdup(tag);
            MemoryContextSwitchTo(old);
        }
        *out_result = result;
    }

    pglite_notify_drain(stmt->connection);
    pglite_set_result_class(PGLITE_RESULT_SUCCESS);
    pglite_end_operation();
    return PGLITE_SUCCESS;
}

PGLITE_API void
pglite_free_error(char *error_message)
{
    if (error_message)
        pfree(error_message);
}
