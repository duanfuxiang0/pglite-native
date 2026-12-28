/*
 * t_sigpipe.c - SIGPIPE ownership across the backend lifecycle.
 *
 * While the database is open the backend owns SIGPIPE (it sets SIG_IGN, as
 * any PostgreSQL backend does).  FE writes to a dead backend must fail with
 * an error instead of delivering SIGPIPE to the process.  After shutdown
 * the host's handler is restored.
 */

#include "test_util.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "pglite.h"

extern void pgl_native_embedded_debug_kill(void);

static volatile sig_atomic_t pipe_count;

static void
on_sigpipe(int signo)
{
	(void) signo;
	pipe_count++;
}

int
main(void)
{
	char		prefix[PATH_MAX];
	pglite_database db = NULL;
	pglite_connection conn = NULL;
	pglite_result result = NULL;
	char	   *error = NULL;
	struct sigaction act;

	memset(&act, 0, sizeof(act));
	act.sa_handler = on_sigpipe;
	sigemptyset(&act.sa_mask);
	tu_assert(sigaction(SIGPIPE, &act, NULL) == 0, "install SIGPIPE handler");

	tu_assert(tu_ensure_dynshmem_dir() == 0, "ensure /tmp/pglite");
	tu_assert(tu_make_temp_prefix(prefix, sizeof(prefix), "sigpipe") == 0,
			  "mkdtemp prefix");
	tu_assert(tu_prepare_prefix(prefix, tu_dist_dir()) == 0, "prepare prefix");

	tu_assert(pglite_open(prefix, &db) == PGLITE_SUCCESS, "open");
	tu_assert(pglite_connect(db, &conn) == PGLITE_SUCCESS, "connect");
	tu_assert(pglite_query_ex(conn, "SELECT 1;", &result, &error) ==
			  PGLITE_SUCCESS, "query");
	pglite_destroy_result(&result);

	/* A host SIGPIPE handler stays active while the backend runs. */
	raise(SIGPIPE);
	tu_assert(pipe_count == 1, "host owns SIGPIPE while open");

	/* Kill the backend; FE writes must fail cleanly, not via SIGPIPE. */
	pgl_native_embedded_debug_kill();
	usleep(300000);

	tu_assert(pglite_query_ex(conn, "SELECT 2;", &result, &error) ==
			  PGLITE_ERROR, "query to dead backend fails");
	if (error)
		pglite_free_error(error);
	error = NULL;
	tu_assert(pipe_count == 1, "no SIGPIPE delivered by FE write");

	/* Shutdown from BROKEN still works. */
	pglite_disconnect(&conn);
	tu_assert(pglite_shutdown(&db) == PGLITE_SUCCESS, "shutdown");

	/* Host handler is restored once the backend is gone. */
	raise(SIGPIPE);
	tu_assert(pipe_count == 2, "host SIGPIPE handler after shutdown");

	tu_rm_rf(prefix);
	return 0;
}
