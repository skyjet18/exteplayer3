#!/bin/bash
# Runs on the runner, from rootfs.sh after deps.sh: compiles libdav1d into
# /opt/deps of the jessie userland. dav1d needs Meson >= 0.54 and Meson needs
# a newer Python than jessie has (3.4), so Meson and Ninja are the ones of the
# runner; compiler, linker and binutils are those of the userland, started
# through a wrapper. The source directory is mounted at the same path here, so
# file names mean the same on both sides.
# Assembler code (NEON) is used after a check of the CPU at run time.
# usage: dav1d.sh <root directory>   (environment: ARCH, armhf or arm64)
set -eux
R=$1
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/versions.sh"
sudo apt-get install -y -q meson ninja-build
T=$(mktemp -d)
S=/build/dav1d-$DAV1D_VERSION

cat > "$T/tool" <<EOF
#!/bin/sh
exec chroot "$R" /bin/sh -c 'cd "\$1" 2> /dev/null; shift; exec "\$@"' sh "\$PWD" "\$(basename "\$0")" "\$@"
EOF
chmod 755 "$T" "$T/tool"
for t in gcc ar strip; do
    ln -s tool "$T/$t"
done

list() {
    # the arguments as the elements of a Meson array
    printf "'%s', " "$@"
}
read -r family cpu <<< "$MESON_CPU"
cat > "$T/cross.txt" <<EOF
[binaries]
c = '$T/gcc'
ar = '$T/ar'
strip = '$T/strip'
[host_machine]
system = 'linux'
cpu_family = '$family'
cpu = '$cpu'
endian = 'little'
[properties]
needs_exe_wrapper = true
[built-in options]
c_args = [$(list $ARCHFLAGS)]
c_link_args = [$(list $ARCHFLAGS -Wl,-O1 $HASHSTYLE -Wl,--as-needed)]
EOF
cat "$T/cross.txt"

sudo mkdir -p /build
sudo mount --bind "$R/build" /build
trap 'sudo umount /build' EXIT
# test files of Meson: where the compiler in the userland sees them as well
sudo mkdir -p /build/tmp
sudo env TMPDIR=/build/tmp meson setup "$S/build" "$S" --cross-file "$T/cross.txt" --prefix=/opt/deps --libdir=lib \
    --buildtype=release --default-library=shared -Denable_tools=false -Denable_tests=false
sudo env TMPDIR=/build/tmp ninja -C "$S/build"
sudo env DESTDIR="$R" meson install -C "$S/build" --no-rebuild
sudo chroot "$R" ls -la /opt/deps/lib
echo "libdav1d  $DAV1D_VERSION (8 and 10/12 bit, with assembler code)" | sudo tee -a "$R/opt/deps/VERSIONS"
