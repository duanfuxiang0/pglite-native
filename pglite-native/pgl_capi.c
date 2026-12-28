/*
 * Host-side C ABI. This is a PostgreSQL protocol client, built separately
 * from the backend. Never touch backend memory contexts, exception stacks
 * or PG globals while the backend thread may be executing a query.
 */
#include "pg_config.h"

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
#include <fcntl.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../pglite/includes/pglite.h"
#include "../pglite/includes/pglite-native.h"
#include "../pglite/includes/pglite-protocol.h"

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#include "frontend.h"

typedef struct pglite_db_internal {
	char *prefix;
	char *default_dbname;
	uint64_t generation;
} pglite_db_internal;

typedef struct PgliteListener
{
	char		channel[64];
	pglite_notify_callback callback;
	void	   *arg;
	struct PgliteListener *next;
} PgliteListener;

typedef struct pglite_conn_internal {
	pglite_database owner;
	uint64_t generation;
	pglite_protocol_conn *proto;
	/*
	 * Set by pglite_cancel() before it raises QueryCancelPending, and
	 * consumed by pglite_proto_run_query()/pglite_proto_run_exec() after the
	 * in-flight query has returned.  This prevents an unconsumed cancel from
	 * poisoning a later query.
	 */
	volatile bool cancel_requested;
	int wire_fd;
	dev_t wire_dev;
	ino_t wire_ino;
	char wire_path[108];
	PgliteListener *listeners;
	char *err_sqlstate;
	char *err_message;
	char *err_detail;
	char *err_hint;
	int32_t err_position;
} pglite_conn_internal;

static bool
pglite_deliver_notify(void *arg, const char *channel, const char *payload)
{
	pglite_connection conn = arg;

	for (PgliteListener *l = conn->listeners; l; l = l->next)
	{
		if (strcmp(channel, l->channel) == 0)
		{
			l->callback(l->arg, channel, payload);
			return true;
		}
	}
	return false;	/* Manual polling owns unhandled notifications. */
}

static void
pglite_notify_drain(pglite_connection conn)
{
	if (conn->listeners)
		pglite_frontend_dispatch(conn->proto, pglite_deliver_notify, conn);
}

static void
pglite_clear_listeners(pglite_connection conn)
{
	while (conn->listeners)
	{
		PgliteListener *next = conn->listeners->next;

		free(conn->listeners);
		conn->listeners = next;
	}
}

typedef struct PgliteResultField
{
	char	   *name;
	uint32_t	type_oid;
	int16_t		format_code;
} PgliteResultField;

typedef struct PgliteCell
{
	char	   *value;
	int32_t		len;
} PgliteCell;

typedef struct pglite_result_internal
{
	int32_t		column_count;
	int64_t		row_count;
	int64_t		row_capacity;
	PgliteResultField *columns;
	PgliteCell *cells;
	char	   *command_tag;
} pglite_result_internal;

typedef struct pglite_stmt_internal {
	pglite_connection connection;
	char *name;
	char *sql;
	uint64_t generation;
} pglite_stmt_internal;

static uint32_t pglite_stmt_counter = 0;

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
static _Thread_local PgliteResultClass pglite_last_result_class = PGLITE_RESULT_SUCCESS;
static volatile uint32_t pglite_operation_in_flight = 0;
static uint64_t pglite_runtime_generation = 0;
static pglite_db_internal *pglite_active_db = NULL;
static pglite_conn_internal *pglite_active_conn = NULL;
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
	fd = open(path, O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600);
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

/* Quote identifiers here, in host-owned storage. Values always use Bind. */
static char *
pglite_identifier_sql(const char *verb, const char *name, const char *suffix)
{
	size_t		len = strlen(verb) + 2 * strlen(name) + strlen(suffix) + 4;
	char	   *sql = malloc(len);
	char	   *out;

	if (!sql)
		return NULL;
	out = sql + sprintf(sql, "%s \"", verb);
	for (const char *c = name; *c; ++c)
	{
		if (*c == '"')
			*out++ = '"';
		*out++ = *c;
	}
	*out++ = '"';
	strcpy(out, suffix);
	return sql;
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

	*out_error = strdup(message);
}

static bool
pglite_begin_operation(char **out_error)
{
	uint32_t expected = 0;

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

	if (pglite_active_conn && pglite_active_conn->wire_fd >= 0)
	{
		pglite_set_error(out_error, "wire mode owns this session");
		return false;
	}
	return true;
}

static bool
pglite_conn_is_active(const pglite_conn_internal *conn)
{
	if (conn == NULL)
		return false;

	return conn == pglite_active_conn && conn->generation == pglite_runtime_generation;
}

/*
 * ---------------------------------------------------------------------------
 * Protocol-engine result builders
 * ---------------------------------------------------------------------------
 */

static void
pglite_proto_atexit(void)
{
	if (pglite_active_conn && pglite_active_conn->wire_fd >= 0)
		pglite_wire_stop(pglite_active_conn);
	if (pglite_resident_proto != NULL)
		(void) pglite_frontend_close(&pglite_resident_proto);
}


static void
pglite_clear_rows(pglite_result result)
{
	for (int32_t i = 0; i < result->column_count; ++i)
		free(result->columns[i].name);
	for (int64_t i = 0; i < result->row_count * result->column_count; ++i)
		free(result->cells[i].value);
	free(result->columns);
	free(result->cells);
	result->columns = NULL;
	result->cells = NULL;
	result->row_count = result->row_capacity = result->column_count = 0;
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

	if (strncasecmp((const char *) p, "copy", 4) != 0)
		return false;

	return p[4] == '\0' || isspace(p[4]) || p[4] == '(';
}

static int
pglite_proto_columns_cb(void *arg, int32_t count, const char *const *names,
						const uint32_t *oids)
{
	pglite_result result = arg;

	/* The single-result API retains the last rowset. Earlier row layouts
	 * must not be reused if the next statement has different columns. */
	pglite_clear_rows(result);
	if (count < 0)
		return -1;
	if (count == 0)
		return 0;
	result->columns = calloc(count, sizeof(*result->columns));
	if (!result->columns)
		return -1;
	result->column_count = count;
	for (int32_t i = 0; i < count; ++i)
	{
		result->columns[i].name = strdup(names && names[i] ? names[i] : "");
		if (!result->columns[i].name)
			return -1;
		result->columns[i].type_oid = oids ? oids[i] : 0;
	}
	return 0;
}

static int
pglite_proto_row_cb(void *arg, int32_t count, const char *const *names,
					const uint32_t *oids, const char *const *values,
					const int32_t *lengths, const int16_t *formats)
{
	pglite_result result = arg;
	int64_t		base;

	(void) names;
	(void) oids;
	if (count != result->column_count)
		return -1;
	if (count > 0 && result->row_count == result->row_capacity)
	{
		size_t		rows = result->row_capacity ? (size_t) result->row_capacity * 2 : 16;
		PgliteCell *cells;

		if (rows > SIZE_MAX / (size_t) count / sizeof(*cells))
			return -1;
		cells = realloc(result->cells, rows * count * sizeof(*cells));
		if (!cells)
			return -1;
		result->cells = cells;
		result->row_capacity = rows;
	}
	base = result->row_count * count;
	if (count > 0)
		memset(&result->cells[base], 0, count * sizeof(*result->cells));
	result->row_count++;
	for (int32_t i = 0; i < count; ++i)
	{
		PgliteCell *cell = &result->cells[base + i];

		if (formats)
			result->columns[i].format_code = formats[i];
		if (!values[i] || lengths[i] < 0)
			continue;
		cell->len = lengths[i];
		cell->value = malloc((size_t) cell->len + 1);
		if (!cell->value)
			return -1;
		memcpy(cell->value, values[i], cell->len);
		cell->value[cell->len] = '\0';
	}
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
	if (conn->err_sqlstate) { free(conn->err_sqlstate); conn->err_sqlstate = NULL; }
	if (conn->err_message) { free(conn->err_message); conn->err_message = NULL; }
	if (conn->err_detail) { free(conn->err_detail); conn->err_detail = NULL; }
	if (conn->err_hint) { free(conn->err_hint); conn->err_hint = NULL; }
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
		conn->err_sqlstate = strdup(v);
	v = pglite_protocol_error_field(conn->proto, 'M');
	if (v != NULL && v[0] != '\0')
		conn->err_message = strdup(v);
	v = pglite_protocol_error_field(conn->proto, 'D');
	if (v != NULL && v[0] != '\0')
		conn->err_detail = strdup(v);
	v = pglite_protocol_error_field(conn->proto, 'H');
	if (v != NULL && v[0] != '\0')
		conn->err_hint = strdup(v);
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
		*out_error = strdup(proto_error ? proto_error : fallback);
	pglite_protocol_free_error(proto_error);
	pglite_set_result_class(PGLITE_RESULT_OPERATION_ERROR);
	return PGLITE_ERROR;
}

/* One response path for simple, parameterized and binary queries. */
static pglite_state
pglite_run_query(pglite_connection conn, const char *sql, const char *name, bool extended,
				 const pglite_protocol_param *params, int32_t count, int format,
				 pglite_result *out_result, char **out_error)
{
	char	   *error = NULL;
	pglite_result result = NULL;
	const char *tag;
	int			rc;

	if (out_error)
		*out_error = NULL;
	if (out_result)
		*out_result = NULL;
	pglite_conn_clear_error_fields(conn);
	if (pglite_sql_starts_with_copy(sql))
	{
		pglite_set_error(out_error, "COPY is not supported by this call. Use pglite_copy_out or pglite_copy_in.");
		return PGLITE_ERROR;
	}
	if (out_result)
	{
		result = calloc(1, sizeof(*result));
		if (!result)
		{
			pglite_set_error(out_error, "out of memory");
			return PGLITE_ERROR;
		}
	}
	__atomic_store_n(&conn->cancel_requested, false, __ATOMIC_RELEASE);
	pglite_runtime_state = PGLITE_RUNTIME_EXECUTING;
	if (extended)
		rc = pglite_frontend_exec(conn->proto, sql, name, params, count, format,
					result ? pglite_proto_columns_cb : NULL, result,
					result ? pglite_proto_row_cb : NULL, result, &error);
	else
		rc = pglite_protocol_query_ex(conn->proto, sql,
					result ? pglite_proto_columns_cb : NULL, result,
					result ? pglite_proto_row_cb : NULL, result, &error);
	pglite_runtime_state = PGLITE_RUNTIME_READY;
	if (rc != 0)
	{
		pglite_destroy_result(&result);
		return pglite_proto_fail(conn, error, out_error, "query failed");
	}
	if (result && format)
		for (int32_t i = 0; i < result->column_count; i++)
			result->columns[i].format_code = format;
	tag = pglite_protocol_command_tag(conn->proto);
	if (result && tag && *tag)
	{
		result->command_tag = strdup(tag);
		if (!result->command_tag)
		{
			pglite_destroy_result(&result);
			pglite_set_error(out_error, "out of memory");
			return PGLITE_ERROR;
		}
	}
	if (out_result)
		*out_result = result;
	pglite_notify_drain(conn);
	if (__atomic_exchange_n(&conn->cancel_requested, false, __ATOMIC_ACQ_REL))
		(void) pglite_protocol_query(conn->proto, "SELECT 1;", NULL, NULL, NULL);
	pglite_set_result_class(PGLITE_RESULT_SUCCESS);
	return PGLITE_SUCCESS;
}

static pglite_state
pglite_proto_run_query(pglite_connection conn, const char *sql,
					   pglite_result *out_result, char **out_error)
{
	return pglite_run_query(conn, sql, NULL, false, NULL, 0, 0, out_result, out_error);
}

static pglite_state
pglite_proto_run_params(pglite_connection conn, const char *sql, const char *name,
						const char *const *params, size_t count,
						pglite_result *out_result, char **out_error)
{
	pglite_protocol_param *pp = NULL;
	pglite_state rc;

	pglite_conn_clear_error_fields(conn);
	if (count > UINT16_MAX || (count && !params))
	{
		pglite_set_error(out_error, "invalid parameter array or count");
		return PGLITE_ERROR;
	}
	if (count)
	{
		pp = calloc(count, sizeof(*pp));
		if (!pp)
		{
			pglite_set_error(out_error, "out of memory");
			return PGLITE_ERROR;
		}
		for (size_t i = 0; i < count; i++)
		{
			if (params[i])
			{
				size_t n = strlen(params[i]);

				if (n > INT32_MAX)
				{
					free(pp);
					pglite_set_error(out_error, "parameter too large");
					return PGLITE_ERROR;
				}
				pp[i].value = params[i];
				pp[i].len = n;
			}
		}
	}
	rc = pglite_run_query(conn, sql, name, true, pp, count, 0, out_result, out_error);
	free(pp);
	return rc;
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
						 "COPY is not supported by this call. Use pglite_copy_out or pglite_copy_in.");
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
 * PROGRAM are refused by these streaming helpers. This is a convenience
 * check, not a parser or a security boundary. Only execute trusted SQL.
 *
 * The scan understands ordinary single-quoted strings. It cannot check
 * arbitrary SQL or replace PostgreSQL's grammar and permission checks.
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
			strncasecmp(p, "program", 7) == 0 &&
			(p == sql || isspace((unsigned char) p[-1])) &&
			(p[7] == '\0' || isspace((unsigned char) p[7])))
			return false;
		if ((p[0] == 'S' || p[0] == 's') &&
			strncasecmp(p, "stdout", 6) == 0 &&
			(p == sql || isspace((unsigned char) p[-1])))
		{
			if (want_out && saw_direction)
				saw_stream = true;
			p += 6;
			continue;
		}
		if ((p[0] == 'S' || p[0] == 's') &&
			strncasecmp(p, "stdin", 5) == 0 &&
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

static const char *
pglite_default_db(void)
{
	const char *db = getenv("PGLITE_DATABASE");

	return db && *db ? db : "postgres";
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
	struct stat file_info;

	if (lstat(path, &file_info) != 0 || !S_ISREG(file_info.st_mode))
		return false;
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
	size_t		written = fwrite(content, 1, (size_t) n, f);

	if (fclose(f) != 0 || written != (size_t) n)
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

	/* We never create this file for resident sessions. A standalone
	 * server or an interrupted initdb may still own this cluster. */
	snprintf(path, sizeof(path), "%s/base/postmaster.pid", prefix);
	if (lstat(path, &st) == 0 || errno != ENOENT)
	{
		fprintf(stderr, "[pglite] open refused: check existing postmaster.pid\n");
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
	if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0)
	{
		fprintf(stderr, "[pglite] open refused: pg_control missing or empty\n");
		return false;
	}

	snprintf(path, sizeof(path), "%s/base/pg_wal", prefix);
	if (lstat(path, &st) != 0 || !S_ISDIR(st.st_mode))
	{
		fprintf(stderr, "[pglite] open refused: pg_wal missing\n");
		return false;
	}

	n = pglite_descriptor_expected(prefix, expected, sizeof(expected));
	if (n < 0)
		return false;

	snprintf(path, sizeof(path), "%s/pglite.json", prefix);
	struct stat file_info;

	if (lstat(path, &file_info) != 0 || !S_ISREG(file_info.st_mode))
		return false;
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

/*
 * Initialize in a private sibling of base/. A failed helper must never
 * cause recursive cleanup of a caller's existing data directory.
 */
static bool
pglite_bootstrap_engine(const char *root)
{
	char		stage[PATH_MAX];
	char		from[PATH_MAX];
	char		base[PATH_MAX];
	char		descriptor[PATH_MAX];
	struct stat st;
	bool		ok = false;

	snprintf(base, sizeof(base), "%s/base", root);
	snprintf(descriptor, sizeof(descriptor), "%s/pglite.json", root);
	if (lstat(base, &st) == 0)
		return pglite_validate_root(root);
	if (errno != ENOENT || lstat(descriptor, &st) == 0 || errno != ENOENT)
		return false;
	snprintf(stage, sizeof(stage), "%s/.pglite-init-XXXXXX", root);
	if (!mkdtemp(stage))
		return false;

	pglite_runtime_state = PGLITE_RUNTIME_BOOTSTRAPPING;
	if (pgl_native_run_initdb_helper(stage, "template1") != 0 ||
		pglite_write_descriptor(stage) != 0 || !pglite_validate_root(stage))
		goto done;

	/* Publish only a complete cluster. link() refuses existing descriptors. */
	snprintf(from, sizeof(from), "%s/pglite.json", stage);
	if (link(from, descriptor) != 0)
		goto done;
	snprintf(from, sizeof(from), "%s/base", stage);
	if (rename(from, base) != 0)
	{
		(void) unlink(descriptor);
		goto done;
	}
	ok = true;
done:
	pglite_remove_tree(stage);
	return ok;
}

static void
pglite_stop_wire(pglite_connection conn)
{
	struct stat st;

	if (conn->wire_fd < 0)
		return;
	/* The bridge owns the listen descriptor after a successful start. */
	(void) pgl_native_wire_stop();
	if (lstat(conn->wire_path, &st) == 0 && S_ISSOCK(st.st_mode) &&
		st.st_dev == conn->wire_dev && st.st_ino == conn->wire_ino)
		unlink(conn->wire_path);
	conn->wire_fd = -1;
}

static void
pglite_reset_session(pglite_connection conn)
{
	pglite_stop_wire(conn);
	if (pglite_runtime_state == PGLITE_RUNTIME_READY && conn->proto)
	{
		/* DISCARD ALL cannot run in a transaction block. */
		if (pglite_frontend_transaction_status(conn->proto) != 'I')
			(void) pglite_protocol_query(conn->proto, "ROLLBACK", NULL, NULL, NULL);
		(void) pglite_protocol_query(conn->proto, "DISCARD ALL", NULL, NULL, NULL);
		/* Do not deliver pending notifications to the next session. */
		while (pglite_protocol_notify_poll(conn->proto, NULL, NULL))
			;
	}
	pglite_clear_listeners(conn);
}

static void
pglite_free_db(pglite_database db)
{
	if (db)
	{
		free(db->prefix);
		free(db->default_dbname);
		free(db);
	}
}

static pglite_state
pglite_open_internal(const char *path, const char *database, pglite_database *out_db)
{
	static char resident_root[PATH_MAX];
	static char resident_db[64];
	char	   *root = NULL;
	char	   *error = NULL;
	pglite_database db = NULL;
	pglite_state rc = PGLITE_ERROR;
	struct stat st;

	if (!out_db)
		return PGLITE_ERROR;
	*out_db = NULL;
	if (!path || !*path || strlen(path) >= PATH_MAX || !pglite_begin_operation(NULL))
		return PGLITE_ERROR;
	if (pglite_terminal_closed || pglite_runtime_state != PGLITE_RUNTIME_CLOSED)
		goto done;
	if (!database || !*database || strlen(database) >= sizeof(resident_db))
		goto done;
	if (lstat(path, &st) != 0)
	{
		if (errno != ENOENT || resident_root[0] || mkdir(path, 0700) != 0)
			goto done;
	}
	else if (!S_ISDIR(st.st_mode))
		goto done;
	root = realpath(path, NULL);
	/* Leave room for PostgreSQL's MAXPGPATH (1024) and generated names. */
	if (!root || strlen(root) > 900)
		goto done;
	if (resident_root[0] && (strcmp(root, resident_root) ||
							 strcmp(database, resident_db)))
		goto done;

	db = calloc(1, sizeof(*db));
	if (!db)
		goto done;
	db->prefix = root;
	root = NULL;
	db->default_dbname = strdup(database);
	if (!db->default_dbname)
		goto done;
	if (!resident_root[0])
	{
		if (pglite_root_lock_acquire(db->prefix, &error) != 0)
			goto done;
		pglite_runtime_state = PGLITE_RUNTIME_OPENING;
		if (!pglite_bootstrap_engine(db->prefix))
		{
			pglite_root_lock_release();
			pglite_runtime_state = PGLITE_RUNTIME_CLOSED;
			goto done;
		}
		strcpy(resident_root, db->prefix);
		strcpy(resident_db, database);
	}
	db->generation = ++pglite_runtime_generation;
	pglite_active_db = *out_db = db;
	pglite_runtime_state = PGLITE_RUNTIME_READY;
	db = NULL;
	rc = PGLITE_SUCCESS;
done:
	free(root);
	pglite_free_db(db);
	if (error)
	{
		fprintf(stderr, "[pglite] open refused: %s\n", error);
		free(error);
	}
	pglite_end_operation();
	return rc;
}

PGLITE_API pglite_state
pglite_open(const char *path, pglite_database *out_db)
{
	return pglite_open_internal(path, pglite_default_db(), out_db);
}

/*
 * Both public entry points must acquire the same lock, initialize in a
 * private staging directory, and respect terminal shutdown. Only a
 * protocol connection attached to an external fd skips this lifecycle.
 */
PGLITE_API int
pglite_protocol_open(const char *path, const char *dbname,
					 pglite_protocol_conn **out_conn)
{
	pglite_database db = NULL;
	pglite_connection conn = NULL;

	if (!out_conn)
		return -1;
	*out_conn = NULL;
	if (pglite_open_internal(path, dbname, &db) != PGLITE_SUCCESS)
		return -1;
	if (pglite_connect(db, &conn) != PGLITE_SUCCESS)
	{
		(void) pglite_shutdown(&db);
		return -1;
	}
	*out_conn = conn->proto;
	return 0;
}

PGLITE_API int
pglite_protocol_close(pglite_protocol_conn **conn_ptr)
{
	pglite_database db = pglite_active_db;
	pglite_connection conn = pglite_active_conn;

	if (!conn_ptr || !*conn_ptr)
		return 0;
	if (*conn_ptr != pglite_resident_proto)
		return pglite_frontend_close(conn_ptr);
	pglite_disconnect(&conn);
	if (conn || pglite_shutdown(&db) != PGLITE_SUCCESS)
		return -1;
	*conn_ptr = NULL;
	return 0;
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

	if (*db_ptr != pglite_active_db)
	{
		pglite_end_operation();
		return;
	}
	if (pglite_active_conn)
		pglite_reset_session(pglite_active_conn);
	pglite_runtime_state = PGLITE_RUNTIME_CLOSING;
	pglite_active_conn = NULL;
	pglite_free_db(*db_ptr);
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
		if (pglite_frontend_open(db->prefix, db->default_dbname,
								 &pglite_resident_proto) != 0)
		{
			pglite_set_result_class(PGLITE_RESULT_OPERATION_ERROR);
			pglite_end_operation();
			return PGLITE_ERROR;
		}
		atexit(pglite_proto_atexit);
	}

	pglite_conn_internal *conn = calloc(1, sizeof(*conn));

	if (!conn)
	{
		pglite_end_operation();
		return PGLITE_ERROR;
	}
	conn->owner = db;
	/* A new connection can reuse an allocator address. Do not let an
	 * old statement become valid again when that happens. */
	conn->generation = db->generation = ++pglite_runtime_generation;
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

	if (pglite_conn_is_active(conn))
	{
		pglite_reset_session(conn);
		pglite_active_conn = NULL;
	}
	pglite_clear_listeners(conn);
	pglite_conn_clear_error_fields(conn);
	free(conn);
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
						 "COPY is not supported by this call. Use pglite_copy_out or pglite_copy_in.");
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
	pglite_result result = calloc(1, sizeof(*result));

	if (!result)
		return NULL;

	if (b->count == b->capacity)
	{
		size_t new_cap = b->capacity == 0 ? 4 : b->capacity * 2;
		pglite_result_internal **items = (pglite_result_internal **)
			realloc(b->items, new_cap * sizeof(*items));

		if (items == NULL)
		{
			pglite_destroy_result(&result);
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
pglite_multi_columns_cb(void *arg, int32_t count, const char *const *names,
						const uint32_t *oids)
{
	pglite_result result = pglite_multi_new_result(arg);

	return result ? pglite_proto_columns_cb(result, count, names, oids) : -1;
}

static int
pglite_multi_row_cb(void *arg, int32_t count, const char *const *names,
					const uint32_t *oids, const char *const *values,
					const int32_t *lengths, const int16_t *formats)
{
	PgliteMultiBuilder *b = arg;

	if (!b->current)
		return -1;
	return pglite_proto_row_cb(b->current, count, names, oids, values, lengths, formats);
}

static int
pglite_multi_command_cb(void *arg, const char *tag)
{
	PgliteMultiBuilder *b = arg;
	pglite_result result = b->current ? b->current : pglite_multi_new_result(b);

	if (!result)
		return -1;
	b->current = NULL;
	result->command_tag = strdup(tag ? tag : "");
	return result->command_tag ? 0 : -1;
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
			*out_error = strdup(proto_error ? proto_error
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
	return pglite_proto_run_params(conn, sql, NULL, params, param_count, NULL, out_error);
}

PGLITE_API pglite_state
pglite_query_batch(pglite_connection conn, const char *sql,
				   const char *const *params, size_t param_count,
				   int32_t batch_size, pglite_exec_callback callback,
				   void *user_data, size_t *out_batches, char **out_error)
{
	static uint32_t batch_counter = 0;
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

	if (pglite_frontend_transaction_status(conn->proto) != 'I')
	{
		pglite_set_error(out_error, "batch queries require an idle session");
		goto done;
	}
	if (asprintf(&declare_sql, "DECLARE %s NO SCROLL CURSOR FOR %s", cursor, sql) < 0)
	{
		declare_sql = NULL;
		goto done;
	}
	if (asprintf(&fetch_sql, "FETCH FORWARD %d FROM %s", batch_size, cursor) < 0)
	{
		fetch_sql = NULL;
		goto done;
	}
	if (asprintf(&close_sql, "CLOSE %s", cursor) < 0)
	{
		close_sql = NULL;
		goto done;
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
				*out_error = strdup(proto_error ? proto_error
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
		free(declare_sql);
	if (fetch_sql)
		free(fetch_sql);
	if (close_sql)
		free(close_sql);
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
			*out_error = strdup(proto_error ? proto_error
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
			*out_error = strdup(proto_error ? proto_error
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

	/* Server-side identifiers longer than NAMEDATALEN-1 are truncated. */
	if (strlen(effective_name) >= 64)
	{
		pglite_end_operation();
		return PGLITE_ERROR;
	}
	pglite_stmt_internal *stmt = calloc(1, sizeof(*stmt));
	char	   *suffix;
	char	   *prepare = NULL;

	if (stmt)
	{
		stmt->connection = conn;
		stmt->generation = conn->generation;
		stmt->name = strdup(effective_name);
		stmt->sql = strdup(sql);
		if (stmt->name && stmt->sql && asprintf(&suffix, " AS %s", sql) >= 0)
		{
			prepare = pglite_identifier_sql("PREPARE", effective_name, suffix);
			free(suffix);
		}
	}
	/* Extended Parse enforces exactly one statement. */
	if (!prepare || pglite_proto_run_params(conn, prepare, NULL, NULL, 0, NULL, NULL) != PGLITE_SUCCESS)
	{
		free(prepare);
		if (stmt)
		{
			free(stmt->name);
			free(stmt->sql);
			free(stmt);
		}
		pglite_end_operation();
		return PGLITE_ERROR;
	}
	free(prepare);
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

	state = pglite_proto_run_params(stmt->connection, NULL, stmt->name,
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

	if (pglite_require_runtime_ready(NULL) &&
		stmt->generation == pglite_runtime_generation &&
		pglite_conn_is_active(stmt->connection))
	{
		char *sql = pglite_identifier_sql("DEALLOCATE", stmt->name, "");

		if (sql)
		{
			(void) pglite_proto_run_query(stmt->connection, sql, NULL, NULL);
			free(sql);
		}
	}

	if (stmt->name)
		free(stmt->name);
	if (stmt->sql)
		free(stmt->sql);
	free(stmt);
	*stmt_ptr = NULL;
	pglite_set_result_class(PGLITE_RESULT_SUCCESS);
	pglite_end_operation();
}

static pglite_state
pglite_change_listener(pglite_connection conn, const char *channel, bool listen,
					   pglite_notify_callback callback, void *arg, char **out_error)
{
	PgliteListener *entry = NULL;
	PgliteListener **slot;
	pglite_state state = PGLITE_ERROR;
	char	   *sql = NULL;

	if (out_error)
		*out_error = NULL;
	if (!pglite_begin_operation(out_error))
		return PGLITE_ERROR;
	if (!pglite_require_runtime_ready(out_error) || !pglite_conn_is_active(conn) ||
		!channel || !*channel || strlen(channel) >= sizeof(entry->channel))
	{
		pglite_set_error(out_error, "invalid connection or notify channel");
		goto done;
	}
	if (callback)
	{
		entry = calloc(1, sizeof(*entry));
		if (!entry)
			goto done;
		strcpy(entry->channel, channel);
		entry->callback = callback;
		entry->arg = arg;
	}
	sql = pglite_identifier_sql(listen ? "LISTEN" : "UNLISTEN", channel, "");
	if (!sql || pglite_proto_run_query(conn, sql, NULL, out_error) != PGLITE_SUCCESS)
		goto done;

	slot = &conn->listeners;
	while (*slot && strcmp((*slot)->channel, channel) != 0)
		slot = &(*slot)->next;
	if (*slot)
	{
		PgliteListener *old = *slot;

		*slot = old->next;
		free(old);
	}
	if (entry)
	{
		entry->next = conn->listeners;
		conn->listeners = entry;
		entry = NULL;
	}
	state = PGLITE_SUCCESS;
done:
	free(sql);
	free(entry);
	pglite_end_operation();
	return state;
}

PGLITE_API pglite_state
pglite_notify_listen(pglite_connection conn, const char *channel,
					 pglite_notify_callback callback, void *user_data,
					 char **out_error)
{
	return pglite_change_listener(conn, channel, true, callback, user_data, out_error);
}

PGLITE_API pglite_state
pglite_notify_unlisten(pglite_connection conn, const char *channel, char **out_error)
{
	return pglite_change_listener(conn, channel, false, NULL, NULL, out_error);
}

PGLITE_API int
pglite_notify_poll(pglite_connection conn, pglite_notify_callback callback,
				   void *user_data)
{
	int			delivered = 0;
	char	   *channel;
	char	   *payload;

	if (!pglite_begin_operation(NULL))
		return 0;
	if (pglite_conn_is_active(conn) && pglite_require_runtime_ready(NULL))
	{
		while (pglite_protocol_notify_poll(conn->proto, &channel, &payload))
		{
			if (callback)
				callback(user_data, channel, payload);
			delivered++;
			free(channel);
			free(payload);
		}
	}
	pglite_end_operation();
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

	state = pglite_proto_run_query(conn, sql, out_result, out_error);
	pglite_end_operation();
	return state;
}

PGLITE_API void
pglite_destroy_result(pglite_result *result_ptr)
{
	if (!result_ptr || !*result_ptr)
		return;

	pglite_result_internal *result = *result_ptr;
	pglite_clear_rows(result);
	free(result->command_tag);
	free(result);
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
	return result->cells[offset].value == NULL;
}

PGLITE_API const char *
pglite_value_text(pglite_result handle, int32_t column_index, int64_t row_index)
{
	pglite_result_internal *result = (pglite_result_internal *) handle;
	int64_t offset = pglite_result_cell_offset(result, column_index, row_index);
	if (!result || offset < 0 || result->cells[offset].value == NULL)
		return NULL;
	return result->cells[offset].value;
}

PGLITE_API int32_t
pglite_value_int32(pglite_result handle, int32_t column_index, int64_t row_index)
{
	const char *text = pglite_value_text(handle, column_index, row_index);
	if (!text)
		return 0;
	return (int32_t) strtol(text, NULL, 10);
}

PGLITE_API int64_t
pglite_value_int64(pglite_result handle, int32_t column_index, int64_t row_index)
{
	const char *text = pglite_value_text(handle, column_index, row_index);
	if (!text)
		return 0;
	return (int64_t) strtoll(text, NULL, 10);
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
	/* Failed operations return no result. Read pglite_error_message(conn). */
	(void) handle;
	return NULL;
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

	if (db_ptr && *db_ptr && *db_ptr != pglite_active_db)
	{
		pglite_end_operation();
		return PGLITE_ERROR;
	}
	if (pglite_active_conn)
	{
		pglite_stop_wire(pglite_active_conn);
		pglite_clear_listeners(pglite_active_conn);
	}
	pglite_active_conn = NULL;
	pglite_active_db = NULL;

	/* Stop the resident backend: Terminate -> checkpoint -> join thread. */
	if (pglite_resident_proto != NULL)
		(void) pglite_frontend_close(&pglite_resident_proto);

	pglite_root_lock_release();
	pglite_terminal_closed = true;
	pglite_runtime_state = PGLITE_RUNTIME_CLOSED;

	if (db_ptr != NULL && *db_ptr != NULL)
	{
		pglite_free_db(*db_ptr);
		*db_ptr = NULL;
	}

	pglite_set_result_class(PGLITE_RESULT_SUCCESS);
	pglite_end_operation();
	return PGLITE_SUCCESS;
}

PGLITE_API pglite_state
pglite_wire_start(pglite_connection conn, const char *socket_path, char **out_error)
{
	struct sockaddr_un addr = {0};
	struct stat st;
	pglite_state rc = PGLITE_ERROR;
	int			fd;

	if (out_error)
		*out_error = NULL;
	if (!pglite_begin_operation(out_error))
		return PGLITE_ERROR;
	if (!socket_path || !*socket_path || strlen(socket_path) >= sizeof(addr.sun_path) ||
		!pglite_require_runtime_ready(out_error) || !pglite_conn_is_active(conn) ||
		pglite_frontend_transaction_status(conn->proto) != 'I')
	{
		pglite_set_error(out_error, "wire mode requires a valid path and idle connection");
		goto done;
	}
	addr.sun_family = AF_UNIX;
	strcpy(addr.sun_path, socket_path);
	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 ||
		bind(fd, (struct sockaddr *) &addr, sizeof(addr)) != 0)
	{
		if (fd >= 0)
			close(fd);
		pglite_set_error(out_error, "cannot bind Unix socket (path may already exist)");
		goto done;
	}
	if (lstat(socket_path, &st) != 0 || !S_ISSOCK(st.st_mode) ||
		chmod(socket_path, 0600) != 0 || listen(fd, 1) != 0 ||
		pgl_native_wire_start(fd) != 0)
	{
		close(fd);
		if (lstat(socket_path, &st) == 0 && S_ISSOCK(st.st_mode))
			unlink(socket_path);
		pglite_set_error(out_error, "wire start failed");
		goto done;
	}
	conn->wire_dev = st.st_dev;
	conn->wire_ino = st.st_ino;
	conn->wire_fd = fd;
	strcpy(conn->wire_path, socket_path);
	rc = PGLITE_SUCCESS;
done:
	pglite_end_operation();
	return rc;
}

PGLITE_API void
pglite_wire_stop(pglite_connection conn)
{
	if (!pglite_begin_operation(NULL))
		return;
	if (pglite_conn_is_active(conn))
		pglite_stop_wire(conn);
	pglite_end_operation();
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
	if (r->cells[idx].value == NULL)
		return -1;
	return (int32_t) r->cells[idx].len;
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
	return r->cells[idx].value;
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
pglite_query_params(pglite_connection conn, const char *sql,
					const char *const *params, size_t count,
					pglite_result *out_result, char **out_error)
{
	pglite_state rc = PGLITE_ERROR;

	if (out_result)
		*out_result = NULL;
	if (out_error)
		*out_error = NULL;
	if (!pglite_begin_operation(out_error))
		return PGLITE_ERROR;
	if (sql && pglite_require_runtime_ready(out_error) && pglite_conn_is_active(conn))
		rc = pglite_proto_run_params(conn, sql, NULL, params, count, out_result, out_error);
	else
		pglite_set_error(out_error, "invalid SQL or connection");
	pglite_end_operation();
	return rc;
}

PGLITE_API pglite_state
pglite_query_ex2(pglite_connection conn, const char *sql, int format,
				 pglite_result *out_result, char **out_error)
{
	pglite_state rc = PGLITE_ERROR;

	if (format == 0)
		return pglite_query_ex(conn, sql, out_result, out_error);
	if (out_result)
		*out_result = NULL;
	if (out_error)
		*out_error = NULL;
	if (!pglite_begin_operation(out_error))
		return PGLITE_ERROR;
	if (sql && format == 1 && pglite_require_runtime_ready(out_error) &&
		pglite_conn_is_active(conn))
		rc = pglite_run_query(conn, sql, NULL, true, NULL, 0, format, out_result, out_error);
	else
		pglite_set_error(out_error, "invalid SQL, connection or result format");
	pglite_end_operation();
	return rc;
}

PGLITE_API pglite_state
pglite_execute_prepared_params(pglite_statement stmt, const pglite_param *params,
							   size_t count, int format, pglite_result *out_result)
{
	pglite_protocol_param *pp = NULL;
	bool		explicit_types = false;
	pglite_state rc = PGLITE_ERROR;

	if (out_result)
		*out_result = NULL;
	if (!stmt || count > UINT16_MAX || (count && !params) ||
		(format != 0 && format != 1) || !pglite_begin_operation(NULL))
		return PGLITE_ERROR;
	if (!pglite_require_runtime_ready(NULL) ||
		stmt->generation != pglite_runtime_generation ||
		!pglite_conn_is_active(stmt->connection))
		goto done;
	if (count)
	{
		pp = calloc(count, sizeof(*pp));
		if (!pp)
			goto done;
		for (size_t i = 0; i < count; ++i)
		{
			if (params[i].value && params[i].len > INT32_MAX)
				goto done;
			pp[i].value = params[i].value;
			pp[i].len = params[i].value ? params[i].len : 0;
			pp[i].format = params[i].format;
			pp[i].oid = params[i].type_oid;
			if (pp[i].oid != 0)
				explicit_types = true;
		}
	}
	/* Bind has no type-OID field. An explicit override needs a fresh Parse. */
	rc = pglite_run_query(stmt->connection, explicit_types ? stmt->sql : NULL,
						  explicit_types ? NULL : stmt->name, true, pp, count, format,
						  out_result, NULL);
done:
	free(pp);
	pglite_end_operation();
	return rc;
}

PGLITE_API void
pglite_free_error(char *error_message)
{
	if (error_message)
		free(error_message);
}
