/*
 * t_wire_mode.c - standard FE client over a Unix socket.
 */

#include "test_util.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "pglite.h"

static int
read_full(int fd, void *buf, size_t len)
{
	char *p = (char *) buf;

	while (len > 0)
	{
		ssize_t n = read(fd, p, len);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;
		p += n;
		len -= (size_t) n;
	}
	return 0;
}

static int
send_all(int fd, const void *buf, size_t len)
{
	const char *p = (const char *) buf;

	while (len > 0)
	{
		ssize_t n = write(fd, p, len);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;
		p += n;
		len -= (size_t) n;
	}
	return 0;
}

static int
read_message(int fd, char *type, unsigned char *payload, size_t cap,
			 size_t *out_len)
{
	unsigned char header[5];
	uint32_t len;

	if (read_full(fd, header, 1) != 0)
		return -1;
	*type = (char) header[0];
	if (read_full(fd, header, 4) != 0)
		return -1;
	len = ((uint32_t) header[0] << 24) | ((uint32_t) header[1] << 16) |
		((uint32_t) header[2] << 8) | (uint32_t) header[3];
	if (len < 4)
		return -1;
	len -= 4;
	if (len > cap)
		return -1;
	if (read_full(fd, payload, len) != 0)
		return -1;
	*out_len = len;
	return 0;
}

static int
send_startup(int fd)
{
	unsigned char msg[64];
	uint32_t len;
	size_t off = 8;

	memcpy(msg + off, "user", 5);
	off += 5;
	memcpy(msg + off, "postgres", 9);
	off += 9;
	memcpy(msg + off, "database", 9);
	off += 9;
	memcpy(msg + off, "postgres", 9);
	off += 9;
	msg[off++] = '\0';

	len = (uint32_t) off;
	msg[0] = (unsigned char) (len >> 24);
	msg[1] = (unsigned char) (len >> 16);
	msg[2] = (unsigned char) (len >> 8);
	msg[3] = (unsigned char) len;
	msg[4] = 0; msg[5] = 3; msg[6] = 0; msg[7] = 0;
	return send_all(fd, msg, (size_t) len);
}

static int
send_query(int fd, const char *sql)
{
	unsigned char msg[256];
	size_t sql_len = strlen(sql) + 1;
	uint32_t len = (uint32_t) (4 + sql_len);

	msg[0] = 'Q';
	msg[1] = (unsigned char) (len >> 24);
	msg[2] = (unsigned char) (len >> 16);
	msg[3] = (unsigned char) (len >> 8);
	msg[4] = (unsigned char) len;
	memcpy(msg + 5, sql, sql_len);
	return send_all(fd, msg, 1 + len);
}

static int
wait_ready(int fd, char *first_value, size_t cap)
{
	char type;
	unsigned char payload[4096];
	size_t len;

	if (first_value != NULL && cap > 0)
		first_value[0] = '\0';

	for (;;)
	{
		if (read_message(fd, &type, payload, sizeof(payload), &len) != 0)
			return -1;
		if (type == 'E')
			return -1;
		if (type == 'D' && first_value != NULL && cap > 0 && len >= 6)
		{
			int32_t vlen = (int32_t) (((uint32_t) payload[2] << 24) |
									  ((uint32_t) payload[3] << 16) |
									  ((uint32_t) payload[4] << 8) |
									  (uint32_t) payload[5]);
			size_t copy = (size_t) (vlen >= 0 ? vlen : 0);
			if (copy >= cap)
				copy = cap - 1;
			if (copy > 0)
				memcpy(first_value, payload + 6, copy);
			first_value[copy] = '\0';
		}
		if (type == 'Z')
			return 0;
	}
}

int
main(void)
{
	char prefix[PATH_MAX];
	char socket_path[108];
	pglite_database db = NULL;
	pglite_connection conn = NULL;
	char *error = NULL;
	struct sockaddr_un addr;
	int fd;
	char value[64];

	tu_assert(tu_ensure_dynshmem_dir() == 0, "ensure /tmp/pglite");
	tu_assert(tu_make_temp_prefix(prefix, sizeof(prefix), "wire") == 0,
			  "mkdtemp prefix");
	tu_assert(tu_prepare_prefix(prefix, tu_dist_dir()) == 0, "prepare prefix");
	tu_assert(pglite_open(prefix, &db) == PGLITE_SUCCESS, "pglite_open");
	tu_assert(pglite_connect(db, &conn) == PGLITE_SUCCESS, "pglite_connect");

	snprintf(socket_path, sizeof(socket_path), "/tmp/pglite-wire-%ld.sock",
			 (long) getpid());
	tu_assert(tu_write_file(socket_path, "keep") == 0, "path fixture");
	tu_assert(pglite_wire_start(conn, socket_path, &error) == PGLITE_ERROR &&
			  access(socket_path, F_OK) == 0, "do not unlink existing file");
	pglite_free_error(error);
	error = NULL;
	unlink(socket_path);
	tu_assert(pglite_wire_start(conn, socket_path, &error) == PGLITE_SUCCESS,
			  "wire start");
	if (error)
		pglite_free_error(error);

	tu_assert(pglite_query(conn, "SELECT 1", NULL) == PGLITE_ERROR, "wire owns socket");
	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	tu_assert(fd >= 0, "client socket");
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", socket_path);
	tu_assert(connect(fd, (struct sockaddr *) &addr, sizeof(addr)) == 0,
			  "client connect");
	tu_assert(send_startup(fd) == 0, "startup packet");
	tu_assert(wait_ready(fd, NULL, 0) == 0, "startup ready");

	tu_assert(send_query(fd, "SELECT 1 + 1;") == 0, "query");
	tu_assert(wait_ready(fd, value, sizeof(value)) == 0, "query ready");
	tu_assert(strcmp(value, "2") == 0, "query value");

	tu_assert(send_query(fd, "SELECT 1 / 0;") == 0, "error query");
	tu_assert(wait_ready(fd, NULL, 0) != 0, "error query failed");

	/* Terminate. */
	{
		unsigned char term[5] = {'X', 0, 0, 0, 4};
		(void) send_all(fd, term, sizeof(term));
	}
	close(fd);

	/* A client that stalls halfway through startup must not block stop. */
	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	tu_assert(fd >= 0 && connect(fd, (struct sockaddr *) &addr, sizeof(addr)) == 0,
			  "partial startup connect");
	tu_assert(send_all(fd, "\0", 1) == 0, "partial startup header");
	usleep(100000);
	pglite_wire_stop(conn);
	close(fd);
	tu_assert(pglite_query(conn, "SELECT 1", NULL) == PGLITE_SUCCESS, "session returned");
	pglite_disconnect(&conn);
	tu_assert(pglite_shutdown(&db) == PGLITE_SUCCESS, "shutdown before cleanup");
	unlink(socket_path);
	tu_rm_rf(prefix);
	return 0;
}
