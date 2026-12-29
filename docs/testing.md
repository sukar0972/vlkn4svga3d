# Testing

Run these commands from the repository root.

## Regression workflow

Run `make test-fast` for Python and basic C++ checks. Use `make test-visual`
for the selected Vulkan driver. With no explicit selection it prefers
`HARNESS_ICD`, then a local lavapipe ICD when available. Set `VK_ICD_FILENAMES`
to a single native ICD JSON to avoid unrelated driver initialization warnings.
The DX test checks every pixel after normalized and unsigned integer clears,
including a second clear and preservation of a separate target. A mismatch saves actual,
expected and magenta difference images under `artifacts/dx-pixels/` in PAM format.
DX shader
draws and guest display output still need separate coverage.

`make test-gpu` defaults to lavapipe. Set `HARNESS_ICD` to a hardware ICD
to change it. `make test-soak SOAK_ITERATIONS=10` repeats the same suites
in fresh processes. Logs are under `.harness-loop/`. Install spirv-tools
and Vulkan validation layers first.

Run `make test-performance` on an idle host. Open the printed HTML report
and retain its adjacent summary.json. Repeat with
`make test-performance BASELINE=/absolute/path/to/summary.json`.
The comparison fails above a 15% increase in any five-run median. This is
a starting threshold for local investigation. Match system load, GPU clocks
and power settings manually. The report checks host, device, driver, validation
mode and iteration count. These timings measure CPU framebuffer presentation
and repeated shader definitions, not guest FPS or DX draw throughput.

For the [disposable guest gate](pr-graphics-gate.md), run
`make test-vm VM_BASE=/path/to/base-checkout GUEST_HOOK=/path/to/provisioned-hook`.
The gate compares Piglit and glmark2 against the current checkout and retains
evidence in artifacts/vm-*/. Verify the guest mode in your lab before attributing
results to DX. `make test-all` with those variables runs fast, GPU, performance,
soak and VM stages in order. Missing guest configuration fails the VM stage.

## Tests

Basic reference and mock-engine checks:

```sh
make test
```

These checks do not prove correct GPU rendering. Run the broader suite separately:

```sh
vulkaninfo --summary
make acceptance
```

The acceptance runner stops on the first failure and writes evidence under `artifacts/`. Missing Vulkan drivers or validation layers may prevent these tests from running. Read the actual logs; successful assertions do not establish full protocol coverage.

Required packages for `make acceptance` (Debian/Ubuntu names; other distros equivalent):
- a Vulkan ICD — e.g. `mesa-vulkan-drivers` (provides lavapipe for headless runs) plus `libvulkan1`
- `vulkan-validationlayers` — needed by the suites that enable `VK_LAYER_KHRONOS_validation`
- `spirv-tools` — required by acceptance and the full harness; individual shader-translation targets can run without it but report skipped validation checks
- `vulkan-tools` — optional; provides `vulkaninfo` for the pre-flight check above

Individual targets:

| Command | Purpose |
| --- | --- |
| `make test-oracle` | VirtualBox reference implementation with mock D3D9 |
| `make test-vlkn` | Mock engine checks |
| `make test-real-vulkan` | Driver and validation checks |
| `make test-shader-translation` | Shader translation checks |
| `make test-shader` | Shader execution checks |
| `make test-guest-mem` | Guest-memory handling |
| `make test-verified-rendering` | Rendering comparisons |
| `make test-presentation` | Framebuffer presentation |
| `make test-qemu` | Host-side device integration harness |

**`test-qemu` does not boot an actual QEMU guest.** Passing it is not proof of working Linux, Windows, or QNX graphics. Test names and success banners inherited from development should not be read as completeness claims.

## Unsupported capabilities

The core and lab preload report zero for MSAA, alpha-to-coverage, supersampling,
fixed-function vertex blending, vertex texture sampling and gradient sampling.
Multisample surfaces, non-disabled vertex blend state, VS texture instructions
and instancing divisors are rejected. Unknown and unmapped surface formats,
including packed/planar YUV, fail definition instead of being replaced with BGRA.
Stencil clears are ignored on attachments with no stencil aspect.
LUMINANCE8_ALPHA8 render targets store L in native R and A in native G for
clears, guest and built-in fixed-function shader output, and write masks.
They are advertised with `SVGA3DFORMAT_OP_NOALPHABLEND` because one Vulkan
color factor cannot blend the two channels with separate D3D color and alpha
factors.

## Depth bias

`DEPTHBIAS` supplies a normalized offset on D16 and D24 UNORM attachments;
`SLOPESCALEDEPTHBIAS` supplies the slope factor. Both values are recorded for
each draw. NaN and infinity are rejected without changing the stored state.
Draws reject constant offsets whose Vulkan conversion overflows and nonzero
normalized offsets on floating-point depth attachments. Bias does not prevent
color rendering when no depth attachment is bound.

The buffer-ordering suite checks stored depth, coplanar pixels, queued draws
with different offsets, both slope-factor signs, and invalid inputs with Vulkan
validation enabled through teardown.

## Gamma, relative constants and points

Texture `TS_GAMMA` and render-target `OUTPUTGAMMA` accept float values 1.0
and 2.2. Gamma 2.2 selects compatible sRGB image views for BGRA/RGBA and
BC1/BC2/BC3 formats; alpha swizzles and mip selection are preserved. Render
passes and descriptors retain the selected view, so changing gamma does not
rewrite a view used by queued draws. Formats without an sRGB twin keep their
native view.

Shader constant sources support `c[a0.component + offset]` in vertex shaders
and `c[aL + offset]` inside vertex/pixel loops. MOVA rounds the address value;
relative loads honor shader DEF constants and return zero for indices outside
c0–c255 without accessing the remaining uniform bank. Malformed extension
tokens and relative destinations are rejected. The translator suite validates
SPIR-V, and buffer-ordering checks rendered values.

The point-size cap is one. Point-size states accept only 1.0, shader PSIZE
outputs clamp to one, and enabling point sprites fails explicitly. The
verified-rendering suite checks one covered sample and unchanged position.
Larger points and sprites remain unsupported.

## Device loss

A Vulkan `VK_ERROR_DEVICE_LOST` result disables the backend for its remaining
lifetime. Later 3D FIFO packets are framed and dropped with limited logging;
2D updates, screen objects and fences continue. Direct 3D API calls return
device-lost, and reset cannot revive the failed Vulkan device. Destroy and
recreate the device to start a fresh backend. Driver allocations are retained
until process exit on loss because submission completion cannot be established.
Other submission errors remain retryable.

`test_fifo_framing` checks loss during submission followed by wrapped 3D,
UPDATE, screen-object and fence packets. `test_atomic_commands` checks loss
during command-buffer begin/end and queue/device waits, with no subsequent
reset, completion-serial advance or submit. `test_preload_fifo` verifies that
the preload path drains fences and still presents 2D after a renderer failure.
These deterministic injections do not establish recovery from a physical GPU
hang; device recreation and guest fault replay remain deferred.

## Query failure policy

Queries require a successfully created Vulkan query pool. BEGIN, END and WAIT
fail when the pool is unavailable; sample counts are never invented. WAIT requires
an ended query. A failed END leaves the query inactive and failed until the next
BEGIN resets the slot. END publishes PENDING, successful WAIT publishes SUCCEEDED,
and failed END/WAIT publishes FAILED when a guest result pointer is provided.
Invalid guest result pointers return an error. `test_query_state`, included in
`make test`, covers this policy and mock Vulkan readiness/stride handling.

DX occlusion queries may be deferred by a host with asynchronous fences. END then
publishes PENDING without waiting for the GPU, and the result is written once its
draws have finished: before the next guest fence is signalled, or from a timer if
no fence follows. A result replaces only PENDING, so it cannot overwrite a query
the guest has restarted. Moving or destroying the destination delivers the result
first. `test_dx_queries`, also in `make test`, covers this. Without deferral, END
still waits.

## Continuous integration

Every push and pull request runs the oracle/mock, preload FIFO/fence, DX,
ICD-free translator (with `spirv-val`), malformed-input, guest-memory,
presentation and host QEMU integration suites. The last three use Mesa lavapipe
with the Vulkan validation layer installed. Any suite failure fails the job.
Shared FIFO framing regressions run in `make test`, including wrapped packets,
unknown commands, semantic errors and failed fences. Core 2D execution implements
UPDATE/UPDATE_VERBOSE notifications, RECT_COPY notifications, GMR2 and fences.
Screen/GMRFB, cursor, annotation, RECT_FILL and FRONT_ROP_FILL commands are
framed and skipped by the core; the lab preload retains its screen/GMRFB and
VRAM rectangle implementations. These execution differences remain intentional.

Real-driver, buffer-ordering, shader-execution and verified-rendering suites
remain available locally through the harness loop. Piglit requires the live VM;
CI checks its reporting logic only.

The [PR graphics gate policy](pr-graphics-gate.md) defines queue admission,
latest-revision replacement, one-job Oracle scheduling, correctness before
performance, result validity, retries and activation requirements. Its status
table distinguishes implemented draft behavior from pending queue features.
The draft compares the exact base and candidate with focused Piglit and matched
glmark2; no GitHub runner or required graphics check is activated. The ordinary
CI job tests gate failures and cleanup ownership locally; those tests do not
establish guest graphics results. Smoke results cannot satisfy the full gate.

## Performance changes and correctness contracts

The goal is higher end-to-end throughput with unchanged guest-visible accuracy.
Tests should assert pixel values, command ordering, memory visibility at completion,
error behavior, and preservation of untouched regions. They should not require a
particular number of copies, queue submissions, GPU waits, or notification calls.
Microbenchmarks and profiles explain costs; glmark2 measures the complete path.
An isolated microbenchmark improvement does not establish an FPS improvement.

The presentation harness observes its registered CPU framebuffer after an explicit
`svga3_vlkn_device_wait_idle` completion point, once per submitted FIFO stream.
It checks that the union of valid display notifications covers the presented
regions, allowing splitting, reordering, and coalescing. Over-notification may
request repainting unchanged pixels; those framebuffer pixels must still be
preserved exactly. Negative controls reject missing coverage and out-of-bounds
notifications. Two overlapping PRESENT commands in one stream verify that the
later write wins and all surrounding pixels remain unchanged.

This test structure does not implement asynchronous presentation or GPU scanout.
The current wait-idle API drains the Vulkan backend; a future presentation queue
must also be drained at the observation boundary before reusing the framebuffer
or callback state. A GPU-backed display adapter will need its own integration
coverage. Guest fence ordering and CPU readback visibility must remain correct
without adding artificial waits to the guest path to make tests pass. Keep the
buffer-ordering regressions, exact copy comparisons, and Piglit expectations;
change an implementation-specific assertion only with equivalent behavioral
coverage. Unsupported skips and unknown validation results are not accuracy
passes, and known upstream expectation mismatches remain recorded separately.

The optional real-Vulkan presentation benchmark covers full 800×600 frames,
64×64 updates, overlapping clips, fully offscreen updates, and identical shader
redefinitions. It verifies every framebuffer pixel after completion and reports
JSON lines with time, transfer bytes, CPU copy calls, submissions, and queue wait
time. Run `make benchmark-presentation BENCHMARK_ITERATIONS=200`; set
`BENCHMARK_VALIDATE=1` for a validation run. Alternate baseline and candidate
executables on the same device for comparisons. These timings are not glmark2
scores or predictions of guest FPS. Performance counters are disabled by default;
`SVGA3_VLKN_PERF_COUNTERS` enables them at backend startup and logs totals on
shutdown. Queue timing covers submission-fence waits, including command-buffer reuse; it excludes explicit device-idle waits.

A full-screen update copies only the pixels that changed since the last one.
Set `SVGA3_VLKN_CHECK_PRESENTS=1` in the QEMU process environment to compare the
whole screen with the presented surface after every such update. This is slow.
The log reports `Partial present check N: 0 stale pixels` now and then, and
`PRESENT MISMATCH` for any difference.

See [the presentation efficiency report](presentation-efficiency-20261005.md)
for the audit, measurement conditions, and accuracy results.

## Piglit guest OpenGL tests

[Piglit](https://piglit.freedesktop.org/) adds external OpenGL correctness tests through the guest's Mesa SVGA driver and the QEMU renderer. Install it **inside the Debian guest** with an existing Xorg session:

```sh
sudo apt install piglit mesa-utils
```

From this repository on the development machine, run:

```sh
make test-piglit PIGLIT_ARGS="--ssh user@guest"
```

The default compares the same focused selection from Piglit's `quick` profile using SVGA3D, then guest CPU rendering via llvmpipe. It covers legacy texture operations, blending, scissor/depth/stencil, framebuffer objects, and selected GLSL 1.10/1.20 execution tests. Tests run serially on display `:0`, with a 60-second per-test timeout and a 30-minute limit per renderer. The runner checks `glxinfo` renderer identity before each run, forces GLX, and clears software-rendering and version overrides. The software choice applies only to the test subprocesses.

The current lab uses `svga3d@10.0.0.144`, display `:0`, in Proxmox VM119 on `10.0.0.200`. QEMU loads the host's `/usr/local/lib/libqemu_svga3d.so`. Piglit belongs in the guest: running it on the Proxmox host would bypass the guest SVGA path. Ensure the intended library is already loaded before testing; the runner does not deploy or restart QEMU. Keep the VM idle for consistent results.

The initial VM runs reproduced Intel GPU hangs while `copyteximage 2d`, `texsubimage`, and framebuffer format tests were executing, followed by Vulkan device loss and stalled tests. The smoke runner schedules copyteximage/texsubimage cases last, preserving them in the test list so earlier cases can finish. `--last REGEX` overrides this ordering. This ordering changes no expected outcomes and does not suppress failing cases. If device loss occurs, stop the accelerated run, retain the logs, and recover before further accelerated testing. Unexecuted cases are not rendering failures or passes.

Other runs:

```sh
# Only the guest SVGA path:
make test-piglit PIGLIT_ARGS="--ssh user@guest --renderer svga"
# Broader upstream profile, including unsupported API features (many expected skips):
make test-piglit PIGLIT_ARGS="--ssh user@guest --suite quick --run-timeout 14400"
# Investigate a particular feature; --include replaces the default selection:
make test-piglit PIGLIT_ARGS="--ssh user@guest --include arb_depth_texture"
# Run directly inside the guest after copying this repository:
make test-piglit
```

Use `--piglit /path/to/piglit` for a built upstream checkout, `--display` for a different X session, and `--exclude` to make a deliberately narrowed run. Exact selection and commands are saved. Debian's package is a dated snapshot; compare runs using the same Piglit version and selection.

Each run creates a new `artifacts/piglit-*` directory with renderer/system identity, package versions, command lines, logs, raw compressed JSON, `summary.json`, and an HTML report under `html/index.html`. The JSON summary counts top-level cases and subtests separately; upstream console totals may differ. SSH runs also retain a temporary guest result directory, printed at startup. Copying evidence back happens even if the runner fails. Inspect raw test output for expected/observed pixels and API errors.

Exit status is nonzero for test failures, crashes, timeouts, warnings, incomplete/missing results, mismatched comparison test lists, or runs without any passing cases. A nonzero Piglit runner exit retains partial evidence and still attempts the software reference. The summary marks interrupted runs as incomplete and planned cases that never started as `notrun`. Skips remain separate from passes. `summary.json` distinguishes SVGA problems, skips, and unverified cases that pass on llvmpipe; skips can reflect differing advertised capabilities. Such differences identify investigation targets, not their cause. This is independent of `make acceptance` and `make harness-loop`; CI checks the result-reporting logic, while guest tests require the live VM. Piglit does not certify VM stability, desktop scanout, or full API conformance.

The [recorded VM119 comparison](piglit-accuracy-20261004.md) documents the corrected guest driver, raw accuracy results, and benchmark conditions. Slow texture probes on a contended VM119 needed `--test-timeout 600`; retain raw timeout results when comparing different limits.

## Harness loop

`make harness-loop` runs the tight build/test loop used for iterative translator and driver work:

```sh
make harness-loop                      # one full build + all suites
make harness-loop HARNESS_ICD=/path/to/icd.json
SPIRV_TOOLS_DIR=/path/to/spirv-tools/build/tools make harness-loop
scripts/harness_loop.sh --iterations 5 # repeat; stops on pass->fail regressions
scripts/harness_loop.sh --fail-fast --skip-build
```

The loop requires a real Vulkan ICD (`HARNESS_ICD`, else a hard failure — never a silent skip), enables `spirv-val` when `SPIRV_TOOLS_DIR` provides it, builds everything, then runs the ICD-free translator and preload FIFO suites followed by all lavapipe-backed suites. Logs and a `results.tsv` are written per iteration under `.harness-loop/`. Iteration stops on the first pass→fail regression between runs.

What each suite proves:

| Suite | Proves |
| --- | --- |
| `test_translator_novulkan` | D3D9→SPIR-V translation without a Vulkan ICD; optional `spirv-val` (prints SKIP, not PASS, when unavailable); SPIR-V value-flow assertions that shader inputs actually reach the declared outputs (not just decorations) |
| `test_preload_fifo` | Actual preload FIFO walker on a synthetic QEMU state, without patching a process: batches exceeding 8192 commands, ring wrap, producer notification races, incomplete packets and final fences |
| `test_preload_fence` | Build-ID allowlist, refusal diagnostics, validation policy and guest-profile gates |
| `test_dx_pixels` | Vulkan DX render-target clears, isolation and DMA readback |
| `test_dx_path` | Literal VMware wire IDs, bounded DX context lifecycle, malformed payloads, reset and legacy-context isolation; no DX rendering |
| `test_buffer_ordering` | Strict Vulkan validation through teardown; queued buffers/constants, compressed FIFO/GMR transfers, sampler retirement, mip/image ordering, depth sampling and shader pixel regressions |
| `test_shader_translation` | Translation plus real Vulkan shader-module creation; malformed/unsupported bytecode rejected; `_SAT` handling |
| `test_real_vulkan` | Real device init and bit-exact buffer upload/download; no mock fallback |
| `test_svga3_vlkn` | Engine/unit suite incl. failure-injection of Vulkan dispatch (flush-error propagation) |
| `test_shader_execution` | Translated shaders execute under real Vulkan |
| `test_guest_memory` | Guest memory, GMR/translation, transfer paths |
| `test_malformed_inputs` | Malformed FIFO/input and resource-accounting rejection |
| `test_verified_rendering` | Analytical pixel/rendering scenes (repository-local; does not prove external GLES rendering) |
| `test_presentation` | Presentation/framebuffer paths |
| `test_qemu_integration` | Host-side integration only; no QEMU guest boots |

## Lab release benchmarks

For lab throughput measurements, `make preload-lab-release` builds the adapter
and core with `NDEBUG` in separate `build/release/` and `lib/release/` outputs.
The ordinary `preload-lab` target retains the debug validation policy. At VM
startup, explicitly set `SVGA3_VLKN_VALIDATE=0` for timing and `=1` for Vulkan
correctness checks. Clearing the variable does not disable validation in a
debug build. Verify the loaded adapter hash and validation setting before
comparing scores; benchmark runs with different validation settings are not
comparable.

## QEMU integration limitations

`src/qemu_svga3d_preload.cpp` is an experimental, build-specific hook with guest-specific workarounds. Do not install it globally or preload it into an arbitrary QEMU build. It requires separate review of binary offsets, device layouts, capabilities, and guest-memory handling. This repository does not provide a supported Proxmox deployment procedure. Use disposable, isolated VMs for integration work.


The [renderer performance report](renderer-performance-20261004.md) records the renderer optimization, matched benchmark conditions, and retained Piglit/glmark2 accuracy.

## Submission and public API checks

`make test-public-api` compiles a C consumer and checks version negotiation,
configuration diagnostics, limits and packet framing. `make test-install`
stages the install and compiles an example using only installed headers and
pkg-config metadata.

`test_submissions` uses real Vulkan and validation to check more submissions
than command-buffer slots, staging wrap, overwrite ordering, large temporary
uploads and the wait-idle boundary. It is part of `make harness-loop` and CI.
The backend keeps three command buffers and a fence per submission. Upload
sources are copied before returning. CPU readback, staging reuse, guest fences
and destruction drain submitted work before touching memory. Completion serials
advance at drains, keeping constant-ring and resource-retirement lifetimes
conservative while uploads overlap.

`make acceptance` now creates a fresh evidence directory, records hashes of the
actual source files, runs the mock and Vulkan suites, and reports only those
results. `HARNESS_RESULTS_DIR` can select a separate harness output directory.
It does not infer guest correctness or driver identity from fixed strings.

The [native QEMU tests](../integrations/qemu/README.md) build a separate QEMU
binary and exercise the actual device through qtest plus a bare-metal guest
that boots and reboots. Guest desktop Piglit and glmark2 still require a
separate run against the chosen VM integration.

## Additional checks

`make test-fifo-sanitize` checks FIFO header bounds and truncations under
AddressSanitizer and UndefinedBehaviorSanitizer. `make test-install-vulkan`
compiles an installed C consumer and initializes it with a real Vulkan driver.

## Local Linux guest on KVM

This independent smoke test uses the patched QEMU 9.2 binary and boots an
Ubuntu 24.04 userspace entirely in RAM. It attaches no disks or network.
On x86-64 Linux, use a readable kernel with matching vmwgfx modules, KVM,
Podman, kmod, cpio, zstd, X11 and OpenGL development libraries, Python Pillow
and the [native QEMU build prerequisites](../integrations/qemu/README.md).
The build downloads the Ubuntu image and packages. The guest uses the host
kernel release by default. Override it with `KERNEL_RELEASE` if needed.

```sh
sh integrations/qemu/build.sh "$PWD/artifacts/local-qemu"
make build-linux-guest
make test-vm-local VM_ARGS=--quick
make test-vm-local
```

Rebuild QEMU after renderer changes. Select a single host Vulkan driver via
`VK_ICD_FILENAMES` and install the Khronos validation layer. Use
`VM_ARGS="--quick --modes on"` for just the DX path. Default modes are
DX on, DX off and guest llvmpipe. **The default DX-off control uses the
Ubuntu 24.04 release Mesa 24.0.5 driver for test applications only**.
Xorg and the other boots use Ubuntu updates. Run `make test-vm-local VM_ARGS="--stock --quick --modes off"`
to exercise the updated driver too. With Mesa 25.2.8, VGPU9 fails
`fbo-copyteximage-simple`, `fbo-drawbuffers` and `depth-level-clamp` on
both NVIDIA and lavapipe. The failing draws use guest vertex shaders with
no vertex inputs. Changing only the guest graphics stack to the release
packages restores all six passes. The launcher in tools/mesa-guest/vgpu9-run sets the driver and library
paths only for the selected process. The guest build extracts private packages
under /opt/vgpu9 without replacing system libraries.
Scores from different guest stacks are unsuitable for a paired comparison.

Each boot tests a GLSL draw, compares
65,536 back-buffer pixels and the corresponding QMP display capture, then runs
six Piglit cases with X11 EGL. Full runs add one glmark2 sample per mode.
Terrain requires vertex texture fetch and is unsupported on VGPU9.
The printed run directory contains the summary, serial, QMP and host logs,
and captured frames. Use the separate paired guest gate for performance
regression decisions and the larger Piglit selection.

### Benchmark against software rendering

`make benchmark-vm` compares glmark2 on SVGA3D (DX on) with guest llvmpipe.
Both use the same guest image, Mesa build and VM settings. Unlike the smoke
test, it turns Vulkan validation off. It runs three rounds, reverses the order
every other round, and fails if a scene is unsupported or the scene list or
guest Mesa changes. The run directory's `benchmark.json` has every score,
median per-scene FPS and the host details. Three rounds take about four
minutes; use `BENCHMARK_ROUNDS=1` for a quick check. Keep the host idle.

### Application smoke tests

Run `make test-vm-local VM_ARGS="--quick --apps"` after rebuilding the guest.
This launches glxgears, es2gears_x11, Neverball, eglgears_x11 and es2tri. QMP captures
two frames 700 ms apart per program. Both static es2tri frames must show red,
green and blue corners. For animated apps at least 500 pixels must change by eight
luminance levels or more and the app must stay alive until stopped. Inspect
the PNG captures and original PPM pairs for visual errors. This checks startup
and motion only. Neverball runs with dummy audio. DX mode enables reflections
using a scalar clip distance in vertex and geometry shaders. Other modes
keep reflections disabled. Particles
remain enabled. The legacy path supports programmable point sprites on
texture coordinate zero. Fixed-function point sprites remain unsupported.

### Stock Mesa gameplay

Rebuild the guest with `make build-linux-guest` to include Extreme Tux Racer.
Run `make test-vm-local VM_ARGS="--quick --games --modes on"` to boot
the distribution Mesa driver with DX enabled. This standalone 800×600
check uses fixed locations for input and timer detection. Run it separately
from menu smoke tests, desktop checks and the private depth-copy build.

The guest loads Neverball's easy level, clicks through the introduction,
then starts an Extreme Tux Racer race. Both games receive keyboard input
and must hold a DRM device open. The host checks for motion and visible
timer digits in both captures and rejects identical timer regions. Inspect
`on/neverball.png` and `on/etr.png` alongside the original PPM pairs.
This exercises the opening seconds of gameplay. Audio uses dummy outputs
and Neverball reflections are enabled.

### Desktop and extended graphics checks

Rebuild the guest with `make build-linux-guest` to include Openbox, xterm,
xdotool and the additional Piglit binaries. Use the following from the project root.

```sh
make test-vm-local VM_ARGS="--desktop --modes on"
make test-vm-local VM_ARGS="--desktop --expanded --quick --modes on software"
```

The desktop check validates a triangle at 1920×1080, starts Openbox and
xterm, switches to 1280×720 and back, and verifies the terminal dimensions
and both QMP captures. Without `--quick`, glmark2 uses the selected resolution.
The VM boots into a disposable X session. Use `--expanded` independently
to add blendminmax, blendsquare, fbo-blit-d24s8, fbo-clearmipmap,
stencil-drawpixels and texsubimage. A failed case leaves the run red while
the runner continues collecting independent desktop and benchmark results.

### Browser, desktop endurance and depth copies

Rebuild older guest images with `make build-linux-guest` to include WebKitGTK.
With the local QEMU environment configured, run each check independently.

```sh
make test-vm-local VM_ARGS="--webgl --quick --modes on"
make test-vm-local VM_ARGS="--soak --quick --modes on"
bash integrations/qemu/linux-smoke/build-depth-copy.sh artifacts/local-qemu/linux
make test-vm-local VM_ARGS="--webgl --expanded --depth-copy --quick --modes on"
```

The browser check verifies the WebKit process opened the render node and
checks the triangle colors in QEMU's display capture. JavaScript also reads
the green center and blue corner from the canvas and a texture framebuffer.
Each sample records the GL error code followed by RGBA bytes. A failed
readback fails the run even if scanout passes. Use `--modes on software`
to compare SVGA3D with llvmpipe. In local testing with Ubuntu Mesa 25.2.8,
WebKitGTK returned INVALID_OPERATION (1282) on both accelerated reads.
The software control passed. The expanded stock suite also fails the
combined depth/stencil blit in fbo-blit-d24s8. Keep both checks enabled
when investigating these failures.

The soak runs glxgears for two minutes, checks 24 resolution changes and
records QEMU resident memory throughout the VM run. The summary includes
five-second FPS samples between the first and last resize markers and
their median. Fewer than 20 samples or a zero rate fails the check. These
numbers describe glxgears throughput during resizing, not game performance.

The Podman helper builds a separate Mesa 25.2.8 guest archive. Rerun it
after rebuilding the base guest. Only DX runs with `--depth-copy` enable
the CPU fallback for depth copies. Omit that flag to compare the stock
driver on the same expanded Piglit suite.
