#!/usr/bin/env python3
"""Deterministic tests for the manifest -> host export source generator."""

from __future__ import annotations

import pathlib
import subprocess
import sys
import tempfile


ROOT = pathlib.Path(__file__).resolve().parents[2]
GEN = ROOT / "tools" / "ldr" / "gen_host_exports.py"


def run(manifest: str, *extra: str) -> tuple[int, str, str]:
    with tempfile.TemporaryDirectory(prefix="ldr-host-exports-") as td:
        src = pathlib.Path(td) / "manifest.tsv"
        out = pathlib.Path(td) / "host_exports.cpp"
        src.write_text(manifest, encoding="utf-8")
        proc = subprocess.run(
            [sys.executable, str(GEN), str(src), "-o", str(out), *extra],
            text=True,
            capture_output=True,
            check=False,
        )
        return proc.returncode, proc.stdout + proc.stderr, out.read_text(encoding="utf-8") if out.exists() else ""


def main() -> int:
    manifest = """# ldr-prx-manifest 2
# test
aa111111111\tlibkernel\tadd\tfunc\timplemented\tscalar\tint (int, void *)\ti32:i32,p\tadd_nid_no_patch_cut
bb222222222\tlibkernel\tunsupported\tfunc\timplemented\tneeds-R4:varargs\tint (...)\t\tunsupported_nid_no_patch_cut
cc333333333\tlibSceUserService\tguard\tdata\timplemented\tscalar\tuint64_t\tdata\tstack_guard_nid_postfix
dd444444444\tlibkernel\tno_link\tfunc\timplemented\tscalar\tint ()\ti32:\t
"""
    rc, log, output = run(manifest)
    if rc != 0:
        print(log, file=sys.stderr)
        return 1
    required = (
        'extern "C" std::int32_t ldr_host_symbol_1(std::int32_t, void*) __asm__("add_nid_no_patch_cut");',
        'extern "C" unsigned char ldr_host_symbol_0 __asm__("stack_guard_nid_postfix");',
        'LDR_EXPORT_FUNC_ROW("aa111111111", "libkernel", ldr_host_symbol_1)',
        'LDR_EXPORT_DATA_ROW("cc333333333", "libSceUserService", ldr_host_symbol_0)',
        "kExportCount = sizeof(kExports) / sizeof(kExports[0])",
        'shtsm_generated_exports(std::size_t* count)',
    )
    for needle in required:
        if needle not in output:
            print(f"missing generated text: {needle!r}", file=sys.stderr)
            return 2
    if "unsupported_nid_no_patch_cut" in output:
        print("needs-R4 export must be omitted", file=sys.stderr)
        return 3
    if "no_link" in output:
        print("export without a linker symbol must be omitted", file=sys.stderr)
        return 3

    darwin_rc, _, darwin_output = run(manifest, "--target", "darwin")
    if darwin_rc != 0 or '__asm__("_add_nid_no_patch_cut")' not in darwin_output:
        print("Darwin user-label prefix was not generated", file=sys.stderr)
        return 4

    bad = "# ldr-prx-manifest 1\n" + "\t".join(["aa111111111", "libkernel", "add", "func", "implemented", "scalar", "int (int)"]) + "\n"
    bad_rc, _, _ = run(bad)
    if bad_rc == 0:
        print("format 1 manifest must be rejected", file=sys.stderr)
        return 5
    print("gen_host_exports: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
