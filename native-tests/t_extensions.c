#include "test_util.h"
#include "pglite.h"

#include <stdlib.h>
#include <string.h>

int
main(void)
{
	char		root[PATH_MAX];
	pglite_database db = NULL;
	pglite_connection conn = NULL;
	pglite_result r = NULL;
	char	   *err = NULL;

	tu_assert(tu_make_temp_prefix(root, sizeof(root), "extensions") == 0, "root");
	tu_assert(pglite_open(root, &db) == PGLITE_SUCCESS, "open");
	tu_assert(pglite_connect(db, &conn) == PGLITE_SUCCESS, "connect");
	tu_assert(pglite_query_ex(conn,
							  "CREATE EXTENSION IF NOT EXISTS plpgsql;"
							  "CREATE EXTENSION hstore;"
							  "CREATE FUNCTION read_key(hstore) RETURNS text AS "
							  "$$ BEGIN RETURN $1 -> 'k'; END $$ LANGUAGE plpgsql;"
							  "SELECT read_key(hstore('k', 'ok'))", &r, &err)
			  == PGLITE_SUCCESS, err ? err : "PL/pgSQL and hstore");
	tu_assert(!strcmp(pglite_value_text(r, 0, 0), "ok"), "hstore function");
	pglite_destroy_result(&r);
	if (getenv("PGLITE_TEST_VECTOR"))
	{
		tu_assert(pglite_query_ex(conn,
								  "CREATE EXTENSION vector;"
								  "CREATE TABLE embeddings(id int, v vector(3));"
								  "INSERT INTO embeddings VALUES (1,'[0,0,0]'), (2,'[1,2,3]');"
								  "CREATE INDEX ON embeddings USING hnsw (v vector_l2_ops);"
								  "SET enable_seqscan = off;"
								  "SELECT id FROM embeddings ORDER BY v <-> '[1,2,3]' LIMIT 1",
								  &r, &err) == PGLITE_SUCCESS, err ? err : "pgvector HNSW");
		tu_assert(pglite_value_int32(r, 0, 0) == 2, "nearest neighbor");
		pglite_destroy_result(&r);
	}
	pglite_disconnect(&conn);
	tu_assert(pglite_shutdown(&db) == PGLITE_SUCCESS, "shutdown");
	tu_rm_rf(root);
	return 0;
}
