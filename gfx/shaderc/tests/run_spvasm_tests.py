#!/usr/bin/env python3
"""Hand-written SPIR-V tests for anyps5-shaderc.

Each tests/spvasm/*.spvasm file is assembled with spirv-as and run through the tool. Directives in
leading comment lines:
  ; SHADERC-EXPECT: ok | gap <code> | fail <phase>
  ; SHADERC-ARGS: <extra tool arguments>
  ; MSL-CONTAINS: <text>          (repeatable; checked against the emitted .metal)
  ; MSL-NOT-CONTAINS: <text>
  ; JSON-CONTAINS: <text>         (checked against the reflection JSON, whitespace-free)
  ; SPIRV-AS-ARGS: <args>         (default: --target-env vulkan1.3)

The MSL syntax check is always on: --no-syntax-check in SHADERC-ARGS is refused, and for every
module expected to be ok the emitted .metal is checked a second time with --check-msl, so a test
cannot pass without the check having accepted its MSL.
"""
import argparse, pathlib, shlex, subprocess, sys

def directives(path):
    out = []
    for line in path.read_text().splitlines():
        s = line.strip()
        if not s.startswith(';'):
            if s:
                break
            continue
        body = s[1:].strip()
        if ':' in body:
            key, value = body.split(':', 1)
            if key.isupper() or '-' in key:
                out.append((key.strip(), value.strip()))
    return out

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--tool', required=True)
    ap.add_argument('--spirv-as', required=True)
    ap.add_argument('--tests', required=True)
    ap.add_argument('--work', required=True)
    ap.add_argument('--clang', default=None, help='clang++ for the syntax check (passed to the tool)')
    ap.add_argument('--only', default=None)
    args = ap.parse_args()
    work = pathlib.Path(args.work)
    work.mkdir(parents=True, exist_ok=True)
    failures = []
    files = sorted(pathlib.Path(args.tests).glob('*.spvasm'))
    if args.only:
        files = [f for f in files if args.only in f.name]
    for src in files:
        d = directives(src)
        expect = [v for k, v in d if k == 'SHADERC-EXPECT']
        if len(expect) != 1:
            failures.append(f'{src.name}: needs exactly one SHADERC-EXPECT')
            continue
        expect = expect[0].split()
        as_args = next((v for k, v in d if k == 'SPIRV-AS-ARGS'), '--target-env vulkan1.3')
        spv = work / (src.stem + '.spv')
        r = subprocess.run([args.spirv_as, *shlex.split(as_args), str(src), '-o', str(spv)], capture_output=True, text=True)
        if r.returncode != 0:
            failures.append(f'{src.name}: spirv-as failed:\n{r.stderr}')
            continue
        out = work / src.stem
        cmd = [args.tool, '-o', str(out)]
        if args.clang:
            cmd += ['--clang', args.clang]
        extra = [a for k, v in d if k == 'SHADERC-ARGS' for a in shlex.split(v)]
        if '--no-syntax-check' in extra:
            failures.append(f'{src.name}: --no-syntax-check is not allowed in tests')
            continue
        cmd += extra
        if expect[0] == 'gap':
            cmd += ['--expect-gap', expect[1]]
        elif expect[0] == 'fail':
            cmd += ['--expect-fail', expect[1]]
        elif expect[0] != 'ok':
            failures.append(f'{src.name}: bad SHADERC-EXPECT {expect}')
            continue
        cmd.append(str(spv))
        r = subprocess.run(cmd, capture_output=True, text=True)
        problems = []
        if r.returncode != 0:
            problems.append('tool exit %d:\n%s%s' % (r.returncode, r.stdout, r.stderr))
        stem = ''.join(c if c.isalnum() else '_' for c in src.stem)
        msl_path = out / (stem + '.metal')
        json_path = out / (stem + '.json')
        msl = msl_path.read_text() if msl_path.exists() else ''
        js = ''.join(json_path.read_text().split()) if json_path.exists() else ''
        if expect[0] == 'ok' and r.returncode == 0:
            if not msl_path.exists():
                problems.append('no .metal written')
            else:
                check = [args.tool, '--check-msl'] + (['--clang', args.clang] if args.clang else []) + [str(msl_path)]
                c = subprocess.run(check, capture_output=True, text=True)
                if c.returncode != 0:
                    problems.append('independent --check-msl rejected the MSL:\n' + c.stdout + c.stderr)
        for k, v in d:
            if k == 'MSL-CONTAINS' and v not in msl:
                problems.append(f'MSL lacks: {v}')
            if k == 'MSL-NOT-CONTAINS' and v in msl:
                problems.append(f'MSL unexpectedly has: {v}')
            if k == 'JSON-CONTAINS' and ''.join(v.split()) not in js:
                problems.append(f'reflection lacks: {v}')
        status = 'PASS' if not problems else 'FAIL'
        print(f'{status} {src.name} ({" ".join(expect)})')
        if problems:
            failures.append(f'{src.name}:\n  ' + '\n  '.join(problems))
    print(f'{len(files)} test(s), {len(failures)} failure(s)')
    for f in failures:
        print('---', f)
    return 1 if failures else 0

if __name__ == '__main__':
    sys.exit(main())
