<p align="center">
  <img src="assets/logo.jpg" alt="vlkn4svga3d logo" width="720">
</p>

# vlkn4svga3d

An experimental Vulkan renderer for QEMU's VMware SVGA3D graphics device. It gives Linux virtual machines OpenGL 3.3 through the host GPU, using the VMware drivers most distributions already include.

![Same VM and scene side by side: vlkn4svga3d runs smoothly while software rendering stutters](assets/demo.gif)

*The same VM in real time on an RTX 3090 host: vlkn4svga3d on the left, software rendering on the right.*

## Results

| Host GPU | vlkn4svga3d | Software (llvmpipe) | Speedup |
| --- | ---: | ---: | ---: |
| NVIDIA GeForce RTX 3090 | **3741** | 416 | 9.0× |
| Intel UHD Graphics 730 | **2602** | 384 | 6.8× |
| Intel HD Graphics 630 | **748** | 201 | 3.7× |

glmark2 scores in the same guest at 800×600. In a selection of 148 Piglit OpenGL tests, 135 pass, 5 fail and 8 skip. Run `make benchmark-vm` to reproduce the scores after the [guest setup](docs/testing.md#local-linux-guest-on-kvm). See [benchmarks and accuracy](docs/benchmarks.md) for conditions, older hardware and failures.

## How it works

![Guest OpenGL calls become SVGA3D commands, which this project decodes and translates to Vulkan on the host](docs/architecture.svg)

By default, guests use VMware's VGPU10 protocol, with shaders compiled by an adapted copy of [DXVK's](https://github.com/doitsujin/dxvk) DXBC compiler. `vlkn-dx=off` selects the older VGPU9 protocol (OpenGL 2.1), which uses this project's own shader translator.

## Limits

- Guest compatibility varies. Debian 12, Ubuntu 24.04 and Ubuntu 26.04 have been tested.
- Windows guests have no 3D.
- MSAA, live migration and RAM snapshots are unsupported.
- AMD host GPUs are untested.

## Install

**Proxmox VE 9:** install the package from the [releases](https://github.com/sukar0972/vlkn4svga3d/releases), then follow the [Proxmox guide](packaging/proxmox/README.md). The current v0.1.0 pre-release only has VGPU9 (OpenGL 2.1). For OpenGL 3.3, build the package from this repository.

**QEMU:** build the patched QEMU 9.2.0 with the [integration guide](integrations/qemu/README.md), then enable the renderer:

```sh
-device vmware-svga,vlkn=on
```

**Library:** you need a C++17 compiler, GNU Make and a Vulkan driver. Vulkan headers are bundled.

```sh
make -j4 all
sudo make install PREFIX=/usr/local
cc examples/embed.c $(pkg-config --cflags --libs svga3-vlkn) -o embed
```

The C API is in [include/svga3_vlkn.h](include/svga3_vlkn.h).

## Test

```sh
make test-fast    # No GPU needed
make test-visual  # Rendered pixels against expected values
make acceptance   # Broader suite, including Vulkan rendering
```

The [testing guide](docs/testing.md) covers dependencies, VM tests and the other suites.

## License

GPL-2.0-or-later, with third-party notices. See [LICENSE.md](LICENSE.md) and [COPYING](COPYING).
