#!/bin/bash
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
mkdir -p "$WORK/player/bundle/bin" "$WORK/player/bundle/lib/exteplayer3_deps"
printf 'int main(void) { return 0; }\n' > "$WORK/main.c"
gcc -shared -fPIC "$WORK/main.c" -Wl,-z,max-page-size=65536 -o "$WORK/player/bundle/lib/exteplayer3_deps/libfixture.so.1"

build_fixture() {
    local path=$1
    gcc "$WORK/main.c" -Wl,-z,max-page-size=65536,--disable-new-dtags,-rpath,"$path" -o "$WORK/player/bundle/bin/exteplayer3"
    cp "$WORK/player/bundle/bin/exteplayer3" "$WORK/player/bundle/lib/exteplayer3_deps/ffmpeg"
    cp "$WORK/player/bundle/bin/exteplayer3" "$WORK/player/bundle/lib/exteplayer3_deps/ffprobe"
    gcc -shared -fPIC "$WORK/main.c" -Wl,-z,max-page-size=65536,--disable-new-dtags,-rpath,"$path" \
        -o "$WORK/player/bundle/lib/exteplayer3_deps/libavcodec.so.1"
    chmod 755 "$WORK/player/bundle/"{bin/exteplayer3,lib/exteplayer3_deps/*}
}

for item in armhf:armv7l:armv7ahf mipsel:mips:mips32el arm64:aarch64:aarch64; do
    IFS=: read -r arch suffix label <<< "$item"
    expected=/usr/lib/enigma2/python/Plugins/Extensions/archivCZSK/resources/repositories/addons/tools_player_${suffix}/bin
    build_fixture "$expected"
    ARCH=$arch VERSION=187 FFMPEG_VERSION=9 MAX_GLIBC=99 \
        bash "$ROOT/.github/ipk/archivczsk-package.sh" "$WORK/player" "$WORK/dist" "$WORK/extracted-$arch" > "$WORK/$arch.log"
    zip=$WORK/dist/exteplayer3_187_ffmpeg9_${label}_archivczsk.zip
    [ -f "$zip" ]
    [ "$(unzip -Z1 "$zip" | LC_ALL=C sort | tr '\n' ' ')" = 'exteplayer3 ffmpeg ffprobe libavcodec.so.1 libfixture.so.1 ' ]
    for f in "$WORK/extracted-$arch"/*; do
        if [ "${f##*/}" = exteplayer3 ]; then source=$WORK/player/bundle/bin/exteplayer3
        else source=$WORK/player/bundle/lib/exteplayer3_deps/${f##*/}; fi
        cmp "$source" "$f"
        [ "$(stat -c %a "$f")" = 755 ]
        while read -r offset address alignment; do
            (( alignment <= 1 || (address - offset) % alignment == 0 ))
        done < <(readelf -lW "$f" | awk '$1 == "LOAD" {print $2, $3, $NF}')
    done
done

expect_failure() {
    local message=$1
    shift
    if "$@" > "$WORK/error.log" 2>&1; then
        echo "Expected failure: $message" >&2
        exit 1
    fi
    grep -q "$message" "$WORK/error.log" || { cat "$WORK/error.log" >&2; exit 1; }
}
build_fixture "$(bash "$ROOT/.github/ipk/archivczsk-path.sh" armhf)"
cp "$WORK/player/bundle/bin/exteplayer3" "$WORK/player/bundle/lib/exteplayer3_deps/exteplayer3"
expect_failure 'Duplicate bundle name' env ARCH=armhf VERSION=187 FFMPEG_VERSION=9 MAX_GLIBC=99 \
    bash "$ROOT/.github/ipk/archivczsk-package.sh" "$WORK/player" "$WORK/dist" "$WORK/duplicate"
rm "$WORK/player/bundle/lib/exteplayer3_deps/exteplayer3"
build_fixture /usr/lib/exteplayer3_deps
expect_failure 'incorrect RPATH' env ARCH=armhf VERSION=187 FFMPEG_VERSION=9 MAX_GLIBC=99 \
    bash "$ROOT/.github/ipk/archivczsk-package.sh" "$WORK/player" "$WORK/dist" "$WORK/wrong-rpath"
build_fixture "$(bash "$ROOT/.github/ipk/archivczsk-path.sh" armhf)"
gcc -shared -fPIC "$WORK/main.c" -o "$WORK/player/bundle/lib/exteplayer3_deps/libavcodec.so.1"
expect_failure 'incorrect RPATH' env ARCH=armhf VERSION=187 FFMPEG_VERSION=9 MAX_GLIBC=99 \
    bash "$ROOT/.github/ipk/archivczsk-package.sh" "$WORK/player" "$WORK/dist" "$WORK/missing-library-rpath"
build_fixture "$(bash "$ROOT/.github/ipk/archivczsk-path.sh" armhf)"
gcc -shared -fPIC "$WORK/main.c" -Wl,--disable-new-dtags,-rpath,/usr/lib/exteplayer3_deps \
    -o "$WORK/player/bundle/lib/exteplayer3_deps/libfixture.so.1"
expect_failure 'Foreign RPATH' env ARCH=armhf VERSION=187 FFMPEG_VERSION=9 MAX_GLIBC=99 \
    bash "$ROOT/.github/ipk/archivczsk-package.sh" "$WORK/player" "$WORK/dist" "$WORK/foreign"
gcc -shared -fPIC "$WORK/main.c" -Wl,--enable-new-dtags,-rpath,/opt/deps/lib \
    -o "$WORK/player/bundle/lib/exteplayer3_deps/libfixture.so.1"
expect_failure 'Unexpected DT_RUNPATH' env ARCH=armhf VERSION=187 FFMPEG_VERSION=9 MAX_GLIBC=99 \
    bash "$ROOT/.github/ipk/archivczsk-package.sh" "$WORK/player" "$WORK/dist" "$WORK/runpath"
gcc -shared -fPIC "$WORK/main.c" -o "$WORK/player/bundle/lib/exteplayer3_deps/libfixture.so.1"
expect_failure 'GLIBC newer than' env ARCH=armhf VERSION=187 FFMPEG_VERSION=9 MAX_GLIBC=0.1 \
    bash "$ROOT/.github/ipk/archivczsk-package.sh" "$WORK/player" "$WORK/dist" "$WORK/glibc"
rm "$WORK/player/bundle/lib/exteplayer3_deps/ffprobe"
expect_failure 'Missing bundle file' env ARCH=armhf VERSION=187 FFMPEG_VERSION=9 MAX_GLIBC=99 \
    bash "$ROOT/.github/ipk/archivczsk-package.sh" "$WORK/player" "$WORK/dist" "$WORK/missing"
expect_failure 'Unsupported architecture' bash "$ROOT/.github/ipk/archivczsk-path.sh" invalid
echo 'ArchivCZSK packaging tests passed'
