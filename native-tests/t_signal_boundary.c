/*
 * t_signal_boundary.c - signal ownership boundary between host and backend.
 *
 * Signals are process-wide, so ownership is time-sliced:
 *   - before pglite_open / after backend exit: the host owns its handlers.
 *   - while the database is open: the backend owns the PostgreSQL signal
 *     set (SIGUSR1, SIGALRM, ...); it signals itself for proc-signals,
 *     sinval catchup, barriers and statement_timeout.  Restoring the host's
 *     handlers in that window would let a self-directed SIGUSR1 kill the
 *     process (this was a real bug: ALTER DATABASE ... SET TABLESPACE died
 *     with SIGUSR1).
 *
 * This test pins the policy:
 *   1. host handlers installed before open work before open;
 *   2. while open, SIGUSR1/SIGHUP go to the backend (host counters stay 0,
 *      process survives);
 *   3. queries keep working;
 *   4. after pglite_shutdown, the host's handlers are back.
 */

#include "test_util.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pglite.h"

static volatile sig_atomic_t usr1_count;
static volatile sig_atomic_t hup_count;

static void
host_handler(int signo)
{
	if (signo == SIGUSR1)
		usr1_count++;
	else if (signo == SIGHUP)
		hup_count++;
}

static void
install_host_handlers(void)
{
	struct sigaction act;

	memset(&act, 0, sizeof(act));
	act.sa_handler = host_handler;
	sigemptyset(&act.sa_mask);
	sigaction(SIGUSR1, &act, NULL);
	sigaction(SIGHUP, &act, NULL);
}

int
main(void)
{
	char		prefix[PATH_MAX];
	pglite_database db = NULL;
	pglite_connection conn = NULL;
	pglite_result result = NULL;
	char	   *error = NULL;
	struct sigaction cur;

	install_host_handlers();

	/* 1. Host handlers work before open. */
	raise(SIGUSR1);
	tu_assert(usr1_count == 1, "host SIGUSR1 before open");

	tu_assert(tu_ensure_dynshmem_dir() == 0, "ensure /tmp/pglite");
	tu_assert(tu_make_temp_prefix(prefix, sizeof(prefix), "signals") == 0,
			  "mkdtemp prefix");
	tu_assert(tu_prepare_prefix(prefix, tu_dist_dir()) == 0, "prepare prefix");

	tu_assert(pglite_open(prefix, &db) == PGLITE_SUCCESS, "pglite_open");
	tu_assert(pglite_connect(db, &conn) == PGLITE_SUCCESS, "pglite_connect");

	/*
	 * 2. While open, the backend owns SIGUSR1/SIGHUP.  Raising them must not
	 * reach the host handler, and the process must survive (the backend's
	 * handlers treat them as no-op-ish flag sets).
	 */
	raise(SIGUSR1);
	raise(SIGHUP);
	tu_assert(usr1_count == 1, "backend owns SIGUSR1 while open");
	tu_assert(hup_count == 0, "backend owns SIGHUP while open");

	(void) sigaction(SIGUSR1, NULL, &cur);
	tu_assert(cur.sa_handler != host_handler && cur.sa_handler != SIG_DFL,
			  "SIGUSR1 handler is the backend's");

	/* 3. The database works with the backend owning signals. */
	tu_assert(pglite_query_ex(conn, "SELECT 1;", &result, &error) ==
			  PGLITE_SUCCESS, "query while backend owns signals");
	tu_assert(result != NULL &&
			  strcmp(pglite_value_text(result, 0, 0), "1") == 0,
			  "value while backend owns signals");
	pglite_destroy_result(&result);

	/* The embedded cancel path must not depend on host SIGINT. */
	tu_assert(pglite_cancel(conn) == PGLITE_ERROR, "idle cancel rejected");

	pglite_disconnect(&conn);

	/*
	 * Logical close keeps the backend resident, so the backend still owns
	 * SIGUSR1.
	 */
	pglite_close(&db);
	tu_assert(db == NULL, "pglite_close");
	raise(SIGUSR1);
	tu_assert(usr1_count == 1, "backend still owns SIGUSR1 after logical close");

	/* 4. Reopen and shut down for real: host handlers must come back. */
	tu_assert(pglite_open(prefix, &db) == PGLITE_SUCCESS, "reopen");
	tu_assert(pglite_shutdown(&db) == PGLITE_SUCCESS, "pglite_shutdown");

	raise(SIGUSR1);
	tu_assert(usr1_count == 2, "host SIGUSR1 restored after shutdown");
	raise(SIGHUP);
	tu_assert(hup_count == 1, "host SIGHUP restored after shutdown");

	tu_rm_rf(prefix);
	return 0;
}
