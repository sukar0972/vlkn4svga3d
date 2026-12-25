# Proxmox VE package

vlkn4svga3d ships on Proxmox VE as a rebuilt `pve-qemu-kvm`: Proxmox's own QEMU
package with one extra patch that adds the `vlkn` option to the VMware SVGA
device. Everything else is Proxmox's build, unchanged. A VM only uses the
renderer when its config turns it on; every other VM runs exactly as with the
stock package.

## Requirements

- Proxmox VE 9 (Debian trixie), on the `pve-qemu-kvm` release listed in
  `versions.env`.
- A host GPU with a working Vulkan driver (`vulkaninfo --summary` should list
  it). Mesa's drivers come in `mesa-vulkan-drivers`; NVIDIA needs its own
  driver. Tested on Intel (i915/ANV). Newer Mesa can be faster: on an HD 630
  without a connected guest display, glmark2 scored 923 with Proxmox 9.1's
  Mesa 25.0.7 and 1010 with Mesa 26.2.4, with identical Piglit results.
- Guests: Linux with the in-kernel `vmwgfx` driver and Mesa's SVGA driver,
  which most distributions already include. Nothing is installed in the guest.

## Install

```sh
apt install ./pve-qemu-kvm_10.1.2-4+vlkn1_amd64.deb mesa-vulkan-drivers
apt-mark hold pve-qemu-kvm
```

The hold stops a Proxmox update from replacing it with the stock package before
a matching vlkn build exists. Running VMs keep the QEMU they started with; the
new one is used when a VM next starts.

## Enable for a VM

```sh
qm set <vmid> --vga vmware,memory=128 --args '-global vmware-svga.vlkn=on'
```

Then stop and start the VM (a reboot inside the guest is not enough). Remove
the `args` line, or the whole option, to turn it off again.

This uses the newer VGPU10 protocol, which gives Linux guests OpenGL 3.3. If a
guest has problems, switch it to the older VGPU9 protocol (OpenGL 2.1):

```sh
qm set <vmid> --args '-global vmware-svga.vlkn=on -global vmware-svga.vlkn-dx=off'
```

## Guest notes

- Use Xorg's built-in `modesetting` driver on Ubuntu 26.04. Its
  `xserver-xorg-video-vmware` package is built without 3D support, and
  installing it makes the desktop fall back to software rendering.
- Leave the `DirectPresents` option of the Xorg `vmware` driver at its default.
  Turning it on makes the pointer leave trails.
- With `vlkn-dx=off`, Ubuntu 26.04 does not draw the mouse pointer: its kernel
  driver has no cursor support for the older protocol. Set
  `Option "SWcursor" "true"` for the `modesetting` driver in `xorg.conf`.

## Update

Install the vlkn build for the new Proxmox release, then lift and re-apply the
hold:

```sh
apt-mark unhold pve-qemu-kvm
apt install ./pve-qemu-kvm_<new version>+vlkn<N>_amd64.deb
apt-mark hold pve-qemu-kvm
```

## Uninstall

```sh
apt-mark unhold pve-qemu-kvm
apt install --reinstall --allow-downgrades pve-qemu-kvm=<stock version>
```

Remove `-global vmware-svga.vlkn=on` from any VM first; stock QEMU rejects the
option and the VM would not start.

## Limits

- Live migration and snapshots that include RAM are blocked for VMs with
  `vlkn=on`, because renderer state is not saved. Disk-only backups work.
- If the host GPU resets, the VM must be restarted.

## Building

```sh
packaging/proxmox/build.sh OUTDIR
```

Needs Docker. It builds the renderer, fetches the Proxmox QEMU source at the
commit in `versions.env`, adds `integrations/qemu/qemu-<version>.patch` as a
quilt patch, runs Proxmox's normal package build and checks that the result
accepts `vlkn=`. A full build takes about an hour on 4 cores.

To follow a new Proxmox release: update `versions.env`, port the QEMU patch if
it no longer applies, rebuild, and run the Piglit accuracy replay before
publishing.
