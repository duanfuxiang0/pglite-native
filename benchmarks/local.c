/*
 * Run the same SQL, text binds, transaction boundaries and
 * scalar result checks through two public C APIs. One engine per process.
 */
#define _POSIX_C_SOURCE 200809L
#include <pglite.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define COUNT 5000
#define GROUP 100
#define SCANS 100

static pglite_database db;
static pglite_connection conn;
static sqlite3 *sqlite;
static int use_pg;
static int reuse;
static pglite_statement pg_stmt;
static sqlite3_stmt *sqlite_stmt;

static void
fail(const char *reason)
{
	fprintf(stderr, "benchmark failed: %s\n", reason ? reason : "no details");
	exit(1);
}

static double
now_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		fail("clock_gettime");
	return ts.tv_sec * 1000.0 + ts.tv_nsec / 1000000.0;
}

/* The reuse measurements time the steady state, excluding preparation. */
static void
prepare(const char *sql)
{
	if (!reuse)
		return;
	if (use_pg)
	{
		if (pglite_prepare(conn, NULL, sql, &pg_stmt) != PGLITE_SUCCESS)
			fail(pglite_error_message(conn));
	}
	else if (sqlite3_prepare_v2(sqlite, sql, -1, &sqlite_stmt, NULL) != SQLITE_OK)
		fail(sqlite3_errmsg(sqlite));
}

static void
finish(void)
{
	if (pg_stmt)
		pglite_statement_close(&pg_stmt);
	if (sqlite_stmt && sqlite3_finalize(sqlite_stmt) != SQLITE_OK)
		fail(sqlite3_errmsg(sqlite));
	sqlite_stmt = NULL;
}

static void
run(const char *sql, const char *const *args, int count, const char *expected)
{
	if (use_pg)
	{
		char	   *message = NULL;
		pglite_result r = NULL;

		pglite_state rc = pg_stmt && !sql
			? pglite_execute_prepared(pg_stmt, args, count, &r)
			: pglite_query_params(conn, sql, args, count, &r, &message);
		if (rc != PGLITE_SUCCESS)
			fail(message ? message : pglite_error_message(conn));
		if (expected && (pglite_result_row_count(r) != 1 ||
						 !pglite_value_text(r, 0, 0) ||
						 strcmp(pglite_value_text(r, 0, 0), expected)))
			fail(sql ? sql : "prepared result mismatch");
		pglite_destroy_result(&r);
	}
	else
	{
		sqlite3_stmt *stmt = sql ? NULL : sqlite_stmt;
		int			rc;

		if (!stmt && sqlite3_prepare_v2(sqlite, sql, -1, &stmt, NULL) != SQLITE_OK)
			fail(sqlite3_errmsg(sqlite));
		for (int i = 0; i < count; ++i)
			if (sqlite3_bind_text(stmt, i + 1, args[i], -1, SQLITE_STATIC) != SQLITE_OK)
				fail(sqlite3_errmsg(sqlite));
		rc = sqlite3_step(stmt);
		if (expected)
		{
			if (rc != SQLITE_ROW || !sqlite3_column_text(stmt, 0) ||
				strcmp((const char *) sqlite3_column_text(stmt, 0), expected))
				fail(sql ? sql : "prepared result mismatch");
			rc = sqlite3_step(stmt);
		}
		if (rc != SQLITE_DONE ||
			(sql ? sqlite3_finalize(stmt) : sqlite3_reset(stmt)) != SQLITE_OK)
			fail(sqlite3_errmsg(sqlite));
	}
}

static double
insert_rows(const char *const *args, int group)
{
	char		sql[2048] = "INSERT INTO items(id) VALUES ";
	size_t		used = strlen(sql);
	double		start;

	for (int i = 0; i < group; ++i)
		used += snprintf(sql + used, sizeof(sql) - used, "%s($%d)", i ? "," : "", i + 1);
	prepare(sql);
	start = now_ms();
	run("BEGIN", NULL, 0, NULL);
	for (int i = 0; i < COUNT; i += group)
		run(reuse ? NULL : sql, args + i, group, NULL);
	run("COMMIT", NULL, 0, NULL);
	double elapsed = now_ms() - start;
	finish();
	run("SELECT sum(id) FROM items", NULL, 0, "12497500");
	return elapsed;
}

int
main(int argc, char **argv)
{
	static char values[COUNT][16];
	static const char *args[COUNT];
	double		start;
	double		open_ms;

	if (argc != 5)
		fail("usage: bench pg|sqlite PATH fresh|reopen parse|reuse");
	reuse = !strcmp(argv[4], "reuse");
	use_pg = !strcmp(argv[1], "pg");
	start = now_ms();
	if (use_pg)
	{
		if (pglite_open(argv[2], &db) || pglite_connect(db, &conn))
			fail("opening pglite");
	}
	else
	{
		if (sqlite3_open(argv[2], &sqlite) != SQLITE_OK)
			fail("opening sqlite");
		run("PRAGMA journal_mode=WAL", NULL, 0, "wal");
		run("PRAGMA synchronous=FULL", NULL, 0, NULL);
	}
	run("SELECT 1", NULL, 0, "1");
	open_ms = now_ms() - start;
	if (use_pg)
	{
		run("SHOW fsync", NULL, 0, "on");
		run("SHOW synchronous_commit", NULL, 0, "on");
	}
	else
		run("PRAGMA synchronous", NULL, 0, "2");

	if (!strcmp(argv[3], "fresh"))
	{
		double		single_ms;
		double		group_ms;
		double		lookup_ms;
		double		scan_ms;

		for (int i = 0; i < COUNT; ++i)
		{
			snprintf(values[i], sizeof(values[i]), "%d", i);
			args[i] = values[i];
		}
		run("CREATE TABLE items(id INTEGER PRIMARY KEY)", NULL, 0, NULL);
		single_ms = insert_rows(args, 1);
		run("DROP TABLE items", NULL, 0, NULL);
		run("CREATE TABLE items(id INTEGER PRIMARY KEY)", NULL, 0, NULL);
		group_ms = insert_rows(args, GROUP);
		run("ANALYZE items", NULL, 0, NULL);
		const char *lookup = "SELECT id FROM items WHERE id=$1";
		const char *scan = "SELECT sum(id) FROM items";
		prepare(lookup);
		start = now_ms();
		for (int i = 0; i < COUNT; ++i)
		{
			int			idx = (i * 7919) % COUNT;

			run(reuse ? NULL : lookup, args + idx, 1, args[idx]);
		}
		lookup_ms = now_ms() - start;
		finish();
		prepare(scan);
		start = now_ms();
		for (int i = 0; i < SCANS; ++i)
			run(reuse ? NULL : scan, NULL, 0, "12497500");
		scan_ms = now_ms() - start;
		finish();
		printf("{\"open_ms\":%.5f,\"insert_ms\":%.5f,\"batch_ms\":%.5f,"
			   "\"lookup_us\":%.5f,\"sum_us\":%.5f}\n",
			   open_ms, single_ms, group_ms, lookup_ms * 1000 / COUNT,
			   scan_ms * 1000 / SCANS);
	}
	else
	{
		run("SELECT sum(id) FROM items", NULL, 0, "12497500");
		printf("{\"reopen_ms\":%.5f}\n", open_ms);
	}
	if (use_pg)
	{
		pglite_disconnect(&conn);
		if (pglite_shutdown(&db))
			fail("shutdown");
	}
	else if (sqlite3_close(sqlite) != SQLITE_OK)
		fail("sqlite close");
	return 0;
}
