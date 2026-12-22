/*
 * t_extended_api.c - library-level extended query protocol.
 */

#include "test_util.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pglite-protocol.h"

typedef struct Capture
{
	int			columns;
	int			rows;
	char		name[32];
	uint32_t	oid;
	int16_t		format;
	int32_t		len;
	unsigned char data[64];
} Capture;

static int
on_columns(void *arg, int32_t n, const char *const *names,
		   const uint32_t *oids)
{
	Capture    *c = (Capture *) arg;

	c->columns++;
	if (n > 0)
	{
		snprintf(c->name, sizeof(c->name), "%s", names[0] ? names[0] : "");
		c->oid = oids[0];
	}
	return 0;
}

static int
on_row(void *arg, int32_t n, const char *const *names, const uint32_t *oids,
	   const char *const *values, const int32_t *lengths,
	   const int16_t *formats)
{
	Capture    *c = (Capture *) arg;

	(void) n;
	(void) names;
	(void) oids;
	c->rows++;
	c->format = formats[0];
	c->len = lengths[0];
	if (values[0] != NULL && lengths[0] >= 0 &&
		(size_t) lengths[0] < sizeof(c->data))
		memcpy(c->data, values[0], (size_t) lengths[0]);
	return 0;
}

static uint32_t
be32(const unsigned char *p)
{
	return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16) |
		((uint32_t) p[2] << 8) | (uint32_t) p[3];
}

static void
run_text(pglite_protocol_conn *conn, const char *sql,
		 const pglite_protocol_param *params, int32_t nparams,
		 const char *expected)
{
	Capture		c;
	char	   *error = NULL;

	memset(&c, 0, sizeof(c));
	{
		int rc = pglite_protocol_exec_params(conn, sql, params, nparams, 0,
											 on_columns, &c,
											 on_row, &c, &error);
		if (rc != 0)
			fprintf(stderr, "extended text query failed: sqlstate=%s err=%s\n",
					pglite_protocol_sqlstate(conn),
					error ? error : "(none)");
		tu_assert(rc == 0, "extended text query");
	}
	tu_assert(c.rows == 1 && c.len == (int32_t) strlen(expected),
			  "extended text row");
	tu_assert(memcmp(c.data, expected, (size_t) c.len) == 0,
			  "extended text value");
}

int
main(void)
{
	char		prefix[PATH_MAX];
	pglite_protocol_conn *conn = NULL;
	pglite_protocol_param params[2];
	Capture		c;
	char	   *error = NULL;
	unsigned char int4[4] = {0, 0, 0, 42};

	tu_assert(tu_ensure_dynshmem_dir() == 0, "ensure /tmp/pglite");
	tu_assert(tu_make_temp_prefix(prefix, sizeof(prefix), "extapi") == 0,
			  "mkdtemp prefix");
	tu_assert(tu_prepare_prefix(prefix, tu_dist_dir()) == 0, "prepare prefix");
	tu_assert(pglite_protocol_open(prefix, "template1", &conn) == 0,
			  "protocol open");

	/* Two text parameters. */
	memset(params, 0, sizeof(params));
	params[0].value = "20";
	params[0].len = 2;
	params[0].oid = 23;
	params[1].value = "22";
	params[1].len = 2;
	params[1].oid = 23;
	run_text(conn, "SELECT $1::int + $2::int;", params, 2, "42");

	/* Parameter containing a quote must not be interpreted as SQL. */
	memset(params, 0, sizeof(params));
	params[0].value = "O'Brien";
	params[0].len = 7;
	params[0].oid = 25;
	run_text(conn, "SELECT $1::text;", params, 1, "O'Brien");

	/* NULL parameter. */
	memset(params, 0, sizeof(params));
	params[0].value = NULL;
	params[0].oid = 25;
	run_text(conn, "SELECT $1::text IS NULL;", params, 1, "t");

	/* Binary result format. */
	memset(&c, 0, sizeof(c));
	tu_assert(pglite_protocol_exec_params(conn, "SELECT 42::int4;",
										  NULL, 0, 1,
										  on_columns, &c,
										  on_row, &c, &error) == 0,
			  "binary result query");
	tu_assert(c.rows == 1 && c.format == 1 && c.len == 4,
			  "binary result metadata");
	tu_assert(be32(c.data) == 42, "binary result value");

	/* Binary parameter. */
	memset(params, 0, sizeof(params));
	params[0].value = (const char *) int4;
	params[0].len = 4;
	params[0].format = 1;
	params[0].oid = 23;
	run_text(conn, "SELECT $1::int;", params, 1, "42");

	/* Bad text input: server error, then recovery. */
	memset(params, 0, sizeof(params));
	params[0].value = "x";
	params[0].len = 1;
	params[0].oid = 23;
	memset(&c, 0, sizeof(c));
	tu_assert(pglite_protocol_exec_params(conn, "SELECT $1::int;",
										  params, 1, 0,
										  on_columns, &c,
										  on_row, &c, &error) != 0,
			  "bad parameter fails");
	tu_assert(strcmp(pglite_protocol_sqlstate(conn), "22P02") == 0,
			  "invalid text representation sqlstate");
	pglite_protocol_free_error(error);
	error = NULL;

	memset(&c, 0, sizeof(c));
	tu_assert(pglite_protocol_query(conn, "SELECT 7;", on_row, &c, &error) == 0,
			  "recovery after extended error");
	tu_assert(c.rows == 1 && c.len == 1 && c.data[0] == '7',
			  "recovery value");

	tu_assert(pglite_protocol_close(&conn) == 0, "close");
	tu_rm_rf(prefix);
	return 0;
}
