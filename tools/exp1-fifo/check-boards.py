#!/usr/bin/env python3
"""Check -exp1-fifo with psxmon, for each FT232H board on both CPUs.

Usage: python tools/exp1-fifo/check-boards.py <pcsx-redux> <psxmon release dir> [board...]

The directory holds the files of a psxmon release: the psxmon program for this
system and the monitor-ft232h-*.ps-exe files. Run it from the top folder of the
repository, after building src/mips/openbios. For each board and CPU it pings
the monitor, writes 1 MiB to 0x80100000, reads it back and compares.
"""

import os
import platform
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

BOARDS = ["psx232h-a20", "psx232h-a0", "picodev-usb", "picodev-uart", "piodev-lite", "orion", "powerreplay"]
PSXMON = {"Windows": "psxmon-windows-x86_64.exe", "Linux": "psxmon-linux-x86_64", "Darwin": "psxmon-macos-arm64"}
BIOS = Path("src/mips/openbios/openbios.bin")
SIZE = 1 << 20


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def psxmon(program, port, command, *args):
    line = [program, command, "--port", f"tcp:127.0.0.1:{port}", "--attach-timeout", "40", *args]
    try:
        run = subprocess.run(line, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=120)
    except subprocess.TimeoutExpired:
        return f"{command}: no end after 120 s"
    return "" if run.returncode == 0 else f"{command}: {run.stdout.strip()}"


def check(redux, release, board, cpu, tmp):
    port = free_port()
    program = release / PSXMON[platform.system()]
    sent, received = tmp / "sent.bin", tmp / "received.bin"
    sent.write_bytes(os.urandom(SIZE))
    received.unlink(missing_ok=True)
    line = [redux, "-no-ui", "-stdout", "-safe", "-run", "-bios", BIOS, cpu, "-exp1-fifo", board]
    line += ["-exp1-fifo-port", str(port), "-loadexe", release / f"monitor-ft232h-{board}.ps-exe"]
    with open(tmp / "redux.log", "wb") as log:
        emulator = subprocess.Popen(line, stdout=log, stderr=log)
    try:
        # Refused until the emulator listens.
        deadline = time.monotonic() + 60
        while error := psxmon(program, port, "ping"):
            if emulator.poll() is not None:
                return f"the emulator ended with code {emulator.returncode}"
            if time.monotonic() > deadline:
                return error
            time.sleep(0.5)
        error = psxmon(program, port, "write", "0x80100000", sent)
        error = error or psxmon(program, port, "dump", "-o", received, "0x80100000", str(SIZE))
        if not error and received.read_bytes() != sent.read_bytes():
            error = "the data read back differs"
        return error
    finally:
        emulator.kill()
        emulator.wait()


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    redux, release = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
    if not BIOS.exists():
        sys.exit(f"{BIOS} is missing: run this from the top folder, after make -C src/mips/openbios")
    failed = 0
    with tempfile.TemporaryDirectory() as tmp:
        for board in sys.argv[3:] or BOARDS:
            for cpu in ("-interpreter", "-dynarec"):
                error = check(redux, release, board, cpu, Path(tmp))
                failed += bool(error)
                print(f"{board} {cpu}: {error or 'ping, 1 MiB written and read back, identical'}", flush=True)
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
