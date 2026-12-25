#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the actual QEMU PCI device through qtest/QMP, without a guest OS."""
import argparse
import json
import os
import pathlib
import socket
import struct
import subprocess
import tempfile
import time


def dwords(*values):
    return struct.pack('<' + 'I' * len(values), *values)


def packet(command, *values):
    payload = dwords(*values)
    return dwords(command, len(payload)) + payload


class TestMachine:
    def __init__(self, binary, directory, kernel=None, dx=False, trace_damage=False):
        self.dx = dx
        self.log = open(directory / 'qemu.log', 'w')
        args = [
            binary, '-machine', 'q35', '-accel', 'tcg', '-m', '64',
            '-nodefaults', '-display', 'none', '-S',
            '-device', 'vmware-svga,vlkn=on,addr=02.0' + ('' if dx else ',vlkn-dx=off'),
            '-qtest', f'unix:{directory}/qtest.sock,server=on,wait=off',
            '-qmp', f'unix:{directory}/qmp.sock,server=on,wait=off',
        ]
        if trace_damage:
            args += ['-trace', 'enable=vlkn_display_damage']
        if kernel:
            args.remove('-S')
            args += ['-kernel', os.path.abspath(kernel), '-debugcon', f'file:{directory}/guest.log',
                     '-device', 'isa-debug-exit,iobase=0xf4,iosize=4']
        self.proc = subprocess.Popen(args, stdout=self.log, stderr=self.log)
        self.qtest = self.connect(directory / 'qtest.sock')
        self.qmp = self.connect(directory / 'qmp.sock')
        self.qmp.readline()
        self.command('qmp_capabilities')

    def connect(self, path):
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            try:
                sock = socket.socket(socket.AF_UNIX)
                sock.settimeout(20)
                sock.connect(str(path))
                return sock.makefile('rwb', buffering=0)
            except (FileNotFoundError, ConnectionRefusedError):
                sock.close()
                if self.proc.poll() is not None:
                    raise RuntimeError('QEMU exited; inspect qemu.log')
                time.sleep(0.05)
        raise TimeoutError(f'QEMU socket unavailable: {path}')

    def command(self, name, arguments=None, allow_error=False):
        request = {'execute': name}
        if arguments is not None: request['arguments'] = arguments
        self.qmp.write(json.dumps(request).encode() + b'\n')
        while True:
            result = json.loads(self.qmp.readline())
            if 'event' not in result:
                if allow_error and 'error' in result: return result
                assert 'return' in result, result
                return result['return']

    def qt(self, text):
        self.qtest.write(text.encode() + b'\n')
        response = self.qtest.readline().decode().strip()
        assert response.startswith('OK'), (text, response)
        return response[2:].strip()

    def write(self, addr, data):
        self.qt(f'write {addr:#x} {len(data):#x} 0x{data.hex()}')

    def read(self, addr, length):
        return bytes.fromhex(self.qt(f'read {addr:#x} {length:#x}').removeprefix('0x'))

    def wait_read(self, addr, expected, timeout=10):
        # The FIFO worker thread and async fence retirement complete after
        # SVGA_REG_SYNC returns, so poll instead of reading once.
        deadline = time.monotonic() + timeout
        while True:
            got = self.read(addr, len(expected))
            if got == expected or time.monotonic() >= deadline:
                return got
            time.sleep(0.01)

    def cfg(self, offset, value=None):
        self.qt(f'outl 0xcf8 {0x80001000 + offset:#x}')
        if value is None:
            return int(self.qt('inl 0xcfc'), 0)
        self.qt(f'outl 0xcfc {value:#x}')

    def reg(self, index, value=None):
        self.qt(f'outl 0xc000 {index:#x}')
        if value is None:
            return int(self.qt('inl 0xc001'), 0)
        self.qt(f'outl 0xc001 {value:#x}')

    def configure(self):
        assert self.cfg(0) == 0x040515ad
        self.cfg(0x10, 0xc001)
        self.cfg(0x14, 0xe0000000)
        self.cfg(0x18, 0xf0000000)
        self.cfg(4, 7)
        self.reg(0, 0x90000002)
        self.reg(2, 16)
        self.reg(3, 16)
        self.reg(7, 32)
        self.reg(1, 1)
        device_caps = self.reg(17)
        assert device_caps & (1 << 14), 'SVGA_CAP_3D missing'
        dx_caps = (1 << 24) | (1 << 28) | (1 << 31)
        assert device_caps & dx_caps == (dx_caps if self.dx else 0)
        assert self.reg(59) == (6 if self.dx else 0)
        assert self.reg(31) == 1, 'vmwgfx needs one display with vlkn-dx on or off'
        self.reg(52, 95)
        assert self.reg(52) == int(self.dx), 'DXCONTEXT devcap must match vlkn-dx'
        self.reg(52, 244)
        assert self.reg(52) == int(self.dx), 'SM41 devcap must match vlkn-dx'
        self.reg(52, 240)
        assert bool(self.reg(52) & 4) == self.dx, 'BGRA render-target DX format cap must match vlkn-dx'
        self.reg(52, 167)
        assert bool(self.reg(52) & (1 << 7)) == self.dx, 'RGBA8 volume cap must match vlkn-dx'
        self.reg(52, 221)
        assert bool(self.reg(52) & (1 << 8)) == self.dx, 'float4 vertex format cap must match vlkn-dx'
        assert self.read(0xf000001c, 4) == dwords(0x20001), 'Mesa legacy protocol negotiation requires WS8_B1'
        length = struct.unpack('<I', self.read(0xf0000080, 4))[0]
        words = struct.unpack('<' + 'I' * (length - 2), self.read(0xf0000088, (length - 2) * 4))
        caps = dict(zip(words[::2], words[1::2]))
        max_point = struct.unpack('<f', struct.pack('<I', caps[17]))[0]
        assert 1.0 <= max_point <= 256.0, 'MAX_POINT_SIZE must be a float in [1, 256]'
        size = self.reg(19)
        self.write(0xf0000000, dwords(4096, size, 4096, 4096))
        self.reg(20, 1)
        return size

    def sync(self, timeout=10):
        # Like vmwgfx: set FIFO_BUSY, ring SYNC, and wait for the device to
        # clear BUSY at the end of a FIFO pass. This proves the worker has
        # examined everything published before the kick.
        self.write(0xf0000488, dwords(1))
        self.reg(21, 1)
        assert self.wait_read(0xf0000488, dwords(0), timeout) == dwords(0), 'FIFO pass never completed'

    def submit(self, data, start=4096):
        size = self.reg(19)
        tail = min(len(data), size - start)
        self.write(0xf0000000 + start, data[:tail])
        if tail < len(data):
            self.write(0xf0001000, data[tail:])
        end = 4096 + (start - 4096 + len(data)) % (size - 4096)
        self.write(0xf0000008, dwords(end, start))
        self.sync()
        return end

    def close(self):
        if self.proc.poll() is None:
            try:
                self.command('quit')
                self.proc.wait(timeout=10)
            except Exception:
                self.proc.kill()
                self.proc.wait()
        self.log.close()


def test_legacy_resize_damage(binary, directory):
    # DX permits the host import used by the asynchronous present. The
    # console remains in legacy VRAM mode throughout this test.
    machine = TestMachine(binary, directory, dx=True, trace_damage=True)
    log = directory / 'qemu.log'
    try:
        machine.configure()
        wire = packet(1040, 1, 1 << 6, 2, 1, 0, 0, 0, 0, 0, 16, 16, 1)
        wire += packet(1045, 1)
        wire += packet(1050, 1, 2, 1, 0, 0)
        wire += packet(1057, 1, 1, 0xff2468ac, 0x3f800000, 0, 0, 0, 16, 16)
        present = packet(1058, 1, 0, 0, 16, 16, 0, 0)
        # Verify the trace captures a real full-size damage notification.
        end = machine.submit(wire + present + dwords(30, 77))
        assert machine.wait_read(0xf0000018, dwords(77)) == dwords(77)
        machine.sync()
        old_damage = 'vlkn_display_damage 0,0 16x16 on 16x16'
        assert log.read_text().count(old_damage) == 1

        # Put the present and the legacy resize in a single FIFO pass so
        # damage is still queued when the console changes. The 2D readback
        # waits for the GPU without registering a new renderer framebuffer.
        define_screen = dwords(34, 44, 0, 3, 8, 8, 0, 0, 0xfffffffe, 0, 32, 0)
        define_gmrfb = dwords(36, 0xfffffffe, 0, 32, 0x1820)
        readback = dwords(38, 0, 0, 0, 0, 1, 1, 0)
        end = machine.submit(present + define_screen + define_gmrfb + readback, end)
        assert machine.read(0xf000000c, 4) == dwords(end)
        assert machine.read(0xf0000018, 4) == dwords(77)
        machine.sync()
        screenshot = directory / 'legacy-damage.ppm'
        machine.command('screendump', {'filename': str(screenshot)})
        assert screenshot.read_bytes().startswith(b'P6\n8 8\n255\n')
        trace = log.read_text()
        assert 'vlkn_display_damage 0,0 16x16 on 8x8' not in trace, (
            'old-mode present damage was delivered after the legacy resize'
        )
        assert trace.count('vlkn_display_damage ') == 1, 'unexpected extra renderer damage during resize'
        print('Native QEMU legacy resize discards old-mode damage: PASS')
    finally:
        machine.close()


def test_screen_offset(binary, directory):
    # Newer vmwgfx kernels leave the kernel console at VRAM offset 0 and put
    # the desktop's screen object behind it.
    machine = TestMachine(binary, directory)
    shot = directory / 'screen-offset.ppm'

    def expect(rows):
        machine.command('screendump', {'filename': str(shot)})
        data = b''.join(bytes.fromhex(colour) * count for colour, count in rows)
        assert shot.read_bytes() == b'P6\n16 16\n255\n' + data

    def screen(offset, flags=3):
        return dwords(34, 44, 0, flags, 16, 16, 0, 0, 0xfffffffe, offset, 64, 0)

    try:
        machine.configure()
        console = dwords(0xff010203) * 256
        machine.write(0xe0000000, console)
        machine.write(0xe0002000, dwords(0xff112233) * 256)
        gmrfb = dwords(36, 0xfffffffe, 0x2000, 64, 0x1820)
        # 2D: top half from VRAM.
        end = machine.submit(screen(0x1000) + gmrfb + dwords(37, 0, 0, 0, 0, 16, 8, 0))
        expect([('112233', 128), ('000000', 128)])
        # 3D: the bottom half from a cleared surface.
        wire = packet(1040, 1, 1 << 6, 2, 1, 0, 0, 0, 0, 0, 16, 16, 1)
        wire += packet(1045, 1) + packet(1050, 1, 2, 1, 0, 0)
        wire += packet(1057, 1, 1, 0xff2468ac, 0x3f800000, 0, 0, 0, 16, 16)
        # Linux leaves the source face and mipmap uninitialized.
        wire += packet(1069, 1, 25624576, 32, 0, 8, 16, 16, 0, 0, 8, 16, 16)
        # Read the screen back into VRAM.
        wire += dwords(36, 0xfffffffe, 0x3000, 64, 0x1820) + dwords(38, 0, 0, 0, 0, 16, 16, 0)
        end = machine.submit(wire + dwords(30, 5), end)
        assert machine.wait_read(0xf0000018, dwords(5)) == dwords(5)
        expect([('112233', 128), ('2468ac', 128)])
        assert machine.read(0xe0003000, 1024) == dwords(0xff112233) * 128 + dwords(0xff2468ac) * 128
        assert machine.read(0xe0000000, 1024) == console, 'screen overwrote another guest buffer'
        # A screen that does not fit in VRAM is refused and the old one stays.
        end = machine.submit(screen(machine.reg(15) - 512), end)
        expect([('112233', 128), ('2468ac', 128)])
        # Back to offset 0, directly and after destroying the screen.
        end = machine.submit(screen(0), end)
        expect([('010203', 256)])
        end = machine.submit(screen(0x1000) + dwords(35, 0) + screen(0), end)
        expect([('010203', 256)])
        machine.submit(screen(0x1000), end)
        machine.command('system_reset')
        print('Native QEMU screen object at a non-zero VRAM offset: PASS')
    finally:
        machine.close()


def test_command_buffers(binary, directory):
    machine = TestMachine(binary, directory, dx=True)
    try:
        machine.configure()
        header, commands = 0x100000, 0x101000

        def submit(data, queue=0, flags=0, cid=0, pointer=commands):
            machine.write(commands, data)
            machine.write(header, dwords(0, 0, 0, 0, flags, len(data), pointer, 0, 0, cid, *([0] * 6)))
            machine.reg(49, 0)
            machine.reg(48, header | queue)
            return struct.unpack('<II', machine.read(header, 8))

        machine.qt('outl 0xc008 0xffffffff')
        assert submit(packet(1143, 7)) == (6, 0)                     # queue stopped
        assert int(machine.qt('inl 0xc008'), 0) & 0x10
        machine.qt('outl 0xc008 0xffffffff')
        assert submit(dwords(1, 1, 0), queue=0x3f, flags=1) == (1, 0)         # start queue
        assert not int(machine.qt('inl 0xc008'), 0) & 0x08
        assert submit(packet(1143, 7)) == (1, 0)
        assert int(machine.qt('inl 0xc008'), 0) & 0x08
        machine.qt('outl 0xc008 0xffffffff')
        machine.reg(49, 0)
        machine.reg(48, 0xd0000000)                                # inaccessible header
        assert int(machine.qt('inl 0xc008'), 0) & 0x10
        machine.qt('outl 0xc008 0xffffffff')
        rom_header = 0xffffffc0
        rom = machine.read(rom_header, 64)
        assert rom != bytes(64)
        machine.reg(48, rom_header)                                # readable firmware ROM
        assert int(machine.qt('inl 0xc008'), 0) & 0x10
        assert machine.read(rom_header, 64) == rom
        rejected_screen = dwords(34, 40, 1, 0, 16, 16, 0, 0, 0xfffffffe, 0, 64)
        assert submit(packet(1160, 5) + rejected_screen, flags=2, cid=7) == (3, 12)
        rejected_blit = dwords(37, 0, 0, 0, 0, 16, 16, 1)
        assert submit(rejected_blit) == (3, 0)
        assert int(machine.qt('inl 0xc008'), 0) & 0x10
        assert submit(packet(1160, 5), flags=2, cid=7) == (1, 0)
        viewport = dwords(1174, 28, 0) + struct.pack('<6f', 0, 0, 16, 16, 0, 1)
        assert submit(viewport + packet(1175, 0, 0, 0, 16, 16), flags=2, cid=7) == (1, 0)
        assert submit(packet(1160, 5), flags=2, cid=8) == (3, 0)
        assert submit(packet(1160, 3) + packet(1160, 99), flags=2, cid=7) == (3, 12)
        mixed = packet(1160, 3) + dwords(30, 99) + packet(1160, 99)
        assert submit(mixed, flags=2, cid=7) == (3, 20)
        assert machine.wait_read(0xf0000018, dwords(99)) == dwords(99)
        assert submit(dwords(1160, 4), flags=2, cid=7) == (3, 0)
        assert submit(packet(1160, 5), flags=4) == (4, 0)            # MOB transport unimplemented
        assert submit(packet(1160, 5), pointer=0xd0000000) == (4, 0)  # Unmapped address rejected
        assert submit(packet(1144, 7)) == (1, 0)
        assert submit(dwords(1, 0, 0), queue=0x3f) == (1, 0)         # stop queue
        # Screen-target allocations include the alignment tail required for
        # importing a scanout whose visible byte count is below a page.
        start = 4096
        targets = ((1, 64, 16, 0xff2468ac), (2, 17, 13, 0xff884422), (3, 19, 11, 0xff698a17))
        for sid, width, height, pixel in targets:
            gpu_data = 0x102000 + sid * 4096
            pixel_count = width * height
            machine.write(gpu_data, dwords(pixel) * pixel_count)
            wire = packet(1125, 0) if sid > 1 else b''
            wire += packet(1093, sid, 0, gpu_data // 4096, pixel_count * 4)
            wire += packet(1097, sid, 1 << 16, 2, 1, 0, 0, width, height, 1)
            wire += packet(1099, sid, sid)
            wire += packet(1124, 0, width, height, 0, 0, 0, 0)
            wire += packet(1126, 0, sid, 0, 0)
            wire += packet(1127, 0, 0, 0, width, height)
            wire += dwords(30, 100 + sid)
            if sid == 2:
                assert submit(dwords(1, 1, 0), queue=0x3f) == (1, 0)
                assert submit(wire) == (1, 0)
                assert submit(dwords(1, 0, 0), queue=0x3f) == (1, 0)
            else:
                start = machine.submit(wire, start)
            assert machine.wait_read(0xf0000018, dwords(100 + sid)) == dwords(100 + sid)
            if sid == 1:
                pixel ^= 0x00ffffff
                machine.write(gpu_data, dwords(pixel) * pixel_count)
                write = packet(1102, sid) + packet(1127, 0, 0, 0, width, height) + dwords(30, 110)
                start = machine.submit(write, start)
                assert machine.wait_read(0xf0000018, dwords(110)) == dwords(110)
            screenshot = directory / 'screen.ppm'
            machine.command('screendump', {'filename': str(screenshot)})
            ppm_header = f'P6\n{width} {height}\n255\n'.encode()
            rgb = (pixel & 0xffffff).to_bytes(3, 'big')
            raw = screenshot.read_bytes()
            assert raw.startswith(ppm_header)
            data = raw[len(ppm_header):]
            stride = len(data) // height
            assert stride in (width * 3, (width * 3 + 3) & ~3) and len(data) == height * stride
            for row in range(height):
                assert data[row * stride:row * stride + width * 3] == rgb * width
        # The first target's GPU contents survive unbinding and replacing the scanout allocation.
        machine.write(0x103000, bytes(4096))
        start = machine.submit(packet(1104, 1) + dwords(30, 111), start)
        assert machine.wait_read(0xf0000018, dwords(111)) == dwords(111)
        assert machine.read(0x103000, 4096) == dwords(0xffdb9753) * 1024
        # Legacy size writes cannot replace an active GB scanout.
        machine.reg(2, 32)
        machine.reg(3, 24)
        start = machine.submit(dwords(30, 112), start)
        assert machine.wait_read(0xf0000018, dwords(112)) == dwords(112)
        machine.command('screendump', {'filename': str(screenshot)})
        assert screenshot.read_bytes().startswith(b'P6\n19 11\n255\n')

        # Destroy inside a mixed command buffer, then check the next legacy
        # FIFO dispatch resizes the VRAM scanout to the requested mode.
        assert submit(dwords(1, 1, 0), queue=0x3f) == (1, 0)
        assert submit(packet(1125, 0) + dwords(30, 113)) == (1, 0)
        assert machine.wait_read(0xf0000018, dwords(113)) == dwords(113)
        machine.submit(dwords(30, 114), start)
        assert machine.wait_read(0xf0000018, dwords(114)) == dwords(114)
        machine.command('screendump', {'filename': str(screenshot)})
        assert screenshot.read_bytes().startswith(b'P6\n32 24\n255\n')
        print('Native QEMU command buffers, DX context routing and screen-target ownership: PASS')
    finally:
        machine.close()
    log = (directory / 'qemu.log').read_text()
    assert '[Vulkan Validation ERROR]' not in log and '[Vulkan Validation WARN]' not in log


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('qemu')
    parser.add_argument('--output', required=True)
    parser.add_argument('--kernel')
    args = parser.parse_args()
    output = pathlib.Path(args.output).resolve()
    output.mkdir(parents=True, exist_ok=True)
    (output / 'result.json').write_text(json.dumps({'passed': False}) + '\n')
    with tempfile.TemporaryDirectory(prefix='vlkn-qtest-') as temp:
        directory = pathlib.Path(temp)
        machine = TestMachine(os.path.abspath(args.qemu), directory)
        try:
            size = machine.configure()
            machine.write(0x100000, dwords(0) * 16)
            machine.reg(49, 0)
            machine.reg(48, 0x10003f)
            assert machine.read(0x100000, 8) == dwords(0, 0), 'command transport enabled by default'
            wire = packet(1040, 1, 1 << 6, 2, 1, 0, 0, 0, 0, 0, 16, 16, 1)
            wire += packet(1045, 1)
            wire += packet(1050, 1, 2, 1, 0, 0)
            wire += packet(1057, 1, 1, 0xff2468ac, 0x3f800000, 0, 0, 0, 16, 16)
            wire += packet(1058, 1, 0, 0, 16, 16, 0, 0)
            wire += dwords(30, 77)
            end = machine.submit(wire)
            assert machine.wait_read(0xf000000c, dwords(end)) == dwords(end)
            assert machine.wait_read(0xf0000018, dwords(77)) == dwords(77)
            assert machine.read(0xe0000000, 16 * 16 * 4) == dwords(0xff2468ac) * 256
            # Like vmwgfx, acknowledge a stale goal IRQ before unmasking it.
            # The fence can complete during that acknowledge/unmask sequence.
            machine.reg(33, 0)
            machine.write(0xf0000484, dwords(77))
            machine.qt('outl 0xc008 0xffffffff')
            machine.reg(33, 4)
            assert int(machine.qt('inl 0xc008'), 0) & 4, 'completed goal lost while unmasking'
            machine.reg(33, 0)
            machine.write(0xf0000484, dwords(78))
            machine.qt('outl 0xc008 0xffffffff')
            machine.reg(33, 4)
            assert not int(machine.qt('inl 0xc008'), 0) & 4, 'future goal signalled early'
            machine.reg(33, 0)
            # Read back through a GMR backed by actual QEMU guest RAM.
            wire = dwords(41, 3, 1, 42, 3, 0, 0, 1, 0x200)
            wire += packet(1044, 3, 0, 64, 1, 0, 0, 2, 0, 0, 0, 16, 16, 1, 0, 0, 0)
            wire += dwords(30, 81)
            machine.submit(wire)
            assert machine.wait_read(0xf0000018, dwords(81)) == dwords(81)
            assert machine.read(0x200000, 1024) == dwords(0xff2468ac) * 256
            # Upload from the same GMR and check presentation reads the new data.
            machine.write(0x200000, dwords(0xffabcdef) * 256)
            wire = packet(1044, 3, 0, 64, 1, 0, 0, 1, 0, 0, 0, 16, 16, 1, 0, 0, 0)
            wire += packet(1058, 1, 0, 0, 16, 16, 0, 0) + dwords(30, 82)
            machine.submit(wire)
            assert machine.wait_read(0xf0000018, dwords(82)) == dwords(82)
            assert machine.read(0xe0000000, 1024) == dwords(0xffabcdef) * 256
            # Present in the old mode without a trailing renderer fence, then
            # kick the size change with an empty FIFO. Change pitch again
            # with a QEMU-handled fill as the only packet in the FIFO.
            end = machine.submit(packet(1058, 1, 0, 0, 16, 16, 0, 0))
            machine.reg(2, 8)
            machine.reg(3, 8)
            machine.sync()
            assert machine.read(0xf000000c, 4) == dwords(end)
            screenshot = directory / 'legacy-resize.ppm'
            machine.command('screendump', {'filename': str(screenshot)})
            assert screenshot.read_bytes().startswith(b'P6\n8 8\n255\n')
            assert machine.read(0xf0000018, 4) == dwords(82)

            machine.reg(2, 32)
            machine.reg(3, 24)
            end = machine.submit(dwords(2, 0xff563412, 0, 0, 32, 24), end)
            assert machine.read(0xf000000c, 4) == dwords(end)
            machine.command('screendump', {'filename': str(screenshot)})
            header = b'P6\n32 24\n255\n'
            assert screenshot.read_bytes() == header + bytes.fromhex('563412') * (32 * 24)
            assert machine.read(0xf0000018, 4) == dwords(82)
            print('Native QEMU legacy resize with empty and 2D-only FIFOs: PASS')

            # Wrap a fence across the ring boundary.
            end = machine.submit(dwords(30, 78), start=size - 4)
            assert machine.wait_read(0xf000000c, dwords(end)) == dwords(end)
            assert machine.wait_read(0xf0000018, dwords(78)) == dwords(78)
            # An incomplete packet must remain unconsumed until its tail arrives.
            machine.submit(dwords(30))
            assert machine.read(0xf000000c, 4) == dwords(4096)
            assert machine.read(0xf0000018, 4) == dwords(78)
            machine.write(0xf0001004, dwords(79))
            machine.write(0xf0000008, dwords(4104))
            machine.sync()
            assert machine.read(0xf000000c, 4) == dwords(4104)
            assert machine.wait_read(0xf0000018, dwords(79)) == dwords(79)
            # Native FIFO register storage must not overlap command payloads.
            machine.write(0xf0000000, dwords(2048, size, 2056, 2048))
            machine.write(0xf0000800, dwords(30, 0xbad))
            machine.sync()
            assert machine.read(0xf000000c, 4) == dwords(2048)
            assert machine.read(0xf0000018, 4) == dwords(79)
            machine.command('system_reset')
            machine.cfg(0x10, 0xc001)
            machine.cfg(4, 7)
            assert machine.reg(1) == 0
            machine.configure()
            end = machine.submit(dwords(30, 80))
            assert machine.wait_read(0xf0000018, dwords(80)) == dwords(80)
            # Migration must fail explicitly until renderer state is serializable.
            status = machine.command('migrate', {'uri': 'exec:cat >/dev/null'}, allow_error=True)
            assert 'error' in status and 'SVGA3D' in status['error']['desc'], status
            print('Native QEMU PCI/FIFO, Vulkan pixels, wrapped/incomplete fences and reset: PASS')
            (output / 'result.json').write_text(json.dumps({'passed': False, 'device_tests_passed': True, 'scope': 'qtest device integration; no guest OS boot', 'migration': status}, indent=2) + '\n')
        finally:
            machine.close()
            (output / 'qemu.log').write_bytes((directory / 'qemu.log').read_bytes())
    assert machine.proc.returncode == 0, f'QEMU teardown exited {machine.proc.returncode}'
    if args.kernel:
        with tempfile.TemporaryDirectory(prefix='vlkn-guest-') as temp:
            directory = pathlib.Path(temp)
            machine = TestMachine(os.path.abspath(args.qemu), directory, args.kernel)
            try:
                for boots in (1, 2):
                    deadline = time.monotonic() + 30
                    while time.monotonic() < deadline:
                        log = directory / 'guest.log'
                        content = log.read_text() if log.exists() else ''
                        if 'GUEST_FAIL' in content or machine.proc.poll() is not None:
                            raise RuntimeError('Bare-metal guest failed; inspect guest.log')
                        if content.count('GUEST_BOOT_PASS') >= boots:
                            break
                        time.sleep(0.05)
                    else:
                        raise TimeoutError('Bare-metal guest did not complete')
                    if boots == 1:
                        # Reboot must repaint, rather than pass on retained VRAM.
                        machine.write(0xe0000000, dwords(0xff000000) * 256)
                        assert machine.read(0xe0000000, 1024) == dwords(0xff000000) * 256
                        machine.command('system_reset')
                print('Bare-metal guest cold boot and reboot with Vulkan framebuffer pixels: PASS')
                result = json.loads((output / 'result.json').read_text())
                result['guest_cold_boot_and_reset'] = True
                (output / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
            finally:
                machine.close()
                (output / 'guest-qemu.log').write_bytes((directory / 'qemu.log').read_bytes())
                if (directory / 'guest.log').exists():
                    (output / 'guest.log').write_bytes((directory / 'guest.log').read_bytes())
        assert machine.proc.returncode == 0, f'Guest QEMU teardown exited {machine.proc.returncode}'
    logs = [output / 'qemu.log']
    if args.kernel: logs.append(output / 'guest-qemu.log')
    for path in logs:
        log = path.read_text()
        assert '[Vulkan Validation ERROR]' not in log and '[Vulkan Validation WARN]' not in log, str(path)
    result = json.loads((output / 'result.json').read_text())
    result['passed'] = True
    with tempfile.TemporaryDirectory(prefix='vlkn-damage-') as temp:
        test_legacy_resize_damage(os.path.abspath(args.qemu), pathlib.Path(temp))
        test_screen_offset(os.path.abspath(args.qemu), pathlib.Path(temp))
    with tempfile.TemporaryDirectory(prefix='vlkn-cb-') as temp:
        test_command_buffers(os.path.abspath(args.qemu), pathlib.Path(temp))
    (output / 'result.json').write_text(json.dumps(result, indent=2) + '\n')


if __name__ == '__main__':
    main()
