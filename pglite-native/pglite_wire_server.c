/*
 * pglite_wire_server.c - run an embedded database as a wire-protocol server.
 *
 * Usage: pglite-wire <prefix> <socket_path>
 *
 * Opens (creating if needed) the embedded database at <prefix>, serves the
 * standard PostgreSQL wire protocol on the Unix socket at <socket_path>
 * (clients use: psql "host=<dir> port=<port> user=postgres dbname=postgres"),
 * prints "READY <socket_path>" to stdout, and serves until SIGTERM/SIGINT,
 * then shuts down cleanly.
 *
 * This is the bridge that lets stock PostgreSQL client tooling (psql,
 * pg_regress, libpq programs) run against the embedded engine.
 */

#include <pglite.h>

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;

static void
on_stop(int sig)
{
	(void) sig;
	g_stop = 1;
}

int
main(int argc, char **argv)
{
	pglite_database		db = NULL;
	pglite_connection	conn = NULL;
	char			   *error = NULL;
	struct sigaction	sa;

	if (argc != 3)
	{
		fprintf(stderr, "usage: %s <prefix> <socket_path>\n", argv[0]);
		return 2;
	}

	if (pglite_open(argv[1], &db) != PGLITE_SUCCESS)
	{
		fprintf(stderr, "pglite_open failed\n");
		return 1;
	}
	if (pglite_connect(db, &conn) != PGLITE_SUCCESS)
	{
		fprintf(stderr, "pglite_connect failed\n");
		pglite_close(&db);
		return 1;
	}
	if (pglite_wire_start(conn, argv[2], &error) != PGLITE_SUCCESS)
	{
		fprintf(stderr, "pglite_wire_start failed: %s\n",
				error != NULL ? error : "?");
		pglite_free_error(error);
		pglite_disconnect(&conn);
		pglite_close(&db);
		return 1;
	}

	/*
	 * Install stop handlers AFTER open: while a database is open the
	 * backend owns the PG signal set (including SIGTERM); as a dedicated
	 * server process we deliberately take SIGTERM/SIGINT back so that
	 * "kill <pid>" triggers a clean wire_stop + shutdown.
	 */
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_stop;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);

	printf("READY %s\n", argv[2]);
	fflush(stdout);

	while (!g_stop)
		usleep(100 * 1000);

	pglite_wire_stop(conn);
	pglite_disconnect(&conn);
	if (pglite_shutdown(&db) != PGLITE_SUCCESS)
	{
		fprintf(stderr, "pglite_shutdown failed\n");
		return 1;
	}
	return 0;
}
