#!/usr/bin/env python3
"""PS5/PS4 NID of a symbol name (same algorithm as AnyPS5 core/libs/nid/src/NidCompute.cpp).
Usage: nid.py NAME...   prints "<nid> <name>" per name."""
import hashlib, sys

SUFFIX = bytes([0x51, 0x8D, 0x64, 0xA6, 0x35, 0xDE, 0xD8, 0xC1, 0xE6, 0xB0, 0x39, 0xB1, 0xC3, 0xE5, 0x52, 0x30])
ALPHABET = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-"

def nid(name: str) -> str:
    d = hashlib.sha1(name.encode() + SUFFIX).digest()[:8][::-1]
    v = int.from_bytes(d, 'big') << 2          # 64 bits -> 11 base64 digits (66 bits, low 2 zero)
    return ''.join(ALPHABET[(v >> (6 * (10 - i))) & 0x3F] for i in range(11))

if __name__ == '__main__':
    assert nid('__tls_get_addr') == 'vNe1w4diLCs', nid('__tls_get_addr')
    for n in sys.argv[1:]:
        print(nid(n), n)
