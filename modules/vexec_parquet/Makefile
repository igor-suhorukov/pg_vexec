# SPDX-License-Identifier: Apache-2.0
#
# vexec_parquet: a table access method of Parquet files, read and written by
# Apache Arrow C++ alone, on the local filesystem or S3, with vexec's batch
# source and sink.  Built by PGXS against an installed PostgreSQL 19 --
# vanilla REL_19_STABLE -- vexec's headers in pg_accel's include/, and Arrow
# C++ with Parquet (pkg-config arrow parquet; Apache's Debian packages
# libarrow-dev and libparquet-dev, docker/Dockerfile.parquet):
#
#   make PG_CONFIG=/usr/local/pgsql/bin/pg_config
#   make PG_CONFIG=... install
#   make PG_CONFIG=... installcheck   (a server with vexec and vexec_parquet
#                                      preloaded, max_prepared_transactions
#                                      above 0: test/regress.conf's)
#
# installcheck runs the tests that need nothing else; test/vexec/parquet.sh
# runs them in an instance of its own with the rest: files of another writer
# (external_arrow, pyarrow's; encodings, their text in databases not UTF-8;
# geo, GeoParquet's read as PostGIS's types, where PostGIS is installed;
# nested, lists and maps read as arrays, hstore and jsonb), S3 (s3, moto's
# server), and the isolation specs.
#
# The C++ is engine/ alone, behind its C interface (engine/engine.h).

MODULE_big = vexec_parquet
OBJS = \
	engine/engine.o \
	engine/iceberg.o \
	engine/lakefs.o \
	engine/deletes.o \
	engine/commit.o \
	src/am.o \
	src/catalog.o \
	src/convert.o \
	src/copy.o \
	src/split.o \
	src/dml.o \
	src/filter.o \
	src/footers.o \
	src/functions.o \
	src/geo.o \
	src/lakefs.o \
	src/lineage.o \
	src/listing.o \
	src/matview.o \
	src/module.o \
	src/nested.o \
	src/options.o \
	src/projection.o \
	src/read.o \
	src/scan.o \
	src/stats.o \
	src/table.o \
	src/tombstones.o \
	src/vexec.o \
	src/year.o \
	src/write.o
PGFILEDESC = "vexec_parquet - Parquet tables through Apache Arrow C++"

EXTENSION = vexec_parquet
DATA = vexec_parquet--1.0.sql vexec_parquet--1.0--1.1.sql vexec_parquet--1.1--1.2.sql vexec_parquet--1.2--1.3.sql vexec_parquet--1.3--1.4.sql vexec_parquet--1.4--1.5.sql

REGRESS = setup types dml mvcc options external copy vexec fetch footers cpu projection
REGRESS_OPTS = --inputdir=test --outputdir=test
ISOLATION = vpq_update vpq_locks vpq_upsert vpq_serializable vpq_compaction
ISOLATION_OPTS = --inputdir=test --outputdir=test/isolation --load-extension=vexec_parquet
EXTRA_CLEAN = test/results test/regression.diffs test/regression.out test/isolation

VEXEC_INCLUDE ?= $(srcdir)/../../include
ARROW_CFLAGS ?= $(shell pkg-config --cflags arrow parquet arrow-s3)
ARROW_LIBS ?= $(shell pkg-config --libs arrow parquet arrow-s3)

PG_CPPFLAGS = -I$(srcdir)/src -I$(srcdir)/engine -I$(VEXEC_INCLUDE)
SHLIB_LINK = $(ARROW_LIBS) -lstdc++ -lz -lzstd -lsnappy -lcurl

PG_CONFIG ?= pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)

# Arrow's headers need C++20; the engine names no PostgreSQL header
$(filter engine/%.o,$(OBJS)): CXXFLAGS += -std=c++20 $(ARROW_CFLAGS)
$(filter engine/%.o,$(OBJS)): engine/iceberg.h engine/engine.h
engine/engine.o: engine/range_cost.h
engine/engine.o engine/lakefs.o: engine/lakefs.h
$(filter src/%.o,$(OBJS)): src/vexec_parquet.h engine/engine.h
src/copy.o src/options.o src/write.o: src/vpq_copy.h
src/vexec.o src/year.o: src/year.h $(VEXEC_INCLUDE)/vexec_source.h
src/vexec.o: $(VEXEC_INCLUDE)/vexec_resource.h
src/geo.o: $(VEXEC_INCLUDE)/vexec_geo_bounds.h

engine/engine.o: engine/split_input.h
src/split.o: $(VEXEC_INCLUDE)/vexec_copy.h
