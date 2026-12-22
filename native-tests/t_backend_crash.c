/*
 * t_backend_crash.c - backend death must surface as BROKEN, not a hang.
 *
 * Uses the debug kill hook to drive the backend through its FATAL/proc_exit
 * boundary, then checks that subsequent API calls fail fast with a clear
 * error and that pglite_shutdown() still works from the BROKEN state.
 */

#include "test_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "pglite.h"

extern void pgl_native_embedded_debug_kill(void);

int
main(void)
{
	char		prefix[PATH_MAX];
	pglite_database db = NULL;
	pglite_connection conn = NULL;
	pglite_result result = NULL;
	char	   *error = NULL;

	tu_assert(tu_ensure_dynshmem_dir() == 0, "ensure /tmp/pglite");
	tu_assert(tu_make_temp_prefix(prefix, sizeof(prefix), "crash") == 0,
			  "mkdtemp prefix");
	tu_assert(tu_prepare_prefix(prefix, tu_dist_dir()) == 0, "prepare prefix");

	tu_assert(pglite_open(prefix, &db) == PGLITE_SUCCESS, "open");
	tu_assert(pglite_connect(db, &conn) == PGLITE_SUCCESS, "connect");
	tu_assert(pglite_query_ex(conn, "SELECT 1;", &result, &error) ==
			  PGLITE_SUCCESS, "query before kill");
	pglite_destroy_result(&result);

	/* Capture stderr during the kill to assert a clean exit path. */
	char		stderr_path[PATH_MAX + 16];
	int			saved_stderr;

	snprintf(stderr_path, sizeof(stderr_path), "%s/stderr.log", prefix);
	fflush(stderr);
	saved_stderr = dup(STDERR_FILENO);
	tu_assert(saved_stderr >= 0, "dup stderr");
	tu_assert(freopen(stderr_path, "w", stderr) != NULL, "redirect stderr");

	pgl_native_embedded_debug_kill();

	/* Give the backend thread a moment to unwind through proc_exit. */
	usleep(300000);

	tu_assert(pglite_query_ex(conn, "SELECT 2;", &result, &error) ==
			  PGLITE_ERROR, "query after backend death fails");
	tu_assert(result == NULL, "no result after death");
	tu_assert(error != NULL &&
			  strstr(error, "terminated") != NULL,
			  "clear termination error");
	pglite_free_error(error);
	error = NULL;

	/* Subsequent calls fail fast (BROKEN), they must not hang. */
	tu_assert(pglite_query_ex(conn, "SELECT 3;", &result, &error) ==
			  PGLITE_ERROR, "second query also fails");
	if (error)
		pglite_free_error(error);
	error = NULL;

	/* Shutdown from BROKEN must succeed and release the lock. */
	tu_assert(pglite_shutdown(&db) == PGLITE_SUCCESS, "shutdown from BROKEN");

	/* Restore stderr and assert the exit path logged no PANIC. */
	fflush(stderr);
	dup2(saved_stderr, STDERR_FILENO);
	close(saved_stderr);
	{
		FILE	   *f = fopen(stderr_path, "r");
		char		buf[8192];
		size_t		n = 0;

		tu_assert(f != NULL, "open stderr log");
		n = fread(buf, 1, sizeof(buf) - 1, f);
		fclose(f);
		buf[n] = '\0';
		tu_assert(strstr(buf, "PANIC") == NULL,
				  "backend exit path must not PANIC");
	}

	tu_rm_rf(prefix);
	return 0;
}
