/*
 * t_security_defaults.c - initdb must keep PostgreSQL's default REVOKEs.
 *
 * Regression test for the old pgl_mains.c "#if FIXME" block that silently
 * skipped:
 *   REVOKE ALL ON pg_largeobject FROM PUBLIC;
 *   REVOKE CREATE,TEMPORARY ON DATABASE template1 FROM public;
 *
 * The checks use aclexplode()/acldefault() so they work regardless of how
 * the ACL arrays are stored (NULL vs explicit).
 */

#include "test_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pglite.h"

static const char *
text_of(pglite_result result, int column, int64_t row)
{
	if (!result || pglite_value_is_null(result, column, row))
		return NULL;
	return pglite_value_text(result, column, row);
}

static void
expect_false(pglite_connection conn, const char *sql, const char *what)
{
	pglite_result result = NULL;
	char *error = NULL;
	pglite_state state;

	state = pglite_query_ex(conn, sql, &result, &error);
	if (state != PGLITE_SUCCESS)
	{
		fprintf(stderr, "FAIL: %s: %s\n", what, error ? error : "(no error)");
		exit(EXIT_FAILURE);
	}

	if (!result || pglite_result_row_count(result) != 1)
	{
		fprintf(stderr, "FAIL: %s: expected one row\n", what);
		exit(EXIT_FAILURE);
	}

	if (strcmp(text_of(result, 0, 0), "false") != 0)
	{
		fprintf(stderr, "FAIL: %s: PUBLIC still has the privilege (%s)\n",
				what, text_of(result, 0, 0));
		exit(EXIT_FAILURE);
	}

	pglite_destroy_result(&result);
	if (error)
		pglite_free_error(error);
}

int
main(void)
{
	char prefix[PATH_MAX];
	pglite_database db = NULL;
	pglite_connection conn = NULL;

	tu_assert(tu_ensure_dynshmem_dir() == 0, "ensure /tmp/pglite");
	tu_assert(tu_make_temp_prefix(prefix, sizeof(prefix), "security") == 0,
			  "mkdtemp prefix");
	tu_assert(tu_prepare_prefix(prefix, tu_dist_dir()) == 0, "prepare prefix");

	tu_assert(pglite_open(prefix, &db) == PGLITE_SUCCESS, "pglite_open");
	tu_assert(pglite_connect(db, &conn) == PGLITE_SUCCESS, "pglite_connect");

	expect_false(conn,
				 "SELECT EXISTS ("
				 "  SELECT 1"
				 "  FROM pg_database d,"
				 "       aclexplode(coalesce(d.datacl, acldefault('d', d.datdba))) a"
				 "  WHERE d.datname = 'template1'"
				 "    AND a.grantee = 0"
				 "    AND a.privilege_type = 'CREATE'"
				 ")::text;",
				 "PUBLIC must not have CREATE on template1");

	expect_false(conn,
				 "SELECT EXISTS ("
				 "  SELECT 1"
				 "  FROM pg_database d,"
				 "       aclexplode(coalesce(d.datacl, acldefault('d', d.datdba))) a"
				 "  WHERE d.datname = 'template1'"
				 "    AND a.grantee = 0"
				 "    AND a.privilege_type = 'TEMPORARY'"
				 ")::text;",
				 "PUBLIC must not have TEMPORARY on template1");

	expect_false(conn,
				 "SELECT EXISTS ("
				 "  SELECT 1"
				 "  FROM pg_class c,"
				 "       aclexplode(coalesce(c.relacl, acldefault('r', c.relowner))) a"
				 "  WHERE c.oid = 'pg_largeobject'::regclass"
				 "    AND a.grantee = 0"
				 "    AND a.privilege_type = 'SELECT'"
				 ")::text;",
				 "PUBLIC must not have SELECT on pg_largeobject");

	pglite_disconnect(&conn);
	tu_assert(pglite_shutdown(&db) == PGLITE_SUCCESS, "shutdown before cleanup");

	tu_rm_rf(prefix);
	return 0;
}
