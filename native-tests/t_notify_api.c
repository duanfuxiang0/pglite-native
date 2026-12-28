/*
 * t_notify_api.c - LISTEN/NOTIFY delivery on the same session.
 */

#include "test_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pglite.h"

typedef struct NotifyState
{
	int			calls;
	char		channel[64];
	char		payload[64];
} NotifyState;

static void
on_notify(void *arg, const char *channel, const char *payload)
{
	NotifyState *st = (NotifyState *) arg;

	st->calls++;
	snprintf(st->channel, sizeof(st->channel), "%s", channel);
	snprintf(st->payload, sizeof(st->payload), "%s", payload);
}

static void
run_sql(pglite_connection conn, const char *sql)
{
	char	   *error = NULL;

	tu_assert(pglite_exec(conn, sql, NULL, NULL, &error) == PGLITE_SUCCESS,
			  "exec SQL");
	if (error)
		pglite_free_error(error);
}

int
main(void)
{
	char		prefix[PATH_MAX];
	pglite_database db = NULL;
	pglite_connection conn = NULL;
	NotifyState	st;

	tu_assert(tu_ensure_dynshmem_dir() == 0, "ensure /tmp/pglite");
	tu_assert(tu_make_temp_prefix(prefix, sizeof(prefix), "notify") == 0,
			  "mkdtemp prefix");
	tu_assert(tu_prepare_prefix(prefix, tu_dist_dir()) == 0, "prepare prefix");
	tu_assert(pglite_open(prefix, &db) == PGLITE_SUCCESS, "pglite_open");
	tu_assert(pglite_connect(db, &conn) == PGLITE_SUCCESS, "pglite_connect");

	memset(&st, 0, sizeof(st));
	tu_assert(pglite_notify_listen(conn, "chan1", on_notify, &st, NULL) ==
			  PGLITE_SUCCESS, "listen chan1");

	/* NOTIFY is delivered between commands and drained after the next query. */
	run_sql(conn, "NOTIFY chan1, 'hello';");
	tu_assert(st.calls == 1, "notify callback called");
	tu_assert(strcmp(st.channel, "chan1") == 0, "notify channel");
	tu_assert(strcmp(st.payload, "hello") == 0, "notify payload");

	/* Quoted channel with mixed case. */
	NotifyState	mixed;

	memset(&mixed, 0, sizeof(mixed));
	tu_assert(pglite_notify_listen(conn, "Mixed_Case", on_notify, &mixed, NULL) ==
			  PGLITE_SUCCESS, "listen mixed case");
	run_sql(conn, "NOTIFY \"Mixed_Case\", 'x';");
	tu_assert(mixed.calls == 1, "mixed notify callback");
	tu_assert(strcmp(mixed.channel, "Mixed_Case") == 0, "mixed channel");
	tu_assert(strcmp(mixed.payload, "x") == 0, "mixed payload");
	tu_assert(pglite_notify_poll(conn, NULL, NULL) == 0,
			  "mixed notify already drained");
	tu_assert(pglite_notify_poll(conn, NULL, NULL) == 0, "poll drains");

	/* UNLISTEN stops delivery. */
	tu_assert(pglite_notify_unlisten(conn, "Mixed_Case", NULL) ==
			  PGLITE_SUCCESS, "unlisten mixed case");
	run_sql(conn, "NOTIFY \"Mixed_Case\", 'ignored';");
	tu_assert(mixed.calls == 1, "unlistened notify ignored");
	tu_assert(pglite_notify_poll(conn, NULL, NULL) == 0, "no more notifications");

	/* A manual channel must coexist with another channel's callback. */
	tu_assert(pglite_notify_listen(conn, "manual", NULL, NULL, NULL) ==
			  PGLITE_SUCCESS, "manual listen");
	run_sql(conn, "NOTIFY manual, 'queued'; NOTIFY chan1, 'again';");
	tu_assert(st.calls == 2 && strcmp(st.payload, "again") == 0,
			  "unlisten and manual listen leave chan1 subscribed");
	tu_assert(pglite_notify_poll(conn, on_notify, &mixed) == 1,
			  "manual notification still queued");
	tu_assert(mixed.calls == 2 && strcmp(mixed.channel, "manual") == 0 &&
			  strcmp(mixed.payload, "queued") == 0, "manual payload");
	run_sql(conn, "NOTIFY manual, 'old';");
	pglite_disconnect(&conn);
	tu_assert(pglite_connect(db, &conn) == PGLITE_SUCCESS, "reconnect");
	tu_assert(pglite_notify_poll(conn, on_notify, &mixed) == 0, "no stale events");

	/* Bad channel name is API misuse. */
	tu_assert(pglite_notify_listen(conn, "", NULL, NULL, NULL) ==
			  PGLITE_ERROR, "empty channel rejected");

	pglite_disconnect(&conn);
	tu_assert(pglite_shutdown(&db) == PGLITE_SUCCESS, "shutdown before cleanup");
	tu_rm_rf(prefix);
	return 0;
}
