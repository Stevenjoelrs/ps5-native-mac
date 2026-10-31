#!/usr/bin/env bash
# ldr-import-report --imports-json: classification of an imports.json (mac/ps5elf.py format) against a manifest.
#   run_import_report_json.sh <ldr-import-report> <fixture dir with test_manifest.tsv> <tests/data> <mac>
set -euo pipefail
tool=$1; fx=$2; data=$3; mac=$4
out=$("$tool" --imports-json "$data/imports_mini.json" --manifest "$fx/test_manifest.tsv" --nid-names "$fx/hostnames.txt")
echo "$out"
fail=0
check() { if grep -qE "$1" <<< "$out"; then echo "PASS $2"; else echo "FAIL $2"; fail=1; fi; }
check '^== eboot.bin: 7 imports, host 3, host-partial 0, host-needs-R4 1, host-abort 0, guest 2, MISSING 1$' "eboot totals"
check '^== sce_module/libc.prx: 1 imports, host 1,' "libc.prx totals (a module never binds to itself)"
check 'host-needs-R4 +libkernel +[^ ]+ +ldr_test_struct_arg' "struct-by-value export needs R-4"
check 'MISSING +libkernel +[^ ]+ +ldr_test_missing' "missing import listed"
check '^total: 2 modules, 8 imports, host 4, host-partial 0, host-needs-R4 1, host-abort 0, guest 2, MISSING 1 \(1 distinct' "grand total"
# ldr_test_internal is libSceLibcInternal: libc.prx exports the NID as library libc, so it is host, not guest
"$tool" --imports-json "$data/imports_mini.json" --manifest "$fx/test_manifest.tsv" --format tsv --module eboot.bin > /dev/null
md=$("$tool" --imports-json "$data/imports_mini.json" --manifest "$fx/test_manifest.tsv" --format md)
grep -q '^| libSceLibcInternal | 1 | 1 | 0 | 0 | 0 | 0 | 0 |$' <<< "$md" && echo "PASS md: libSceLibcInternal host" || { echo "FAIL md table"; fail=1; }
# manifest format 2 (prx_manifest.py today: + abi, link) classifies exactly as format 1; the field count must match
# the header's format
awk -F'\t' 'BEGIN{OFS="\t"} /^# ldr-prx-manifest 1/{print "# ldr-prx-manifest 2"; next} /^#/{print; next} {print $0, "", ""}' "$fx/test_manifest.tsv" > "$fx/test_manifest2.tsv"
out2=$("$tool" --imports-json "$data/imports_mini.json" --manifest "$fx/test_manifest2.tsv" --nid-names "$fx/hostnames.txt")
[ "$out2" = "$out" ] && echo "PASS manifest format 2 == format 1" || { echo "FAIL manifest format 2"; fail=1; }
awk -F'\t' 'BEGIN{OFS="\t"} /^#/{print; next} {print $0, "", ""}' "$fx/test_manifest.tsv" > "$fx/test_manifest_bad.tsv"
if "$tool" --imports-json "$data/imports_mini.json" --manifest "$fx/test_manifest_bad.tsv" 2> "$fx/m2.err"; then echo "FAIL 9 fields under format 1 accepted"; fail=1
else grep -q "expected 7 tab-separated fields (format 1)" "$fx/m2.err" && echo "PASS 9 fields under format 1 refused" || { echo "FAIL wrong error"; cat "$fx/m2.err"; fail=1; }; fi
# malformed input is an error with an offset, never a partial report
echo '{"eboot.bin": {"imports": {"libc": [{"nid": "x", }]}}}' > "$fx/bad.json"
if "$tool" --imports-json "$fx/bad.json" 2> "$fx/bad.err"; then echo "FAIL malformed json accepted"; fail=1; else grep -q "json: .* at byte" "$fx/bad.err" && echo "PASS malformed json refused" || { echo "FAIL no offset"; fail=1; }; fi
# the real game's dump (read as data): guest-first binding gives the eboot its 942 NpCppWebApi + 225 libc imports,
# and __stack_chk_guard is the loader built-in, not MISSING
if [ -f "$mac/imports.json" ]; then
  g=$("$tool" --imports-json "$mac/imports.json" --module eboot.bin)
  grep -qE '^== eboot.bin: 2057 imports, host 2, .* guest 1167, ' <<< "$g" && echo "PASS game eboot: 1167 guest, 2 loader built-ins (__tls_get_addr, __stack_chk_guard)" || { echo "FAIL game eboot"; echo "$g" | head -3; fail=1; }
  grep -qE '^  libSceNpCppWebApi +942  guest 942$' <<< "$g" && echo "PASS game NpCppWebApi 942 guest" || { echo "FAIL NpCppWebApi"; fail=1; }
  grep -qE '^  libc +225  guest 225$' <<< "$g" && echo "PASS game libc 225 guest" || { echo "FAIL libc"; fail=1; }
else
  echo "SKIP game dump (no $mac/imports.json)"
fi
exit $fail
