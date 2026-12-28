/*
 * t_protocol_engine_api.c - public pglite.h API on the protocol engine.
 *
 * This is the acceptance test for switching the convenience API from the
 * legacy single-user path to the real FE/BE protocol backend.
 *
 * It is run with PGLITE_ENGINE=protocol so the default rollout can stay
 * opt-in until every existing test is green on the new engine.
 */

#include "test_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pglite.h"

static int
collect_rows(void *arg, int32_t column_count, const char *const *values,
			 const char *const *names)
{
	int		   *rows = (int *) arg;

	(void) column_count;
	(void) values;
	(void) names;
	(*rows)++;
	return 0;
}

static int
abort_after_first(void *arg, int32_t column_count, const char *const *values,
				  const char *const *names)
{
	int		   *rows = (int *) arg;

	(void) column_count;
	(void) values;
	(void) names;
	(*rows)++;
	return 1;
}

static void
expect_text(pglite_connection conn, const char *sql, const char *expected,
			const char *what)
{
	pglite_result result = NULL;
	char	   *error = NULL;

	if (pglite_query_ex(conn, sql, &result, &error) != PGLITE_SUCCESS)
	{
		fprintf(stderr, "FAIL: %s: %s\n", what, error ? error : "(no error)");
		exit(EXIT_FAILURE);
	}
	if (!result || pglite_result_row_count(result) < 1 ||
		pglite_value_is_null(result, 0, 0) ||
		strcmp(pglite_value_text(result, 0, 0), expected) != 0)
	{
		fprintf(stderr, "FAIL: %s: unexpected value\n", what);
		exit(EXIT_FAILURE);
	}
	pglite_destroy_result(&result);
}

int
main(void)
{
	char		prefix[PATH_MAX];
	pglite_database db = NULL;
	pglite_connection conn = NULL;
	pglite_result result = NULL;
	pglite_statement stmt = NULL;
	char	   *error = NULL;
	int			rows = 0;

	/* Select the protocol engine for this process before pglite_open(). */
	tu_assert(setenv("PGLITE_ENGINE", "protocol", 1) == 0, "set engine env");

	tu_assert(tu_ensure_dynshmem_dir() == 0, "ensure /tmp/pglite");
	tu_assert(tu_make_temp_prefix(prefix, sizeof(prefix), "protoengine") == 0,
			  "mkdtemp prefix");
	tu_assert(tu_prepare_prefix(prefix, tu_dist_dir()) == 0, "prepare prefix");

	tu_assert(pglite_open(prefix, &db) == PGLITE_SUCCESS, "pglite_open");
	tu_assert(pglite_connect(db, &conn) == PGLITE_SUCCESS, "pglite_connect");
	tu_assert(strcmp(pglite_engine_name(), "protocol") == 0,
			  "public API uses protocol engine");

	/* Basic result + column metadata. */
	tu_assert(pglite_query_ex(conn, "SELECT 1 + 1 AS sum;", &result, &error) ==
			  PGLITE_SUCCESS, "query_ex");
	tu_assert(pglite_result_row_count(result) == 1, "one row");
	tu_assert(strcmp(pglite_result_column_name(result, 0), "sum") == 0,
			  "column name");
	tu_assert(pglite_result_column_type(result, 0) == 23, "int4 oid");
	tu_assert(strcmp(pglite_value_text(result, 0, 0), "2") == 0, "value 2");
	pglite_destroy_result(&result);

	/* Streaming exec callback. */
	tu_assert(pglite_exec(conn,
						  "SELECT g FROM generate_series(1, 3) g;",
						  collect_rows, &rows, &error) == PGLITE_SUCCESS,
			  "exec callback");
	tu_assert(rows == 3, "three callback rows");

	/* Prepared statement through the protocol backend. */
	tu_assert(pglite_prepare(conn, "p1", "SELECT $1::int + 1;", &stmt) ==
			  PGLITE_SUCCESS, "prepare");
	tu_assert(pglite_execute_prepared(stmt, (const char *const[]) {"41"}, 1,
									  &result) == PGLITE_SUCCESS,
			  "execute_prepared");
	tu_assert(strcmp(pglite_value_text(result, 0, 0), "42") == 0,
			  "prepared value 42");
	pglite_destroy_result(&result);
	pglite_statement_close(&stmt);

	/* NULL vs empty string. */
	tu_assert(pglite_query_ex(conn, "SELECT NULL, ''::text;", &result, &error) ==
			  PGLITE_SUCCESS, "null/empty query");
	tu_assert(pglite_value_is_null(result, 0, 0), "NULL is null");
	tu_assert(!pglite_value_is_null(result, 1, 0), "empty is not null");
	tu_assert(strcmp(pglite_value_text(result, 1, 0), "") == 0,
			  "empty string value");
	pglite_destroy_result(&result);

	/* Error, then recovery on the same connection. */
	tu_assert(pglite_query_ex(conn, "SELECT 1 / 0;", &result, &error) ==
			  PGLITE_ERROR, "division by zero fails");
	tu_assert(error != NULL && strstr(error, "division by zero") != NULL,
			  "error message");
	pglite_free_error(error);
	error = NULL;
	expect_text(conn, "SELECT 42;", "42", "recovery after error");

	/* Callback abort must drain the response and keep the session usable. */
	rows = 0;
	tu_assert(pglite_exec(conn,
						  "SELECT g FROM generate_series(1, 100) g;",
						  abort_after_first, &rows, &error) == PGLITE_ERROR,
			  "callback abort fails");
	tu_assert(rows == 1, "callback aborted after one row");
	tu_assert(error != NULL, "callback abort error");
	pglite_free_error(error);
	error = NULL;
	expect_text(conn, "SELECT 7;", "7", "recovery after callback abort");

	/* Logical close/reopen: resident backend + DISCARD ALL. */
	pglite_disconnect(&conn);
	pglite_close(&db);
	tu_assert(pglite_open(prefix, &db) == PGLITE_SUCCESS, "reopen");
	tu_assert(pglite_connect(db, &conn) == PGLITE_SUCCESS, "reconnect");
	expect_text(conn, "SELECT 8;", "8", "query after reopen");

	pglite_disconnect(&conn);
	tu_assert(pglite_shutdown(&db) == PGLITE_SUCCESS, "shutdown before cleanup");
	tu_rm_rf(prefix);
	return 0;
}
