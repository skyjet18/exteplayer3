#!/bin/bash
# Run inside the target chroot after installing the extracted ZIP at its RPATH.
set -euo pipefail
DIR=$(bash /w/.github/ipk/archivczsk-path.sh "${ARCH:?}")
unset LD_LIBRARY_PATH LD_PRELOAD
[ ! -e /usr/lib/exteplayer3_deps ] || { echo "Original IPK library path is still present" >&2; exit 1; }
for p in "$DIR/exteplayer3" "$DIR/ffmpeg" "$DIR/ffprobe"; do
    trace=$(LD_TRACE_LOADED_OBJECTS=1 "$p")
    echo "---- $p"
    echo "$trace"
    if echo "$trace" | grep -q 'not found'; then
        echo "Missing dependency for $p" >&2
        exit 1
    fi
    while read -r lib arrow path rest; do
        [ "$arrow" = '=>' ] || continue
        [ -f "$DIR/$lib" ] || continue
        [ "$(readlink -f "$path")" = "$(readlink -f "$DIR/$lib")" ] || {
            echo "$lib resolved outside $DIR: $path" >&2
            exit 1
        }
    done <<< "$trace"
done
usage=$("$DIR/exteplayer3" 2>&1 || :)
grep -q 'Usage: exteplayer3' <<< "$usage"
"$DIR/ffmpeg" -v error -i /samples/sample.mp4 -map 0:v -c:v rawvideo -f rawvideo -y /dev/null
codec=$("$DIR/ffprobe" -v error -select_streams v -show_entries stream=codec_name -of csv=p=0 /samples/sample.mp4)
[ "$codec" = h264 ] || { echo "Unexpected codec: $codec" >&2; exit 1; }
