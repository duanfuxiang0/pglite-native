/*
 * t_initdb_completeness.c - verify the post-bootstrap initdb feed ran.
 *
 * Regression test for the old in-process initdb path, which only executed the
 * bootstrap feed.  That left the cluster without pg_catalog.pg_views,
 * information_schema, plpgsql, template0 and the postgres database.
 */

#include "test_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pglite.h"

static char *
query_text(pglite_connection conn, const char *sql)
{
	pglite_result result = NULL;
	char *error = NULL;
	char *value = NULL;
	pglite_state state;

	state = pglite_query_ex(conn, sql, &result, &error);
	if (state != PGLITE_SUCCESS)
	{
		fprintf(stderr, "FAIL: query failed: %s (%s)\n", sql,
				error ? error : "no error");
		exit(EXIT_FAILURE);
	}
	if (!result || pglite_result_row_count(result) < 1)
	{
		fprintf(stderr, "FAIL: query returned no row: %s\n", sql);
		exit(EXIT_FAILURE);
	}

	if (!pglite_value_is_null(result, 0, 0))
		value = strdup(pglite_value_text(result, 0, 0));

	pglite_destroy_result(&result);
	if (error)
		pglite_free_error(error);
	return value;
}

int
main(void)
{
	char prefix[PATH_MAX];
	pglite_database db = NULL;
	pglite_connection conn = NULL;
	char *value;

	tu_assert(tu_ensure_dynshmem_dir() == 0, "ensure /tmp/pglite");
	tu_assert(tu_make_temp_prefix(prefix, sizeof(prefix), "initdb") == 0,
			  "mkdtemp prefix");
	tu_assert(tu_prepare_prefix(prefix, tu_dist_dir()) == 0, "prepare prefix");

	tu_assert(pglite_open(prefix, &db) == PGLITE_SUCCESS, "pglite_open");
	tu_assert(pglite_connect(db, &conn) == PGLITE_SUCCESS, "pglite_connect");

	value = query_text(conn, "SELECT count(*)::text FROM pg_catalog.pg_views;");
	tu_assert(value != NULL && strcmp(value, "0") != 0,
			  "pg_catalog.pg_views must be populated");
	free(value);

	value = query_text(conn,
					   "SELECT count(*)::text FROM information_schema.tables;");
	tu_assert(value != NULL && strcmp(value, "0") != 0,
			  "information_schema must be populated");
	free(value);

	value = query_text(conn,
					   "SELECT count(*)::text FROM pg_extension "
					   "WHERE extname = 'plpgsql';");
	tu_assert(value != NULL && strcmp(value, "1") == 0,
			  "plpgsql extension must be installed");
	free(value);

	value = query_text(conn,
					   "SELECT count(*)::text FROM pg_database "
					   "WHERE datname IN ('template0', 'template1', 'postgres');");
	tu_assert(value != NULL && strcmp(value, "3") == 0,
			  "template0/template1/postgres databases must exist");
	free(value);

	pglite_disconnect(&conn);
	tu_assert(pglite_shutdown(&db) == PGLITE_SUCCESS, "shutdown before cleanup");

	tu_rm_rf(prefix);
	return 0;
}
