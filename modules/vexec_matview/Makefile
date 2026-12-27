# SPDX-License-Identifier: Apache-2.0
MODULE_big = vexec_matview
OBJS = matview.o catalog.o match.o variance.o
EXTENSION = vexec_matview
DATA = vexec_matview--1.0.sql vexec_matview--1.0--1.1.sql vexec_matview--1.1--1.2.sql
PGFILEDESC = "vexec_matview - cost-based materialized view substitution"
REGRESS = matview
ISOLATION = matview_concurrent

PG_CONFIG ?= pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)
