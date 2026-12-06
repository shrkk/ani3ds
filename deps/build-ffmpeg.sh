#!/bin/sh
# ffmpeg for the 3DS video player: HLS + MPEG-TS + MP4, AAC/MP3/H.264 (MVD does video on hw)
set -e
DEVKITPRO=${DEVKITPRO:-/opt/devkitpro}
export DEVKITPRO
export PATH="$DEVKITPRO/devkitARM/bin:$PATH"
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
SRC=${FFMPEG_SRC:-/root/3ds-rc/player/ffmpeg-src}
OUT=${FFMPEG_OUT:-/root/3ds-rc/player/ffmpeg-3ds}
# Use the repository's protocol source, including for a fresh CI checkout.
cp "$ROOT/deps/ffmpeg/pbnet.c" "$SRC/libavformat/pbnet.c"
cd "$SRC"
# FFmpeg 5.1 predates GCC 14+ treating legacy incompatible-pointer warnings
# as errors. ARM newlib uses long for int32_t, unlike several upstream int
# declarations. Preserve the warnings and disable type-based alias assumptions
# only in the third-party build; Ani3DS itself keeps strict compiler diagnostics.
./configure --enable-cross-compile --cross-prefix=arm-none-eabi- --prefix="$OUT" \
  --cpu=armv6k --arch=arm --target-os=none \
  --extra-cflags="-march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft -D__3DS__ -std=gnu11 -Wno-error=incompatible-pointer-types -fno-strict-aliasing -O3 -ffunction-sections -fdata-sections" \
  --extra-ldflags="-specs=3dsx.specs -mfloat-abi=hard -mtp=soft -L$DEVKITPRO/libctru/lib" --extra-libs="-lctru -lm" \
  --disable-everything --disable-programs --disable-doc --disable-avdevice --disable-postproc --disable-swscale \
  --disable-network --disable-pthreads --disable-w32threads --disable-os2threads --enable-asm --enable-inline-asm \
  --enable-vfp --enable-armv5te --enable-armv6 --disable-armv6t2 --disable-neon --disable-debug --disable-iconv --disable-zlib --disable-bzlib --disable-lzma \
  --enable-avformat --enable-avcodec --enable-swresample --disable-avfilter \
  --enable-demuxer=hls,mpegts,mov,aac,mp3,flv,mpegtsraw \
  --enable-parser=h264,aac,aac_latm,mpegaudio \
  --enable-decoder=h264,aac,aac_latm,mp3,mp3float,opus \
  --enable-protocol=file,crypto,data
# Ani3DS uses libswresample directly and does not link libavfilter.
# hook our curl-backed http/https protocol in
grep -q pbnet libavformat/Makefile || sed -i 's/^OBJS-\$(CONFIG_FILE_PROTOCOL)  *+= file.o/&\nOBJS += pbnet.o/' libavformat/Makefile
grep -q pbnet libavformat/Makefile || echo 'OBJS += pbnet.o' >> libavformat/Makefile
grep -q ff_pbnet libavformat/protocol_list.c || sed -i 's/^static const URLProtocol \* const url_protocols\[\] = {/extern const URLProtocol ff_pbnet_http_protocol;\nextern const URLProtocol ff_pbnet_https_protocol;\n&\n    \&ff_pbnet_http_protocol,\n    \&ff_pbnet_https_protocol,/' libavformat/protocol_list.c
cat libavformat/protocol_list.c
make -j"${JOBS:-8}"
make install
