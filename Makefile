# SPDX-License-Identifier: Apache-2.0
.DEFAULT_GOAL := all

project := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
O ?= out
output := $(abspath $(O))
KBUILD_DIR ?= $(output)/deps/kbuild
BLINK_DIR ?= $(output)/deps/blink
kbuild := $(abspath $(KBUILD_DIR))
blink := $(abspath $(BLINK_DIR))
blink_archive := $(blink)/o//blink/blink.a
HOSTCC ?= cc
PKG_CONFIG ?= pkg-config
FLTK_CONFIG ?= fltk-config
gui_packages := x11 cairo pangocairo pangoft2 gdk-pixbuf-2.0 gio-2.0 json-c librsvg-2.0 libpng fontconfig
host_packages := $(gui_packages) alsa

PREFIX ?= /usr
BINDIR ?= $(PREFIX)/bin
DATADIR ?= $(PREFIX)/share
CFLAGS ?= -O2 -g
V ?= 0
quiet := $(if $(filter 1,$(V)),,quiet_)
Q := $(if $(filter 1,$(V)),,@)
export quiet Q

.PHONY: all fetch fetch-check install check check-gui FORCE
all: $(blink_archive) $(output)/scripts/basic/fixdep
	+$(Q)$(MAKE) --no-print-directory -rR -C '$(output)' \
	    -f '$(project)/support/kbuild.mk' -f '$(kbuild)/scripts/Makefile.build' \
	    srctree='$(kbuild)' objtree=. VPATH='$(project)' obj=src CC='$(CC)' \
	    CXX='$(CXX)' \
	    KBUILD_CPPFLAGS='-D_GNU_SOURCE -I$(blink)' \
	    KBUILD_CFLAGS='$(CFLAGS) -std=c11 -Wall -Wextra -Wformat=2 -pthread' \
	    BLINK_ARCHIVE='$(blink_archive)' XJ_LDFLAGS='$(LDFLAGS)' \
        HOST_CFLAGS="$$( $(PKG_CONFIG) --cflags $(host_packages) )" \
        HOST_LIBS="$$( $(PKG_CONFIG) --libs $(host_packages) )" \
        GLIB_LIBS="$$( $(PKG_CONFIG) --libs glib-2.0 )" \
        XJ_CXXFLAGS='$(CFLAGS) $(CXXFLAGS) -std=c++17 -Wall -Wextra -Wformat=2' \
        FLTK_CFLAGS="$$( $(FLTK_CONFIG) --cxxflags )" FLTK_LIBS="$$( $(FLTK_CONFIG) --ldflags )"

fetch:
	$(Q)sh '$(project)/support/fetch.sh' '$(project)' '$(output)'

fetch-check:
	$(Q)sh '$(project)/support/fetch.sh' '$(project)' '$(output)' --verify-only

$(blink)/config.h:
	$(Q)test -f '$(blink)/configure' || { echo 'Run make fetch first' >&2; exit 1; }
	$(Q)cd '$(blink)' && sh ./configure --disable-jit --disable-metal --disable-overlays CC='$(CC)'

$(blink_archive): $(blink)/config.h
	+$(Q)$(MAKE) --no-print-directory -C '$(blink)' o//blink/blink.a

$(kbuild)/scripts/basic/fixdep.c:
	@echo 'Run make fetch first' >&2
	@exit 1

$(output)/scripts/basic/fixdep: $(kbuild)/scripts/basic/fixdep.c
	$(Q)mkdir -p '$(@D)'
	$(Q)$(HOSTCC) -O2 -I$(kbuild)/scripts/include -o '$@' '$<'

install: all
	$(Q)install -Dm755 '$(output)/src/xj380' '$(DESTDIR)$(BINDIR)/xj380'
	$(Q)install -Dm755 '$(output)/src/xj380-gui' '$(DESTDIR)$(BINDIR)/xj380-gui'
	$(Q)install -Dm644 '$(project)/support/xj380layer.desktop' '$(DESTDIR)$(DATADIR)/applications/xj380layer.desktop'
	$(Q)install -Dm644 '$(project)/LICENSE' '$(DESTDIR)$(DATADIR)/licenses/xj380layer/LICENSE'
	$(Q)install -Dm644 '$(blink)/LICENSE' '$(DESTDIR)$(DATADIR)/licenses/xj380layer/Blink'
	$(Q)install -Dm644 '$(project)/bundle/NOTICE.md' '$(DESTDIR)$(DATADIR)/licenses/xj380layer/XJ380-bundle.md'
	$(Q)install -Dm644 '$(project)/bundle/SHA256SUMS' '$(DESTDIR)$(DATADIR)/licenses/xj380layer/SHA256SUMS'
	$(Q)install -m644 '$(project)'/bundle/licenses/* '$(DESTDIR)$(DATADIR)/licenses/xj380layer/'

check: all
	$(Q)cd '$(project)/bundle' && sha256sum -c SHA256SUMS
	$(Q)sh '$(project)/tests/static.sh' '$(output)' '$(CC)'

check-gui: all
	$(Q)xvfb-run -a sh '$(project)/tests/gui.sh' '$(output)' '$(CC)'
