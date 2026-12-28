#include "test_util.h"
#include "pglite.h"

#include <string.h>

int
main(void)
{
	char		root[PATH_MAX];
	pglite_database db = NULL;
	pglite_connection conn = NULL;
	pglite_result r = NULL;
	const char *values[] = {"参数 '); SELECT 2; -- 🐘", NULL, ""};
	char	   *err = NULL;

	tu_assert(tu_make_temp_prefix(root, sizeof(root), "params") == 0, "root");
	tu_assert(pglite_open(root, &db) == PGLITE_SUCCESS, "open");
	tu_assert(pglite_connect(db, &conn) == PGLITE_SUCCESS, "connect");
	tu_assert(pglite_query_params(conn, "SELECT $1::text, $2::text, $3::text",
								 values, 3, &r, &err) == PGLITE_SUCCESS, "bind");
	tu_assert(!strcmp(pglite_value_text(r, 0, 0), values[0]), "bound text");
	tu_assert(pglite_value_is_null(r, 1, 0), "SQL NULL");
	tu_assert(pglite_value_length(r, 2, 0) == 0, "empty string");
	pglite_destroy_result(&r);
	tu_assert(pglite_query_params(conn, "SELECT 1; SELECT 2", NULL, 0, &r, &err)
			  == PGLITE_ERROR && !r && err, "multi-statement Parse rejected");
	tu_assert(!strcmp(pglite_error_sqlstate(conn), "42601"), "syntax SQLSTATE");
	pglite_free_error(err);
	tu_assert(pglite_query_params(conn, "SELECT $1", NULL, 1, &r, &err)
			  == PGLITE_ERROR && !r && err, "missing parameter vector");
	pglite_free_error(err);
	tu_assert(pglite_query_params(conn, "SELECT $1", values, 65536, &r, &err)
			  == PGLITE_ERROR && !r && err, "too many parameters");
	pglite_free_error(err);
	tu_assert(pglite_query(conn, "SELECT 1; SELECT 2, 3; SELECT 4", &r)
			  == PGLITE_SUCCESS, "mixed column counts");
	tu_assert(pglite_result_row_count(r) == 1 && pglite_result_column_count(r) == 1 &&
			  pglite_value_int32(r, 0, 0) == 4, "last rowset");
	pglite_destroy_result(&r);
	tu_assert(pglite_query(conn, "BEGIN; CREATE TEMP TABLE t(i int)", NULL)
			  == PGLITE_SUCCESS, "begin user transaction");
	tu_assert(pglite_query_batch(conn, "SELECT 1", NULL, 0, 1, NULL, NULL, NULL,
								&err) == PGLITE_ERROR && err, "batch inside transaction");
	pglite_free_error(err);
	tu_assert(pglite_query(conn, "ROLLBACK; SELECT to_regclass('pg_temp.t')", &r)
			  == PGLITE_SUCCESS && pglite_value_is_null(r, 0, 0), "caller still owns transaction");
	pglite_disconnect(&conn);
	tu_assert(pglite_shutdown(&db) == PGLITE_SUCCESS, "shutdown");
	tu_assert(pglite_value_is_null(r, 0, 0), "result owned by host");
	pglite_destroy_result(&r);
	tu_rm_rf(root);
	return 0;
}
