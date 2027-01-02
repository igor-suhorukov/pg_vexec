# SPDX-License-Identifier: Apache-2.0
# Compile the matching PostgreSQL 19 dump sources without modifying that tree.
PG_CONFIG ?= pg_config
PG_SRC ?= ../../../postgres
DUMP := $(abspath $(PG_SRC))/src/bin/pg_dump
bindir ?= $(shell $(PG_CONFIG) --bindir)
libdir := $(shell $(PG_CONFIG) --libdir)
CPPFLAGS += -I. -I$(DUMP) -I$(shell $(PG_CONFIG) --includedir-server) \
	-I$(shell $(PG_CONFIG) --includedir) -I$(shell $(PG_CONFIG) --pkgincludedir)/internal \
	$(shell $(PG_CONFIG) --cppflags)
CFLAGS += $(shell $(PG_CONFIG) --cflags)
LDFLAGS += -L$(libdir) -L$(shell $(PG_CONFIG) --pkglibdir) -Wl,-rpath,$(libdir) $(shell $(PG_CONFIG) --ldflags)
LDLIBS += -lpgfeutils -lpq $(shell $(PG_CONFIG) --libs)
# Same object set as src/bin/pg_dump/Makefile, plus our archive writer.
objects = pg_dump common pg_dump_sort compress_gzip compress_io compress_lz4 \
	compress_none compress_zstd connectdb dumputils filter parallel \
	pg_backup_archiver pg_backup_custom pg_backup_db pg_backup_directory \
	pg_backup_null pg_backup_tar pg_backup_utils columnar large_objects globals
OBJS := $(addprefix build/,$(addsuffix .o,$(objects)))

all: pg_dump_parquet

pg_dump_parquet: $(OBJS)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ $(LDLIBS)

build: | check-version
	mkdir -p $@

check-version:
	@$(PG_CONFIG) --version | grep -q '^PostgreSQL 19' || { echo "Set PG_CONFIG to PostgreSQL 19's pg_config" >&2; exit 1; }
	@test -f '$(DUMP)/pg_dump.c' || { echo 'Set PG_SRC to the matching PostgreSQL 19 source tree' >&2; exit 1; }

build/pg_dump.c: $(DUMP)/pg_dump.c pg_dump.patch | build
	patch --batch --fuzz=0 -o $@ $< < pg_dump.patch

build/pg_dumpall.c: $(DUMP)/pg_dumpall.c pg_dumpall.patch | build
	patch --batch --fuzz=0 -o $@ $< < pg_dumpall.patch

build/pg_dump.o: build/pg_dump.c
build/columnar.o: columnar.c | build
build/large_objects.o: large_objects.c | build
build/globals.o: globals.c build/pg_dumpall.c
build/pg_dump.o build/columnar.o build/large_objects.o build/globals.o:
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -c $< -o $@
build/%.o: $(DUMP)/%.c | build
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -c $< -o $@

-include $(OBJS:.o=.d)

VEXEC_ROOT ?= ../..
notice_package = pg_dump_parquet
notice_extra = $(PG_SRC)/COPYRIGHT
include $(VEXEC_ROOT)/modules/notices.mk

install: all
	install -d '$(DESTDIR)$(bindir)'
	install -m 755 pg_dump_parquet '$(DESTDIR)$(bindir)/'
	install -d '$(DESTDIR)$(bindir)/pg_dump_parquet_io'
	install -m 644 pg_dump_parquet_io/*.py '$(DESTDIR)$(bindir)/pg_dump_parquet_io/'
uninstall: uninstall-notices
	$(RM) '$(DESTDIR)$(bindir)/pg_dump_parquet' $(addprefix '$(DESTDIR)$(bindir)/',$(wildcard pg_dump_parquet_io/*.py))
	rmdir '$(DESTDIR)$(bindir)/pg_dump_parquet_io'
clean:
	$(RM) -r build pg_dump_parquet

check-upstream: all
	bash test/upstream.sh '$(abspath $(PG_SRC))' '$(PG_CONFIG)'
check-export: all
	PATH='$(shell $(PG_CONFIG) --bindir)':"$$PATH" python3 test/export.py
check: check-upstream check-export
bench: all
	PATH='$(shell $(PG_CONFIG) --bindir)':"$$PATH" python3 test/bench.py

.DELETE_ON_ERROR:
.PHONY: all clean install uninstall check check-upstream check-export check-version bench
