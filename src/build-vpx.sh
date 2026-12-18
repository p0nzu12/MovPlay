#!/bin/bash
# Run under MSYS2 UCRT64 or MINGW32. Arguments: source tar.gz, fresh staging directory.
set -euo pipefail
case "$MSYSTEM" in
  UCRT64) target=x86_64-win64-gcc; version=1.17.0; sha=1020f184046187baa2985dbde38e0691f49c44088bca7a1842b0236c6081dc0a ;;
  MINGW32) target=x86-win32-gcc; version=1.16.0; sha=7a479a3c66b9f5d5542a4c6a1b7d3768a983b1e5c14c60a9396edc9b649e015c ;;
  *) exit 2 ;;
esac
# https://github.com/webmproject/libvpx/archive/refs/tags/v$version.tar.gz
echo "$sha  $1" | sha256sum -c -
mkdir "$2"
tar -xzf "$1" -C "$2"
cd "$2/libvpx-$version"
# Avoid misinterpreted backreferences in the MSYS/Git Perl dependency scanner.
sed -i 's/;\\1;"/;\\$1;"/' build/make/gen_asm_deps.sh
./configure --target="$target" --as=nasm --disable-vp8-encoder --disable-vp9-encoder \
  --enable-vp9-highbitdepth --enable-runtime-cpu-detect --disable-tools --disable-examples \
  --disable-unit-tests --disable-docs --disable-webm-io --extra-cflags="-ffunction-sections -fdata-sections"
make -j"${JOBS:-6}" libvpx.a
cat > ../vpx.def <<'EOF'
EXPORTS
vpx_codec_build_config
vpx_codec_dec_init_ver
vpx_codec_decode
vpx_codec_destroy
vpx_codec_error
vpx_codec_error_detail
vpx_codec_get_caps
vpx_codec_get_frame
vpx_codec_set_frame_buffer_functions
vpx_codec_version_str
vpx_codec_vp8_dx
vpx_codec_vp9_dx
EOF
gcc -shared -s -static-libgcc -Wl,--gc-sections -o ../libvpx-1.dll ../vpx.def libvpx.a -lwinpthread
cat LICENSE PATENTS > ../VPX-LICENSE.txt
