#!/usr/bin/env python3
"""Exercise capture with a native Xvfb server and real SysV shared memory."""
import argparse
from contextlib import contextmanager
import os
from pathlib import Path
import shlex
import struct
import subprocess
import tempfile
import time


ROOT = Path(__file__).resolve().parents[1]


@contextmanager
def background(command, log_path, **kwargs):
    with log_path.open('wb') as log:
        process = subprocess.Popen(command, stdout=log, stderr=log, **kwargs)
        try:
            yield process
        except Exception:
            print(log_path.read_text(), end='')
            raise
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()


def wait_for(test, description, process):
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        if test():
            return
        if process.poll() is not None:
            raise AssertionError(f'{description}: process exited with {process.returncode}')
        time.sleep(0.05)
    raise AssertionError(f'{description}: timed out')


def ipc_count(pid):
    # Count only segments created by this capture process.
    header, *segments = Path('/proc/sysvipc/shm').read_text().splitlines()
    cpid = header.split().index('cpid')
    return sum(int(segment.split()[cpid]) == pid for segment in segments)


def build_capture(output):
    pkg_config = shlex.split(os.environ.get('PKG_CONFIG', 'pkg-config'))
    compiler = shlex.split(os.environ.get('CC', 'cc'))
    flags = subprocess.check_output(
        [*pkg_config, '--cflags', '--libs', 'x11', 'xext', 'xfixes'],
        text=True, timeout=20,
    )
    subprocess.run(
        [*compiler, '-D_POSIX_C_SOURCE=200809L', '-std=c11', '-O2',
         '-Wall', '-Wextra', '-Werror', str(ROOT / 'src/capture/main.c'),
         *shlex.split(flags), '-o', str(output)],
        check=True, timeout=20,
    )


def check_capture(directory, executable, width, height, shared):
    display_path = directory / 'display'
    capture_path = directory / 'capture.xwd'
    capture_log = directory / 'capture.log'
    with display_path.open('wb') as display_file:
        fd = display_file.fileno()
        with background(
            ['Xvfb', '-displayfd', str(fd), '-ac', '-noreset', '-nolisten', 'tcp',
             '-screen', '0', f'{width}x{height}x24'],
            directory / 'Xvfb.log', pass_fds=(fd,),
        ) as server:
            wait_for(lambda: display_path.stat().st_size, 'Xvfb display', server)
            display = ':' + display_path.read_text().strip()
            subprocess.run(['xsetroot', '-display', display, '-solid', '#aa3300'],
                           check=True, timeout=5)

            command = [str(executable), '--display', display, '--output',
                       str(capture_path), '--fps', '30']
            if not shared:
                command.append('--no-shm')

            with background(command, capture_log) as capture:
                wait_for(capture_path.exists, 'first capture', capture)
                header = struct.unpack('!25I', capture_path.read_bytes()[:100])
                assert header[0] == 104 and header[4:6] == (width, height), header
                assert header[11] == 32 and header[12] >= width * 4, header
                offset = header[0] + 8 * header[12] + 8 * 4
                assert capture_path.read_bytes()[offset:offset + 3] == b'\x00\x33\xaa'
                assert ipc_count(capture.pid) == int(shared)

                subprocess.run(['xsetroot', '-display', display, '-solid', '#1278bc'],
                               check=True, timeout=5)
                wait_for(
                    lambda: capture_path.read_bytes()[offset:offset + 3] == b'\xbc\x78\x12',
                    'updated root pixels', capture,
                )
                method = 'MIT-SHM' if shared else 'XGetImage'
                assert method in capture_log.read_text()

                if shared:
                    capture.terminate()
                    assert capture.wait(timeout=5) == 0
                else:
                    server.terminate()
                    server.wait(timeout=5)
                    assert capture.wait(timeout=5) == 2
                assert not capture_path.exists(), 'XWD remained after shutdown'
                assert ipc_count(capture.pid) == 0, 'capture SHM segment leaked'
                print(f'PASS {width}x{height} {method}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--capture', type=Path, help='use an already-built native sim-capture')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='onekvm-capture-') as temp:
        directory = Path(temp)
        executable = args.capture.resolve() if args.capture else directory / 'sim-capture'
        if not args.capture:
            build_capture(executable)
        check_capture(directory, executable, 640, 480, shared=True)
        check_capture(directory, executable, 800, 600, shared=False)


if __name__ == '__main__':
    main()
