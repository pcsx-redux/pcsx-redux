#!/usr/bin/env python3
"""psxup.py against a stand-in for Unirom. Needs no serial port, and no pyserial."""
import io
import os
import struct
import sys
import tempfile
import types
import unittest
from unittest import mock

sys.modules['serial'] = types.SimpleNamespace(Serial=None)
import psxup  # noqa: E402


def byte_sum(data):
    return sum(data) & 0xFFFFFFFF


def djb2(data):
    h = 5381
    for b in data:
        h = (((h << 5) + h) ^ b) & 0xFFFFFFFF
    return h


class Unirom:
    """The console's side of an upload, one byte at a time."""

    def __init__(self, version, damage=()):
        self.checksum = djb2 if version == 3 else byte_sum
        self.offer = b'OKV%d' % version
        self.upgrade = b'UPV%d' % version
        self.damage = list(damage)  # chunks that arrive with a wrong byte, once for each entry
        self.out = bytearray()
        self.memory = bytearray()
        self.started = False
        self.console = self.run()
        self.need = next(self.console)
        self.pending = bytearray()

    def run(self):
        assert (yield 4) == b'DEBG'
        self.out += b'DEBGOKAY'
        assert (yield 4) == b'SEXE'
        self.out += b'SEXE' + self.offer
        assert (yield 4) == self.upgrade
        self.out += self.upgrade + b'OKAY'
        yield 2048
        _, _, size, total = struct.unpack('<4I', (yield 16))
        while len(self.memory) < size:
            index = len(self.memory) // 2048
            chunk = bytearray((yield 2048))
            if index in self.damage:
                self.damage.remove(index)
                chunk[5] ^= 0xff
            self.out += b'CHEK'
            if struct.unpack('<I', (yield 4))[0] == self.checksum(chunk):
                self.memory += chunk
                self.out += b'MORE'
            else:
                self.out += b'ERR!'
        self.started = self.checksum(self.memory) == total
        self.out += b'Hello' if self.started else b'Checksum mismatch!'
        while True:
            yield 1

    # What psxup.py uses of a serial.Serial.
    def write(self, data):
        self.pending += data
        while len(self.pending) >= self.need:
            taken = bytes(self.pending[:self.need])
            del self.pending[:self.need]
            self.need = self.console.send(taken)

    @property
    def in_waiting(self):
        return len(self.out)

    def read(self, count):
        taken = bytes(self.out[:count])
        del self.out[:count]
        return taken

    def flush(self):
        pass

    reset_input_buffer = reset_output_buffer = close = flush


class Clock:
    """Time passes when somebody waits."""

    def __init__(self):
        self.now = 0.0

    def time(self):
        self.now += 0.001
        return self.now

    def sleep(self, seconds):
        self.now += seconds


class UploadTest(unittest.TestCase):
    def upload(self, unirom):
        program = bytes((i * 7 + i // 2048) & 0xff for i in range(4 * 2048))
        header = bytearray(2048)
        header[:8] = b'PS-X EXE'
        struct.pack_into('<I', header, 0x10, 0x80010000)
        struct.pack_into('<I', header, 0x18, 0x80010000)
        stdout = types.SimpleNamespace(buffer=io.BytesIO())
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, 'program.ps-exe')
            with open(path, 'wb') as f:
                f.write(header + program)
            with mock.patch.object(psxup.serial, 'Serial', lambda *a, **k: unirom), \
                    mock.patch.object(psxup, 'time', Clock()), \
                    mock.patch.object(psxup, 'log', lambda message: None), \
                    mock.patch.object(psxup.sys, 'stdout', stdout):
                result = psxup.upload_exe('port', path)
        return result, program, stdout.buffer.getvalue()

    def expect_started(self, unirom):
        result, program, output = self.upload(unirom)
        self.assertIsNot(result, False)
        self.assertEqual(bytes(unirom.memory), program)
        self.assertTrue(unirom.started)
        self.assertEqual(output, b'Hello')

    def test_upload(self):
        self.expect_started(Unirom(2))

    def test_damaged_chunks_are_sent_again(self):
        self.expect_started(Unirom(2, damage=[1, 1, 3]))

    def test_protocol_v3(self):
        self.expect_started(Unirom(3, damage=[2]))

    def test_gives_up(self):
        unirom = Unirom(2, damage=[1] * 1000)
        result, _, _ = self.upload(unirom)
        self.assertIs(result, False)
        self.assertFalse(unirom.started)


class Port:
    def __init__(self):
        self.sent = bytearray()

    def write(self, data):
        self.sent += data

    def flush(self):
        pass


class PCDrvTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.path = os.path.join(folder.name, 'file.bin')
        with open(self.path, 'wb') as f:
            f.write(b'0123456789')
        self.pcdrv = psxup.PCDrv(folder.name)
        self.addCleanup(lambda: [f.close() for f in self.pcdrv.files.values()])
        patch = mock.patch.object(psxup, 'log', lambda message: None)
        patch.start()
        self.addCleanup(patch.stop)

    def op(self, operand, *words, name=None):
        """The answer to one operation, after the first OKAY."""
        request = struct.pack('<I', operand)
        if name:
            request += name + b'\0'
        request += b''.join(struct.pack('<I', w & 0xFFFFFFFF) for w in words)
        port = Port()
        psxup.handle_pcdrv_op(port, psxup.SerialReader(port, request), self.pcdrv)
        self.assertEqual(port.sent[:4], b'OKAY')
        return bytes(port.sent[4:])

    def open(self, flags):
        answer = self.op(psxup.PC_OPEN, flags, name=b'file.bin')
        self.assertEqual(answer[:4], b'OKAY')
        return struct.unpack('<I', answer[4:])[0]

    def test_seek_backwards(self):
        fd = self.open(0)
        self.assertEqual(self.op(psxup.PC_SEEK, fd, -3, 2), b'OKAY' + struct.pack('<I', 7))
        self.assertEqual(self.op(psxup.PC_SEEK, fd, -2, 1), b'OKAY' + struct.pack('<I', 5))
        self.assertEqual(self.pcdrv.files[fd].read(2), b'56')

    def test_open_modes(self):
        self.assertFalse(self.pcdrv.files[self.open(0)].writable())
        self.assertTrue(self.pcdrv.files[self.open(1)].writable())
        both = self.pcdrv.files[self.open(2)]
        self.assertTrue(both.writable() and both.readable())


if __name__ == '__main__':
    unittest.main()
