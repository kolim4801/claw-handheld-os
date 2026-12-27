CC ?= gcc
STRIP ?= strip
WAYLAND_SCANNER ?= wayland-scanner
PKG_CONFIG ?= pkg-config
CFLAGS ?= -O2
override CFLAGS += -std=c17 -D_GNU_SOURCE -Wall -Wextra -Werror
BUILD ?= build
WAYLAND_CFLAGS = $(shell $(PKG_CONFIG) --cflags wayland-client)
WAYLAND_LIBS = $(shell $(PKG_CONFIG) --libs wayland-client)

PROGRAMS := claw-activity-check claw-ai-terminal claw-audio-output claw-boot-timeline \
	claw-bridge claw-dictation claw-display-output claw-dolphin-controllers \
	claw-eden-controllers claw-game-session claw-hdmi-edid claw-home-keyd \
	claw-home-reset claw-idle-power claw-launch claw-low-battery \
	claw-miracast-panel claw-openbor-sor4-profile claw-panels claw-power-mode \
	claw-s6-generate claw-screencast-backend claw-usb-controller-recover claw-wait-signals
BINARIES := $(PROGRAMS:%=$(BUILD)/%)

PROTOCOLS := wlr-foreign-toplevel-management-unstable-v1 virtual-keyboard-unstable-v1
PROTOCOL_C := $(PROTOCOLS:%=$(BUILD)/%-protocol.c)
PROTOCOL_H := $(PROTOCOLS:%=$(BUILD)/%-client-protocol.h)

all: $(BINARIES)

$(BUILD):
	mkdir -p "$@"

vpath %.xml proto ../keyboard/proto
$(BUILD)/%-client-protocol.h: %.xml | $(BUILD)
	$(WAYLAND_SCANNER) client-header $< $@

$(BUILD)/%-protocol.c: %.xml | $(BUILD)
	$(WAYLAND_SCANNER) private-code $< $@

$(BUILD)/claw-bridge: claw-bridge.c $(PROTOCOL_C) $(PROTOCOL_H)
	$(CC) $(CFLAGS) -I$(BUILD) $(WAYLAND_CFLAGS) -o $@ claw-bridge.c $(PROTOCOL_C) $(WAYLAND_LIBS)
	$(STRIP) $@

$(BUILD)/claw-%: claw-%.c | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $<
	$(STRIP) $@

$(BUILD)/claw-dolphin-controllers: claw-eden-controllers.c

check: all
	@for bin in $(BINARIES); do \
		test -f "$$bin" && test -x "$$bin" || { echo "Missing or non-executable: $$bin" >&2; exit 1; }; \
	done

clean:
	rm -rf -- "$(BUILD)"

.PHONY: all check clean
