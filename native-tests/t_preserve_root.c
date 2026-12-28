#include "test_util.h"
#include "pglite.h"

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int
main(void)
{
	char		root[PATH_MAX];
	char		base[PATH_MAX + 32];
	char		data[PATH_MAX + 32];
	char		file[PATH_MAX + 32];
	char		longname[PATH_MAX + 1];
	pglite_database db = NULL;
	pglite_connection conn = NULL;

	tu_assert(tu_make_temp_prefix(root, sizeof(root), "preserve") == 0, "root");
	snprintf(base, sizeof(base), "%s/base", root);
	snprintf(data, sizeof(data), "%s/unrelated", root);
	snprintf(file, sizeof(file), "%s/base/keep", root);
	memset(longname, 'a', sizeof(longname) - 1);
	longname[sizeof(longname) - 1] = 0;
	tu_assert(pglite_open("", &db) == PGLITE_ERROR, "empty path");
	tu_assert(pglite_open(longname, &db) == PGLITE_ERROR, "long path");
	tu_assert(mkdir(base, 0700) == 0 && tu_write_file(file, "sentinel") == 0, "fixture");
	tu_assert(pglite_open(root, &db) == PGLITE_ERROR && !db, "unmanaged base");
	tu_assert(access(file, F_OK) == 0, "unmanaged file preserved");
	tu_assert(rename(base, data) == 0 && symlink(data, base) == 0, "link fixture");
	tu_assert(pglite_open(root, &db) == PGLITE_ERROR && !db, "linked base");
	tu_assert(access(file, F_OK) == 0, "link target preserved");
	tu_assert(unlink(base) == 0, "unlink fixture");
	tu_assert(pglite_open(root, &db) == PGLITE_SUCCESS, "open after correction");
	tu_assert(pglite_connect(db, &conn) == PGLITE_SUCCESS, "connect");
	snprintf(file, sizeof(file), "%s/base/postmaster.pid", root);
	tu_assert(tu_write_file(file, "1234\n") == 0, "foreign PID file");
	pglite_disconnect(&conn);
	tu_assert(pglite_shutdown(&db) == PGLITE_SUCCESS, "shutdown");
	tu_assert(access(file, F_OK) == 0, "shutdown preserves foreign PID file");
	tu_rm_rf(root);
	return 0;
}
