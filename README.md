<p align="center">
  <img src="assets/logo.jpg" alt="vlkn4svga3d logo" width="720">
</p>

# vlkn4svga3d

An experimental Vulkan renderer for VMware SVGA3D, with a standalone C API and QEMU integration. It gives Linux virtual machines OpenGL 3.3 through the host's Vulkan driver, using the VMware graphics drivers most distributions already include.

![Same VM and scene side by side: vlkn4svga3d runs smoothly while software rendering stutters](assets/demo.gif)

*glmark2 in the same VM, in real time: vlkn4svga3d on the left, Mesa's llvmpipe software renderer on the right. RTX 3090 host.*

## How it works

![Guest OpenGL calls become SVGA3D commands, which this project decodes and translates to Vulkan on the host](docs/architecture.svg)

The guest can use either of two VMware protocols:

| Protocol | Setting | Guest OpenGL | Shader translation |
| --- | --- | --- | --- |
| VGPU10 (DirectX 10 style) | `vlkn-dx=on`, the default | 3.3 | Adapted copy of [DXVK's](https://github.com/doitsujin/dxvk) DXBC compiler |
| VGPU9 (Direct3D 9 style) | `vlkn-dx=off` | 2.1 | This project's own translator |

If the host's Vulkan device lacks a feature VGPU10 needs, QEMU prints a warning and uses VGPU9.

## Status

Support is incomplete and guest compatibility varies.

| Area | State |
| --- | --- |
| Debian 12, Ubuntu 24.04 and Ubuntu 26.04 guests | OpenGL 3.3 with the distribution's own Mesa |
| Ubuntu 26.04 with `vlkn-dx=off` | No mouse pointer without a [guest setting](packaging/proxmox/README.md#guest-notes) |
| Neverball, Extreme Tux Racer | Playable in short automated tests on Ubuntu 24.04 |
| WebGL in WebKitGTK | Displays correctly, but `readPixels` fails |
| Windows guests | No 3D. Windows 7 boots to the desktop |
| Multisampling (MSAA) | Unsupported |
| Live migration and RAM snapshots | Unsupported |
| Host GPUs | Tested on Intel HD 630 and UHD 730, and NVIDIA RTX 3090. AMD is untested |

## Performance

The baseline is **Mesa llvmpipe running inside the same guest**: the CPU renderer Linux falls back to when a VM has no 3D acceleration. It is not another GPU renderer. The speedup depends on the host.

| Host GPU | vlkn4svga3d | llvmpipe | Speedup | Rounds |
| --- | ---: | ---: | ---: | ---: |
| NVIDIA GeForce RTX 3090 | **3741** | 416 | 9.0× | 3 |
| Intel UHD Graphics 730 | **2602** | 384 | 6.8× | 3 |

glmark2 2023.01 scores (medians) from 26 December 2026: Core i5-12400, 2 vCPUs, Ubuntu 24.04 guest with Mesa 25.2.8, 800×600, one second per scene, vblank and Vulkan validation off.

To reproduce them, follow the [one-time guest setup](docs/testing.md#local-linux-guest-on-kvm), then run:

```sh
make benchmark-vm
```

It boots a diskless guest under KVM, runs every scene with both renderers in alternating order, and saves per-scene results.

**Older hardware.** On a Core i5-7500T with Intel HD Graphics 630 (Proxmox VE 9.1, Debian 12 guest, 2 vCPUs, 800×600), glmark2 scored **745** with VGPU10, **368** with VGPU9 and 276 with llvmpipe on 25 December 2026. VGPU9 skips the terrain scene, which it does not support. An Ubuntu 26.04 guest on the same host, with desktop compositing on, scored only 283 with VGPU10. These are different hosts and guests, so do not compare these scores with the table above. The 923 and 1010 published for v0.1.0 left out the cost of showing each frame, because the guest had no connected display.

## Accuracy

- **VGPU10 (default):** 135 pass, 5 fail and 8 skip in a selection of 148 Piglit cases, on an Ubuntu 24.04 guest with stock Mesa 25.2.8. An RTX 3090 and an Intel UHD 730 host gave the same results. Guest llvmpipe got 139 / 1 / 8 with the same skips. The failures are two edge-flag cases, two-sided stencil, a flipped depth/stencil copy and a depth/stencil texture copy. See the [full results](docs/piglit-vgpu10-20261226.md).
- **VGPU9:** 137 pass, 5 fail and 4 skip in a selection of 146 Piglit cases, with Debian 12's stock Mesa 22.3.6 on the HD 630 host. Four failures come from Mesa's VGPU9 driver and cannot be fixed on the host. The optional [guest Mesa patch](tools/mesa-guest/README.md) fixes them, giving 141 / 1 / 4.

The two totals use different Piglit versions and guests, so do not compare them directly. These are selected cases, not a full OpenGL conformance run. `make test-visual` separately compares rendered pixels with expected values on the host GPU.

## Build

Requires a C++17 compiler, GNU Make, and a Vulkan driver. Vulkan headers are bundled.

On Debian or Ubuntu:

```sh
sudo apt install build-essential libvulkan1 mesa-vulkan-drivers
make -j4 all
```

`make` builds the core and QEMU adapter libraries. Use `make build-tests` for
the test binaries, or `make oracle` for the VirtualBox reference tool. The
checked-in reference header does not require rebuilding the oracle.

The mock Vulkan backend is compiled separately and remains available through
the public `forceMock` configuration. The simulated guest driver lives in
`tests/support` and is not installed.

## Use as a library

Install the library and public headers:

```sh
sudo make install PREFIX=/usr/local
```

Build and run the [C example](examples/embed.c):

```sh
cc examples/embed.c $(pkg-config --cflags --libs svga3-vlkn) -o embed
./embed
```

The API is declared in [include/svga3_vlkn.h](include/svga3_vlkn.h). Initialize a configuration with `svga3_vlkn_config_init()`, then create a device with `svga3_vlkn_device_create_ex()`.

## Install on Proxmox VE

Proxmox VE 9 hosts can install a rebuilt `pve-qemu-kvm` package from the
[releases](https://github.com/sukar0972/vlkn4svga3d/releases) and turn the
renderer on per VM. The current package, v0.1.0, is a pre-release that only has
VGPU9 (OpenGL 2.1). For VGPU10, build the package from this repository. See the
[Proxmox package guide](packaging/proxmox/README.md).

## Use with QEMU

The [QEMU integration guide](integrations/qemu/README.md) explains how to build the patched QEMU 9.2.0 device. A patch for QEMU 10.1.2 is used by the Proxmox package. Enable the renderer with:

```sh
-device vmware-svga,vlkn=on
```

Add `vlkn-dx=off` to use the older VGPU9 protocol if a guest has problems.

This requires the project's QEMU patch, which is not part of upstream QEMU.

## Test

```sh
make test-fast         # Mock, oracle and Python checks
make test-visual       # Rendered pixels against expected values
make test-gpu          # Full host harness with synchronization validation
make acceptance        # Broader suite, including Vulkan rendering
make test-performance  # Five-run host timing report
make test-vm-local     # Diskless KVM guest, after the setup in docs/testing.md
make benchmark-vm      # glmark2 against llvmpipe in that guest
```

Vulkan tests require a working driver and validation layers. See the [testing guide](docs/testing.md) for dependencies and individual suites.

## License

GPL-2.0-or-later, with third-party notices. See [LICENSE.md](LICENSE.md) and [COPYING](COPYING).
