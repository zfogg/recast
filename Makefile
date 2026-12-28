CMAKE_UTILS_DEFAULT_BUILD_TYPE := Release
CMAKE_UTILS_EXTRA_CONFIGURE_ARGS ?= $(CMAKE_FLAGS)
ifeq ($(OS),Windows_NT)
_WINDOWS_HOME := $(subst \,/,$(or $(strip $(USERPROFILE)),$(strip $(HOME))))
ifeq ($(strip $(PREFIX)$(prefix)$(CMAKE_INSTALL_PREFIX)$(filter -DCMAKE_INSTALL_PREFIX=%,$(CMAKE_ARGS) $(CMAKE_EXTRA_FLAGS) $(EXTRA_CMAKE_ARGS))),)
ifneq ($(_WINDOWS_HOME),)
PREFIX := $(_WINDOWS_HOME)
endif
endif
endif
include deps/cmake-utils/make/cmake.mk

.PHONY: help format format-check

help:
	@echo 'Targets: all build configure reconfigure test install uninstall clean distclean rebuild format format-check help'
	@echo 'Options: DEBUG=$(DEBUG) RELEASE=$(RELEASE) BUILD_TYPE=$(BUILD_TYPE) BUILD_DIR=$(BUILD_DIR) PREFIX=$(PREFIX) DESTDIR=$(DESTDIR) JOBS=$(JOBS) CMAKE_ARGS=...'

format:
	find include lib src tests -type f \( -name '*.cpp' -o -name '*.h' \) -exec clang-format -i {} +

format-check:
	find include lib src tests -type f \( -name '*.cpp' -o -name '*.h' \) -exec clang-format --dry-run --Werror {} +
