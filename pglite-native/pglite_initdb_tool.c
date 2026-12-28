/*
 * pglite_initdb_tool.c - out-of-process initdb helper.
 *
 * Bootstrap and the post-bootstrap single-user feed must run in separate
 * processes, exactly like stock initdb: bootstrap leaves backend-local state
 * that makes the feed's REVOKE/CREATE VIEW statements fail if replayed in the
 * same process.
 *
 * Modes:
 *   pglite-initdb --initdb <prefix> <dbname>
 *       Run the bootstrap feed, then re-exec itself to consume the
 *       post-bootstrap single-user feed in a fresh process.
 *
 *   pglite-initdb --single-feed <prefix> <dbname> <feed-file>
 *       Start a fresh single-user backend and execute the feed.  Exits when
 *       the feed is done.
 *
 * This program is deliberately tiny; all PostgreSQL logic stays in
 * libpglite.so.
 */

#include "pglite-native.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

static int
run_single_feed(const char *prefix, const char *dbname, const char *feed)
{
	int rc;

	/*
	 * Feed mode must be set before startup: it keeps
	 * IsPostmasterEnvironment=false through the whole boot so that the
	 * post-bootstrap feed allocates system views/functions in the reserved
	 * initdb OID range (< FirstNormalObjectId), like stock initdb.  It also
	 * keeps pg_stop_making_pinned_objects() legal.
	 */
	pgl_native_set_initdb_feed_mode(true);

	if (pgl_native_startup(prefix, dbname) != 0)
		return 1;

	rc = pgl_run_sql_file(feed, dbname, "postgres");

	/* Persist the post-bootstrap catalog changes (views, ACLs, functions). */
	pgl_native_prepare_shutdown();

	/*
	 * Skip libc/PG atexit handlers: shutdown already ran, and running the
	 * PG exit callbacks a second time double-frees backend state.
	 */
	_exit(rc == 0 ? 0 : 1);
}

static int
run_initdb(const char *self, const char *prefix, const char *dbname)
{
	const char *feed;

	if (pgl_native_startup(prefix, dbname) != 0)
		return 1;

	if (pgl_native_initdb_if_needed() < 0)
		return 1;

	/*
	 * Bootstrap keeps dirty catalog pages in shared memory.  Flush them and
	 * write a shutdown checkpoint before the fresh single-feed process reads
	 * the cluster.
	 */
	pgl_native_prepare_shutdown();

	feed = pgl_native_initdb_feed_path();
	if (feed == NULL || feed[0] == '\0')
		return 1;


	execl(self, self, "--single-feed", prefix, dbname, feed, (char *) NULL);
	return 1;
}

int
main(int argc, char **argv)
{
	if (argc == 4 && strcmp(argv[1], "--initdb") == 0)
		{
			char *self = realpath(argv[0], NULL);
			if (self == NULL)
				return 1;
			if (!getenv("PGLITE_DEBUG"))
				(void) freopen("/dev/null", "w", stdout);
			return run_initdb(self, argv[2], argv[3]);
		}

	if (argc == 5 && strcmp(argv[1], "--single-feed") == 0)
		return run_single_feed(argv[2], argv[3], argv[4]);

	fprintf(stderr,
			"usage: %s --initdb <prefix> <dbname>\n",
			argv[0]);
	return 2;
}
