"""Build the standalone Windows cumulus inspector from the current checkout."""
from pathlib import Path
import argparse
import os
import re
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1]))
import build

OUT = HERE.parent / 'CloudLab'


def flight_defaults():
    cfg = (build.SOURCE/'settings.cfg.default').read_text()
    preset = re.search(r'^\s*preset\s*=\s*(\w+)', cfg, re.M)[1]
    block = re.search(r'^\s*' + preset + r'\s*\{([^}]+)', cfg, re.M)[1]
    return dict(re.findall(r'(\w+)\s*=\s*([\d.]+)', block))


def shader():
    source = (build.SOURCE / 'asvc.hlsl').read_text(encoding='utf-8')
    start = source.index('float replayCumulus(')
    # Start inside one occupied cell. Supply normalized coordinates and the
    # random traits explicitly, keeping the game's crown and erosion math.
    body = source[source.index('    float3 a=float3(xy,t);', start):
                  source.index('    // Reuse the lobe depth', start)]
    fade = source[source.index('    return smoothstep(-edge,edge,mass)', start):
                  source.index('\n}', source.index('    return smoothstep(-edge,edge,mass)', start))]
    edits = [
        ('a+=float3', 'a+=warp*(float3'),
        ('.11*(m.gbr-.5);', '.11*(m.gbr-.5));'),
        ('float mass=1-sqrt', 'adjust(head,0); adjust(arm,1); adjust(tip,2); adjust(bud,3);\n    float mass=1-sqrt'),
        ('if (mass<-.35)', 'extend(a, mass, owner, head, arm, tip, bud);\n    if (mass<-.35)'),
        ('mass+=.53', 'mass+=folds*(.53'),
        ('.17*(l.r-.49);', '.17*(l.r-.49));'),
    ]
    for old, new in edits:
        if body.count(old) != 1:
            raise ValueError('Review replayCumulus instrumentation at ' + old)
        body = body.replace(old, new)
    declarations = '\n'.join(line for line in source.splitlines() if line.startswith(
        ('Texture3D<float4> field ', 'Texture2D<float2> blueNoise ', 'SamplerState wrapLinear ', 'float4 noise3(')))
    start = source.index('float cameraPhase(')
    sampling = source[start:source.index('\n}', start) + 2]
    lab = (HERE/'lab.hlsl').read_text().replace('/* replay */', body + fade)
    settings = flight_defaults()
    defines = ('#define SUN_PROBES {sunlightProbes}\n'
               '#define CAMERA_CUTOFF {cameraTermination}').format(**settings)
    return '\n'.join((defines, declarations, sampling, lab))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, default=OUT, help='alternate output while Cloud Lab is open')
    OUT = parser.parse_args().out
    OUT.mkdir(parents=True, exist_ok=True)
    work = build.CACHE / 'cloud-lab-build'
    work.mkdir(exist_ok=True)
    (work/'density.hlsl').write_text(shader(), encoding='utf-8')
    subprocess.run([*build.compiler(), '-shared', '-s', HERE/'gpu.cpp', '-ld3d11',
                    '-ld3dcompiler_47', '-o', work/'CloudGpu.dll'], cwd=work, check=True)
    (work/'Flight.cs').write_text(
        'static class Flight {{ public const int Steps={steps}, Divisor={flightDivisor}; }}'
        .format(**flight_defaults()))
    csc = Path(os.environ['WINDIR'])/'Microsoft.NET/Framework64/v4.0.30319/csc.exe'
    subprocess.run([csc, '/nologo', '/target:winexe', '/optimize+', '/platform:x64',
                    '/resource:' + str(build.SOURCE/'billow.raw') + ',billow',
                    '/resource:' + str(work/'density.hlsl') + ',shader',
                    '/out:' + str(work/'CloudLab.exe'), HERE/'Lab.cs', work/'Flight.cs'], check=True)
    for name in ('CloudGpu.dll', 'CloudLab.exe'):
        shutil.copy2(work/name, OUT/name)
