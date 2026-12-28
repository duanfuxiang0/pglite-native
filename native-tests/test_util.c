#define _GNU_SOURCE

#include "test_util.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef PGLITE_NATIVE_DIST_DEFAULT
#define PGLITE_NATIVE_DIST_DEFAULT "../dist"
#endif

const char *
tu_dist_dir(void)
{
	const char *env = getenv("PGLITE_NATIVE_DIST");

	if (env && *env)
		return env;

	env = getenv("PGLITE_DIST_DIR");
	if (env && *env)
		return env;

	return PGLITE_NATIVE_DIST_DEFAULT;
}

void
tu_die(const char *msg)
{
	fprintf(stderr, "FAIL: %s\n", msg ? msg : "(null)");
	exit(1);
}

void
tu_assert(int condition, const char *msg)
{
	if (!condition)
		tu_die(msg);
}

int
tu_ensure_dynshmem_dir(void)
{
	/* No process-global directory is needed for native mmap segments. */
	return 0;
}

int
tu_make_temp_prefix(char *out_prefix, size_t out_prefix_len, const char *tag)
{
	char tmpl[PATH_MAX];
	const char *safe_tag = (tag && *tag) ? tag : "test";
	int len;

	len = snprintf(tmpl, sizeof(tmpl), "/tmp/pglite-native-%s-XXXXXX", safe_tag);
	if (len < 0 || (size_t) len >= sizeof(tmpl))
		return -1;

	if (out_prefix_len <= (size_t) len)
		return -1;

	memcpy(out_prefix, tmpl, (size_t) len + 1);
	if (mkdtemp(out_prefix) == NULL)
		return -1;
	return 0;
}

int
tu_prepare_prefix(const char *prefix, const char *dist_dir)
{
	struct stat st;

	/* Exercise the public API with a plain data directory. Runtime assets
	 * live in the distribution; never install executables into a database. */
	return prefix && dist_dir && stat(prefix, &st) == 0 && S_ISDIR(st.st_mode)
		? 0 : -1;
}

int
tu_write_file(const char *path, const char *contents)
{
	FILE *fp;

	if (!path || !*path)
		return -1;

	fp = fopen(path, "w");
	if (!fp)
		return -1;

	if (contents && *contents)
	{
		if (fwrite(contents, 1, strlen(contents), fp) != strlen(contents))
		{
			fclose(fp);
			return -1;
		}
	}

	if (fclose(fp) != 0)
		return -1;

	return 0;
}

int
tu_rm_rf(const char *path)
{
	char cmd[PATH_MAX * 2];
	int len;

	if (!path || !*path)
		return -1;

	len = snprintf(cmd, sizeof(cmd), "rm -rf \"%s\"", path);
	if (len < 0 || (size_t) len >= sizeof(cmd))
		return -1;

	return system(cmd) == 0 ? 0 : -1;
}
