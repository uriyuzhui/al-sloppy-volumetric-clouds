"""Exercise the loading-screen compiler and cache in isolation, without a GPU."""
import ctypes as c
from pathlib import Path
import tempfile


def check():
    root = Path(__file__).resolve().parents[1] / '.build'
    native = c.CDLL(str(root / 'asvc-native.dll'))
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

    with tempfile.TemporaryDirectory(dir=root) as path:
        native.SetShaderCache(path.encode())
        assert prepare() == cold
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
    check()
