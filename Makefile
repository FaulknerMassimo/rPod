# rPod top-level build
#
# Targets:
#   make sim          - build and run the desktop LVGL/SDL UI simulator
#   make sysroot       - copy the Pi's headers + libraries into ./sysroot (once,
#                        and again after installing new -dev packages on the Pi)
#   make build         - cross-compile the on-device binary for the Pi (aarch64),
#                        and its boot logo (rpod-splash)
#   make deploy         - rsync the built binaries + system files to rpod.local
#   make deploy-run      - deploy, then restart the rpod systemd service (and
#                          install Settings > Wi-Fi's polkit rule)
#   make deploy-wheel    - build + install the click wheel daemon (rpod-wheel)
#                          and its test tools on rpod.local; needs pigpio there
#   make deploy-overlay  - compile + install the panel's device-tree overlay
#                          on rpod.local (takes effect next boot)
#   make pi-setup        - set up a fresh Raspberry Pi OS on rpod.local:
#                          packages, pigpio, boot config, MPD, Bluetooth
#   make bluetooth-setup - install BlueZ + system-wide PipeWire on rpod.local
#   make pisugar-setup   - the PiSugar 2's power policy, RTC and i2c-dev on
#                          rpod.local (boot config: pi-setup)
#   make boot-setup      - boot time on rpod.local: unneeded services off,
#                          zram, MPD and NetworkManager reordered, the kernel
#                          uncompressed (boot config: pi-setup)
#   make web             - cross-compile the web UI daemon (rpod-web) and
#                          its video converter (rpod-convert)
#   make deploy-web      - install rpod-web, rpod-convert and the page on
#                          rpod.local
#   make web-sim         - run the web UI on the dev machine against the sim
#   make test            - build and run the host-side unit tests
#   make ipod-assets     - fetch the iPod's firmware from Apple and extract
#                          its fonts and bitmaps for the Classic themes (once)
#   make wii-assets      - convert the Rockbox "Wii_menu" theme's art
#                          (Wii_menu.zip) for the Wii theme (once)
#
# See docs/PLAN.md for the full spec.

PI_HOST     ?= rpod.local
PI_USER     ?= rpod
# Override when mDNS is flaky, keeping the known host key, e.g.
#   make deploy-run PI_HOST=192.168.1.113 SSH="ssh -o HostKeyAlias=rpod.local"
SSH         ?= ssh

# Cross toolchain: clang + lld targeting aarch64 (host packages: clang, lld),
# compiling and linking against a sysroot copied off the Pi itself (`make
# sysroot`) -- so the binary links against the Pi's own glibc, libmpdclient,
# libcurl, libsystemd (sd-bus, for BlueZ), libjpeg (cover art) and FFmpeg
# (videos), whatever Debian release it runs; each needs its -dev package on
# the Pi (docs/PLAN.md §3). To build natively on the Pi instead:
#   make build CC_CROSS=gcc PKG_CONFIG_CROSS=pkg-config
SYSROOT     ?= $(CURDIR)/sysroot
CC_CROSS    ?= clang --target=aarch64-linux-gnu --sysroot=$(SYSROOT) -fuse-ld=lld -Qunused-arguments
PKG_CONFIG_CROSS ?= PKG_CONFIG_SYSROOT_DIR=$(SYSROOT) \
                    PKG_CONFIG_LIBDIR=$(SYSROOT)/usr/lib/aarch64-linux-gnu/pkgconfig:$(SYSROOT)/usr/share/pkgconfig \
                    pkg-config

LVGL_DIR    := third_party/lvgl
BUILD_DIR   := build
SIM_BUILD_DIR := build-sim

# --- The iPod's own fonts and bitmaps (optional) -----------------------------
#
# The Classic themes (src/ui/classic.h) draw with the 4th-gen iPod's Chicago
# and Pixo fonts and its bitmaps, extracted from its firmware by
# re/ipod4/tools/extract.py. They're Apple's, so they're never committed:
# `make ipod-assets` (below) downloads the firmware from Apple and generates
# them into re/ipod4/out/, once per checkout. When IPOD_ASSETS holds the
# extractor's out/lvgl both builds compile them in; otherwise the Classic
# themes keep their layout but draw with Montserrat and LVGL's symbols.
IPOD_ASSETS ?= re/ipod4/out/lvgl
ifneq ($(wildcard $(IPOD_ASSETS)/ipod_images.h),)
# Relative to IPOD_ASSETS, which can sit outside the tree: their objects go
# under $(BUILD_DIR)/ipod/ (see the rules below), not wherever patsubst lands.
IPOD_SRCS   := ipod_images_x2.c \
               fonts/ipod_font_chicago_12_x2.c \
               fonts/ipod_font_pixo_7_bold_x2.c
IPOD_CFLAGS := -DRPOD_IPOD_ASSETS=1 -I $(IPOD_ASSETS) -I $(IPOD_ASSETS)/fonts
else ifeq ($(filter ipod-assets,$(MAKECMDGOALS)),)
$(info Note: no iPod fonts/bitmaps in $(IPOD_ASSETS), so Classic draws with Montserrat -- run `make ipod-assets`.)
endif

# Whether the assets were found is baked into every object that includes
# classic.h, and make can't see a -D change. So $(call asset_stamp,dir) keeps
# IPOD_CFLAGS and WII_CFLAGS (below) in dir/assets, rewritten only when they
# change, and every object but LVGL's depends on it: adding, moving or losing
# the assets rebuilds them instead of linking objects that still have the old
# answer.
asset_stamp = $(shell mkdir -p $(1) && { echo '$(IPOD_CFLAGS) $(WII_CFLAGS)' | cmp -s - $(1)/assets || \
                     echo '$(IPOD_CFLAGS) $(WII_CFLAGS)' > $(1)/assets; } && echo $(1)/assets)

# --- The Wii theme's art (optional) -------------------------------------------
#
# The Wii theme (src/ui/wii.h) draws with the art of the Rockbox "Wii_menu"
# theme by Monica G., which is CC BY-SA 3.0 -- not rPod's licence, so, like the
# iPod's, never committed. `make wii-assets` converts your copy of the theme
# (WII_ZIP) into re/wii/out/lvgl/; when WII_ASSETS holds that both builds
# compile it in, and otherwise the theme is its colours on Glass's layout.
WII_ASSETS ?= re/wii/out/lvgl
WII_ZIP    ?= Wii_menu.zip
ifneq ($(wildcard $(WII_ASSETS)/wii_images.h),)
WII_SRCS   := wii_images.c
WII_CFLAGS := -DRPOD_WII_ASSETS=1 -I $(WII_ASSETS)
else ifneq ($(wildcard $(WII_ZIP)),)
ifeq ($(filter wii-assets,$(MAKECMDGOALS)),)
$(info Note: no Wii art in $(WII_ASSETS), so the Wii theme is only its colours -- run `make wii-assets`.)
endif
endif

# --- Desktop simulator ------------------------------------------------------

LVGL_SRCS   := $(shell find $(LVGL_DIR)/src -name '*.c')
RPOD_UI_SRCS := src/ui/theme.c \
                src/ui/metrics.c \
                src/ui/classic.c \
                src/ui/wii.c \
                src/ui/status_bar.c \
                src/ui/cover_art.c \
                src/ui/cover_cache.c \
                src/ui/heart_icon.c \
                src/ui/hud.c \
                src/ui/volume_control.c \
                src/ui/seek_control.c \
                src/ui/backlight.c \
                src/ui/sleep_timer.c \
                src/ui/shutdown.c \
                src/ui/alarm.c \
                src/ui/big_digits.c \
                src/ui/spinner.c \
                src/ui/airpods_art.c \
                src/ui/airpods_art_data.c \
                src/ui/airpods_notify.c \
                src/ui/playlist_membership.c \
                src/ui/alpha_sort.c \
                src/ui/scrub.c \
                src/input/encoder.c \
                src/input/gestures.c \
                src/input/input.c \
                src/input/wheel_input.c \
                src/input/wheel_tuning.c \
                src/ui/control.c \
                src/app.c \
                src/ui/fonts/lv_font_montserrat_14.c \
                src/ui/fonts/lv_font_montserrat_16.c \
                src/ui/fonts/lv_font_montserrat_20.c \
                src/ui/fonts/lv_font_montserrat_24.c \
                src/ui/fonts/rpod_font_letters_64.c \
                src/ui/fonts/rpod_font_digits_64.c \
                src/ui/screens/screen_stack.c \
                src/ui/screens/list_screen.c \
                src/ui/screens/music_screens.c \
                src/ui/screens/search_screen.c \
                src/ui/screens/playlist_edit_screens.c \
                src/ui/screens/playlist_picker.c \
                src/ui/screens/now_playing.c \
                src/ui/screens/settings_screens.c \
                src/ui/screens/live_list.c \
                src/ui/screens/bluetooth_screens.c \
                src/ui/screens/wifi_screens.c \
                src/ui/screens/output_screens.c \
                src/ui/screens/sheet.c \
                src/ui/screens/airpods_screens.c \
                src/ui/screens/main_menu.c \
                src/ui/screens/extras_screens.c \
                src/ui/screens/clock_screens.c \
                src/ui/screens/brick_screen.c \
                src/ui/screens/music_quiz.c \
                src/ui/screens/screen_lock.c \
                src/ui/screens/video_screens.c \
                src/ui/screens/ha_screens.c \
                src/video/av_sync.c \
                src/video/media_clock.c \
                src/video/mp4_info.c \
                src/video/video_decoder.c \
                src/video/video_library.c \
                src/ha/ha.c \
                src/ha/json_read.c \
                src/games/brick.c \
                src/games/quiz.c \
                src/games/scores.c \
                src/audio/mpd_client.c \
                src/audio/embedded_art.c \
                src/audio/bluetooth.c \
                src/net/wifi.c \
                src/net/wifi_util.c \
                src/audio/sinks.c \
                src/audio/sinks_parse.c \
                src/audio/aap.c \
                src/audio/avrcp_volume.c \
                src/audio/airpods.c \
                src/audio/visualizer.c \
                src/audio/listenbrainz.c \
                src/audio/scrobbler.c \
                src/audio/volume_memory.c \
                src/power/battery.c \
                src/power/gauge.c
SIM_SRCS    := tools/sim/sim_main.c tools/sim/sim_input.c $(RPOD_UI_SRCS) $(LVGL_SRCS)
SIM_OBJS    := $(patsubst %.c,$(SIM_BUILD_DIR)/%.o,$(SIM_SRCS)) \
               $(patsubst %.c,$(SIM_BUILD_DIR)/ipod/%.o,$(IPOD_SRCS)) \
               $(patsubst %.c,$(SIM_BUILD_DIR)/wii/%.o,$(WII_SRCS))

# Videos (docs/PLAN.md §8.7): FFmpeg decodes their pictures. Its libraries
# are already on the Pi as MPD's; their -dev packages put them in the
# sysroot.
AV_PKGS     := libavformat libavcodec libswscale libavutil

SIM_CFLAGS  := -std=c17 -Wall -Wextra -O0 -g -D_DEFAULT_SOURCE \
               -I tools/sim -I src -I $(LVGL_DIR) $(IPOD_CFLAGS) $(WII_CFLAGS) \
               $(shell pkg-config --cflags sdl2 libmpdclient libcurl libsystemd $(AV_PKGS))
SIM_LDFLAGS := $(shell pkg-config --libs sdl2 libmpdclient libcurl libsystemd $(AV_PKGS)) -lm -lpthread -lz -ljpeg

.PHONY: sim
sim: $(SIM_BUILD_DIR)/rpod-sim
	$(SIM_BUILD_DIR)/rpod-sim

$(SIM_BUILD_DIR)/rpod-sim: $(SIM_OBJS)
	$(CC) $(SIM_OBJS) -o $@ $(SIM_LDFLAGS)

# -MMD -MP emits a .d beside each .o listing the headers it included; the
# -include below then makes every object depend on those headers, so editing
# a header (e.g. adding a field to a struct in list_screen.h) recompiles all
# its users. Without this, an incremental build silently links objects built
# against a stale struct layout -- an ABI mismatch that crashes at runtime.
$(SIM_BUILD_DIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(SIM_CFLAGS) -MMD -MP -c $< -o $@

$(SIM_BUILD_DIR)/ipod/%.o: $(IPOD_ASSETS)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(SIM_CFLAGS) -MMD -MP -c $< -o $@

$(SIM_BUILD_DIR)/wii/%.o: $(WII_ASSETS)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(SIM_CFLAGS) -MMD -MP -c $< -o $@

$(filter-out $(SIM_BUILD_DIR)/$(LVGL_DIR)/%,$(SIM_OBJS)): $(call asset_stamp,$(SIM_BUILD_DIR))

-include $(SIM_OBJS:.o=.d)

# --- On-device (cross) build -------------------------------------------------

APP_SRCS    := $(shell find src -name '*.c') $(LVGL_SRCS)
APP_OBJS    := $(patsubst %.c,$(BUILD_DIR)/%.o,$(APP_SRCS)) \
               $(patsubst %.c,$(BUILD_DIR)/ipod/%.o,$(IPOD_SRCS)) \
               $(patsubst %.c,$(BUILD_DIR)/wii/%.o,$(WII_SRCS))

APP_CFLAGS  = -std=c17 -Wall -Wextra -O2 -g -D_DEFAULT_SOURCE -I src -I src/ui -I $(LVGL_DIR) $(IPOD_CFLAGS) $(WII_CFLAGS) \
               $(shell $(PKG_CONFIG_CROSS) --cflags libmpdclient libcurl libsystemd $(AV_PKGS))
APP_LDFLAGS = $(shell $(PKG_CONFIG_CROSS) --libs libmpdclient libcurl libsystemd $(AV_PKGS)) -lm -lpthread -lz -ljpeg

.PHONY: build
build: $(BUILD_DIR)/rpod $(BUILD_DIR)/rpod-splash

$(BUILD_DIR)/rpod: $(APP_OBJS)
	$(CC_CROSS) $(APP_OBJS) -o $@ $(APP_LDFLAGS)

# The boot logo (docs/PLAN.md §3), shown from the start of boot until rpod's
# first frame: libc only, so it can run before anything else is up.
$(BUILD_DIR)/rpod-splash: daemon/rpod-splash.c
	@mkdir -p $(BUILD_DIR)
	$(CC_CROSS) -std=c17 -Wall -Wextra -O2 -g -D_DEFAULT_SOURCE $< -o $@

# Header-dependency tracking -- see the note on the sim rule above.
$(BUILD_DIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC_CROSS) $(APP_CFLAGS) -MMD -MP -c $< -o $@

$(BUILD_DIR)/ipod/%.o: $(IPOD_ASSETS)/%.c
	@mkdir -p $(dir $@)
	$(CC_CROSS) $(APP_CFLAGS) -MMD -MP -c $< -o $@

$(BUILD_DIR)/wii/%.o: $(WII_ASSETS)/%.c
	@mkdir -p $(dir $@)
	$(CC_CROSS) $(APP_CFLAGS) -MMD -MP -c $< -o $@

$(filter-out $(BUILD_DIR)/$(LVGL_DIR)/%,$(APP_OBJS)): $(call asset_stamp,$(BUILD_DIR))

-include $(APP_OBJS:.o=.d)

# --- Sysroot (the Pi's headers + libraries, for cross builds) --------------
#
# Only what compiling/linking needs: headers, GCC's crt/libgcc bits, and the
# .so/.a/.o/.pc files from the multiarch lib dir (big runtime-only blobs like
# Mesa/LLVM are skipped by size). Symlinks leaving a copied tree are
# dereferenced (e.g. the kernel headers' asm/*.h point into /usr/lib/linux/),
# so nothing dangles or points into the host's own /usr; lib -> usr/lib
# mirrors the Pi's merged-/usr layout, which glibc's libc.so linker script
# relies on.
PI_SSH := $(PI_USER)@$(PI_HOST)

.PHONY: sysroot
sysroot:
	@mkdir -p $(SYSROOT)/usr/lib/gcc $(SYSROOT)/usr/share $(SYSROOT)/usr/local
	rsync -e "$(SSH)" -a --delete --copy-unsafe-links $(PI_SSH):/usr/include/ $(SYSROOT)/usr/include/
	rsync -e "$(SSH)" -a --delete $(PI_SSH):/usr/lib/gcc/aarch64-linux-gnu/ $(SYSROOT)/usr/lib/gcc/aarch64-linux-gnu/
	rsync -e "$(SSH)" -a --delete --copy-unsafe-links --prune-empty-dirs --max-size=8M \
		--include='*/' --include='*.so' --include='*.so.*' --include='*.a' --include='*.o' \
		--include='pkgconfig/*' --exclude='*' \
		$(PI_SSH):/usr/lib/aarch64-linux-gnu/ $(SYSROOT)/usr/lib/aarch64-linux-gnu/
	@# FFmpeg's own libraries (videos, docs/PLAN.md §8.7) are past --max-size:
	@# libavcodec and libavfilter are over 12 MB each.
	rsync -e "$(SSH)" -a --copy-unsafe-links \
		--include='libav*.so*' --include='libsw*.so*' --include='libpostproc.so*' --exclude='*' \
		$(PI_SSH):/usr/lib/aarch64-linux-gnu/ $(SYSROOT)/usr/lib/aarch64-linux-gnu/
	rsync -e "$(SSH)" -a --copy-unsafe-links $(PI_SSH):/usr/lib/ld-linux-aarch64.so.1 $(SYSROOT)/usr/lib/
	rsync -e "$(SSH)" -a --delete $(PI_SSH):/usr/share/pkgconfig/ $(SYSROOT)/usr/share/pkgconfig/
	@# /usr/local: pigpio, built from source on the Pi (docs/PLAN.md §4.5).
	rsync -e "$(SSH)" -a --delete --copy-unsafe-links $(PI_SSH):/usr/local/include/ $(SYSROOT)/usr/local/include/
	rsync -e "$(SSH)" -a --delete --copy-unsafe-links --prune-empty-dirs \
		--include='*/' --include='*.so' --include='*.so.*' --include='*.a' \
		--include='pkgconfig/*' --exclude='*' \
		$(PI_SSH):/usr/local/lib/ $(SYSROOT)/usr/local/lib/
	ln -sfn usr/lib $(SYSROOT)/lib

# --- Deploy -------------------------------------------------------------

.PHONY: deploy
deploy: build
	rsync -avz --progress -e "$(SSH)" \
		$(BUILD_DIR)/rpod \
		$(BUILD_DIR)/rpod-splash \
		system/systemd/ \
		system/udev/ \
		system/network/ \
		$(PI_USER)@$(PI_HOST):/tmp/rpod-deploy/

.PHONY: deploy-run
deploy-run: deploy
	$(SSH) $(PI_USER)@$(PI_HOST) ' \
		sudo install -m 755 /tmp/rpod-deploy/rpod /tmp/rpod-deploy/rpod-splash /usr/local/bin/ && \
		sudo install -m 644 /tmp/rpod-deploy/rpod.service /tmp/rpod-deploy/rpod-splash.service \
			/etc/systemd/system/ && \
		sudo install -m 644 /tmp/rpod-deploy/99-rpod-panel.rules /etc/udev/rules.d/ && \
		sudo install -D -m 644 /tmp/rpod-deploy/50-rpod-network.rules \
			/etc/polkit-1/rules.d/50-rpod-network.rules && \
		sudo udevadm control --reload && \
		sudo udevadm trigger --subsystem-match=backlight --subsystem-match=graphics && \
		sudo systemctl daemon-reload && \
		sudo systemctl enable rpod rpod-splash && \
		sudo systemctl restart rpod'

# --- Panel overlay (docs/PLAN.md §5.3) ---------------------------------------
#
# system/overlays/rpod-panel.dts, compiled with the Pi's own dtc into the
# firmware's overlay directory. config.txt loads it (dtoverlay=rpod-panel,
# system/config.txt.d/rpod.txt); like any boot config, it needs a reboot.

.PHONY: deploy-overlay
deploy-overlay:
	rsync -az -e "$(SSH)" system/overlays/rpod-panel.dts $(PI_SSH):/tmp/rpod-deploy/
	$(SSH) $(PI_SSH) ' \
		dtc -@ -q -I dts -O dtb -o /tmp/rpod-deploy/rpod-panel.dtbo /tmp/rpod-deploy/rpod-panel.dts && \
		sudo install -m 644 /tmp/rpod-deploy/rpod-panel.dtbo /boot/firmware/overlays/'

# --- Base system (docs/PLAN.md §3) -------------------------------------------
#
# One-time (re-runnable) setup of a fresh Raspberry Pi OS Lite 64-bit:
# system/setup.sh installs the packages, builds pigpio, adds the boot config
# and the panel's overlay, runs boot-setup's script, sets up MPD and rpod's
# paths, then runs bluetooth-setup's and pisugar-setup's scripts too. Then
# reboot, `make sysroot`, and deploy-run, deploy-wheel and deploy-web.
#
# It runs for minutes, so as its own systemd unit on the Pi, with this
# following its journal: an SSH session that drops (the Zero 2 W's Wi-Fi
# does) then loses only the output, never kills apt mid-install. To pick the
# output back up: journalctl -fu rpod-setup.

.PHONY: pi-setup
pi-setup:
	rsync -az --delete -e "$(SSH)" system/ $(PI_SSH):/tmp/rpod-system/
	$(SSH) $(PI_SSH) ' \
		sudo journalctl -f -n 0 -o cat -u rpod-setup & j=$$!; sleep 1; \
		sudo systemd-run --unit=rpod-setup --collect --wait --quiet sh /tmp/rpod-system/setup.sh; \
		st=$$?; sleep 1; kill $$j; exit $$st'

# --- Bluetooth audio (docs/PLAN.md §6.3) -------------------------------------
#
# One-time (re-runnable) Pi setup: BlueZ + a system-wide PipeWire/WirePlumber
# for MPD's "Bluetooth" output. Also installs system/mpd/mpd.conf.

.PHONY: bluetooth-setup
bluetooth-setup:
	rsync -az --delete -e "$(SSH)" system/ $(PI_SSH):/tmp/rpod-system/
	$(SSH) $(PI_SSH) 'sudo sh /tmp/rpod-system/bluetooth/setup.sh'

# --- AirPlay (docs/PLAN.md §6.3b) --------------------------------------------
#
# One-time (re-runnable) Pi setup, part of pi-setup too: OwnTone from its own
# apt archive, playing MPD's "AirPlay feed" to the speaker Now Playing's "Play
# On" list picks. Needs bluetooth-setup's mpd.conf first.

.PHONY: owntone-setup
owntone-setup:
	rsync -az --delete -e "$(SSH)" system/ $(PI_SSH):/tmp/rpod-system/
	$(SSH) $(PI_SSH) 'sudo sh /tmp/rpod-system/owntone/setup.sh'

# --- PiSugar 2 (docs/PLAN.md §7.6) -------------------------------------------
#
# One-time (re-runnable) Pi setup: i2c-dev and i2c-tools, rpod-pisugar (power
# on at light load, cut after a poweroff), the RTC setting the clock, and
# logind letting rpod power off when the battery runs out. pi-setup runs it
# too, and is what adds the RTC's overlay to the boot config.

.PHONY: pisugar-setup
pisugar-setup:
	rsync -az --delete -e "$(SSH)" system/ $(PI_SSH):/tmp/rpod-system/
	$(SSH) $(PI_SSH) 'sudo sh /tmp/rpod-system/pisugar/setup.sh'

# --- Boot time (docs/PLAN.md §3) ---------------------------------------------
#
# One-time (re-runnable) Pi setup, part of pi-setup too: the services rPod
# doesn't need and cloud-init switched off, zram without rpi-swap, MPD not
# waiting for the network and NetworkManager waiting for rpod, /boot/firmware
# mounted on use, and kernel8.img kept uncompressed (a kernel hook). The boot
# config's half is pi-setup's; the logo shown while it boots is deploy-run's
# (rpod-splash). Takes effect at the next boot.

.PHONY: boot-setup
boot-setup:
	rsync -az --delete -e "$(SSH)" system/ $(PI_SSH):/tmp/rpod-system/
	$(SSH) $(PI_SSH) 'sudo sh /tmp/rpod-system/boot/setup.sh'

# --- Hardware tools (cross-compiled, require pigpio on-device) -------------
#
# pigpio lives in the Pi's /usr/local (built from source there, docs/PLAN.md
# §4.5), which `make sysroot` copies too -- re-run it after installing pigpio.
# clang already searches <sysroot>/usr/local/include; the lib dir needs -L.

PIGPIO_LIBS = -L$(SYSROOT)/usr/local/lib -lpigpio -lpthread -lrt

.PHONY: wheel-sniff
wheel-sniff: $(BUILD_DIR)/wheel-sniff

$(BUILD_DIR)/wheel-sniff: tools/wheel-sniff.c
	@mkdir -p $(BUILD_DIR)
	$(CC_CROSS) -std=c17 -Wall -Wextra -O2 -g -D_DEFAULT_SOURCE $< -o $@ $(PIGPIO_LIBS)

.PHONY: fb-test
fb-test: $(BUILD_DIR)/fb-test

$(BUILD_DIR)/fb-test: tools/fb-test.c
	@mkdir -p $(BUILD_DIR)
	$(CC_CROSS) -std=c17 -Wall -Wextra -O2 -g -D_POSIX_C_SOURCE=200809L $< -o $@

# --- Click wheel daemon (cross-compiled, requires pigpio on-device) --------
#
# Won't build until daemon/wheel_bits.h has real bit positions derived from
# hardware — see docs/PLAN.md §4.3 and docs/clickwheel-protocol.md.

.PHONY: wheel
wheel: $(BUILD_DIR)/rpod-wheel

$(BUILD_DIR)/rpod-wheel: daemon/rpod-wheel.c daemon/wheel_protocol.h daemon/wheel_bits.h
	@mkdir -p $(BUILD_DIR)
	$(CC_CROSS) -std=c17 -Wall -Wextra -O2 -g -D_DEFAULT_SOURCE daemon/rpod-wheel.c -o $@ $(PIGPIO_LIBS)

.PHONY: wheel-test-client
wheel-test-client: $(BUILD_DIR)/wheel-test-client

$(BUILD_DIR)/wheel-test-client: tools/wheel-test-client.c daemon/wheel_protocol.h
	@mkdir -p $(BUILD_DIR)
	$(CC_CROSS) -std=c17 -Wall -Wextra -O2 -g -D_DEFAULT_SOURCE tools/wheel-test-client.c -o $@

# The daemon runs as its own unit (rpod.service Wants= it), so it deploys
# separately from the UI -- `make deploy-run` keeps working without pigpio.
# The sniffer and test client land in /usr/local/bin alongside it; stop
# rpod-wheel before running wheel-sniff (one pigpio process at a time).
.PHONY: deploy-wheel
deploy-wheel: $(BUILD_DIR)/rpod-wheel $(BUILD_DIR)/wheel-sniff $(BUILD_DIR)/wheel-test-client
	rsync -avz -e "$(SSH)" $^ system/systemd/rpod-wheel.service $(PI_SSH):/tmp/rpod-deploy/
	$(SSH) $(PI_SSH) ' \
		cd /tmp/rpod-deploy && \
		sudo install -m 755 rpod-wheel wheel-sniff wheel-test-client /usr/local/bin/ && \
		sudo install -m 644 rpod-wheel.service /etc/systemd/system/rpod-wheel.service && \
		sudo systemctl daemon-reload && \
		sudo systemctl enable rpod-wheel && \
		sudo systemctl restart rpod-wheel'

# --- Web UI (docs/PLAN.md §8.6) --------------------------------------------
#
# rpod-web is its own process, like the click wheel daemon: music uploads,
# the library and the settings the wheel can't reach, served from the device
# on port 80. It shares the MPD client and the FLAC cover reader with the UI,
# and talks to the UI itself over its settings socket (src/ui/control.h).
# The page is web/static/, served as plain files -- no build step. The
# iPod's font and icons for the Classic themes come from `make ipod-assets`
# (re/ipod4/out/web/), deployed beside it when they're there.
WEB_SRCS    := web/rpod_web.c web/http.c web/json.c web/api.c web/library.c web/control_client.c \
               web/videos.c src/audio/mpd_client.c src/audio/embedded_art.c \
               src/video/video_library.c src/video/mp4_info.c src/ui/alpha_sort.c
WEB_HDRS    := $(wildcard web/*.h) src/audio/mpd_client.h src/audio/embedded_art.h \
               src/video/video_library.h src/video/mp4_info.h src/ui/alpha_sort.h
WEB_VERSION := $(shell git describe --always --dirty 2>/dev/null || echo dev)
WEB_CFLAGS  := -std=c17 -Wall -Wextra -g -D_GNU_SOURCE -I src -DRPOD_VERSION='"$(WEB_VERSION)"'
WEB_IPOD    := $(IPOD_ASSETS)/../web

.PHONY: web
web: $(BUILD_DIR)/rpod-web $(BUILD_DIR)/rpod-convert

$(BUILD_DIR)/rpod-web: $(WEB_SRCS) $(WEB_HDRS)
	@mkdir -p $(BUILD_DIR)
	$(CC_CROSS) $(WEB_CFLAGS) -O2 $(shell $(PKG_CONFIG_CROSS) --cflags libmpdclient libcurl) $(WEB_SRCS) -o $@ \
		$(shell $(PKG_CONFIG_CROSS) --libs libmpdclient libcurl) -lpthread

$(SIM_BUILD_DIR)/rpod-web: $(WEB_SRCS) $(WEB_HDRS)
	@mkdir -p $(SIM_BUILD_DIR)
	$(CC) $(WEB_CFLAGS) -O0 $(shell pkg-config --cflags libmpdclient libcurl) $(WEB_SRCS) -o $@ \
		$(shell pkg-config --libs libmpdclient libcurl) -lpthread

# rpod-convert (docs/PLAN.md §8.7): what rpod-web runs on every video
# upload, to make the kind rPod plays. FFmpeg's libraries (MPD's, on the Pi)
# plus libavfilter, and libjpeg for the poster.
CONVERT_PKGS := libavformat libavcodec libavfilter libswscale libavutil

$(BUILD_DIR)/rpod-convert: web/rpod_convert.c
	@mkdir -p $(BUILD_DIR)
	$(CC_CROSS) -std=c17 -Wall -Wextra -O2 -g -D_DEFAULT_SOURCE $(shell $(PKG_CONFIG_CROSS) --cflags $(CONVERT_PKGS)) \
		$< -o $@ $(shell $(PKG_CONFIG_CROSS) --libs $(CONVERT_PKGS)) -ljpeg -lm

$(SIM_BUILD_DIR)/rpod-convert: web/rpod_convert.c
	@mkdir -p $(SIM_BUILD_DIR)
	$(CC) -std=c17 -Wall -Wextra -O2 -g -D_DEFAULT_SOURCE $(shell pkg-config --cflags $(CONVERT_PKGS)) \
		$< -o $@ $(shell pkg-config --libs $(CONVERT_PKGS)) -ljpeg -lm

# The web UI on the dev machine, at http://localhost:8080/, against the
# sim's MPD (`make mpd-dev`) and settings (`make sim`, for those rPod owns).
SIM_STATE    ?= $(HOME)/.local/state/rpod-sim
WEB_SIM_PORT ?= 8080

.PHONY: web-sim
web-sim: $(SIM_BUILD_DIR)/rpod-web $(SIM_BUILD_DIR)/rpod-convert
	@mkdir -p $(SIM_STATE)/videos
	RPOD_WEB_PORT=$(WEB_SIM_PORT) RPOD_WEB_ROOT=web/static RPOD_WEB_IPOD=$(WEB_IPOD) \
	RPOD_MPD_SOCKET=$(RPOD_MPD_STATE_DIR)/socket RPOD_CONTROL_SOCK=$(SIM_STATE)/control.sock \
	RPOD_VIDEO_DIR=$(SIM_STATE)/videos \
	RPOD_THEME_STATE=$(SIM_STATE)/theme RPOD_LISTENBRAINZ_QUEUE=$(SIM_STATE)/listenbrainz_queue.jsonl \
	$(SIM_BUILD_DIR)/rpod-web

# The daemon, its video converter, its unit and the page (with the iPod's
# assets when they've been generated), and the videos folder -- beside the
# music partition's mount, not in it (docs/PLAN.md §8.7), the rpod user's,
# readable by MPD's. Uploads need the music directory writable by the rpod
# user; this says so if it isn't.
VIDEO_DIR ?= /media/videos

.PHONY: deploy-web
deploy-web: $(BUILD_DIR)/rpod-web $(BUILD_DIR)/rpod-convert
	rsync -az --delete -e "$(SSH)" web/static/ $(PI_SSH):/tmp/rpod-deploy/web/
	$(if $(wildcard $(WEB_IPOD)/manifest.json),rsync -az --delete -e "$(SSH)" $(WEB_IPOD)/ $(PI_SSH):/tmp/rpod-deploy/web/ipod/)
	rsync -az -e "$(SSH)" $(BUILD_DIR)/rpod-web $(BUILD_DIR)/rpod-convert system/systemd/rpod-web.service $(PI_SSH):/tmp/rpod-deploy/
	$(SSH) $(PI_SSH) ' \
		sudo install -m 755 /tmp/rpod-deploy/rpod-web /tmp/rpod-deploy/rpod-convert /usr/local/bin/ && \
		{ test -d $(VIDEO_DIR) || sudo install -d -o $(PI_USER) -g $(PI_USER) -m 755 $(VIDEO_DIR); } && \
		sudo mkdir -p /usr/local/share/rpod/web && \
		sudo rsync -a --delete /tmp/rpod-deploy/web/ /usr/local/share/rpod/web/ && \
		sudo install -m 644 /tmp/rpod-deploy/rpod-web.service /etc/systemd/system/rpod-web.service && \
		sudo systemctl daemon-reload && \
		sudo systemctl enable rpod-web && \
		sudo systemctl restart rpod-web && \
		{ sudo -u $(PI_USER) test -w /media/music || \
		  echo "Note: /media/music isn'"'"'t writable by $(PI_USER), so uploads will fail: sudo chown -R $(PI_USER): /media/music"; } && \
		{ mpd --version | grep -q "\[ffmpeg\]" || \
		  echo "Note: this MPD has no ffmpeg decoder, so videos won'"'"'t play: their sound is MPD'"'"'s"; }'

# --- Host unit tests ------------------------------------------------------
#
# Pure-logic modules only (no LVGL, no hardware), built for the dev machine
# with sanitizers on.

TEST_CFLAGS := -std=c17 -Wall -Wextra -Werror -g -fsanitize=address,undefined -I src

.PHONY: test
test: $(BUILD_DIR)/test/test_aap $(BUILD_DIR)/test/test_avrcp_volume \
      $(BUILD_DIR)/test/test_gestures $(BUILD_DIR)/test/test_alpha_sort \
      $(BUILD_DIR)/test/test_embedded_art $(BUILD_DIR)/test/test_cover_art \
      $(BUILD_DIR)/test/test_brick $(BUILD_DIR)/test/test_quiz \
      $(BUILD_DIR)/test/test_web $(BUILD_DIR)/test/test_video \
      $(BUILD_DIR)/test/test_gauge $(BUILD_DIR)/test/test_ha \
      $(BUILD_DIR)/test/test_sinks $(BUILD_DIR)/test/test_wii \
      $(BUILD_DIR)/test/test_wifi
	$(BUILD_DIR)/test/test_aap
	$(BUILD_DIR)/test/test_avrcp_volume
	$(BUILD_DIR)/test/test_gestures
	$(BUILD_DIR)/test/test_alpha_sort
	$(BUILD_DIR)/test/test_embedded_art
	$(BUILD_DIR)/test/test_cover_art
	$(BUILD_DIR)/test/test_brick
	$(BUILD_DIR)/test/test_quiz
	$(BUILD_DIR)/test/test_web
	$(BUILD_DIR)/test/test_video
	$(BUILD_DIR)/test/test_gauge
	$(BUILD_DIR)/test/test_ha
	$(BUILD_DIR)/test/test_sinks
	$(BUILD_DIR)/test/test_wii
	$(BUILD_DIR)/test/test_wifi

$(BUILD_DIR)/test/test_aap: tests/test_aap.c src/audio/aap.c src/audio/aap.h
	@mkdir -p $(dir $@)
	$(CC) $(TEST_CFLAGS) tests/test_aap.c src/audio/aap.c -o $@

$(BUILD_DIR)/test/test_avrcp_volume: tests/test_avrcp_volume.c src/audio/avrcp_volume.c src/audio/avrcp_volume.h
	@mkdir -p $(dir $@)
	$(CC) $(TEST_CFLAGS) tests/test_avrcp_volume.c src/audio/avrcp_volume.c -o $@

$(BUILD_DIR)/test/test_gestures: tests/test_gestures.c src/input/gestures.c src/input/gestures.h
	@mkdir -p $(dir $@)
	$(CC) $(TEST_CFLAGS) tests/test_gestures.c src/input/gestures.c -o $@

$(BUILD_DIR)/test/test_alpha_sort: tests/test_alpha_sort.c src/ui/alpha_sort.c src/ui/alpha_sort.h
	@mkdir -p $(dir $@)
	$(CC) $(TEST_CFLAGS) tests/test_alpha_sort.c src/ui/alpha_sort.c -o $@

$(BUILD_DIR)/test/test_embedded_art: tests/test_embedded_art.c src/audio/embedded_art.c src/audio/embedded_art.h
	@mkdir -p $(dir $@)
	$(CC) $(TEST_CFLAGS) -D_DEFAULT_SOURCE tests/test_embedded_art.c src/audio/embedded_art.c -o $@

$(BUILD_DIR)/test/test_cover_art: tests/test_cover_art.c src/ui/cover_art.c src/ui/cover_art.h
	@mkdir -p $(dir $@)
	$(CC) $(TEST_CFLAGS) tests/test_cover_art.c src/ui/cover_art.c -o $@ -lz -ljpeg

$(BUILD_DIR)/test/test_brick: tests/test_brick.c src/games/brick.c src/games/brick.h
	@mkdir -p $(dir $@)
	$(CC) $(TEST_CFLAGS) tests/test_brick.c src/games/brick.c -o $@ -lm

$(BUILD_DIR)/test/test_quiz: tests/test_quiz.c src/games/quiz.c src/games/quiz.h src/games/scores.c src/games/scores.h
	@mkdir -p $(dir $@)
	$(CC) $(TEST_CFLAGS) -D_DEFAULT_SOURCE tests/test_quiz.c src/games/quiz.c src/games/scores.c -o $@

$(BUILD_DIR)/test/test_web: tests/test_web.c web/http.c web/http.h web/json.c web/json.h web/library.c web/library.h
	@mkdir -p $(dir $@)
	$(CC) $(TEST_CFLAGS) -D_GNU_SOURCE -I web tests/test_web.c web/http.c web/json.c web/library.c -o $@

VIDEO_TEST_SRCS := src/video/mp4_info.c src/video/media_clock.c src/video/video_library.c src/ui/alpha_sort.c

$(BUILD_DIR)/test/test_video: tests/test_video.c $(VIDEO_TEST_SRCS) $(wildcard src/video/*.h) src/ui/alpha_sort.h
	@mkdir -p $(dir $@)
	$(CC) $(TEST_CFLAGS) -D_DEFAULT_SOURCE tests/test_video.c $(VIDEO_TEST_SRCS) -o $@

$(BUILD_DIR)/test/test_gauge: tests/test_gauge.c src/power/gauge.c src/power/gauge.h
	@mkdir -p $(dir $@)
	$(CC) $(TEST_CFLAGS) tests/test_gauge.c src/power/gauge.c -o $@

$(BUILD_DIR)/test/test_ha: tests/test_ha.c src/ha/ha.c src/ha/ha.h src/ha/json_read.c src/ha/json_read.h
	@mkdir -p $(dir $@)
	$(CC) $(TEST_CFLAGS) -D_DEFAULT_SOURCE tests/test_ha.c src/ha/ha.c src/ha/json_read.c -o $@ \
		$(shell pkg-config --libs libcurl) -lm -lpthread

$(BUILD_DIR)/test/test_wii: tests/test_wii.c src/ui/wii_frames.h src/audio/mpd_client.h
	@mkdir -p $(dir $@)
	$(CC) $(TEST_CFLAGS) tests/test_wii.c -o $@

$(BUILD_DIR)/test/test_wifi: tests/test_wifi.c src/net/wifi_util.c src/net/wifi_util.h
	@mkdir -p $(dir $@)
	$(CC) $(TEST_CFLAGS) tests/test_wifi.c src/net/wifi_util.c -o $@

$(BUILD_DIR)/test/test_sinks: tests/test_sinks.c src/audio/sinks_parse.c src/audio/sinks_parse.h src/ha/json_read.c src/ha/json_read.h
	@mkdir -p $(dir $@)
	$(CC) $(TEST_CFLAGS) tests/test_sinks.c src/audio/sinks_parse.c src/ha/json_read.c -o $@ -lm

.PHONY: clean
clean:
	rm -rf $(BUILD_DIR) $(SIM_BUILD_DIR)

# --- The iPod's fonts and bitmaps, from Apple's own firmware ----------------
#
# The 4th-gen iPod's firmware 3.1.1, from the URL iTunes' update catalog still
# lists for it. Apple serves it over plain HTTP only, hence the pinned hash.
# The extractor needs nothing beyond python3 with --no-png (Pillow is only for
# the PNG previews; re/ipod4/README.md). Both land in ignored paths.
IPOD_FW        := re/ipod4/iPod_4.3.1.1.ipsw
IPOD_FW_URL    := http://appldnld.apple.com.edgesuite.net/content.info.apple.com/iPod/SBML/osx/bundles/061-2691.20060912.ipDcw/iPod_4.3.1.1.ipsw
IPOD_FW_SHA256 := 576e05def7800e28cfd9a28ec36518964ab7a356f3b035e3fc223b0816be9ed9

.PHONY: ipod-assets
ipod-assets: re/ipod4/out/lvgl/ipod_images.h

re/ipod4/out/lvgl/ipod_images.h: $(IPOD_FW) re/ipod4/tools/extract.py $(wildcard re/ipod4/tools/ipod4re/*.py)
	python3 -I re/ipod4/tools/extract.py --no-png $(IPOD_FW) re/ipod4/out

$(IPOD_FW):
	curl -fL --retry 3 -o $@.part $(IPOD_FW_URL)
	echo '$(IPOD_FW_SHA256)  $@.part' | sha256sum -c --quiet
	mv $@.part $@

# The Wii theme's art, from your copy of the Rockbox theme (WII_ZIP above).
.PHONY: wii-assets
wii-assets: re/wii/out/lvgl/wii_images.h

re/wii/out/lvgl/wii_images.h: $(WII_ZIP) re/wii/tools/extract.py re/wii/tools/wiire.py
	python3 -I re/wii/tools/extract.py $(WII_ZIP) re/wii/out

$(WII_ZIP):
	@echo "No $(WII_ZIP): put the Rockbox 'Wii_menu' theme's zip there, or pass WII_ZIP=path." >&2; false

# --- Dev MPD instance for `make sim` (docs/PLAN.md §5.4) -------------------
#
# Separate from the on-device mpd.conf in docs/PLAN.md §6.2 — this one plays
# through the dev machine's normal audio so the sim's Music screens have a
# real library and real playback to exercise.

SIM_MUSIC_DIR      ?= $(HOME)/Music
RPOD_MPD_STATE_DIR ?= $(HOME)/.local/state/rpod-sim/mpd
SIM_MPD_CONF       := tools/sim/.mpd-dev.conf

.PHONY: mpd-dev-conf
mpd-dev-conf:
	@mkdir -p $(RPOD_MPD_STATE_DIR)/playlists
	sed -e 's|@SIM_MUSIC_DIR@|$(SIM_MUSIC_DIR)|g' \
	    -e 's|@RPOD_MPD_STATE_DIR@|$(RPOD_MPD_STATE_DIR)|g' \
	    tools/sim/mpd-dev.conf.in > $(SIM_MPD_CONF)

.PHONY: mpd-dev
mpd-dev: mpd-dev-conf
	mpd --no-daemon $(SIM_MPD_CONF)
