/*
 * t_terminal_shutdown.c - pglite_shutdown() durability + one-way door.
 *
 * Parent opens, writes a row, shuts down (checkpoint + lock release).
 * A child forked before open then opens the same prefix and must see the
 * row.  Parent must not be able to reopen after shutdown.
 */

#include "test_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "pglite.h"

#define CHILD_OK 42
#define CHILD_BAD 43

int
main(void)
{
	char		prefix[PATH_MAX];
	pglite_database db = NULL;
	pglite_connection conn = NULL;
	char	   *error = NULL;
	int			pipefd[2];
	pid_t		pid;
	int			status;
	char		buf;

	tu_assert(tu_ensure_dynshmem_dir() == 0, "ensure /tmp/pglite");
	tu_assert(tu_make_temp_prefix(prefix, sizeof(prefix), "shutdown") == 0,
			  "mkdtemp prefix");
	tu_assert(tu_prepare_prefix(prefix, tu_dist_dir()) == 0, "prepare prefix");

	tu_assert(pipe(pipefd) == 0, "pipe");
	pid = fork();
	tu_assert(pid >= 0, "fork");

	if (pid == 0)
	{
		pglite_database cdb = NULL;
		pglite_connection cc = NULL;
		pglite_result cr = NULL;

		close(pipefd[1]);
		if (read(pipefd[0], &buf, 1) != 1)
			_exit(CHILD_BAD);
		close(pipefd[0]);

		char		pidfile[PATH_MAX + 32];

		snprintf(pidfile, sizeof(pidfile), "%s/base/postmaster.pid", prefix);
		if (tu_write_file(pidfile, "1234\n") != 0 ||
			pglite_open(prefix, &cdb) != PGLITE_ERROR ||
			unlink(pidfile) != 0)
			_exit(CHILD_BAD);
		if (pglite_open(prefix, &cdb) != PGLITE_SUCCESS)
			_exit(CHILD_BAD);
		if (pglite_connect(cdb, &cc) != PGLITE_SUCCESS)
			_exit(CHILD_BAD);
		if (pglite_query_ex(cc, "SELECT v FROM durable_t;",
							&cr, NULL) != PGLITE_SUCCESS)
			_exit(CHILD_BAD);
		if (cr == NULL || pglite_result_row_count(cr) != 1 ||
			strcmp(pglite_value_text(cr, 0, 0), "persisted") != 0)
			_exit(CHILD_BAD);
		pglite_destroy_result(&cr);
		pglite_disconnect(&cc);
		pglite_close(&cdb);
		_exit(CHILD_OK);
	}

	close(pipefd[0]);

	tu_assert(pglite_open(prefix, &db) == PGLITE_SUCCESS, "open");
	tu_assert(pglite_connect(db, &conn) == PGLITE_SUCCESS, "connect");
	tu_assert(pglite_exec(conn,
						  "CREATE TABLE durable_t(v text); "
						  "INSERT INTO durable_t VALUES ('persisted');",
						  NULL, NULL, &error) == PGLITE_SUCCESS,
			  "write row");
	if (error)
		pglite_free_error(error);

	tu_assert(pglite_shutdown(&db) == PGLITE_SUCCESS, "shutdown");
	tu_assert(db == NULL, "handle cleared");

	/* One-way door: reopen in this process must fail. */
	{
		pglite_database db2 = NULL;

		tu_assert(pglite_open(prefix, &db2) == PGLITE_ERROR,
				  "reopen after shutdown must fail");
		tu_assert(db2 == NULL, "no handle from failed reopen");
	}

	pglite_disconnect(&conn);

	/* The initdb helper must have released its standalone lock. */
	{
		char		lock_path[PATH_MAX + 32];

		snprintf(lock_path, sizeof(lock_path), "%s/base/postmaster.pid",
				 prefix);
		tu_assert(access(lock_path, F_OK) != 0,
				  "postmaster.pid removed after shutdown");
	}

	/* Hand the directory to the child. */
	tu_assert(write(pipefd[1], "x", 1) == 1, "signal child");
	close(pipefd[1]);
	tu_assert(waitpid(pid, &status, 0) == pid, "waitpid");
	tu_assert(WIFEXITED(status) && WEXITSTATUS(status) == CHILD_OK,
			  "child sees durable row");

	tu_rm_rf(prefix);
	return 0;
}
