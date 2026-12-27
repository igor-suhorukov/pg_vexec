# SPDX-License-Identifier: Apache-2.0
EXTENSION = vexec_file_fdw
MODULE_big = vexec_file_fdw
OBJS = reader.o
DATA = vexec_file_fdw--1.0.sql
PG_CONFIG ?= pg_config
VEXEC_INCLUDE ?= $(abspath ../../include)
PG_CPPFLAGS = -I$(VEXEC_INCLUDE)
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)
