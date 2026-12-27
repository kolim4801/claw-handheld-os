CC ?= cc
PKG_CONFIG ?= pkg-config
WAYLAND_SCANNER ?= wayland-scanner

PACKAGES := wayland-client pangocairo glib-2.0
PROTOCOL := protocol/wlr-layer-shell-unstable-v1.xml
XDG_SHELL ?= $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)/stable/xdg-shell/xdg-shell.xml
CPPFLAGS += $(shell $(PKG_CONFIG) --cflags $(PACKAGES))
CFLAGS ?= -O2
CFLAGS += -std=c11 -Wall -Wextra -Wpedantic
LDLIBS += $(shell $(PKG_CONFIG) --libs $(PACKAGES))

claw-caption-overlay: overlay.c wlr-layer-shell-protocol.c wlr-layer-shell-client-protocol.h xdg-shell-protocol.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ overlay.c wlr-layer-shell-protocol.c xdg-shell-protocol.c $(LDLIBS)

wlr-layer-shell-client-protocol.h: $(PROTOCOL)
	$(WAYLAND_SCANNER) client-header $< $@

wlr-layer-shell-protocol.c: $(PROTOCOL)
	$(WAYLAND_SCANNER) private-code $< $@

xdg-shell-protocol.c: $(XDG_SHELL)
	$(WAYLAND_SCANNER) private-code $< $@

.PHONY: clean
clean:
	rm -f claw-caption-overlay wlr-layer-shell-client-protocol.h wlr-layer-shell-protocol.c xdg-shell-protocol.c
