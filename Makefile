# HearBridge PS5: Bluetooth headphones (A2DP) on a jailbroken PS5.
#
#   make test                 host tests (cc, ffmpeg, python3 + numpy)
#   make ps5                  builds dist/HearBridge-<version>.elf
#   make send PS5_HOST=ip     builds and sends it to the console's ELF loader
#
# PS5_PAYLOAD_SDK must point at an unpacked ps5-payload-sdk release
# (https://github.com/ps5-payload-dev/sdk/releases), e.g.
#   export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk
# There is no default, so a missing SDK is reported instead of guessed.

PS5_HOST ?= ps5
PS5_PORT ?= 9021
VERSION := $(shell sed -n 's/^\#define HEARBRIDGE_VERSION "\(.*\)"/\1/p' src/version.h)

BUILD := build

.PHONY: all ps5 send clean test test-capfmt test-sbc test-lhdc test-dump test-control webpage test-tile test-devices test-rate icon test-acl test-mtu test-track test-pace test-diag test-reinstall test-page test-link test-prefs test-eq test-cswitch test-codecpol test-autopick test-rejoin test-forgot test-switch test-connreq test-cfg test-chip test-night test-alerts test-linkq test-gameprof test-backup test-hfp test-linktune test-txpath test-realtek test-log test-aac test-aac-dec test-avdtp-acc voaac-host rtl-fw

all: ps5

ps5:
ifndef PS5_PAYLOAD_SDK
	$(error PS5_PAYLOAD_SDK is undefined)
endif
	$(MAKE) -f ps5.mk PS5_PAYLOAD_SDK=$(PS5_PAYLOAD_SDK)

send: ps5
	$(PS5_PAYLOAD_SDK)/bin/prospero-deploy -h $(PS5_HOST) -p $(PS5_PORT) dist/HearBridge-$(VERSION).elf

clean:
	rm -rf $(BUILD) dist

# Host test for the SBC encoder (needs cc, ffmpeg, python3+numpy).
test-sbc:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -D_DEFAULT_SOURCE -Isrc -Isrc/a2dp tests/test_sbc_enc.c src/a2dp/sbc_enc.c -lm -o $(BUILD)/host/test_sbc_enc
	$(BUILD)/host/test_sbc_enc $(BUILD)/host/t.sbc $(BUILD)/host/ref.s16 53 8 16 1 0
	ffmpeg -v error -y -f sbc -i $(BUILD)/host/t.sbc -f s16le -ac 2 $(BUILD)/host/dec.s16
	python3 tests/sbc_snr.py $(BUILD)/host/ref.s16 $(BUILD)/host/dec.s16

# LHDC v5: capability bytes + encoder bitstream + 2-byte LHDC media header.
LHDC_SRCS := $(wildcard src/third_party/lhdcv5/src/*.c)

# MPEG-2,4 AAC-LC: VisualOn vo-aacenc (Apache-2.0), fixed-point, no libm.
VOAAC := src/third_party/vo-aacenc
VOAAC_SRCS := $(wildcard $(VOAAC)/aacenc/src/*.c) $(wildcard $(VOAAC)/aacenc/basic_op/*.c) $(VOAAC)/common/cmnMemory.c
VOAAC_INC := -I$(VOAAC)/aacenc/inc -I$(VOAAC)/aacenc/basic_op -I$(VOAAC)/common/include
test-lhdc:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -fwrapv -fno-strict-aliasing -ffp-contract=off \
		-DLHDCV5_MAX_SAMPLE_RATE=48000 -D_DEFAULT_SOURCE -DHB_AVDTP_MEDIA_TEST \
		-Isrc -Isrc/bt -Isrc/a2dp -Isrc/third_party/lhdcv5/include -Isrc/third_party/lhdcv5/src \
		tests/test_lhdc.c src/a2dp/lhdc.c src/a2dp/avdtp_media.c src/a2dp/ldac.c src/a2dp/aac.c $(LHDC_SRCS) -lm \
		-o $(BUILD)/host/test_lhdc
	$(BUILD)/host/test_lhdc

# Media path: console SBC config + RTP builder -> media_dump.bin -> checker.
# Headset-driven AVDTP answers (AAC SEP offered on Auto/AAC), btlink stubbed.
test-avdtp-acc:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -fwrapv -fno-strict-aliasing -ffp-contract=off \
		-DLHDCV5_MAX_SAMPLE_RATE=48000 -D_DEFAULT_SOURCE \
		-Isrc -Isrc/a2dp -Isrc/bt -Isrc/third_party/lhdcv5/include -Isrc/third_party/lhdcv5/src \
		tests/test_avdtp_acceptor.c src/a2dp/avdtp_media.c src/a2dp/aac.c src/a2dp/ldac.c src/a2dp/lhdc.c \
		$(LHDC_SRCS) -lm -o $(BUILD)/host/test_avdtp_acceptor
	$(BUILD)/host/test_avdtp_acceptor

test-dump:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -fwrapv -fno-strict-aliasing -ffp-contract=off \
		-DLHDCV5_MAX_SAMPLE_RATE=48000 -D_DEFAULT_SOURCE -DHB_AVDTP_MEDIA_TEST \
		-Isrc -Isrc/a2dp -Isrc/bt -Isrc/third_party/lhdcv5/include -Isrc/third_party/lhdcv5/src \
		tests/test_media_dump.c src/a2dp/avdtp_media.c src/a2dp/sbc_enc.c src/a2dp/lhdc.c src/a2dp/ldac.c src/a2dp/aac.c \
		$(LHDC_SRCS) -lm -o $(BUILD)/host/test_media_dump
	$(BUILD)/host/test_media_dump $(BUILD)/host/media_dump.bin 200
	python3 tests/decode_dump $(BUILD)/host/media_dump.bin $(BUILD)/host/media_dump.wav --expect-hz 1000
	$(BUILD)/host/test_media_dump $(BUILD)/host/media_dump_xq.bin 200 xq
	python3 tests/decode_dump $(BUILD)/host/media_dump_xq.bin $(BUILD)/host/media_dump_xq.wav --expect-hz 1000

# LDAC wire format: capability element, negotiation, ladder, media framing.
test-ldac:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -fwrapv -fno-strict-aliasing -ffp-contract=off \
	  -DLHDCV5_MAX_SAMPLE_RATE=48000 -D_DEFAULT_SOURCE -DHB_AVDTP_MEDIA_TEST \
	  -Isrc -Isrc/a2dp -Isrc/bt -Isrc/third_party/lhdcv5/include -Isrc/third_party/lhdcv5/src \
	  tests/test_ldac.c src/a2dp/ldac.c src/a2dp/avdtp_media.c src/a2dp/lhdc.c src/a2dp/aac.c $(LHDC_SRCS) \
	  -lm -o $(BUILD)/host/test_ldac
	$(BUILD)/host/test_ldac

# LDAC encoder: libldac adapter, bitrates, frame packing and steps.
test-ldac-enc:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -D_DEFAULT_SOURCE -Isrc -Isrc/a2dp \
	  -Isrc/third_party/libldac/inc -Isrc/third_party/libldac/src \
	  tests/test_ldac_enc.c src/a2dp/ldac_enc.c \
	  src/third_party/libldac/src/ldaclib.c src/third_party/libldac/src/ldacBT.c \
	  -lm -o $(BUILD)/host/test_ldac_enc
	$(BUILD)/host/test_ldac_enc

# Web page, SDP records, AVRCP absolute volume, gain/limiter.
test-control:
	@mkdir -p $(BUILD)/host
	python3 scripts/gen_webpage.py src/web/index.html $(BUILD)/host/webpage.h src/web/i18n.json
	cmp -s $(BUILD)/host/webpage.h src/webpage.h || (echo "src/webpage.h is stale: make webpage"; false)
	python3 scripts/gen_webpage_gz.py src/web/index.html $(BUILD)/host/webpage_gz.h src/web/i18n.json >/dev/null
	grep '^#define HB_PAGE' $(BUILD)/host/webpage_gz.h > $(BUILD)/host/gz_new.txt; grep '^#define HB_PAGE' src/webpage_gz.h > $(BUILD)/host/gz_old.txt
	cmp -s $(BUILD)/host/gz_new.txt $(BUILD)/host/gz_old.txt || (echo "src/webpage_gz.h is stale: make webpage"; false)
	python3 scripts/gen_font.py assets/fonts/inter-latin.woff2 $(BUILD)/host/font_woff2.h
	cmp -s $(BUILD)/host/font_woff2.h src/font_woff2.h || (echo "src/font_woff2.h is stale: make webpage"; false)
	cc -std=c11 -Wall -Wextra -O2 -D_DEFAULT_SOURCE -DHB_HTTP_HOST_TEST -Isrc -Isrc/a2dp -Isrc/bt tests/test_control.c src/bt/adapter_pref.c src/bt/blocklist.c src/http.c src/gameprof.c src/bt/btchip.c src/diag.c src/ctl.c src/gain.c src/utf8.c src/a2dp/eq.c src/a2dp/rate.c src/a2dp/avrcp.c src/a2dp/sdp_server.c src/backup.c -lpthread -lm -o $(BUILD)/host/test_control
	$(BUILD)/host/test_control $(BUILD)/host/status.json
	python3 -c "import json;d=json.load(open('$(BUILD)/host/status.json'));print('ok   status JSON parses,', len(d), 'keys')"
	python3 -c "import gzip,sys;g=gzip.decompress(open('$(BUILD)/host/status.json.page.gz','rb').read());p=open('$(BUILD)/host/status.json.page.html','rb').read();ok=g==p;print(('ok   ' if ok else 'FAIL ')+'gzip page unpacks to the plain page with the token');sys.exit(0 if ok else 1)"

webpage:
	python3 scripts/gen_webpage.py
	python3 scripts/gen_webpage_gz.py
	python3 scripts/gen_font.py assets/fonts/inter-latin.woff2 src/font_woff2.h
	python3 scripts/gen_appicon.py assets/icon0.png src/app_icon.h

test-tile:
	@mkdir -p $(BUILD)/host
	python3 scripts/gen_icon.py assets/icon0.png $(BUILD)/host/icon_png.h
	cmp -s $(BUILD)/host/icon_png.h src/icon_png.h || (echo "src/icon_png.h is stale: make icon"; false)
	python3 scripts/gen_start.py src/web/start.html $(BUILD)/host/start_html.h
	cmp -s $(BUILD)/host/start_html.h src/start_html.h || (echo "src/start_html.h is stale: make icon"; false)
	cc -std=c11 -Wall -Wextra -O2 -Isrc tests/test_tile.c src/tile.c -o $(BUILD)/host/test_tile
	$(BUILD)/host/test_tile

test-capfmt:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -D_DEFAULT_SOURCE -Isrc tests/test_capfmt.c -lm -o $(BUILD)/host/test_capfmt
	$(BUILD)/host/test_capfmt

test-rate:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -D_DEFAULT_SOURCE -Isrc -Isrc/a2dp tests/test_rate.c src/a2dp/rate.c src/a2dp/sbc_enc.c -lm -o $(BUILD)/host/test_rate
	$(BUILD)/host/test_rate $(BUILD)/host/bp.sbc $(BUILD)/host/bp_ref.s16
	ffmpeg -v error -y -f sbc -i $(BUILD)/host/bp.sbc -f s16le -ac 2 $(BUILD)/host/bp_dec.s16
	python3 tests/sbc_snr.py $(BUILD)/host/bp_ref.s16 $(BUILD)/host/bp_dec.s16

test-devices:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -Isrc -Isrc/a2dp tests/test_devices.c src/utf8.c src/a2dp/devclass.c src/a2dp/paired.c -o $(BUILD)/host/test_devices
	$(BUILD)/host/test_devices

icon:
	python3 scripts/make_icon.py assets/icon0.png
	python3 scripts/gen_icon.py assets/icon0.png src/icon_png.h
	python3 scripts/gen_start.py src/web/start.html src/start_html.h

# Embed Realtek USB firmware blobs from assets/firmware into src/rtl_fw_blobs.h.
rtl-fw:
	python3 scripts/gen_rtl_fw.py src/rtl_fw_blobs.h

# Every host test runs, even after one fails; the failures are listed at the
# end and make test fails if there was any.
# vo-aacenc objects for the host tests (third-party: -w, no __unused in glibc)
voaac-host:
	@mkdir -p $(BUILD)/host/voaac
	@for f in $(VOAAC_SRCS); do \
		cc -std=c11 -w -O2 -fwrapv -fno-strict-aliasing -ffp-contract=off \
		   '-D__unused=__attribute__((__unused__))' -DNDEBUG $(VOAAC_INC) \
		   -c $$f -o $(BUILD)/host/voaac/$$(basename $$f .c).o || exit 1; \
	done

test-aac: voaac-host
	cc -std=c11 -Wall -Wextra -O2 -Isrc -Isrc/a2dp $(VOAAC_INC) \
		tests/test_aac.c src/a2dp/aac.c src/a2dp/aac_enc.c $(BUILD)/host/voaac/*.o \
		-o $(BUILD)/host/test_aac
	$(BUILD)/host/test_aac

# AAC through a real decoder: raw frames (ADTS) and the A2DP LATM stream
# (LOAS-wrapped, capped for a 672-byte MTU) decoded by ffmpeg, SNR vs the input.
test-aac-dec: voaac-host
	@if ! command -v ffmpeg >/dev/null; then echo "skip test-aac-dec: ffmpeg not installed"; exit 0; fi; \
	cc -std=c11 -Wall -Wextra -O2 -Isrc -Isrc/a2dp $(VOAAC_INC) \
		tests/test_aac_dec.c src/a2dp/aac_enc.c $(BUILD)/host/voaac/*.o -lm \
		-o $(BUILD)/host/test_aac_dec && \
	$(BUILD)/host/test_aac_dec $(BUILD)/host/aac_ref.s16 $(BUILD)/host/aac.adts $(BUILD)/host/aac.loas && \
	ffmpeg -v error -xerror -y -f aac -i $(BUILD)/host/aac.adts -f s16le -ac 2 $(BUILD)/host/aac_adts.s16 && \
	python3 tests/aac_snr.py "raw AAC (ADTS, 256 kbps)" $(BUILD)/host/aac_ref.s16 $(BUILD)/host/aac_adts.s16 35 && \
	ffmpeg -v error -xerror -y -f loas -i $(BUILD)/host/aac.loas -f s16le -ac 2 $(BUILD)/host/aac_latm.s16 && \
	python3 tests/aac_snr.py "A2DP LATM stream (LOAS, 231 kbps, 650 B cap)" $(BUILD)/host/aac_ref.s16 $(BUILD)/host/aac_latm.s16 35 && \
	cc -std=c11 -Wall -Wextra -O2 -fwrapv -fno-strict-aliasing -ffp-contract=off \
		-DLHDCV5_MAX_SAMPLE_RATE=48000 -D_DEFAULT_SOURCE -DHB_AVDTP_MEDIA_TEST \
		-Isrc -Isrc/a2dp -Isrc/bt -Isrc/third_party/lhdcv5/include -Isrc/third_party/lhdcv5/src $(VOAAC_INC) \
		tests/test_aac_dump.c src/a2dp/avdtp_media.c src/a2dp/lhdc.c src/a2dp/ldac.c src/a2dp/aac.c \
		src/a2dp/aac_enc.c $(LHDC_SRCS) $(BUILD)/host/voaac/*.o -lm -o $(BUILD)/host/test_aac_dump && \
	$(BUILD)/host/test_aac_dump $(BUILD)/host/media_dump_aac.bin 200 && \
	python3 tests/decode_dump $(BUILD)/host/media_dump_aac.bin $(BUILD)/host/media_dump_aac.wav --expect-hz 1000

TESTS := test-capfmt test-sbc test-aac test-aac-dec test-lhdc test-dump test-avdtp-acc test-ldac test-ldac-enc test-control test-tile test-devices test-rate test-acl test-mtu test-track test-pace test-diag test-reinstall test-page test-link test-prefs test-eq test-cswitch test-codecpol test-autopick test-rejoin test-forgot test-switch test-connreq test-cfg test-chip test-night test-alerts test-linkq test-gameprof test-backup test-hfp test-linktune test-txpath test-realtek test-log

test:
	@failed=""; for t in $(TESTS); do $(MAKE) --no-print-directory $$t || failed="$$failed $$t"; done; \
	if [ -n "$$failed" ]; then echo "FAILED:$$failed"; exit 1; else echo "all host tests passed"; fi

test-realtek:
	@mkdir -p $(BUILD)/host
	python3 scripts/gen_rtl_fw.py $(BUILD)/host/rtl_fw_blobs.h
	cmp -s $(BUILD)/host/rtl_fw_blobs.h src/rtl_fw_blobs.h || (echo "src/rtl_fw_blobs.h is stale: make rtl-fw"; false)
	cc -std=c11 -Wall -Wextra -O2 -D_DEFAULT_SOURCE -Isrc -Isrc/bt tests/test_realtek_fw.c src/bt/realtek_fw.c src/bt/host_bdaddr.c src/bt/hci_cmd.c src/bt/btchip.c src/util.c src/log.c -o $(BUILD)/host/test_realtek_fw
	rm -rf $(BUILD)/host/rtl_fw_out
	$(BUILD)/host/test_realtek_fw $(BUILD)/host/rtl_fw_out

test-txpath:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -Isrc/bt -Isrc/a2dp tests/test_txpath.c src/bt/txpath.c src/a2dp/acl_pool.c -o $(BUILD)/host/test_txpath
	$(BUILD)/host/test_txpath

test-acl:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -Isrc/a2dp tests/test_acl_pool.c src/a2dp/acl_pool.c -o $(BUILD)/host/test_acl_pool
	$(BUILD)/host/test_acl_pool

test-mtu:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -D_DEFAULT_SOURCE -Isrc -Isrc/a2dp tests/test_mtu.c src/a2dp/rate.c src/a2dp/sbc_enc.c -lm -o $(BUILD)/host/test_mtu
	$(BUILD)/host/test_mtu

test-track:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -Isrc -Isrc/bt tests/test_acl_track.c src/bt/acl_track.c -o $(BUILD)/host/test_acl_track
	$(BUILD)/host/test_acl_track

# The console case of a clean link whose bitpool stayed at 22: real pacer,
# queue cap and adaptive controller over a bursty-credit link model.
test-link:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -Isrc -Isrc/a2dp tests/test_link_bitpool.c src/a2dp/acl_pool.c src/a2dp/rate.c -o $(BUILD)/host/test_link_bitpool
	$(BUILD)/host/test_link_bitpool

test-pace:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -Isrc -Isrc/a2dp tests/test_pace.c src/a2dp/acl_pool.c src/a2dp/rate.c -o $(BUILD)/host/test_pace
	$(BUILD)/host/test_pace

# Equalizer: flat = bit-exact, band gains, headroom/limiter, cost.
test-autopick:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -Isrc tests/test_autopick.c src/autopick.c -o $(BUILD)/host/test_autopick
	$(BUILD)/host/test_autopick

test-codecpol:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -Isrc -Isrc/a2dp tests/test_codecpol.c src/a2dp/codecpol.c -o $(BUILD)/host/test_codecpol
	$(BUILD)/host/test_codecpol

test-cswitch:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -Isrc -Isrc/a2dp tests/test_cswitch.c src/a2dp/cswitch.c -o $(BUILD)/host/test_cswitch
	$(BUILD)/host/test_cswitch

test-rejoin:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -Isrc tests/test_rejoin.c src/rejoin.c -o $(BUILD)/host/test_rejoin
	$(BUILD)/host/test_rejoin

test-switch:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -D_DEFAULT_SOURCE -DAUTH_BUDGET_MS=1500 -Isrc -Isrc/bt -Isrc/a2dp tests/test_switch_ab.c src/bt/blocklist.c src/bt/connreq.c src/a2dp/btlink.c src/bt/acl_track.c src/a2dp/acl_pool.c src/a2dp/avrcp.c src/a2dp/hfp.c src/a2dp/sdp_server.c src/bt/hci_cmd.c src/util.c -o $(BUILD)/host/test_switch_ab
	$(BUILD)/host/test_switch_ab

# L2CAP config pacing on a slow (MediaTek) and a quick (Marvell) link.
test-cfg:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -D_DEFAULT_SOURCE -Isrc -Isrc/bt -Isrc/a2dp tests/test_cfg_mtk.c src/bt/blocklist.c src/bt/connreq.c src/a2dp/btlink.c src/bt/acl_track.c src/a2dp/acl_pool.c src/a2dp/avrcp.c src/a2dp/hfp.c src/a2dp/sdp_server.c src/bt/hci_cmd.c src/util.c -o $(BUILD)/host/test_cfg_mtk
	$(BUILD)/host/test_cfg_mtk

# Chip profile, scan pause, ACL pipe and the AVDTP PSM fallback.
test-chip:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -D_DEFAULT_SOURCE -Isrc -Isrc/bt -Isrc/a2dp tests/test_chip_profile.c src/bt/btchip.c src/bt/hci_cmd.c src/bt/usb_hci_desc.c src/util.c -o $(BUILD)/host/test_chip_profile
	$(BUILD)/host/test_chip_profile

test-connreq:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -Isrc/bt tests/test_connreq.c src/bt/connreq.c -o $(BUILD)/host/test_connreq
	$(BUILD)/host/test_connreq

test-forgot:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -Isrc tests/test_forgot.c src/forgot.c -o $(BUILD)/host/test_forgot
	$(BUILD)/host/test_forgot

test-eq:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -D_DEFAULT_SOURCE -Isrc -Isrc/a2dp tests/test_eq.c src/a2dp/eq.c src/gain.c -lm -lpthread -o $(BUILD)/host/test_eq
	$(BUILD)/host/test_eq

# Per-headset settings file (codec, latency, equalizer).
test-prefs:
	@mkdir -p $(BUILD)/host/prefs
	cc -std=c11 -Wall -Wextra -O2 -D_DEFAULT_SOURCE -Isrc tests/test_prefs.c src/hsprefs.c -o $(BUILD)/host/test_prefs
	$(BUILD)/host/test_prefs $(BUILD)/host/prefs

# Diagnostics report (/api/diag, diag.txt), USB descriptor summary.
test-diag:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -D_DEFAULT_SOURCE -Isrc -Isrc/bt tests/test_diag.c src/diag.c src/bt/usb_hci_desc.c -lpthread -o $(BUILD)/host/test_diag
	$(BUILD)/host/test_diag

# Re-install: icon registered on every run (fake installer), lock cases.
test-reinstall:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -D_DEFAULT_SOURCE -DHB_LOCK_HOST_TEST -Isrc tests/test_reinstall.c src/tile.c src/lock.c src/log.c src/util.c -o $(BUILD)/host/test_reinstall
	$(BUILD)/host/test_reinstall

# Control page script: GET for reads, POST + token for actions (needs node;
# skipped when node is not installed).
test-page:
	@if command -v node >/dev/null 2>&1; then node tests/test_page.js src/web/index.html src/web/i18n.json; \
	else echo "skip test-page: node not installed"; fi

test-night:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -D_DEFAULT_SOURCE -Isrc -Isrc/a2dp tests/test_night.c src/a2dp/night.c -lm -o $(BUILD)/host/test_night
	$(BUILD)/host/test_night

test-alerts:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -Isrc tests/test_alerts.c src/alerts.c -o $(BUILD)/host/test_alerts
	$(BUILD)/host/test_alerts

test-linkq:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -Isrc tests/test_linkq.c src/linkq.c -o $(BUILD)/host/test_linkq
	$(BUILD)/host/test_linkq

test-gameprof:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -D_DEFAULT_SOURCE -Isrc tests/test_gameprof.c src/gameprof.c -o $(BUILD)/host/test_gameprof
	$(BUILD)/host/test_gameprof

test-backup:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -D_DEFAULT_SOURCE -Isrc tests/test_backup.c src/backup.c src/log.c src/util.c -o $(BUILD)/host/test_backup
	$(BUILD)/host/test_backup $(BUILD)/host/backup

test-hfp:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -D_DEFAULT_SOURCE -Isrc -Isrc/a2dp tests/test_hfp.c src/a2dp/hfp.c -o $(BUILD)/host/test_hfp
	$(BUILD)/host/test_hfp

# Frames/packet tuner: slow link grows packets, bursty credits shrink them,
# a dip freezes the size with the bitpool at its floor, recovery after 10 s.
test-linktune:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -Isrc -Isrc/a2dp tests/test_linktune.c src/a2dp/linktune.c src/a2dp/rate.c -o $(BUILD)/host/test_linktune
	$(BUILD)/host/test_linktune

# Log size cap and rotation (small cap for the test).
test-log:
	@mkdir -p $(BUILD)/host
	cc -std=c11 -Wall -Wextra -O2 -D_DEFAULT_SOURCE -DHB_LOG_MAX_BYTES=4096L -Isrc tests/test_log.c src/log.c src/util.c -o $(BUILD)/host/test_log
	$(BUILD)/host/test_log
