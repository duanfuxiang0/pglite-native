/*
 * t_binary_values.c - binary result format and binary-safe value access.
 */

#include "test_util.h"

#include <stdint.h>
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
	const unsigned char *bytes;

	tu_assert(tu_ensure_dynshmem_dir() == 0, "ensure /tmp/pglite");
	tu_assert(tu_make_temp_prefix(prefix, sizeof(prefix), "binval") == 0,
			  "mkdtemp prefix");
	tu_assert(tu_prepare_prefix(prefix, tu_dist_dir()) == 0, "prepare prefix");
	tu_assert(pglite_open(prefix, &db) == PGLITE_SUCCESS, "open");
	tu_assert(pglite_connect(db, &conn) == PGLITE_SUCCESS, "connect");

	/* Text format (default): column format 0, length is text length. */
	tu_assert(pglite_query_ex2(conn, "SELECT 42::int4;", 0,
							   &result, &error) == PGLITE_SUCCESS,
			  "text query");
	tu_assert(pglite_result_column_format(result, 0) == 0, "text format");
	tu_assert(pglite_value_length(result, 0, 0) == 2, "text length 2");
	tu_assert(memcmp(pglite_value_bytes(result, 0, 0), "42", 2) == 0,
			  "text bytes");
	pglite_destroy_result(&result);

	/* Binary format: int4 is 4 big-endian bytes. */
	tu_assert(pglite_query_ex2(conn, "SELECT 42::int4;", 1,
							   &result, &error) == PGLITE_SUCCESS,
			  "binary query");
	tu_assert(pglite_result_column_format(result, 0) == 1, "binary format");
	tu_assert(pglite_value_length(result, 0, 0) == 4, "binary length 4");
	bytes = (const unsigned char *) pglite_value_bytes(result, 0, 0);
	tu_assert(bytes != NULL && bytes[0] == 0 && bytes[1] == 0 &&
			  bytes[2] == 0 && bytes[3] == 42, "binary int4 value");
	pglite_destroy_result(&result);

	/* Binary bytea: raw bytes, no hex encoding, NUL-safe. */
	tu_assert(pglite_query_ex2(conn, "SELECT '\\x0001ff'::bytea;", 1,
							   &result, &error) == PGLITE_SUCCESS,
			  "binary bytea query");
	tu_assert(pglite_value_length(result, 0, 0) == 3, "bytea length 3");
	bytes = (const unsigned char *) pglite_value_bytes(result, 0, 0);
	tu_assert(bytes[0] == 0x00 && bytes[1] == 0x01 && bytes[2] == 0xff,
			  "bytea raw bytes");
	pglite_destroy_result(&result);

	/* NULL in binary mode stays NULL. */
	tu_assert(pglite_query_ex2(conn, "SELECT NULL::int4;", 1,
							   &result, &error) == PGLITE_SUCCESS,
			  "binary null query");
	tu_assert(pglite_value_is_null(result, 0, 0), "binary null");
	pglite_destroy_result(&result);

	/* Session still healthy. */
	tu_assert(pglite_query_ex(conn, "SELECT 1;", &result, &error) ==
			  PGLITE_SUCCESS, "text query after binary");
	pglite_destroy_result(&result);

	pglite_disconnect(&conn);
	tu_assert(pglite_shutdown(&db) == PGLITE_SUCCESS, "shutdown before cleanup");
	tu_rm_rf(prefix);
	return 0;
}
