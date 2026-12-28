/* Build with cc example.c $(pkg-config --cflags --libs pglite). */
#include <pglite.h>
#include <stdio.h>
#include <string.h>

int
main(int argc, char **argv)
{
	pglite_database db = NULL;
	pglite_connection conn = NULL;
	pglite_result result = NULL;
	const char *params[] = {"O'Reilly 🐘", NULL};
	char	   *error = NULL;
	int			status = 1;

	if (argc != 2)
	{
		fprintf(stderr, "usage: %s <database-directory>\n", argv[0]);
		return 2;
	}
	if (pglite_open(argv[1], &db) != PGLITE_SUCCESS ||
		pglite_connect(db, &conn) != PGLITE_SUCCESS)
	{
		fprintf(stderr, "Could not open %s\n", argv[1]);
		goto cleanup;
	}
	/* Exercise both shipped extensions, including dynamically loaded PG
	 * symbols, when checking a relocated release. */
	if (pglite_query_ex(conn,
						"CREATE EXTENSION IF NOT EXISTS hstore;"
						"DO $$ BEGIN PERFORM hstore('hello','world'); END $$;"
						"CREATE TABLE IF NOT EXISTS visits (id serial, name text, note text)",
						NULL, &error) != PGLITE_SUCCESS)
		goto cleanup;
	if (pglite_query_params(conn, "INSERT INTO visits(name,note) VALUES ($1,$2) "
							"RETURNING id, name, note", params, 2, &result, &error)
		!= PGLITE_SUCCESS)
		goto cleanup;
	if (pglite_result_row_count(result) == 1 &&
		!strcmp(pglite_value_text(result, 1, 0), params[0]) &&
		pglite_value_is_null(result, 2, 0))
	{
		printf("%s\t%s\tNULL\n", pglite_value_text(result, 0, 0),
			   pglite_value_text(result, 1, 0));
		status = 0;
	}

cleanup:
	if (error)
	{
		fprintf(stderr, "%s\n", error);
		pglite_free_error(error);
	}
	pglite_destroy_result(&result);
	pglite_disconnect(&conn);
	if (db && pglite_shutdown(&db) != PGLITE_SUCCESS)
		return 1;
	return status;
}
