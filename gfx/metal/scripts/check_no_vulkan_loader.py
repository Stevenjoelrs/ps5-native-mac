#!/usr/bin/env python3
# item GX-VIDEOOUT-FLIP (6): VideoOut no longer calls AgcDriverLockVulkanLoader/UnlockVulkanLoader, and the
# Metal backend never loads or locks a Vulkan loader. Fails if any backend source (core/, device/, kernels/,
# runtime_abi/) references the loader lock or a loader entry point, or names a loader/ICD library.
# SPDX-License-Identifier: GPL-2.0-only
import os, re, sys
root = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(__file__), '..'))
pattern = re.compile(r'AgcDriver(Lock|Unlock)VulkanLoader|VulkanLoaderMutex|vkGetInstanceProcAddr|vkCreateInstance|vkCreateDevice|libvulkan|vulkan-1\.dll|libMoltenVK|MoltenVK_icd')
hits = 0
checked = 0
for sub in ('core', 'device', 'kernels', 'runtime_abi'):
    for dirpath, _, names in os.walk(os.path.join(root, sub)):
        for n in names:
            if not n.endswith(('.cpp', '.hpp', '.h', '.mm', '.metal')):
                continue
            path = os.path.join(dirpath, n)
            checked += 1
            for i, line in enumerate(open(path, encoding='utf-8', errors='replace'), 1):
                code = line.split('//', 1)[0]
                if pattern.search(code):
                    hits += 1
                    print(f'{os.path.relpath(path, root)}:{i}: {line.rstrip()}')
# Negative control: the pattern must match the AnyPS5 call it guards against.
assert pattern.search('AgcDriverLockVulkanLoader_nid_postfix();')
print(f'{checked} file(s) checked, {hits} Vulkan-loader reference(s)')
sys.exit(1 if hits or checked == 0 else 0)
