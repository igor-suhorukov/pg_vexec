# SPDX-License-Identifier: Apache-2.0
MODULE_big = vexec_duckdb
OBJS = am.o storage.o scan.o deleted.o brin.o engine.o
EXTENSION = vexec_duckdb
DATA = vexec_duckdb--1.0.sql vexec_duckdb--1.1.sql vexec_duckdb--1.0--1.1.sql \
	vexec_duckdb--1.1--1.2.sql vexec_duckdb--1.2.sql vexec_duckdb--1.2--1.3.sql \
	vexec_duckdb--1.3--1.4.sql
PGFILEDESC = "vexec_duckdb - DuckDB columnar storage for PostgreSQL and vexec"

PG_CONFIG ?= pg_config
REGRESS = duckdb fixed_types variable_types user_types rewrite foreign_key_reentrant hot_update zero_columns concurrent_index index_cleanup vacuum_cleanup compaction unlogged tablesample tidrange tablespace prepared
ifneq ($(wildcard $(shell $(PG_CONFIG) --sharedir)/extension/postgis.control),)
REGRESS += postgis
endif
REGRESS_OPTS = --inputdir=test --outputdir=test
ISOLATION = visibility mutation_visibility concurrent_index_visibility dead_tid_visibility brin_hot_visibility predicate_visibility vacuum_visibility tablespace_visibility
ISOLATION_OPTS = --inputdir=test --outputdir=test/isolation --load-extension=vexec_duckdb
EXTRA_CLEAN = test/isolation test/results test/regression.diffs test/regression.out

VEXEC_INCLUDE ?= $(srcdir)/../../include
DUCKDB_INCLUDE ?= /usr/local/include
DUCKDB_LIBDIR ?= /usr/local/lib
PG_CPPFLAGS = -I$(VEXEC_INCLUDE)
SHLIB_LINK = -L$(DUCKDB_LIBDIR) -Wl,-rpath,$(DUCKDB_LIBDIR) -lduckdb -lstdc++

PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)

engine.o: CXXFLAGS += -std=c++17 -isystem $(DUCKDB_INCLUDE)
engine.bc: BITCODE_CXXFLAGS += -std=c++17 -isystem $(DUCKDB_INCLUDE)
$(OBJS): engine.h
am.o storage.o scan.o deleted.o brin.o: vd.h
scan.o: $(VEXEC_INCLUDE)/vexec_geo_bounds.h $(VEXEC_INCLUDE)/vexec_resource.h
