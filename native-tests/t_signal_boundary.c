/* Host signal handlers and the host timer must remain usable while open. */
#include "test_util.h"
#include "pglite.h"

#include <signal.h>
#include <string.h>
#include <sys/time.h>

static volatile sig_atomic_t deliveries;

static void
host_handler(int signo)
{
	(void) signo;
	deliveries++;
}

static void
check_handlers(void)
{
	const int signals[] = {SIGUSR1, SIGUSR2, SIGHUP, SIGINT, SIGTERM,
		SIGPIPE, SIGALRM, SIGURG, SIGFPE, SIGQUIT, SIGCHLD};
	struct sigaction cur;

	for (size_t i = 0; i < sizeof(signals) / sizeof(*signals); ++i)
	{
		tu_assert(sigaction(signals[i], NULL, &cur) == 0, "read signal");
		tu_assert(cur.sa_handler == host_handler, "host signal handler preserved");
	}
}

int
main(void)
{
	const int signals[] = {SIGUSR1, SIGUSR2, SIGHUP, SIGINT, SIGTERM,
		SIGPIPE, SIGALRM, SIGURG, SIGFPE, SIGQUIT, SIGCHLD};
	struct sigaction act = {0};
	struct itimerval timer = {0};
	char		prefix[PATH_MAX];
	pglite_database db = NULL;
	pglite_connection conn = NULL;
	sig_atomic_t before;

	act.sa_handler = host_handler;
	sigemptyset(&act.sa_mask);
	for (size_t i = 0; i < sizeof(signals) / sizeof(*signals); ++i)
		tu_assert(sigaction(signals[i], &act, NULL) == 0, "install handler");
	tu_assert(tu_make_temp_prefix(prefix, sizeof(prefix), "signals") == 0, "prefix");
	tu_assert(pglite_open(prefix, &db) == PGLITE_SUCCESS, "open");
	tu_assert(pglite_connect(db, &conn) == PGLITE_SUCCESS, "connect");
	check_handlers();
	before = deliveries;
	raise(SIGUSR1);
	raise(SIGHUP);
	tu_assert(deliveries == before + 2, "host can receive its signals");

	timer.it_value.tv_sec = 60;
	tu_assert(setitimer(ITIMER_REAL, &timer, NULL) == 0, "set host timer");
	tu_assert(pglite_query(conn, "SET statement_timeout = '40ms'", NULL) == PGLITE_SUCCESS, "set timeout");
	tu_assert(pglite_query(conn, "SELECT pg_sleep(1)", NULL) == PGLITE_ERROR, "sleep timeout");
	tu_assert(strcmp(pglite_error_sqlstate(conn), "57014") == 0, "sleep timeout SQLSTATE");
	tu_assert(pglite_query(conn, "SELECT sum(i) FROM generate_series(1, 10000000) i", NULL)
			  == PGLITE_ERROR, "CPU timeout");
	tu_assert(strcmp(pglite_error_sqlstate(conn), "57014") == 0, "CPU timeout SQLSTATE");
	tu_assert(getitimer(ITIMER_REAL, &timer) == 0 && timer.it_value.tv_sec > 30,
			  "statement timeout did not consume the host timer");
	tu_assert(pglite_query(conn, "SELECT 1", NULL) == PGLITE_SUCCESS, "query after timeout");
	tu_assert(pglite_cancel(conn) == PGLITE_ERROR, "idle cancel rejected");
	pglite_disconnect(&conn);
	pglite_close(&db);
	check_handlers();
	tu_assert(pglite_open(prefix, &db) == PGLITE_SUCCESS, "reopen");
	tu_assert(pglite_shutdown(&db) == PGLITE_SUCCESS, "shutdown");
	check_handlers();
	tu_rm_rf(prefix);
	return 0;
}
