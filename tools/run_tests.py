"""Unified test runner for ASVC with DXBC shader caching and explicit config flags.

Defaults to the shipping configuration (`--divisor 2`, `--steps 32`) without
160-step ground-truth or deprecated legacy procedural Earth checks unless
explicitly requested.

Examples:
    python tools/run_tests.py
    python tools/run_tests.py --divisor 1,2,3,4 --steps 32,48,96 --with-ref160
    python tools/run_tests.py --only-replay --with-ref160 --tag r6
    python tools/run_tests.py --with-legacy-earth
"""
from __future__ import annotations

import argparse
import ctypes
import os
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BUILD = ROOT / '.build'


def run_step(name: str, cmd: list[str], env: dict[str, str], log_path: Path | None = None) -> tuple[int, float]:
    t0 = time.perf_counter()
    print(f'=== {name} ===', flush=True)
    proc = subprocess.run(cmd, cwd=ROOT, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    dt = time.perf_counter() - t0
    if log_path is not None:
        log_path.parent.mkdir(parents=True, exist_ok=True)
        log_path.write_text(proc.stdout, encoding='utf-8')
    # Echo concise summary tail (or full output on failure)
    lines = [ln for ln in proc.stdout.splitlines() if ln.strip()]
    if proc.returncode != 0:
        for ln in lines[-30:]:
            print(f'  {ln}')
    else:
        for ln in lines[-6:]:
            print(f'  {ln}')
    print(f'>>> {name}: exit={proc.returncode} ({dt:.1f}s)', flush=True)
    return proc.returncode, dt


def validate_legacy_earth(env: dict[str, str], log_path: Path) -> tuple[int, float]:
    """[DEPRECATED] Compile-validate legacy procedural ASVC_EARTH shaders."""
    t0 = time.perf_counter()
    print('=== legacy_earth_validate [DEPRECATED] ===', flush=True)
    code = (
        "import ctypes, pathlib, time; "
        "dll = ctypes.CDLL(str(pathlib.Path('.build/asvc-native.dll').resolve())); "
        "dll.Validate.argtypes = [ctypes.c_char_p]; dll.Validate.restype = ctypes.c_int; "
        "dll.Report.restype = ctypes.c_char_p; "
        "src = pathlib.Path('GameData/AlSloppyVolumetricClouds/PluginData/asvc.hlsl').read_text(encoding='utf-8'); "
        "t0 = time.perf_counter(); "
        "ok = dll.Validate(('#define ASVC_EARTH 1\\n' + src).encode('utf-8')); "
        "dt = time.perf_counter() - t0; "
        "print(f'ASVC_EARTH Validate() {\"OK\" if ok else \"FAIL\"} in {dt:.2f}s'); "
        "if not ok: print(dll.Report().decode('utf-8', 'replace')); raise SystemExit(1)"
    )
    return run_step('legacy_earth_validate', [sys.executable, '-c', code], env, log_path)


def main() -> int:
    ap = argparse.ArgumentParser(description='Fast unified ASVC test runner (defaults: --divisor 2 --steps 32).')
    ap.add_argument('--divisor', default='2', help='Benchmark divisor(s), comma-separated (default: 2).')
    ap.add_argument('--steps', default='32', help='Sequence/flight step budget(s), comma-separated (default: 32).')
    ap.add_argument('--with-ref160', action='store_true',
                    help='Include 160-step ground-truth consistency and replay ref160 passes.')
    ap.add_argument('--with-legacy-earth', action='store_true',
                    help='[DEPRECATED] Compile-validate legacy procedural ASVC_EARTH shader variant.')
    ap.add_argument('--skip-replay', action='store_true', help='Skip replay_atlas.exe checks.')
    ap.add_argument('--only-replay', action='store_true', help='Run only replay_atlas.exe checks.')
    ap.add_argument('--skip-views', action='store_true', help='Skip render.exe views/detail + tests/check.py.')
    ap.add_argument('--skip-seq', action='store_true', help='Skip render.exe --all-seq + tests/check_sequence.py.')
    ap.add_argument('--skip-flight', action='store_true', help='Skip render.exe --flight + tests/check_flight.py.')
    ap.add_argument('--skip-bench', action='store_true', help='Skip render.exe --benchmark.')
    ap.add_argument('--skip-motion', action='store_true', help='Skip render.exe --motion.')
    ap.add_argument('--no-cache', action='store_true', help='Disable ASVC_SHADER_CACHE DXBC disk cache.')
    ap.add_argument('--tag', default='latest', help='Output tag under .build/runs/<tag>/ (default: latest).')
    ap.add_argument('--snapshot', default='.build/replay/earth.bin', help='ASVR replay snapshot path.')
    ap.add_argument('--baseline-bench', default='.build/runs/r5/baseline/bench.log',
                    help='Optional baseline bench.log for delta summary.')
    ap.add_argument('--qa', action='store_true', help='Run tools/qa_inspect.py on panel images if present.')
    args = ap.parse_args()

    out_dir = BUILD / 'runs' / args.tag
    out_dir.mkdir(parents=True, exist_ok=True)

    env = os.environ.copy()
    if args.no_cache:
        env.pop('ASVC_SHADER_CACHE', None)
    else:
        cache_dir = BUILD / 'shader_cache'
        cache_dir.mkdir(parents=True, exist_ok=True)
        env['ASVC_SHADER_CACHE'] = str(cache_dir)

    render_exe = str(BUILD / 'render.exe')
    replay_exe = str(BUILD / 'replay_atlas.exe')
    first_step = args.steps.split(',')[0].strip() or '32'
    first_div = args.divisor.split(',')[0].strip() or '2'

    results: list[tuple[str, int, float]] = []
    t_all = time.perf_counter()

    def record(name: str, cmd: list[str], log_name: str | None = None) -> int:
        rc, dt = run_step(name, cmd, env, out_dir / log_name if log_name else None)
        results.append((name, rc, dt))
        return rc

    if not args.only_replay:
        if args.with_legacy_earth:
            rc, dt = validate_legacy_earth(env, out_dir / 'legacy_earth.log')
            results.append(('legacy_earth_validate', rc, dt))

        if not args.skip_views:
            record('views', [render_exe], 'views.log')
            record('detail', [render_exe, '--detail'], 'detail.log')
            record('check_py', [sys.executable, 'tests/check.py'], 'check.log')

        if args.with_ref160:
            record('cons_run', [render_exe, '--consistency'], 'cons_run.log')
            record('cons_py', [sys.executable, 'tests/check_consistency.py'], 'cons.log')
        else:
            record('cons32_run', [render_exe, '--consistency32'], 'cons32_run.log')
            record('cons32_py', [sys.executable, 'tests/check_consistency.py', '--fast32'], 'cons32.log')

        if not args.skip_flight:
            record('flight_run', [render_exe, '--flight'], 'flight_run.log')
            record('flight_py', [sys.executable, 'tests/check_flight.py'], 'flight.log')

        if not args.skip_bench:
            record('benchmark', [render_exe, '--benchmark', '--divisor', args.divisor], 'bench.log')
            base_bench = ROOT / args.baseline_bench
            bench_summary = BUILD / 'runs' / 'r4' / 'bench_summary.py'
            if base_bench.exists() and bench_summary.exists() and args.divisor == '1,2,3,4':
                record('bench_cmp', [sys.executable, str(bench_summary), str(base_bench),
                                     str(out_dir / 'bench.log')], 'bench_cmp.log')

        if not args.skip_motion:
            record('motion', [render_exe, '--motion'], 'motion.log')

        if not args.skip_seq:
            record('all_seq', [render_exe, '--all-seq', '--steps', args.steps], 'all_seq.log')
            record('seq_py', [sys.executable, 'tests/check_sequence.py', '--steps', args.steps], 'seq.log')

    if not args.skip_replay:
        snap = ROOT / args.snapshot
        if not snap.exists():
            print(f'ERROR: replay snapshot not found: {snap}', file=sys.stderr)
            results.append(('replay_all', 1, 0.0))
        else:
            replay_out = out_dir / 'replay'
            cmd = [
                replay_exe, str(snap), args.tag, '--all',
                '--out-dir', str(replay_out),
                '--steps', first_step,
                '--divisor', first_div,
            ]
            if not args.with_ref160:
                cmd.append('--no-ref')
            record('replay_all', cmd, 'replay_all.log')

    if args.qa:
        panel_dir = out_dir / 'panel'
        if not panel_dir.exists():
            panel_dir = BUILD / 'runs' / 'r5' / 'panel'
        if panel_dir.exists():
            record('qa_inspect', [sys.executable, 'tools/qa_inspect.py', '--panel-dir', str(panel_dir),
                                  '--out', str(out_dir / 'qa')], 'qa.log')

    total_s = time.perf_counter() - t_all
    print('\n=== SUMMARY ===')
    status_lines = []
    failed = 0
    for name, rc, dt in results:
        line = f'{name:22s}  exit={rc}  {dt:6.1f}s'
        print(line)
        status_lines.append(line)
        if rc != 0:
            failed += 1
    summary_tail = f'TOTAL: {total_s:.1f}s ({total_s/60.0:.2f} min) | failed={failed}/{len(results)}'
    print(summary_tail)
    status_lines.append(summary_tail)
    (out_dir / 'suite_status.txt').write_text('\n'.join(status_lines) + '\n', encoding='utf-8')
    return 1 if failed else 0


if __name__ == '__main__':
    raise SystemExit(main())
