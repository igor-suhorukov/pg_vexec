# SPDX-License-Identifier: Apache-2.0
MODULE_big = vexec_python
OBJS = dispatch.o roles.o transform.o
EXTENSION = vexec_python
DATA = vexec_python--1.0.sql vexec_python--1.0--1.1.sql
REGRESS = vexec_python vexec_python_roles vexec_python_text
PG_CONFIG ?= pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
VEXEC_INCLUDE ?= $(srcdir)/../../include

# Use PostgreSQL's Python configuration by default. A separately packaged
# plpython3u can supply its interpreter's python3-config explicitly.
PYTHON_CONFIG ?= $(if $(strip $(python_libspec)),,python3-config)
PG_CPPFLAGS = -I$(VEXEC_INCLUDE) $(if $(PYTHON_CONFIG),$(shell $(PYTHON_CONFIG) --includes),$(python_includespec))
SHLIB_LINK = $(if $(PYTHON_CONFIG),$(shell $(PYTHON_CONFIG) --embed --ldflags),$(python_libspec) $(python_additional_libs))
include $(PGXS)
