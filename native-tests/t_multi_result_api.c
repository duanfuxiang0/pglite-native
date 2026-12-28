/*
 * t_multi_result_api.c - pglite_query_all() formal multi-result API.
 */

#include "test_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pglite.h"

static const char *
val(pglite_result r, int col)
{
	return pglite_value_text(r, col, 0);
}

int
main(void)
{
	char		prefix[PATH_MAX];
	pglite_database db = NULL;
	pglite_connection conn = NULL;
	pglite_result *results = NULL;
	size_t		count = 0;
	char	   *error = NULL;

	tu_assert(tu_ensure_dynshmem_dir() == 0, "ensure /tmp/pglite");
	tu_assert(tu_make_temp_prefix(prefix, sizeof(prefix), "multiapi") == 0,
			  "mkdtemp prefix");
	tu_assert(tu_prepare_prefix(prefix, tu_dist_dir()) == 0, "prepare prefix");
	tu_assert(pglite_open(prefix, &db) == PGLITE_SUCCESS, "pglite_open");
	tu_assert(pglite_connect(db, &conn) == PGLITE_SUCCESS, "pglite_connect");

	/* Three SELECT result sets. */
	tu_assert(pglite_query_all(conn,
							   "SELECT 1 AS a; "
							   "SELECT 2 AS b, 3 AS c; "
							   "SELECT 4 AS d;",
							   &results, &count, &error) == PGLITE_SUCCESS,
			  "query_all selects");
	tu_assert(count == 3, "three results");
	tu_assert(pglite_result_column_count(results[0]) == 1 &&
			  strcmp(pglite_result_column_name(results[0], 0), "a") == 0 &&
			  strcmp(val(results[0], 0), "1") == 0, "result 0");
	tu_assert(pglite_result_column_count(results[1]) == 2 &&
			  strcmp(pglite_result_column_name(results[1], 1), "c") == 0 &&
			  strcmp(val(results[1], 1), "3") == 0, "result 1");
	tu_assert(pglite_result_column_count(results[2]) == 1 &&
			  strcmp(val(results[2], 0), "4") == 0, "result 2");
	pglite_free_results(results, count);
	results = NULL;
	count = 0;

	/* Command-only statements get a result with a command tag. */
	tu_assert(pglite_query_all(conn,
							   "CREATE TEMP TABLE multi_t(x int); "
							   "INSERT INTO multi_t VALUES (9); "
							   "SELECT x FROM multi_t;",
							   &results, &count, &error) == PGLITE_SUCCESS,
			  "query_all commands");
	tu_assert(count == 3, "three command results");
	tu_assert(pglite_result_column_count(results[0]) == 0 &&
			  strcmp(pglite_result_command_tag(results[0]), "CREATE TABLE") == 0,
			  "create tag");
	tu_assert(pglite_result_column_count(results[1]) == 0 &&
			  strcmp(pglite_result_command_tag(results[1]), "INSERT 0 1") == 0,
			  "insert tag");
	tu_assert(strcmp(val(results[2], 0), "9") == 0, "select after commands");
	pglite_free_results(results, count);
	results = NULL;
	count = 0;

	/* Error aborts the whole multi-statement batch. */
	tu_assert(pglite_query_all(conn, "SELECT 1; SELECT 1 / 0; SELECT 3;",
							   &results, &count, &error) == PGLITE_ERROR,
			  "query_all error");
	tu_assert(results == NULL && count == 0, "no partial results");
	tu_assert(error != NULL && strstr(error, "division by zero") != NULL,
			  "multi error message");
	pglite_free_error(error);
	error = NULL;

	/* Session recovers. */
	{
		pglite_result r = NULL;

		tu_assert(pglite_query_ex(conn, "SELECT 5;", &r, &error) ==
				  PGLITE_SUCCESS, "recover after query_all error");
		tu_assert(strcmp(pglite_value_text(r, 0, 0), "5") == 0,
				  "value after error");
		pglite_destroy_result(&r);
	}

	pglite_disconnect(&conn);
	tu_assert(pglite_shutdown(&db) == PGLITE_SUCCESS, "shutdown before cleanup");
	tu_rm_rf(prefix);
	return 0;
}
