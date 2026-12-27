# Benchmarks and accuracy

The baseline is Mesa llvmpipe running inside the same guest: the CPU renderer
Linux falls back to when a VM has no 3D acceleration. It is not another GPU
renderer. To reproduce the first table, see
[Benchmark against software rendering](testing.md#benchmark-against-software-rendering).

## glmark2, 26 December 2026

| Host GPU | vlkn4svga3d | llvmpipe | Speedup |
| --- | ---: | ---: | ---: |
| NVIDIA GeForce RTX 3090 | 3741 | 416 | 9.0× |
| Intel UHD Graphics 730 | 2602 | 384 | 6.8× |

Medians of three rounds with glmark2 2023.01: Core i5-12400, 2 vCPUs, Ubuntu
24.04 guest with Mesa 25.2.8, 800×600, one second per scene, vblank and Vulkan
validation off.

## glmark2 on HD Graphics 630, 27 December 2026

| Renderer | Round 1 | Round 2 | Round 3 | Median |
| --- | ---: | ---: | ---: | ---: |
| vlkn4svga3d, VGPU10 | 742 | 748 | 749 | **748** |
| Mesa llvmpipe | 201 | 201 | 206 | 201 |

Commit `72decd3`, Core i5-7500T, Proxmox VE 9.1 (kernel 6.17.2-2-pve, host Mesa
25.0.7), 2 vCPUs, Ubuntu 24.04 guest with Mesa 25.2.8 and kernel 6.8.0-147,
glmark2 2023.01, 800×600, one second per scene, vblank and Vulkan validation
off. QEMU and the guest image were built in containers on another machine, and
the benchmark mode of `integrations/qemu/linux-smoke/run.py` ran on the host.

## glmark2 on older hardware, 25 December 2026

| Renderer | Score |
| --- | ---: |
| VGPU10 (`vlkn-dx=on`) | 745 |
| VGPU9 (`vlkn-dx=off`) | 368 |
| Mesa llvmpipe | 276 |

Intel HD Graphics 630, Core i5-7500T, Proxmox VE 9.1, Debian 12 guest, 2 vCPUs,
800×600. VGPU9 skips the unsupported terrain scene. Ubuntu 26.04 with desktop
compositing scored 283 on VGPU10.

Not comparable with the table above, or with the 923 and 1010 published for
v0.1.0, which were measured without a connected display.

## Piglit

| Protocol | Guest | Pass | Fail | Skip |
| --- | --- | ---: | ---: | ---: |
| VGPU10 | Ubuntu 24.04, stock Mesa 25.2.8 | 135 | 5 | 8 |
| VGPU9 | Debian 12, stock Mesa 22.3.6 | 137 | 5 | 4 |
| VGPU9 | Debian 12, [patched Mesa](../tools/mesa-guest/README.md) | 141 | 1 | 4 |

These are selected cases, not a full OpenGL conformance run. The two guests use
different Piglit versions, so do not compare their totals directly.

**VGPU10:** RTX 3090, UHD 730 and HD 630 hosts gave the same totals. Guest llvmpipe
got 139 / 1 / 8 with the same skips. See the
[full results](piglit-vgpu10-20261226.md).

**VGPU9:** four of the stock failures come from Mesa's VGPU9 driver and cannot be
fixed on the host: constant-alpha blending, separate front/back stencil state,
RGB12/RGB16 destination alpha, and flipped D24S8 blits. The fifth is a Piglit
error-code expectation. The skips need OpenGL 3.0 / GLSL 1.30 or vertex-shader
textures, which Mesa's VGPU9 driver does not expose.
