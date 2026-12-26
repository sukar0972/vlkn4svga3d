"""Run a diskless Linux guest, verify scanout and retain per-mode evidence."""
import argparse
import json
import os
from pathlib import Path
import platform
import re
import statistics
import subprocess
import tempfile
import time

from PIL import Image, ImageChops

APPS = ("glxgears", "es2gears_x11", "neverball", "eglgears_x11", "es2tri")


def check_game_timer(app, first, second):
    # Menu backgrounds also animate. Require the countdown in both frames.
    box = (300, 530, 500, 600) if app == "neverball" else (0, 0, 200, 60)
    timers = [frame.crop(box) for frame in (first, second)]
    for timer in timers:
        colors = timer.getcolors(timer.width * timer.height)
        if sum(n for n, (r, g, b) in colors if r > 180 and g > 80 and b < 90) < 500:
            raise RuntimeError(f"{app} gameplay timer missing")
    if not ImageChops.difference(*timers).getbbox():
        raise RuntimeError(f"{app} gameplay timer stopped")


def soak_metrics(text, samples):
    cycles = re.findall(r"^SOAK (\d+) (\S+)", text, re.M)
    if cycles != [(str(i), res) for i in range(1, 13) for res in ("1280x720", "1920x1080")]:
        raise RuntimeError("Desktop soak incomplete")
    interval = text.split("SOAK 1 1280x720", 1)[1].split("SOAK 12 1920x1080", 1)[0]
    fps = [float(x) for x in re.findall(r"= ([0-9.]+) FPS", interval)]
    if len(fps) < 20 or min(fps) <= 0:
        raise RuntimeError("Insufficient glxgears throughput during soak")
    return dict(resize_checks=len(cycles), qemu_rss_kib=samples,
                gears_fps=fps, gears_median_fps=statistics.median(fps))


def scene_results(text):
    """Map every glmark2 scene to its FPS, or None if the guest could not run it."""
    scenes = re.findall(r"^(\[\w+\] [^\r\n]*): +(?:FPS: (\d+) FrameTime|(Unsupported))", text, re.M)
    return {name: int(fps) if fps else None for name, fps, _ in scenes}


def benchmark(binary, guest, root, rounds):
    """Compare SVGA3D with guest llvmpipe on the same VM, validation off."""
    samples = {"on": [], "software": []}
    for index in range(rounds):
        # Reverse the order each round so that load drift affects both modes.
        for mode in ("software", "on")[::-1 if index % 2 else 1]:
            out = root / f"round-{index + 1}" / mode
            out.mkdir(parents=True)
            result = run(binary, guest, out, mode, *[False] * 9, validate=False)
            if "error" in result:
                raise RuntimeError(result["error"])
            text = (out / "serial.log").read_text(errors="replace")
            result["scenes"] = scene_results(text)
            result["glmark2"] = re.search(r"glmark2 (\d\S+)", text)[1]
            result["host_gpu"] = re.search(r"Selected Vulkan device: (.+?) \(",
                                           (out / "qemu.log").read_text(errors="replace"))[1]
            samples[mode].append(result)
            print(f"round {index + 1} {mode}: {result['score']}", flush=True)
    first = samples["on"][0]
    for result in samples["on"] + samples["software"]:
        if result["mesa"] != first["mesa"] or result["scenes"].keys() != first["scenes"].keys():
            raise RuntimeError("Guest Mesa or scene list changed between runs")
        if None in result["scenes"].values() or not result["scenes"]:
            raise RuntimeError("A scene was unsupported, so the scores are not comparable")
    cpu = re.search(r"model name\s*: (.+)", Path("/proc/cpuinfo").read_text())
    scores = {mode: [r["score"] for r in rs] for mode, rs in samples.items()}
    medians = {mode: statistics.median(values) for mode, values in scores.items()}
    return dict(scores=scores, medians=medians, ratio=round(medians["on"] / medians["software"], 2),
                scene_median_fps={name: {mode: statistics.median(r["scenes"][name] for r in rs)
                                         for mode, rs in samples.items()} for name in first["scenes"]},
                host_cpu=cpu[1] if cpu else None, host_gpu=first["host_gpu"],
                kernel=platform.release(), guest_mesa=first["mesa"], glmark2=first["glmark2"],
                conditions="2 vCPUs, 800x600, vblank off, 1 s per scene, Vulkan validation off")


def run(binary, guest, out, mode, quick, stock, apps, desktop, expanded, soak, webgl, depth_copy, games,
        validate=True):
    programs = ("neverball", "etr") if games else APPS if apps else ()
    serial = out / "serial.log"
    log = out / "qemu.log"
    frame = out / "scanout.ppm"
    dx = "off" if mode == "off" else "on"
    archive = "legacy.zst" if mode == "off" and not stock else "guest.zst"
    if depth_copy:
        archive = "depth-copy.zst"
    if not (guest / archive).is_file():
        build = (f"bash integrations/qemu/linux-smoke/build-depth-copy.sh {guest}"
                 if depth_copy else "make build-linux-guest")
        raise RuntimeError(f"Missing {archive}, run {build}")
    options = "console=ttyS0 panic=1 quiet"
    size = (1920, 1080) if desktop else (800, 600)
    if desktop:
        options += " desktop"
    if soak:
        options += " soak"
    if webgl:
        options += " webgl"
    if expanded:
        options += " expanded"
    if games:
        options += " games"
    if apps:
        options += " apps"
        if mode == "on":
            options += " dxreflections"
    if quick:
        options += " quick"
    if mode == "software":
        options += " software"
    command = [binary, "-machine", "q35,accel=kvm", "-cpu", "host,pmu=off",
               "-smp", "2", "-m", "3072", "-nodefaults", "-no-reboot",
               "-display", "none", "-serial", f"file:{serial}", "-qmp", "stdio",
               "-device", f"vmware-svga,vlkn=on,vlkn-dx={dx}",
               "-kernel", guest / "vmlinuz", "-initrd", guest / archive, "-append", options]
    env = dict(os.environ, SVGA3_VLKN_VALIDATE="1", VK_LAYER_VALIDATE_SYNC="1")
    if not validate:
        for name in ("SVGA3_VLKN_VALIDATE", "VK_LAYER_VALIDATE_SYNC", "VK_INSTANCE_LAYERS", "VK_LAYER_ENABLES"):
            env.pop(name, None)
    with log.open("w") as host, (out / "qmp.log").open("w") as qmp:
        with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=qmp, stderr=host,
                              env=env, text=True) as vm:
            try:
                vm.stdin.write('{"execute":"qmp_capabilities"}\n')
                vm.stdin.flush()
                deadline = time.monotonic() + (420 if soak else 240)
                samples = []
                next_sample = time.monotonic()
                captured = False
                seen = set()
                while vm.poll() is None:
                    if soak and time.monotonic() >= next_sample:
                        try:
                            status = Path(f"/proc/{vm.pid}/status").read_text()
                            rss = re.search(r"VmRSS:\s+(\d+)", status)
                            if rss:
                                samples.append(int(rss[1]))
                        except (FileNotFoundError, ProcessLookupError):
                            pass
                        next_sample += 5
                    if time.monotonic() > deadline:
                        raise TimeoutError("Guest did not shut down")
                    if not captured and serial.exists() and b"TRIANGLE PASS" in serial.read_bytes():
                        time.sleep(0.4)
                        vm.stdin.write(json.dumps({"execute": "screendump",
                            "arguments": {"filename": str(frame)}}) + "\n")
                        vm.stdin.flush()
                        captured = True
                    if desktop and captured and len(seen.intersection({"1280x720", "1920x1080"})) < 2:
                        progress = serial.read_text(errors="replace")
                        for resolution in ("1280x720", "1920x1080"):
                            if resolution in seen or f"DESKTOP {resolution}" not in progress:
                                continue
                            seen.add(resolution)
                            path = out / f"{resolution}.ppm"
                            vm.stdin.write(json.dumps({"execute": "screendump",
                                "arguments": {"filename": str(path)}}) + "\n")
                            vm.stdin.flush()
                    if webgl and captured and "browser" not in seen and b"WEBGL DRAW" in serial.read_bytes():
                        time.sleep(0.7)
                        path = out / "browser.ppm"
                        vm.stdin.write(json.dumps({"execute": "screendump",
                            "arguments": {"filename": str(path)}}) + "\n")
                        vm.stdin.flush()
                        seen.add("browser")
                    if programs and captured:
                        progress = serial.read_text(errors="replace")
                        for app in programs:
                            if app in seen or f"APP READY {app}" not in progress:
                                continue
                            seen.add(app)
                            for index in range(2):
                                path = out / f"{app}-{index}.ppm"
                                vm.stdin.write(json.dumps({"execute": "screendump",
                                    "arguments": {"filename": str(path)}}) + "\n")
                                vm.stdin.flush()
                                time.sleep(0.7)
                    time.sleep(0.1)
            finally:
                if vm.poll() is None:
                    vm.kill()
    text = serial.read_text(errors="replace") if serial.exists() else ""
    host = log.read_text(errors="replace")
    failures = re.findall(r"PIGLIT CASE (\S+)(?:(?!PIGLIT CASE).)*?"
                          r'PIGLIT: \{"result": "(?!pass")', text, re.S)
    if vm.returncode or ("GUEST PASS" not in text and not failures):
        raise RuntimeError("Guest failed, see serial.log and qemu.log")
    if re.search(r"Vulkan Validation (ERROR|WARN)|using VGPU9|device lost|SVGA3D command \d+ failed",
                 host, re.I):
        raise RuntimeError("Vulkan diagnostic or unexpected fallback in qemu.log")
    renderer = "llvmpipe" if mode == "software" else "SVGA3D"
    if f"OpenGL renderer string: {renderer}" not in text or f"GL renderer: {renderer}" not in text:
        raise RuntimeError("Unexpected OpenGL renderer")
    version = re.search(r"OpenGL version string: (\d+\.\d+)", text)
    if not version or (mode != "software" and version[1] != {"on": "3.3", "off": "2.1"}[mode]):
        raise RuntimeError("Unexpected guest OpenGL version")
    with Image.open(frame) as image:
        image.save(out / "scanout.png")
        if image.size != size:
            raise RuntimeError("Unexpected display mode")
        for y in range(256):
            for x in range(256):
                color = (255, 0, 0) if abs(2*x + 1 - 256)*2 < 2*y + 1 else (0, 0, 255)
                if image.getpixel((x, y)) != color:
                    raise RuntimeError(f"Scanout mismatch at {x},{y}")
    outcomes = re.findall(r'PIGLIT: \{"result": "(\w+)"', text)
    expected = 12 if expanded else 6
    if len(outcomes) != expected or outcomes.count("pass") + len(failures) != expected:
        raise RuntimeError(f"Expected {expected} passing Piglit cases, got {outcomes}")
    if desktop:
        geometries = re.findall(r"Geometry: (\d+)x(\d+)", text)
        if len(geometries) != 2 or any(int(a) >= int(b) for a, b in zip(*geometries)):
            raise RuntimeError(f"Terminal failed to resize: {geometries}")
        for resolution in ("1280x720", "1920x1080"):
            with Image.open(out / f"{resolution}.ppm") as display:
                low, high = display.convert("L").getextrema()
                if display.size != tuple(map(int, resolution.split("x"))) or low == high:
                    raise RuntimeError(f"Invalid desktop capture at {resolution}")
                display.save(out / f"{resolution}.png")
    changes = {}
    if programs:
        for app in programs:
            with Image.open(out / f"{app}-0.ppm") as a, Image.open(out / f"{app}-1.ppm") as b:
                a.save(out / f"{app}.png")
                delta = ImageChops.difference(a, b).convert("L")
                changes[app] = sum(delta.histogram()[8:])
                if f"APP DONE {app}" not in text:
                    raise RuntimeError(f"{app} exited unexpectedly")
                if games:
                    check_game_timer(app, a, b)
                if app == "es2tri":
                    # Static RGB triangle. Check all three corners in both frames.
                    for frame_image in (a, b):
                        colors = frame_image.getcolors(frame_image.width * frame_image.height)
                        for channel in range(3):
                            count = sum(n for n, rgb in colors if rgb[channel] > 190 and sum(rgb) < 270)
                            if count < 500:
                                raise RuntimeError(f"Missing es2tri corner {channel}")
                elif changes[app] < 500:
                    raise RuntimeError(f"{app} did not produce moving frames")
    score = re.search(r"glmark2 Score:\s*(\d+)", text)
    if not quick and (not score or not int(score[1])):
        raise RuntimeError("Missing glmark2 score")
    mesa = re.search(r"OpenGL version string: .* Mesa (\S+)", text)
    if not mesa or (archive == "legacy.zst" and not mesa[1].startswith("24.0.5-")):
        raise RuntimeError("Missing or unexpected guest Mesa version")
    result = dict(resolution=size, changed_pixels=changes, mesa=mesa[1], renderer=renderer, version=version[1], score=int(score[1]) if score else None,
                piglit_passes=outcomes.count("pass"), scanout_pixels=65536)
    if soak:
        result.update(soak_metrics(text, samples))
    if webgl:
        browser = re.search(r"^WEBGL DRAW (\S+) fbo=(\S+) (.+)$", text, re.M)
        if not browser:
            raise RuntimeError("WebGL probe failed, see serial.log")
        with Image.open(out / "browser.ppm") as image:
            image.save(out / "browser.png")
            # The 640x480 canvas is half green and half blue. Allow small
            # variations at the edges and the desktop cursor.
            colors = {rgb: count for count, rgb in image.getcolors(image.width * image.height)}
            for rgb in ((0, 255, 0), (0, 0, 255)):
                if abs(colors.get(rgb, 0) - 153600) > 2000:
                    raise RuntimeError(f"WebGL scanout mismatch for {rgb}")
        if mode == "on" and "WEBKIT DRM" not in text:
            raise RuntimeError("WebKit did not open the guest DRM device")
        result["webgl_scanout"] = "pass"
        result["webgl_reported_renderer"] = browser[3]
        expected_pixels = "0,0,255,0,255/0,0,0,255,255"
        for target, samples in zip(("canvas", "fbo"), browser.group(1, 2)):
            result[f"webgl_{target}_samples"] = samples
            if samples != expected_pixels:
                failures.append(f"WebGL {target} readPixels")
    if failures:
        result["error"] = "Failed checks: " + ", ".join(failures)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("guest", type=Path)
    parser.add_argument("--depth-copy", action="store_true", help="Use the private patched Mesa build on DX")
    parser.add_argument("--webgl", action="store_true")
    parser.add_argument("--soak", action="store_true", help="Exercise desktop resizing for two minutes")
    parser.add_argument("--desktop", action="store_true")
    parser.add_argument("--expanded", action="store_true")
    parser.add_argument("--games", action="store_true", help="Play stock-driver Neverball and Extreme Tux Racer scenes")
    parser.add_argument("--apps", action="store_true")
    parser.add_argument("--stock", action="store_true", help="Use distro updates for DX-off too")
    parser.add_argument("--quick", action="store_true")
    parser.add_argument("--benchmark", type=int, metavar="ROUNDS",
                        help="Compare glmark2 on SVGA3D and guest llvmpipe with validation off")
    parser.add_argument("--modes", nargs="+", choices=["on", "off", "software"],
                        default=["on", "off", "software"])
    args = parser.parse_args()
    if args.games and (args.desktop or args.soak or args.webgl):
        parser.error("--games uses 800x600 timer coordinates, run desktop checks separately")
    if args.games and (args.modes != ["on"] or args.depth_copy or args.apps):
        parser.error("--games requires --modes on without --apps or --depth-copy")
    if args.depth_copy and args.modes != ["on"]:
        parser.error("--depth-copy requires --modes on")
    if args.benchmark is not None and args.benchmark < 1:
        parser.error("--benchmark needs at least one round")
    root = Path(tempfile.mkdtemp(prefix="run-", dir=args.guest.resolve()))
    print(root, flush=True)
    if args.benchmark:
        report = benchmark(args.binary.resolve(), args.guest.resolve(), root, args.benchmark)
        (root / "benchmark.json").write_text(json.dumps(report, indent=2) + "\n")
        print(json.dumps({k: v for k, v in report.items() if k != "scene_median_fps"}, indent=2))
        return 0
    results = {}
    for mode in args.modes:
        out = root / mode
        out.mkdir()
        try:
            results[mode] = run(args.binary.resolve(), args.guest.resolve(), out, mode, args.quick, args.stock, args.apps, args.desktop or args.soak or args.webgl, args.expanded, args.soak, args.webgl, args.depth_copy, args.games)
        except (OSError, RuntimeError) as exc:
            results[mode] = {"error": str(exc)}
        print(mode, results[mode], flush=True)
        (root / "summary.json").write_text(json.dumps(results, indent=2) + "\n")
    return int(any("error" in result for result in results.values()))


if __name__ == "__main__":
    raise SystemExit(main())
