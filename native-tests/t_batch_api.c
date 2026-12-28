/*
 * t_batch_api.c - pglite_query_batch() cursor/FETCH batching.
 */

#include "test_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pglite.h"

typedef struct BatchState
{
	int			rows;
	int			abort_after;
	char		first[32];
	char		last[32];
} BatchState;

static int
row_cb(void *arg, int32_t column_count, const char *const *values,
	   const char *const *names)
{
	BatchState *st = (BatchState *) arg;

	(void) column_count;
	(void) names;
	st->rows++;
	if (st->rows == 1)
		snprintf(st->first, sizeof(st->first), "%s", values[0]);
	snprintf(st->last, sizeof(st->last), "%s", values[0]);
	if (st->abort_after > 0 && st->rows >= st->abort_after)
		return 1;
	return 0;
}

int
main(void)
{
	char		prefix[PATH_MAX];
	pglite_database db = NULL;
	pglite_connection conn = NULL;
	pglite_result result = NULL;
	char	   *error = NULL;
	BatchState	st;
	size_t		batches = 0;
	const char *params[] = { "7" };

	tu_assert(tu_ensure_dynshmem_dir() == 0, "ensure /tmp/pglite");
	tu_assert(tu_make_temp_prefix(prefix, sizeof(prefix), "batch") == 0,
			  "mkdtemp prefix");
	tu_assert(tu_prepare_prefix(prefix, tu_dist_dir()) == 0, "prepare prefix");

	tu_assert(pglite_open(prefix, &db) == PGLITE_SUCCESS, "pglite_open");
	tu_assert(pglite_connect(db, &conn) == PGLITE_SUCCESS, "pglite_connect");

	/* 10 rows, batch size 3 -> 3,3,3,1 = 4 batches. */
	memset(&st, 0, sizeof(st));
	tu_assert(pglite_query_batch(conn,
								 "SELECT g FROM generate_series(1, 10) g;",
								 NULL, 0, 3, row_cb, &st, &batches,
								 &error) == PGLITE_SUCCESS,
			  "batch query");
	tu_assert(st.rows == 10, "ten rows");
	tu_assert(batches == 4, "four batches");
	tu_assert(strcmp(st.first, "1") == 0 && strcmp(st.last, "10") == 0,
			  "row order");

	/* Parameters and a different batch size. */
	memset(&st, 0, sizeof(st));
	batches = 0;
	tu_assert(pglite_query_batch(conn,
								 "SELECT g FROM generate_series(1, $1::int) g;",
								 params, 1, 4, row_cb, &st, &batches,
								 &error) == PGLITE_SUCCESS,
			  "batch with parameter");
	tu_assert(st.rows == 7, "seven rows");
	tu_assert(batches == 2, "two batches");

	/* Empty result. */
	memset(&st, 0, sizeof(st));
	batches = 0;
	tu_assert(pglite_query_batch(conn,
								 "SELECT 1 WHERE false;",
								 NULL, 0, 3, row_cb, &st, &batches,
								 &error) == PGLITE_SUCCESS,
			  "empty batch");
	tu_assert(st.rows == 0 && batches == 1, "empty result one fetch");

	/* Callback abort rolls back and leaves the session usable. */
	memset(&st, 0, sizeof(st));
	st.abort_after = 2;
	batches = 0;
	tu_assert(pglite_query_batch(conn,
								 "SELECT g FROM generate_series(1, 100) g;",
								 NULL, 0, 10, row_cb, &st, &batches,
								 &error) == PGLITE_ERROR,
			  "batch abort fails");
	tu_assert(st.rows == 2, "abort after two rows");
	pglite_free_error(error);
	error = NULL;
	tu_assert(pglite_query_ex(conn, "SELECT 1;", &result, &error) ==
			  PGLITE_SUCCESS, "recover after batch abort");
	pglite_destroy_result(&result);

	/* SQL error rolls back and leaves the session usable. */
	memset(&st, 0, sizeof(st));
	batches = 0;
	tu_assert(pglite_query_batch(conn, "SELECT * FROM no_such_table;",
								 NULL, 0, 10, row_cb, &st, &batches,
								 &error) == PGLITE_ERROR,
			  "batch SQL error");
	pglite_free_error(error);
	error = NULL;
	tu_assert(pglite_query_ex(conn, "SELECT 2;", &result, &error) ==
			  PGLITE_SUCCESS, "recover after batch SQL error");
	pglite_destroy_result(&result);

	/* Invalid batch size is API misuse. */
	tu_assert(pglite_query_batch(conn, "SELECT 1;", NULL, 0, 0,
								 row_cb, &st, &batches, &error) ==
			  PGLITE_ERROR, "batch size 0 rejected");
	pglite_free_error(error);
	error = NULL;

	pglite_disconnect(&conn);
	tu_assert(pglite_shutdown(&db) == PGLITE_SUCCESS, "shutdown before cleanup");
	tu_rm_rf(prefix);
	return 0;
}
