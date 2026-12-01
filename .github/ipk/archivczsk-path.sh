#!/bin/bash
set -eu
case ${1:?architecture required} in
    armhf) player_arch=armv7l ;;
    mipsel) player_arch=mips ;;
    arm64) player_arch=aarch64 ;;
    *) echo "Unsupported architecture: $1" >&2; exit 1 ;;
esac
printf '%s\n' "/usr/lib/enigma2/python/Plugins/Extensions/archivCZSK/resources/repositories/addons/tools_player_${player_arch}/bin"
