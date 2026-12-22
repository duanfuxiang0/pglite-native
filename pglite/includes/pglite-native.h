#ifndef PGLITE_NATIVE_H
#define PGLITE_NATIVE_H

#include <stdbool.h>
#include <stdio.h>

#ifndef EMSCRIPTEN_KEEPALIVE
#define EMSCRIPTEN_KEEPALIVE
#endif

#ifdef __cplusplus
extern "C" {
#endif

int EMSCRIPTEN_KEEPALIVE pgl_native_startup(const char *prefix, const char *dbname);
const char *pgl_native_initdb_feed_path(void);
int pgl_native_run_initdb_helper(const char *prefix, const char *dbname);
void pgl_native_set_initdb_feed_mode(bool enabled);
void pgl_native_prepare_shutdown(void);

int pgl_native_embedded_start(const char *prefix, const char *dbname);
int pgl_native_embedded_socket(void);
int pgl_native_embedded_stop(void);
int pgl_native_wire_serve_fd(int fd);
int pgl_native_wire_start(int listen_fd);
int pgl_native_embedded_alive(void);
void pgl_native_embedded_debug_kill(void);
int pgl_native_wire_stop(void);
int pgl_native_embedded_cancel(void);
void pgl_native_embedded_restore_host_signals(void);
int EMSCRIPTEN_KEEPALIVE pgl_native_initdb_if_needed(void);
int EMSCRIPTEN_KEEPALIVE pgl_native_start_backend(const char *dbname);
int EMSCRIPTEN_KEEPALIVE pgl_run_sql_stream(FILE *stream, const char *dbname, const char *username);
int EMSCRIPTEN_KEEPALIVE pgl_run_sql_file(const char *path, const char *dbname, const char *username);
int EMSCRIPTEN_KEEPALIVE pgl_native_run_sql_file(const char *path, const char *dbname, const char *username);

#ifdef __cplusplus
}
#endif

#endif /* PGLITE_NATIVE_H */

