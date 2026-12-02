#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Build pve-qemu-kvm with the vlkn renderer built in.
#
#   packaging/proxmox/build.sh OUTDIR
#
# Runs the build inside the Dockerfile next to this script. The result is
# OUTDIR/pve-qemu-kvm_<proxmox version>+vlkn<N>_amd64.deb: Proxmox's own
# package, rebuilt unchanged except for the vmware-svga vlkn option.
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/../.." && pwd)
. "$here/versions.env"
out=${1:?usage: packaging/proxmox/build.sh OUTDIR}
mkdir -p "$out"
out=$(CDPATH= cd -- "$out" && pwd)

if [ "${VLKN_IN_CONTAINER:-0}" != 1 ]; then
    image="vlkn-pve-qemu-build:$PVE_QEMU_VERSION"
    docker build --build-arg PVE_QEMU_REF="$PVE_QEMU_REF" -t "$image" "$here"
    exec docker run --rm -e VLKN_IN_CONTAINER=1 -e BUILD_JOBS="${BUILD_JOBS:-$(nproc)}" \
        -e HOST_UID="$(id -u)" -e HOST_GID="$(id -g)" \
        -v "$root:/src:ro" -v "$out:/out" "$image" /src/packaging/proxmox/build.sh /out
fi

git config --global --add safe.directory "*"
work=/out/work
mkdir -p "$work"

# 1. The renderer as a static library with a pkg-config file.
rm -rf "$work/vlkn-src" "$work/vlkn-prefix"
mkdir -p "$work/vlkn-src"
(cd /src && git ls-files -z | grep -zv '^artifacts/' | xargs -0 cp --parents -t "$work/vlkn-src")
make -C "$work/vlkn-src" -j"$BUILD_JOBS" install PREFIX="$work/vlkn-prefix"

# 2. Proxmox's QEMU source at the release we target.
if [ ! -d "$work/pve-qemu/.git" ]; then
    git clone https://git.proxmox.com/git/pve-qemu.git "$work/pve-qemu"
fi
cd "$work/pve-qemu"
git fetch -q origin
git reset -q --hard "$PVE_QEMU_REF"
git clean -qfdx
git submodule -q update --init --recursive
(cd qemu && meson subprojects download)
test "$(dpkg-parsechangelog -S Version)" = "$PVE_QEMU_VERSION" || {
    echo "pve-qemu $PVE_QEMU_REF is not $PVE_QEMU_VERSION" >&2; exit 1; }

# 3. Our change as one quilt patch, applied after Proxmox's patches.
mkdir -p debian/patches/vlkn
patch=debian/patches/vlkn/0001-vmware-svga-add-vlkn-renderer.patch
{
    printf 'From: vlkn4svga3d\nSubject: vmware-svga: add the vlkn Vulkan renderer\n\n'
    printf 'Adds -device vmware-svga,vlkn=on. Without vlkn=on the device is unchanged.\n\n'
    cat "/src/integrations/qemu/qemu-$PVE_QEMU_UPSTREAM.patch"
    for f in vlkn-svga.c vlkn-svga.h; do
        diff -u --label /dev/null --label "b/hw/display/$f" /dev/null "/src/integrations/qemu/$f" || true
    done
} > "$patch"
echo "vlkn/0001-vmware-svga-add-vlkn-renderer.patch" >> debian/patches/series

# Point QEMU's configure at the static renderer library.
sed -i "/^export CFLAGS$/a export PKG_CONFIG_PATH := $work/vlkn-prefix/lib/pkgconfig" debian/rules
# The renderer opens the Vulkan loader at run time; it needs a Vulkan driver.
sed -i '/^Package: pve-qemu-kvm$/,/^Description/{s/^Recommends: numactl,/Recommends: numactl, mesa-vulkan-drivers,/;s/^         libuuid1,/         libuuid1,\n         libvulkan1,/}' debian/control

DEBFULLNAME=vlkn4svga3d DEBEMAIL=vlkn4svga3d@users.noreply.github.com \
    dch --newversion "$PVE_QEMU_VERSION+vlkn$VLKN_PACKAGE_REVISION" --distribution trixie \
    "Add the vlkn Vulkan renderer to vmware-svga (vlkn4svga3d $(git -C /src describe --always --dirty 2>/dev/null || echo unknown))."

# 4. The normal Proxmox package build.
make deb DEB_BUILD_OPTIONS="parallel=$BUILD_JOBS nocheck"

# 5. Check the binary really has the option before publishing it.
deb=$(ls pve-qemu-kvm_*+vlkn*_amd64.deb)
rm -rf "$work/check" && dpkg-deb -x "$deb" "$work/check"
"$work/check/usr/bin/qemu-system-x86_64" -device vmware-svga,help | grep -q 'vlkn=' || {
    echo 'built QEMU has no vlkn option' >&2; exit 1; }

cp "$deb" /out/
chown "$HOST_UID:$HOST_GID" /out/*.deb
echo "built /out/$deb"
