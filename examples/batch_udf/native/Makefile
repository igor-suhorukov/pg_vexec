# SPDX-License-Identifier: Apache-2.0
MODULE_big = vexec_bits
OBJS = bit_counts.o
PG_CONFIG ?= pg_config
ifneq ($(wildcard $(shell $(PG_CONFIG) --includedir-server)/extension/vexec/vexec_vector.h),)
OBJS += vector_bits.o
endif
ifneq ($(wildcard $(shell $(PG_CONFIG) --includedir-server)/extension/vexec/vexec_window.h),)
PG_CPPFLAGS += -DHAVE_VEXEC_WINDOW
endif
NVCC ?= nvcc
NVCCFLAGS ?=

EXTRA_CLEAN += bit_counts_cuda.o

ifeq ($(WITH_CUDA),1)
PG_CPPFLAGS += -DWITH_CUDA
SHLIB_LINK += bit_counts_cuda.o -lcudart -lstdc++
endif

PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)

bit_counts_cuda.o: bit_counts_cuda.cu vector_bits.h
	$(NVCC) $(NVCCFLAGS) -Xcompiler -fPIC -c $< -o $@

ifeq ($(WITH_CUDA),1)
$(shlib): bit_counts_cuda.o
endif
