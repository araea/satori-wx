#!/usr/bin/env python3
"""Check ABI, exported entry, dynamic dependencies and forbidden embedded payloads."""
import pathlib
import re
import subprocess
import sys
p = pathlib.Path(sys.argv[1])
def readelf(*args):
    return subprocess.check_output(['readelf', *args, str(p)], text=True)
header, dynamic, program = readelf('-h'), readelf('-dW'), readelf('-lW')
assert 'AArch64' in header and 'DYN (Shared object file)' in header, 'expected arm64-v8a shared library'
assert not re.search(r'\((?:RUNPATH|RPATH|TEXTREL)\)', dynamic), 'unexpected linker tag'
needed = re.findall(r'\(NEEDED\).*\[(.*?)\]', dynamic)
assert set(needed) <= {'libc.so', 'libm.so', 'libdl.so', 'liblog.so'}, needed
assert 'GNU_RELRO' in program and 'BIND_NOW' in dynamic, 'full RELRO required'
loads = [line.split() for line in program.splitlines() if line.strip().startswith('LOAD ')]
assert loads and all(int(row[-1], 0) >= 16384 and
                     (int(row[1], 0) - int(row[2], 0)) % 16384 == 0 for row in loads), 'need 16 KiB alignment'
exports = {row[7] for line in readelf('--dyn-syms', '--wide').splitlines()
           if len(row := line.split()) >= 8 and row[4] in {'GLOBAL', 'WEAK'} and row[6] != 'UND'}
assert exports == {'zygisk_module_entry'}, exports
blob = p.read_bytes()
for forbidden in (b'dex\n0', b'cdex001', b'satori_dex_start', b'InMemoryDexClassLoader', b'ArtMethod', b'setHiddenApiExemptions'):
    assert forbidden not in blob, f'forbidden payload: {forbidden!r}'
print(f'native check passed: {p.stat().st_size} bytes, NEEDED={needed}')
