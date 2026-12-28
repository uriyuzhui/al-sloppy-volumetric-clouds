"""Build, validate and optionally install Al Sloppy Volumetric Clouds on Windows."""
import argparse
import ctypes
import filecmp
import hashlib
import importlib.util
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import zipfile
import zlib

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
CSC = Path(os.environ['WINDIR'])/'Microsoft.NET/Framework64/v4.0.30319/csc.exe'
SHADER_INPUTS = ('asvc64.d3d11', 'asvc.hlsl', 'settings.cfg.default')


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
    subprocess.run([CSC,'/nologo','/target:library','/optimize+',
                    f'/out:{CACHE/"asvc.dll"}',
                    *[f'/r:{libs}/{lib}.dll' for lib in refs], str(ROOT/'src/asvc.cs'), str(ROOT/'src/settings.cs')],check=True)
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


ARCHIVE = Path('Weather/era5_1962_1963.asvr')


def check_weather(stream):
    if not stream.is_file():
        raise SystemExit(f'Missing {stream}. Supply the bundled ERA5 archive with --replay.')
    with stream.open('rb') as src:
        header = src.read(64)
        if len(header) != 64 or header[:8] != b'ASVR\x02\x00\x00\x00':
            raise SystemExit('Expected an ASVR v2 stream')
        frames, interval, maps = struct.unpack_from('<3I', header, 16)
        index, = struct.unpack_from('<Q', header, 48)
        if not frames or not interval or not 4 <= maps <= 8 or index < 64 + 16*maps or index + 288*frames > stream.stat().st_size:
            raise SystemExit('Invalid or truncated ASVR v2 index')


def digest(src):
    result = hashlib.sha256()
    for chunk in iter(lambda: src.read(1024*1024), b''):
        result.update(chunk)
    return result.hexdigest()


def prepare_shaders(directory, mode):
    for profile in ('Kerbin', 'Earth'):
        subprocess.run([directory/'prepare.exe', profile, mode], cwd=directory, check=True)


def release_shaders():
    # Keep development shaders out of the release. Reuse this set on repeat builds.
    inputs = [DATA/name for name in SHADER_INPUTS]
    key = hashlib.sha256()
    # The linked DLL changes timestamps even for otherwise identical rebuilds.
    for path in (DATA/'asvc.hlsl', DATA/'settings.cfg.default',
                 ROOT/'src/settings.cs', ROOT/'native/renderer.cpp'):
        key.update(hashlib.sha256(path.read_bytes()).digest())
    stage = CACHE/'release-shaders'/key.hexdigest()[:20]
    stage.mkdir(parents=True, exist_ok=True)
    for path in inputs:
        shutil.copy2(path, stage/path.name)
    helper = stage/'prepare.exe'
    subprocess.run([CSC, '/nologo', '/platform:x64', f'/out:{helper}',
                    ROOT/'tools/release_shaders.cs', ROOT/'src/settings.cs'], check=True)
    prepare_shaders(stage, 'build')
    shaders = sorted((stage/'shader_cache').glob('*.dxbc'))
    if len(shaders) != 36:
        raise SystemExit(f'Expected 19 Kerbin and 17 Earth shaders, found {len(shaders)} in {stage}')
    bundle = DATA/'asvc.shaders'
    write_shader_bundle(bundle, shaders)
    return helper, bundle


def write_shader_bundle(bundle, shaders):
    # Matches native/shader_bundle.h. Independent streams keep repairs per pass.
    if not 1 <= len(shaders) <= 64:
        raise ValueError('Invalid shader count')
    index = bytearray(struct.pack('<8sI', b'ASVCDX01', len(shaders)))
    payload = bytearray()
    keys = set()
    for src in shaders:
        raw = src.read_bytes()
        if (not 32 < len(raw) < 16*1024*1024 or raw[:4] != b'DXBC' or
                struct.unpack_from('<I', raw, 24)[0] != len(raw)):
            raise SystemExit(f'Invalid shader cache entry. Remove {src} and rebuild.')
        key = (int(src.name[:16], 16), int(src.name[16:32], 16))
        if key in keys:
            raise ValueError(f'Duplicate shader key in {src}')
        keys.add(key)
        packed = zlib.compress(raw, 9)
        offset = 12 + 32*len(shaders) + len(payload)
        record = struct.pack('<QQIII', *key, offset, len(packed), len(raw))
        index.extend(record + struct.pack('<I', zlib.adler32(record) ^ zlib.adler32(packed)))
        payload.extend(packed)
    bundle.write_bytes(index + payload)


def verify_shaders(package, helper, bundle):
    # Launch fresh processes beside the extracted DLL, with no access to build caches.
    with tempfile.TemporaryDirectory(dir=CACHE) as tmp:
        inputs = [DATA/name for name in SHADER_INPUTS]
        for path in inputs + [bundle]:
            package.extract(path.relative_to(ROOT/'dist').as_posix(), tmp)
        directory = Path(tmp)/DATA.relative_to(ROOT/'dist')
        shutil.copy2(helper, directory/helper.name)
        prepare_shaders(directory, 'verify')


def build(args):
    stream = args.replay or CACHE/'replay/earth_1962_1963.asvr'
    if not args.replay and not stream.exists():
        stream = SOURCE/ARCHIVE
    check_weather(stream)
    if not args.assets_only:
        compile_code(args.ksp)
    validate()
    if not NOISE.exists() or NOISE.stat().st_mtime < Path('tools/bake.py').stat().st_mtime:
        from tools.bake import bake
        bake().tofile(NOISE)
    if NOISE.stat().st_size != 128**3*4:
        raise SystemExit('Unexpected volume size')
    if args.test or args.uhd:
        subprocess.run([sys.executable,'tests/check_shader_loading.py'],check=True)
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
             SOURCE/'asvc.hlsl':DATA/'asvc.hlsl', SOURCE/'settings.cfg.default':DATA/'settings.cfg.default',
             stream:DATA/ARCHIVE, SOURCE.parent/'Profile.cfg':OUT/'Profile.cfg',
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
        if not dst.exists() or not filecmp.cmp(src,dst,shallow=False):
            shutil.copy2(src,dst)
    helper, bundle = release_shaders()
    files = list(files.values()) + [bundle]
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
            archive.write(folder/path, path, compress_type=zipfile.ZIP_STORED if path.suffix in ('.asvr','.shaders') else zipfile.ZIP_DEFLATED)
    with zipfile.ZipFile(ROOT/'dist'/name) as package:
        for path in paths:
            with package.open(path.as_posix()) as packed, (folder/path).open('rb') as source:
                if digest(packed)!=digest(source):
                    raise SystemExit(f'Package verification failed for {path}')
        verify_shaders(package, helper, bundle)
    sources = ['GameData/AlSloppyVolumetricClouds/Profile.cfg','.gitattributes','.gitignore','build.py','requirements.txt','README.md','LICENSE','NOTICE.md',
               'GameData/AlSloppyVolumetricClouds/RSSVE.cfg',
               version_file.relative_to(ROOT).as_posix(), 'NetKAN/asvc.netkan',
               'src/asvc.cs','src/settings.cs','tests/settings.cs','native/renderer.cpp','native/shader_bundle.h','native/weather.h','native/earth.h','native/asvr.h','native/inflate.h','tools/bake.py',
               'tools/weather/README.md','tools/weather/requirements.txt',
               'tools/weather/fetch.py','tools/weather/stations.py','tools/weather/evaluate.py',
               'tools/weather/probe.cpp','tools/weather/probe.hlsl','tests/weather.py',
               'tools/weather/local.py','tools/weather/local.hlsl',
               'tools/weather/climate.py','tools/weather/synoptic.py','tools/weather/synoptic.hlsl',
               'tools/weather/calibrate.py','tools/weather/spectrum.py','tests/climate.py',
               'tests/render.cpp','tests/earth.cpp','tests/check.py','tests/check_earth.py','tests/check_sequence.py',
               'tests/check_sampling.py','tests/replay_atlas.cpp','native/flight_atmosphere.h','native/bluenoise.h',
               'tests/check_consistency.py','tests/check_shader_loading.py',
               'docs/cloud-lab.md','tools/cloud_lab/build_lab.py','tools/cloud_lab/Lab.cs',
               'tools/cloud_lab/gpu.cpp','tools/cloud_lab/lab.hlsl',
               'tools/release_shaders.cs','tools/run_tests.py','tools/qa_inspect.py','tests/check_flight.py',
               'tests/check_advection.py','tests/check_semantics.py','tests/panels.py','tests/compare_cape.py',
               'tests/profile_cape.py','tests/morphology.py','tests/isolated_clouds.py','tests/single_cumulus.hlsl',
               'tools/fetch_era5_year.py','tools/asvr_seam.py','tools/asvr_pack.py',
               'docs/wiki/0_introduction.md','docs/wiki/1_installation.md','docs/wiki/2_implementation.md','docs/wiki/weather-pipeline.svg',
               'notices/Zig.txt','notices/MinGW-w64.txt',
               'GameData/AlSloppyVolumetricClouds/PluginData/asvc.hlsl',
               'GameData/AlSloppyVolumetricClouds/PluginData/settings.cfg.default']
    with zipfile.ZipFile('dist/asvc-source.zip','w',zipfile.ZIP_DEFLATED) as archive:
        for name in sources:
            archive.write(name,'asvc/'+name)
    with Path('dist/SHA256SUMS.txt').open('w', encoding='ascii', newline='\n') as sums:
        for name in ('asvc-source.zip', 'asvc.zip'):
            with (ROOT/'dist'/name).open('rb') as src:
                print(digest(src), name, sep='  ', file=sums)
    if args.sync_gamedata:
        for relative in paths:
            target = ROOT/relative
            target.parent.mkdir(parents=True,exist_ok=True)
            if not target.exists() or not filecmp.cmp(target,folder/relative,shallow=False):
                shutil.copy2(folder/relative,target)
    if args.install:
        if not (args.ksp/'KSP_x64.exe').exists():
            raise SystemExit('Invalid KSP path')
        for relative in paths:
            path = args.ksp/relative
            item = folder/relative
            path.parent.mkdir(parents=True,exist_ok=True)
            if not path.exists() or not filecmp.cmp(path,item,shallow=False):
                shutil.copy2(item,path)
                print('Installed',path)
            if not filecmp.cmp(path,item,shallow=False):
                raise SystemExit(f'Install verification failed for {path}')
    print('Verified',len(files),'release files')


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--ksp',type=Path,default=Path(r'C:\Kerbal Space Program'))
    parser.add_argument('--assets-only',action='store_true',help='reuse compiled native and managed code')
    parser.add_argument('--replay', type=Path, metavar='ASVR', help='input path for the bundled 1962-63 ERA5 archive')
    parser.add_argument('--sync-gamedata',action='store_true',help='refresh the repository GameData from the standard release')
    parser.add_argument('--install',action='store_true',help='also update the specified KSP installation')
    parser.add_argument('--test',action='store_true',help='run offscreen D3D11 tests before packaging')
    parser.add_argument('--uhd',action='store_true',help='include tests and tiled 4K, 8K and 16K quality checks')
    build(parser.parse_args())
