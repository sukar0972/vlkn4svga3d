#!/usr/bin/env bash
# Build a diskless x86-64 guest with a local kernel and matching vmwgfx modules.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=$(realpath -m "${1:?output directory required}")
release=${KERNEL_RELEASE:-$(uname -r)}
mkdir -p "$out"
work=$(mktemp -d "$out/build.XXXXXXXX")
cleanup() {
    if [[ -s "$work/cid" ]]; then podman rm -f "$(cat "$work/cid")" >/dev/null; fi
    rm -rf "$work"
}
trap cleanup EXIT
cp "/boot/vmlinuz-$release" "$out/vmlinuz"
mkdir -p "$work/root/modules"
modprobe -S "$release" --show-depends vmwgfx >"$work/deps"
i=0
while read -r action path rest; do
    [[ "$action" == insmod ]] || continue
    i=$((i+1))
    target=$(printf "%s/root/modules/%04d.ko" "$work" "$i")
    case "$path" in
        *.xz) xzcat "$path" >"$target" ;;
        *.zst) zstdcat "$path" >"$target" ;;
        *.gz) zcat "$path" >"$target" ;;
        *.ko) cp "$path" "$target" ;;
        *) echo "Unsupported module $path" >&2; exit 1 ;;
    esac
done <"$work/deps"
podman run --cidfile "$work/cid" docker.io/library/ubuntu:24.04 sh -ec '
    apt-get update
    DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        xserver-xorg-core mesa-utils glmark2 libgl1-mesa-dri busybox-static \
        x11-xserver-utils libwebkit2gtk-4.1-0 gir1.2-webkit2-4.1 python3-gi fonts-dejavu-core dbus-daemon dbus-bin extremetuxracer neverball openbox xterm xdotool xfonts-base libwaffle-1-0 libglu1-mesa
    apt-get download piglit
    dpkg-deb -x piglit*.deb /pkg
    p=/pkg/usr/lib/x86_64-linux-gnu/piglit
    mkdir /piglit
    cp -a "$p"/lib/libpiglitutil.so* "$p"/lib/libpiglitutil_gl.so* /piglit/
    for test in depthfunc depthrange-clear fbo-copyteximage-simple fbo-depth fbo-drawbuffers depth-level-clamp blendminmax blendsquare fbo-blit-d24s8 fbo-clearmipmap stencil-drawpixels texsubimage; do
        cp "$p/bin/$test" /piglit/
    done
    rm -rf /pkg piglit*.deb
    # Noble release Mesa control for the VGPU9 shader regression in 25.2.8.
    apt-get download libgl1-mesa-dri=24.0.5-1ubuntu1 libglx-mesa0=24.0.5-1ubuntu1 \
        libegl-mesa0=24.0.5-1ubuntu1 libgbm1=24.0.5-1ubuntu1 libglapi-mesa=24.0.5-1ubuntu1 \
        libllvm17t64 libdrm-radeon1 libdrm-nouveau2 libwayland-server0 libxcb-dri2-0
    for deb in *.deb; do dpkg-deb -x "$deb" /legacy; done
    rm -rf ./*.deb /var/lib/apt/lists/*
    apt-get clean
'
podman export "$(cat "$work/cid")" | tar -xf - --no-same-owner -C "$work/root"
mkdir -p "$work/legacy/opt"
mv "$work/root/legacy" "$work/legacy/opt/vgpu9"
install -m755 "$here/../../../tools/mesa-guest/vgpu9-run" "$work/legacy/vgpu9-run"
install -m755 "$here/init" "$work/root/init"
install -m644 "$here/webgl.py" "$work/root/webgl.py"
cc -Wall -O2 "$here/triangle.c" -o "$work/root/triangle" -lX11 -lGL
cd "$work/root"
find . -print0 | cpio --null -o -H newc --owner=0:0 | zstd -T4 -1 -f -o "$out/guest.zst"
cd "$work/legacy"
find . -print0 | cpio --null -o -H newc --owner=0:0 | zstd -T4 -1 -o "$work/overlay.zst"
cat "$out/guest.zst" "$work/overlay.zst" >"$out/legacy.zst"
