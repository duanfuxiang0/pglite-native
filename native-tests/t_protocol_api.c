/*
 * t_protocol_api.c - exercise the library-level FE client.
 *
 * Starts the embedded backend through pglite_protocol_open(), runs simple
 * queries, checks row metadata, multi-row results and error recovery.
 */

#include "test_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "pglite-protocol.h"

typedef struct ColumnState
{
	int			calls;
	int32_t		column_count;
	char		first_name[64];
	uint32_t	first_oid;
} ColumnState;

static int
columns_cb(void *arg, int32_t column_count, const char *const *names,
		   const uint32_t *oids)
{
	ColumnState *st = (ColumnState *) arg;

	st->calls++;
	st->column_count = column_count;
	if (column_count > 0)
	{
		snprintf(st->first_name, sizeof(st->first_name), "%s",
				 names != NULL && names[0] != NULL ? names[0] : "");
		st->first_oid = oids[0];
	}
	return 0;
}

typedef struct RowState
{
	int			rows;
	char		first_name[64];
	char		first_value[64];
	int32_t		first_len;
	uint32_t	first_oid;
	int			bad;
	int			saw_null;
	int32_t		null_len;
} RowState;

static int
row_cb(void *arg, int32_t column_count, const char *const *names,
	   const uint32_t *oids, const char *const *values,
	   const int32_t *lengths, const int16_t *formats)
{
	RowState   *st = (RowState *) arg;

	(void) formats;
	if (column_count < 1)
	{
		st->bad = 1;
		return 0;
	}
	if (values[0] == NULL)
	{
		st->saw_null = 1;
		st->null_len = lengths[0];
	}
	if (st->rows == 0)
	{
		snprintf(st->first_name, sizeof(st->first_name), "%s",
				 names != NULL && names[0] != NULL ? names[0] : "");
		snprintf(st->first_value, sizeof(st->first_value), "%s",
				 values[0] != NULL ? values[0] : "");
		st->first_len = lengths[0];
		st->first_oid = oids[0];
	}
	st->rows++;
	return 0;
}

int
main(void)
{
	char		prefix[PATH_MAX];
	pglite_protocol_conn *conn = NULL;
	RowState	st;
	char	   *error = NULL;

	tu_assert(tu_ensure_dynshmem_dir() == 0, "ensure /tmp/pglite");
	tu_assert(tu_make_temp_prefix(prefix, sizeof(prefix), "protoapi") == 0,
			  "mkdtemp prefix");
	tu_assert(tu_prepare_prefix(prefix, tu_dist_dir()) == 0, "prepare prefix");

	tu_assert(pglite_protocol_open(prefix, "template1", &conn) == 0,
			  "pglite_protocol_open");

	char descriptor[PATH_MAX + 32];
	pglite_database db = NULL;

	snprintf(descriptor, sizeof(descriptor), "%s/pglite.json", prefix);
	tu_assert(access(descriptor, F_OK) == 0, "protocol API creates a managed root");
	tu_assert(pglite_open(prefix, &db) == PGLITE_ERROR, "same root already active");

	memset(&st, 0, sizeof(st));
	tu_assert(pglite_protocol_query(conn, "SELECT 1 + 1 AS sum;",
									row_cb, &st, &error) == 0,
			  "simple query");
	tu_assert(st.rows == 1, "one row");
	tu_assert(strcmp(st.first_name, "sum") == 0, "column name");
	tu_assert(strcmp(st.first_value, "2") == 0, "column value");
	tu_assert(st.first_oid == 23, "int4 type oid");
	tu_assert(st.first_len == 1, "text value length");

	memset(&st, 0, sizeof(st));
	tu_assert(pglite_protocol_query(conn,
									"SELECT g FROM generate_series(1, 3) g;",
									row_cb, &st, &error) == 0,
			  "multi-row query");
	tu_assert(st.rows == 3, "three rows");

	memset(&st, 0, sizeof(st));
	tu_assert(pglite_protocol_query(conn,
									"SELECT g FROM generate_series(1, 10000) g;",
									row_cb, &st, &error) == 0,
			  "10k row query");
	tu_assert(st.rows == 10000, "10k rows");
	tu_assert(strcmp(st.first_value, "1") == 0, "first row value");

	memset(&st, 0, sizeof(st));
	tu_assert(pglite_protocol_query(conn, "SELECT 1 / 0;",
									row_cb, &st, &error) != 0,
			  "division by zero fails");
	tu_assert(strcmp(pglite_protocol_sqlstate(conn), "22012") == 0,
			  "sqlstate 22012");
	tu_assert(error != NULL && strstr(error, "division by zero") != NULL,
			  "error message");
	pglite_protocol_free_error(error);
	error = NULL;

	{
		ColumnState cs;
		RowState	empty;

		memset(&cs, 0, sizeof(cs));
		memset(&empty, 0, sizeof(empty));
		tu_assert(pglite_protocol_query_ex(conn,
										   "SELECT 1 AS x WHERE false;",
										   columns_cb, &cs,
										   row_cb, &empty, &error) == 0,
				  "zero-row query");
		tu_assert(cs.calls == 1 && cs.column_count == 1,
				  "zero-row column metadata");
		tu_assert(strcmp(cs.first_name, "x") == 0 && cs.first_oid == 23,
				  "zero-row column name/oid");
		tu_assert(empty.rows == 0, "zero-row result");
	}

	/* NULLs must not be confused with empty strings. */
	memset(&st, 0, sizeof(st));
	tu_assert(pglite_protocol_query(conn, "SELECT NULL;",
									row_cb, &st, &error) == 0,
			  "NULL query");
	tu_assert(st.rows == 1 && st.saw_null == 1 && st.null_len == 0,
			  "NULL value is NULL");

	/* Empty string is a 0-length non-NULL value. */
	memset(&st, 0, sizeof(st));
	tu_assert(pglite_protocol_query(conn, "SELECT ''::text AS e;",
									row_cb, &st, &error) == 0,
			  "empty string query");
	tu_assert(st.rows == 1 && !st.saw_null && st.first_len == 0,
			  "empty string length 0");

	/* bytea arrives as text-format hex; check it end to end. */
	memset(&st, 0, sizeof(st));
	tu_assert(pglite_protocol_query(conn,
									"SELECT '\\x0102'::bytea AS b;",
									row_cb, &st, &error) == 0,
			  "bytea query");
	tu_assert(st.rows == 1 && strcmp(st.first_value, "\\x0102") == 0,
			  "bytea text value");

	/* The FE must expose the current database/user. */
	memset(&st, 0, sizeof(st));
	tu_assert(pglite_protocol_query(conn, "SELECT current_database();",
									row_cb, &st, &error) == 0,
			  "current_database query");
	tu_assert(strcmp(st.first_value, "template1") == 0,
			  "current_database value");

	memset(&st, 0, sizeof(st));
	tu_assert(pglite_protocol_query(conn,
									"CREATE TEMP TABLE api_t(x int);",
									row_cb, &st, &error) == 0,
			  "create table");
	tu_assert(strcmp(pglite_protocol_command_tag(conn), "CREATE TABLE") == 0,
			  "command tag");

	memset(&st, 0, sizeof(st));
	tu_assert(pglite_protocol_query(conn, "SELECT 42;",
									row_cb, &st, &error) == 0,
			  "query recovers after error");
	tu_assert(st.rows == 1 && strcmp(st.first_value, "42") == 0,
			  "value after recovery");

	tu_assert(pglite_protocol_close(&conn) == 0, "pglite_protocol_close");
	tu_assert(pglite_protocol_open(prefix, "template1", &conn) != 0 && !conn,
			  "protocol close is terminal");
	tu_assert(pglite_open(prefix, &db) == PGLITE_ERROR, "high-level open also refused");
	tu_rm_rf(prefix);
	return 0;
}
