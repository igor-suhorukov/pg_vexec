# SPDX-License-Identifier: Apache-2.0
MODULE_big = vexec_resource
OBJS = resource.o cgroup.o
EXTENSION = vexec_resource
DATA = vexec_resource--0.1.sql vexec_resource--0.1--0.2.sql vexec_resource--0.2--0.3.sql
DATA += vexec_resource--0.3--0.4.sql
PGFILEDESC = "vexec_resource - admission and buffer budgets for pg_vexec"

PG_CONFIG ?= pg_config
VEXEC_INCLUDE ?= $(srcdir)/../../include
PG_CPPFLAGS = -I$(VEXEC_INCLUDE)
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)

resource.o: $(VEXEC_INCLUDE)/vexec_resource.h
$(OBJS): cgroup.h
