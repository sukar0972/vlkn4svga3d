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

## glmark2 on older hardware, 25 December 2026

| Renderer | Score |
| --- | ---: |
| VGPU10 (`vlkn-dx=on`) | 745 |
| VGPU9 (`vlkn-dx=off`) | 368 |
| Mesa llvmpipe | 276 |

Core i5-7500T with Intel HD Graphics 630, Proxmox VE 9.1 (Mesa 25.0.7), Debian
12 guest, 2 vCPUs, 800×600, one second per scene. Other load on the host can
lower a run by 10–15%. VGPU9 skips the terrain scene, which it does not support.
An Ubuntu 26.04 guest on the same host, with desktop compositing on, scored 283
with VGPU10.

Do not compare these scores with the first table: the host and guest differ.
The 923 and 1010 published for v0.1.0 left out the cost of showing each frame,
because the guest had no connected display.

## Piglit

| Protocol | Guest | Pass | Fail | Skip |
| --- | --- | ---: | ---: | ---: |
| VGPU10 | Ubuntu 24.04, stock Mesa 25.2.8 | 135 | 5 | 8 |
| VGPU9 | Debian 12, stock Mesa 22.3.6 | 137 | 5 | 4 |
| VGPU9 | Debian 12, [patched Mesa](../tools/mesa-guest/README.md) | 141 | 1 | 4 |

These are selected cases, not a full OpenGL conformance run. The two guests use
different Piglit versions, so do not compare their totals directly.

**VGPU10:** an RTX 3090 and a UHD 730 host gave the same results. Guest llvmpipe
got 139 / 1 / 8 with the same skips. See the
[full results](piglit-vgpu10-20261226.md).

**VGPU9:** four of the stock failures come from Mesa's VGPU9 driver and cannot be
fixed on the host: constant-alpha blending, separate front/back stencil state,
RGB12/RGB16 destination alpha, and flipped D24S8 blits. The fifth is a Piglit
error-code expectation. The skips need OpenGL 3.0 / GLSL 1.30 or vertex-shader
textures, which Mesa's VGPU9 driver does not expose.
