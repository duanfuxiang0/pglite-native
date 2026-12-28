#ifndef PGLITE_FRONTEND_H
#define PGLITE_FRONTEND_H

#include "../pglite/includes/pglite-protocol.h"

/* Invoked only after the managed root and lock have been established. */
int pglite_frontend_open(const char *path, const char *dbname,
						 pglite_protocol_conn **out_conn);
int pglite_frontend_close(pglite_protocol_conn **conn_ptr);

/* Last ReadyForQuery status: idle, in transaction, or failed transaction. */
char pglite_frontend_transaction_status(const pglite_protocol_conn *conn);

/* Remove only notifications accepted by the host's registered handlers. */
typedef bool (*pglite_notification_handler)(void *, const char *, const char *);
void pglite_frontend_dispatch(pglite_protocol_conn *conn,
							  pglite_notification_handler handler, void *arg);

/* Bind an existing name or run Parse/Bind with the supplied SQL. */
int pglite_frontend_exec(pglite_protocol_conn *conn, const char *sql, const char *name,
							const pglite_protocol_param *params,
							int32_t param_count, int16_t result_format,
							pglite_protocol_columns_callback columns_cb,
							void *columns_arg,
							pglite_protocol_row_callback row_cb,
							void *row_arg, char **out_error);

#endif
