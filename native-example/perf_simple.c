/*
 * perf_simple.c - small, honest baseline benchmark for libpglite.
 *
 * Unlike the earlier version, this program:
 *   - uses valid SQL (generate_series needs an alias for the id column),
 *   - checks every pglite_* return value and prints errors,
 *   - takes the dist directory from PGLITE_NATIVE_DIST / test helpers,
 *   - has no hard-coded /home/... paths.
 */

#define _GNU_SOURCE

#include "test_util.h"

#include <inttypes.h>
#include <pglite.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double
now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double) ts.tv_sec * 1000.0 + (double) ts.tv_nsec / 1000000.0;
}

static void
fail_sql(const char *what, pglite_state state, const char *error)
{
	if (state == PGLITE_SUCCESS)
		return;

	fprintf(stderr, "FAIL: %s: %s\n", what, error ? error : "(no error message)");
	exit(EXIT_FAILURE);
}

int
main(void)
{
	char prefix[PATH_MAX];
	pglite_database db = NULL;
	pglite_connection conn = NULL;
	pglite_result result = NULL;
	char *error = NULL;
	double t0;
	double t1;

	if (tu_ensure_dynshmem_dir() != 0)
		tu_die("cannot create /tmp/pglite dynshmem dir");
	if (tu_make_temp_prefix(prefix, sizeof(prefix), "perf") != 0)
		tu_die("mkdtemp failed");
	if (tu_prepare_prefix(prefix, tu_dist_dir()) != 0)
		tu_die("cannot prepare dist copy");

	printf("=== pglite-native baseline benchmark ===\n");
	printf("prefix: %s\n\n", prefix);

	t0 = now_ms();
	fail_sql("pglite_open",
			 pglite_open(prefix, &db), error);
	t1 = now_ms();
	printf("open (initdb when needed): %8.2f ms\n", t1 - t0);

	t0 = now_ms();
	fail_sql("pglite_connect",
			 pglite_connect(db, &conn), error);
	t1 = now_ms();
	printf("connect:                  %8.2f ms\n\n", t1 - t0);

	fail_sql("create table",
			 pglite_exec(conn,
						 "CREATE TABLE bench(id int, v text);",
						 NULL, NULL, &error),
			 error);

	t0 = now_ms();
	for (int i = 0; i < 1000; i++)
	{
		char sql[128];

		snprintf(sql, sizeof(sql),
				 "INSERT INTO bench VALUES (%d, 'value-%d');", i, i);
		fail_sql("single-row insert",
				 pglite_exec(conn, sql, NULL, NULL, &error), error);
	}
	t1 = now_ms();
	printf("1000 single-row INSERT:   %8.2f ms  (%.3f ms/op)\n",
		   t1 - t0, (t1 - t0) / 1000.0);

	fail_sql("bulk insert",
			 pglite_exec(conn,
						 "INSERT INTO bench "
						 "SELECT g, 'value-' || g "
						 "FROM generate_series(1, 100000) AS g;",
						 NULL, NULL, &error),
			 error);

	t0 = now_ms();
	fail_sql("aggregate",
			 pglite_query_ex(conn,
							 "SELECT count(*), max(id), min(id) FROM bench;",
							 &result, &error),
			 error);
	t1 = now_ms();
	if (!result ||
		pglite_result_row_count(result) != 1 ||
		pglite_value_is_null(result, 0, 0))
	{
		fprintf(stderr, "FAIL: aggregate returned no usable row\n");
		return EXIT_FAILURE;
	}
	printf("aggregate over 101k rows: %8.2f ms  (count=%s)\n",
		   t1 - t0, pglite_value_text(result, 0, 0));
	pglite_destroy_result(&result);

	t0 = now_ms();
	for (int i = 0; i < 1000; i++)
	{
		fail_sql("query SELECT 1",
				 pglite_query_ex(conn, "SELECT 1;", &result, &error), error);
		pglite_destroy_result(&result);
	}
	t1 = now_ms();
	printf("1000 SELECT 1 (query):    %8.2f ms  (%.3f ms/op)\n",
		   t1 - t0, (t1 - t0) / 1000.0);

	t0 = now_ms();
	fail_sql("100k result",
			 pglite_query_ex(conn,
							 "SELECT g, repeat('x', 100) "
							 "FROM generate_series(1, 100000) AS g;",
							 &result, &error),
			 error);
	t1 = now_ms();
	if (!result || pglite_result_row_count(result) != 100000)
	{
		fprintf(stderr, "FAIL: 100k result row count: %lld\n",
				result ? (long long) pglite_result_row_count(result) : -1LL);
		return EXIT_FAILURE;
	}
	printf("100k x 2 columns result:  %8.2f ms\n", t1 - t0);
	pglite_destroy_result(&result);

	pglite_disconnect(&conn);
	pglite_close(&db);

	return EXIT_SUCCESS;
}
