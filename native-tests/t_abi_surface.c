/*
 * t_abi_surface.c - the stable ABI is versioned and complete.
 *
 * - dlopen the shipped library and resolve every stable public symbol.
 * - readelf must show the PGLITE_API version node.
 * - the conventional libpglite.so name must exist.
 */

#include "test_util.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char *const stable_symbols[] = {
	/* lifecycle */
	"pglite_open", "pglite_close", "pglite_shutdown",
	"pglite_connect", "pglite_disconnect",
	/* queries */
	"pglite_query", "pglite_query_ex", "pglite_query_ex2", "pglite_query_params",
	"pglite_query_all", "pglite_free_results", "pglite_query_batch",
	"pglite_exec",
	/* prepared */
	"pglite_prepare", "pglite_execute_prepared",
	"pglite_execute_prepared_params", "pglite_statement_close",
	/* results */
	"pglite_destroy_result",
	"pglite_result_row_count", "pglite_result_column_count",
	"pglite_result_column_name", "pglite_result_column_type",
	"pglite_result_column_format", "pglite_result_command_tag",
	"pglite_result_error_message",
	"pglite_value_is_null", "pglite_value_text",
	"pglite_value_int32", "pglite_value_int64", "pglite_value_double",
	"pglite_value_length", "pglite_value_bytes",
	/* errors */
	"pglite_error_sqlstate", "pglite_error_message", "pglite_error_detail",
	"pglite_error_hint", "pglite_error_position", "pglite_free_error",
	/* cancel / copy / notify / wire */
	"pglite_cancel",
	"pglite_copy_out", "pglite_copy_in",
	"pglite_notify_listen", "pglite_notify_unlisten", "pglite_notify_poll",
	"pglite_wire_start", "pglite_wire_stop",
	"pglite_engine_name",
	/* protocol layer */
	"pglite_protocol_open", "pglite_protocol_close",
	"pglite_protocol_query", "pglite_protocol_query_ex",
	"pglite_protocol_query_ex2", "pglite_protocol_exec_params",
	"pglite_protocol_copy_out", "pglite_protocol_copy_in",
	"pglite_protocol_notify_poll",
	"pglite_protocol_sqlstate", "pglite_protocol_error_field",
	"pglite_protocol_error_position", "pglite_protocol_command_tag",
	"pglite_protocol_free_error",
	"pglite_protocol_attach_fd", "pglite_protocol_read_response",
	"pglite_protocol_read_response_ex",
	NULL
};

int
main(void)
{
	const char *dist = tu_dist_dir();
	char		so_path[PATH_MAX];
#ifndef __APPLE__
	char		cmd[PATH_MAX + 128];
#endif
	void	   *handle;

	/* Conventional library name must exist. */
#ifdef __APPLE__
	snprintf(so_path, sizeof(so_path), "%s/lib/libpglite.dylib", dist);
#else
	snprintf(so_path, sizeof(so_path), "%s/lib/libpglite.so", dist);
#endif
	tu_assert(access(so_path, F_OK) == 0, "lib/libpglite.so exists");

	handle = dlopen(so_path, RTLD_NOW | RTLD_GLOBAL);
	tu_assert(handle != NULL, "dlopen libpglite.so");

	for (int i = 0; stable_symbols[i] != NULL; i++)
	{
		if (dlsym(handle, stable_symbols[i]) == NULL)
		{
			fprintf(stderr, "FAIL: missing stable symbol %s\n",
					stable_symbols[i]);
			exit(EXIT_FAILURE);
		}
	}
	dlclose(handle);

#ifndef __APPLE__
	/* Version nodes must be present in ELF libraries. */
	snprintf(cmd, sizeof(cmd),
			 "readelf --version-info '%s/lib/libpglite.so' 2>/dev/null "
			 "| grep -q PGLITE_API", dist);
	tu_assert(system(cmd) == 0, "PGLITE_API version node present");

	snprintf(cmd, sizeof(cmd),
			 "readelf --version-info '%s/lib/libpglite.so' 2>/dev/null "
			 "| grep -q PGLITE_BACKEND", dist);
	tu_assert(system(cmd) == 0, "PGLITE_BACKEND version node present");

#endif

	/* Headers must be installed. */
	snprintf(so_path, sizeof(so_path), "%s/include/pglite.h", dist);
	tu_assert(access(so_path, F_OK) == 0, "include/pglite.h installed");
	snprintf(so_path, sizeof(so_path), "%s/include/pglite-protocol.h", dist);
	tu_assert(access(so_path, F_OK) == 0, "include/pglite-protocol.h installed");

	/* pkg-config file must be installed. */
	snprintf(so_path, sizeof(so_path), "%s/lib/pkgconfig/pglite.pc", dist);
	tu_assert(access(so_path, F_OK) == 0, "lib/pkgconfig/pglite.pc installed");

	return 0;
}
