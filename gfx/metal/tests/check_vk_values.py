#!/usr/bin/env python3
# Every Vk::<NAME> = <n> constant in core/ApiValues.hpp must equal VK_<NAME> in Khronos vulkan_core.h.
# SPDX-License-Identifier: GPL-2.0-only
import re, sys

api, header = sys.argv[1], sys.argv[2]
text = open(api).read()
vk_block = text[text.index('namespace Vk {'):text.index('namespace Mtl {')]
ours = dict((m.group(1), int(m.group(2))) for m in re.finditer(r'\b([A-Z][A-Z0-9_]+) = (\d+)', vk_block))
khronos, aliases = {}, {}
for m in re.finditer(r'^\s+VK_([A-Z0-9_]+) = (0x[0-9A-Fa-f]+|-?\d+|VK_[A-Z0-9_]+),', open(header).read(), re.M):
    name, value = m.group(1), m.group(2)
    if value.startswith('VK_'): aliases.setdefault(name, value[3:])
    else: khronos.setdefault(name, int(value, 0))
for name, target in aliases.items():
    if target in khronos: khronos.setdefault(name, khronos[target])
bad = []
for name, value in sorted(ours.items()):
    if name not in khronos:
        bad.append(f'{name}: not in vulkan_core.h')
    elif khronos[name] != value:
        bad.append(f'{name}: ours {value}, Khronos {khronos[name]}')
for b in bad: print('MISMATCH', b)
print(f'{len(ours)} Vulkan constants checked, {len(bad)} mismatch(es)')
sys.exit(1 if bad or len(ours) < 150 else 0)
