/*
 * PostgreSQL's remote-protocol loop runs on a dedicated pthread with a
 * private socketpair. The embedding application is trusted. We emit
 * AuthenticationOk and enter PostgresMain without a network login.
 * The opt-in Unix socket bridge below relays one client at a time.
 */

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#ifdef __linux__
#include <sched.h>
#endif
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "libpq/libpq.h"
#include "libpq/libpq-be.h"
#include "libpq/protocol.h"
#include "storage/ipc.h"

static const char *pgl_fsync_setting(void);
static const char *pgl_log_min_messages_setting(void);
extern bool pglite_enter_locale(void);
extern void pglite_leave_locale(void);

typedef struct PglEmbeddedArgs
{
	const char *dbname;
	const char *username;
	int			sock;
	int			rc;
} PglEmbeddedArgs;

static pthread_t pgl_embedded_thread;
static int	pgl_embedded_host_sock = -1;
static bool pgl_embedded_started = false;
/* PG process globals cannot be initialized twice, even after a failed boot. */
static bool pgl_embedded_ever_started = false;
static _Atomic int pgl_embedded_exited = 0;

static _Atomic int pgl_wire_listen_fd = -1;
static pthread_t pgl_wire_accept_thread;
static int pgl_wire_accept_thread_valid = 0;
static int pgl_wire_stop_pipe[2] = {-1, -1};

static int
pgl_embedded_backend_main(const char *dbname, const char *username, int sock)
{
	const char	*switch_dbname = NULL;
	ClientSocket client_sock;
	struct sockaddr_in *addr;
	StringInfoData buf;
	char	   *argv[40];
	int			argc = 0;
	char		extra_opts[1024];
	char	   *saveptr = NULL;
	char	   *tok;

	argv[argc++] = (char *) (g_argv && g_argv[0] ? g_argv[0] : "pglite");
	argv[argc++] = "-D";
	argv[argc++] = (char *) PGDATA;
	argv[argc++] = "-c";
	argv[argc++] = (char *) pgl_fsync_setting();
	argv[argc++] = "-c";
	argv[argc++] = (char *) pgl_log_min_messages_setting();

	/*
	 * Optional extra backend -c options (space separated "name=value"
	 * tokens), e.g. PGLITE_BACKEND_OPTIONS="max_prepared_transactions=2".
	 * This is how embedders/tests set postmaster-level GUCs, since the
	 * backend starts inside this process.
	 */
	{
		const char *env = getenv("PGLITE_BACKEND_OPTIONS");

		if (env != NULL && env[0] != '\0')
		{
			snprintf(extra_opts, sizeof(extra_opts), "%s", env);
			for (tok = strtok_r(extra_opts, " ", &saveptr);
				 tok != NULL && argc < (int) (sizeof(argv) / sizeof(argv[0])) - 3;
				 tok = strtok_r(NULL, " ", &saveptr))
			{
				if (strchr(tok, '=') == NULL)
					continue;
				argv[argc++] = "-c";
				argv[argc++] = tok;
			}
		}
	}
	argv[argc] = NULL;

	/* main.c normally sets these before entering PostgresMain. */
	MyProcPid = getpid();
	(void) set_stack_base();

	/*
	 * The embedded backend is a normal runtime backend, not initdb: it must
	 * allocate OIDs from the normal range (>= FirstNormalObjectId).  With
	 * IsPostmasterEnvironment=false the OID generator keeps handing out
	 * reserved initdb-range OIDs (< 16384) once the feed no longer pushes
	 * the counter past the boundary -- user objects then look like in-core
	 * catalog objects to anything keying on FirstNormalObjectId (the
	 * *_sanity regression tests caught exactly this).
	 */
	IsPostmasterEnvironment = true;

	/* Backend thread owns the PG memory system. */
	if (TopMemoryContext == NULL)
		MemoryContextInit();

	InitStandaloneProcess(argv[0]);
	InitializeGUCOptions();
	process_postgres_switches(argc, argv, PGC_POSTMASTER, &switch_dbname);

	if (switch_dbname != NULL && strcmp(switch_dbname, dbname) != 0)
		ereport(FATAL,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("embedded database name was provided twice")));

	if (!SelectConfigFiles(userDoption, progname))
		return -1;

	/* The directory lock and descriptor are bound to this exact path. */
	if (strcmp(DataDir, PGDATA) != 0)
		ereport(FATAL, (errmsg("embedded data_directory must match the managed root")));
	checkDataDir();
	/* PG resolves thousands of relative paths from DataDir. Never change
	 * the application's working directory, even temporarily. */
#if defined(__linux__)
	if (unshare(CLONE_FS) != 0)
		ereport(FATAL, (errmsg("could not isolate backend working directory: %m")));
	ChangeToDataDir();
#elif defined(__APPLE__)
	{
		extern int pthread_chdir_np(const char *);
		if (pthread_chdir_np(DataDir) != 0)
			ereport(FATAL, (errmsg("could not enter backend working directory: %m")));
	}
#else
#error "pglite-native needs a thread-local working directory"
#endif
	LocalProcessControlFile(false);

	process_shared_preload_libraries();
	InitializeMaxBackends();
	process_shmem_requests();
	InitializeShmemGUCs();
	InitializeWalConsistencyChecking();
	CreateSharedMemoryAndSemaphores();
	set_max_safe_fds();

	PgStartTime = GetCurrentTimestamp();
	InitProcess();

	memset(&client_sock, 0, sizeof(client_sock));
	client_sock.sock = sock;
	addr = (struct sockaddr_in *) &client_sock.raddr.addr;
	addr->sin_family = AF_INET;
	addr->sin_port = htons(5432);
	addr->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	client_sock.raddr.salen = sizeof(struct sockaddr_in);

	whereToSendOutput = DestRemote;
	MyBackendType = B_BACKEND;
	MyProcPort = pq_init(&client_sock);
	if (MyProcPort == NULL)
		return -1;

	/*
	 * Trusted in-process host: authentication is owned by the embedding API.
	 * Emit the standard AuthenticationOk before PostgresMain() sends
	 * ParameterStatus / BackendKeyData / ReadyForQuery.
	 */
	pq_beginmessage(&buf, PqMsg_AuthenticationRequest);
	pq_sendint32(&buf, (int32) AUTH_REQ_OK);
	pq_endmessage(&buf);

	PostgresMain(dbname, username);

	/* Normal Terminate/EOF path: flush and release the shmem segment. */
	pgl_native_prepare_shutdown();

	return 0;
}

static void *
pgl_embedded_thread_main(void *arg)
{
	PglEmbeddedArgs *args = (PglEmbeddedArgs *) arg;
	sigjmp_buf	jmp;
	volatile int exit_code = 0;

	pglite_set_proc_exit_jump(&jmp, &exit_code);

	if (!pglite_enter_locale())
		args->rc = -1;
	else if (sigsetjmp(jmp, 1) == 0)
		args->rc = pgl_embedded_backend_main(args->dbname, args->username,
											args->sock);
	else
		args->rc = exit_code;

	pglite_clear_proc_exit_jump();
	pglite_leave_locale();
	pgl_embedded_exited = 1;
	close(args->sock);
	free((void *) args->dbname);
	free((void *) args->username);
	free(args);
	return NULL;
}

/*
 * Start the embedded backend.  Returns the host end of the socketpair, or -1.
 * The caller owns the returned fd and must eventually call
 * pgl_native_embedded_stop().
 */
static char pgl_embedded_dbname[64];

int
pgl_native_embedded_start(const char *prefix, const char *dbname)
{
	PglEmbeddedArgs *args;
	int			fds[2];

	if (pgl_embedded_ever_started)
		return -1;
	if (prefix == NULL || prefix[0] == '\0' || dbname == NULL)
		return -1;

	if (pgl_embedded_paths(prefix) != 0)
		return -1;
	if (pgl_native_run_initdb_helper(prefix, dbname) != 0)
		return -1;

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0)
		return -1;
	if (fcntl(fds[0], F_SETFD, FD_CLOEXEC) != 0 ||
		fcntl(fds[1], F_SETFD, FD_CLOEXEC) != 0)
	{
		close(fds[0]);
		close(fds[1]);
		return -1;
	}

	args = (PglEmbeddedArgs *) malloc(sizeof(*args));
	if (args == NULL)
	{
		close(fds[0]);
		close(fds[1]);
		return -1;
	}
	args->dbname = strdup(dbname);
	args->username = strdup("postgres");
	args->sock = fds[0];
	args->rc = -1;

	if (args->dbname == NULL || args->username == NULL)
	{
		free((void *) args->dbname);
		free((void *) args->username);
		free(args);
		close(fds[0]);
		close(fds[1]);
		return -1;
	}

	snprintf(pgl_embedded_dbname, sizeof(pgl_embedded_dbname), "%s", dbname);

	pthread_attr_t attr;
	int thread_rc = pthread_attr_init(&attr);

	pgl_embedded_exited = 0;
	if (thread_rc == 0)
	{
		/* macOS defaults to a 512 KiB pthread stack, below PG's limit. */
		thread_rc = pthread_attr_setstacksize(&attr, 8 * 1024 * 1024);
		if (thread_rc == 0)
			thread_rc = pthread_create(&pgl_embedded_thread, &attr,
									   pgl_embedded_thread_main, args);
		pthread_attr_destroy(&attr);
	}
	if (thread_rc != 0)
	{
		free((void *) args->dbname);
		free((void *) args->username);
		free(args);
		close(fds[0]);
		close(fds[1]);
		return -1;
	}

	pgl_embedded_host_sock = fds[1];
	pgl_embedded_ever_started = true;
	pgl_embedded_started = true;
	return pgl_embedded_host_sock;
}

int
pgl_native_embedded_alive(void)
{
	return pgl_embedded_started && !pgl_embedded_exited;
}

/*
 * Test hook: ask the backend to die via ProcDiePending, exercising the
 * FATAL/proc_exit boundary without a real crash.
 */
void
pgl_native_embedded_debug_kill(void)
{
	if (!pgl_embedded_started || pgl_embedded_exited)
		return;
	ProcDiePending = true;
	InterruptPending = true;
	if (MyLatch != NULL)
		SetLatch(MyLatch);
}

int
pgl_native_embedded_socket(void)
{
	return pgl_embedded_host_sock;
}

int
pgl_native_embedded_cancel(void)
{
	if (!pgl_embedded_started)
		return -1;

	/*
	 * Cross-thread cooperative cancel: the backend checks these flags at
	 * CHECK_FOR_INTERRUPTS() and raises ERROR.  This is the same mechanism
	 * used by statement_timeout, without sending a signal to the host.
	 */
	InterruptPending = true;
	QueryCancelPending = true;
	if (MyLatch != NULL)
		SetLatch(MyLatch);
	return 0;
}

/*
 * Read one startup packet, handle CancelRequest (send no response), and
 * otherwise answer AuthenticationOk + ParameterStatus + BackendKeyData +
 * ReadyForQuery.  Trust auth is used for local wire mode.
 */
int			pgl_native_embedded_cancel(void);

#define PGL_WIRE_MAX_GUC 24
#define PGL_WIRE_GUC_NAME 64
#define PGL_WIRE_GUC_VALUE 512

typedef struct PglWireGucs
{
	int			count;
	char		name[PGL_WIRE_MAX_GUC][PGL_WIRE_GUC_NAME];
	char		value[PGL_WIRE_MAX_GUC][PGL_WIRE_GUC_VALUE];
	char		database[64];	/* requested database, "" if absent */
} PglWireGucs;

static int
pgl_wire_guc_name_ok(const char *name)
{
	if (name[0] == '\0')
		return 0;
	for (const char *p = name; *p; p++)
	{
		if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
			  (*p >= '0' && *p <= '9') || *p == '_' || *p == '.'))
			return 0;
	}
	return 1;
}

static void
pgl_wire_guc_add(PglWireGucs *gucs, const char *name, const char *value)
{
	if (gucs->count >= PGL_WIRE_MAX_GUC ||
		strlen(name) >= PGL_WIRE_GUC_NAME ||
		strlen(value) >= PGL_WIRE_GUC_VALUE ||
		!pgl_wire_guc_name_ok(name))
		return;
	snprintf(gucs->name[gucs->count], PGL_WIRE_GUC_NAME, "%s", name);
	snprintf(gucs->value[gucs->count], PGL_WIRE_GUC_VALUE, "%s", value);
	gucs->count++;
}

/*
 * Parse the startup packet's key/value pairs into session GUCs to apply.
 * user/database/replication are connection routing, not GUCs; "options"
 * carries -c name=value pairs.
 */
static bool
pgl_wire_parse_startup_gucs(const unsigned char *payload, size_t len,
							PglWireGucs *gucs)
{
	size_t		pos = 4;	/* skip protocol version */

	while (pos < len && payload[pos] != '\0')
	{
		const char *key = (const char *) payload + pos;
		size_t		klen = strnlen(key, len - pos);
		const char *val;
		size_t		vlen;

		pos += klen + 1;
		if (pos >= len)
			return false;
		val = (const char *) payload + pos;
		vlen = strnlen(val, len - pos);
		if (vlen == len - pos)
			return false;
		pos += vlen + 1;

		if (strcmp(key, "database") == 0)
		{
			if (vlen >= sizeof(gucs->database))
				return false;
			memcpy(gucs->database, val, vlen + 1);
			continue;
		}
		if (strcmp(key, "user") == 0 || strcmp(key, "replication") == 0)
			continue;
		if (strcmp(key, "options") == 0)
		{
			/*
			 * Parse command-line style options: "-c name=value" (two tokens)
			 * and "-cname=value" (one token).
			 */
			char		buf[PGL_WIRE_GUC_VALUE];
			char	   *save = NULL;
			char	   *tok;
			int			expect_assign = 0;

			snprintf(buf, sizeof(buf), "%s", val);
			for (tok = strtok_r(buf, " ", &save); tok != NULL;
				 tok = strtok_r(NULL, " ", &save))
			{
				if (!expect_assign)
				{
					if (strcmp(tok, "-c") == 0)
					{
						expect_assign = 1;
						continue;
					}
					if (tok[0] == '-' && tok[1] == 'c' && tok[2] != '\0')
						tok += 2;
					else
						continue;
				}
				expect_assign = 0;
				{
					char	   *eq = strchr(tok, '=');

					if (eq != NULL && eq != tok)
					{
						*eq = '\0';
						pgl_wire_guc_add(gucs, tok, eq + 1);
					}
				}
			}
			continue;
		}
		pgl_wire_guc_add(gucs, key, val);
	}
	return pos + 1 == len && payload[pos] == 0;
}

static uint32_t
pgl_wire_put_param(unsigned char *out, uint32_t off, const char *k,
				   const char *v)
{
	uint32_t	l = (uint32_t) (strlen(k) + strlen(v) + 2 + 4);

	out[off++] = 'S';
	out[off++] = (unsigned char) (l >> 24);
	out[off++] = (unsigned char) (l >> 16);
	out[off++] = (unsigned char) (l >> 8);
	out[off++] = (unsigned char) l;
	memcpy(out + off, k, strlen(k) + 1);
	off += (uint32_t) strlen(k) + 1;
	memcpy(out + off, v, strlen(v) + 1);
	off += (uint32_t) strlen(v) + 1;
	return off;
}

static const char *
pgl_wire_guc_find(const PglWireGucs *gucs, const char *name)
{
	for (int i = 0; i < gucs->count; i++)
	{
		if (strcmp(gucs->name[i], name) == 0)
			return gucs->value[i];
	}
	return NULL;
}

static int
pgl_wire_reject_database(int fd, const char *dbname);

static int
pgl_wire_read_startup(int fd, unsigned char *out, size_t left)
{
	while (left)
	{
		struct pollfd fds[] = {{fd, POLLIN, 0}, {pgl_wire_stop_pipe[0], POLLIN, 0}};
		int			ready = poll(fds, 2, 5000);
		ssize_t		n;

		if (ready < 0 && errno == EINTR)
			continue;
		if (ready <= 0 || fds[1].revents || !(fds[0].revents & POLLIN))
			return -1;
		n = read(fd, out, left);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;
		out += n;
		left -= n;
	}
	return 0;
}

static int
pgl_wire_startup(int fd, PglWireGucs *gucs)
{
	unsigned char header[4];
	uint32_t	len;
	unsigned char *payload;
	/* Four client-provided GUC values, plus the fixed status fields. */
	unsigned char out[2048 + 4 * PGL_WIRE_GUC_VALUE];
	uint32_t	off = 0;

	if (pgl_wire_read_startup(fd, header, sizeof(header)) != 0)
		return -1;
	len = ((uint32_t) header[0] << 24) | ((uint32_t) header[1] << 16) |
		((uint32_t) header[2] << 8) | (uint32_t) header[3];
	if (len < 8 || len > 10000)
		return -1;
	payload = (unsigned char *) malloc(len - 4);
	if (!payload)
		return -1;
	if (pgl_wire_read_startup(fd, payload, len - 4) != 0)
	{
		free(payload);
		return -1;
	}

	/* CancelRequest magic is 80877102 (0x04D2162E); 0x...2F is SSLRequest. */
	if (len == 16 && payload[0] == 0x04 && payload[1] == 0xd2 &&
		payload[2] == 0x16 && payload[3] == 0x2e)
	{
		/*
		 * CancelRequest (libpq PQcancel opens a fresh connection for this).
		 * The protocol says no response is sent; we translate it into the
		 * same cooperative cancel pglite_cancel() uses.  A real server
		 * matches on (pid, secret); the embedded backend is single-session,
		 * so any well-formed CancelRequest targets the current query.
		 */
		(void) pgl_native_embedded_cancel();
		free(payload);
		return -2;
	}
	if (payload[0] != 0 || payload[1] != 3 ||
		!pgl_wire_parse_startup_gucs(payload, len - 4, gucs))
	{
		free(payload);
		return -1;
	}
	free(payload);

	/*
	 * The resident backend serves exactly one database.  Reject a mismatch
	 * BEFORE answering authentication, like a real server does for an
	 * unknown database.
	 */
	if (gucs->database[0] != '\0' &&
		strcmp(gucs->database, pgl_embedded_dbname) != 0)
	{
		(void) pgl_wire_reject_database(fd, gucs->database);
		return -3;
	}

	/* AuthenticationOk */
	out[off++] = 'R';
	out[off++] = 0; out[off++] = 0; out[off++] = 0; out[off++] = 8;
	out[off++] = 0; out[off++] = 0; out[off++] = 0; out[off++] = 0;

	/*
	 * ParameterStatus set, mirroring what a real backend reports at startup.
	 * psql's lexer depends on standard_conforming_strings/client_encoding;
	 * GUC_REPORT parameters the client requested (timezone, datestyle, ...)
	 * are additionally re-reported by the backend once applied, and the
	 * session-init drain forwards those.
	 */
	{
		const char *tz = pgl_wire_guc_find(gucs, "timezone");
		const char *ds = pgl_wire_guc_find(gucs, "datestyle");
		const char *appname = pgl_wire_guc_find(gucs, "application_name");
		const char *enc = pgl_wire_guc_find(gucs, "client_encoding");

		off = pgl_wire_put_param(out, off, "server_version", PG_VERSION);
		off = pgl_wire_put_param(out, off, "server_encoding", "UTF8");
		off = pgl_wire_put_param(out, off, "client_encoding",
								 enc != NULL ? enc : "UTF8");
		off = pgl_wire_put_param(out, off, "application_name",
								 appname != NULL ? appname : "");
		off = pgl_wire_put_param(out, off, "default_transaction_read_only",
								 "off");
		off = pgl_wire_put_param(out, off, "in_hot_standby", "off");
		off = pgl_wire_put_param(out, off, "is_superuser", "on");
		off = pgl_wire_put_param(out, off, "session_authorization",
								 "postgres");
		off = pgl_wire_put_param(out, off, "DateStyle",
								 ds != NULL ? ds : "Postgres, MDY");
		off = pgl_wire_put_param(out, off, "IntervalStyle", "postgres");
		if (tz != NULL)
			off = pgl_wire_put_param(out, off, "TimeZone", tz);
		off = pgl_wire_put_param(out, off, "integer_datetimes", "on");
		off = pgl_wire_put_param(out, off, "standard_conforming_strings",
								 "on");
		off = pgl_wire_put_param(out, off, "scram_iterations", "4096");
	}

	/* BackendKeyData */
	out[off++] = 'K';
	out[off++] = 0; out[off++] = 0; out[off++] = 0; out[off++] = 12;
	memset(out + off, 0, 8);
	off += 8;

	/* ReadyForQuery */
	out[off++] = 'Z';
	out[off++] = 0; out[off++] = 0; out[off++] = 0; out[off++] = 5;
	out[off++] = 'I';

	return send(fd, out, off, MSG_NOSIGNAL) == (ssize_t) off ? 0 : -1;
}

/*
 * Drain backend messages until ReadyForQuery ('Z'), with proper protocol
 * framing (a 'Z' byte inside message payloads must not fool us).  Returns 0
 * on ReadyForQuery, -1 on timeout/EOF (backend gone).
 */
static int
pgl_wire_drain_until_ready_ex(int timeout_ms, int forward_fd)
{
	unsigned char header[5];
	int			total_ms = 0;

	for (;;)
	{
		struct pollfd hp;
		size_t		got = 0;
		uint32_t	msg_len;

		/* type byte + length */
		while (got < sizeof(header))
		{
			ssize_t n;

			hp.fd = pgl_embedded_host_sock;
			hp.events = POLLIN;
			n = poll(&hp, 1, timeout_ms);
			if (n <= 0)
				return -1;
			total_ms += timeout_ms;
			if (total_ms > 30000)
				return -1;
			n = read(pgl_embedded_host_sock, header + got,
					 sizeof(header) - got);
			if (n <= 0)
				return -1;
			got += (size_t) n;
		}

		msg_len = ((uint32_t) header[1] << 24) | ((uint32_t) header[2] << 16) |
			((uint32_t) header[3] << 8) | (uint32_t) header[4];
		if (msg_len < 4 || msg_len > 1024u * 1024u * 1024u)
			return -1;

		/* read payload (forwarding ParameterStatus when asked) */
		{
			uint32_t left = msg_len - 4;
			int		 fwd = (forward_fd >= 0 && header[0] == 'S');
			char		skip[512];

			if (fwd &&
				send(forward_fd, header, 5, MSG_NOSIGNAL) != 5)
				fwd = 0;
			while (left > 0)
			{
				size_t	chunk = left < sizeof(skip) ? left : sizeof(skip);
				ssize_t n;

				hp.fd = pgl_embedded_host_sock;
				hp.events = POLLIN;
				if (poll(&hp, 1, timeout_ms) <= 0)
					return -1;
				n = read(pgl_embedded_host_sock, skip, chunk);
				if (n <= 0)
					return -1;
				if (fwd &&
					send(forward_fd, skip, (size_t) n, MSG_NOSIGNAL) != n)
					fwd = 0;
				left -= (uint32_t) n;
			}
		}

		if (header[0] == 'Z')
			return 0;
	}
}

static int
pgl_wire_drain_until_ready(int timeout_ms)
{
	return pgl_wire_drain_until_ready_ex(timeout_ms, -1);
}

/*
 * Reset the resident backend to a fresh-session state for the next wire
 * client: roll back any open transaction and DISCARD ALL (temp tables,
 * prepared statements, session GUCs, LISTEN registrations).
 */
static int
pgl_wire_reset_session(void)
{
	/* 'Q' + len(4 + 9) + "ROLLBACK\0" */
	static const char rollback[] =
		{'Q', 0, 0, 0, 13, 'R', 'O', 'L', 'L', 'B', 'A', 'C', 'K', 0};
	static const char discard[] =
		{'Q', 0, 0, 0, 16, 'D', 'I', 'S', 'C', 'A', 'R', 'D', ' ', 'A', 'L', 'L', 0};

	if (send(pgl_embedded_host_sock, rollback, sizeof(rollback),
			 MSG_NOSIGNAL) != (ssize_t) sizeof(rollback))
		return -1;
	if (pgl_wire_drain_until_ready(1000) != 0)
		return -1;
	if (send(pgl_embedded_host_sock, discard, sizeof(discard),
			 MSG_NOSIGNAL) != (ssize_t) sizeof(discard))
		return -1;
	if (pgl_wire_drain_until_ready(1000) != 0)
		return -1;
	return 0;
}

/*
 * Send a FATAL ErrorResponse (like a real server rejecting the startup) and
 * report failure.  Used when the client asks for a database other than the
 * one the resident backend is connected to.
 */
static int
pgl_wire_reject_database(int fd, const char *dbname)
{
	char		msg[256];
	unsigned char out[320];
	uint32_t	off = 0;
	uint32_t	payload;
	int			n;

	snprintf(msg, sizeof(msg), "database \"%s\" does not exist", dbname);

	out[off++] = 'E';
	/* length filled below */
	off += 4;
	out[off++] = 'S';
	memcpy(out + off, "FATAL", 6);
	off += 6;
	out[off++] = 'V';
	memcpy(out + off, "FATAL", 6);
	off += 6;
	out[off++] = 'C';
	memcpy(out + off, "3D000", 6);
	off += 6;
	out[off++] = 'M';
	n = snprintf((char *) out + off, sizeof(out) - off, "%s", msg);
	if (n < 0)
		return -1;
	off += (uint32_t) n + 1;
	out[off++] = '\0';

	payload = off - 1;			/* length includes itself, not the type byte */
	out[1] = (unsigned char) (payload >> 24);
	out[2] = (unsigned char) (payload >> 16);
	out[3] = (unsigned char) (payload >> 8);
	out[4] = (unsigned char) payload;

	return send(fd, out, off, MSG_NOSIGNAL) == (ssize_t) off ? 0 : -1;
}

/*
 * Serve one wire client.  If a newer client connects while this one is
 * being served, the newer one preempts (psql \c opens the new connection
 * before closing the old one, so a strict one-at-a-time server deadlocks).
 * Returns the preempting client fd, or -1 to go back to accept().
 */
static int
pgl_wire_serve_client(int listen_fd, int fd)
{
	PglWireGucs startup_gucs;
	int			r;
	int			next_fd = -1;

	if (!pgl_embedded_started || fd < 0)
		return -1;


	memset(&startup_gucs, 0, sizeof(startup_gucs));
	if (pgl_wire_startup(fd, &startup_gucs) != 0)
		return -1;


	/* The owning frontend already consumed the startup ReadyForQuery.
	 * Drain a complete Sync response before lending out the session. */
	{
		static const unsigned char sync[] = {'S', 0, 0, 0, 4};

		if (send(pgl_embedded_host_sock, sync, sizeof(sync), MSG_NOSIGNAL) !=
			(ssize_t) sizeof(sync) || pgl_wire_drain_until_ready(1000) != 0)
			return -1;
	}

	/*
	 * Apply per-database (and per-role) GUC settings from pg_db_role_setting.
	 * A real backend applies these in InitPostgres; our resident backend
	 * connected before any ALTER DATABASE/ROLE ... SET, so re-apply them at
	 * every wire session start.  Client startup-packet GUCs are applied
	 * after, matching stock precedence.
	 */
	{
		static const char dbsettings[] =
			"SELECT set_config(split_part(s, '=', 1), "
			"substr(s, strpos(s, '=') + 1), false) "
			"FROM (SELECT unnest(setconfig) AS s FROM pg_db_role_setting "
			"WHERE setdatabase IN (0, (SELECT oid FROM pg_database "
			"WHERE datname = current_database())) "
			"AND setrole IN (0, (SELECT oid FROM pg_roles "
			"WHERE rolname = session_user)) "
			"ORDER BY setdatabase, setrole) t";
		uint32_t	qlen = (uint32_t) (4 + sizeof(dbsettings));
		unsigned char qh[5];

		qh[0] = 'Q';
		qh[1] = (unsigned char) (qlen >> 24);
		qh[2] = (unsigned char) (qlen >> 16);
		qh[3] = (unsigned char) (qlen >> 8);
		qh[4] = (unsigned char) qlen;
		if (send(pgl_embedded_host_sock, qh, 5, MSG_NOSIGNAL) != 5 ||
			send(pgl_embedded_host_sock, dbsettings, sizeof(dbsettings),
				 MSG_NOSIGNAL) != (ssize_t) sizeof(dbsettings) ||
			pgl_wire_drain_until_ready_ex(1000, fd) != 0)
			return -1;
	}

	/*
	 * Apply the GUCs the client requested in its startup packet (libpq sends
	 * timezone/datestyle/application_name/client_encoding etc. there).  The
	 * resident backend never saw a real startup, so apply them as SETs; they
	 * are reset again by DISCARD ALL when this client disconnects.
	 */
	if (startup_gucs.count > 0)
	{
		char		sql[8192];
		size_t		off = 0;

		for (int i = 0; i < startup_gucs.count; i++)
		{
			int			n = snprintf(sql + off, sizeof(sql) - off,
									 "%sSET %s TO '", i == 0 ? "" : "; ",
									 startup_gucs.name[i]);

			if (n < 0 || (size_t) n >= sizeof(sql) - off)
				break;
			off += (size_t) n;
			for (const char *v = startup_gucs.value[i]; *v; v++)
			{
				if (off + 3 >= sizeof(sql))
					break;
				if (*v == '\'')
					sql[off++] = '\'';
				sql[off++] = *v;
			}
			if (off + 2 >= sizeof(sql))
				break;
			sql[off++] = '\'';
		}
		sql[off] = '\0';

		if (off > 0 && off + 6 < 8192 + 16)
		{
			/* Query message: 'Q' + len + sql + NUL */
			uint32_t	qlen = (uint32_t) (4 + off + 1);
			unsigned char qh[5];
			int			sent;

			qh[0] = 'Q';
			qh[1] = (unsigned char) (qlen >> 24);
			qh[2] = (unsigned char) (qlen >> 16);
			qh[3] = (unsigned char) (qlen >> 8);
			qh[4] = (unsigned char) qlen;
			sent = (send(pgl_embedded_host_sock, qh, 5, MSG_NOSIGNAL) == 5 &&
					send(pgl_embedded_host_sock, sql, off + 1,
						 MSG_NOSIGNAL) == (ssize_t) (off + 1));
			if (!sent || pgl_wire_drain_until_ready_ex(1000, fd) != 0)
				return -1;
		}
	}

	/*
	 * Forward loop.  The client->backend direction is message-framed so that
	 * the client's Terminate ('X') can be swallowed: the resident backend
	 * must survive client disconnects.  Backend->client is a raw forward.
	 */
	{
		int			mstate = 0; /* 0=type, 1=length, 2=payload */
		int			swallow = 0;
		unsigned char lenbuf[4];
		int			lenhave = 0;
		uint32_t	remaining = 0;
		int			terminating = 0;

		while (!terminating)
		{
			struct pollfd pfds[4];
			char		buf[8192];

			pfds[0].fd = fd;
			pfds[0].events = POLLIN;
			pfds[0].revents = 0;
			pfds[1].fd = pgl_embedded_host_sock;
			pfds[1].events = POLLIN;
			pfds[1].revents = 0;
			pfds[2].fd = listen_fd;
			pfds[2].events = POLLIN;
			pfds[2].revents = 0;
			pfds[3].fd = pgl_wire_stop_pipe[0];
			pfds[3].events = POLLIN;
			pfds[3].revents = 0;

			r = poll(pfds, 4, -1);
			if (r < 0)
			{
				if (errno == EINTR)
					continue;
				break;
			}

			/* pgl_native_wire_stop(): leave the session immediately. */
			if (pfds[3].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))
				break;

			/* A newer client preempts this one (psql \c ordering). */
			if (pfds[2].revents & POLLIN)
			{
				int			nfd = accept(listen_fd, NULL, NULL);

				if (nfd >= 0)
				{
					/*
					 * A CancelRequest (libpq PQcancel) must not preempt:
					 * fire the cooperative cancel and keep serving the
					 * current client.  Peek at the startup packet code
					 * without consuming it.
					 */
					unsigned char pk[8];
					struct pollfd cp;
					ssize_t		pn;

					cp.fd = nfd;
					cp.events = POLLIN;
					pn = 0;
					if (poll(&cp, 1, 1000) > 0)
						pn = recv(nfd, pk, sizeof(pk), MSG_PEEK);

					if (pn == (ssize_t) sizeof(pk) &&
						pk[4] == 0x04 && pk[5] == 0xd2 &&
						pk[6] == 0x16 && pk[7] == 0x2e)
					{
						unsigned char packet[16];

						if (!pk[0] && !pk[1] && !pk[2] && pk[3] == sizeof(packet) &&
							pgl_wire_read_startup(nfd, packet, sizeof(packet)) == 0)
							(void) pgl_native_embedded_cancel();
						close(nfd);
						continue;
					}

					next_fd = nfd;
					break;
				}
			}

			/* Listen fd closed by pgl_native_wire_stop(): shut down. */
			if (pfds[2].revents & (POLLERR | POLLHUP | POLLNVAL) ||
				pgl_wire_listen_fd < 0)
				break;

			if (pfds[0].revents & (POLLHUP | POLLERR | POLLNVAL))
				break;
			if (pfds[0].revents & POLLIN)
			{
				r = (int) read(fd, buf, sizeof(buf));
				if (r <= 0)
					break;

				/* Frame and forward, swallowing Terminate. */
				{
					int			i = 0;

					while (i < r && !terminating)
					{
						if (mstate == 0)
						{
							unsigned char type = (unsigned char) buf[i];

							swallow = (type == 'X');
							if (!swallow &&
								send(pgl_embedded_host_sock, &buf[i], 1,
									 MSG_NOSIGNAL) != 1)
							{
								terminating = 1;
								break;
							}
							mstate = 1;
							lenhave = 0;
							i++;
						}
						else if (mstate == 1)
						{
							lenbuf[lenhave++] = (unsigned char) buf[i];
							if (!swallow &&
								send(pgl_embedded_host_sock, &buf[i], 1,
									 MSG_NOSIGNAL) != 1)
							{
								terminating = 1;
								break;
							}
							i++;
							if (lenhave == 4)
							{
								uint32_t mlen =
									((uint32_t) lenbuf[0] << 24) |
									((uint32_t) lenbuf[1] << 16) |
									((uint32_t) lenbuf[2] << 8) |
									(uint32_t) lenbuf[3];

								if (mlen < 4 || mlen > 1024u * 1024u * 1024u)
								{
									terminating = 1;
									break;
								}
								remaining = mlen - 4;
								if (remaining == 0)
								{
									mstate = 0;
									if (swallow)
										terminating = 1;
								}
								else
									mstate = 2;
							}
						}
						else
						{
							size_t	chunk = (size_t) (r - i);

							if (chunk > remaining)
								chunk = remaining;
							if (!swallow &&
								send(pgl_embedded_host_sock, buf + i, chunk,
									 MSG_NOSIGNAL) != (ssize_t) chunk)
							{
								terminating = 1;
								break;
							}
							i += (int) chunk;
							remaining -= (uint32_t) chunk;
							if (remaining == 0)
							{
								mstate = 0;
								if (swallow)
									terminating = 1;
							}
						}
					}
					if (terminating && swallow)
						break;	/* clean client Terminate */
					if (terminating)
						break;	/* forward error: drop client */
				}
			}

			if (pfds[1].revents & (POLLHUP | POLLERR | POLLNVAL))
				break;
			if (pfds[1].revents & POLLIN)
			{
				r = (int) read(pgl_embedded_host_sock, buf, sizeof(buf));
				if (r <= 0)
					break;
				if (send(fd, buf, (size_t) r, MSG_NOSIGNAL) != r)
					break;
			}
		}
	}

	/*
	 * The client is gone but the resident backend must stay alive for the
	 * next connection.  Reset the session (ROLLBACK + DISCARD ALL) so the
	 * next client sees a clean session.  If the backend died, the reset
	 * fails and later connections will simply error out.
	 */
	(void) pgl_wire_reset_session();
	{
		char		drain[256];

		while (poll(&(struct pollfd){.fd = pgl_embedded_host_sock, .events = POLLIN}, 1, 50) > 0)
		{
			if (read(pgl_embedded_host_sock, drain, sizeof(drain)) <= 0)
				break;
		}
	}
	return next_fd;
}

static void *
pgl_wire_accept_main(void *arg)
{
	int			listen_fd = (int) (intptr_t) arg;
	int			r;
	int			client_fd = -1;

	for (;;)
	{
		if (pgl_wire_listen_fd < 0)
			break;

		if (client_fd < 0)
		{
			struct pollfd apfds[2];

			apfds[0].fd = listen_fd;
			apfds[0].events = POLLIN;
			apfds[0].revents = 0;
			apfds[1].fd = pgl_wire_stop_pipe[0];
			apfds[1].events = POLLIN;
			apfds[1].revents = 0;
			r = poll(apfds, 2, -1);
			if (r < 0)
			{
				if (errno == EINTR)
					continue;
				break;
			}
			if (apfds[1].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))
				break;
			if (pgl_wire_listen_fd < 0)
				break;
			if (apfds[0].revents & (POLLHUP | POLLERR | POLLNVAL))
				break;
			if (!(apfds[0].revents & POLLIN))
				continue;

			client_fd = accept(listen_fd, NULL, NULL);
			if (client_fd < 0)
			{
				if (errno == EINTR)
					continue;
				break;
			}
		}

		/*
		 * Serve until the client goes away or a newer client preempts it;
		 * the returned fd (if any) is served next without a fresh accept.
		 */
		{
			int			next;

			(void) fcntl(client_fd, F_SETFD, FD_CLOEXEC);
			next = pgl_wire_serve_client(listen_fd, client_fd);

			close(client_fd);
			client_fd = next;
		}
	}

	if (client_fd >= 0)
		close(client_fd);
	/* The owner joins this thread and closes the listening descriptor. */
	return NULL;
}

int
pgl_native_wire_start(int listen_fd)
{
	pthread_t	thread;

	if (!pgl_embedded_started || listen_fd < 0 || pgl_wire_listen_fd >= 0)
		return -1;

	if (pipe(pgl_wire_stop_pipe) != 0)
		return -1;

	(void) fcntl(pgl_wire_stop_pipe[0], F_SETFD, FD_CLOEXEC);
	(void) fcntl(pgl_wire_stop_pipe[1], F_SETFD, FD_CLOEXEC);
	pgl_wire_listen_fd = listen_fd;

	if (pthread_create(&thread, NULL, pgl_wire_accept_main,
					   (void *) (intptr_t) listen_fd) != 0)
	{
		pgl_wire_listen_fd = -1;
		close(pgl_wire_stop_pipe[0]);
		close(pgl_wire_stop_pipe[1]);
		pgl_wire_stop_pipe[0] = pgl_wire_stop_pipe[1] = -1;
		return -1;
	}
	pgl_wire_accept_thread = thread;
	pgl_wire_accept_thread_valid = 1;
	return 0;
}

int
pgl_native_wire_stop(void)
{
	int			fd = pgl_wire_listen_fd;

	if (fd < 0)
		return 0;
	pgl_wire_listen_fd = -1;

	/* Wake the accept/serve thread out of poll() (closing an fd does not). */
	if (pgl_wire_stop_pipe[1] >= 0)
		(void) write(pgl_wire_stop_pipe[1], "x", 1);

	/*
	 * Wait for the accept thread to leave any active serve session.  After
	 * this returns, nothing but the FE connection itself touches the backend
	 * socket, so disconnect/shutdown cannot race the wire thread for backend
	 * response bytes.
	 */
	if (pgl_wire_accept_thread_valid)
	{
		(void) pthread_join(pgl_wire_accept_thread, NULL);
		pgl_wire_accept_thread_valid = 0;
	}
	(void) close(fd);
	if (pgl_wire_stop_pipe[0] >= 0)
		close(pgl_wire_stop_pipe[0]);
	if (pgl_wire_stop_pipe[1] >= 0)
		close(pgl_wire_stop_pipe[1]);
	pgl_wire_stop_pipe[0] = pgl_wire_stop_pipe[1] = -1;
	return 0;
}

int
pgl_native_embedded_stop(void)
{
	char		terminate[5] = {'X', 0, 0, 0, 4};

	if (!pgl_embedded_started)
		return 0;

	(void) send(pgl_embedded_host_sock, terminate, sizeof(terminate),
				MSG_NOSIGNAL);
	shutdown(pgl_embedded_host_sock, SHUT_WR);

	pthread_join(pgl_embedded_thread, NULL);


	close(pgl_embedded_host_sock);
	pgl_embedded_host_sock = -1;
	pgl_embedded_started = false;
	pgl_embedded_exited = 0;
	return 0;
}
