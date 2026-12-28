# SPDX-License-Identifier: Apache-2.0
EXTENSION = vexec_udf_registry
MODULE_big = vexec_udf_registry
OBJS = registry_ddl.o
DATA = vexec_udf_registry--1.0.sql vexec_udf_registry--1.0--1.1.sql \
       vexec_udf_registry--1.1--1.2.sql vexec_udf_registry--1.2--1.3.sql \
       vexec_udf_registry--1.3--1.4.sql vexec_udf_registry--1.4--1.5.sql
PG_CONFIG ?= pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)

CARGO ?= cargo
CARGO_PROFILE ?= release
CARGO_TARGET_DIR ?= $(CURDIR)/target
export CARGO_TARGET_DIR
REGISTRY = vexec-udf-registry
BINARY = $(CARGO_TARGET_DIR)/$(if $(filter dev,$(CARGO_PROFILE)),debug,$(CARGO_PROFILE))/$(REGISTRY)

.PHONY: registry install-registry uninstall-registry clean-registry test-registry
all: registry
registry:
	$(CARGO) build --locked --profile $(CARGO_PROFILE)

install: install-registry
install-registry: registry
	$(MKDIR_P) '$(DESTDIR)$(bindir)'
	$(INSTALL_PROGRAM) '$(BINARY)' '$(DESTDIR)$(bindir)/$(REGISTRY)'

uninstall: uninstall-registry
uninstall-registry:
	$(RM) '$(DESTDIR)$(bindir)/$(REGISTRY)'

clean: clean-registry
clean-registry:
	$(CARGO) clean --package $(REGISTRY)

installcheck: test-registry
test-registry: registry
	$(CARGO) test --locked --profile $(CARGO_PROFILE)
	python3 test/integration.py '$(BINARY)' '$(PG_CONFIG)'
