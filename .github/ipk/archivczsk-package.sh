#!/bin/bash
# Create and verify a flat ArchivCZSK ZIP from the IPK build bundle.
# Usage: archivczsk-package.sh <out/player> <dist> <extracted directory>
set -euo pipefail

P=$1
mkdir -p "$2"
DIST=$(cd "$2" && pwd)
EXTRACTED=$3
HERE=$(cd "$(dirname "$0")" && pwd)
: "${ARCH:?}" "${VERSION:?}" "${FFMPEG_VERSION:?}" "${MAX_GLIBC:?}"
. "$HERE/versions.sh"

RPATH=$(bash "$HERE/archivczsk-path.sh" "$ARCH")
T=exteplayer3_${VERSION}_ffmpeg${FFMPEG_VERSION%%.*}_${LABEL}_archivczsk
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
mkdir "$WORK/stage"
shopt -s nullglob
files=("$P"/bundle/bin/* "$P"/bundle/lib/exteplayer3_deps/*)
[ "${#files[@]}" -gt 0 ] || { echo "Empty bundle" >&2; exit 1; }
for required in "$P/bundle/bin/exteplayer3" "$P/bundle/lib/exteplayer3_deps/ffmpeg" "$P/bundle/lib/exteplayer3_deps/ffprobe"; do
    [ -f "$required" ] || { echo "Missing bundle file: $required" >&2; exit 1; }
done
for f in "${files[@]}"; do
    [ -f "$f" ] && [ ! -L "$f" ] || { echo "Expected a regular file: $f" >&2; exit 1; }
    dest=$WORK/stage/${f##*/}
    [ ! -e "$dest" ] || { echo "Duplicate bundle name: ${f##*/}" >&2; exit 1; }
    cp -p "$f" "$dest"
done

ZIP=$DIST/$T.zip
rm -f "$ZIP"
(cd "$WORK/stage" && zip -q -X "$ZIP" -- *)
[ ! -e "$EXTRACTED" ] || { echo "Extraction directory already exists: $EXTRACTED" >&2; exit 1; }
mkdir -p "$EXTRACTED"
unzip -q "$ZIP" -d "$EXTRACTED"
find "$WORK/stage" -mindepth 1 -maxdepth 1 -printf '%f\n' | LC_ALL=C sort > "$WORK/expected"
find "$EXTRACTED" -mindepth 1 -maxdepth 1 -printf '%f\n' | LC_ALL=C sort > "$WORK/actual"
diff -u "$WORK/expected" "$WORK/actual"
for f in "$WORK"/stage/*; do
    extracted=$EXTRACTED/${f##*/}
    [ -f "$extracted" ] && [ ! -L "$extracted" ] || { echo "Not a regular extracted file: $extracted" >&2; exit 1; }
    cmp "$f" "$extracted"
    [ "$(stat -c %a "$f")" = "$(stat -c %a "$extracted")" ] || { echo "Permissions changed: $extracted" >&2; exit 1; }
    dynamic=$(readelf -dW "$extracted")
    rpath=$(sed -n 's/.*(RPATH).*Library rpath: \[\(.*\)\].*/\1/p' <<< "$dynamic")
    if [[ $dynamic == *"(RUNPATH)"* ]]; then
        echo "Unexpected DT_RUNPATH: $extracted" >&2
        exit 1
    fi
    case ${f##*/} in
        exteplayer3|ffmpeg|ffprobe|libav*.so.*|libsw*.so.*)
            [ "$rpath" = "$RPATH" ] || { echo "Missing or incorrect RPATH: $extracted" >&2; exit 1; }
            ;;
        *)
            [ -z "$rpath" ] || [ "$rpath" = "$RPATH" ] || { echo "Foreign RPATH: $extracted" >&2; exit 1; }
            ;;
    esac
    while read -r offset address alignment; do
        if (( alignment > 1 && (address - offset) % alignment != 0 )); then
            echo "Misaligned ELF load segment: $extracted" >&2
            exit 1
        fi
    done < <(readelf -lW "$extracted" | awk '$1 == "LOAD" {print $2, $3, $NF}')
done
rc=0
python3 "$HERE/elfinfo.py" --max-glibc "$MAX_GLIBC" --bundled-dir "$EXTRACTED" "$EXTRACTED" > "$WORK/manifest.txt" || rc=$?
cat "$WORK/manifest.txt"
[ "$rc" = 0 ] || exit "$rc"
echo "ZIP: $ZIP"
echo "RPATH: $RPATH"
