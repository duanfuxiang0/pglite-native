/*
 * t_root_descriptor.c - managed-root descriptor lifecycle.
 *
 * initdb must write pglite.json; open must validate it and refuse clusters
 * whose descriptor is missing or corrupted.
 */

#include "test_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "pglite.h"

static int
file_contains(const char *path, const char *needle)
{
	FILE	   *f = fopen(path, "r");
	char		buf[1024];
	size_t		n;

	if (f == NULL)
		return -1;
	n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = '\0';
	return strstr(buf, needle) != NULL;
}

int
main(void)
{
	char		prefix[PATH_MAX];
	char		desc[PATH_MAX + 64];
	pglite_database db = NULL;
	pglite_connection conn = NULL;

	int			pipefd_a[2];
	int			pipefd_b[2];
	pid_t		pid_a;
	pid_t		pid_b;
	int			status;
	char		buf;

	tu_assert(tu_ensure_dynshmem_dir() == 0, "ensure /tmp/pglite");
	tu_assert(tu_make_temp_prefix(prefix, sizeof(prefix), "desc") == 0,
			  "mkdtemp prefix");
	tu_assert(tu_prepare_prefix(prefix, tu_dist_dir()) == 0, "prepare prefix");
	snprintf(desc, sizeof(desc), "%s/pglite.json", prefix);

	/*
	 * Fork two single-shot children before the parent opens, so they do not
	 * inherit runtime state (lock fd, terminal-close flag, resident
	 * backend).  Each child performs its reopen attempts and exits, which
	 * releases its lock.
	 */
	tu_assert(pipe(pipefd_a) == 0, "pipe a");
	pid_a = fork();
	tu_assert(pid_a >= 0, "fork a");
	if (pid_a == 0)
	{
		pglite_database cdb = NULL;

		close(pipefd_a[1]);
		if (read(pipefd_a[0], &buf, 1) != 1)
			_exit(9);

		/* Corrupted descriptor must be refused. */
		if (pglite_open(prefix, &cdb) == PGLITE_SUCCESS)
			_exit(1);

		/* Restore the saved descriptor; retry must work. */
		{
			char		bak[PATH_MAX + 80];

			snprintf(bak, sizeof(bak), "%s.saved", desc);
			if (rename(bak, desc) != 0)
				_exit(2);
		}
		if (pglite_open(prefix, &cdb) != PGLITE_SUCCESS)
			_exit(3);
		pglite_close(&cdb);
		_exit(0);
	}
	close(pipefd_a[0]);

	tu_assert(pipe(pipefd_b) == 0, "pipe b");
	pid_b = fork();
	tu_assert(pid_b >= 0, "fork b");
	if (pid_b == 0)
	{
		pglite_database cdb = NULL;

		close(pipefd_b[1]);
		if (read(pipefd_b[0], &buf, 1) != 1)
			_exit(9);
		close(pipefd_b[0]);

		/* Missing descriptor must be refused. */
		if (pglite_open(prefix, &cdb) == PGLITE_SUCCESS)
			_exit(1);
		_exit(0);
	}
	close(pipefd_b[0]);

	/* Fresh open writes the descriptor. */
	tu_assert(pglite_open(prefix, &db) == PGLITE_SUCCESS, "open");
	tu_assert(file_contains(desc, "\"schema\": \"pglite-root-v1\"") == 1,
			  "descriptor schema");
	tu_assert(file_contains(desc, "\"engineFamily\": \"native\"") == 1,
			  "descriptor engine");
	tu_assert(file_contains(desc, "\"postgresMajor\": 17") == 1,
			  "descriptor major");
	tu_assert(file_contains(desc, "\"physicalFormat\": \"native-pg17-v1\"") == 1,
			  "descriptor format");

	tu_assert(pglite_connect(db, &conn) == PGLITE_SUCCESS, "connect");
	pglite_disconnect(&conn);
	tu_assert(pglite_shutdown(&db) == PGLITE_SUCCESS, "shutdown");

	/* Shutdown releases the lock; then corrupt the descriptor. */
	{
		char		cmd[PATH_MAX * 3 + 256];

		snprintf(cmd, sizeof(cmd), "cp \"%s\" \"%s.saved\" && "
				 "printf 'garbage' > \"%s\"",
				 desc, desc, desc);
		tu_assert(system(cmd) == 0, "corrupt descriptor");
	}

	/* Child A: corrupt refused, restored accepted. */
	tu_assert(write(pipefd_a[1], "1", 1) == 1, "signal child a");
	close(pipefd_a[1]);
	tu_assert(waitpid(pid_a, &status, 0) == pid_a, "waitpid a");
	tu_assert(WIFEXITED(status) && WEXITSTATUS(status) == 0,
			  "child A: corrupt refused, restored accepted");

	/* Child B: descriptor removed entirely -> refused. */
	{
		char		cmd[PATH_MAX * 2 + 64];

		snprintf(cmd, sizeof(cmd), "rm -f \"%s\"", desc);
		tu_assert(system(cmd) == 0, "remove descriptor");
	}
	tu_assert(write(pipefd_b[1], "2", 1) == 1, "signal child b");
	close(pipefd_b[1]);
	tu_assert(waitpid(pid_b, &status, 0) == pid_b, "waitpid b");
	tu_assert(WIFEXITED(status) && WEXITSTATUS(status) == 0,
			  "child B: missing descriptor refused");

	tu_rm_rf(prefix);
	return 0;
}
