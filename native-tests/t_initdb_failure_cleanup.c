/*
 * t_initdb_failure_cleanup.c - a failed initdb must not leave a partial
 * cluster behind, and a retry after fixing the cause must succeed.
 */

#include "test_util.h"

#include <stdlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "pglite.h"

int
main(void)
{
	char		prefix[PATH_MAX];
	char		base[PATH_MAX + 16];
	pglite_database db = NULL;
	struct stat st;

	tu_assert(tu_ensure_dynshmem_dir() == 0, "ensure /tmp/pglite");
	tu_assert(tu_make_temp_prefix(prefix, sizeof(prefix), "initdbfail") == 0,
			  "mkdtemp prefix");
	tu_assert(tu_prepare_prefix(prefix, tu_dist_dir()) == 0, "prepare prefix");

	snprintf(base, sizeof(base), "%s/base", prefix);

	/* A missing helper must fail closed, never fall back to an incomplete
	 * in-process initialization or execute a binary in the data directory. */
	tu_assert(setenv("PGLITE_INITDB_HELPER", "/nonexistent/pglite-initdb", 1) == 0,
			  "set missing helper");
	tu_assert(pglite_open(prefix, &db) == PGLITE_ERROR,
			  "open fails without helper");
	tu_assert(db == NULL, "no handle on failure");

	/* The partial cluster must have been removed. */
	tu_assert(stat(base, &st) != 0, "partial base/ removed after failure");

	tu_assert(unsetenv("PGLITE_INITDB_HELPER") == 0, "restore helper");
	tu_assert(pglite_open(prefix, &db) == PGLITE_SUCCESS, "retry succeeds");
	{
		pglite_connection conn = NULL;
		pglite_result result = NULL;

		tu_assert(pglite_connect(db, &conn) == PGLITE_SUCCESS, "connect");
		tu_assert(pglite_query_ex(conn, "SELECT 1;", &result, NULL) ==
				  PGLITE_SUCCESS, "query");
		pglite_destroy_result(&result);
		pglite_disconnect(&conn);
	}
	tu_assert(pglite_shutdown(&db) == PGLITE_SUCCESS, "shutdown before cleanup");

	tu_rm_rf(prefix);
	return 0;
}
