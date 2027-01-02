# SPDX-License-Identifier: Apache-2.0
# Optional build of contrib/postgres_fdw. Only the generated copy is edited.
PG_CONFIG ?= pg_config
VEXEC_INCLUDE ?= $(abspath ../../include)
source_dir = $(PG_SRC)/contrib/postgres_fdw
build = build-pg19
.PHONY: all install clean
all: $(build)/postgres_fdw.c
	$(MAKE) -C $(build) USE_PGXS=1 PG_CONFIG="$(PG_CONFIG)" \
		PG_CPPFLAGS="-I$(VEXEC_INCLUDE) -I$(shell $(PG_CONFIG) --includedir)" \
		SHLIB_LINK="-L$(shell $(PG_CONFIG) --libdir) -lpq"

$(build)/postgres_fdw.c: batches.inc prepare.sh $(source_dir)/postgres_fdw.c
	sh prepare.sh "$(source_dir)" "$(build)" "$(PG_CONFIG)"

VEXEC_ROOT ?= ../..
notice_package = vexec_postgres_fdw
notice_extra = $(PG_SRC)/COPYRIGHT
include $(VEXEC_ROOT)/modules/notices.mk

install: all
	$(MAKE) -C $(build) USE_PGXS=1 PG_CONFIG="$(PG_CONFIG)" install

clean:
	$(RM) -r $(build)
