/*
 * t_open_corrupt.c - a damaged cluster must be refused at open with a
 * clear error, not a backend PANIC.
 */

#include "test_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "pglite.h"

int
main(void)
{
	char		prefix[PATH_MAX];
	char		pgcontrol[PATH_MAX + 32];
	pglite_database db = NULL;
	pglite_connection conn = NULL;
	int			pipefd[2];
	pid_t		pid;
	int			status;
	char		buf;

	tu_assert(tu_ensure_dynshmem_dir() == 0, "ensure /tmp/pglite");
	tu_assert(tu_make_temp_prefix(prefix, sizeof(prefix), "corrupt") == 0,
			  "mkdtemp prefix");
	tu_assert(tu_prepare_prefix(prefix, tu_dist_dir()) == 0, "prepare prefix");
	snprintf(pgcontrol, sizeof(pgcontrol), "%s/base/global/pg_control", prefix);

	/* Fork before open so the child does not inherit runtime state. */
	tu_assert(pipe(pipefd) == 0, "pipe");
	pid = fork();
	tu_assert(pid >= 0, "fork");
	if (pid == 0)
	{
		pglite_database cdb = NULL;

		close(pipefd[1]);
		if (read(pipefd[0], &buf, 1) != 1)
			_exit(9);
		close(pipefd[0]);
		/* Truncated pg_control must be refused at open. */
		if (pglite_open(prefix, &cdb) == PGLITE_SUCCESS)
			_exit(1);
		_exit(0);
	}
	close(pipefd[0]);

	tu_assert(pglite_open(prefix, &db) == PGLITE_SUCCESS, "open");
	tu_assert(pglite_connect(db, &conn) == PGLITE_SUCCESS, "connect");
	pglite_disconnect(&conn);
	tu_assert(pglite_shutdown(&db) == PGLITE_SUCCESS, "shutdown");

	{
		char		cmd[PATH_MAX + 64];

		snprintf(cmd, sizeof(cmd), ": > \"%s\"", pgcontrol);
		tu_assert(system(cmd) == 0, "truncate pg_control");
	}

	tu_assert(write(pipefd[1], "x", 1) == 1, "signal child");
	close(pipefd[1]);
	tu_assert(waitpid(pid, &status, 0) == pid, "waitpid");
	tu_assert(WIFEXITED(status) && WEXITSTATUS(status) == 0,
			  "child: corrupt cluster refused at open");

	tu_rm_rf(prefix);
	return 0;
}
