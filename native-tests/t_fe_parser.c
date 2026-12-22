/*
 * t_fe_parser.c - unit tests for the FE protocol parser.
 *
 * Feeds hand-built (and deliberately malformed) FE/BE messages through a
 * socketpair so the parser can be tested without a real backend.
 */

#include "test_util.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "pglite-protocol.h"

typedef struct Capture
{
	int			columns;
	int			rows;
	char		first_name[32];
	char		first_value[32];
	uint32_t	first_oid;
	int			abort_after;
} Capture;

static int
on_columns(void *arg, int32_t n, const char *const *names,
		   const uint32_t *oids)
{
	Capture    *c = (Capture *) arg;

	c->columns++;
	if (n > 0)
	{
		snprintf(c->first_name, sizeof(c->first_name), "%s",
				 names[0] ? names[0] : "");
		c->first_oid = oids[0];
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
	(void) lengths;
	(void) formats;
	c->rows++;
	if (values[0] != NULL)
		snprintf(c->first_value, sizeof(c->first_value), "%s", values[0]);
	if (c->abort_after > 0 && c->rows >= c->abort_after)
		return 1;
	return 0;
}

static void
put16(unsigned char *p, uint16_t v)
{
	p[0] = (unsigned char) (v >> 8);
	p[1] = (unsigned char) v;
}

static void
put32(unsigned char *p, uint32_t v)
{
	p[0] = (unsigned char) (v >> 24);
	p[1] = (unsigned char) (v >> 16);
	p[2] = (unsigned char) (v >> 8);
	p[3] = (unsigned char) v;
}

static void
write_all(int fd, const void *buf, size_t len)
{
	const char *p = (const char *) buf;

	while (len > 0)
	{
		ssize_t		n = write(fd, p, len);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			tu_die("socket write failed");
		p += n;
		len -= (size_t) n;
	}
}

static void
send_msg(int fd, char type, const unsigned char *payload, uint32_t len)
{
	unsigned char header[5];

	header[0] = (unsigned char) type;
	put32(header + 1, len + 4);
	write_all(fd, header, sizeof(header));
	if (len > 0)
		write_all(fd, payload, len);
}

static void
send_row_description(int fd, const char *name, int with_nul)
{
	unsigned char p[64];
	size_t		n = strlen(name);
	size_t		off = 0;

	put16(p + off, 1);
	off += 2;
	memcpy(p + off, name, n);
	off += n;
	if (with_nul)
		p[off++] = '\0';
	put32(p + off, 0);				/* table oid */
	off += 4;
	put16(p + off, 0);				/* attnum */
	off += 2;
	put32(p + off, 23);				/* int4 */
	off += 4;
	put16(p + off, 4);				/* typlen */
	off += 2;
	put32(p + off, 0xffffffff);		/* typmod -1 */
	off += 4;
	put16(p + off, 0);				/* text format */
	off += 2;
	send_msg(fd, 'T', p, (uint32_t) off);
}

static void
send_data_row(int fd, const char *value, int32_t declared_len)
{
	unsigned char p[64];
	size_t		n = strlen(value);
	size_t		off = 0;

	put16(p + off, 1);
	off += 2;
	put32(p + off, (uint32_t) declared_len);
	off += 4;
	memcpy(p + off, value, n);
	off += n;
	send_msg(fd, 'D', p, (uint32_t) off);
}

static void
send_ready(int fd)
{
	send_msg(fd, 'Z', (const unsigned char *) "I", 1);
}

static int
make_pair(int fds[2], pglite_protocol_conn **conn)
{
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0)
		return -1;
	*conn = pglite_protocol_attach_fd(fds[0]);
	return *conn == NULL ? -1 : 0;
}

int
main(void)
{
	int			fds[2];
	pglite_protocol_conn *conn;
	Capture		c;
	char	   *error = NULL;

	/* 1. Well-formed RowDescription + DataRow + CommandComplete + Ready. */
	tu_assert(make_pair(fds, &conn) == 0, "socketpair");
	memset(&c, 0, sizeof(c));
	send_row_description(fds[1], "x", 1);
	send_data_row(fds[1], "42", 2);
	send_msg(fds[1], 'C', (const unsigned char *) "SELECT 1\0", 9);
	send_ready(fds[1]);
	tu_assert(pglite_protocol_read_response(conn, on_columns, &c,
											on_row, &c, &error) == 0,
			  "valid response");
	tu_assert(c.columns == 1 && c.rows == 1, "one column one row");
	tu_assert(strcmp(c.first_name, "x") == 0 && c.first_oid == 23,
			  "column metadata");
	tu_assert(strcmp(c.first_value, "42") == 0, "row value");
	tu_assert(strcmp(pglite_protocol_command_tag(conn), "SELECT 1") == 0,
			  "command tag");
	pglite_protocol_close(&conn);
	close(fds[1]);

	/* 2. RowDescription name without a trailing NUL: must not read OOB. */
	tu_assert(make_pair(fds, &conn) == 0, "socketpair malformed name");
	memset(&c, 0, sizeof(c));
	send_row_description(fds[1], "x", 0);
	send_ready(fds[1]);
	tu_assert(pglite_protocol_read_response(conn, on_columns, &c,
											on_row, &c, &error) != 0,
			  "unterminated name rejected");
	pglite_protocol_close(&conn);
	close(fds[1]);

	/* 3. DataRow length says 10 but only 2 bytes follow. */
	tu_assert(make_pair(fds, &conn) == 0, "socketpair truncated row");
	memset(&c, 0, sizeof(c));
	send_row_description(fds[1], "x", 1);
	send_data_row(fds[1], "42", 10);
	send_ready(fds[1]);
	tu_assert(pglite_protocol_read_response(conn, on_columns, &c,
											on_row, &c, &error) != 0,
			  "truncated row rejected");
	pglite_protocol_close(&conn);
	close(fds[1]);

	/* 4. ErrorResponse keeps SQLSTATE/message and still consumes Ready. */
	tu_assert(make_pair(fds, &conn) == 0, "socketpair error");
	memset(&c, 0, sizeof(c));
	{
		static const unsigned char err[] = "C22012\0Mdivision by zero\0\0";

		send_msg(fds[1], 'E', err, (uint32_t) sizeof(err) - 1);
	}
	send_ready(fds[1]);
	tu_assert(pglite_protocol_read_response(conn, NULL, NULL,
											NULL, NULL, &error) != 0,
			  "error response");
	tu_assert(strcmp(pglite_protocol_sqlstate(conn), "22012") == 0,
			  "sqlstate");
	tu_assert(error != NULL && strstr(error, "division by zero") != NULL,
			  "error message");
	pglite_protocol_free_error(error);
	error = NULL;

	/* The next response on the same connection must still parse. */
	memset(&c, 0, sizeof(c));
	send_row_description(fds[1], "y", 1);
	send_data_row(fds[1], "7", 1);
	send_msg(fds[1], 'C', (const unsigned char *) "SELECT 1\0", 9);
	send_ready(fds[1]);
	tu_assert(pglite_protocol_read_response(conn, on_columns, &c,
											on_row, &c, &error) == 0,
			  "response after error");
	tu_assert(strcmp(c.first_value, "7") == 0, "value after error");
	pglite_protocol_close(&conn);
	close(fds[1]);

	/* 4b. RowDescription claims 0x7FFF columns with no field data. */
	tu_assert(make_pair(fds, &conn) == 0, "socketpair huge count");
	memset(&c, 0, sizeof(c));
	{
		unsigned char p[2];

		put16(p, 0x7fff);
		send_msg(fds[1], 'T', p, 2);
		send_ready(fds[1]);
	}
	tu_assert(pglite_protocol_read_response(conn, on_columns, &c,
											on_row, &c, &error) != 0,
			  "huge column count rejected");
	pglite_protocol_close(&conn);
	close(fds[1]);

	/* 4c. Empty RowDescription payload (len 0 < 2). */
	tu_assert(make_pair(fds, &conn) == 0, "socketpair empty T");
	memset(&c, 0, sizeof(c));
	send_msg(fds[1], 'T', NULL, 0);
	send_ready(fds[1]);
	tu_assert(pglite_protocol_read_response(conn, on_columns, &c,
											on_row, &c, &error) != 0,
			  "empty row description rejected");
	pglite_protocol_close(&conn);
	close(fds[1]);

	/* 4d. Oversized message length (> 1GB) rejected without allocation. */
	tu_assert(make_pair(fds, &conn) == 0, "socketpair oversized");
	memset(&c, 0, sizeof(c));
	{
		unsigned char header[5];

		header[0] = 'D';
		put32(header + 1, 0x7fffffff);
		write_all(fds[1], header, sizeof(header));
	}
	tu_assert(pglite_protocol_read_response(conn, on_columns, &c,
											on_row, &c, &error) != 0,
			  "oversized message rejected");
	pglite_protocol_close(&conn);
	close(fds[1]);

	/* 4e. Notification with truncated payload is skipped, not fatal. */
	tu_assert(make_pair(fds, &conn) == 0, "socketpair bad notify");
	memset(&c, 0, sizeof(c));
	send_row_description(fds[1], "x", 1);
	{
		unsigned char p[3] = {0, 0, 0};	/* pid only, no channel */

		send_msg(fds[1], 'A', p, 3);
	}
	send_data_row(fds[1], "5", 1);
	send_msg(fds[1], 'C', (const unsigned char *) "SELECT 1\0", 9);
	send_ready(fds[1]);
	tu_assert(pglite_protocol_read_response(conn, on_columns, &c,
											on_row, &c, &error) == 0,
			  "truncated notify skipped");
	tu_assert(strcmp(c.first_value, "5") == 0, "row after bad notify");
	pglite_protocol_close(&conn);
	close(fds[1]);

	/* 5. Callback abort drains through ReadyForQuery. */
	tu_assert(make_pair(fds, &conn) == 0, "socketpair abort");
	memset(&c, 0, sizeof(c));
	c.abort_after = 1;
	send_row_description(fds[1], "g", 1);
	send_data_row(fds[1], "1", 1);
	send_data_row(fds[1], "2", 1);
	send_data_row(fds[1], "3", 1);
	send_msg(fds[1], 'C', (const unsigned char *) "SELECT 3\0", 9);
	send_ready(fds[1]);
	tu_assert(pglite_protocol_read_response(conn, on_columns, &c,
											on_row, &c, &error) != 0,
			  "callback abort");
	tu_assert(c.rows == 1, "callback stopped after first row");

	/* Same connection: the three rows and Ready must have been drained. */
	memset(&c, 0, sizeof(c));
	send_row_description(fds[1], "z", 1);
	send_data_row(fds[1], "9", 1);
	send_msg(fds[1], 'C', (const unsigned char *) "SELECT 1\0", 9);
	send_ready(fds[1]);
	tu_assert(pglite_protocol_read_response(conn, on_columns, &c,
											on_row, &c, &error) == 0,
			  "response after abort");
	tu_assert(strcmp(c.first_value, "9") == 0, "value after abort");
	pglite_protocol_close(&conn);
	close(fds[1]);

	return 0;
}
