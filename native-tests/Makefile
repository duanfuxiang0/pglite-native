CC ?= gcc
CFLAGS ?= -Wall -Wextra -O2 -g
ifeq ($(SANITIZE),true)
CFLAGS += -fsanitize=address,undefined -fno-omit-frame-pointer
LDFLAGS_SAN = -fsanitize=address,undefined
endif
INCLUDES ?=

PGLITE_ROOT ?= ..
PGLITE_ROOT_ABS := $(abspath $(PGLITE_ROOT))
PGLITE_DIST_DIR ?= $(PGLITE_ROOT)/dist
PGLITE_DIST_ABS := $(abspath $(PGLITE_DIST_DIR))
PGLITE_LIBDIR := $(PGLITE_DIST_ABS)/lib
PGLITE_SO := $(PGLITE_LIBDIR)/pglite.so
PGLITE_BUILD_SCRIPT ?= $(PGLITE_ROOT_ABS)/build.sh build

CFLAGS += -DPGLITE_NATIVE_DIST_DEFAULT=\"$(PGLITE_DIST_ABS)\"
CFLAGS += -I$(PGLITE_ROOT_ABS)/pglite/includes -I$(PGLITE_ROOT_ABS)/src/include $(INCLUDES)

LDFLAGS ?=
LDFLAGS += -L$(PGLITE_LIBDIR) -ldl -rdynamic -Wl,-rpath,$(PGLITE_LIBDIR) $(PGLITE_SO) -lxslt -lxml2 -lz -lm $(LDFLAGS_SAN)

.RECIPEPREFIX = >

ALL_TEST_SRCS := $(sort $(wildcard t_*.c))
CONTRACT_TEST_SRCS := $(sort $(wildcard t_contract_*.c))
TEST_SRCS := $(filter-out $(CONTRACT_TEST_SRCS),$(ALL_TEST_SRCS))
TEST_BINS := $(patsubst %.c,%,$(TEST_SRCS))
CONTRACT_TEST_BINS := $(patsubst %.c,%,$(CONTRACT_TEST_SRCS))

.PHONY: all clean test test-contract help

all: $(TEST_BINS) $(CONTRACT_TEST_BINS)

test_util.o: test_util.c test_util.h
>$(CC) $(CFLAGS) -c -o $@ test_util.c

# t_libpq_compat drives the real libpq (dist/lib/libpq.so), not libpglite.
t_libpq_compat: t_libpq_compat.c test_util.o
>$(CC) $(CFLAGS) -I$(PGLITE_ROOT_ABS)/src/interfaces/libpq -o $@ $< test_util.o \
>    -L$(PGLITE_LIBDIR) -lpq -Wl,-rpath,$(PGLITE_LIBDIR) $(LDFLAGS_SAN)

t_%: t_%.c test_util.o $(PGLITE_SO)
>$(CC) $(CFLAGS) -o $@ $< test_util.o $(LDFLAGS)

t_concurrent_query: t_concurrent_query.c test_util.o $(PGLITE_SO)
>$(CC) $(CFLAGS) -pthread -o $@ $< test_util.o $(LDFLAGS) -pthread

t_cancel_api: t_cancel_api.c test_util.o $(PGLITE_SO)
>$(CC) $(CFLAGS) -pthread -o $@ $< test_util.o $(LDFLAGS) -pthread

t_api_surface: t_api_surface.c $(PGLITE_SO)
>$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

$(PGLITE_SO):
>@cd $(PGLITE_ROOT_ABS) && INSTALL_FOLDER="$(PGLITE_DIST_ABS)" $(PGLITE_BUILD_SCRIPT)

# Runs everything build.sh test counts (contract tests included).
test: all
>@set -e; \
for t in $(TEST_BINS) $(CONTRACT_TEST_BINS); do \
	PGLITE_NATIVE_DIST="$(PGLITE_DIST_ABS)" ./$$t; \
done

test-contract: $(CONTRACT_TEST_BINS)
>@set -e; \
for t in $(CONTRACT_TEST_BINS); do \
	PGLITE_NATIVE_DIST="$(PGLITE_DIST_ABS)" ./$$t; \
done

clean:
>@rm -f $(TEST_BINS) $(CONTRACT_TEST_BINS) rfc_audit_0003_0008 *.o

help:
>@echo "make               - build native tests"
>@echo "make test          - run native tests"
>@echo "make test-contract - run contract tests (t_contract_*.c; may fail until fully aligned)"
>@echo "make clean         - clean outputs"
