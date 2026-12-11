WAYLAND_SCANNER ?= wayland-scanner
CFLAGS ?= -O2 -Wall -Wextra -std=c11 $(shell pkg-config --cflags atspi-2 glib-2.0 gio-2.0)
LDFLAGS ?=
LDLIBS = -lwayland-client -lxkbcommon -lcairo $(shell pkg-config --libs atspi-2 glib-2.0 gobject-2.0 gio-2.0)

SRC = src/hintbox.c src/layer-shell-protocol.c src/virtual-pointer-protocol.c src/xdg-output-protocol.c src/xdg-shell-protocol.c
HDR = src/layer-shell.h src/virtual-pointer.h src/xdg-output.h src/xdg-shell.h

all: hintbox

src/layer-shell.h src/layer-shell-protocol.c &: protocols/wlr-layer-shell-unstable-v1.xml
	$(WAYLAND_SCANNER) client-header protocols/wlr-layer-shell-unstable-v1.xml src/layer-shell.h
	$(WAYLAND_SCANNER) private-code protocols/wlr-layer-shell-unstable-v1.xml src/layer-shell-protocol.c

src/virtual-pointer.h src/virtual-pointer-protocol.c &: protocols/wlr-virtual-pointer-unstable-v1.xml
	$(WAYLAND_SCANNER) client-header protocols/wlr-virtual-pointer-unstable-v1.xml src/virtual-pointer.h
	$(WAYLAND_SCANNER) private-code protocols/wlr-virtual-pointer-unstable-v1.xml src/virtual-pointer-protocol.c

src/xdg-output.h src/xdg-output-protocol.c &: protocols/xdg-output-unstable-v1.xml
	$(WAYLAND_SCANNER) client-header protocols/xdg-output-unstable-v1.xml src/xdg-output.h
	$(WAYLAND_SCANNER) private-code protocols/xdg-output-unstable-v1.xml src/xdg-output-protocol.c

src/xdg-shell.h src/xdg-shell-protocol.c &: protocols/xdg-shell.xml
	$(WAYLAND_SCANNER) client-header protocols/xdg-shell.xml src/xdg-shell.h
	$(WAYLAND_SCANNER) private-code protocols/xdg-shell.xml src/xdg-shell-protocol.c

hintbox: $(SRC) $(HDR)
	$(CC) $(CFLAGS) $(SRC) $(LDFLAGS) $(LDLIBS) -o $@

clean:
	rm -f hintbox

.PHONY: all clean
