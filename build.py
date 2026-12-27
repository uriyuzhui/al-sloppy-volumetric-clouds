"""Build, validate and optionally install Al Sloppy Volumetric Clouds on Windows."""
import argparse
import ctypes
import filecmp
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import zipfile

ROOT = Path(__file__).resolve().parent
os.chdir(ROOT)
CACHE = ROOT / '.build'
CACHE.mkdir(exist_ok=True)
sys.path.insert(0, str(CACHE/'deps'))
OUT = ROOT/'dist'/'GameData'/'AlSloppyVolumetricClouds'
DATA = OUT/'PluginData'
SOURCE = ROOT/'GameData'/'AlSloppyVolumetricClouds'/'PluginData'
NATIVE = CACHE/'asvc-native.dll'
NOISE = CACHE/'billow.raw'


def compiler():
    os.environ['ZIG_GLOBAL_CACHE_DIR'] = str(CACHE/'zig')
    zig = Path(importlib.util.find_spec('ziglang').origin).parent/'zig.exe'
    return [zig,'c++','-O2','-fno-exceptions','-fno-rtti','-nostdlib++']


def prune_build_temps():
    for pattern in ('*.lib', '*.pdb'):
        for item in CACHE.glob(pattern):
            item.unlink(missing_ok=True)


def compile_code(ksp):
    subprocess.run([*compiler(),'-shared','-s',
                    'native/renderer.cpp','-ld3dcompiler_47','-o',NATIVE], check=True)
    libs = ksp/'KSP_x64_Data'/'Managed'
    refs = ['Assembly-CSharp','UnityEngine','UnityEngine.CoreModule','UnityEngine.InputLegacyModule','UnityEngine.IMGUIModule','UnityEngine.AnimationModule','UnityEngine.ParticleSystemModule','UnityEngine.UI']
    csc = Path(os.environ['WINDIR'])/'Microsoft.NET/Framework64/v4.0.30319/csc.exe'
    subprocess.run([csc,'/nologo','/target:library','/optimize+',
                    f'/out:{CACHE/"asvc.dll"}',
                    *[f'/r:{libs}/{lib}.dll' for lib in refs], str(ROOT/'src/asvc.cs')],check=True)
    prune_build_temps()


def validate():
    import time
    dll = ctypes.CDLL(str(NATIVE))
    t0 = time.perf_counter()
    if not dll.Validate((SOURCE/'asvc.hlsl').read_bytes()):
        error = ctypes.create_string_buffer(4096)
        dll.Status(error, len(error))
        raise SystemExit(error.value.decode(errors='replace'))
    dt_stock = time.perf_counter() - t0
    earth_src = b'#define ASVC_EARTH 1\n' + (SOURCE/'asvc.hlsl').read_bytes() + b'\n' + (ROOT/'tools/weather/synoptic.hlsl').read_bytes()
    t1 = time.perf_counter()
    if not dll.Validate(earth_src):
        error = ctypes.create_string_buffer(4096)
        dll.Status(error, len(error))
        raise SystemExit(f'ASVC_EARTH shader validation failed: {error.value.decode(errors="replace")}')
    dt_earth = time.perf_counter() - t1
    print(f'D3D11 shaders validated (stock={dt_stock:.2f}s, ASVC_EARTH={dt_earth:.2f}s)')
    if dt_earth > 15.0:
        print(f'WARNING: ASVC_EARTH shader compile took {dt_earth:.1f}s (> 15s threshold)!')


def earth_preview(files):
    """Create a separate local preview without putting climate data in release ZIPs."""
    atlas = CACHE/'weather/climate/earth.bin'
    if not atlas.is_file():
        raise SystemExit('Generate the atlas with python tools/weather/climate.py --fetch first')
    data = atlas.read_bytes()
    manifest = json.loads(atlas.with_suffix('.json').read_text(encoding='utf8'))
    if len(data) != 240*120*4*24 or hashlib.sha256(data).hexdigest() != manifest['sha256']:
        raise SystemExit('Earth atlas verification failed')
    preview = ROOT/'dist'/'earth-preview'
    folder = preview/OUT.relative_to(ROOT/'dist')
    for item in files:
        target = folder/item.relative_to(OUT)
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(item, target)
    plugin = folder/'PluginData'
    shutil.copy2(atlas, plugin/'earth.bin')
    shutil.copy2('tools/weather/synoptic.hlsl', plugin/'synoptic.hlsl')
    profile = plugin/'rss.cfg'
    source = profile.read_text(encoding='utf8')
    if source.count('earthWeather = 0') != 1:
        raise SystemExit('Expected disabled Earth provider in release profile')
    profile.write_text(source.replace('earthWeather = 0', 'earthWeather = 1'), encoding='utf8')
    print('Local RSS Earth preview built in dist/earth-preview/GameData')
    return preview


def replay_preview(files, stream):
    """Stage one shared stream outside both redistribution ZIPs."""
    with stream.open('rb') as src:
        header = src.read(64)
        if len(header) != 64 or header[:8] != b'ASVR\x02\x00\x00\x00':
            raise SystemExit('Expected an ASVR v2 stream')
        frames, interval, maps = struct.unpack_from('<3I', header, 16)
        index, = struct.unpack_from('<Q', header, 48)
        if not frames or not interval or not 4 <= maps <= 8 or index < 64 + 16*maps or index + 288*frames > stream.stat().st_size:
            raise SystemExit('Invalid or truncated ASVR v2 index')
    folder = ROOT/'dist'/'replay'
    for item in files:
        target = folder/item.relative_to(ROOT/'dist')
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(item, target)
    data = folder/DATA.relative_to(ROOT/'dist')
    for name in ('rss.cfg', 'rss_default.cfg'):
        profile = data/name
        profile.write_bytes(profile.read_bytes().replace(b'earthWeather = 0', b'earthWeather = 1'))
    target = data/'earth.bin'
    if stream.resolve() != target.resolve():
        shutil.copy2(stream, target)
    if not filecmp.cmp(stream, target, shallow=False):
        raise SystemExit('Replay verification failed')
    print(f'Local Kerbin and RSS replay in {folder} ({frames} frames)')
    return folder


def build(args):
    if not args.assets_only:
        compile_code(args.ksp)
    validate()
    if not NOISE.exists() or NOISE.stat().st_mtime < Path('tools/bake.py').stat().st_mtime:
        from tools.bake import bake
        bake().tofile(NOISE)
    if NOISE.stat().st_size != 128**3*4:
        raise SystemExit('Unexpected volume size')
    if args.test or args.uhd:
        test = CACHE/'render.exe'
        subprocess.run([*compiler(),'tests/render.cpp','-ld3dcompiler_47','-ld3d11','-o',test],check=True)
        prune_build_temps()
        subprocess.run([test],check=True)
        subprocess.run([test,"--detail"],check=True)
        if args.uhd:
            subprocess.run([test,'--uhd'],check=True)
        subprocess.run([sys.executable,'tests/check.py']+(['--uhd'] if args.uhd else []),check=True)
        for prefix in ('view','detail','uhd'):
            for ext in ('*.rgba','*.png'):
                for item in CACHE.glob(prefix+ext):
                    item.unlink(missing_ok=True)
    DATA.mkdir(parents=True,exist_ok=True)
    (OUT/'Plugins').mkdir(exist_ok=True)
    version_file = SOURCE.parent/'AlSloppyVolumetricClouds.version'
    files = {version_file:OUT/version_file.name,
             SOURCE/'asvc.hlsl':DATA/'asvc.hlsl', SOURCE/'home.cfg':DATA/'home.cfg',
             ROOT/'profiles/rss.cfg':DATA/'rss.cfg', SOURCE.parent/'Profile.cfg':OUT/'Profile.cfg',
             SOURCE.parent/'RSSVE.cfg':OUT/'RSSVE.cfg',
             NOISE:DATA/'billow.raw', NATIVE:DATA/'asvc64.d3d11',
             CACHE/'asvc.dll':OUT/'Plugins'/'asvc.dll'}
    for name in ['README.md','LICENSE','NOTICE.md']:
        if Path(name).exists():
            files[ROOT/name] = OUT/name
    for name in ['Zig.txt','MinGW-w64.txt']:
        files[ROOT/'notices'/name] = OUT/'notices'/name
    for src,dst in files.items():
        dst.parent.mkdir(parents=True,exist_ok=True)
        shutil.copy2(src,dst)
    # Snapshot the shipped profiles before any local preview overrides.
    files = list(files.values())
    for active, reference in [('home.cfg', 'home_default.cfg'), ('rss.cfg', 'rss_default.cfg')]:
        shutil.copy2(DATA/active, DATA/reference)
        files.append(DATA/reference)
    # Keep links usable when the README is installed outside the repository.
    url = 'https://github.com/uriyuzhui/al-sloppy-volumetric-clouds'
    readme = OUT/'README.md'
    content = readme.read_text(encoding='utf8').replace('./preview.gif', url+'/raw/main/preview.gif')
    readme.write_text(content.replace('](docs/', ']('+url+'/blob/main/docs/'),encoding='utf8',newline='\n')
    paths = [item.relative_to(ROOT/'dist') for item in files]
    folder = ROOT/'dist'
    name = 'asvc.zip'
    with zipfile.ZipFile(ROOT/'dist'/name,'w',zipfile.ZIP_DEFLATED) as archive:
        for path in paths:
            archive.write(folder/path, path)
    with zipfile.ZipFile(ROOT/'dist'/name) as package:
        for path in paths:
            if package.read(path.as_posix()) != (folder/path).read_bytes():
                raise SystemExit(f'Package verification failed for {path}')
    sources = ['profiles/rss.cfg','GameData/AlSloppyVolumetricClouds/Profile.cfg','.gitattributes','.gitignore','build.py','requirements.txt','README.md','LICENSE','NOTICE.md',
               'GameData/AlSloppyVolumetricClouds/RSSVE.cfg',
               version_file.relative_to(ROOT).as_posix(), 'NetKAN/asvc.netkan',
               'src/asvc.cs','native/renderer.cpp','native/weather.h','native/earth.h','native/asvr.h','native/inflate.h','tools/bake.py',
               'docs/technical-note.md','tools/weather/README.md','tools/weather/requirements.txt',
               'tools/weather/fetch.py','tools/weather/stations.py','tools/weather/evaluate.py',
               'tools/weather/probe.cpp','tools/weather/probe.hlsl','tests/weather.py',
               'tools/weather/local.py','tools/weather/local.hlsl',
               'tools/weather/climate.py','tools/weather/synoptic.py','tools/weather/synoptic.hlsl',
               'tools/weather/calibrate.py','tools/weather/spectrum.py','tests/climate.py',
               'tests/render.cpp','tests/earth.cpp','tests/check.py','tests/check_earth.py','tests/check_sequence.py',
               'tests/check_sampling.py','tests/replay_atlas.cpp','native/flight_atmosphere.h',
               'tests/check_consistency.py',
               'tools/run_tests.py','tools/qa_inspect.py','tests/check_flight.py',
               'tests/check_advection.py','tests/check_semantics.py','tests/panels.py','tests/compare_cape.py',
               'tests/profile_cape.py','tests/morphology.py','tests/isolated_clouds.py','tests/single_cumulus.hlsl',
               'tools/asvr_pack.py','docs/development.md',
               'notices/Zig.txt','notices/MinGW-w64.txt',
               'GameData/AlSloppyVolumetricClouds/PluginData/asvc.hlsl',
               'GameData/AlSloppyVolumetricClouds/PluginData/home.cfg']
    with zipfile.ZipFile('dist/asvc-source.zip','w',zipfile.ZIP_DEFLATED) as archive:
        for name in sources:
            archive.write(name,'asvc/'+name)
    with Path('dist/SHA256SUMS.txt').open('w', encoding='ascii', newline='\n') as sums:
        for name in ('asvc-source.zip', 'asvc.zip'):
            digest = hashlib.sha256((ROOT/'dist'/name).read_bytes()).hexdigest()
            print(digest, name, sep='  ', file=sums)
    if args.sync_gamedata:
        for relative in paths:
            target = ROOT/relative
            target.parent.mkdir(parents=True,exist_ok=True)
            if not target.exists() or target.read_bytes() != (folder/relative).read_bytes():
                shutil.copy2(folder/relative,target)
    if args.earth_preview:
        folder = earth_preview(files)
        paths.extend(DATA.relative_to(ROOT/'dist')/name for name in ('earth.bin','synoptic.hlsl'))
        if not args.assets_only or args.test or args.uhd:
            test = CACHE/'earth.exe'
            subprocess.run([*compiler(),'tests/earth.cpp','-ld3dcompiler_47','-ld3d11','-o',test],check=True)
            subprocess.run([test],check=True)
            subprocess.run([sys.executable,'tests/check_earth.py'],check=True)
    if args.replay:
        folder = replay_preview(files, args.replay)
        paths.append(DATA.relative_to(ROOT/'dist')/'earth.bin')
    if args.install:
        if not (args.ksp/'KSP_x64.exe').exists():
            raise SystemExit('Invalid KSP path')
        for relative in paths:
            path = args.ksp/relative
            item = folder/relative
            path.parent.mkdir(parents=True,exist_ok=True)
            if not path.exists() or path.read_bytes()!=item.read_bytes():
                shutil.copy2(item,path)
                print('Installed',path)
            if path.read_bytes()!=item.read_bytes():
                raise SystemExit(f'Install verification failed for {path}')
    print('Verified',len(files),'release files')


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--ksp',type=Path,default=Path(r'C:\Kerbal Space Program'))
    parser.add_argument('--assets-only',action='store_true',help='reuse compiled native and managed code')
    weather = parser.add_mutually_exclusive_group()
    weather.add_argument('--replay', type=Path, metavar='ASVR', help='stage shared ASVR v2 weather in dist/replay')
    weather.add_argument('--earth-preview',action='store_true',help='build and optionally install a local RSS climate preview')
    parser.add_argument('--sync-gamedata',action='store_true',help='refresh the repository GameData from the standard release')
    parser.add_argument('--install',action='store_true',help='also update the specified KSP installation')
    parser.add_argument('--test',action='store_true',help='run offscreen D3D11 tests before packaging')
    parser.add_argument('--uhd',action='store_true',help='include tests and tiled 4K, 8K and 16K quality checks')
    build(parser.parse_args())
