/* The application may use libpq, libc locales and relative paths itself. */
#include "test_util.h"
#include "pglite.h"

#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *const names[] = {
	"PREFIX", "PGDATA", "PGSYSCONFDIR", "PGUSER", "PGDATABASE",
	"LC_COLLATE", "LC_CTYPE", "LC_ALL"
};

static void
check_host(const char *cwd, const char *locale)
{
	char		actual[PATH_MAX];

	tu_assert(getcwd(actual, sizeof(actual)) && !strcmp(cwd, actual), "host cwd");
	tu_assert(!strcmp(locale, setlocale(LC_ALL, NULL)), "host locale");
	for (size_t i = 0; i < sizeof(names) / sizeof(*names); ++i)
	{
		const char *want = i < 5 ? "host-sentinel" : "C";
		const char *got = getenv(names[i]);

		tu_assert(got && !strcmp(got, want), names[i]);
	}
}

int
main(void)
{
	char		root[PATH_MAX];
	char		cwd[PATH_MAX];
	char	   *locale;
	pglite_database db = NULL;
	pglite_connection conn = NULL;
	pglite_result r = NULL;

	for (size_t i = 0; i < sizeof(names) / sizeof(*names); ++i)
		setenv(names[i], i < 5 ? "host-sentinel" : "C", 1);
	locale = strdup(setlocale(LC_ALL, "C"));
	tu_assert(tu_make_temp_prefix(root, sizeof(root), "host") == 0, "root");
	tu_assert(chdir(root) == 0 && getcwd(cwd, sizeof(cwd)), "enter test cwd");
	tu_assert(pglite_open("./db", &db) == PGLITE_SUCCESS, "create leaf");
	check_host(cwd, locale);
	tu_assert(pglite_connect(db, &conn) == PGLITE_SUCCESS, "connect");
	tu_assert(pglite_query(conn, "SELECT current_database(), current_user", &r)
			  == PGLITE_SUCCESS, "read PG identity");
	tu_assert(!strcmp(pglite_value_text(r, 0, 0), "postgres") &&
			  !strcmp(pglite_value_text(r, 1, 0), "postgres"), "ignore libpq defaults");
	pglite_destroy_result(&r);
	check_host(cwd, locale);
	pglite_disconnect(&conn);
	pglite_close(&db);
	tu_assert(pglite_open("db/.", &db) == PGLITE_SUCCESS, "normalized reopen");
	tu_assert(pglite_shutdown(&db) == PGLITE_SUCCESS, "shutdown");
	check_host(cwd, locale);
	free(locale);
	tu_assert(chdir("/") == 0, "leave cwd");
	tu_rm_rf(root);
	return 0;
}
