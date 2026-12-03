<p align="center">
  <img src="assets/logo.jpg" alt="vlkn4svga3d logo" width="720">
</p>

# vlkn4svga3d

An experimental Vulkan renderer for VMware SVGA3D, with a standalone C API and QEMU integration.

The project translates legacy Direct3D 9-style graphics commands and shaders into Vulkan, allowing virtual machines using the VMware SVGA device to render through a host Vulkan driver.

Support is incomplete. DirectX 10/11 rendering is unsupported, and guest compatibility varies.

## Performance

| Renderer | glmark2 score¹ | Relative score |
| --- | ---: | --- |
| **vlkn4svga3d** (host Mesa 26.2.4) | **1010** | ████████████████████ |
| **vlkn4svga3d** (Proxmox 9.1 Mesa 25.0.7) | **923** | ██████████████████ |
| Mesa llvmpipe | 193 | ████ |

**Specs:** Intel Core i5-7500T · Intel HD Graphics 630 at default clocks · Proxmox VE 9.1 with the v0.1.0 package · Debian 12 guest · 2 vCPUs · 800×600.

¹ vlkn4svga3d scores are from v0.1.0; repeated runs vary by about 1%. Terrain is unsupported by vlkn4svga3d.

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

This requires the project's QEMU patch. Migration and snapshots are unsupported.

## Test

```sh
make test        # Basic checks using the mock backend
make acceptance  # Broader suite, including Vulkan rendering
```

Vulkan tests require a working driver and validation layers. See the [testing guide](docs/testing.md) for dependencies and individual suites.

## License

GPL-2.0-or-later, with third-party notices. See [LICENSE.md](LICENSE.md) and [COPYING](COPYING).
