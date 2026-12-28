/*
 * t_root_lock.c - a second process must not open the same data directory.
 *
 * Parent opens the database; a child (forked before the backend existed)
 * tries to open the same prefix and must fail with a lock error while the
 * parent keeps working.
 */

#include "test_util.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "pglite.h"
#include "pglite-protocol.h"

#define CHILD_LOCKED 42
#define CHILD_OPENED 43
#define CHILD_CRASHED 44

int
main(void)
{
	char		prefix[PATH_MAX];
	pglite_database db = NULL;
	pglite_connection conn = NULL;
	pglite_result result = NULL;
	char	   *error = NULL;
	int			pipefd[2];
	pid_t		pid;
	int			status;

	tu_assert(tu_ensure_dynshmem_dir() == 0, "ensure /tmp/pglite");
	tu_assert(tu_make_temp_prefix(prefix, sizeof(prefix), "rootlock") == 0,
			  "mkdtemp prefix");
	tu_assert(tu_prepare_prefix(prefix, tu_dist_dir()) == 0, "prepare prefix");

	tu_assert(pipe(pipefd) == 0, "pipe");

	/* Fork before any backend thread exists. */
	pid = fork();
	tu_assert(pid >= 0, "fork");

	if (pid == 0)
	{
		char		buf;
		pglite_database cdb = NULL;

		close(pipefd[1]);
		/* Wait until the parent holds the lock. */
		if (read(pipefd[0], &buf, 1) != 1)
			_exit(CHILD_CRASHED);
		close(pipefd[0]);

		if (pglite_open(prefix, &cdb) == PGLITE_SUCCESS)
		{
			pglite_close(&cdb);
			_exit(CHILD_OPENED);
		}
		pglite_protocol_conn *proto = NULL;

		if (pglite_protocol_open(prefix, "postgres", &proto) == 0)
			_exit(CHILD_OPENED);
		_exit(CHILD_LOCKED);
	}

	close(pipefd[0]);

	tu_assert(pglite_open(prefix, &db) == PGLITE_SUCCESS, "parent open");
	tu_assert(pglite_connect(db, &conn) == PGLITE_SUCCESS, "parent connect");

	/* A failed request for a different root cannot release our live lock. */
	pglite_disconnect(&conn);
	pglite_close(&db);
	tu_assert(pglite_open("/", &db) == PGLITE_ERROR, "reject a different root");
	tu_assert(pglite_open(prefix, &db) == PGLITE_SUCCESS, "reuse locked root");
	tu_assert(pglite_connect(db, &conn) == PGLITE_SUCCESS, "connect again");

	/* Tell the child the lock is held. */
	tu_assert(write(pipefd[1], "x", 1) == 1, "signal child");
	close(pipefd[1]);

	tu_assert(waitpid(pid, &status, 0) == pid, "waitpid");
	tu_assert(WIFEXITED(status), "child exited normally");
	if (WEXITSTATUS(status) == CHILD_OPENED)
		tu_die("child opened the same data directory (no lock)");
	tu_assert(WEXITSTATUS(status) == CHILD_LOCKED,
			  "child open must fail with lock error");

	/* Parent session must still be fully usable. */
	tu_assert(pglite_query_ex(conn, "SELECT 1;", &result, &error) ==
			  PGLITE_SUCCESS, "parent query after child attempt");
	tu_assert(result != NULL && strcmp(pglite_value_text(result, 0, 0), "1") == 0,
			  "parent value");
	pglite_destroy_result(&result);

	pglite_disconnect(&conn);
	tu_assert(pglite_shutdown(&db) == PGLITE_SUCCESS, "shutdown before cleanup");
	tu_rm_rf(prefix);
	return 0;
}
