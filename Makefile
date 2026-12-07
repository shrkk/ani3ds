# ani3ds (ani-cli for 3DS) -> build/ani3ds.{3dsx,cia}
# `make linux-test` builds the scraper test for the host.
DEVKITPRO ?= /opt/devkitpro
PREFIX    := $(DEVKITPRO)/devkitARM/bin/arm-none-eabi-
CC        := $(PREFIX)gcc
TOOLS     := $(DEVKITPRO)/tools/bin
MAKEROM   ?= /root/3ds-rc/tools/Project_CTR/makerom/bin/makerom
BANNERTOOL?= /root/3ds-rc/player/fourthtube/resource/tools/bannertool
FFMPEG    ?= /root/3ds-rc/player/ffmpeg-3ds
CABUNDLE  ?= /root/3ds-rc/netsurf/upstream/netsurf/resources/ca-bundle
OUT       := build

ARCH      := -march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft
CFLAGS    := -std=gnu11 -O3 -fomit-frame-pointer -fno-math-errno -g -ffunction-sections -fdata-sections $(ARCH) -D__3DS__ -DNDEBUG -D_GNU_SOURCE \
             -I$(DEVKITPRO)/libctru/include -I$(DEVKITPRO)/portlibs/3ds/include -Isrc -Ivp -I$(FFMPEG)/include \
             -Wall -Wno-unused-parameter -Wno-format-truncation
LDFLAGS   := -specs=3dsx.specs -g $(ARCH) -Wl,--gc-sections -Wl,--wrap=mbedtls_ssl_handshake -Wl,-Map,$(OUT)/ani3ds.map \
             -L$(DEVKITPRO)/portlibs/3ds/lib -L$(DEVKITPRO)/libctru/lib
LIBS      := -L$(FFMPEG)/lib -lavformat -lavcodec -lswresample -lavutil -lcurl -lmbedtls -lmbedx509 -lmbedcrypto -lturbojpeg -lpng16 -lz -lcitro2d -lcitro3d -lctru -lm

SRC       := src/main3ds.c src/tls_check.c src/gui.c src/gx.c src/img.c src/net.c src/js.c src/scrape.c src/subs.c src/overlay.c vp/vp.c vp/vp_net.c
OBJ       := $(patsubst %.c,$(OUT)/%.o,$(notdir $(SRC)))
vpath %.c src vp

all: $(OUT)/ani3ds.3dsx $(OUT)/ani3ds.cia

$(OUT)/%.o: %.c $(wildcard src/*.h vp/*.h)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUT)/ani3ds.elf: $(OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ $(LIBS)

$(OUT)/romfs/ca-bundle: $(CABUNDLE)
	@mkdir -p $(OUT)/romfs
	cp $< $@

$(OUT)/ani3ds.smdh: 3ds/icon.png
	$(TOOLS)/smdhtool --create "ani3ds" "ani-cli for the 3DS" "ani3ds" $< $@

$(OUT)/ani3ds.bnr: 3ds/banner.png 3ds/silence.wav
	$(BANNERTOOL) makebanner -i 3ds/banner.png -a 3ds/silence.wav -o $@

$(OUT)/ani3ds.3dsx: $(OUT)/ani3ds.elf $(OUT)/ani3ds.smdh $(OUT)/romfs/ca-bundle
	$(TOOLS)/3dsxtool $< $@ --smdh=$(OUT)/ani3ds.smdh --romfs=$(OUT)/romfs

$(OUT)/ani3ds.cia: $(OUT)/ani3ds.elf $(OUT)/ani3ds.smdh $(OUT)/ani3ds.bnr $(OUT)/romfs/ca-bundle 3ds/ani3ds.rsf
	cd $(OUT) && $(MAKEROM) -f cia -elf ani3ds.elf -rsf ../3ds/ani3ds.rsf -icon ani3ds.smdh -banner ani3ds.bnr -o ani3ds.cia

comma := ,
HOST_UNAME := $(shell uname -s)
HOST_GC_FLAGS := $(if $(filter Darwin,$(HOST_UNAME)),-Wl$(comma)-dead_strip,-Wl$(comma)--gc-sections)

linux-test:
	@mkdir -p $(OUT)
	gcc -O1 -g -Wall -Wno-unused-parameter -Isrc -o $(OUT)/t test/test_linux.c src/net.c src/js.c src/scrape.c src/subs.c -lcurl -lpthread
	gcc -O1 -g -Wall -Wno-unused-parameter -Isrc -o $(OUT)/th test/test_home.c src/net.c src/js.c src/scrape.c -lcurl -lpthread
	gcc -O1 -g -Wall -Wno-unused-parameter -Isrc -o $(OUT)/ts test/test_search.c src/net.c src/js.c src/scrape.c -lcurl -lpthread
	gcc -O1 -g -Wall -o $(OUT)/net-retry-test test/test_net_retry.c
	gcc -O1 -g -Wall -ffunction-sections -fdata-sections -Isrc $(HOST_GC_FLAGS) -o $(OUT)/source-pick-test test/test_source_pick.c src/scrape.c -lcurl
	$(OUT)/net-retry-test
	$(OUT)/source-pick-test
	gcc -O1 -g -Wall -ffunction-sections -fdata-sections -Isrc $(HOST_GC_FLAGS) -o $(OUT)/o3ds-quality-test test/test_o3ds_quality.c src/scrape.c -lcurl
	$(OUT)/o3ds-quality-test
	gcc -O1 -g -Wall -Wextra -Isrc -Ivp -o $(OUT)/sw-video-test test/test_sw_video.c
	$(OUT)/sw-video-test
	gcc -O1 -g -Wall -Wextra -o $(OUT)/video-watchdog-test test/test_video_watchdog.c -lm
	$(OUT)/video-watchdog-test
	gcc -O1 -g -Wall -Wextra -o $(OUT)/playback-sync-test test/test_playback_sync.c -lm
	$(OUT)/playback-sync-test
	gcc -O1 -g -Wall -Wextra -o $(OUT)/h264-access-test test/test_h264_access.c
	$(OUT)/h264-access-test
	gcc -O1 -g -Wall -Wextra -Itest/stubs -o $(OUT)/mvd-render-test test/test_mvd_render.c
	$(OUT)/mvd-render-test
	gcc -O1 -g -Wall -Wextra -o $(OUT)/audio-prebuffer-test test/test_audio_prebuffer.c
	$(OUT)/audio-prebuffer-test
	gcc -O1 -g -Wall -Wextra -o $(OUT)/avcc-test test/test_avcc.c
	$(OUT)/avcc-test
	gcc -O1 -g -Wall -Wextra -o $(OUT)/http-range-test test/test_http_range.c
	$(OUT)/http-range-test
	gcc -O1 -g -Wall -Wextra -Isrc -o $(OUT)/thread-cfg-test test/test_thread_cfg.c
	$(OUT)/thread-cfg-test
	gcc -O1 -g -Wall -Wextra -o $(OUT)/cabac-armv6k-refill-test test/test_cabac_armv6k_refill.c
	$(OUT)/cabac-armv6k-refill-test
	gcc -O1 -g -Wall -Wextra -Isrc -o $(OUT)/gpu-ui-opt-test test/test_gpu_ui_opt.c -lm
	$(OUT)/gpu-ui-opt-test
	gcc -O1 -g -Wall -Wextra -Ivp -o $(OUT)/hls-prefetch-test test/test_hls_prefetch.c
	$(OUT)/hls-prefetch-test

clean:
	rm -rf $(OUT)
.PHONY: all clean linux-test
