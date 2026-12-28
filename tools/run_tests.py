"""Unified test runner for ASVC with explicit CLI shader cache and CPU/GPU pipelining.

Defaults to `--divisor 2 --steps 32` without full native reference sweeps or deprecated
legacy procedural Earth checks unless explicitly requested.

Examples:
    python tools/run_tests.py
    python tools/run_tests.py --regressions-only
    python tools/run_tests.py --workers 1
    python tools/run_tests.py --divisor 1,2,3,4 --steps 32,48,96 --with-ref160
    python tools/run_tests.py --only-replay --res 1920x1080 --tag laptop
    python tools/run_tests.py --with-legacy-earth --no-shader-cache
"""
from __future__ import annotations

import argparse
import hashlib
import os
from concurrent.futures import Future, ThreadPoolExecutor
import subprocess
import sys
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BUILD = ROOT / '.build'
_PRINT_LOCK = threading.Lock()
# Cape ROIs depend on the specific weather and start date, not just ASVR format.
ANNUAL_SHA256 = '1e65c1f60a3fc709e15833fecf9bbaf86edaec1d6eaf49d5a24543ca20968b6b'


def annual_weather(path: Path) -> bool:
    digest = hashlib.sha256()
    with path.open('rb') as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b''):
            digest.update(chunk)
    return digest.hexdigest() == ANNUAL_SHA256


def default_snapshot() -> Path:
    for path in (BUILD / 'replay/earth_1962_1963.asvr',
                 ROOT / 'GameData/AlSloppyVolumetricClouds/PluginData/Weather/era5_1962_1963.asvr'):
        if path.is_file():
            return path
    return BUILD / 'replay/earth.bin'


def replay_budget(log: Path) -> list[str]:
    """Rank expensive views first. Several saved ticks share one timing window."""
    timings = {}
    for line in log.read_text(encoding='utf-8').splitlines():
        fields = line.split()
        if len(fields) < 4:
            continue
        name, mean, p95, grid = fields[:4]
        if not (grid.startswith('grid_changes=') or
                (len(fields) >= 5 and grid.count('/') == 3 and fields[4].startswith('t'))):
            continue
        timings[name] = float(mean), float(p95)
    rows = []
    for name, (mean, p95) in sorted(timings.items(), key=lambda item: -max(item[1])):
        worst = max(mean, p95)
        priority = 'PRIORITY' if worst > 16 else 'TRADE' if worst < 10 else 'WATCH'
        rows.append(f'{priority:8s} {name:21s} mean {mean:6.2f} ms   p95 {p95:6.2f} ms')
    return rows


def clear_budget(log: Path) -> list[str]:
    """Use the same 16 timed frames and nearest-rank p95 as the Cape checks."""
    tracks = {name: {} for name in ('still', 'turn', 'low', 'below')}
    for line in log.read_text(encoding='utf-8').splitlines():
        f = line.split()
        if len(f) == 10 and f[0] in tracks and 4 <= int(f[1]) < 20:
            tracks[f[0]][int(f[1])] = float(f[3]), float(f[7])
    rows = []
    for name, samples in tracks.items():
        if len(samples) != 16:
            raise ValueError(f'Incomplete clear-sky track {name}. Rebuild tests/replay_atlas.cpp.')
        total, march = zip(*samples.values())
        rows.append(f'CONTROL  clear_{name:15s} mean {sum(total)/16:6.2f} ms   '
                    f'p95 {max(total):6.2f} ms   March {sum(march)/16:6.2f} ms')
    return rows


def run_step(name: str, cmd: list[str], log_path: Path | None = None) -> tuple[str, int, float]:
    t0 = time.perf_counter()
    with _PRINT_LOCK:
        print(f'=== {name} ===', flush=True)
    proc = subprocess.run(cmd, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    dt = time.perf_counter() - t0
    if log_path is not None:
        log_path.parent.mkdir(parents=True, exist_ok=True)
        log_path.write_text(proc.stdout, encoding='utf-8')
    lines = [ln for ln in proc.stdout.splitlines() if ln.strip()]
    tail = lines[-30:] if proc.returncode != 0 else lines[-4:]
    with _PRINT_LOCK:
        for ln in tail:
            print(f'  {ln}')
        print(f'>>> {name}: exit={proc.returncode} ({dt:.1f}s)', flush=True)
    return name, proc.returncode, dt


def validate_legacy_earth(cache_dir: Path | None, log_path: Path) -> tuple[str, int, float]:
    """[DEPRECATED] Compile-validate legacy procedural ASVC_EARTH shaders."""
    cache_arg = str(cache_dir) if cache_dir else ''
    # Use the same shader source, native library and error reporting as the release build.
    code = """
import ctypes, sys
import build

dll = ctypes.CDLL(str(build.NATIVE))
dll.SetShaderCache.argtypes = [ctypes.c_char_p]
dll.SetShaderCache(sys.argv[1].encode('utf-8') or None)
build.validate()
"""
    return run_step('legacy_earth_validate', [sys.executable, '-c', code, cache_arg], log_path)


def main() -> int:
    ap = argparse.ArgumentParser(description='Fast unified ASVC test runner (defaults: --divisor 2 --steps 32).')
    ap.add_argument('--divisor', default='2', help='Benchmark/consistency divisor(s), comma-separated (default: 2).')
    ap.add_argument('--steps', default='32', help='Sequence/consistency/flight step budget(s), comma-separated (default: 32).')
    ap.add_argument('--res', default='2560x1440', help='Replay flight-bench resolution WxH (default: 2560x1440).')
    ap.add_argument('--workers', type=int, default=4,
                    help='Max parallel CPU workers for Phase 1 quality checks (1 = fully sequential; Phase 2 profiling always runs isolated).')
    ap.add_argument('--shader-cache', type=Path, default=BUILD / 'shader_cache',
                    help='Directory for DXBC disk cache passed via CLI (default: .build/shader_cache).')
    ap.add_argument('--no-shader-cache', action='store_true', help='Disable DXBC disk cache.')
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
    ap.add_argument('--tag', default='latest', help='Output tag under .build/runs/<tag>/ (default: latest).')
    ap.add_argument('--keep-captures', action='store_true',
                    help='Keep disposable raw .rgba/.png captures after checks finish (default: auto-prune).')
    ap.add_argument('--snapshot', type=Path,
                    help='Replay path (local annual stream, bundled stream, then earth.bin).')
    group = ap.add_mutually_exclusive_group()
    group.add_argument('--regressions-only', action='store_true',
                       help='Run settings, shader loading and recent flight/map regressions only.')
    group.add_argument('--skip-regressions', action='store_true',
                       help='Skip settings, loading and dedicated replay regressions.')
    ap.add_argument('--with-soft-mix', action='store_true',
                    help='Also check the opt-in mode 3 bank and shadow (separate shader cache entries).')
    ap.add_argument('--baseline-bench', type=Path, default=None,
                    help='Optional baseline bench.log for delta comparison summary.')
    ap.add_argument('--qa', action='store_true',
                    help='Run optional non-gating Decision 2 visual triage on <out_dir>/panel if present.')
    args = ap.parse_args()
    if args.skip_replay and (args.only_replay or args.regressions_only or args.with_soft_mix):
        ap.error('Requested replay tests conflict with --skip-replay')
    if args.skip_regressions and args.with_soft_mix:
        ap.error('--with-soft-mix requires regression checks')
    if args.regressions_only and (args.only_replay or args.with_ref160 or args.with_legacy_earth):
        ap.error('--regressions-only is a standalone suite')
    if args.no_shader_cache and (args.regressions_only or args.with_soft_mix):
        ap.error('Dedicated replay cases require the shared shader cache')

    BUILD.mkdir(parents=True, exist_ok=True)
    if (BUILD / 'deps').is_dir():
        sys.path.insert(0, str(BUILD / 'deps'))
    if str(ROOT) not in sys.path:
        sys.path.insert(0, str(ROOT))

    out_dir = BUILD / 'runs' / args.tag
    out_dir.mkdir(parents=True, exist_ok=True)

    # Nested output tags are useful for comparisons. Filenames only use the leaf.
    tag = out_dir.name
    noise_path = BUILD / 'billow.raw'
    expected_noise_size = 128 ** 3 * 4
    if not noise_path.is_file() or noise_path.stat().st_size != expected_noise_size:
        try:
            from tools.bake import bake
            bake().tofile(noise_path)
            print(f'Baked {noise_path.relative_to(ROOT)} ({expected_noise_size / (1024 * 1024):.1f} MB)', flush=True)
        except Exception as exc:
            print(f'ERROR: failed to auto-bake {noise_path.relative_to(ROOT)}: {exc}', file=sys.stderr)
            print('Install dependencies (pip install -r requirements.txt) — see docs/development.md.', file=sys.stderr)
            return 1

    cache_dir: Path | None = None
    cache_flags: list[str] = []
    if not args.no_shader_cache:
        cache_dir = args.shader_cache
        cache_dir.mkdir(parents=True, exist_ok=True)
        cache_flags = ['--shader-cache', str(cache_dir)]

    render_path = BUILD / 'render.exe'
    replay_path = BUILD / 'replay_atlas.exe'
    native_path = BUILD / 'asvc-native.dll'
    render_exe = str(render_path)
    replay_exe = str(replay_path)
    first_step = args.steps.split(',')[0].strip() or '32'
    first_div = args.divisor.split(',')[0].strip() or '2'
    snap = args.snapshot or default_snapshot()
    if not snap.is_absolute():
        snap = ROOT / snap

    need_stock = not (args.only_replay or args.regressions_only)
    need_replay = not args.skip_replay

    missing_bins: list[str] = []
    if need_stock and not render_path.is_file():
        missing_bins.append('.build/render.exe (build via `python build.py --test` or zig c++ — see docs/development.md)')
    if need_replay and snap.is_file() and not replay_path.is_file():
        missing_bins.append('.build/replay_atlas.exe (build via zig c++ or pass --skip-replay — see docs/development.md)')
    check_setup = not (args.only_replay or args.skip_regressions)
    if (args.with_legacy_earth or check_setup) and not native_path.is_file():
        missing_bins.append('.build/asvc-native.dll (build via `python build.py --ksp "<KSP_DIR>"`)')
    if missing_bins:
        print('ERROR: missing required build output(s):', file=sys.stderr)
        for item in missing_bins:
            print(f'  - {item}', file=sys.stderr)
        print('See docs/development.md for fresh-clone bootstrap steps.', file=sys.stderr)
        return 1

    if need_replay and not snap.is_file():
        msg = (f'replay snapshot not found at {snap} '
               '(supply the bundled annual stream with --snapshot <path>, '
               'or pass --skip-replay; see docs/development.md)')
        if args.only_replay or args.regressions_only or args.with_soft_mix or args.snapshot is not None:
            print(f'ERROR: {msg}', file=sys.stderr)
            return 1
        print(f'SKIP replay: {msg}', flush=True)
        need_replay = False

    regression_checks = need_replay and not args.skip_regressions and cache_dir is not None
    if regression_checks and replay_path.stat().st_mtime < (ROOT / 'tests/replay_atlas.cpp').stat().st_mtime:
        print('ERROR: rebuild .build/replay_atlas.exe for the current fixtures (see docs/development.md).', file=sys.stderr)
        return 1

    t_all = time.perf_counter()
    results: list[tuple[str, int, float]] = []
    cpu_futures: list[Future[tuple[str, int, float]]] = []

    # Stock captures are shared with standalone diagnostics. Preserve files
    # which this invocation did not write, especially on replay-only runs.
    stock_patterns = ('*.rgba', 'view*.png', 'detail*.png') if need_stock else ()
    unchanged = {p: p.stat().st_mtime_ns for pattern in stock_patterns for p in BUILD.glob(pattern)}

    def run_logged(name: str, cmd: list[str], log_name: str) -> int:
        res = run_step(name, cmd, out_dir / log_name)
        results.append(res)
        return res[1]

    annual = regression_checks and annual_weather(snap)
    if not annual and (args.regressions_only or args.with_soft_mix):
        print('ERROR: Cape fixtures require the bundled 1962-63 weather stream.', file=sys.stderr)
        return 1

    if check_setup:
        csc = Path(os.environ['WINDIR']) / 'Microsoft.NET/Framework64/v4.0.30319/csc.exe'
        settings = out_dir / 'settings.exe'
        compile_settings = [str(csc), '/nologo', '/optimize+', f'/out:{settings}',
                            r'src\settings.cs', r'tests\settings.cs']
        if run_logged('settings_build', compile_settings, 'settings_build.log') == 0:
            run_logged('settings', [str(settings)], 'settings.log')
        run_logged('shader_loading', [sys.executable, 'tests/check_shader_loading.py'], 'shader_loading.log')

    # Start the longest replay compilations first. One compiler per process
    # keeps the native compiler's error buffer private. Always finish with
    # normal device setup so new passes and missing cache entries get checked.
    workers = max(1, args.workers)
    if cache_dir is not None and need_replay:
        warm_start = time.perf_counter()
        replay_compile = [replay_exe, str(snap), tag, '--compile-only', *cache_flags]
        with ThreadPoolExecutor(max_workers=min(4, workers)) as pre:
            jobs = []
            if workers >= 2 and regression_checks:
                for entry in ('MarchReplay', 'Orbit', 'DirectOrbit', 'MarchLocal',
                              'Transmission', 'BakeWeather', 'LightSlice'):
                    jobs.append(pre.submit(run_step, 'warm_' + entry,
                                           [*replay_compile, '--warm-pass', entry],
                                           out_dir / f'warm_{entry}.log'))
            if need_stock:
                jobs.append(pre.submit(run_step, 'prewarm_stock',
                                       [render_exe, '--compile-only', *cache_flags],
                                       out_dir / 'prewarm_stock.log'))
            for job in jobs:
                result = job.result()
                if result[1] or not result[0].startswith('warm_'):
                    results.append(result)
        if not any(rc for _, rc, _ in results):
            run_logged('prewarm_replay', replay_compile, 'prewarm_replay.log')
        print(f'Shader setup wall time {time.perf_counter() - warm_start:.1f}s')
        if any(rc for _, rc, _ in results):
            print('Setup failed. Stopping before repeated shader loads.')
            return finish(results, out_dir, t_all)

    # Phase 1: Quality / correctness checks (CPU checkers pipelined with --workers workers).
    # Drain ALL Phase 1 workers completely before Phase 2 so timing measurements run on an idle system.
    if need_stock:
        with _PRINT_LOCK:
            print(f'--- Phase 1: quality checks (workers={workers}) ---', flush=True)
        def _submit_cpu(pool: ThreadPoolExecutor | None, name: str, cmd: list[str], log_name: str) -> None:
            if pool is not None:
                cpu_futures.append(pool.submit(run_step, name, cmd, out_dir / log_name))
            else:
                results.append(run_step(name, cmd, out_dir / log_name))

        def _run_phase1(pool: ThreadPoolExecutor | None) -> None:
            if args.with_legacy_earth:
                if pool is not None:
                    cpu_futures.append(pool.submit(validate_legacy_earth, cache_dir, out_dir / 'legacy_earth.log'))
                else:
                    results.append(validate_legacy_earth(cache_dir, out_dir / 'legacy_earth.log'))

            if not args.skip_views:
                rc1 = run_logged('views', [render_exe, *cache_flags], 'views.log')
                rc2 = run_logged('detail', [render_exe, '--detail', *cache_flags], 'detail.log')
                if rc1 == 0 and rc2 == 0:
                    _submit_cpu(pool, 'check_py', [sys.executable, 'tests/check.py'], 'check.log')

            if args.with_ref160:
                rc = run_logged('consistency_ref',
                             [render_exe, '--consistency', '--steps', first_step, '--divisor', first_div, *cache_flags],
                             'consistency_ref.log')
                if rc == 0:
                    _submit_cpu(pool, 'consistency_py',
                                [sys.executable, 'tests/check_consistency.py'], 'consistency.log')
            else:
                rc = run_logged('consistency_fast',
                             [render_exe, '--consistency-fast', '--steps', first_step, '--divisor', first_div, *cache_flags],
                             'consistency_fast.log')
                if rc == 0:
                    _submit_cpu(pool, 'consistency_py',
                                [sys.executable, 'tests/check_consistency.py', '--fast', '--workers', str(workers)],
                                'consistency.log')

            if not args.skip_flight:
                rc = run_logged('flight', [render_exe, '--flight', *cache_flags], 'flight_run.log')
                if rc == 0:
                    _submit_cpu(pool, 'flight_py', [sys.executable, 'tests/check_flight.py',
                                                    str(BUILD), str(out_dir / 'flight_run.log')], 'flight.log')

            if not args.skip_seq:
                rc = run_logged('sequences', [render_exe, '--all-seq', '--steps', args.steps, *cache_flags],
                             'sequences.log')
                if rc == 0:
                    _submit_cpu(pool, 'seq_py',
                                [sys.executable, 'tests/check_sequence.py', '--require-all', '--steps', args.steps], 'seq.log')

        if workers >= 2:
            with ThreadPoolExecutor(max_workers=workers) as cpu_pool:
                _run_phase1(cpu_pool)
                for fut in cpu_futures:
                    results.append(fut.result())
            cpu_futures.clear()
        else:
            _run_phase1(None)

    # Each case starts with fresh history. Use the existing shader cache, never
    # multiply the cold compilation cost of --no-shader-cache by the case count.
    regression_dirs = []
    if need_replay and not args.skip_regressions and cache_dir is None:
        print('SKIP dedicated replay regressions with --no-shader-cache')
    if regression_checks:
        sys.path.insert(0, str(ROOT / 'tests'))
        from isolated_clouds import CASES, write_scene

        def regression(case, weather, *flags, label=None):
            name = label or case
            folder = out_dir / 'regressions' / name
            regression_dirs.append(folder)
            run_logged(name, [replay_exe, str(weather), name, '--' + case,
                              '--out-dir', str(folder), *flags, *cache_flags], name + '.log')

        first_regression = len(results)
        closed = write_scene('closed', CASES['closed'], output_dir=out_dir)
        regression('foreground-trails', closed)
        if annual:
            regression('pad-stripes', snap)
            regression('twilight', snap)
            regression('twilight', snap, '--kerbin', label='twilight-kerbin')
            for case in ('low-map', 'zoom-continuity', 'zoom-pullback', 'zoom-grain', 'horizon-gaps',
                         'horizon-descent', 'bank-shadow'):
                regression(case, snap)
            # Preserve all three acceleration and recovery tests at full mask resolution.
            regression('flight-warp', snap, '--warp-masks-only', '--res', '320x180')
            if args.with_soft_mix:
                regression('bank-shadow', snap, '--soft-mix', label='bank-shadow-mix')
            if not any(rc for _, rc, _ in results[first_regression:]):
                from panels import regression_panel
                regression_panel(out_dir / 'regressions', args.with_soft_mix)
        else:
            print('SKIP Cape fixtures: expected the bundled 1962-63 weather stream')

    # Phase 2: Isolated profiling & timing benchmarks (strictly sequential, zero background workers).
    has_phase2 = (need_stock and (not args.skip_bench or not args.skip_motion)) or (need_replay and not args.regressions_only)
    if has_phase2:
        with _PRINT_LOCK:
            print('--- Phase 2: isolated profiling (sequential, idle CPU/GPU) ---', flush=True)
        if need_stock:
            if not args.skip_bench:
                rc = run_logged('benchmark', [render_exe, '--benchmark', '--divisor', args.divisor, *cache_flags],
                             'bench.log')
                bench_summary = BUILD / 'runs' / 'r4' / 'bench_summary.py'
                if rc == 0 and args.baseline_bench and args.baseline_bench.exists() and bench_summary.exists():
                    results.append(run_step(
                        'bench_cmp',
                        [sys.executable, str(bench_summary), str(args.baseline_bench), str(out_dir / 'bench.log')],
                        out_dir / 'bench_cmp.log'))
            if not args.skip_motion:
                run_logged('motion', [render_exe, '--motion', *cache_flags], 'motion.log')

        if need_replay:
            if not snap.exists():
                print(f'ERROR: replay snapshot not found: {snap}', file=sys.stderr)
                results.append(('replay', 1, 0.0))
            else:
                run_logged('kerbin', [replay_exe, str(snap), tag, '--kerbin',
                                   '--out-dir', str(out_dir / 'replay'), *cache_flags], 'kerbin.log')
                replay_out = out_dir / 'replay'
                cmd = [
                    replay_exe, str(snap), tag, '--all',
                    '--out-dir', str(replay_out),
                    '--steps', first_step,
                    '--divisor', first_div,
                    '--res', args.res,
                    *cache_flags,
                ]
                if not args.with_ref160:
                    cmd.append('--no-ref')
                if run_logged('replay', cmd, 'replay.log') == 0:
                    rows = replay_budget(out_dir / 'replay.log')
                    # Keep compiler counts separate from GPU timing rows.
                    lines = (out_dir / 'replay.log').read_text(encoding='utf-8').splitlines()
                    rows.extend(dict.fromkeys(line for line in lines if line.startswith('DXBC March')))
                    # Run a real empty weather stream through the normal replay shader.
                    sys.path.insert(0, str(ROOT / 'tests'))
                    from isolated_clouds import CASES, write_scene
                    clear = write_scene('clear', CASES['clear'], output_dir=out_dir)
                    if run_logged('clear', [
                        replay_exe, str(clear), tag, '--clear-control',
                        '--out-dir', str(out_dir / 'clear'), '--steps', first_step,
                        '--divisor', first_div, '--res', args.res, *cache_flags,
                    ], 'clear.log') == 0:
                        rows.extend(clear_budget(out_dir / 'clear.log'))
                    print('Replay GPU time by scene (60 FPS gives the whole frame 16.67 ms)')
                    print(*rows, sep='\n')
                    (out_dir / 'budget.txt').write_text('\n'.join(rows) + '\n', encoding='utf-8')
                    if not any('cape_turn ' in row for row in rows):
                        print('WARNING: missing fast pan. Rebuild tests/replay_atlas.cpp.')

    if args.qa:
        panel_dir = out_dir / 'panel'
        if panel_dir.exists():
            results.append(run_step(
                'qa_inspect',
                [sys.executable, 'tools/qa_inspect.py', '--panel-dir', str(panel_dir), '--out', str(out_dir / 'qa')],
                out_dir / 'qa.log'))
        else:
            print(f'SKIP qa_inspect: no panel directory at {panel_dir}')

    if not args.keep_captures:
        removed_count = 0
        removed_bytes = 0
        for pattern in stock_patterns:
            for p in BUILD.glob(pattern):
                if p.is_file() and unchanged.get(p) != p.stat().st_mtime_ns:
                    removed_bytes += p.stat().st_size
                    p.unlink(missing_ok=True)
                    removed_count += 1
        if need_replay and has_phase2:
            regression_dirs.extend([out_dir / 'replay', out_dir / 'clear'])
        for replay_dir in regression_dirs:
            if not replay_dir.exists():
                continue
            for p in replay_dir.glob('*.rgba'):
                if p.is_file():
                    removed_bytes += p.stat().st_size
                    p.unlink(missing_ok=True)
                    removed_count += 1
            if not any(replay_dir.iterdir()):
                replay_dir.rmdir()
        if removed_count:
            print(f'Cleaned {removed_count} disposable capture/build files ({removed_bytes / (1024 * 1024):.1f} MB)')

    return finish(results, out_dir, t_all)


def finish(results, out_dir, t_all):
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
    tail = f'TOTAL: {total_s:.1f}s ({total_s/60.0:.2f} min) | failed={failed}/{len(results)}'
    print(tail)
    status_lines.append(tail)
    (out_dir / 'suite_status.txt').write_text('\n'.join(status_lines) + '\n', encoding='utf-8')
    return 1 if failed else 0


if __name__ == '__main__':
    raise SystemExit(main())
