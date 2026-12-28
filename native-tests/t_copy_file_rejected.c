/*
 * t_copy_file_rejected.c - server-side file/program COPY must be rejected.
 *
 * pglite_copy_out/in only accept STDOUT/STDIN forms.  COPY ... TO '/path',
 * FROM '/path' and PROGRAM must fail before reaching the server, and must
 * not create the target file.  query_all/batch must reject COPY fast
 * instead of desyncing the protocol.
 */

#include "test_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "pglite.h"

static int
sink(void *arg, const char *data, size_t len)
{
	(void) arg;
	(void) data;
	(void) len;
	return 0;
}

static int
src(void *arg, const char **data, size_t *len)
{
	(void) arg;
	(void) data;
	(void) len;
	return 0;
}

int
main(void)
{
	char		prefix[PATH_MAX];
	char		target[PATH_MAX + 32];
	pglite_database db = NULL;
	pglite_connection conn = NULL;
	pglite_result result = NULL;
	pglite_result *results = NULL;
	size_t		count = 0;
	char	   *error = NULL;

	tu_assert(tu_ensure_dynshmem_dir() == 0, "ensure /tmp/pglite");
	tu_assert(tu_make_temp_prefix(prefix, sizeof(prefix), "copyfile") == 0,
			  "mkdtemp prefix");
	tu_assert(tu_prepare_prefix(prefix, tu_dist_dir()) == 0, "prepare prefix");
	tu_assert(pglite_open(prefix, &db) == PGLITE_SUCCESS, "open");
	tu_assert(pglite_connect(db, &conn) == PGLITE_SUCCESS, "connect");

	tu_assert(pglite_exec(conn, "CREATE TABLE cf_t(x int);", NULL, NULL,
						  &error) == PGLITE_SUCCESS, "setup");
	if (error)
		pglite_free_error(error);

	snprintf(target, sizeof(target), "%s/escape.txt", prefix);

	/* COPY TO file: rejected, file must not exist. */
	{
		char		sql[PATH_MAX + 64];

		snprintf(sql, sizeof(sql), "COPY cf_t TO '%s';", target);
		tu_assert(pglite_copy_out(conn, sql, sink, NULL, &error) ==
				  PGLITE_ERROR, "copy to file rejected");
		tu_assert(error != NULL && strstr(error, "STDOUT") != NULL,
				  "rejection mentions STDOUT");
		pglite_free_error(error);
		error = NULL;
		tu_assert(access(target, F_OK) != 0, "no file was created");
	}

	/* COPY FROM file: rejected. */
	tu_assert(pglite_copy_in(conn, "COPY cf_t FROM '/etc/hostname';",
							 src, NULL, &error) == PGLITE_ERROR,
			  "copy from file rejected");
	pglite_free_error(error);
	error = NULL;

	/* COPY PROGRAM: rejected in both directions. */
	tu_assert(pglite_copy_out(conn, "COPY cf_t TO PROGRAM 'id';",
							  sink, NULL, &error) == PGLITE_ERROR,
			  "copy to program rejected");
	pglite_free_error(error);
	error = NULL;
	tu_assert(pglite_copy_in(conn, "COPY cf_t FROM PROGRAM 'id';",
							 src, NULL, &error) == PGLITE_ERROR,
			  "copy from program rejected");
	pglite_free_error(error);
	error = NULL;

	/* copy_out with a non-COPY statement is an error, not a hang. */
	tu_assert(pglite_copy_out(conn, "SELECT 1;", sink, NULL, &error) ==
			  PGLITE_ERROR, "copy_out rejects non-COPY");
	pglite_free_error(error);
	error = NULL;

	/* query_all must reject COPY fast instead of desyncing. */
	tu_assert(pglite_query_all(conn, "COPY cf_t TO STDOUT;",
							   &results, &count, &error) == PGLITE_ERROR,
			  "query_all rejects COPY");
	tu_assert(results == NULL && count == 0, "no partial results");
	pglite_free_error(error);
	error = NULL;

	/* Batch must reject COPY fast. */
	tu_assert(pglite_query_batch(conn, "COPY cf_t TO STDOUT;",
								 NULL, 0, 10, NULL, NULL, NULL, &error) ==
			  PGLITE_ERROR, "batch rejects COPY");
	pglite_free_error(error);
	error = NULL;

	/* A leading statement bypasses the convenience API's COPY prefix
	 * check. The backend must still reject external program pipes. */
	tu_assert(pglite_query_ex(conn, "SELECT 1; COPY cf_t TO PROGRAM 'true'",
							  &result, &error) == PGLITE_ERROR, "backend rejects program");
	tu_assert(pglite_error_sqlstate(conn) &&
			  !strcmp(pglite_error_sqlstate(conn), "0A000"), "program SQLSTATE");
	pglite_free_error(error);
	error = NULL;

	/* Session healthy after all rejections. */
	tu_assert(pglite_query_ex(conn, "SELECT 1;", &result, &error) ==
			  PGLITE_SUCCESS, "session healthy");
	pglite_destroy_result(&result);

	pglite_disconnect(&conn);
	tu_assert(pglite_shutdown(&db) == PGLITE_SUCCESS, "shutdown before cleanup");
	tu_rm_rf(prefix);
	return 0;
}
