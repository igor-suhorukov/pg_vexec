# SPDX-License-Identifier: Apache-2.0
MODULE_big = vexec_cluster
EXTENSION = vexec_cluster
DATA = vexec_cluster--1.0.sql
OBJS = src/input.o src/kmeans.o src/segments.o src/fit.o src/hdbscan.o cpu_fit.o distance.o parallel.o
REGRESS = cluster
REGRESS_OPTS = --inputdir=test --outputdir=test
EXTRA_CLEAN = test/results test/regression.diffs test/regression.out cpu_fit.cpp

# Build only the upstream CPU engine, in this build tree. The source checkout
# may be read-only and may contain objects for a different platform.
ifneq ($(MAKECMDGOALS),clean)
ifeq ($(wildcard $(HDBSCAN_SRC)/src/cpu_hdbscan.cpp),)
$(error Set HDBSCAN_SRC to the duckdb-hdbscan checkout (see README.md))
endif
endif
vpath %.cpp $(HDBSCAN_SRC)/src
PG_CPPFLAGS = -I$(HDBSCAN_SRC)/src
PG_CXXFLAGS = -std=c++17 -ffp-contract=off
SHLIB_LINK = -lstdc++ -pthread

PG_CONFIG ?= pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)

BITCODE_CXXFLAGS += -std=c++17 -ffp-contract=off
src/fit.o src/input.o src/kmeans.o src/segments.o: src/cluster.h
src/kmeans.o src/segments.o: src/kmeans.h
src/fit.o src/hdbscan.o cpu_fit.o: src/hdbscan.h
src/hdbscan.o cpu_fit.o distance.o parallel.o: $(wildcard $(HDBSCAN_SRC)/src/*.hpp)

# Only patch the private build copy. The two quadratic loops need to be
# interruptible without a PostgreSQL longjmp through C++ stack frames.
cpu_fit.cpp: $(HDBSCAN_SRC)/src/cpu_hdbscan.cpp src/interrupts.patch
	patch -s -f -F0 -o $@ $< < src/interrupts.patch
.DELETE_ON_ERROR:
