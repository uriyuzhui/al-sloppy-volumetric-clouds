"""Exercise the loading-screen compiler and cache in isolation, without a GPU."""
import ctypes as c
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib


def check(bundle_dir=None):
    root = Path(__file__).resolve().parents[1] / '.build'
    native = c.CDLL(str((bundle_dir or root) / 'asvc-native.dll'))
    progress = c.CFUNCTYPE(None, c.c_int, c.c_int)
    native.PrepareReplayShaders.argtypes = [c.c_char_p, progress]
    events = []
    callback = progress(lambda index, total: events.append((index, total)))

    # Tiny stand-ins for the runtime passes keep a cold test under a second.
    pixels = ('SkyView RegionalMasks GlobalAtlas BlendReplayHi BlendReplayLo '
              'BakeWeather Orbit DirectOrbit MarchReplay MarchLocal BlendOrbit '
              'Transmission Accumulate Flare LightSlice StockPS Resolve').split()
    source = ('#ifndef ASVC_REPLAY\n#error Missing replay define\n#endif\n'
              'float4 StockVS() : SV_Position { return 0; }\n'
              'float4 Triangle() : SV_Position { return 0; }\n' +
              ''.join(f'float4 {name}() : SV_Target {{ return 0; }}\n' for name in pixels)).encode()
    count = len(pixels) + 2
    cold = [(i+1, count) for i in range(count)]

    def prepare(shader=source):
        events.clear()
        if not native.PrepareReplayShaders(shader, callback):
            error = c.create_string_buffer(4096)
            native.Status(error, len(error))
            raise RuntimeError(error.value)
        return events.copy()

    if bundle_dir:
        # This child process uses the real module-relative path, never SetShaderCache.
        bundle = bundle_dir / 'asvc.shaders'
        cache = bundle_dir / 'shader_cache'
        if cache.exists() or bundle_dir.parent != root or not bundle_dir.name.startswith('tmp'):
            raise RuntimeError('Expected a clean temporary shader fixture')
        good = bundle.read_bytes()
        assert prepare() == [] and not cache.exists()
        assert prepare(b'#define OTHER_PROFILE 1\n' + source) == cold
        assert prepare(b'#define OTHER_PROFILE 1\n' + source) == []
        for item in cache.glob('*.asvc'):
            item.unlink()
        cache.rmdir()
        # Resolve is last. Damage the payload, then damage the saved repair.
        last = 12 + 32*(count-1)
        offset, size = struct.unpack_from('<II', good, last+16)
        assert offset+size == len(good)
        bundle.write_bytes(good[:-1] + bytes([good[-1] ^ 1]))
        assert prepare() == [cold[-1]]
        report = c.create_string_buffer(4096)
        native.Status(report, len(report))
        assert b'damaged entries' in report.value and b'recompiled 1, saved 1' in report.value
        assert prepare() == []
        repair, = cache.glob('*.asvc')
        raw = repair.read_bytes()
        repair.write_bytes(raw[:45] + bytes([raw[45] ^ 1]) + raw[46:])
        assert prepare() == [cold[-1]]
        assert prepare() == []
        repair.unlink()
        for damaged in (good[:-1], good[:last+16] + b'\xff'*4 + good[last+20:]):
            bundle.write_bytes(damaged)
            assert prepare() == [cold[-1]]
            repair.unlink()
        # A valid stream with a valid checksum but no shader must also fail.
        packed = zlib.compress(bytes(128))
        record = good[last:last+16] + struct.pack('<III', offset, len(packed), 128)
        checksum = zlib.adler32(record) ^ zlib.adler32(packed)
        bundle.write_bytes(good[:last] + record + struct.pack('<I', checksum) + good[last+32:offset] + packed)
        assert prepare() == [cold[-1]]
        repair.unlink()
        cache.rmdir()
        cache.touch()  # Simulate a path where local repairs cannot be written.
        for header in (b'bad', b'ASVCDX02'+good[8:], good[:8]+b'\xff'*4+good[12:]):
            bundle.write_bytes(header)
            assert prepare() == cold
        bundle.unlink()
        assert prepare() == cold
        native.Status(report, len(report))
        assert b'missing or unreadable' in report.value and f'recompiled {count}, saved 0'.encode() in report.value
        cache.unlink()
        assert prepare() == cold
        assert prepare() == []
        bundle.write_bytes(good)
        assert prepare() == []
        native.Status(report, len(report))
        assert f'Bundled {count}, local 0'.encode() in report.value, report.value
        print('Shader bundle and local repair checks passed')
        return

    with tempfile.TemporaryDirectory(dir=root) as path:
        native.SetShaderCache(path.encode())
        assert prepare() == cold
        sys.path.insert(0, str(root.parent))
        from build import write_shader_bundle
        folder = Path(path)
        files = sorted(folder.glob('*.dxbc'), key=lambda p: '_Resolve_' in p.name)
        write_shader_bundle(folder/'asvc.shaders', files)
        shutil.copy2(root/'asvc-native.dll', folder)
        subprocess.run([sys.executable, str(Path(__file__).resolve()), str(folder)], check=True)
        assert prepare() == [], 'warm startup reported a compile'
        next(Path(path).glob('*_Resolve_R1.dxbc')).unlink()
        assert prepare() == [cold[-1]], 'partial cache should compile only the missing pass'
        assert prepare(b'#define TEST_OPTION 1\n' + source) == cold
        earth = b'#define ASVC_EARTH_PROFILE 1\n' + source.replace(b'Stock', b'Unused')
        assert prepare(earth) == [(i+1,count-2) for i in range(count-2)]
        assert not native.PrepareReplayShaders(b'#error broken shader', callback)
        assert prepare() == [], 'compile failure poisoned the cache'
        native.SetShaderCache(b'')
        assert prepare() == cold
    print('Shader loading checks passed')


if __name__ == '__main__':
    check(Path(sys.argv[1]) if len(sys.argv)>1 else None)
