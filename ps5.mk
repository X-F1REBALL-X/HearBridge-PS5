# Console payload build (ps5-payload-sdk). Invoked from Makefile as `make ps5`.

include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk

VERSION := $(shell sed -n 's/^\#define HEARBRIDGE_VERSION "\(.*\)"/\1/p' src/version.h)
ELF   := dist/HearBridge-$(VERSION).elf
BUILD ?= build/ps5

CFLAGS  := -std=c11 -Wall -Wextra -O2 -Isrc -Isrc/bt -Isrc/a2dp \
           -Isrc/third_party/libldac/inc -Isrc/third_party/libldac/src \
           -Isrc/third_party/libfreeaptx

# One build for every firmware. Keep the DT_NEEDED list and its order the
# same as 1.0.2 (SystemService first): the payload runtime loads these
# modules before main(), and a load failure kills the payload silently.
# Symbols 1.0.2 did not import (sceAppInstUtilAppInstallTitleDir and friends,
# opendir/readdir/closedir) are looked up at run time instead, so a firmware
# without one of them still loads. scripts/check_imports.sh enforces this.
LDLIBS  += -lSceSystemService -lpthread

# 1.0.0: generic A2DP source — saved device or inquiry → SSP pair →
# SDP A2DP Sink → AVDTP (SNK+SBC) → Avcap2 capture → SBC stream.
# 1.5.0: LDAC (Sony, AOSP libldac) beside SBC.
# 1.6.0: aptX family (libfreeaptx) and LHDC v5 (AOSP 17 encoder) beside them.
LHDC := src/third_party/lhdcv5
LHDC_SRCS := \
	$(LHDC)/src/lhdcv5_api.c $(LHDC)/src/lhdcv5_arith.c $(LHDC)/src/lhdcv5_bitout.c \
	$(LHDC)/src/lhdcv5_cirbuf.c $(LHDC)/src/lhdcv5_fft.c $(LHDC)/src/lhdcv5_freq.c \
	$(LHDC)/src/lhdcv5_header.c $(LHDC)/src/lhdcv5_level.c $(LHDC)/src/lhdcv5_math.c \
	$(LHDC)/src/lhdcv5_process.c $(LHDC)/src/lhdcv5_tables.c $(LHDC)/src/lhdcv5_workspace.c

SRCS := \
	src/util.c src/stop.c src/log.c src/lock.c src/notify.c src/avcap2.c \
	src/diag.c src/creds.c src/sysinfo.c src/hsprefs.c \
	src/bt/hci_usb.c src/bt/adapter_pref.c src/bt/txpath.c src/bt/acl_track.c src/bt/usb_hci_desc.c src/bt/hci_cmd.c src/bt/hcidbg.c src/bt/btchip.c src/bt/adapter.c src/bt/host_bdaddr.c src/bt/realtek_fw.c \
	src/a2dp/a2dp.c src/a2dp/btlink.c src/a2dp/acl_pool.c src/a2dp/sdp_a2dp.c src/a2dp/avdtp.c src/a2dp/avdtp_media.c src/a2dp/cswitch.c src/rejoin.c src/forgot.c src/bt/connreq.c src/bt/blocklist.c \
	src/a2dp/avrcp.c src/a2dp/hfp.c src/a2dp/sdp_server.c src/ctl.c src/gain.c src/http.c \
	src/a2dp/headset_ini.c src/a2dp/sbc_enc.c src/a2dp/rate.c \
	src/a2dp/ldac.c src/a2dp/ldac_enc.c \
	src/a2dp/aptx.c src/a2dp/aptx_enc.c src/third_party/libfreeaptx/freeaptx.c \
	src/a2dp/lhdc.c $(LHDC_SRCS) \
	src/third_party/libldac/src/ldaclib.c src/third_party/libldac/src/ldacBT.c src/a2dp/linktune.c src/a2dp/eq.c src/tile.c src/tile_sys.c src/utf8.c src/linkq.c src/gameprof.c src/game_sys.c src/backup.c src/alerts.c src/rest_sys.c src/dynmod.c src/a2dp/night.c src/a2dp/devclass.c src/a2dp/paired.c src/takeover.c \
	src/main.c

OBJS := $(patsubst src/%.c,$(BUILD)/%.o,$(SRCS))

$(ELF): $(OBJS)
	@mkdir -p dist
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)
	sh scripts/check_imports.sh $@ scripts/imports-1.0.2.txt || { rm -f $@; exit 1; }

# LHDC v5 (vendored C port of the AOSP Rust encoder). The two's-complement
# wrapping flags are load-bearing for bit-exact output; see its README.
# -w: upstream's warnings are not ours to fix.
# This rule is before the generic one on purpose: make 3.81 takes the first
# matching pattern rule, not the most specific.
$(BUILD)/third_party/lhdcv5/src/%.o: $(LHDC)/src/%.c $(LHDC)/include/lhdcv5_enc.h $(LHDC)/src/lhdcv5_int.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -I$(LHDC)/include -I$(LHDC)/src -w -fwrapv -fno-strict-aliasing -ffp-contract=off \
		-DLHDCV5_MAX_SAMPLE_RATE=48000 -c -o $@ $<

# version.h is the single source: any bump must rebuild every translation unit
# that can embed HEARBRIDGE_VERSION (main, http, ctl path, …).
$(BUILD)/%.o: src/%.c src/version.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c -o $@ $<
