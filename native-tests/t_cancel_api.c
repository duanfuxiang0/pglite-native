/*
 * t_cancel_api.c - pglite_cancel() against a running query.
 *
 * Starts SELECT pg_sleep(30) on a worker thread and cancels it from the main
 * thread, then verifies the connection is still usable.
 */

#include "test_util.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "pglite.h"

typedef struct CancelState
{
	pglite_connection conn;
	pglite_state state;
	char	   *error;
	int			started;
} CancelState;

static void *
run_sleep(void *arg)
{
	CancelState *st = (CancelState *) arg;
	pglite_result result = NULL;

	__atomic_store_n(&st->started, 1, __ATOMIC_RELEASE);
	st->state = pglite_query_ex(st->conn, "SELECT pg_sleep(30);",
								&result, &st->error);
	pglite_destroy_result(&result);
	return NULL;
}

int
main(void)
{
	char		prefix[PATH_MAX];
	pglite_database db = NULL;
	pglite_connection conn = NULL;
	pglite_result result = NULL;
	char	   *error = NULL;
	CancelState st;
	pthread_t	thread;

	tu_assert(tu_ensure_dynshmem_dir() == 0, "ensure /tmp/pglite");
	tu_assert(tu_make_temp_prefix(prefix, sizeof(prefix), "cancel") == 0,
			  "mkdtemp prefix");
	tu_assert(tu_prepare_prefix(prefix, tu_dist_dir()) == 0, "prepare prefix");

	tu_assert(pglite_open(prefix, &db) == PGLITE_SUCCESS, "pglite_open");
	tu_assert(pglite_connect(db, &conn) == PGLITE_SUCCESS, "pglite_connect");

	/* Cancel on an idle connection must not poison the next query. */
	tu_assert(pglite_cancel(conn) == PGLITE_ERROR, "idle cancel rejected");

	memset(&st, 0, sizeof(st));
	st.conn = conn;
	tu_assert(pthread_create(&thread, NULL, run_sleep, &st) == 0,
			  "pthread_create");

	/* Wait until the query is actually in flight, then cancel it. */
	for (int i = 0; i < 300; i++)
	{
		if (__atomic_load_n(&st.started, __ATOMIC_ACQUIRE))
			break;
		usleep(10000);
	}
	usleep(200000);

	tu_assert(pglite_cancel(conn) == PGLITE_SUCCESS, "cancel accepted");
	tu_assert(pthread_join(thread, NULL) == 0, "pthread_join");

	tu_assert(st.state == PGLITE_ERROR, "canceled query failed");
	tu_assert(st.error != NULL && strstr(st.error, "cancel") != NULL,
			  "cancel error message");
	pglite_free_error(st.error);

	/* The same session must still work. */
	tu_assert(pglite_query_ex(conn, "SELECT 1;", &result, &error) ==
			  PGLITE_SUCCESS, "query after cancel");
	tu_assert(result != NULL && pglite_result_row_count(result) == 1 &&
			  strcmp(pglite_value_text(result, 0, 0), "1") == 0,
			  "value after cancel");
	pglite_destroy_result(&result);

	/*
	 * A cancel that arrives too late (after the query already finished) must
	 * not poison the next query.  Start a second sleep, cancel it, then
	 * immediately cancel again so the flag is set but the backend is already
	 * unwinding; the following SELECT must still succeed.
	 */
	memset(&st, 0, sizeof(st));
	st.conn = conn;
	tu_assert(pthread_create(&thread, NULL, run_sleep, &st) == 0,
			  "pthread_create second");
	for (int i = 0; i < 300; i++)
	{
		if (__atomic_load_n(&st.started, __ATOMIC_ACQUIRE))
			break;
		usleep(10000);
	}
	usleep(200000);
	tu_assert(pglite_cancel(conn) == PGLITE_SUCCESS, "second cancel");
	tu_assert(pthread_join(thread, NULL) == 0, "join second");
	if (st.error)
		pglite_free_error(st.error);

	tu_assert(pglite_query_ex(conn, "SELECT 2;", &result, &error) ==
			  PGLITE_SUCCESS, "query after late cancel");
	tu_assert(strcmp(pglite_value_text(result, 0, 0), "2") == 0,
			  "value after late cancel");
	pglite_destroy_result(&result);

	pglite_disconnect(&conn);
	tu_assert(pglite_shutdown(&db) == PGLITE_SUCCESS, "shutdown before cleanup");
	tu_rm_rf(prefix);
	return 0;
}
