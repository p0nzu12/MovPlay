#!/bin/bash
# MovPlay 用の小さい ffmpeg / ffprobe をビルドする（MSYS2 UCRT64 で実行）
#   使い方: build-ffmpeg.sh <ffmpeg ソースの tar.xz> <出力フォルダー>
# LGPL の範囲だけを使う（x264 などの GPL 部品は入れない）。H.264 の書き出しは
# Windows 標準の Media Foundation と、GPU（NVIDIA / AMD）があればそれを使う。
set -euo pipefail
SRC_TAR="$1"
OUT="$2"
WORK="$(dirname "$OUT")/ffmpeg-work"

if [[ -e "$WORK" || -e "$OUT" ]]; then echo "Use a fresh output parent"; exit 1; fi
mkdir -p "$WORK" "$OUT"
tar -xf "$SRC_TAR" -C "$WORK" --strip-components=1
cd "$WORK"

join() { local IFS=,; echo "$*"; }

DECODERS=(
  # 映像
  prores dnxhd h264 hevc vp8 vp9 libvpx_vp8 libvpx_vp9 libdav1d
  mpeg1video mpeg2video mpeg4 msmpeg4v1 msmpeg4v2 msmpeg4v3 h263 flv vp6f vp6a
  wmv1 wmv2 wmv3 vc1 mjpeg gif png theora dvvideo qtrle rawvideo cfhd
  v210 v410 r210 cinepak magicyuv utvideo ffv1 huffyuv ffvhuff hap
  # 音声
  aac aac_latm mp3 mp3float mp2 mp2float ac3 eac3 dca truehd mlp alac opus vorbis flac
  wmav1 wmav2 wmapro adpcm_ima_qt adpcm_ms amrnb
  pcm_s16le pcm_s16be pcm_s24le pcm_s24be pcm_s32le pcm_s32be pcm_f32le pcm_f32be
  pcm_u8 pcm_alaw pcm_mulaw pcm_dvd pcm_bluray
)
DEMUXERS=(mov matroska avi flv mpegts mpegps mpegvideo mxf ogg gif asf dv m4v h264 hevc wav mp3 aac ac3)
MUXERS=(mp4 mpegts rawvideo)
ENCODERS=(h264_mf h264_nvenc h264_amf aac rawvideo wrapped_avframe)
PARSERS=(h264 hevc vp8 vp9 av1 mpegvideo mpeg4video aac aac_latm ac3 mpegaudio dnxhd opus vorbis flac dca mlp vc1 gif png mjpeg h263)
FILTERS=(
  scale format overlay color trim geq loop setpts lutyuv fps bwdif yadif setsar crop pad null
  alphaextract premultiply unpremultiply setparams split copy anull aresample aformat
)

./configure \
  --prefix="$WORK/install" --target-os=mingw32 --arch="$(case "$MSYSTEM" in MINGW32) echo x86_32 ;; *) echo x86_64 ;; esac)" \
  --disable-everything --disable-autodetect --disable-doc --disable-debug --disable-network \
  --enable-shared --disable-static \
  --enable-ffmpeg --enable-ffprobe --disable-ffplay --disable-avdevice \
  --enable-avfilter --enable-swscale --enable-swresample \
  --enable-w32threads --enable-zlib \
  --enable-mediafoundation --enable-d3d11va --enable-ffnvcodec --enable-nvenc --enable-amf \
  --enable-libdav1d --enable-libvpx \
  --enable-protocol=file,pipe \
  --enable-bsf=h264_mp4toannexb,aac_adtstoasc \
  --enable-decoder="$(join "${DECODERS[@]}")" \
  --enable-demuxer="$(join "${DEMUXERS[@]}")" \
  --enable-muxer="$(join "${MUXERS[@]}")" \
  --enable-encoder="$(join "${ENCODERS[@]}")" \
  --enable-parser="$(join "${PARSERS[@]}")" \
  --enable-filter="$(join "${FILTERS[@]}")" \
  --extra-ldflags="-static-libgcc"

make -j"${JOBS:-$(nproc)}"
make install

# 実行に必要なファイルだけを出力フォルダーへ（MSYS2 側の依存 DLL も一緒に）
cp install/bin/ffmpeg.exe install/bin/ffprobe.exe install/bin/*.dll "$OUT/"
# Read PE imports recursively. Host ldd can miss WOW64 dependencies.
queue=("$OUT"/*.exe "$OUT"/*.dll)
for ((i=0; i<${#queue[@]}; i++)); do
  imports=$(objdump -p "${queue[i]}" | awk '/DLL Name:/ {print $3}')
  for dll in $imports; do
    if [[ ! -f "$OUT/$dll" && -f "$MINGW_PREFIX/bin/$dll" ]]; then
      cp "$MINGW_PREFIX/bin/$dll" "$OUT/"
      queue+=("$OUT/$dll")
    fi
  done
done
strip "$OUT"/*.exe "$OUT"/*.dll 2>/dev/null || true

# ライセンス表示（LGPL: ソースの入手先と設定を同梱する）
{
  echo "This folder contains FFmpeg $(cat VERSION 2>/dev/null || basename "$SRC_TAR"), built for MovPlay."
  echo "FFmpeg is licensed under the GNU Lesser General Public License (LGPL) version 2.1 or later."
  echo "Source code: https://ffmpeg.org/releases/$(basename "$SRC_TAR")"
  echo
  echo "configure options:"
  ./ffbuild/version.sh . /dev/stdout >/dev/null 2>&1 || true
  grep -m1 'FFMPEG_CONFIGURATION' config.h | sed 's/#define FFMPEG_CONFIGURATION //'
  echo
  echo "Also includes: dav1d (BSD-2-Clause), libvpx (BSD-3-Clause), zlib (zlib license)."
  echo
  cat COPYING.LGPLv2.1
} > "$OUT/FFMPEG-LICENSE.txt"

du -sh "$OUT"
