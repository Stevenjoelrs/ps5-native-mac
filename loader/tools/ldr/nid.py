"""PS5/PS4 NIDs and the base64 module/library ids used in PS5 symbol names.

NID: same algorithm as AnyPS5 core/libs/nid/src/NidCompute.cpp and runtime/prx/tools/nid.py
(SHA-1 of name + fixed suffix, first 8 bytes read little-endian, 11 base64 digits of the value shifted left by 2).

Symbol names in a PS5 dynamic symbol table are "<nid>#<library id>#<module id>"; the ids are written in the
same 64-letter alphabet, most significant digit first, without leading zero digits (Kyty EncodeId64,
AnyPS5 DeclaredImportModule).
"""
import hashlib

SUFFIX = bytes([0x51, 0x8D, 0x64, 0xA6, 0x35, 0xDE, 0xD8, 0xC1, 0xE6, 0xB0, 0x39, 0xB1, 0xC3, 0xE5, 0x52, 0x30])
ALPHABET = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-"
_DIGIT = {c: i for i, c in enumerate(ALPHABET)}


def nid(name: str) -> str:
    d = hashlib.sha1(name.encode() + SUFFIX).digest()[:8][::-1]
    v = int.from_bytes(d, 'big') << 2  # 64 bits -> 11 base64 digits (66 bits, low 2 zero)
    return ''.join(ALPHABET[(v >> (6 * (10 - i))) & 0x3F] for i in range(11))


def is_nid(s: str) -> bool:
    return len(s) == 11 and all(c in _DIGIT for c in s) and (_DIGIT[s[-1]] & 3) == 0


def encode_id(v: int) -> str:
    if not 0 <= v <= 0xFFFF:
        raise ValueError("module/library id out of range: %r" % v)
    if v < 0x40:
        return ALPHABET[v]
    if v < 0x1000:
        return ALPHABET[(v >> 6) & 0x3F] + ALPHABET[v & 0x3F]
    return ALPHABET[(v >> 12) & 0x3F] + ALPHABET[(v >> 6) & 0x3F] + ALPHABET[v & 0x3F]


def decode_id(s: str) -> int:
    if not s or len(s) > 3:
        raise ValueError("invalid module/library id %r" % s)
    v = 0
    for c in s:
        if c not in _DIGIT:
            raise ValueError("invalid module/library id %r" % s)
        v = v * 64 + _DIGIT[c]
    if v > 0xFFFF:
        raise ValueError("module/library id %r exceeds 16 bits" % s)
    return v


def split_symbol(name: str):
    """'<nid>#<lib>#<mod>' -> (nid, lib_id, mod_id); a name without '#' -> (name, None, None).
    Any other number of '#' fields is an error (fail loudly, never guess)."""
    if '#' not in name:
        return name, None, None
    parts = name.split('#')
    if len(parts) != 3 or not parts[0]:
        raise ValueError("malformed PS5 symbol name %r (expected nid#lib#module)" % name)
    return parts[0], decode_id(parts[1]), decode_id(parts[2])


if __name__ == '__main__':
    import sys
    assert nid('__tls_get_addr') == 'vNe1w4diLCs'
    for n in sys.argv[1:]:
        print(nid(n), n)
