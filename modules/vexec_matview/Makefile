# SPDX-License-Identifier: Apache-2.0
MODULE_big = vexec_matview
OBJS = matview.o hybrid.o aggregate.o catalog.o match.o variance.o totals.o incremental.o delta.o provider.o destination.o
HEADERS = vexec_matview_source.h vexec_matview_destination.h
EXTENSION = vexec_matview
DATA = vexec_matview--1.0.sql vexec_matview--1.0--1.1.sql vexec_matview--1.1--1.2.sql \
       vexec_matview--1.2--1.3.sql vexec_matview--1.3--1.4.sql vexec_matview--1.4--1.5.sql \
       vexec_matview--1.5--1.6.sql vexec_matview--1.6--1.7.sql vexec_matview--1.7--1.8.sql
DATA += vexec_matview--1.8--1.9.sql vexec_matview--1.9--1.10.sql
DATA += vexec_matview--1.10--1.11.sql
DATA += vexec_matview--1.11--1.12.sql
DATA += vexec_matview--1.12--1.13.sql
DATA += vexec_matview--1.13--1.14.sql
DATA += vexec_matview--1.14--1.15.sql
PGFILEDESC = "vexec_matview - cost-based materialized view substitution"
REGRESS = matview maintenance
ISOLATION = matview_concurrent matview_incremental matview_immediate

PG_CONFIG ?= pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)
