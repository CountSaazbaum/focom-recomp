#!/usr/bin/env bash
# Maintainer build only. Run via build_media.py with verified inputs.
set -eu
export PATH="$PWD/make-bin/usr/bin:$PWD/llvm-mingw-20261215-ucrt-x86_64/bin:/usr/bin:/bin:/c/Windows/System32"
export LC_ALL=C SOURCE_DATE_EPOCH=1704067200
mkdir ffb
cd ffb
bash ../ffsrc/configure \
  --target-os=mingw32 --arch=x86_64 --cc=clang --cxx=clang++ --ld=clang --host-cc=clang \
  --ar=llvm-ar --nm=llvm-nm --ranlib=llvm-ranlib --strip=llvm-strip --windres=llvm-windres \
  --disable-everything --disable-autodetect --disable-network --disable-doc --disable-debug \
  --disable-avdevice --disable-ffplay --disable-x86asm --disable-static --enable-shared \
  --enable-ffmpeg --enable-ffprobe --enable-swscale --enable-swresample --enable-avfilter \
  --enable-protocol=file,pipe --enable-demuxer=smush --enable-decoder=sanm,adpcm_vima \
  --enable-encoder=pcm_s16le,rawvideo --enable-muxer=pcm_s16le,rawvideo,wav \
  --enable-filter=scale,format,aformat,aresample,volume,anull,null \
  --extra-ldflags=-Wl,--no-insert-timestamp >../configure.log 2>&1 || { tail -16 ../configure.log;exit 1; }
make -j5 SRC_LINK=../ffsrc SRC_PATH=../ffsrc >../make.log 2>&1 || { tail -12 ../make.log;exit 1; }
tail -8 ../make.log
