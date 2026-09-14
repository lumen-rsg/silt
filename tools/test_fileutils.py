#!/usr/bin/env python3
"""Exercise Silt file tools using a matching Neva silt-ram kernel."""
import argparse
import hashlib
import json
from pathlib import Path
import select
import subprocess
import sys
from fileutils_cases import run_fileutils


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--neva-source', type=Path, default=Path(__file__).resolve().parents[2] / 'neva-microkernel')
    parser.add_argument('--kernel', type=Path, required=True)
    parser.add_argument('--smp', type=int, choices=[1, 4, 8], default=8)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    sys.path.insert(0, str(args.neva_source.resolve() / 'tools'))
    from qemu_dtb import prepared_qemu_command
    from test_silt_ram import Session
    kernel = args.kernel.resolve()
    args.output.mkdir(parents=True, exist_ok=True)
    command = ['qemu-system-aarch64', '-M', 'virt,gic-version=3', '-cpu', 'cortex-a72',
               '-smp', str(args.smp), '-m', '256M', '-nographic', '-kernel', str(kernel)]
    with prepared_qemu_command(command, kernel) as prepared, (args.output / 'uart.log').open('wb') as log:
        process = subprocess.Popen(prepared, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        def read():
            return process.stdout.read1(65536) if select.select([process.stdout], [], [], .1)[0] else b''
        def write(data):
            process.stdin.write(data)
            process.stdin.flush()
        try:
            session = Session(read, write, log)
            session.until(b'silt$ ', 120)
            assert b'SILT_WRITABLE_TREE: ready' in session.output
            passed = run_fileutils(session)
        finally:
            process.terminate()
            process.wait(timeout=10)
    record = {'kernel_sha256': hashlib.sha256(kernel.read_bytes()).hexdigest(), 'cpus': args.smp, 'passed': passed}
    (args.output / 'result.json').write_text(json.dumps(record, indent=2) + '\n')
    print(json.dumps(record, indent=2))


if __name__ == '__main__':
    main()
