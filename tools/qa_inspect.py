"""Optional, non-gating visual QA early-warning detector via Gemini Decision 2 API.

Intended as a fast first-pass check when visual inspection is helpful. Results
are advisory only (exit 0 unless `--strict` is passed) because API model outputs
can drift over time, and missing credentials cleanly skip with exit 0 so
collaborators without a Gemini key are never blocked.

Usage:
    python tools/qa_inspect.py --panel-dir <dir> --out <dir>
    python tools/qa_inspect.py --panel-dir <dir> --dry-run
    python tools/qa_inspect.py img1.jpg img2.jpg --out <dir>
"""
from __future__ import annotations

import argparse
import base64
import json
import os
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / '.build' / 'deps'))

from PIL import Image  # noqa: E402

ENDPOINT = 'https://generativelanguage.googleapis.com/v1beta/decisions'
MODEL = 'gemini-decision-2'
PRICE_PER_1M_INPUT_USD = 0.10
DEFAULT_KEY_PATH = ROOT / '.build' / '.gemini_key'

CRITERIA_11 = [
    '0: Severe visual regression or broken rendering across panels',
    '10: Major artifacts (heavy banding, clipped clouds, or washed-out shading)',
    '20: Clear visual defects that degrade cloud realism or consistency',
    '30: Noticeable flaws in several panels (blur, speckle, or seam issues)',
    '40: Acceptable macro shape but visible contrast or edge regressions',
    '50: Mixed; some panels clean while others show clear visual tells',
    '60: Mostly clean; minor edge noise or slight contrast softening',
    '70: Clean volumetric clouds; only minor close-up imperfections',
    '80: Strong visual fidelity matching reference shading and depth',
    '90: Very clean, crisp clouds and shadows with no visible defects',
    '100: Flawless match to reference lighting, crevice depth, and silhouettes',
]

DEFECT_PROBES: dict[str, dict[str, str]] = {
    'washed_out_crevices': {
        'type': 'noul',
        'instructions': (
            'Do candidate cloud faces look noticeably washed out, flattened, or '
            'lacking dark internal crevice self-shadowing compared to baseline/reference?'
        ),
    },
    'banding_or_striping': {
        'type': 'noul',
        'instructions': (
            'Are there visible horizontal bands, corduroy stripes, stair-stepping, '
            'or concentric contour rings across the cloud decks or walls?'
        ),
    },
    'ringing_or_halos': {
        'type': 'noul',
        'instructions': (
            'Are there sharpening halos, dark/bright ringing fringes, or ghosting '
            'artifacts along cloud silhouettes?'
        ),
    },
    'clipped_or_missing_clouds': {
        'type': 'noul',
        'instructions': (
            'Are substantial cloud formations, overhangs, or distant banks '
            'clipped, missing, or cut off in the candidate compared to baseline/reference?'
        ),
    },
    'horizon_or_tile_seams': {
        'type': 'noul',
        'instructions': (
            'Are there hard horizontal slits, horizon discontinuities, or '
            'rectangular tile/volume boundary seams visible in the sky or clouds?'
        ),
    },
    'grainy_edge_speckle': {
        'type': 'noul',
        'instructions': (
            'Do cloud edges suffer from heavy salt-and-pepper grain, noisy speckle, '
            'or stippled dithering artifacts?'
        ),
    },
    'excessive_micro_crumbs': {
        'type': 'noul',
        'instructions': (
            'Are clear sky/ocean regions cluttered with distracting detached tiny '
            'floating dust flecks or micro-crumbs?'
        ),
    },
}

POSITIVE_PROBES: dict[str, dict[str, str]] = {
    'candidate_matches_or_beats_baseline': {
        'type': 'noul',
        'instructions': (
            'Overall across these comparison strips (left=baseline/reference, '
            'candidate beside it, right=6x diff), does the candidate match or '
            'improve upon the baseline without visual regressions?'
        ),
    },
}


def find_api_key(key_path: Path) -> str | None:
    if key_path.exists():
        key = key_path.read_text(encoding='utf-8').strip()
        if key:
            return key
    env_key = os.environ.get('GEMINI_API_KEY', '').strip()
    return env_key or None


def pack_contact_grids(images: list[Path], out_dir: Path, max_width: int = 0, max_grids: int = 3) -> list[tuple[str, Path, list[str]]]:
    """Stack wide comparison strips vertically into 1..max_grids JPEGs (max_width=0 keeps original width)."""
    out_dir.mkdir(parents=True, exist_ok=True)
    replay = [p for p in images if p.stem.startswith('replay_')]
    detail = [p for p in images if p.stem.startswith('detail')]
    cons = [p for p in images if p.stem.startswith('cons_')]
    other = [p for p in images if p not in replay and p not in detail and p not in cons]

    groups: list[tuple[str, list[Path]]] = []
    if replay:
        groups.append(('replay_panels', replay))
    if detail or cons:
        groups.append(('stock_detail_consistency', detail + cons))
    if other:
        groups.append(('other_panels', other))

    while len(groups) > max_grids:
        n1, p1 = groups[-2]
        n2, p2 = groups[-1]
        groups[-2] = (f'{n1}_{n2}', p1 + p2)
        groups.pop()

    packed: list[tuple[str, Path, list[str]]] = []
    for gname, paths in groups:
        resized: list[Image.Image] = []
        names: list[str] = []
        for p in paths:
            im = Image.open(p).convert('RGB')
            if max_width > 0 and im.width > max_width:
                nh = max(1, int(round(im.height * (max_width / im.width))))
                im = im.resize((max_width, nh), Image.BILINEAR)
            resized.append(im)
            names.append(p.name)
        w = max(im.width for im in resized)
        pad = 6
        total_h = sum(im.height + pad for im in resized) + pad
        canvas = Image.new('RGB', (w, total_h), (16, 16, 20))
        y = pad
        for im in resized:
            canvas.paste(im, (0, y))
            y += im.height + pad
        grid_path = out_dir / f'grid_{gname}.jpg'
        canvas.save(grid_path, quality=90)
        packed.append((gname, grid_path, names))
    return packed


def call_decisions(api_key: str, payload: dict[str, Any], max_retries: int = 4) -> dict[str, Any]:
    data = json.dumps(payload).encode('utf-8')
    last_err = ''
    for attempt in range(max_retries):
        req = urllib.request.Request(
            ENDPOINT,
            data=data,
            method='POST',
            headers={
                'Content-Type': 'application/json',
                'x-goog-api-key': api_key,
            },
        )
        t0 = time.perf_counter()
        try:
            with urllib.request.urlopen(req, timeout=90) as resp:
                dt = time.perf_counter() - t0
                return {'ok': True, 'latency_s': round(dt, 3), 'raw': json.loads(resp.read().decode('utf-8'))}
        except urllib.error.HTTPError as e:
            dt = time.perf_counter() - t0
            body = e.read().decode('utf-8', errors='replace')
            last_err = f'HTTP {e.code}: {body[:200]}'
            if e.code in (429, 500, 502, 503, 504) and attempt + 1 < max_retries:
                time.sleep(min(15.0, 2.0 ** attempt))
                continue
            return {'ok': False, 'latency_s': round(dt, 3), 'error': last_err}
        except Exception as e:
            last_err = f'{type(e).__name__}: {e}'
            if attempt + 1 < max_retries:
                time.sleep(min(15.0, 2.0 ** attempt))
                continue
            return {'ok': False, 'latency_s': 0.0, 'error': last_err}
    return {'ok': False, 'latency_s': 0.0, 'error': last_err}


def main() -> int:
    ap = argparse.ArgumentParser(description='Optional non-gating Decision 2 visual QA detector.')
    ap.add_argument('--panel-dir', type=Path, default=None, help='Directory of comparison sheet images.')
    ap.add_argument('--out', type=Path, default=None, help='Output directory for grids and report (default: <panel-dir>/../qa).')
    ap.add_argument('--key-file', type=Path, default=DEFAULT_KEY_PATH, help='Path to Gemini API key file.')
    ap.add_argument('--resolution', choices=('low', 'medium', 'high'), default='high')
    ap.add_argument('--max-width', type=int, default=0, help='Max grid width in px (0 = original resolution).')
    ap.add_argument('--max-grids', type=int, default=3)
    ap.add_argument('--warn-thresh', type=float, default=0.30)
    ap.add_argument('--fail-thresh', type=float, default=0.55)
    ap.add_argument('--strict', action='store_true', help='Return exit 1 on FAIL (default: non-gating exit 0).')
    ap.add_argument('--dry-run', action='store_true', help='Pack grids and print summary without calling API.')
    ap.add_argument('images', nargs='*', type=Path, help='Optional explicit image paths.')
    args = ap.parse_args()

    if not args.images and args.panel_dir is None:
        ap.error('Specify --panel-dir <dir> or one or more image paths.')

    imgs = list(args.images) if args.images else sorted(args.panel_dir.glob('*.jpg')) + sorted(args.panel_dir.glob('*.png'))
    if not imgs:
        print(f'SKIP: no panel images found in {args.panel_dir}')
        return 0

    out_dir = args.out or ((args.panel_dir.parent / 'qa') if args.panel_dir else (BUILD_QA_FALLBACK := ROOT / '.build' / 'qa'))
    grids = pack_contact_grids(imgs, out_dir, max_width=args.max_width, max_grids=args.max_grids)

    if args.dry_run:
        print(f'DRY RUN: {len(imgs)} images -> {len(grids)} grids (1 API call, resolution={args.resolution}, max_width={args.max_width})')
        for gname, gpath, names in grids:
            print(f'  {gpath} ({gpath.stat().st_size/1024:.1f} KB): {len(names)} panels')
        return 0

    api_key = find_api_key(args.key_file)
    if not api_key:
        print(f'SKIP: no Gemini API key found at {args.key_file} or GEMINI_API_KEY (optional early-warning check).')
        return 0

    input_blocks: list[dict[str, Any]] = [
        {
            'type': 'text',
            'text': (
                'You are a graphics QA reviewer inspecting side-by-side volumetric cloud '
                'comparison strips. Each horizontal strip shows baseline/reference on the left, '
                'candidate next to it, optional 160-step reference, and a 6x amplified diff on the right. '
                'Judge whether the candidate preserves cloud structure, crevice shading, and silhouettes '
                'without banding, ringing, clipping, seams, or washed-out contrast.'
            ),
        }
    ]
    for idx, (gname, gpath, names) in enumerate(grids, 1):
        input_blocks.append({'type': 'text', 'text': f'Grid {idx} ({gname}): ' + ', '.join(names)})
        b64 = base64.b64encode(gpath.read_bytes()).decode('ascii')
        input_blocks.append({
            'type': 'image',
            'data': b64,
            'mime_type': 'image/jpeg',
            'resolution': args.resolution,
        })

    questions: dict[str, Any] = {
        'overall_quality_score': {
            'type': 'score',
            'instructions': (
                'Across all attached cloud comparison grids, rate 0-100 the overall visual '
                'quality and fidelity of the candidate compared to baseline/reference.'
            ),
            'criteria': CRITERIA_11,
        },
        **POSITIVE_PROBES,
        **DEFECT_PROBES,
    }
    payload = {'model': MODEL, 'input': input_blocks, 'questions': questions}

    res = call_decisions(api_key, payload)
    if not res['ok']:
        (out_dir / 'qa_error.json').write_text(json.dumps(res, indent=2), encoding='utf-8')
        print(f"WARN: Decision 2 API unavailable ({res.get('error')}); skipping non-gating check.")
        return 1 if args.strict else 0

    raw = res['raw']
    ans = raw.get('answers', {})
    usage = raw.get('usage', {})
    in_tok = int(usage.get('total_input_tokens', 0))
    cost_usd = (in_tok / 1_000_000.0) * PRICE_PER_1M_INPUT_USD

    score = round(ans['overall_quality_score']['score'] * 10.0, 1) if 'overall_quality_score' in ans else -1.0
    match_prob = round(ans['candidate_matches_or_beats_baseline']['noul'], 4) if 'candidate_matches_or_beats_baseline' in ans else -1.0
    defects = {k: round(ans[k]['noul'], 4) for k in DEFECT_PROBES if k in ans}

    warns = [k for k, v in defects.items() if args.warn_thresh <= v < args.fail_thresh]
    fails = [k for k, v in defects.items() if v >= args.fail_thresh]
    verdict = 'ALERT' if fails else ('WARN' if warns else 'OK')

    report = {
        'timestamp': time.strftime('%Y-%m-%dT%H:%M:%S%z'),
        'model': MODEL,
        'resolution': args.resolution,
        'max_width': args.max_width,
        'latency_s': res['latency_s'],
        'input_tokens': in_tok,
        'cost_usd': round(cost_usd, 6),
        'grids': [{'name': g, 'file': str(p), 'panels': ns} for g, p, ns in grids],
        'verdict': verdict,
        'overall_quality_score': score,
        'candidate_matches_or_beats_baseline': match_prob,
        'defects': defects,
        'warns': warns,
        'fails': fails,
    }
    (out_dir / 'qa_report.json').write_text(json.dumps(report, indent=2), encoding='utf-8')

    md_lines = [
        f'# Visual QA Early-Warning ({verdict}, advisory)',
        f'- Model: `{MODEL}` (`resolution={args.resolution}`, `max_width={args.max_width}`, `1` call, `{in_tok}` input tokens, `~${cost_usd:.5f}`, `{res["latency_s"]}s`)',
        f'- Overall quality score: **{score} / 100**',
        f'- Matches or beats baseline: **{match_prob:.3f}**',
        '',
        '| Defect probe | Probability | Status |',
        '|---|---:|---|',
    ]
    for k, v in sorted(defects.items(), key=lambda kv: -kv[1]):
        st = 'ALERT' if v >= args.fail_thresh else ('WARN' if v >= args.warn_thresh else 'OK')
        md_lines.append(f'| `{k}` | {v:.4f} | {st} |')
    if fails or warns:
        md_lines.append('\n> Early-warning signal only — inspect flagged 1:1 crops directly.')
    summary_md = '\n'.join(md_lines) + '\n'
    (out_dir / 'qa_summary.md').write_text(summary_md, encoding='utf-8')
    print(summary_md)
    return 1 if (args.strict and verdict == 'ALERT') else 0


if __name__ == '__main__':
    raise SystemExit(main())
