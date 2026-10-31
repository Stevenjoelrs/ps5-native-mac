#!/usr/bin/env python3
# The runtime's libSceAgcDriver front (Submit/Eq/Resource/State, libSceVideoOut, libSceAgc) and the AnyPS5 driver gfx
# links under it (item GX-CP-DRIVER-WIRE) meet at these headers. The runtime compiles against its copies (AnyPS5
# @5507642), the driver against AnyPS5 @7181fe9 (gfx's ANYPS5_ROOT): they must be identical, or the two sides disagree
# on a type layout or a signature at the link. Presentation.hpp is the one deliberate difference: gfx compiles against
# the runtime's Vulkan-free version (metal/runtime_abi, GX-VIDEOOUT-FLIP), so it is not compared here.
# SPDX-License-Identifier: GPL-2.0-only
import argparse, filecmp, os, re, sys
ap = argparse.ArgumentParser()
ap.add_argument('--anyps5', required=True)
ap.add_argument('--runtime', required=True)
a = ap.parse_args()
# SceTypes.hpp is the runtime's catch-all of guest ABI types and legitimately diverges from AnyPS5 in declarations
# the driver never sees (e.g. the SaveData layouts fixed by REVIEW_MEDIA S1/S2). The driver TUs read the runtime copy
# anyway (the runtime tree is ahead of AnyPS5 on the driver include path, DRIVER_BUILD.md); what must agree is what
# the driver/runtime interface uses: these declarations, compared token for token.
PARTIAL = {'SceTypes.hpp': (r'using KernelEqueue\b[^;]*;', r'struct Packet\s*\{')}

def declaration(text, pattern):
    m = re.search(pattern, text)
    if not m: return None
    if not m.group(0).endswith('{'): return m.group(0)
    depth, i = 0, m.start()
    while i < len(text):
        depth += text[i] == '{'
        depth -= text[i] == '}'
        i += 1
        if depth == 0 and text[i - 1] == '}': break
    end = text.index(';', i)
    return ' '.join(re.sub(r'//[^\n]*', '', text[m.start():end + 1]).split())

CONTRACT = [  # (runtime path under runtime/, AnyPS5 path under core/libs/)
    ('prx/common/include/SceTypes.hpp', 'SceTypes.hpp'),          # Packet, KernelEqueue (declarations only, PARTIAL)
    ('prx/common/include/SceShaders.hpp', 'SceShaders.hpp'),      # Shader, ShaderRegister
] + [(f'prx/libSceAgcDriver/{p}', f'prx/libSceAgcDriver/{p}') for p in (
    'Execution/include/Driver.hpp',                 # AgcDriver::Submit, shader hooks, WaitIdle/Shutdown
    'Execution/include/ShaderPreparationScope.hpp', # Begin/Commit/EndShaderPreparation
    'Execution/include/VideoOutput.hpp',            # IVideoOutput, FlipInfo, flip packet header
    'Execution/include/DisplayBuffer.hpp',
    'Execution/include/GuestMemory.hpp',            # AgcDriverCheckGuestMemory / StoreGuestLabel users
    'Execution/include/AspectFit.hpp',
    'Execution/include/ToneMapLuminance.hpp',
    'Eq/include/Event.hpp',                         # AgcDriverDeliverEopInterrupt
)]
bad = 0
for r, x in CONTRACT:
    rp, xp = os.path.join(a.runtime, r), os.path.join(a.anyps5, 'core', 'libs', x)
    if not os.path.exists(rp) or not os.path.exists(xp):
        print(f'MISSING {rp if not os.path.exists(rp) else xp}'); bad += 1; continue
    if x in PARTIAL:
        rt, xt = open(rp).read(), open(xp).read()
        same = all(declaration(rt, d) is not None and declaration(rt, d) == declaration(xt, d) for d in PARTIAL[x])
    else:
        same = filecmp.cmp(rp, xp, shallow=False)
    print(f'{"same" if same else "DIFFERS"} {r}')
    bad += 0 if same else 1
print(f'{len(CONTRACT)} contract headers, {bad} mismatch(es)')
sys.exit(1 if bad else 0)
