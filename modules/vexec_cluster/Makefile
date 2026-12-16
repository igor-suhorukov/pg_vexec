# SPDX-License-Identifier: Apache-2.0
MODULE_big = vexec_cluster
EXTENSION = vexec_cluster
DATA = vexec_cluster--1.0.sql
OBJS = src/input.o src/kmeans.o src/segments.o src/fit.o src/hdbscan.o cpu_fit.o distance.o parallel.o
REGRESS = cluster
REGRESS_OPTS = --inputdir=test --outputdir=test
EXTRA_CLEAN = test/results test/regression.diffs test/regression.out cpu_fit.cpp

# Keep the managed checkout separate from a caller's read-only source tree.
HDBSCAN_COMMIT := 2a86f42bc51f3e9fd4104abf4a40f70ca1bb0b4a
hdbscan_dir := $(if $(strip $(HDBSCAN_SRC)),$(HDBSCAN_SRC),.cache/duckdb-hdbscan-$(HDBSCAN_COMMIT))
engine := $(hdbscan_dir)/src
headers := $(addprefix $(engine)/,cpu_hdbscan.hpp distance.hpp parallel.hpp)
sources := $(addprefix $(engine)/,cpu_hdbscan.cpp distance.cpp parallel.cpp)
PG_CPPFLAGS = -I$(engine)
PG_CXXFLAGS = -std=c++17 -ffp-contract=off
SHLIB_LINK = -lstdc++ -pthread

PG_CONFIG ?= pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)

BITCODE_CXXFLAGS += -std=c++17 -ffp-contract=off
src/fit.o src/input.o src/kmeans.o src/segments.o: src/cluster.h
src/kmeans.o src/segments.o: src/kmeans.h
src/fit.o src/hdbscan.o cpu_fit.o: src/hdbscan.h

# A single target for concurrent PGXS object and LLVM bitcode builds.
# Publish the checkout only after the pinned commit has been checked out.
.PHONY: fetch-hdbscan
fetch-hdbscan: $(sources) $(headers)

ifeq ($(strip $(HDBSCAN_SRC)),)
$(sources) $(headers): | $(hdbscan_dir)

$(hdbscan_dir):
	@set -eu; mkdir -p .cache; \
	tmp=$$(mktemp -d .cache/hdbscan.XXXXXXXX); \
	trap 'rm -rf "$$tmp"' EXIT; \
	git clone --no-checkout https://github.com/igor-suhorukov/duckdb-hdbscan "$$tmp"; \
	git -C "$$tmp" checkout --quiet --detach $(HDBSCAN_COMMIT); \
	mv "$$tmp" "$@"
endif

# PGXS's implicit rules search vpath before a first build has cloned the
# sources. Give make their explicit paths and keep objects in this module.
distance.o parallel.o: %.o: $(engine)/%.cpp
	$(COMPILE.cc) -o $@ $<
distance.bc parallel.bc: %.bc: $(engine)/%.cpp
	$(COMPILE.cxx.bc) -o $@ $<
src/hdbscan.o cpu_fit.o distance.o parallel.o src/hdbscan.bc cpu_fit.bc distance.bc parallel.bc: $(headers)

# Only patch the private build copy. The two quadratic loops need to be
# interruptible without a PostgreSQL longjmp through C++ stack frames.
cpu_fit.cpp: $(engine)/cpu_hdbscan.cpp src/interrupts.patch
	patch -s -f -F0 -o $@ $< < src/interrupts.patch
.DELETE_ON_ERROR:
