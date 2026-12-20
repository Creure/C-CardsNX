"""How big the menu's code is, by library, from the linker's map (it's read off the SD card at every HOME press).
python3 tools/map_sizes.py build/SwitchU.map"""
import collections
import os
import re
import sys

sizes = collections.Counter()
pending = None  # a long section name, its numbers on the next line
row = re.compile(r'^\s+0x[0-9a-f]+\s+0x([0-9a-f]+)\s+(\S+)')
for line in open(sys.argv[1], encoding='utf-8', errors='replace'):
    m = re.match(r'^ (\.(?:text|rodata|data)\S*)(?:\s+0x[0-9a-f]+\s+0x([0-9a-f]+)\s+(\S+))?', line)
    if m:
        if m.group(2):
            sizes[m.group(3)] += int(m.group(2), 16)
            pending = None
        else:
            pending = m.group(1)
        continue
    if pending:
        r = row.match(line)
        if r:
            sizes[r.group(2)] += int(r.group(1), 16)
        pending = None

by_lib = collections.Counter()
for where, n in sizes.items():
    lib = re.sub(r'\(.*\)$', '', where)
    by_lib[os.path.basename(lib) if lib.endswith('.a') else 'own code' if '/build/' in where or where.startswith('build') else os.path.basename(lib)] += n
total = sum(by_lib.values())
print(f'menu code: {total / 1048576:.1f} MB')
for lib, n in by_lib.most_common(25):
    print(f'{n / 1048576:7.2f} MB  {lib}')
