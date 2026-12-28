/*
 * t_copy_api.c - COPY OUT / COPY IN through the public API.
 */

#include "test_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pglite.h"

typedef struct Sink
{
	char	   *data;
	size_t		len;
	size_t		cap;
	int			abort_after;
	int			calls;
} Sink;

static int
sink_cb(void *arg, const char *data, size_t len)
{
	Sink	   *sink = (Sink *) arg;

	sink->calls++;
	if (sink->abort_after > 0 && sink->calls >= sink->abort_after)
		return 1;

	if (sink->len + len + 1 > sink->cap)
	{
		size_t		cap = sink->cap == 0 ? 256 : sink->cap * 2;

		while (cap < sink->len + len + 1)
			cap *= 2;
		sink->data = (char *) realloc(sink->data, cap);
		if (sink->data == NULL)
			return 1;
		sink->cap = cap;
	}
	memcpy(sink->data + sink->len, data, len);
	sink->len += len;
	sink->data[sink->len] = '\0';
	return 0;
}

typedef struct Source
{
	const char *const *chunks;
	int			index;
	int			abort_at;
} Source;

static int
source_cb(void *arg, const char **data, size_t *len)
{
	Source	   *src = (Source *) arg;

	if (src->abort_at >= 0 && src->index == src->abort_at)
		return -1;
	if (src->chunks[src->index] == NULL)
		return 0;
	*data = src->chunks[src->index++];
	*len = strlen(*data);
	return 1;
}

static void
free_sink(Sink *sink)
{
	free(sink->data);
	memset(sink, 0, sizeof(*sink));
}

int
main(void)
{
	char		prefix[PATH_MAX];
	pglite_database db = NULL;
	pglite_connection conn = NULL;
	pglite_result result = NULL;
	char	   *error = NULL;
	Sink		sink;
	Source		src;
	const char *rows[] = { "1,alice\n", "2,bob\n", NULL };
	const char *bad_rows[] = { "x,broken\n", NULL };

	tu_assert(tu_ensure_dynshmem_dir() == 0, "ensure /tmp/pglite");
	tu_assert(tu_make_temp_prefix(prefix, sizeof(prefix), "copyapi") == 0,
			  "mkdtemp prefix");
	tu_assert(tu_prepare_prefix(prefix, tu_dist_dir()) == 0, "prepare prefix");

	tu_assert(pglite_open(prefix, &db) == PGLITE_SUCCESS, "pglite_open");
	tu_assert(pglite_connect(db, &conn) == PGLITE_SUCCESS, "pglite_connect");

	tu_assert(pglite_exec(conn,
						  "CREATE TABLE copy_t(id int, name text);",
						  NULL, NULL, &error) == PGLITE_SUCCESS,
			  "create table");

	/* COPY FROM STDIN in two chunks. */
	memset(&src, 0, sizeof(src));
	src.chunks = rows;
	src.abort_at = -1;
	tu_assert(pglite_copy_in(conn,
							 "COPY copy_t FROM STDIN WITH (FORMAT csv);",
							 source_cb, &src, &error) == PGLITE_SUCCESS,
			  "copy in csv");
	tu_assert(src.index == 2, "source consumed");

	tu_assert(pglite_query_ex(conn,
							  "SELECT count(*), min(name), max(name) FROM copy_t;",
							  &result, &error) == PGLITE_SUCCESS,
			  "count rows");
	tu_assert(strcmp(pglite_value_text(result, 0, 0), "2") == 0,
			  "two rows");
	tu_assert(strcmp(pglite_value_text(result, 1, 0), "alice") == 0,
			  "min name");
	tu_assert(strcmp(pglite_value_text(result, 2, 0), "bob") == 0,
			  "max name");
	pglite_destroy_result(&result);

	/* COPY TO STDOUT text/CSV. */
	memset(&sink, 0, sizeof(sink));
	tu_assert(pglite_copy_out(conn,
							  "COPY copy_t TO STDOUT WITH (FORMAT csv);",
							  sink_cb, &sink, &error) == PGLITE_SUCCESS,
			  "copy out csv");
	tu_assert(strstr(sink.data, "1,alice") != NULL, "csv row 1");
	tu_assert(strstr(sink.data, "2,bob") != NULL, "csv row 2");
	free_sink(&sink);

	/* COPY (query) TO STDOUT. */
	memset(&sink, 0, sizeof(sink));
	tu_assert(pglite_copy_out(conn,
							  "COPY (SELECT id FROM copy_t ORDER BY id) "
							  "TO STDOUT;",
							  sink_cb, &sink, &error) == PGLITE_SUCCESS,
			  "copy query out");
	tu_assert(strcmp(sink.data, "1\n2\n") == 0, "copy query data");
	free_sink(&sink);

	/* Binary COPY keeps its signature bytes. */
	memset(&sink, 0, sizeof(sink));
	tu_assert(pglite_copy_out(conn,
							  "COPY copy_t TO STDOUT WITH (FORMAT binary);",
							  sink_cb, &sink, &error) == PGLITE_SUCCESS,
			  "copy out binary");
	tu_assert(sink.len >= 11 &&
			  memcmp(sink.data, "PGCOPY\n\377\r\n\0", 11) == 0,
			  "binary signature");
	free_sink(&sink);

	/* Server error is surfaced and the session recovers. */
	memset(&sink, 0, sizeof(sink));
	tu_assert(pglite_copy_out(conn,
							  "COPY no_such_table TO STDOUT;",
							  sink_cb, &sink, &error) == PGLITE_ERROR,
			  "copy out missing table fails");
	tu_assert(error != NULL && strstr(error, "no_such_table") != NULL,
			  "copy out error message");
	pglite_free_error(error);
	error = NULL;
	free_sink(&sink);
	tu_assert(pglite_query_ex(conn, "SELECT 1;", &result, &error) ==
			  PGLITE_SUCCESS, "recover after copy out error");
	pglite_destroy_result(&result);

	/* Consumer abort drains the COPY and keeps the session usable. */
	memset(&sink, 0, sizeof(sink));
	sink.abort_after = 1;
	tu_assert(pglite_copy_out(conn,
							  "COPY (SELECT g FROM generate_series(1, 100) g) "
							  "TO STDOUT;",
							  sink_cb, &sink, &error) == PGLITE_ERROR,
			  "copy out abort");
	pglite_free_error(error);
	error = NULL;
	free_sink(&sink);
	tu_assert(pglite_query_ex(conn, "SELECT 2;", &result, &error) ==
			  PGLITE_SUCCESS, "recover after copy abort");
	pglite_destroy_result(&result);

	/* COPY IN validation error is surfaced. */
	memset(&src, 0, sizeof(src));
	src.chunks = bad_rows;
	src.abort_at = -1;
	tu_assert(pglite_copy_in(conn,
							 "COPY copy_t FROM STDIN WITH (FORMAT csv);",
							 source_cb, &src, &error) == PGLITE_ERROR,
			  "copy in bad row fails");
	pglite_free_error(error);
	error = NULL;
	tu_assert(pglite_query_ex(conn, "SELECT 3;", &result, &error) ==
			  PGLITE_SUCCESS, "recover after copy in error");
	pglite_destroy_result(&result);

	/* Source abort sends CopyFail. */
	memset(&src, 0, sizeof(src));
	src.chunks = rows;
	src.abort_at = 0;
	tu_assert(pglite_copy_in(conn,
							 "COPY copy_t FROM STDIN WITH (FORMAT csv);",
							 source_cb, &src, &error) == PGLITE_ERROR,
			  "copy in source abort");
	pglite_free_error(error);
	error = NULL;
	tu_assert(pglite_query_ex(conn, "SELECT 4;", &result, &error) ==
			  PGLITE_SUCCESS, "recover after copy source abort");
	pglite_destroy_result(&result);

	/* The result-set API still rejects COPY explicitly. */
	tu_assert(pglite_query_ex(conn, "COPY copy_t TO STDOUT;",
							  &result, &error) == PGLITE_ERROR,
			  "query API still rejects COPY");
	tu_assert(error != NULL && strstr(error, "COPY") != NULL,
			  "copy rejection message");
	pglite_free_error(error);
	error = NULL;

	pglite_disconnect(&conn);
	tu_assert(pglite_shutdown(&db) == PGLITE_SUCCESS, "shutdown before cleanup");
	tu_rm_rf(prefix);
	return 0;
}
