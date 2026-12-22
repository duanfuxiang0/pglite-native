/*
 * t_protocol_poc.c - Phase 1 proof of concept for the embedded FE/BE engine.
 *
 * Starts a real PostgreSQL PostgresMain() remote-protocol loop on a backend
 * thread, talks to it over a socketpair with a minimal C frontend, and checks
 * simple query, row data and error recovery.
 */

#include "test_util.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "pglite-native.h"

static int
read_full(int fd, void *buf, size_t len)
{
	char *p = (char *) buf;

	while (len > 0)
	{
		ssize_t n = read(fd, p, len);

		if (n <= 0)
			return -1;
		p += n;
		len -= (size_t) n;
	}
	return 0;
}

static int
send_full(int fd, const void *buf, size_t len)
{
	const char *p = (const char *) buf;

	while (len > 0)
	{
		ssize_t n = write(fd, p, len);

		if (n <= 0)
			return -1;
		p += n;
		len -= (size_t) n;
	}
	return 0;
}

static uint32_t
be32(const unsigned char *p)
{
	return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16) |
		((uint32_t) p[2] << 8) | (uint32_t) p[3];
}

static int
read_message(int fd, char *type, unsigned char **payload, uint32_t *payload_len)
{
	unsigned char header[5];
	uint32_t len;

	if (read_full(fd, header, 1) != 0)
		return -1;
	*type = (char) header[0];

	if (read_full(fd, header, 4) != 0)
		return -1;
	len = be32(header);
	if (len < 4)
		return -1;

	*payload_len = len - 4;
	*payload = (unsigned char *) malloc(*payload_len + 1);
	if (*payload == NULL)
		return -1;
	if (read_full(fd, *payload, *payload_len) != 0)
	{
		free(*payload);
		*payload = NULL;
		return -1;
	}
	(*payload)[*payload_len] = '\0';
	return 0;
}

static void
print_error_response(const unsigned char *payload, uint32_t len)
{
	uint32_t i = 0;

	while (i < len && payload[i] != 0)
	{
		char field = (char) payload[i++];
		const char *value = (const char *) payload + i;
		size_t vlen = strlen(value);

		fprintf(stderr, "    %c: %s\n", field, value);
		i += (uint32_t) vlen + 1;
	}
}

static void
put_be16(unsigned char *p, uint16_t v)
{
	p[0] = (unsigned char) (v >> 8);
	p[1] = (unsigned char) v;
}

static void
put_be32(unsigned char *p, uint32_t v)
{
	p[0] = (unsigned char) (v >> 24);
	p[1] = (unsigned char) (v >> 16);
	p[2] = (unsigned char) (v >> 8);
	p[3] = (unsigned char) v;
}

static int
send_msg(int fd, char type, const unsigned char *payload, uint32_t payload_len)
{
	unsigned char header[5];
	uint32_t len = payload_len + 4;

	header[0] = (unsigned char) type;
	put_be32(header + 1, len);

	if (send_full(fd, header, sizeof(header)) != 0)
		return -1;
	if (payload_len > 0 && send_full(fd, payload, payload_len) != 0)
		return -1;
	return 0;
}

/*
 * Extended protocol: Parse/Bind/Execute/Sync for
 *   SELECT $1::int + $2::int
 * with two text parameters and a binary int4 result.
 */
static int
run_extended_sum(int fd, int binary_result)
{
	unsigned char payload[512];
	size_t off = 0;
	const char *sql = "SELECT $1::int + $2::int AS sum;";
	const char *stmt = "";
	const char *portal = "";
	const char *p1 = "20";
	const char *p2 = "22";
	uint32_t n;
	char type;
	unsigned char *msg = NULL;
	uint32_t msg_len;
	int saw_row = 0;
	int value_ok = 0;

	/* Parse */
	off = 0;
	memcpy(payload + off, stmt, strlen(stmt) + 1);
	off += strlen(stmt) + 1;
	memcpy(payload + off, sql, strlen(sql) + 1);
	off += strlen(sql) + 1;
	put_be16(payload + off, 2);
	off += 2;
	put_be32(payload + off, 23);	/* int4 */
	off += 4;
	put_be32(payload + off, 23);
	off += 4;
	if (send_msg(fd, 'P', payload, (uint32_t) off) != 0)
		return -1;

	/* Bind: text params, optional binary result */
	off = 0;
	memcpy(payload + off, portal, strlen(portal) + 1);
	off += strlen(portal) + 1;
	memcpy(payload + off, stmt, strlen(stmt) + 1);
	off += strlen(stmt) + 1;
	put_be16(payload + off, 0);	/* no per-param format codes => text */
	off += 2;
	put_be16(payload + off, 2);
	off += 2;
	put_be32(payload + off, (uint32_t) strlen(p1));
	off += 4;
	memcpy(payload + off, p1, strlen(p1));
	off += strlen(p1);
	put_be32(payload + off, (uint32_t) strlen(p2));
	off += 4;
	memcpy(payload + off, p2, strlen(p2));
	off += strlen(p2);
	put_be16(payload + off, 1);
	off += 2;
	put_be16(payload + off, (uint16_t) (binary_result ? 1 : 0));
	off += 2;
	if (send_msg(fd, 'B', payload, (uint32_t) off) != 0)
		return -1;

	/* Execute */
	off = 0;
	memcpy(payload + off, portal, strlen(portal) + 1);
	off += strlen(portal) + 1;
	put_be32(payload + off, 0);
	off += 4;
	if (send_msg(fd, 'E', payload, (uint32_t) off) != 0)
		return -1;

	/* Sync */
	if (send_msg(fd, 'S', NULL, 0) != 0)
		return -1;

	for (;;)
	{
		if (read_message(fd, &type, &msg, &msg_len) != 0)
			return -1;

		if (type == 'E')
		{
			fprintf(stderr, "extended query error:\n");
			print_error_response(msg, msg_len);
			free(msg);
			return -1;
		}

		if (type == 'D' && msg_len >= 6)
		{
			int32_t vlen = (int32_t) be32(msg + 2);

			saw_row = 1;
			if (vlen == 2 && !binary_result)
			{
				if (memcmp(msg + 6, "42", 2) == 0)
					value_ok = 1;
			}
			else if (vlen == 4 && binary_result)
			{
				if (be32(msg + 6) == 42)
					value_ok = 1;
			}
		}

		free(msg);
		msg = NULL;
		n = msg_len;

		if (type == 'Z')
			break;
	}

	(void) n;
	return saw_row && value_ok ? 0 : -1;
}

static int
send_query(int fd, const char *sql)
{
	size_t sql_len = strlen(sql) + 1;
	uint32_t len = (uint32_t) (4 + sql_len);
	unsigned char *msg = (unsigned char *) malloc(1 + len);
	int rc;

	if (msg == NULL)
		return -1;

	msg[0] = 'Q';
	msg[1] = (unsigned char) (len >> 24);
	msg[2] = (unsigned char) (len >> 16);
	msg[3] = (unsigned char) (len >> 8);
	msg[4] = (unsigned char) len;
	memcpy(msg + 5, sql, sql_len);

	rc = send_full(fd, msg, 1 + len);
	free(msg);
	return rc;
}

/*
 * Read until ReadyForQuery.  Returns 0 on success, -1 on protocol error.
 * If out_value is non-NULL, the first DataRow's first column is copied there.
 */
static int
read_until_ready(int fd, char *out_value, size_t out_value_len,
				 char *out_sqlstate, size_t sqlstate_len)
{
	char type;
	unsigned char *payload = NULL;
	uint32_t len;
	int saw_error = 0;

	if (out_value != NULL && out_value_len > 0)
		out_value[0] = '\0';
	if (out_sqlstate != NULL && sqlstate_len > 0)
		out_sqlstate[0] = '\0';

	for (;;)
	{
		if (read_message(fd, &type, &payload, &len) != 0)
			return -1;

		if (type == 'E')
		{
			uint32_t i = 0;

			saw_error = 1;
			fprintf(stderr, "server error:\n");
			print_error_response(payload, len);
			while (i < len && payload[i] != 0)
			{
				char field = (char) payload[i++];
				const char *value = (const char *) payload + i;
				size_t vlen = strlen(value);

				if (field == 'C' && out_sqlstate != NULL &&
					sqlstate_len > 0)
					snprintf(out_sqlstate, sqlstate_len, "%s", value);
				i += (uint32_t) vlen + 1;
			}
		}
		else if (type == 'D' && out_value != NULL && out_value_len > 0)
		{
			if (len >= 6)
			{
				int32_t vlen = (int32_t) be32(payload + 2);

				if (vlen >= 0 && (uint32_t) (6 + vlen) <= len)
				{
					size_t copy = (size_t) vlen;

					if (copy >= out_value_len)
						copy = out_value_len - 1;
					memcpy(out_value, payload + 6, copy);
					out_value[copy] = '\0';
				}
			}
		}
		else if (type == 'S' || type == 'K' || type == 'N' ||
				 type == 'T' || type == 'C' || type == 'I' ||
				 type == 'A')
		{
			/* startup/informational messages: ignore for the PoC */
		}

		free(payload);
		payload = NULL;

		if (type == 'Z')
			return saw_error ? -1 : 0;
	}
}

static void
expect_value(int fd, const char *sql, const char *expected)
{
	char value[256];
	char sqlstate[16];

	if (send_query(fd, sql) != 0)
		tu_die("send_query failed");
	if (read_until_ready(fd, value, sizeof(value), sqlstate, sizeof(sqlstate)) != 0)
	{
		fprintf(stderr, "FAIL: query failed: %s (sqlstate=%s)\n", sql, sqlstate);
		exit(EXIT_FAILURE);
	}
	if (strcmp(value, expected) != 0)
	{
		fprintf(stderr, "FAIL: query %s returned \"%s\", expected \"%s\"\n",
				sql, value, expected);
		exit(EXIT_FAILURE);
	}
	printf("  ok: %s -> %s\n", sql, value);
}

int
main(void)
{
	char prefix[PATH_MAX];
	int fd;
	char value[256];
	char sqlstate[16];

	tu_assert(tu_ensure_dynshmem_dir() == 0, "ensure /tmp/pglite");
	tu_assert(tu_make_temp_prefix(prefix, sizeof(prefix), "protocol") == 0,
			  "mkdtemp prefix");
	tu_assert(tu_prepare_prefix(prefix, tu_dist_dir()) == 0, "prepare prefix");

	fd = pgl_native_embedded_start(prefix, "template1");
	if (fd < 0)
		tu_die("pgl_native_embedded_start failed");

	/* Startup: AuthenticationOk, ParameterStatus, BackendKeyData, Ready. */
	if (read_until_ready(fd, NULL, 0, NULL, 0) != 0)
		tu_die("startup handshake failed");
	printf("  ok: startup handshake\n");

	expect_value(fd, "SELECT 1 + 1 AS sum;", "2");
	expect_value(fd, "SELECT current_database();", "template1");
	expect_value(fd, "SELECT current_user;", "postgres");

	/* Error then recovery on the same connection. */
	if (send_query(fd, "SELECT 1 / 0;") != 0)
		tu_die("send_query failed");
	if (read_until_ready(fd, value, sizeof(value), sqlstate, sizeof(sqlstate)) == 0)
		tu_die("1/0 should have failed");
	if (strcmp(sqlstate, "22012") != 0)
	{
		fprintf(stderr, "FAIL: expected SQLSTATE 22012, got %s\n", sqlstate);
		exit(EXIT_FAILURE);
	}
	printf("  ok: 1/0 -> SQLSTATE 22012\n");

	expect_value(fd, "SELECT 42;", "42");

	if (run_extended_sum(fd, 0) != 0)
		tu_die("extended text query failed");
	printf("  ok: extended Parse/Bind/Execute (text) -> 42\n");

	if (run_extended_sum(fd, 1) != 0)
		tu_die("extended binary query failed");
	printf("  ok: extended Parse/Bind/Execute (binary int4) -> 42\n");

	tu_assert(pgl_native_embedded_stop() == 0, "embedded stop");
	tu_rm_rf(prefix);
	return 0;
}
