# SPDX-License-Identifier: Apache-2.0
# Give each package its own copies so removing one leaves the others intact.
datadir ?= $(shell $(PG_CONFIG) --sharedir)
MKDIR_P ?= install -d
INSTALL_DATA ?= install -m 644
notice_dir = $(DESTDIR)$(datadir)/$(notice_package)
notice_files = $(VEXEC_ROOT)/LICENSE $(VEXEC_ROOT)/NOTICE $(notice_extra)

.PHONY: install-notices uninstall-notices
install: install-notices
install-notices:
	$(MKDIR_P) '$(notice_dir)'
	$(INSTALL_DATA) $(notice_files) '$(notice_dir)/'

uninstall-notices:
	$(RM) $(foreach file,$(notdir $(notice_files)),'$(notice_dir)/$(file)')
