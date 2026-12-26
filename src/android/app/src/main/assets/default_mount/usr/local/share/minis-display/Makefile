# Guest-side tools of the OpenMinis Linux desktop, built inside the sandbox
# by `minis-display setup` (or by hand: make && make install).
#
#   minis-display-helper     IME text, clipboard and scale bridge (always)
#   libminis-wlshim.so       zero-copy shim for a wlroots compositor (needs wlroots0.20, EGL)
#   libVkLayer_minis_wsi.so  Vulkan WSI layer: apps present through host buffers (needs vulkan-headers)
#   libminis-crashtrace.so   where a program crashed (signal, address, mapping, backtrace), for vkcheck
#   minis-spike-*            the plan's spike tests (S1-S7)
#
# SPDX-License-Identifier: GPL-3.0-or-later (the tools); protocol XML files keep their own licences.

PREFIX ?= /usr/local
LIBDIR ?= $(PREFIX)/lib/minis-display
BINDIR ?= $(PREFIX)/bin
LAYERDIR ?= $(PREFIX)/share/vulkan/implicit_layer.d
BUILD ?= build
CC ?= cc
CFLAGS ?= -O2 -g -Wall -Wextra -Wno-unused-parameter
SCANNER ?= wayland-scanner
PKG ?= pkg-config
WLR ?= wlroots-0.20

P = protocols
PROTOS = minis-display-helper-v1 minis-android-buffer-pool-v1 linux-dmabuf-v1 \
	input-method-unstable-v2 wlr-data-control-unstable-v1 wlr-output-management-unstable-v1
GEN_H = $(PROTOS:%=$(BUILD)/%-client-protocol.h)
GEN_C = $(PROTOS:%=$(BUILD)/%-protocol.c)
# xdg-shell comes from the wayland-protocols package
XDG_XML = $(shell $(PKG) --variable=pkgdatadir wayland-protocols)/stable/xdg-shell/xdg-shell.xml
XDG = $(BUILD)/xdg-shell-client-protocol.h $(BUILD)/xdg-shell-protocol.c

all: helper shim layer crashtrace spikes
helper: $(BUILD)/minis-display-helper
shim: $(BUILD)/libminis-wlshim.so
layer: $(BUILD)/libVkLayer_minis_wsi.so
crashtrace: $(BUILD)/libminis-crashtrace.so
spikes: $(BUILD)/minis-spike-vk $(BUILD)/minis-spike-shm

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/%-client-protocol.h: $(P)/%.xml | $(BUILD)
	$(SCANNER) client-header $< $@
$(BUILD)/%-protocol.c: $(P)/%.xml | $(BUILD)
	$(SCANNER) private-code $< $@
$(BUILD)/xdg-shell-client-protocol.h: | $(BUILD)
	$(SCANNER) client-header $(XDG_XML) $@
$(BUILD)/xdg-shell-protocol.c: | $(BUILD)
	$(SCANNER) private-code $(XDG_XML) $@

WL_CFLAGS = $(shell $(PKG) --cflags wayland-client)
WL_LIBS = $(shell $(PKG) --libs wayland-client)

$(BUILD)/minis-display-helper: helper/minis-display-helper.c $(GEN_H) $(GEN_C)
	$(CC) $(CFLAGS) -I$(BUILD) $(WL_CFLAGS) -o $@ $< \
		$(BUILD)/minis-display-helper-v1-protocol.c $(BUILD)/input-method-unstable-v2-protocol.c \
		$(BUILD)/wlr-data-control-unstable-v1-protocol.c $(BUILD)/wlr-output-management-unstable-v1-protocol.c \
		$(WL_LIBS)

$(BUILD)/libminis-wlshim.so: shim/minis-wlshim.c $(GEN_H) $(GEN_C)
	$(CC) $(CFLAGS) -fPIC -shared -DWLR_USE_UNSTABLE -I$(BUILD) \
		$(shell $(PKG) --cflags $(WLR) wayland-client wayland-server egl glesv2 libdrm) -o $@ $< \
		$(BUILD)/minis-android-buffer-pool-v1-protocol.c \
		$(shell $(PKG) --libs $(WLR) wayland-client wayland-server egl glesv2) -ldl

$(BUILD)/libVkLayer_minis_wsi.so: vklayer/minis_wsi_layer.c $(GEN_H) $(GEN_C)
	$(CC) $(CFLAGS) -fPIC -shared -I$(BUILD) $(WL_CFLAGS) -o $@ $< \
		$(BUILD)/minis-android-buffer-pool-v1-protocol.c $(BUILD)/linux-dmabuf-v1-protocol.c $(WL_LIBS) -lpthread

$(BUILD)/libminis-crashtrace.so: crashtrace/minis-crashtrace.c | $(BUILD)
	$(CC) $(CFLAGS) -fPIC -shared -o $@ $<

$(BUILD)/minis-spike-vk: spikes/minis-spike-vk.c spikes/common.h $(GEN_H) $(GEN_C) $(XDG)
	$(CC) $(CFLAGS) -I$(BUILD) $(WL_CFLAGS) -o $@ $< $(BUILD)/xdg-shell-protocol.c \
		$(BUILD)/minis-android-buffer-pool-v1-protocol.c $(BUILD)/linux-dmabuf-v1-protocol.c $(WL_LIBS) -lvulkan

$(BUILD)/minis-spike-shm: spikes/minis-spike-shm.c spikes/common.h $(XDG)
	$(CC) $(CFLAGS) -I$(BUILD) $(WL_CFLAGS) -o $@ $< $(BUILD)/xdg-shell-protocol.c $(WL_LIBS)

install:
	install -d $(DESTDIR)$(LIBDIR) $(DESTDIR)$(BINDIR) $(DESTDIR)$(LAYERDIR)
	install -m755 $(BUILD)/minis-display-helper $(DESTDIR)$(BINDIR)/
	[ ! -f $(BUILD)/minis-spike-vk ] || install -m755 $(BUILD)/minis-spike-vk $(DESTDIR)$(BINDIR)/
	[ ! -f $(BUILD)/minis-spike-shm ] || install -m755 $(BUILD)/minis-spike-shm $(DESTDIR)$(BINDIR)/
	[ ! -f $(BUILD)/libminis-wlshim.so ] || install -m755 $(BUILD)/libminis-wlshim.so $(DESTDIR)$(LIBDIR)/
	[ ! -f $(BUILD)/libminis-crashtrace.so ] || install -m755 $(BUILD)/libminis-crashtrace.so $(DESTDIR)$(LIBDIR)/
	if [ -f $(BUILD)/libVkLayer_minis_wsi.so ]; then \
		install -m755 $(BUILD)/libVkLayer_minis_wsi.so $(DESTDIR)$(LIBDIR)/; \
		sed 's|@LIBDIR@|$(LIBDIR)|' vklayer/VkLayer_minis_wsi.json.in > $(DESTDIR)$(LAYERDIR)/VkLayer_minis_wsi.json; \
	fi

clean:
	rm -rf $(BUILD)

.PHONY: all helper shim layer crashtrace spikes install clean
