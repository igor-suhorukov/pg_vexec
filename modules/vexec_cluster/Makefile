# SPDX-License-Identifier: Apache-2.0
MODULE_big = vexec_cluster
EXTENSION = vexec_cluster
DATA = vexec_cluster--1.0.sql vexec_cluster--1.0--1.1.sql vexec_cluster--1.1--1.2.sql
OBJS = src/input.o src/aggregate.o src/diagnostics.o src/kmeans.o src/distributed.o src/density.o src/spatial.o src/fit.o src/hdbscan.o cpu_fit.o medoids.o distance.o parallel.o
REGRESS = cluster
REGRESS_OPTS = --inputdir=test --outputdir=test
EXTRA_CLEAN = test/results test/regression.diffs test/regression.out cpu_fit.cpp medoids.cpp vk_hdbscan.cpp
EXTRA_CLEAN += .vulkan .vulkan-0 .vulkan-1 vk_context.cpp vk_context.o vk_context.bc \
               vk_hdbscan.o vk_hdbscan.bc dynload.o dynload.bc

# Keep the managed checkout separate from a caller's read-only source tree.
HDBSCAN_COMMIT := 4e0cc2a350ef668067a0aa858a10cef6c2ea3d0c
hdbscan_dir := $(if $(strip $(HDBSCAN_SRC)),$(HDBSCAN_SRC),.cache/duckdb-hdbscan-$(HDBSCAN_COMMIT))
engine := $(hdbscan_dir)/src
headers := $(addprefix $(engine)/,cpu_hdbscan.hpp distance.hpp parallel.hpp postprocess.hpp)
sources := $(addprefix $(engine)/,cpu_hdbscan.cpp distance.cpp parallel.cpp postprocess.cpp)
# A standalone module build (including Dockerfile.cluster) can use the
# headers installed by the matching vexec package.
VEXEC_INCLUDE ?= $(if $(wildcard $(srcdir)/../../include/vexec_kmeans.h),$(srcdir)/../../include,$(shell $(PG_CONFIG) --includedir-server)/extension/vexec)
PG_CPPFLAGS = -I$(engine) -I$(VEXEC_INCLUDE)
PG_CFLAGS = -ffp-contract=off
PG_CXXFLAGS = -std=c++17 -ffp-contract=off
SHLIB_LINK = -lstdc++ -pthread

# The compute engine loads Vulkan at runtime. Only its headers and shader
# compiler are needed at build time. A CPU-only build needs neither.
HDBSCAN_VULKAN ?= auto
GLSLC ?= glslc
vulkan := $(HDBSCAN_VULKAN)
ifeq ($(vulkan),auto)
vulkan := $(shell command -v $(GLSLC) >/dev/null && \
  echo '#include <vulkan/vulkan.h>' | $(CXX) $(CPPFLAGS) -x c++ -E -dM - 2>/dev/null | \
  grep -q VK_KHR_cooperative_matrix && echo 1 || echo 0)
endif
ifeq ($(vulkan),1)
OBJS += vk_context.o vk_hdbscan.o dynload.o
PG_CPPFLAGS += -DHDBSCAN_HAVE_VULKAN -I.vulkan
SHLIB_LINK += -ldl
shaders := knn_tile boruvka_minedge medoid_sum knn_tile_cm boruvka_minedge_cm subgroup_probe
spirv := $(addprefix .vulkan/,$(addsuffix .spv.inc,$(shaders)))
sources += $(addprefix $(engine)/,vulkan/context.cpp vulkan/vk_hdbscan.cpp platform/dynload.cpp)
sources += $(addprefix $(engine)/vulkan/shaders/,$(addsuffix .comp,$(shaders)))
headers += $(addprefix $(engine)/,vulkan/context.hpp vulkan/vk_hdbscan.hpp platform/dynload.hpp)
else ifneq ($(vulkan),0)
$(error HDBSCAN_VULKAN must be auto, 0 or 1)
endif

PG_CONFIG ?= pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)

src/fit.o src/kmeans.o src/distributed.o src/density.o: $(VEXEC_INCLUDE)/vexec_resource.h

BITCODE_CXXFLAGS += -std=c++17 -ffp-contract=off
src/hdbscan.o src/hdbscan.bc: src/vulkan_kmeans.inc
$(addprefix src/,$(foreach m,fit input aggregate diagnostics kmeans distributed density,$(m).o $(m).bc)): src/cluster.h
src/density.o src/density.bc src/kmeans.o src/distributed.o src/kmeans.bc src/distributed.bc: src/kmeans.h $(VEXEC_INCLUDE)/vexec_kmeans.h
src/spatial.o src/spatial.bc: $(headers)
bridge := src/hdbscan.o src/hdbscan.bc cpu_fit.o cpu_fit.bc medoids.o medoids.bc
$(bridge) $(filter src/%.o,$(OBJS)) $(filter src/%.bc,$(OBJS:.o=.bc)): src/hdbscan.h

# Switching build modes must recompile the bridge and relink the module.
# PGXS marks all targets secondary, so a missing stamp alone does not
# invalidate an existing object. Force it only on a mode change.
ifeq ($(wildcard .vulkan-$(vulkan)),)
.PHONY: .vulkan-$(vulkan)
endif
$(bridge): .vulkan-$(vulkan)
.vulkan-$(vulkan):
	@rm -f .vulkan-0 .vulkan-1
	@touch $@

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
$(bridge) distance.o parallel.o distance.bc parallel.bc: $(headers)

# Only patch private copies. Poll cancellation without a PostgreSQL
# longjmp through C++ stack frames.
cpu_fit.cpp: $(engine)/cpu_hdbscan.cpp src/interrupts.patch
	patch -s -f -F0 -o $@ $< < src/interrupts.patch
medoids.cpp: $(engine)/postprocess.cpp src/medoids.patch
	patch -s -f -F0 -o $@ $< < src/medoids.patch

ifeq ($(vulkan),1)
.vulkan/%.spv.inc: $(engine)/vulkan/shaders/%.comp src/cosine.sed
	@mkdir -p .vulkan
	sed -E -f src/cosine.sed $< > .vulkan/$*.comp
	@test "$*" = subgroup_probe || grep -q 'precise float residual =' .vulkan/$*.comp
	$(GLSLC) --target-env=vulkan1.2 -O -mfmt=num -o $@ .vulkan/$*.comp

vk_context.cpp: $(engine)/vulkan/context.cpp src/vulkan-interrupts.patch src/vulkan_details.inc
	patch -s -f -F0 -o $@ $< < src/vulkan-interrupts.patch
vk_hdbscan.cpp: $(engine)/vulkan/vk_hdbscan.cpp src/vulkan-options.patch
	patch -s -f -F0 -o $@ $< < src/vulkan-options.patch
vk_context.o vk_context.bc vk_hdbscan.o vk_hdbscan.bc: src/hdbscan.h $(headers)
vk_hdbscan.o vk_hdbscan.bc: $(spirv)
.vulkan/kmeans.spv.inc: src/kmeans.comp
	@mkdir -p .vulkan
	$(GLSLC) --target-env=vulkan1.2 -O -mfmt=num -o $@ $<
src/hdbscan.o src/hdbscan.bc: .vulkan/kmeans.spv.inc .vulkan/kmeans64.spv.inc .vulkan/kmeans_cm.spv.inc
.vulkan/kmeans64.spv.inc: src/kmeans.comp
	@mkdir -p .vulkan
	$(GLSLC) --target-env=vulkan1.2 -DFP64 -O -mfmt=num -o $@ $<
.vulkan/kmeans_cm.spv.inc: src/kmeans_cm.comp
	@mkdir -p .vulkan
	$(GLSLC) --target-env=vulkan1.2 -O -mfmt=num -o $@ $<
dynload.o dynload.bc: $(engine)/platform/dynload.cpp $(headers)
dynload.o:
	$(COMPILE.cc) -o $@ $<
dynload.bc:
	$(COMPILE.cxx.bc) -o $@ $<
endif
.DELETE_ON_ERROR:
