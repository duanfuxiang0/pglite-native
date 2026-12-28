/*
 * t_error_fields.c - structured error fields on the connection.
 */

#include "test_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pglite.h"

int
main(void)
{
	char		prefix[PATH_MAX];
	pglite_database db = NULL;
	pglite_connection conn = NULL;
	pglite_result result = NULL;
	char	   *error = NULL;

	tu_assert(tu_ensure_dynshmem_dir() == 0, "ensure /tmp/pglite");
	tu_assert(tu_make_temp_prefix(prefix, sizeof(prefix), "errfields") == 0,
			  "mkdtemp prefix");
	tu_assert(tu_prepare_prefix(prefix, tu_dist_dir()) == 0, "prepare prefix");
	tu_assert(pglite_open(prefix, &db) == PGLITE_SUCCESS, "open");
	tu_assert(pglite_connect(db, &conn) == PGLITE_SUCCESS, "connect");

	tu_assert(pglite_exec(conn,
						  "CREATE TABLE ef_t(id int PRIMARY KEY); "
						  "INSERT INTO ef_t VALUES (1);",
						  NULL, NULL, &error) == PGLITE_SUCCESS,
			  "setup");
	if (error)
		pglite_free_error(error);

	/* No error yet: fields are empty. */
	tu_assert(pglite_error_sqlstate(conn) == NULL, "no sqlstate yet");

	/* Unique violation: SQLSTATE 23505 + DETAIL. */
	tu_assert(pglite_query_ex(conn, "INSERT INTO ef_t VALUES (1);",
							  &result, &error) == PGLITE_ERROR,
			  "duplicate key fails");
	tu_assert(pglite_error_sqlstate(conn) != NULL &&
			  strcmp(pglite_error_sqlstate(conn), "23505") == 0,
			  "sqlstate 23505");
	tu_assert(pglite_error_detail(conn) != NULL &&
			  strstr(pglite_error_detail(conn), "Key") != NULL,
			  "detail mentions key");
	tu_assert(pglite_error_message(conn) != NULL &&
			  strstr(pglite_error_message(conn), "duplicate key") != NULL,
			  "message");
	pglite_free_error(error);
	error = NULL;

	/* Syntax error: position is reported. */
	tu_assert(pglite_query_ex(conn, "SELECT 1 FROM;", &result, &error) ==
			  PGLITE_ERROR, "syntax error");
	tu_assert(pglite_error_sqlstate(conn) != NULL &&
			  strcmp(pglite_error_sqlstate(conn), "42601") == 0,
			  "sqlstate 42601");
	tu_assert(pglite_error_position(conn) > 0, "syntax error position");
	pglite_free_error(error);
	error = NULL;

	/* Success clears the fields. */
	tu_assert(pglite_query_ex(conn, "SELECT 1;", &result, &error) ==
			  PGLITE_SUCCESS, "query after errors");
	tu_assert(pglite_error_sqlstate(conn) == NULL, "fields cleared on success");
	pglite_destroy_result(&result);

	pglite_disconnect(&conn);
	tu_assert(pglite_shutdown(&db) == PGLITE_SUCCESS, "shutdown before cleanup");
	tu_rm_rf(prefix);
	return 0;
}
