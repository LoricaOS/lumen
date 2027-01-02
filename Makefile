# lumen — the LoricaOS compositor / display server.
#
# Standalone component repo: it fetches a pinned glyph toolkit artifact (libs +
# headers) and builds against it, then packs a signed herald system package
# (lumen.hpkg) carrying /bin/lumen, its cap policy, and the desktop fonts/logo
# assets (so every component that depends on lumen gets fonts transitively).
#
#   make                fetch toolkit + build lumen.elf + pack lumen.hpkg
#   HERALD_KEY=<key>    optional signing key for the package
#   MUSL_CC=<musl-gcc>  musl cross-compiler (defaults to PATH musl-gcc)
MUSL_CC ?= musl-gcc
VERSION       := $(shell cat VERSION)
GLYPH_VERSION := $(shell cat GLYPH_VERSION)

CFLAGS = -O2 -fno-pie -no-pie -Wl,--build-id=none -Wall \
         -DAEGIS_VERSION=\"$(VERSION)\" -Itoolkit/include
SRCS = $(addprefix src/, main.c compositor.c scene.c display.c terminal.c about.c \
       error_viewer.c screenshot.c pins.c switcher.c finder.c projects.c lumen_server.c menu.c)

all: lumen.hpkg

# A header's presence says nothing about the installed wire layout. Check
# VERSION even when switching back to an older release with older mtimes.
SDK = toolkit/include/glyph.h toolkit/include/lumen_proto.h toolkit/include/layout.h \
      toolkit/include/forge_project.h \
      $(addprefix toolkit/lib/,libglyph.a libcitadel.a libaudio.a libauth.a)
.PHONY: check-toolkit
toolkit/.ready: check-toolkit
	@set -eu; \
	if [ "$$(cat toolkit/VERSION 2>/dev/null)" != "$(GLYPH_VERSION)" ] || \
	   [ -n "$(filter-out $(wildcard $(SDK)),$(SDK))" ]; then \
	    sh tools/fetch-glyph.sh "$(GLYPH_VERSION)" toolkit; \
	    test "$$(cat toolkit/VERSION)" = "$(GLYPH_VERSION)" || { echo "Wrong Glyph archive version" >&2; exit 1; }; \
	    touch $@; \
	elif [ ! -f $@ ]; then touch $@; fi

$(SDK): | toolkit/.ready

lumen.elf: $(SRCS) $(wildcard src/*.h) VERSION toolkit/.ready $(wildcard toolkit/include/*.h toolkit/lib/*.a)
	$(MUSL_CC) $(CFLAGS) -o $@ $(SRCS) -Ltoolkit/lib -lcitadel -lglyph

lumen.hpkg: lumen.elf tools/pack.sh tools/pack-wallpaper.py pkg/caps.d/lumen assets/LoricaOS.png assets/wallpaper.raw assets/logo.raw assets/logo.png \
            assets/afterglow.png assets/dawn.png assets/LoricaSans-Regular.ttf assets/LoricaMono-Regular.ttf
	sh tools/pack.sh

# Host tests use Glyph's portable C sources, not its target-architecture ELF.
GLYPH_SRC ?= ../glyph
HOSTCC ?= cc
TEST_CFLAGS ?= -O2 -Wall -Wextra
STUDIO_LDFLAGS ?= $(if $(filter Darwin,$(shell uname -s)),-Wl$(comma)-dead_strip,-Wl$(comma)--gc-sections)
comma := ,
.PHONY: test
test:
	@test -f "$(GLYPH_SRC)/lib/glyph/window.c" || { echo "Set GLYPH_SRC to a glyph v$(GLYPH_VERSION) checkout"; exit 1; }
	@set -e; t=$$(mktemp -d); trap 'rm -rf "$$t"' EXIT; \
	g="$(GLYPH_SRC)/lib/glyph"; \
	python3 tools/pack-wallpaper.py assets/wallpaper.raw "$$t/wallpaper.png"; \
	$(HOSTCC) $(TEST_CFLAGS) -I"$$g" tests/wallpaper.c "$$g"/image_load.c -lm -o "$$t/wallpaper"; \
	"$$t/wallpaper" assets/wallpaper.raw "$$t/wallpaper.png" assets/afterglow.png assets/dawn.png assets/logo.raw assets/logo.png; \
	$(HOSTCC) $(TEST_CFLAGS) -Isrc -I"$$g" -I"$(GLYPH_SRC)/lib/citadel" \
	    -DLUMEN_DISPLAY_TEST tests/desktop.c tests/display.c src/display.c "$$g"/glyph_cursor.c \
	    src/compositor.c src/scene.c src/pins.c src/switcher.c src/about.c \
	    src/finder.c src/projects.c tests/studio_stubs.c \
	    src/error_viewer.c "$$g"/launch.c \
	    "$$g"/window.c "$$g"/draw.c "$$g"/theme.c "$$g"/font.c \
	    "$$g"/controls.c "$$g"/layout.c -lm -o "$$t/desktop"; \
	$(HOSTCC) $(TEST_CFLAGS) -Isrc -I"$$g" -I"$(GLYPH_SRC)/lib/citadel" \
	    tests/dropdown.c "$$g"/glyph_term.c "$$g"/window.c "$$g"/draw.c \
	    "$$g"/theme.c "$$g"/font.c "$$g"/controls.c "$$g"/layout.c -lm -o "$$t/dropdown"; \
	"$$t/dropdown" assets/LoricaSans-Regular.ttf assets/LoricaMono-Regular.ttf; \
	$(HOSTCC) $(TEST_CFLAGS) -Isrc tests/pacing.c -o "$$t/pacing"; \
	"$$t/pacing"; \
	$(HOSTCC) $(TEST_CFLAGS) -I"$$g" tests/power.c -o "$$t/power"; \
	"$$t/power"; \
	"$$t/desktop" "$(BENCH_FONT)"; \
	$(HOSTCC) $(TEST_CFLAGS) -ffunction-sections -fdata-sections $(STUDIO_LDFLAGS) \
	    -Isrc -I"$$g" -I"$(GLYPH_SRC)/lib/citadel" tests/studio.c src/scene.c \
	    "$$g"/controls.c "$$g"/draw.c "$$g"/font.c "$$g"/layout.c "$$g"/theme.c \
	    "$$g"/window.c "$$g"/image_load.c "$$g"/glyph_cursor.c -lm -o "$$t/studio"; \
	"$$t/studio" assets/LoricaSans-Regular.ttf; \
	$(HOSTCC) $(TEST_CFLAGS) -Isrc -I"$$g" \
	    tests/menu.c src/menu.c "$$g"/lumen_client.c -o "$$t/menu"; \
	"$$t/menu"; \
	$(HOSTCC) $(TEST_CFLAGS) -Isrc -I"$$g" tests/client_damage.c -o "$$t/damage"; \
	"$$t/damage"

.PHONY: test-key-write
test: test-key-write
test-key-write:
	@set -e; t=$$(mktemp -d); trap 'rm -rf "$$t"' EXIT; \
	$(HOSTCC) $(TEST_CFLAGS) -Isrc -I"$(GLYPH_SRC)/lib/glyph" \
	    tests/key_write.c -o "$$t/key_write"; \
	"$$t/key_write"

.PHONY: test-frame-rx
test: test-frame-rx
test-frame-rx:
	@set -e; t=$$(mktemp -d); trap 'rm -rf "$$t"' EXIT; \
	$(HOSTCC) $(TEST_CFLAGS) -Werror -fsanitize=address,undefined \
	    -I"$(GLYPH_SRC)/lib/glyph" -Isrc test/frame_rx_test.c -o "$$t/frame_rx"; \
	ASAN_OPTIONS=detect_leaks=0 "$$t/frame_rx"

clean:
	rm -f lumen.elf lumen.hpkg lumen.hpkg.sig
	rm -rf toolkit
