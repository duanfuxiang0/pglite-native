#include "test_util.h"

#include <stdio.h>
#include <string.h>

#include "pglite.h"

int
main(void)
{
	char prefix[PATH_MAX];
	const char *dist_dir = tu_dist_dir();
	pglite_database db = NULL;
	pglite_connection conn = NULL;
	pglite_statement stmt = NULL;
	pglite_result result = NULL;

	const char *params[] = {"10", "32"};

	tu_assert(tu_ensure_dynshmem_dir() == 0, "ensure /tmp/pglite");
	tu_assert(tu_make_temp_prefix(prefix, sizeof(prefix), "prepare") == 0, "mkdtemp prefix");
	tu_assert(tu_prepare_prefix(prefix, dist_dir) == 0, "prepare prefix");

	tu_assert(pglite_open(prefix, &db) == PGLITE_SUCCESS, "pglite_open");
	tu_assert(pglite_connect(db, &conn) == PGLITE_SUCCESS, "pglite_connect");

	tu_assert(pglite_prepare(conn,
							 "sum_stmt",
							 "SELECT ($1::int + $2::int) AS sum;",
							 &stmt) == PGLITE_SUCCESS,
			  "prepare");

	tu_assert(pglite_execute_prepared(stmt, params, 2, &result) == PGLITE_SUCCESS,
			  "execute prepared");

	tu_assert(pglite_result_row_count(result) == 1, "row_count == 1");
	tu_assert(pglite_result_column_count(result) == 1, "col_count == 1");
	tu_assert(strcmp(pglite_result_column_name(result, 0), "sum") == 0, "col name sum");
	tu_assert(strcmp(pglite_value_text(result, 0, 0), "42") == 0, "sum == 42");

	pglite_destroy_result(&result);
	pglite_statement_close(&stmt);

	/* Text parameter with a quote: extended protocol must not need escaping. */
	{
		const char *q[] = {"O'Brien"};

		tu_assert(pglite_prepare(conn, "text_stmt",
								 "SELECT $1::text AS v;", &stmt) ==
				  PGLITE_SUCCESS, "prepare text");
		tu_assert(pglite_execute_prepared(stmt, q, 1, &result) ==
				  PGLITE_SUCCESS, "execute quoted text");
		tu_assert(strcmp(pglite_value_text(result, 0, 0), "O'Brien") == 0,
				  "quoted value");
		pglite_destroy_result(&result);

		q[0] = NULL;
		tu_assert(pglite_execute_prepared(stmt, q, 1, &result) ==
				  PGLITE_SUCCESS, "execute NULL text");
		tu_assert(pglite_value_is_null(result, 0, 0), "NULL parameter");
		pglite_destroy_result(&result);

		q[0] = "";
		tu_assert(pglite_execute_prepared(stmt, q, 1, &result) ==
				  PGLITE_SUCCESS, "execute empty text");
		tu_assert(!pglite_value_is_null(result, 0, 0) &&
				  strcmp(pglite_value_text(result, 0, 0), "") == 0,
				  "empty parameter");
		pglite_destroy_result(&result);
		tu_assert(pglite_query(conn, "SELECT custom_plans + generic_plans "
							   "FROM pg_prepared_statements WHERE name = 'text_stmt'",
							   &result) == PGLITE_SUCCESS, "inspect plan use");
		tu_assert(pglite_value_int32(result, 0, 0) == 3, "Bind uses the named plan");
		pglite_destroy_result(&result);
		pglite_statement_close(&stmt);
	}

	/* Invalid input errors, then the same statement remains usable. */
	{
		const char *bad[] = {"x"};
		const char *good[] = {"7"};

		tu_assert(pglite_prepare(conn, "int_stmt",
								 "SELECT $1::int AS n;", &stmt) ==
				  PGLITE_SUCCESS, "prepare int");
		tu_assert(pglite_execute_prepared(stmt, bad, 1, &result) ==
				  PGLITE_ERROR, "invalid int fails");
		tu_assert(result == NULL, "no result on invalid int");
		tu_assert(pglite_execute_prepared(stmt, good, 1, &result) ==
				  PGLITE_SUCCESS, "int recovers");
		tu_assert(strcmp(pglite_value_text(result, 0, 0), "7") == 0,
				  "int value");
		pglite_destroy_result(&result);
		pglite_statement_close(&stmt);
	}

	/* Binary parameter + binary result through pglite_execute_prepared_params. */
	{
		unsigned char int4_in[4] = {0, 0, 0, 42};	/* big-endian 42 */
		pglite_param pp[1];
		const unsigned char *out;

		tu_assert(pglite_prepare(conn, "bin_stmt",
								 "SELECT $1::int4 AS n;", &stmt) ==
				  PGLITE_SUCCESS, "prepare binary");
		memset(pp, 0, sizeof(pp));
		pp[0].value = int4_in;
		pp[0].len = 4;
		pp[0].format = 1;
		pp[0].type_oid = 23;
		tu_assert(pglite_execute_prepared_params(stmt, pp, 1, 1, &result) ==
				  PGLITE_SUCCESS, "execute binary");
		tu_assert(pglite_result_column_format(result, 0) == 1,
				  "binary result format");
		tu_assert(pglite_value_length(result, 0, 0) == 4,
				  "binary result length");
		out = (const unsigned char *) pglite_value_bytes(result, 0, 0);
		tu_assert(out[0] == 0 && out[1] == 0 && out[2] == 0 && out[3] == 42,
				  "binary round trip");
		pglite_destroy_result(&result);

		/* Text result of the same binary parameter. */
		tu_assert(pglite_execute_prepared_params(stmt, pp, 1, 0, &result) ==
				  PGLITE_SUCCESS, "execute binary param text result");
		tu_assert(strcmp(pglite_value_text(result, 0, 0), "42") == 0,
				  "binary param text value");
		pglite_destroy_result(&result);
		pglite_statement_close(&stmt);
	}

	pglite_disconnect(&conn);
	tu_assert(pglite_shutdown(&db) == PGLITE_SUCCESS, "shutdown before cleanup");

	tu_rm_rf(prefix);
	return 0;
}
