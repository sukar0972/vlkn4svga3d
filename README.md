<p align="center">
  <img src="assets/logo.jpg" alt="vlkn4svga3d logo" width="720">
</p>

# vlkn4svga3d

An experimental Vulkan renderer for VMware SVGA3D, with a standalone C API and QEMU integration.

The project translates the VMware SVGA device's graphics commands and shaders into Vulkan: the newer DirectX 10-style protocol (VGPU10, `vlkn-dx`) by default, and the older Direct3D 9-style one (VGPU9). Virtual machines render through the host's Vulkan driver.

Support is incomplete and guest compatibility varies. Linux guests get OpenGL 3.3 with `vlkn-dx=on` and OpenGL 2.1 with `vlkn-dx=off`.

## Performance

| Renderer | glmark2 score¹ | Relative score |
| --- | ---: | --- |
| **vlkn4svga3d**, `vlkn-dx=on` (default) | **745** | ████████████████████ |
| **vlkn4svga3d**, `vlkn-dx=off` | **368** | ██████████ |
| Mesa llvmpipe | 276 | ███████ |

**Specs:** Intel Core i5-7500T · Intel HD Graphics 630 at default clocks · Proxmox VE 9.1 (Mesa 25.0.7) · Debian 12 guest · 2 vCPUs · 800×600.

¹ Measured on a connected 1280×800 desktop on 25 December 2026, at one second per scene. Other load on the host can lower a run by 10–15%. Terrain is unsupported with `vlkn-dx=off`. The scores of 923 and 1010 published for v0.1.0 were measured while the guest had no connected display, so they left out the cost of showing each frame.

**Accuracy** (Piglit focused selection, 146 cases): **137 pass / 5 fail / 4 skip** with the guest's stock Mesa 22.3.6. Four of those failures come from stock Mesa's VGPU9 driver and cannot be fixed on the host: constant-alpha blending, separate front/back stencil state, RGB12/RGB16 destination alpha, and flipped D24S8 blits. The optional [guest Mesa patch](tools/mesa-guest/README.md) passes them, giving 141 / 1 / 4. The remaining failure is a Piglit error-code expectation, and the skips need OpenGL 3.0 / GLSL 1.30 or vertex-shader textures, which Mesa's VGPU9 driver does not expose.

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
renderer on per VM. See the [Proxmox package guide](packaging/proxmox/README.md).

## Use with QEMU

The [QEMU integration guide](integrations/qemu/README.md) explains how to build the patched QEMU 9.2.0 device. Enable the renderer with:

```sh
-device vmware-svga,vlkn=on
```

Add `vlkn-dx=off` to use the older VGPU9 protocol if a guest has problems.

This requires the project's QEMU patch. Migration and snapshots are unsupported.

## Test

```sh
make test-fast   # Mock, oracle and Python checks
make test-visual # DX pixel readback and verified rendering
make test-gpu    # Full host harness with synchronization validation
make test-performance  # Five-run host timing report
make test-vm-local     # Diskless KVM guest after setup in docs/testing.md
make acceptance  # Broader suite, including Vulkan rendering
```

Vulkan tests require a working driver and validation layers. See the [testing guide](docs/testing.md) for dependencies and individual suites.

## License

GPL-2.0-or-later, with third-party notices. See [LICENSE.md](LICENSE.md) and [COPYING](COPYING).
