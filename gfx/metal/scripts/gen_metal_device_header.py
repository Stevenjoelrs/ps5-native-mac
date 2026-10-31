#!/usr/bin/env python3
# Checks (default) or regenerates (--write) the public section of gfx/metal/device/MetalDevice.hpp from
# AnyPS5's Execution/include/VulkanDevice.hpp: the section between `class VulkanDevice {` + `public:`
# and `private:` is copied verbatim into MetalDevice.hpp's `class VulkanDevice` (the Metal build defines
# AgcDriver::VulkanDevice itself, reached through device/override/...), so every AnyPS5 caller and
# forward declaration compiles unchanged.
# Exit 0: identical (or written); 1: drift (the AnyPS5 header changed: re-run with --write and review
# the diff, then implement any new member in MetalDevice.cpp).
# SPDX-License-Identifier: GPL-2.0-only
import argparse, difflib, os, re, sys

here = os.path.dirname(os.path.abspath(__file__))
metal = os.path.dirname(here)
ap = argparse.ArgumentParser()
ap.add_argument('--anyps5', required=True)
ap.add_argument('--write', action='store_true')
a = ap.parse_args()
src = os.path.join(a.anyps5, 'core', 'libs', 'prx', 'libSceAgcDriver', 'Execution', 'include', 'VulkanDevice.hpp')
dst = os.path.join(metal, 'device', 'MetalDevice.hpp')

def section(text, cls):
    m = re.search(r'^class ' + cls + r' \{\npublic:\n(.*?)^private:\n', text, re.S | re.M)
    if not m:
        sys.exit(f'public section of {cls} not found')
    return m.start(1), m.end(1), m.group(1)

_, _, upstream = section(open(src).read(), 'VulkanDevice')
expected = upstream
text = open(dst).read()
begin, end, current = section(text, 'VulkanDevice')
if current == expected:
    print('MetalDevice.hpp public section matches AnyPS5 VulkanDevice.hpp')
    sys.exit(0)
if a.write:
    open(dst, 'w').write(text[:begin] + expected + text[end:])
    print(f'wrote {dst}')
    sys.exit(0)
sys.stdout.writelines(difflib.unified_diff(expected.splitlines(True), current.splitlines(True), 'AnyPS5 VulkanDevice.hpp', 'MetalDevice.hpp'))
sys.exit(1)
