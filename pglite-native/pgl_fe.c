/*
 * pgl_fe.c - minimal C frontend for the embedded PostgreSQL backend.
 *
 * This is the reusable FE client: it speaks real FE/BE protocol messages over
 * the socketpair created by pgl_embedded.c.  It intentionally does not know
 * SQL semantics or PostgreSQL types; it only frames messages, parses row
 * descriptions/data rows, and surfaces ErrorResponse fields.
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../pglite/includes/pglite-native.h"
#include "frontend.h"

#define PGL_PROTO_ERRBUF 1024

typedef struct FeNotify
{
	char	   *channel;
	char	   *payload;
	struct FeNotify *next;
} FeNotify;

struct pglite_protocol_conn
{
	int			fd;
	bool		owns_backend;
	char		transaction_status;
	char		sqlstate[6];
	char		error[PGL_PROTO_ERRBUF];
	char		error_severity[16];
	char		error_detail[PGL_PROTO_ERRBUF];
	char		error_hint[PGL_PROTO_ERRBUF];
	int32_t		error_position;
	char		command_tag[64];
	int16_t		result_format;
	FeNotify   *notify_head;
	FeNotify   *notify_tail;

	/* Cached RowDescription/DataRow buffers, reused across queries. */
	int32_t		column_count;
	char	  **names;
	uint32_t   *oids;
	char	  **values;
	int32_t   *lengths;
	int16_t   *formats;
};

char
pglite_frontend_transaction_status(const pglite_protocol_conn *conn)
{
	return conn->transaction_status;
}

static void fe_free_columns(pglite_protocol_conn *conn);
static void fe_free_values(pglite_protocol_conn *conn);

static int
fe_read_full(int fd, void *buf, size_t len)
{
	char	   *p = (char *) buf;

	while (len > 0)
	{
		ssize_t		n = read(fd, p, len);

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
fe_write_full(int fd, const void *buf, size_t len)
{
	const char *p = (const char *) buf;

	while (len > 0)
	{
		ssize_t		n = send(fd, p, len, MSG_NOSIGNAL);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;
		p += n;
		len -= (size_t) n;
	}
	return 0;
}

static uint32_t
fe_be32(const unsigned char *p)
{
	return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16) |
		((uint32_t) p[2] << 8) | (uint32_t) p[3];
}

static void
fe_put_be32(unsigned char *p, uint32_t v)
{
	p[0] = (unsigned char) (v >> 24);
	p[1] = (unsigned char) (v >> 16);
	p[2] = (unsigned char) (v >> 8);
	p[3] = (unsigned char) v;
}

static int
fe_read_message(int fd, char *type, unsigned char **payload, uint32_t *len)
{
	unsigned char header[5];
	uint32_t	msg_len;

	if (fe_read_full(fd, header, sizeof(header)) != 0)
		return -1;
	*type = (char) header[0];

	msg_len = fe_be32(header + 1);
	if (msg_len < 4 || msg_len > 1024u * 1024u * 1024u)
		return -1;				/* protocol max message size is 1GB */

	*len = msg_len - 4;
	*payload = (unsigned char *) malloc(*len + 1);
	if (*payload == NULL)
		return -1;
	if (fe_read_full(fd, *payload, *len) != 0)
	{
		free(*payload);
		*payload = NULL;
		return -1;
	}
	(*payload)[*len] = '\0';
	return 0;
}

static int
fe_send_message(int fd, char type, const unsigned char *payload, uint32_t len)
{
	unsigned char header[5];

	header[0] = (unsigned char) type;
	fe_put_be32(header + 1, len + 4);
	if (fe_write_full(fd, header, sizeof(header)) != 0)
		return -1;
	if (len > 0 && fe_write_full(fd, payload, len) != 0)
		return -1;
	return 0;
}

static int
fe_send_query(int fd, const char *sql)
{
	size_t		sql_len = strlen(sql) + 1;
	if (sql_len > INT32_MAX - 4)
		return -1;
	return fe_send_message(fd, 'Q', (const unsigned char *) sql, (uint32_t) sql_len);
}

static void
fe_store_error(pglite_protocol_conn *conn, const unsigned char *payload,
			   uint32_t len)
{
	uint32_t	i = 0;

	conn->sqlstate[0] = '\0';
	conn->error[0] = '\0';
	conn->error_severity[0] = '\0';
	conn->error_detail[0] = '\0';
	conn->error_hint[0] = '\0';
	conn->error_position = 0;

	while (i < len && payload[i] != 0)
	{
		char		field = (char) payload[i++];
		const char *value = (const char *) payload + i;
		size_t		vlen = strlen(value);

		switch (field)
		{
			case 'C':
				snprintf(conn->sqlstate, sizeof(conn->sqlstate), "%s", value);
				break;
			case 'M':
				snprintf(conn->error, sizeof(conn->error), "%s", value);
				break;
			case 'S':
				snprintf(conn->error_severity, sizeof(conn->error_severity),
						 "%s", value);
				break;
			case 'D':
				snprintf(conn->error_detail, sizeof(conn->error_detail),
						 "%s", value);
				break;
			case 'H':
				snprintf(conn->error_hint, sizeof(conn->error_hint),
						 "%s", value);
				break;
			case 'P':
				conn->error_position = (int32_t) strtol(value, NULL, 10);
				break;
			default:
				break;
		}
		i += (uint32_t) vlen + 1;
	}
}

static void
fe_free_columns(pglite_protocol_conn *conn)
{
	/* Values belong to the old row description. Free before changing n. */
	fe_free_values(conn);
	if (conn->names != NULL)
	{
		for (int32_t c = 0; c < conn->column_count; c++)
			free(conn->names[c]);
		free(conn->names);
		conn->names = NULL;
	}
	free(conn->oids);
	conn->oids = NULL;
	conn->column_count = 0;
}

static void
fe_free_values(pglite_protocol_conn *conn)
{
	if (conn->values != NULL)
	{
		for (int32_t c = 0; c < conn->column_count; c++)
			free(conn->values[c]);
		free(conn->values);
		conn->values = NULL;
	}
	free(conn->lengths);
	conn->lengths = NULL;
	free(conn->formats);
	conn->formats = NULL;
}

/*
 * Read one query response.  Returns 0 on CommandComplete + ReadyForQuery,
 * -1 on ErrorResponse or protocol failure.  ErrorResponse is followed by
 * ReadyForQuery, so we keep reading until 'Z' to leave the socket clean for
 * the next query.
 */
static int
fe_read_query_response(pglite_protocol_conn *conn,
					   pglite_protocol_columns_callback columns_cb,
					   void *columns_arg,
					   pglite_protocol_row_callback callback,
					   void *arg,
					   pglite_protocol_command_callback command_cb,
					   void *command_arg)
{
	char		type;
	unsigned char *payload = NULL;
	uint32_t	len;
	int			rc = 0;
	int			saw_error = 0;
	int			aborted = 0;

	for (;;)
	{
		if (fe_read_message(conn->fd, &type, &payload, &len) != 0)
		{
			rc = -1;
			break;
		}

		switch (type)
		{
			case 'T':			/* RowDescription */
				{
					uint32_t	i = 2;
					int32_t		n;
					int			malformed = 0;

					if (len < 2)
					{
						rc = -1;
						break;
					}
					n = (payload[0] << 8) | payload[1];
					fe_free_columns(conn);
					conn->column_count = n;
					conn->names = (char **) calloc((size_t) (n > 0 ? n : 1),
												   sizeof(char *));
					conn->oids = (uint32_t *) calloc((size_t) (n > 0 ? n : 1),
													  sizeof(uint32_t));
					if (conn->names == NULL || conn->oids == NULL)
					{
						rc = -1;
						break;
					}
					for (int32_t c = 0; c < n; c++)
					{
						const char *name;
						size_t		name_len;

						if (i >= len)
						{
							malformed = 1;
							break;
						}
						name = (const char *) payload + i;
						name_len = strnlen(name, len - i);
						if (name_len == (size_t) (len - i))
						{
							malformed = 1;
							break;
						}
						i += (uint32_t) name_len + 1;
						conn->names[c] = strdup(name);
						if (conn->names[c] == NULL || i + 18 > len)
						{
							malformed = 1;
							break;
						}
						/* table oid(4) attnum(2) type oid(4) typlen(2) typmod(4) format(2) */
						conn->oids[c] = fe_be32(payload + i + 6);
						i += 18;
					}
					if (malformed)
						rc = -1;
					else if (!aborted && columns_cb != NULL &&
							 columns_cb(columns_arg, n,
										(const char *const *) conn->names,
										conn->oids) != 0)
						aborted = 1;
					break;
				}

			case 'D':			/* DataRow */
				{
					int32_t		n;
					uint32_t	i = 2;
					int			malformed = 0;

					if (len < 2)
					{
						rc = -1;
						break;
					}
					n = (payload[0] << 8) | payload[1];
					if (n != conn->column_count)
					{
						rc = -1;
						break;
					}
					fe_free_values(conn);
					conn->values = (char **) calloc((size_t) (n > 0 ? n : 1),
												   sizeof(char *));
					conn->lengths = (int32_t *) calloc((size_t) (n > 0 ? n : 1),
													 sizeof(int32_t));
					conn->formats = (int16_t *) calloc((size_t) (n > 0 ? n : 1),
													 sizeof(int16_t));
					if (conn->values == NULL || conn->lengths == NULL ||
						conn->formats == NULL)
					{
						rc = -1;
						break;
					}
					for (int32_t c = 0; c < n; c++)
					{
						int32_t		vlen;

						if (i + 4 > len)
						{
							malformed = 1;
							break;
						}
						vlen = (int32_t) fe_be32(payload + i);
						i += 4;
						conn->formats[c] = conn->result_format;
						if (vlen < 0)
						{
							conn->values[c] = NULL;
							conn->lengths[c] = 0;
							continue;
						}
						if ((uint32_t) vlen > len - i)
						{
							malformed = 1;
							break;
						}
						conn->values[c] = (char *) malloc((size_t) vlen + 1);
						if (conn->values[c] == NULL)
						{
							malformed = 1;
							break;
						}
						memcpy(conn->values[c], payload + i, (size_t) vlen);
						conn->values[c][vlen] = '\0';
						conn->lengths[c] = vlen;
						i += (uint32_t) vlen;
					}
					if (malformed)
						rc = -1;
					else if (callback != NULL && !aborted &&
							 callback(arg, n,
									  (const char *const *) conn->names,
									  conn->oids,
									  (const char *const *) conn->values,
									  conn->lengths, conn->formats) != 0)
						aborted = 1;
					break;
				}

			case 'E':			/* ErrorResponse */
				fe_store_error(conn, payload, len);
				saw_error = 1;
				break;

			case 'Z':			/* ReadyForQuery */
				if (len == 1)
					conn->transaction_status = payload[0];
				else
					rc = -1;
				break;

			case 'G':			/* Unexpected CopyInResponse */
				/* A simple query may contain COPY after another statement.
				 * Returning here would strand the backend waiting for data. */
				if (fe_send_message(conn->fd, 'f', (const unsigned char *) "use pglite_copy_in",
									sizeof("use pglite_copy_in")) != 0)
					rc = -1;
				aborted = 1;
				break;
			case 'H':
				aborted = 1;
				break;

			case 'C':			/* CommandComplete */
				snprintf(conn->command_tag, sizeof(conn->command_tag), "%s",
						 (const char *) payload);
				if (!aborted && command_cb != NULL &&
					command_cb(command_arg, conn->command_tag) != 0)
					aborted = 1;
				break;

			case 'I':			/* EmptyQueryResponse */
			case 'N':			/* NoticeResponse */
			case 'S':			/* ParameterStatus */
			case 'K':			/* BackendKeyData */
				break;

			case 'A':			/* NotificationResponse */
				{
					uint32_t	i = 4;	/* skip pid */
					const char *channel = (const char *) payload + i;
					const char *chan_end;
					const char *payload_str;
					FeNotify   *n;

					if (i >= len)
						break;
					chan_end = (const char *)
						memchr(payload + i, '\0', len - i);
					if (chan_end == NULL)
						break;
					i += (uint32_t) (chan_end - channel) + 1;
					if (i >= len || !memchr(payload + i, '\0', len - i))
						break;
					payload_str = (const char *) payload + i;

					n = (FeNotify *) calloc(1, sizeof(*n));
					if (n == NULL)
						break;
					n->channel = strdup(channel);
					n->payload = strdup(payload_str);
					if (n->channel == NULL || n->payload == NULL)
					{
						free(n->channel);
						free(n->payload);
						free(n);
						break;
					}
					if (conn->notify_tail != NULL)
						conn->notify_tail->next = n;
					else
						conn->notify_head = n;
					conn->notify_tail = n;
					break;
				}

			case '1':			/* ParseComplete */
			case '2':			/* BindComplete */
			case '3':			/* CloseComplete */
			case 'n':			/* NoData */
			case 's':			/* PortalSuspended */
				break;

			default:
				break;
		}

		free(payload);
		payload = NULL;

		if (type == 'Z')
			break;

		/*
		 * An ErrorResponse is followed by ReadyForQuery; keep reading so the
		 * next query does not consume a stale 'Z'.  Only a malformed message
		 * (rc != 0 without ErrorResponse) aborts immediately.
		 */
		if (rc != 0 && !saw_error)
			break;
	}

	fe_free_columns(conn);
	return (saw_error || aborted) ? -1 : rc;
}

typedef struct FeBuf
{
	unsigned char *data;
	size_t		len;
	size_t		cap;
	bool		failed;
} FeBuf;

/*
 * Construct the complete extended-query exchange before sending any bytes.
 * Allocation failure cannot leave a half-sent Parse waiting for a Sync.
 */
static void
fe_buf_bytes(FeBuf *buf, const void *data, size_t len)
{
	if (buf->failed || !len)
		return;
	if (len > INT32_MAX - buf->len)
	{
		buf->failed = true;
		return;
	}
	if (buf->len + len > buf->cap)
	{
		size_t		cap = buf->cap ? buf->cap : 256;
		unsigned char *next;

		while (cap < buf->len + len)
			cap *= 2;
		next = realloc(buf->data, cap);
		if (!next)
		{
			buf->failed = true;
			return;
		}
		buf->cap = cap;
		buf->data = next;
	}
	memcpy(buf->data + buf->len, data, len);
	buf->len += len;
}

static void
fe_buf_u8(FeBuf *buf, uint8_t v)
{
	fe_buf_bytes(buf, &v, 1);
}

static void
fe_buf_u16(FeBuf *buf, uint16_t v)
{
	unsigned char p[2];

	p[0] = (unsigned char) (v >> 8);
	p[1] = (unsigned char) v;
	fe_buf_bytes(buf, p, sizeof(p));
}

static void
fe_buf_u32(FeBuf *buf, uint32_t v)
{
	unsigned char p[4];

	fe_put_be32(p, v);
	fe_buf_bytes(buf, p, sizeof(p));
}

static void
fe_buf_str(FeBuf *buf, const char *s)
{
	fe_buf_bytes(buf, s, strlen(s) + 1);
}

static size_t
fe_buf_header(FeBuf *buf, unsigned char tag)
{
	fe_buf_u8(buf, tag);
	fe_buf_u32(buf, 0);
	return buf->failed ? 0 : buf->len - 4;
}

static void
fe_buf_finish(FeBuf *buf, size_t offset)
{
	if (!buf->failed)
		fe_put_be32(buf->data + offset, (uint32_t) (buf->len - offset));
}

int
pglite_protocol_exec_params(pglite_protocol_conn *conn, const char *sql,
							const pglite_protocol_param *params,
							int32_t param_count, int16_t result_format,
							pglite_protocol_columns_callback columns_cb,
							void *columns_arg,
							pglite_protocol_row_callback row_cb,
							void *row_arg, char **out_error)
{
	return pglite_frontend_exec(conn, sql, NULL, params, param_count, result_format,
								columns_cb, columns_arg, row_cb, row_arg, out_error);
}

int
pglite_frontend_exec(pglite_protocol_conn *conn, const char *sql, const char *name,
							const pglite_protocol_param *params,
							int32_t param_count, int16_t result_format,
							pglite_protocol_columns_callback columns_cb,
							void *columns_arg,
							pglite_protocol_row_callback row_cb,
							void *row_arg, char **out_error)
{
	FeBuf		buf = {0};
	size_t		offset;
	int			all_text = 1;
	int			rc;

	if (out_error != NULL)
		*out_error = NULL;
	if (conn == NULL || (!sql && !name) || param_count < 0 || param_count > UINT16_MAX ||
		(result_format != 0 && result_format != 1))
		return -1;
	if (param_count > 0 && params == NULL)
		return -1;

	for (int32_t i = 0; i < param_count; i++)
	{
		if ((params[i].value && params[i].len < 0) ||
			(params[i].format != 0 && params[i].format != 1))
			return -1;
		if (params[i].format != 0)
			all_text = 0;
	}

	/* A named PREPARE already has a parsed statement and a cached plan. */
	if (!name)
	{
		offset = fe_buf_header(&buf, 'P');
		fe_buf_str(&buf, "");
		fe_buf_str(&buf, sql);
		fe_buf_u16(&buf, (uint16_t) param_count);
		for (int32_t i = 0; i < param_count; i++)
			fe_buf_u32(&buf, params[i].oid);
		fe_buf_finish(&buf, offset);
	}

	/* Bind */
	offset = fe_buf_header(&buf, 'B');
	fe_buf_str(&buf, "");
	fe_buf_str(&buf, name ? name : "");
	if (all_text)
		fe_buf_u16(&buf, 0);
	else
	{
		fe_buf_u16(&buf, (uint16_t) param_count);
		for (int32_t i = 0; i < param_count; i++)
			fe_buf_u16(&buf, (uint16_t) params[i].format);
	}
	fe_buf_u16(&buf, (uint16_t) param_count);
	for (int32_t i = 0; i < param_count; i++)
	{
		if (params[i].value == NULL)
			fe_buf_u32(&buf, 0xffffffff);
		else
		{
			fe_buf_u32(&buf, (uint32_t) params[i].len);
			fe_buf_bytes(&buf, params[i].value, (size_t) params[i].len);
		}
	}
	fe_buf_u16(&buf, 1);
	fe_buf_u16(&buf, (uint16_t) result_format);
	fe_buf_finish(&buf, offset);

	/* Describe the portal so Execute returns RowDescription metadata. */
	offset = fe_buf_header(&buf, 'D');
	fe_buf_u8(&buf, 'P');
	fe_buf_str(&buf, "");
	fe_buf_finish(&buf, offset);

	/* Execute */
	offset = fe_buf_header(&buf, 'E');
	fe_buf_str(&buf, "");
	fe_buf_u32(&buf, 0);
	fe_buf_finish(&buf, offset);

	offset = fe_buf_header(&buf, 'S');
	fe_buf_finish(&buf, offset);
	rc = buf.failed ? -1 : fe_write_full(conn->fd, buf.data, buf.len);
	free(buf.data);
	if (rc != 0)
		return -1;

	conn->result_format = result_format;
	rc = pglite_protocol_read_response(conn, columns_cb, columns_arg,
									   row_cb, row_arg, out_error);
	conn->result_format = 0;
	return rc;
}

int
pglite_protocol_copy_out(pglite_protocol_conn *conn, const char *sql,
						 pglite_protocol_copy_out_callback callback,
						 void *arg, char **out_error)
{
	int			got_copy = 0;
	int			saw_error = 0;
	int			aborted = 0;

	if (out_error != NULL)
		*out_error = NULL;
	if (conn == NULL || sql == NULL)
		return -1;

	conn->sqlstate[0] = '\0';
	conn->error[0] = '\0';
	conn->command_tag[0] = '\0';

	if (fe_send_query(conn->fd, sql) != 0)
		return -1;

	for (;;)
	{
		char		type;
		unsigned char *payload = NULL;
		uint32_t	len;

		if (fe_read_message(conn->fd, &type, &payload, &len) != 0)
		{
			saw_error = 1;
			break;
		}

		if (type == 'H')			/* CopyOutResponse */
			got_copy = 1;
		else if (type == 'd')		/* CopyData */
		{
			if (callback != NULL && !aborted &&
				callback(arg, (const char *) payload, (int32_t) len) != 0)
				aborted = 1;
		}
		else if (type == 'c')		/* CopyDone */
			;
		else if (type == 'C')		/* CommandComplete */
			snprintf(conn->command_tag, sizeof(conn->command_tag), "%s",
					 (const char *) payload);
		else if (type == 'E')		/* ErrorResponse */
		{
			fe_store_error(conn, payload, len);
			saw_error = 1;
		}

		if (type == 'Z' && len == 1)
			conn->transaction_status = payload[0];
		free(payload);
		if (type == 'Z')
			break;
	}

	if (out_error != NULL)
	{
		if (conn->error[0] != '\0')
			*out_error = strdup(conn->error);
		else if (aborted)
			*out_error = strdup("COPY OUT consumer aborted");
		else if (!got_copy)
			*out_error = strdup("statement did not produce COPY OUT data");
	}

	return (saw_error || aborted || !got_copy) ? -1 : 0;
}

int
pglite_protocol_copy_in(pglite_protocol_conn *conn, const char *sql,
						pglite_protocol_copy_in_source source,
						void *arg, char **out_error)
{
	int			got_copy = 0;
	int			saw_error = 0;
	int			source_failed = 0;

	if (out_error != NULL)
		*out_error = NULL;
	if (conn == NULL || sql == NULL || source == NULL)
		return -1;

	conn->sqlstate[0] = '\0';
	conn->error[0] = '\0';
	conn->command_tag[0] = '\0';

	if (fe_send_query(conn->fd, sql) != 0)
		return -1;

	/* Wait for CopyInResponse ('G') or an error/Ready. */
	for (;;)
	{
		char		type;
		unsigned char *payload = NULL;
		uint32_t	len;

		if (fe_read_message(conn->fd, &type, &payload, &len) != 0)
		{
			saw_error = 1;
			break;
		}

		if (type == 'G')
		{
			got_copy = 1;
			free(payload);
			break;
		}
		if (type == 'E')
		{
			fe_store_error(conn, payload, len);
			saw_error = 1;
		}
		if (type == 'Z' && len == 1)
			conn->transaction_status = payload[0];
		free(payload);
		if (type == 'Z')
			break;
	}

	if (!got_copy)
	{
		if (out_error != NULL && conn->error[0] != '\0')
			*out_error = strdup(conn->error);
		return -1;
	}

	/* Feed CopyData until the source says EOF or aborts. */
	for (;;)
	{
		const char *data = NULL;
		int32_t		len = 0;
		int			rc = source(arg, &data, &len);

		if (rc < 0)
		{
			static const char fail_msg[] = "COPY IN source aborted";
			unsigned char payload[sizeof(fail_msg)];

			memcpy(payload, fail_msg, sizeof(fail_msg));
			(void) fe_send_message(conn->fd, 'f', payload,
								   (uint32_t) sizeof(fail_msg));
			source_failed = 1;
			break;
		}
		if (rc == 0 || len <= 0)
		{
			(void) fe_send_message(conn->fd, 'c', NULL, 0);
			break;
		}
		if (fe_send_message(conn->fd, 'd',
							(const unsigned char *) data,
							(uint32_t) len) != 0)
		{
			source_failed = 1;
			break;
		}
	}

	/* Read CommandComplete/ErrorResponse and ReadyForQuery. */
	for (;;)
	{
		char		type;
		unsigned char *payload = NULL;
		uint32_t	len;

		if (fe_read_message(conn->fd, &type, &payload, &len) != 0)
		{
			saw_error = 1;
			break;
		}

		if (type == 'C')
			snprintf(conn->command_tag, sizeof(conn->command_tag), "%s",
					 (const char *) payload);
		else if (type == 'E')
		{
			fe_store_error(conn, payload, len);
			saw_error = 1;
		}

		if (type == 'Z' && len == 1)
			conn->transaction_status = payload[0];
		free(payload);
		if (type == 'Z')
			break;
	}

	if (out_error != NULL)
	{
		if (conn->error[0] != '\0')
			*out_error = strdup(conn->error);
		else if (source_failed)
			*out_error = strdup("COPY IN source aborted");
	}

	return (saw_error || source_failed) ? -1 : 0;
}

int
pglite_frontend_open(const char *path, const char *dbname,
					 pglite_protocol_conn **out_conn)
{
	pglite_protocol_conn *conn;
	int			fd;

	if (out_conn == NULL)
		return -1;
	*out_conn = NULL;

	fd = pgl_native_embedded_start(path, dbname);
	if (fd < 0)
		return -1;

	conn = (pglite_protocol_conn *) calloc(1, sizeof(*conn));
	if (conn == NULL)
	{
		(void) pgl_native_embedded_stop();
		return -1;
	}
	conn->fd = fd;
	conn->owns_backend = true;

	/* Startup: AuthenticationOk, ParameterStatus, BackendKeyData, Ready. */
	if (fe_read_query_response(conn, NULL, NULL, NULL, NULL, NULL, NULL) != 0)
	{
		fe_free_columns(conn);
		free(conn);
		(void) pgl_native_embedded_stop();
		return -1;
	}

	*out_conn = conn;
	return 0;
}

int
pglite_protocol_read_response_ex(pglite_protocol_conn *conn,
								 pglite_protocol_columns_callback columns_cb,
								 void *columns_arg,
								 pglite_protocol_row_callback callback,
								 void *arg,
								 pglite_protocol_command_callback command_cb,
								 void *command_arg, char **out_error)
{
	int			rc;

	if (out_error != NULL)
		*out_error = NULL;
	if (conn == NULL)
		return -1;

	conn->sqlstate[0] = '\0';
	conn->error[0] = '\0';
	conn->command_tag[0] = '\0';

	rc = fe_read_query_response(conn, columns_cb, columns_arg, callback, arg,
								command_cb, command_arg);
	if (rc != 0 && out_error != NULL && conn->error[0] != '\0')
		*out_error = strdup(conn->error);
	return rc;
}

int
pglite_protocol_read_response(pglite_protocol_conn *conn,
							  pglite_protocol_columns_callback columns_cb,
							  void *columns_arg,
							  pglite_protocol_row_callback callback,
							  void *arg, char **out_error)
{
	return pglite_protocol_read_response_ex(conn, columns_cb, columns_arg,
											callback, arg, NULL, NULL,
											out_error);
}

int
pglite_protocol_query_ex2(pglite_protocol_conn *conn, const char *sql,
						  pglite_protocol_columns_callback columns_cb,
						  void *columns_arg,
						  pglite_protocol_row_callback callback,
						  void *arg,
						  pglite_protocol_command_callback command_cb,
						  void *command_arg, char **out_error)
{
	if (conn == NULL || sql == NULL)
		return -1;

	conn->result_format = 0;
	if (fe_send_query(conn->fd, sql) != 0)
	{
		if (out_error != NULL)
			*out_error = NULL;
		return -1;
	}

	return pglite_protocol_read_response_ex(conn, columns_cb, columns_arg,
											callback, arg,
											command_cb, command_arg,
											out_error);
}

int
pglite_protocol_query_ex(pglite_protocol_conn *conn, const char *sql,
						 pglite_protocol_columns_callback columns_cb,
						 void *columns_arg,
						 pglite_protocol_row_callback callback,
						 void *arg, char **out_error)
{
	return pglite_protocol_query_ex2(conn, sql, columns_cb, columns_arg,
									 callback, arg, NULL, NULL, out_error);
}

int
pglite_protocol_query(pglite_protocol_conn *conn, const char *sql,
					  pglite_protocol_row_callback callback, void *arg,
					  char **out_error)
{
	return pglite_protocol_query_ex(conn, sql, NULL, NULL,
									callback, arg, out_error);
}

void
pglite_frontend_dispatch(pglite_protocol_conn *conn,
						 pglite_notification_handler handler, void *arg)
{
	FeNotify  **slot = &conn->notify_head;

	conn->notify_tail = NULL;
	while (*slot)
	{
		FeNotify   *n = *slot;

		if (handler(arg, n->channel, n->payload))
		{
			*slot = n->next;
			free(n->channel);
			free(n->payload);
			free(n);
		}
		else
		{
			conn->notify_tail = n;
			slot = &n->next;
		}
	}
}

int
pglite_protocol_notify_poll(pglite_protocol_conn *conn,
							char **out_channel, char **out_payload)
{
	FeNotify   *n;

	if (out_channel)
		*out_channel = NULL;
	if (out_payload)
		*out_payload = NULL;
	if (conn == NULL)
		return 0;

	n = conn->notify_head;
	if (n == NULL)
		return 0;

	conn->notify_head = n->next;
	if (conn->notify_head == NULL)
		conn->notify_tail = NULL;

	if (out_channel)
		*out_channel = n->channel;
	else
		free(n->channel);
	if (out_payload)
		*out_payload = n->payload;
	else
		free(n->payload);
	free(n);
	return 1;
}

const char *
pglite_protocol_sqlstate(pglite_protocol_conn *conn)
{
	return conn != NULL ? conn->sqlstate : "";
}

const char *
pglite_protocol_error_field(pglite_protocol_conn *conn, char field)
{
	if (conn == NULL)
		return "";
	switch (field)
	{
		case 'C': return conn->sqlstate;
		case 'M': return conn->error;
		case 'S': return conn->error_severity;
		case 'D': return conn->error_detail;
		case 'H': return conn->error_hint;
		default: return "";
	}
}

int32_t
pglite_protocol_error_position(pglite_protocol_conn *conn)
{
	return conn != NULL ? conn->error_position : 0;
}

const char *
pglite_protocol_command_tag(pglite_protocol_conn *conn)
{
	return conn != NULL ? conn->command_tag : "";
}

void
pglite_protocol_free_error(char *error)
{
	free(error);
}

pglite_protocol_conn *
pglite_protocol_attach_fd(int fd)
{
	pglite_protocol_conn *conn;

	if (fd < 0)
		return NULL;
	conn = (pglite_protocol_conn *) calloc(1, sizeof(*conn));
	if (conn == NULL)
		return NULL;
	conn->fd = fd;
	conn->owns_backend = false;
	return conn;
}

int
pglite_frontend_close(pglite_protocol_conn **conn_ptr)
{
	pglite_protocol_conn *conn;

	if (conn_ptr == NULL || *conn_ptr == NULL)
		return 0;

	conn = *conn_ptr;
	if (conn->owns_backend)
		(void) pgl_native_embedded_stop();
	else
		(void) close(conn->fd);
	fe_free_columns(conn);
	while (conn->notify_head != NULL)
	{
		FeNotify   *n = conn->notify_head;

		conn->notify_head = n->next;
		free(n->channel);
		free(n->payload);
		free(n);
	}
	free(conn);
	*conn_ptr = NULL;
	return 0;
}
