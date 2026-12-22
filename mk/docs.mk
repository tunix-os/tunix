# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# Documentation is independent of kernel images, signing keys and VM startup.
DOXYGEN ?= doxygen
DOCS_OUTPUT ?= $(BUILD_DIR)/docs
.PHONY: docs doxygen
docs doxygen:
	@command -v "$(DOXYGEN)" >/dev/null || { echo 'Install doxygen to build the documentation.' >&2; exit 1; }
	@mkdir -p "$(DOCS_OUTPUT)"
	TUNIX_DOC_ROOT="$(CURDIR)" TUNIX_DOC_OUTPUT="$(abspath $(DOCS_OUTPUT))" "$(DOXYGEN)" docs/doxygen/Doxyfile
	@printf 'Documentation: %s/html/index.html\nWarnings: %s/warnings.log\n' "$(abspath $(DOCS_OUTPUT))" "$(abspath $(DOCS_OUTPUT))"
