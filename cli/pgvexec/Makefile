# SPDX-License-Identifier: Apache-2.0
PG_CONFIG ?= pg_config
CC ?= cc
prefix ?= $(abspath $(shell $(PG_CONFIG) --bindir)/..)
bindir ?= $(prefix)/bin
docdir ?= $(prefix)/share/doc/pgvexec
CPPFLAGS += -I$(shell $(PG_CONFIG) --includedir) -DPG_BINDIR='"$(shell $(PG_CONFIG) --bindir)"'
CPPFLAGS += -DPG_PLUGIN_DIR='"$(shell $(PG_CONFIG) --pkglibdir)"'
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Wpedantic
CXXFLAGS ?= -O2 -g
CXXFLAGS += -std=c++20 -Wall -Wextra -Werror -fPIC
LDFLAGS += -L$(shell $(PG_CONFIG) --libdir) -Wl,-rpath,$(shell $(PG_CONFIG) --libdir)
LDLIBS += -lpq
LDLIBS += $(if $(filter Linux,$(shell uname -s)),-ldl)
WITH_PARQUET ?= $(shell pkg-config --exists arrow parquet 2>/dev/null && echo 1 || echo 0)
PARQUET_TARGET = $(if $(filter 1,$(WITH_PARQUET)),pgvexec_parquet.so)
OBJECTS = main.o runtime.o extensions.o shell.o output.o json.o io.o csv.o parquet.o

all: pgvexec $(PARQUET_TARGET)
pgvexec: $(OBJECTS)
	$(CC) $(LDFLAGS) -o $@ $(OBJECTS) $(LDLIBS)
$(OBJECTS): pgvexec.h
main.o shell.o: ../../include/vexec_project.h
parquet.o: parquet_api.h
pgvexec_parquet.so: parquet_writer.cpp parquet_api.h
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -shared $(shell pkg-config --cflags arrow parquet) -o $@ parquet_writer.cpp $(LDFLAGS) $(shell pkg-config --libs arrow parquet) -lpq
install: all
	install -d '$(DESTDIR)$(bindir)' '$(DESTDIR)$(docdir)'
	install -m 644 ../../LICENSE ../../NOTICE '$(DESTDIR)$(docdir)/'
	install -m 755 pgvexec-lance '$(DESTDIR)$(bindir)/pgvexec-lance'
	install -m 755 pgvexec '$(DESTDIR)$(bindir)/pgvexec'
	$(if $(PARQUET_TARGET),install -d '$(DESTDIR)$(shell $(PG_CONFIG) --pkglibdir)' && install -m 755 pgvexec_parquet.so '$(DESTDIR)$(shell $(PG_CONFIG) --pkglibdir)/pgvexec_parquet.so',@true)
uninstall:
	$(RM) '$(DESTDIR)$(docdir)/LICENSE' '$(DESTDIR)$(docdir)/NOTICE'
	$(RM) '$(DESTDIR)$(bindir)/pgvexec' '$(DESTDIR)$(bindir)/pgvexec-lance'
	$(RM) '$(DESTDIR)$(shell $(PG_CONFIG) --pkglibdir)/pgvexec_parquet.so'
clean:
	$(RM) $(OBJECTS) pgvexec pgvexec_parquet.so
.PHONY: all install uninstall clean
