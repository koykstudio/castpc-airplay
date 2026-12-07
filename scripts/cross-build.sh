#!/usr/bin/env bash
# Builds castpc-airplay.exe for Windows on the Mac (or Linux) with llvm-mingw: one static exe, no DLLs.
# Usage: TRIPLE=x86_64-w64-mingw32 scripts/cross-build.sh   (default aarch64-w64-mingw32). Output: out/build-<triple>/castpc-airplay-<triple>.exe
# Downloads into out/dl: llvm-mingw 20261202, OpenSSL 3.5.10, libplist 2.8.1, FFmpeg 9.1 (only the aac and alac decoders, LGPL).
set -euo pipefail
R=$(cd "$(dirname "$0")/.." && pwd)
W=${CASTPC_OUT:-$R/out}; mkdir -p $W/dl
cd $W/dl
[ -d llvm-mingw ] || { gh release download 20261202 -R mstorsjo/llvm-mingw -p 'llvm-mingw-20261202-ucrt-macos-universal.tar.xz' && tar xJf llvm-mingw-*.tar.xz && mv llvm-mingw-20261202-ucrt-macos-universal llvm-mingw && rm llvm-mingw-*.tar.xz; }
[ -d openssl-3.5.10 ] || { gh release download openssl-3.5.10 -R openssl/openssl -p 'openssl-3.5.10.tar.gz' && tar xzf openssl-3.5.10.tar.gz; }
[ -d libplist-2.8.1 ] || { gh release download 2.8.1 -R libimobiledevice/libplist -p 'libplist-2.8.1.tar.bz2' && tar xjf libplist-2.8.1.tar.bz2; }
[ -d ffmpeg-9.1 ] || { curl -sSL -o ff.tar.xz https://ffmpeg.org/releases/ffmpeg-9.1.tar.xz && tar xJf ff.tar.xz; }
export PATH=$W/dl/llvm-mingw/bin:$PATH
T=${TRIPLE:-aarch64-w64-mingw32}; P=$W/prefix-$T; mkdir -p $P
if [ ! -f $P/lib/libcrypto.a ]; then
  OT=mingwarm64; [ "${T%%-*}" = x86_64 ] && OT=mingw64
  rm -rf $W/ossl-$T && mkdir -p $W/ossl-$T && tar xzf $W/dl/openssl-3.5.10.tar.gz -C $W/ossl-$T && cd $W/ossl-$T/openssl-3.5.10
  CONF=; [ $OT = mingwarm64 ] && CONF=--config=$R/scripts/openssl-mingwarm64.conf   # OpenSSL 3.5 has no such target
  ./Configure $OT $CONF no-shared no-asm no-tests no-apps no-docs --cross-compile-prefix=$T- --prefix=$P --libdir=lib > $W/openssl-$T.log 2>&1
  make -j8 build_libs >> $W/openssl-$T.log 2>&1 && make install_dev >> $W/openssl-$T.log 2>&1
fi
echo "openssl: $(ls -la $P/lib/libcrypto.a | awk '{print $5}') bytes"
if [ ! -f $P/lib/libplist-2.0.a ]; then
  rm -rf $W/plist-$T && mkdir -p $W/plist-$T && tar xjf $W/dl/libplist-2.8.1.tar.bz2 -C $W/plist-$T && cd $W/plist-$T/libplist-2.8.1
  ./configure --host=$T --prefix=$P --disable-shared --enable-static --without-cython --without-tests > $W/plist-$T.log 2>&1
  make -j8 -C libcnary >> $W/plist-$T.log 2>&1; make -j8 -C src >> $W/plist-$T.log 2>&1; make -C src install >> $W/plist-$T.log 2>&1; make -C include install >> $W/plist-$T.log 2>&1
fi
echo "libplist: $(ls -la $P/lib/libplist-2.0.a | awk '{print $5}') bytes"
if [ ! -f $P/lib/libavcodec.a ]; then
  mkdir -p $W/ffbuild-$T && cd $W/ffbuild-$T
  $W/dl/ffmpeg-9.1/configure --prefix=$P --enable-cross-compile --arch=${T%%-*} --target-os=mingw32 --cross-prefix=$T- --cc=$T-clang \
    --disable-everything --enable-decoder=aac --enable-decoder=alac --disable-programs --disable-doc --disable-avdevice --disable-avformat \
    --disable-swscale --disable-avfilter --disable-swresample --disable-network --enable-static --disable-shared --disable-debug --enable-small \
    --disable-autodetect --pkg-config=false > $W/ff.log 2>&1
  make -j8 >> $W/ff.log 2>&1 && make install >> $W/ff.log 2>&1
fi
echo "ffmpeg: $(ls -la $P/lib/libavcodec.a | awk '{print $5}') bytes"
cat > $W/toolchain-$T.cmake <<TC
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR ${T%%-*})
set(CMAKE_C_COMPILER $T-clang)
set(CMAKE_CXX_COMPILER $T-clang++)
set(CMAKE_RC_COMPILER $T-windres)
set(CMAKE_FIND_ROOT_PATH $P $W/dl/llvm-mingw/$T)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
TC
rm -rf $W/build-$T && mkdir -p $W/build-$T && cd $W/build-$T
export PKG_CONFIG_LIBDIR=$P/lib/pkgconfig PKG_CONFIG_SYSROOT_DIR=
cmake -G Ninja -DCMAKE_TOOLCHAIN_FILE=$W/toolchain-$T.cmake -DCASTPC_HELPER_ONLY=ON -DNO_MARCH_NATIVE=ON -DCASTPC_FFMPEG_DIR=$P \
  -DOPENSSL_ROOT_DIR=$P -DOPENSSL_USE_STATIC_LIBS=TRUE -DLIBPLIST=$P/lib/libplist-2.0.a -DCMAKE_C_FLAGS="-DLIBPLIST_STATIC" \
  -DCMAKE_EXE_LINKER_FLAGS="-lcrypt32 -lws2_32 -luser32" $R > $W/cmake.log 2>&1 || { tail -30 $W/cmake.log; exit 1; }
ninja castpc-airplay 2>&1 | grep -iE "error|undefined" | head -30 || true
ls -la castpc-airplay.exe && $T-strip castpc-airplay.exe -o castpc-airplay-$T.exe && ls -la castpc-airplay-$T.exe
file castpc-airplay-$T.exe
$T-objdump -p castpc-airplay-$T.exe | grep "DLL Name" | tr '\n' ' '; echo
