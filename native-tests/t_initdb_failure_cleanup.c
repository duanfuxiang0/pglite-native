/*
 * t_initdb_failure_cleanup.c - a failed initdb must not leave a partial
 * cluster behind, and a retry after fixing the cause must succeed.
 */

#include "test_util.h"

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
	char		bki[PATH_MAX + 32];
	char		bki_bak[PATH_MAX + 40];
	char		base[PATH_MAX + 16];
	pglite_database db = NULL;
	struct stat st;

	tu_assert(tu_ensure_dynshmem_dir() == 0, "ensure /tmp/pglite");
	tu_assert(tu_make_temp_prefix(prefix, sizeof(prefix), "initdbfail") == 0,
			  "mkdtemp prefix");
	tu_assert(tu_prepare_prefix(prefix, tu_dist_dir()) == 0, "prepare prefix");

	snprintf(bki, sizeof(bki), "%s/share/postgres.bki", prefix);
	snprintf(bki_bak, sizeof(bki_bak), "%s.bak", bki);
	snprintf(base, sizeof(base), "%s/base", prefix);

	/* Break initdb by hiding postgres.bki. */
	{
		char		cmd[PATH_MAX * 3];

		snprintf(cmd, sizeof(cmd), "mv \"%s\" \"%s\"", bki, bki_bak);
		tu_assert(system(cmd) == 0, "hide postgres.bki");
	}

	tu_assert(pglite_open(prefix, &db) == PGLITE_ERROR,
			  "open fails with broken share");
	tu_assert(db == NULL, "no handle on failure");

	/* The partial cluster must have been removed. */
	tu_assert(stat(base, &st) != 0, "partial base/ removed after failure");

	/* Restore and retry: must succeed. */
	{
		char		cmd[PATH_MAX * 3];

		snprintf(cmd, sizeof(cmd), "mv \"%s\" \"%s\"", bki_bak, bki);
		tu_assert(system(cmd) == 0, "restore postgres.bki");
	}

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
	pglite_close(&db);

	tu_rm_rf(prefix);
	return 0;
}
