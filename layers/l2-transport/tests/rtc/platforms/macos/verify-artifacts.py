#!/usr/bin/env python3
"""Inspect a packaged test or benchmark without starting it."""
import hashlib
import json
import re
import subprocess
import sys
from pathlib import Path


def inspect(path, cpu):
    fmt = subprocess.check_output(['file', '-b', path], text=True).strip()
    if 'Mach-O 64-bit' not in fmt or 'executable' not in fmt or cpu not in fmt:
        raise RuntimeError(fmt)
    cmd = ['llvm-objdump', '--macho']
    headers = subprocess.check_output([*cmd, '--private-headers', path], text=True)
    dylibs = subprocess.check_output([*cmd, '--dylibs-used', path], text=True)
    libraries = [line.strip().split()[0] for line in dylibs.splitlines()
                 if line.strip().startswith(('/', '@')) and not line.endswith(':')]
    if not libraries or any(not lib.startswith(('/usr/lib/', '/System/Library/')) for lib in libraries):
        raise RuntimeError(dylibs)
    # Pure Go test executables carry the Go toolchain's deployment minimum.
    if path.name != 'pion' and ('LC_BUILD_VERSION' not in headers or
                                not re.search(r'\bminos 14\.0(\.0)?\s', headers)):
        raise RuntimeError('macOS 14.0 deployment target missing')
    if cpu == 'arm64' and 'LC_CODE_SIGNATURE' not in headers:
        raise RuntimeError('missing ARM64 code signature load command')
    return {
        'type': fmt,
        'sha256': hashlib.sha256(path.read_bytes()).hexdigest(),
        'size': path.stat().st_size,
        'requires': libraries,
        'has_code_signature': 'LC_CODE_SIGNATURE' in headers,
        'deployment': [s.strip() for s in headers.splitlines()
                       if s.strip().startswith(('minos ', 'platform ', 'sdk '))],
    }


if __name__ == '__main__':
    arch = sys.argv[1]
    cpu = {'aarch64': 'arm64', 'x86_64': 'x86_64'}[arch]
    root = Path(sys.argv[2])
    items = {name: inspect(root / name, cpu) for name in sys.argv[3:]}
    print(json.dumps(items, indent=2))
