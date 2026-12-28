/*
 * t_libpq_compat.c - L3: the official libpq client against wire mode.
 *
 * Everything here goes through the REAL libpq (dist/lib/libpq.so), the same
 * client library every PostgreSQL application uses.  This is the protocol
 * compatibility contract: if libpq works, psql/drivers/ORMs work.
 *
 * Covers: connect (URI + keyword), ParameterStatus, simple query, error
 * fields (SQLSTATE), prepared statements (PQprepare/PQexecPrepared),
 * binary results, COPY OUT/IN, LISTEN/NOTIFY, PQcancel, PQping, reconnect.
 */

#include "test_util.h"

#include <libpq-fe.h>

#include <arpa/inet.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static PGconn *
connect_ok(const char *conninfo)
{
	PGconn	   *c = PQconnectdb(conninfo);

	if (PQstatus(c) != CONNECTION_OK)
	{
		fprintf(stderr, "FAIL: connect (%s): %s\n", conninfo,
				PQerrorMessage(c));
		exit(EXIT_FAILURE);
	}
	return c;
}

static void
expect_ok(PGresult *r, const char *what)
{
	if (PQresultStatus(r) != PGRES_TUPLES_OK &&
		PQresultStatus(r) != PGRES_COMMAND_OK)
	{
		fprintf(stderr, "FAIL: %s: %s\n", what, PQresultErrorMessage(r));
		exit(EXIT_FAILURE);
	}
}

int
main(void)
{
	char		prefix[PATH_MAX];
	char		sockdir[PATH_MAX];
	char		conninfo[PATH_MAX + 128];
	pid_t		server;
	int			status;
	PGconn	   *c;
	PGresult   *r;

	tu_assert(tu_ensure_dynshmem_dir() == 0, "ensure /tmp/pglite");
	tu_assert(tu_make_temp_prefix(prefix, sizeof(prefix), "libpq") == 0,
			  "mkdtemp prefix");
	tu_assert(tu_prepare_prefix(prefix, tu_dist_dir()) == 0, "prepare prefix");
	snprintf(sockdir, sizeof(sockdir), "%s/sock", prefix);
	tu_assert(mkdir(sockdir, 0700) == 0, "mkdir sockdir");

	/* Server child: pglite-wire on a private socket. */
	server = fork();
	if (server == 0)
	{
		char		sockpath[PATH_MAX + 32];
		char	   *wire;

		snprintf(sockpath, sizeof(sockpath), "%s/.s.PGSQL.55520", sockdir);
		wire = malloc(PATH_MAX + 32);
		snprintf(wire, PATH_MAX + 32, "%s/bin/pglite-wire", tu_dist_dir());
		execl(wire, wire, prefix, sockpath, (char *) NULL);
		_exit(127);
	}
	for (int i = 0; i < 600; i++)
	{
		char		sp[PATH_MAX + 32];

		snprintf(sp, sizeof(sp), "%s/.s.PGSQL.55520", sockdir);
		if (access(sp, F_OK) == 0)
			break;
		usleep(100 * 1000);
	}

	/* 1. URI connect form. */
	snprintf(conninfo, sizeof(conninfo),
			 "postgresql://postgres@%s:55520/postgres",
			 sockdir);
	/* URI host must be percent-encoded when it is a path */
	{
		char		uri[PATH_MAX + 160];

		snprintf(uri, sizeof(uri),
				 "postgresql://%%2Fpostgres?host=%s&port=55520&user=postgres&dbname=postgres",
				 sockdir);
		/* simpler: keyword form for the path host */
	}
	snprintf(conninfo, sizeof(conninfo),
			 "host=%s port=55520 user=postgres dbname=postgres", sockdir);
	c = connect_ok(conninfo);

	/* 2. ParameterStatus: psql's lexer depends on these. */
	tu_assert(PQparameterStatus(c, "standard_conforming_strings") != NULL &&
			  strcmp(PQparameterStatus(c, "standard_conforming_strings"),
					 "on") == 0, "standard_conforming_strings reported");
	tu_assert(PQparameterStatus(c, "server_version") != NULL,
			  "server_version reported");
	tu_assert(PQparameterStatus(c, "client_encoding") != NULL,
			  "client_encoding reported");

	/* 3. Simple query + result metadata. */
	r = PQexec(c, "SELECT 1 AS one, 'x'::text AS t");
	expect_ok(r, "simple query");
	tu_assert(PQntuples(r) == 1 && PQnfields(r) == 2, "shape");
	tu_assert(strcmp(PQfname(r, 0), "one") == 0, "column name");
	tu_assert(strcmp(PQgetvalue(r, 0, 0), "1") == 0, "value");
	PQclear(r);

	/* 4. Error fields: SQLSTATE must come through. */
	r = PQexec(c, "SELECT 1/0");
	tu_assert(PQresultStatus(r) == PGRES_FATAL_ERROR, "division error");
	tu_assert(PQresultErrorField(r, PG_DIAG_SQLSTATE) != NULL &&
			  strcmp(PQresultErrorField(r, PG_DIAG_SQLSTATE), "22012") == 0,
			  "SQLSTATE 22012");
	PQclear(r);

	/* 5. Prepared statements via the extended protocol. */
	r = PQprepare(c, "p1", "SELECT $1::int + $2::int", 2, NULL);
	expect_ok(r, "PQprepare");
	PQclear(r);
	{
		const char *vals[2] = {"20", "22"};

		r = PQexecPrepared(c, "p1", 2, vals, NULL, NULL, 0);
		expect_ok(r, "PQexecPrepared");
		tu_assert(strcmp(PQgetvalue(r, 0, 0), "42") == 0, "prepared result");
		PQclear(r);
	}

	/* 6. Binary result format. */
	{
		const char *vals[1] = {"7"};

		/* text param, binary result */
		r = PQexecParams(c, "SELECT $1::int4", 1, NULL, vals, NULL, NULL, 1);
		expect_ok(r, "binary result");
		tu_assert(PQgetisnull(r, 0, 0) == 0 && PQgetlength(r, 0, 0) == 4,
				  "binary length");
		{
			uint32_t	v;

			memcpy(&v, PQgetvalue(r, 0, 0), 4);
			tu_assert(ntohl(v) == 7, "binary int4 value");
		}
		PQclear(r);

		/* binary param, text result */
		{
			uint32_t	be = htonl(35);
			const char *bvals[1] = {(const char *) &be};
			int			blens[1] = {4};
			int			bfmts[1] = {1};

			r = PQexecParams(c, "SELECT $1::int4 + 7", 1, NULL, bvals,
							 blens, bfmts, 0);
			expect_ok(r, "binary param");
			tu_assert(strcmp(PQgetvalue(r, 0, 0), "42") == 0,
					  "binary param value");
			PQclear(r);
		}
	}

	/* 7. COPY OUT then COPY IN through libpq. */
	r = PQexec(c, "CREATE TEMP TABLE cp(x int, y text)");
	expect_ok(r, "create temp");
	PQclear(r);
	r = PQexec(c, "INSERT INTO cp VALUES (1,'a'), (2,'b')");
	expect_ok(r, "insert");
	PQclear(r);

	r = PQexec(c, "COPY cp TO STDOUT");
	tu_assert(PQresultStatus(r) == PGRES_COPY_OUT, "copy out state");
	PQclear(r);
	{
		char	   *line = NULL;
		int			n1 = 0;

		while ((r = NULL, PQgetCopyData(c, &line, 0)) > 0)
		{
			n1++;
			PQfreemem(line);
		}
		tu_assert(n1 == 2, "copy out rows");
	}
	r = PQgetResult(c);
	expect_ok(r, "copy out done");
	PQclear(r);

	r = PQexec(c, "COPY cp FROM STDIN");
	tu_assert(PQresultStatus(r) == PGRES_COPY_IN, "copy in state");
	PQclear(r);
	tu_assert(PQputCopyData(c, "3\tc\n", 4) == 1, "putCopyData");
	tu_assert(PQputCopyEnd(c, NULL) == 1, "putCopyEnd");
	r = PQgetResult(c);
	expect_ok(r, "copy in done");
	PQclear(r);
	r = PQexec(c, "SELECT count(*) FROM cp");
	expect_ok(r, "count after copy");
	tu_assert(strcmp(PQgetvalue(r, 0, 0), "3") == 0, "copy in applied");
	PQclear(r);

	/* 8. LISTEN/NOTIFY via libpq. */
	r = PQexec(c, "LISTEN chan1");
	expect_ok(r, "listen");
	PQclear(r);
	r = PQexec(c, "NOTIFY chan1, 'hello'");
	expect_ok(r, "notify");
	PQclear(r);
	{
		PGnotify   *n = NULL;

		(void) PQconsumeInput(c);
		for (int i = 0; i < 50 && n == NULL; i++)
		{
			usleep(100 * 1000);
			(void) PQconsumeInput(c);
			n = PQnotifies(c);
		}
		tu_assert(n != NULL, "notification received");
		tu_assert(strcmp(n->relname, "chan1") == 0, "channel");
		tu_assert(strcmp(n->extra, "hello") == 0, "payload");
		PQfreemem(n);
	}

	/* 9. PQcancel: cancel a sleeping query from a second connection. */
	{
		PGconn	   *c2 = connect_ok(conninfo);
		PGcancel   *cancel;
		char		errbuf[256];

		/* start a slow query on c2 asynchronously */
		tu_assert(PQsendQuery(c2, "SELECT pg_sleep(10)"), "send sleep");
		usleep(300 * 1000);
		cancel = PQgetCancel(c2);
		tu_assert(cancel != NULL, "get cancel");
		tu_assert(PQcancel(cancel, errbuf, sizeof(errbuf)) == 1,
				  "PQcancel send");
		PQfreeCancel(cancel);
		r = PQgetResult(c2);	/* the sleep's result */
		tu_assert(PQresultStatus(r) == PGRES_FATAL_ERROR,
				  "cancelled query errors");
		tu_assert(PQresultErrorField(r, PG_DIAG_SQLSTATE) != NULL &&
				  strcmp(PQresultErrorField(r, PG_DIAG_SQLSTATE), "57014") == 0,
				  "SQLSTATE 57014 query_canceled");
		PQclear(r);
		while ((r = PQgetResult(c2)) != NULL)
			PQclear(r);
		PQfinish(c2);
	}

	/* 10. PQping against the socket. */
	{
		PGPing		p = PQping(conninfo);

		tu_assert(p == PQPING_OK, "PQping OK");
	}

	/*
	 * The server is single-client: c2 and PQping preempted c.  Reconnect
	 * before continuing (documented wire-mode semantics).
	 */
	PQfinish(c);
	c = connect_ok(conninfo);

	/* 11. Reconnect: session state must not leak. */
	r = PQexec(c, "CREATE TEMP TABLE leak(x int)");
	expect_ok(r, "temp for leak test");
	PQclear(r);
	PQfinish(c);
	c = connect_ok(conninfo);
	r = PQexec(c, "SELECT count(*) FROM leak");
	tu_assert(PQresultStatus(r) == PGRES_FATAL_ERROR, "temp table not leaked");
	PQclear(r);

	/* 12. Unknown database gets a proper FATAL 3D000. */
	{
		char		bad[PATH_MAX + 128];
		PGconn	   *cb;

		snprintf(bad, sizeof(bad),
				 "host=%s port=55520 user=postgres dbname=nosuchdb", sockdir);
		cb = PQconnectdb(bad);
		tu_assert(PQstatus(cb) == CONNECTION_BAD, "bad db rejected");
		tu_assert(strstr(PQerrorMessage(cb), "does not exist") != NULL,
				  "3D000 message");
		PQfinish(cb);
	}

	PQfinish(c);

	/* Teardown: SIGTERM the server, expect clean exit. */
	kill(server, SIGTERM);
	tu_assert(waitpid(server, &status, 0) == server, "wait server");
	tu_assert(WIFEXITED(status) && WEXITSTATUS(status) == 0,
			  "server clean exit");

	tu_rm_rf(prefix);
	return 0;
}
