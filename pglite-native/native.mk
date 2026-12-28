# Included by src/backend/Makefile.  Keep PostgreSQL's host port, shared
# library rules and generated headers. pg_main.c includes tcop/postgres.c.
PGLITE_DIR := $(top_srcdir)/pglite-native
PGLITE_INCLUDES := -I$(top_srcdir)/src -I$(top_srcdir)/src/interfaces/libpq
PGLITE_OBJS = $(filter-out main/main.o tcop/postgres.o,$(call expand_subsys,$(OBJS)))
ifeq ($(PORTNAME),darwin)
PGLITE_LINK := -dynamiclib -Wl,-install_name,@rpath/libpglite.dylib
else
PGLITE_LINK := -shared -Wl,-z,defs -Wl,-soname,libpglite.so \
	-Wl,--version-script=$(PGLITE_DIR)/pglite.map
endif

.PHONY: install-native install-native-data
install-native: $(OBJS) install-native-data
	$(CC) $(CFLAGS) $(CPPFLAGS) $(PGLITE_INCLUDES) -c $(PGLITE_DIR)/pg_main.c -o pglite.o
	$(CC) $(CFLAGS) $(CPPFLAGS) $(PGLITE_INCLUDES) -c $(PGLITE_DIR)/pgl_fe.c -o pgl_fe.o
	$(CC) $(CFLAGS) $(CPPFLAGS) $(PGLITE_INCLUDES) -c $(PGLITE_DIR)/pgl_capi.c -o pgl_capi.o
	$(CC) $(CFLAGS) $(PGLITE_LINK) -o libpglite$(DLSUFFIX) pglite.o pgl_fe.o pgl_capi.o $(PGLITE_OBJS) $(LDFLAGS) $(LIBS) -pthread
	$(MKDIR_P) '$(DESTDIR)$(libdir)'
	$(INSTALL_PROGRAM) libpglite$(DLSUFFIX) '$(DESTDIR)$(libdir)/libpglite$(DLSUFFIX)'
	ln -sf libpglite$(DLSUFFIX) '$(DESTDIR)$(libdir)/pglite.so'
