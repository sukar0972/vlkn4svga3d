#!/usr/bin/env bash
# Build a private SVGA-only Mesa stack for the Ubuntu x86-64 test VM.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=$(realpath "${1:?guest directory required}")
test -s "$out/guest.zst"
work=$(mktemp -d "$out/mesa.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
cd "$work"
curl -fL --max-time 120 https://archive.mesa3d.org/mesa-25.2.8.tar.xz -o mesa.tar.xz
echo '097842f3e49d996868b38688db87b006f7d4541e93ce86d2f341d8b3e7be7c93  mesa.tar.xz' | sha256sum -c -
tar -xJf mesa.tar.xz
patch -d mesa-25.2.8 -p1 <"$here/../../../patches/mesa-25.2.8-depth-copy.patch"
podman run --rm -v "$work:/work:Z" docker.io/library/ubuntu:24.04 sh -ec '
    export DEBIAN_FRONTEND=noninteractive
    apt-get update -qq
    apt-get install -y --no-install-recommends build-essential python3-mako python3-yaml \
        python3-ply python3-packaging python3-pip ca-certificates ninja-build pkg-config \
        libdrm-dev libexpat1-dev zlib1g-dev libzstd-dev libx11-xcb-dev libxcb-dri3-dev \
        libxcb-present-dev libxcb-sync-dev libxcb-xfixes0-dev libxshmfence-dev libxext-dev \
        libxfixes-dev libxrandr-dev bison flex libxcb-glx0-dev libxcb-shm0-dev \
        libxxf86vm-dev libxcb-dri2-0-dev libglvnd-dev
    python3 -m pip install --target=/work/python meson==1.13.1
    export PYTHONPATH=/work/python
    cd /work/mesa-25.2.8
    python3 -m mesonbuild.mesonmain setup b -Doptimization=1 -Ddebug=false \
        -Dgallium-drivers=svga -Dvulkan-drivers=[] -Dplatforms=x11 -Degl=enabled \
        -Dgbm=enabled -Dglx=dri -Dglvnd=true -Dllvm=disabled -Dgallium-va=disabled \
        -Dvideo-codecs=[] -Dprefix=/opt/mesa
    DESTDIR=/work/install ninja -j8 -C b install
'
cd install
find opt -print0 | cpio --null -o -H newc --owner=0:0 | zstd -1 >"$work/driver.zst"
cat "$out/guest.zst" "$work/driver.zst" >"$work/depth-copy.zst"
mv "$work/depth-copy.zst" "$out/depth-copy.zst"
