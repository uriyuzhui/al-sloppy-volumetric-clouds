// Al Sloppy Volumetric Clouds. All D3D draws run on Unity's render thread.
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stddef.h>
#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <stdint.h>

// The plugin is built without the C++ standard library.
inline void* operator new(size_t,void* storage) noexcept { return storage; }

#define API extern "C" __declspec(dllexport)
#define CHECK(call) do { HRESULT hr=(call); if(FAILED(hr)) { \
    snprintf(message,sizeof message,"line %d HRESULT %08lx",__LINE__,hr); return false; } } while(0)

template<class T> struct Ref {
    T* p = nullptr;
    Ref() = default;
    Ref(const Ref&) = delete;
    ~Ref() { clear(); }
    T* operator->() const { return p; }
    void clear() { if (p) p->Release(); p=nullptr; }
    void take(Ref& r) { clear(); p=r.p; r.p=nullptr; }
};

// Only the offscreen harness records pass boundaries. No runtime queries.
#ifdef ASVC_PROFILE
static Ref<ID3D11Query> stamps[7];
#define ASVC_STAMP(i) do { if (stamps[i].p) ctx->End(stamps[i].p); } while(0)
#else
#define ASVC_STAMP(i) ((void)0)
#endif

static SRWLOCK mutex = SRWLOCK_INIT;
struct Guard {
    Guard() { AcquireSRWLockExclusive(&mutex); }
    ~Guard() { ReleaseSRWLockExclusive(&mutex); }
};
static char message[4096] = "Waiting for camera";
// [DIAG-TEMP] Startup timing diagnostics — remove before release
static LARGE_INTEGER diagFreq = {};
static char startupLog[2048] = "";
static size_t startupLen = 0;
static bool diagCompiling = false;
static bool diagAtlasStarted = false, diagAtlasLogged = false;
static LARGE_INTEGER diagAtlasStart = {};
static double diagNowMs(LARGE_INTEGER a, LARGE_INTEGER b) {
    if (!diagFreq.QuadPart) QueryPerformanceFrequency(&diagFreq);
    return diagFreq.QuadPart ? 1000.0 * double(b.QuadPart - a.QuadPart) / double(diagFreq.QuadPart) : 0.0;
}
static void diagClear() { startupLog[0] = 0; startupLen = 0; }
// [DIAG-TEMP] end
// Development switch (Configure): bit0 lighting volume, bit1 density field,
// bit2 fixed-resolution integration, bit3 shell unification, bit4 STBN,
// bit5 keep the sparse sub-grid during FOV zoom (A/B for the zoom policy).
// Default: the lighting volume (stage 1), which passed its gates.
static int experiment = 1;
struct Params {
    float camera[4], right[4], up[4], forward[4], sun[4], layer[4], style[4], options[4];
    float effects[4]; // shaft strength, ground reflection, tile offset XY
    float target[4]; // filled on the render thread
    float oldCamera[4], oldRight[4], oldUp[4], oldForward[4], temporal[4];
    float orbit[4]; // flight blend, time interpolation, bake phase or flight stride, bake height or map scale
    float foreground[4]; // x: 0 none, 1 additive, 2 black/white pair
    // Stored-field volumes, written on the render thread only (C# never submits these).
    float lightEast[4], lightNorth[4], lightUp[4], lightInfo[4]; // tangent-radial lighting volume
    float fieldInfo[4];  // reserved for future field passes
};
static float distanceSquared(const float* a,const float* b) {
    float x=a[0]-b[0], y=a[1]-b[1], z=a[2]-b[2];
    return x*x+y*y+z*z;
}
static float directionDot(const float* a,const float* b) {
    float aa=a[0]*a[0]+a[1]*a[1]+a[2]*a[2], bb=b[0]*b[0]+b[1]*b[1]+b[2]*b[2];
    if (aa<1e-12f || bb<1e-12f) return -1.f;
    return (a[0]*b[0]+a[1]*b[1]+a[2]*b[2])/sqrtf(aa*bb);
}
struct Target {
    Ref<ID3D11RenderTargetView> write;
    Ref<ID3D11ShaderResourceView> read;
    UINT width=0, height=0;
    void clear() { write.clear(); read.clear(); width=height=0; }
    bool create(ID3D11Device* device, UINT w, UINT h, DXGI_FORMAT format, bool mipmaps=false) {
        D3D11_TEXTURE2D_DESC info = {};
        info.Width=w; info.Height=h; info.Format=format;
        info.MipLevels=info.ArraySize=info.SampleDesc.Count=1;
        info.BindFlags=D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        if (mipmaps) { info.MipLevels=0; info.MiscFlags=D3D11_RESOURCE_MISC_GENERATE_MIPS; }
        Ref<ID3D11Texture2D> texture;
        CHECK(device->CreateTexture2D(&info,nullptr,&texture.p));
        read.clear(); write.clear();
        CHECK(device->CreateRenderTargetView(texture.p,nullptr,&write.p));
        CHECK(device->CreateShaderResourceView(texture.p,nullptr,&read.p));
        width=w; height=h;
        return true;
    }
};

// 3D storage for the stored-field passes (lighting volume, density cascades).
struct Volume {
    Ref<ID3D11Texture3D> texture;
    Ref<ID3D11ShaderResourceView> read;
    void clear() { read.clear(); texture.clear(); }
    bool create(ID3D11Device* device, UINT w, UINT h, UINT d, DXGI_FORMAT format, UINT mips=1) {
        D3D11_TEXTURE3D_DESC info = {};
        info.Width=w; info.Height=h; info.Depth=d;
        info.MipLevels=mips; info.Format=format;
        info.Usage=D3D11_USAGE_DEFAULT;
        info.BindFlags=D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        CHECK(device->CreateTexture3D(&info,nullptr,&texture.p));
        read.clear();
        CHECK(device->CreateShaderResourceView(texture.p,nullptr,&read.p));
        return true;
    }
    // Render target for one Z slice of the given mip level.
    bool slice(ID3D11Device* device, DXGI_FORMAT format, UINT mip, UINT z, Ref<ID3D11RenderTargetView>& view) {
        D3D11_RENDER_TARGET_VIEW_DESC r = {};
        r.Format=format;
        r.ViewDimension=D3D11_RTV_DIMENSION_TEXTURE3D;
        r.Texture3D.MipSlice=mip; r.Texture3D.FirstWSlice=z; r.Texture3D.WSize=1;
        CHECK(device->CreateRenderTargetView(texture.p,&r,&view.p));
        return true;
    }
};

// Local tangent-radial lighting grid state. Horizontal axes follow the
// tangent plane at the anchor point while Z follows radial altitude [0, span],
// keeping cloud tops aligned with slices at every latitude and longitude.
struct LightBasis {
    float east[3] = {}, north[3] = {}, up[3] = {};
    float span = 0;
};
struct LightState {
    bool bound = false, bounce = false;
    int active = 0, build = -1, slices = 0;
    LightBasis activeBasis, buildBasis;
    float activePhase = 0, activeBlend = 0, activeSun[3] = {};
    float buildPhase = 0, buildBlend = 0, buildSun[3] = {};
    float layer[4] = {}, stormTop = 0, scale = 0, radius = 0, earth = 0;
};
static LightBasis makeLightBasis(const float* cam, float span) {
    LightBasis b;
    float r = sqrtf(cam[0]*cam[0] + cam[1]*cam[1] + cam[2]*cam[2]);
    if (r < 1.f) r = 1.f;
    for (int i=0;i<3;i++) b.up[i] = cam[i]/r;
    float ax[3] = { fabsf(b.up[1]) < .95f ? 0.f : 1.f, fabsf(b.up[1]) < .95f ? 1.f : 0.f, 0.f };
    b.east[0] = ax[1]*b.up[2] - ax[2]*b.up[1];
    b.east[1] = ax[2]*b.up[0] - ax[0]*b.up[2];
    b.east[2] = ax[0]*b.up[1] - ax[1]*b.up[0];
    float el = sqrtf(b.east[0]*b.east[0] + b.east[1]*b.east[1] + b.east[2]*b.east[2]);
    if (el < 1e-6f) el = 1.f;
    for (int i=0;i<3;i++) b.east[i] /= el;
    b.north[0] = b.up[1]*b.east[2] - b.up[2]*b.east[1];
    b.north[1] = b.up[2]*b.east[0] - b.up[0]*b.east[2];
    b.north[2] = b.up[0]*b.east[1] - b.up[1]*b.east[0];
    b.span = span;
    return b;
}
static bool lightDrifted(const float* cam, const LightBasis& b, float limit) {
    float dotUp = cam[0]*b.up[0] + cam[1]*b.up[1] + cam[2]*b.up[2];
    if (dotUp <= 0.f) return true;
    float rel[3] = { cam[0] - b.up[0]*cam[3], cam[1] - b.up[1]*cam[3], cam[2] - b.up[2]*cam[3] };
    float hx = rel[0]*b.east[0] + rel[1]*b.east[1] + rel[2]*b.east[2];
    float hy = rel[0]*b.north[0] + rel[1]*b.north[1] + rel[2]*b.north[2];
    return fabsf(hx) > limit || fabsf(hy) > limit;
}

static uint64_t diagFnv1a(const void* data, size_t len, uint64_t h) {
    const uint8_t* p = (const uint8_t*)data;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}
static bool cacheDirPath(wchar_t* outDir, size_t cap) {
    HMODULE hm = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)&cacheDirPath, &hm))
        return false;
    DWORD n = GetModuleFileNameW(hm, outDir, (DWORD)cap);
    if (!n || n >= cap) return false;
    wchar_t* slash = nullptr;
    for (wchar_t* q = outDir; *q; ++q)
        if (*q == L'\\' || *q == L'/') slash = q;
    if (!slash) return false;
    *slash = 0;
    size_t len = wcslen(outDir);
    if (len + 16 >= cap) return false;
    wcscpy(outDir + len, L"\\shader_cache");
    return true;
}
static void cacheFilePath(const char* src, const char* entry, const char* profile, UINT flags,
                          wchar_t* outDir, size_t dirCap, wchar_t* outFile, size_t fileCap) {
    outDir[0] = 0; outFile[0] = 0;
    if (!cacheDirPath(outDir, dirCap)) return;
    size_t srcLen = strlen(src);
    uint64_t h0 = 14695981039346656037ULL;
    uint64_t h1 = 0x9e3779b97f4a7c15ULL;
    const char ver[] = "asvc-dxbc-v1";
    h0 = diagFnv1a(ver, sizeof(ver), h0); h1 = diagFnv1a(ver, sizeof(ver), h1);
    h0 = diagFnv1a(&flags, sizeof(flags), h0); h1 = diagFnv1a(&flags, sizeof(flags), h1);
    h0 = diagFnv1a(profile, strlen(profile) + 1, h0); h1 = diagFnv1a(profile, strlen(profile) + 1, h1);
    h0 = diagFnv1a(entry, strlen(entry) + 1, h0); h1 = diagFnv1a(entry, strlen(entry) + 1, h1);
    h0 = diagFnv1a(src, srcLen, h0); h1 = diagFnv1a(src, srcLen, h1);
    // Mix second hash uniquely so h0 and h1 are independent
    h1 ^= h1 >> 33; h1 *= 0xff51afd7ed558ccdULL; h1 ^= h1 >> 33;
    wchar_t wEntry[64] = {};
    for (int i = 0; i < 63 && entry[i]; i++) wEntry[i] = (wchar_t)entry[i];
    _snwprintf(outFile, fileCap, L"%ls\\%016llx%016llx_%ls.dxbc", outDir,
               (unsigned long long)h0, (unsigned long long)h1, wEntry);
    outFile[fileCap - 1] = 0;
}

static bool compile(const char* src, const char* entry, const char* profile, Ref<ID3DBlob>& blob) {
    const UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3;
    LARGE_INTEGER t0 = {}, t1 = {};
    if (diagCompiling) QueryPerformanceCounter(&t0); // [DIAG-TEMP]
    wchar_t cDir[MAX_PATH], cFile[MAX_PATH];
    cacheFilePath(src, entry, profile, flags, cDir, MAX_PATH, cFile, MAX_PATH);
    if (cFile[0]) {
        FILE* f = _wfopen(cFile, L"rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            long sz = ftell(f);
            rewind(f);
            if (sz > 32 && sz < 16 * 1024 * 1024) {
                Ref<ID3DBlob> cached;
                if (SUCCEEDED(D3DCreateBlob((SIZE_T)sz, &cached.p)) &&
                    fread(cached->GetBufferPointer(), 1, (size_t)sz, f) == (size_t)sz) {
                    fclose(f);
                    blob.take(cached);
                    if (diagCompiling && startupLen + 1 < sizeof(startupLog)) { // [DIAG-TEMP]
                        QueryPerformanceCounter(&t1);
                        int n = snprintf(startupLog + startupLen, sizeof(startupLog) - startupLen,
                                         "%s=%.0fms(cache) ", entry, diagNowMs(t0, t1));
                        if (n > 0) startupLen += size_t(n) < sizeof(startupLog) - startupLen ? size_t(n) : sizeof(startupLog) - startupLen - 1;
                    }
                    return true;
                }
            }
            fclose(f);
        }
    }
    Ref<ID3DBlob> log;
    HRESULT hr=D3DCompile(src,strlen(src),"asvc.hlsl",nullptr,nullptr,entry,profile,
                          flags,0,&blob.p,&log.p);
    if (SUCCEEDED(hr) && cFile[0] && blob.p && blob->GetBufferSize() > 32) {
        CreateDirectoryW(cDir, nullptr);
        wchar_t tmpFile[MAX_PATH];
        _snwprintf(tmpFile, MAX_PATH, L"%ls.tmp", cFile);
        tmpFile[MAX_PATH - 1] = 0;
        FILE* wf = _wfopen(tmpFile, L"wb");
        if (wf) {
            size_t bsz = blob->GetBufferSize();
            if (fwrite(blob->GetBufferPointer(), 1, bsz, wf) == bsz) {
                fclose(wf);
                MoveFileExW(tmpFile, cFile, MOVEFILE_REPLACE_EXISTING);
            } else {
                fclose(wf);
                DeleteFileW(tmpFile);
            }
        }
    }
    if (diagCompiling && startupLen + 1 < sizeof(startupLog)) { // [DIAG-TEMP]
        QueryPerformanceCounter(&t1);
        int n = snprintf(startupLog + startupLen, sizeof(startupLog) - startupLen,
                         "%s=%.0fms(fxc) ", entry, diagNowMs(t0, t1));
        if (n > 0) startupLen += size_t(n) < sizeof(startupLog) - startupLen ? size_t(n) : sizeof(startupLog) - startupLen - 1;
    }
    if (FAILED(hr)) {
        snprintf(message,sizeof message,"%s",log.p ? (char*)log->GetBufferPointer() : "Compiler failed");
        return false;
    }
    return true;
}

#include "earth.h"
#include "bluenoise.h"

struct Renderer {
    EarthProvider* earth=nullptr;
    bool usingEarth=false, coarse=false;
    void clearEarth() {
        if (earth) {
            earth->~EarthProvider();
            free(earth);
            earth=nullptr;
        }
        usingEarth=false;
    }
    ~Renderer() { clearEarth(); }
    Ref<ID3D11Device> device;
    Ref<ID3D11DeviceContext> immediate, ctx;
    Ref<ID3D11Buffer> constants;
    Ref<ID3D11SamplerState> sampler;
    Ref<ID3D11ShaderResourceView> noise, blueNoise, depthView;
    Ref<ID3D11Texture2D> depth;
    Ref<ID3D11BlendState> blend;
    Ref<ID3D11VertexShader> vertex;
    Ref<ID3D11PixelShader> transmission, march, accumulate, resolve, flare, lightFill;
    Ref<ID3D11PixelShader> bake, orbit, direct, globalAtlas;
    Target atlas[2], preview;
    int readyStrips[2]={};
    int64_t epoch[2]={INT64_MIN,INT64_MIN};
    float atlasKey[3]={};
    Target sunlight, color, meta, history[2], ranges[2];
    Volume lightVolume[2];
    LightState lights;
    UINT width=0, height=0, head=0, age=0, lastId=0, stillFrames=0;
    bool temporal=false;
    Params previous = {};
    D3D11_TEXTURE2D_DESC last = {};
    void resetHistory() {
        age=0;
        epoch[0]=epoch[1]=INT64_MIN;
        stillFrames=0;
        lights=LightState{};
    }

    bool shaders(const char* src,EarthProvider* provider=nullptr) {
        diagCompiling = true; // [DIAG-TEMP]
        LARGE_INTEGER st0 = {}, st1 = {};
        QueryPerformanceCounter(&st0);
        Ref<ID3D11PixelShader> generator, gAtlas;
        if (provider && !provider->replayMode) {
            Ref<ID3DBlob> code;
            if (!compile(src,"WeatherProbe","ps_5_0",code)) { diagCompiling = false; return false; }
            CHECK(device->CreatePixelShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,&generator.p));
        }
        if (provider && provider->replayMode) {
            Ref<ID3DBlob> code;
            if (!compile(src,"GlobalAtlas","ps_5_0",code)) { diagCompiling = false; return false; }
            CHECK(device->CreatePixelShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,&gAtlas.p));
        }
        Ref<ID3DBlob> v, m, a, r, t, b, o, d, f, l;
        if (!compile(src,"Triangle","vs_5_0",v)
            || !compile(src,"BakeWeather","ps_5_0",b)
            || !compile(src,"Orbit","ps_5_0",o)
            || !compile(src,"DirectOrbit","ps_5_0",d)) { diagCompiling = false; return false; }
#ifndef ASVC_FAST_ORBIT
        if (!compile(src,"March","ps_5_0",m)
            || !compile(src,"Transmission","ps_5_0",t)
            || !compile(src,"Accumulate","ps_5_0",a)
            || !compile(src,"Flare","ps_5_0",f)
            || !compile(src,"LightSlice","ps_5_0",l)
            || !compile(src,"Resolve","ps_5_0",r)) { diagCompiling = false; return false; }
#endif
        diagCompiling = false; // [DIAG-TEMP]
        if (startupLen + 1 < sizeof(startupLog)) {
            QueryPerformanceCounter(&st1);
            int n = snprintf(startupLog + startupLen, sizeof(startupLog) - startupLen,
                             "shadersTotal=%.0fms ", diagNowMs(st0, st1));
            if (n > 0) startupLen += size_t(n) < sizeof(startupLog) - startupLen ? size_t(n) : sizeof(startupLog) - startupLen - 1;
        }
        Ref<ID3D11VertexShader> vs;
        Ref<ID3D11PixelShader> ps, ts, rs, light, bs, os, ds, fs, ls;
        CHECK(device->CreateVertexShader(v->GetBufferPointer(),v->GetBufferSize(),nullptr,&vs.p));
        CHECK(device->CreatePixelShader(b->GetBufferPointer(),b->GetBufferSize(),nullptr,&bs.p));
        CHECK(device->CreatePixelShader(o->GetBufferPointer(),o->GetBufferSize(),nullptr,&os.p));
        CHECK(device->CreatePixelShader(d->GetBufferPointer(),d->GetBufferSize(),nullptr,&ds.p));
#ifndef ASVC_FAST_ORBIT
        CHECK(device->CreatePixelShader(f->GetBufferPointer(),f->GetBufferSize(),nullptr,&fs.p));
        CHECK(device->CreatePixelShader(t->GetBufferPointer(),t->GetBufferSize(),nullptr,&light.p));
        CHECK(device->CreatePixelShader(m->GetBufferPointer(),m->GetBufferSize(),nullptr,&ps.p));
        CHECK(device->CreatePixelShader(a->GetBufferPointer(),a->GetBufferSize(),nullptr,&ts.p));
        CHECK(device->CreatePixelShader(r->GetBufferPointer(),r->GetBufferSize(),nullptr,&rs.p));
        CHECK(device->CreatePixelShader(l->GetBufferPointer(),l->GetBufferSize(),nullptr,&ls.p));
#endif
        transmission.take(light); vertex.take(vs); march.take(ps); accumulate.take(ts); resolve.take(rs);
        flare.take(fs); bake.take(bs); orbit.take(os); direct.take(ds); lightFill.take(ls);
        globalAtlas.take(gAtlas);
        if (provider) {
            provider->generate.take(generator);
            provider->schedule={};
            provider->detailReady=false;
        }
        epoch[0]=epoch[1]=INT64_MIN;
        age=0;
        lights=LightState{};
        return true;
    }

    bool init(ID3D11Resource* anchor, const void* bytes, const char* src, EarthProvider* provider) {
        anchor->GetDevice(&device.p);
        device->GetImmediateContext(&immediate.p);
        CHECK(device->CreateDeferredContext(0,&ctx.p));
        D3D11_BUFFER_DESC buf = {};
        buf.ByteWidth=sizeof(Params); buf.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
        CHECK(device->CreateBuffer(&buf,nullptr,&constants.p));
        D3D11_TEXTURE3D_DESC tex = {};
        tex.Width=tex.Height=tex.Depth=128;
        tex.MipLevels=1; tex.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
        tex.Usage=D3D11_USAGE_IMMUTABLE; tex.BindFlags=D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA data = {bytes,128*4,128*128*4};
        Ref<ID3D11Texture3D> volume;
        CHECK(device->CreateTexture3D(&tex,&data,&volume.p));
        CHECK(device->CreateShaderResourceView(volume.p,nullptr,&noise.p));
        D3D11_TEXTURE2D_DESC bn = {};
        bn.Width=bn.Height=64; bn.MipLevels=bn.ArraySize=1;
        bn.Format=DXGI_FORMAT_R8G8_UNORM; bn.SampleDesc.Count=1;
        bn.Usage=D3D11_USAGE_IMMUTABLE; bn.BindFlags=D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA bnData = {blueNoise64,64*2,0};
        Ref<ID3D11Texture2D> bnTex;
        CHECK(device->CreateTexture2D(&bn,&bnData,&bnTex.p));
        CHECK(device->CreateShaderResourceView(bnTex.p,nullptr,&blueNoise.p));
        D3D11_SAMPLER_DESC s = {};
        s.AddressU=s.AddressV=s.AddressW=D3D11_TEXTURE_ADDRESS_WRAP;
        s.Filter=D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        s.MaxLOD=FLT_MAX; s.MaxAnisotropy=1; s.ComparisonFunc=D3D11_COMPARISON_NEVER;
        CHECK(device->CreateSamplerState(&s,&sampler.p));
        D3D11_BLEND_DESC b = {};
        auto& rt=b.RenderTarget[0];
        rt.BlendEnable=TRUE;
        rt.SrcBlend=rt.SrcBlendAlpha=D3D11_BLEND_ONE;
        rt.DestBlend=rt.DestBlendAlpha=D3D11_BLEND_INV_SRC_ALPHA;
        rt.BlendOp=rt.BlendOpAlpha=D3D11_BLEND_OP_ADD;
        rt.RenderTargetWriteMask=7; // preserve Unity's alpha
        CHECK(device->CreateBlendState(&b,&blend.p));
        if (!sunlight.create(device.p,256,256,DXGI_FORMAT_R16G16B16A16_FLOAT)) return false;
        return shaders(src,provider);
    }

    bool prepareDepth(ID3D11DepthStencilView* dsv, UINT w, UINT h) {
        Ref<ID3D11Resource> resource;
        dsv->GetResource(&resource.p);
        D3D11_TEXTURE2D_DESC desc;
        ((ID3D11Texture2D*)resource.p)->GetDesc(&desc);
        if (desc.Width!=w || desc.Height!=h || desc.ArraySize!=1) {
            strcpy(message,"Depth and camera targets differ"); return false;
        }
        if (!depthView.p || desc.Width!=last.Width || desc.Height!=last.Height ||
            desc.Format!=last.Format || desc.SampleDesc.Count!=last.SampleDesc.Count ||
            desc.SampleDesc.Quality!=last.SampleDesc.Quality) {
            auto copy=desc;
            copy.BindFlags=D3D11_BIND_SHADER_RESOURCE; copy.MiscFlags=0;
            D3D11_SHADER_RESOURCE_VIEW_DESC srv = {};
            srv.ViewDimension=desc.SampleDesc.Count>1 ? D3D11_SRV_DIMENSION_TEXTURE2DMS : D3D11_SRV_DIMENSION_TEXTURE2D;
            srv.Texture2D.MipLevels=1;
            switch(desc.Format) {
            case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT:
                copy.Format=DXGI_FORMAT_R24G8_TYPELESS; srv.Format=DXGI_FORMAT_R24_UNORM_X8_TYPELESS; break;
            case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_D32_FLOAT:
                copy.Format=DXGI_FORMAT_R32_TYPELESS; srv.Format=DXGI_FORMAT_R32_FLOAT; break;
            case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
                copy.Format=DXGI_FORMAT_R32G8X24_TYPELESS; srv.Format=DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS; break;
            case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_D16_UNORM:
                copy.Format=DXGI_FORMAT_R16_TYPELESS; srv.Format=DXGI_FORMAT_R16_UNORM; break;
            default: snprintf(message,sizeof message,"Unknown depth %d",desc.Format); return false;
            }
            depthView.clear(); depth.clear();
            CHECK(device->CreateTexture2D(&copy,nullptr,&depth.p));
            CHECK(device->CreateShaderResourceView(depth.p,&srv,&depthView.p));
            last=desc;
        }
        ctx->CopyResource(depth.p,resource.p);
        return true;
    }

    bool continues(const Params& p) const {
        // Reject cuts, time warp, relighting and changes to cloud geometry.
        // Scale the translation cutoff above the cloud deck so high-altitude
        // zoom steps (small screen shift) retain 2-frame temporal anti-aliasing.
        const Params& q=previous;
        float dt=p.style[2]-q.style[2];
        float alt=sqrtf(p.camera[0]*p.camera[0]+p.camera[1]*p.camera[1]+p.camera[2]*p.camera[2])-p.camera[3];
        float cut=1000.f + .10f*fmaxf(0.f, alt - p.layer[1]);
        return p.camera[3]==q.camera[3] && distanceSquared(p.camera,q.camera)<cut*cut
            && distanceSquared(p.forward,q.forward)<.05f && distanceSquared(p.sun,q.sun)<.0001f
            && dt>-.002f && dt<.002f && p.style[0]==q.style[0] && p.style[1]==q.style[1]
            && !memcmp(p.effects,q.effects,sizeof p.effects)
            && !memcmp(p.options,q.options,sizeof p.options) && !memcmp(p.layer,q.layer,sizeof p.layer)
            && !memcmp(p.target,q.target,sizeof p.target);
    }

    // Render one horizontal strip into the final texture. Only expose
    // completed maps to the camera, including after a shader reload.
    bool bakeStrip(Params& p, Target& map, int size, int strip, int count, float phase) {
        if (!map.write.p || map.width!=UINT(2*size) || map.height!=UINT(size)) {
            map.clear();
            if (!map.create(device.p,2*size,size,DXGI_FORMAT_R8G8B8A8_UNORM,true)) return false;
        }
        p.orbit[2]=phase;
        p.orbit[3]=(float)size;
        ctx->UpdateSubresource(constants.p,0,nullptr,&p,0,0);
        float rows=(float)size/count;
        D3D11_VIEWPORT tile={0,strip*rows,2.f*size,rows,0,1};
        ctx->RSSetViewports(1,&tile);
        ctx->OMSetRenderTargets(1,&map.write.p,nullptr);
        ctx->PSSetShader(bake.p,nullptr,0);
        ctx->Draw(3,0);
        ctx->OMSetRenderTargets(0,nullptr,nullptr);
        if (strip+1==count) ctx->GenerateMips(map.read.p);
        return true;
    }

    // Bake and permanently cache a native 16384x8192 dual Lambert equal-area 3-layer
    // global cloud atlas (R=low, G=mid, B=high, A=relief; ~1.55-2.35 km/texel globally!)
    // for static ERA5 replay, with automatic fallback to 8192x4096 on lower-VRAM GPUs.
    // Bakes 2 strips/frame (32 frames total); serves an instant 2048x1024 preview on frame 1.
    int replayAtlasSize = 8192;
    bool prepareReplayAtlas(Params& p) {
        int replaySize = replayAtlasSize;
        int replayStrips = replaySize >= 8192 ? 64 : 32;
        const int64_t replayTag = 0x5245504C41590002LL;
        if (epoch[0] != replayTag) {
            epoch[0] = replayTag;
            readyStrips[0] = 0;
            epoch[1] = INT64_MIN; // preview not yet baked
            diagAtlasStarted = true; // [DIAG-TEMP]
            diagAtlasLogged = false;
            QueryPerformanceCounter(&diagAtlasStart);
        }
        if (readyStrips[0] < replayStrips) {
            for (int k=0; k<2 && readyStrips[0]<replayStrips; k++) {
                if (!bakeStrip(p,atlas[0],replaySize,readyStrips[0],replayStrips,0.f)) {
                    if (replaySize > 4096 && readyStrips[0] == 0) {
                        atlas[0].clear();
                        replayAtlasSize = replaySize = 4096;
                        replayStrips = 32;
                        if (!bakeStrip(p,atlas[0],replaySize,0,replayStrips,0.f)) return false;
                    } else return false;
                }
                ++readyStrips[0];
            }
            if (diagAtlasStarted && !diagAtlasLogged && readyStrips[0] >= replayStrips) { // [DIAG-TEMP]
                LARGE_INTEGER tEnd = {};
                QueryPerformanceCounter(&tEnd);
                diagAtlasLogged = true;
                if (startupLen + 1 < sizeof(startupLog)) {
                    int n = snprintf(startupLog + startupLen, sizeof(startupLog) - startupLen,
                                     "atlasReady(%dx%d)=%.0fms ", 2*replaySize, replaySize, diagNowMs(diagAtlasStart, tEnd));
                    if (n > 0) startupLen += size_t(n) < sizeof(startupLog) - startupLen ? size_t(n) : sizeof(startupLog) - startupLen - 1;
                }
            }
        }
        ID3D11ShaderResourceView* maps[2];
        if (readyStrips[0] < replayStrips) {
            if (epoch[1] != replayTag) {
                if (!bakeStrip(p,preview,1024,0,1,0.f)) return false;
                epoch[1] = replayTag;
            }
            maps[0]=maps[1]=preview.read.p;
            p.orbit[1]=0.f;
            p.orbit[3]=1024.f/1536.f;
        } else {
            maps[0]=maps[1]=atlas[0].read.p;
            p.orbit[1]=0.f;
            p.orbit[3]=(float)replaySize/1536.f;
        }
        ctx->PSSetShaderResources(8,2,maps);
        return true;
    }

    // The stock cycle repeats every six hours. Earth uses absolute minute
    // keys, and each strip samples only its own complete geographic field.
    bool prepareWeather(Params& p,const EarthRequest* request,const asvc_weather::Schedule::Step& step) {
        if (request && earth->replayMode)
            return true; // already prepared & bound once per frame in draw()
        if (request) {
            // Reuse the weather pass for one periodic 1024 x 512 detail
            // texture. Its coordinates are independent of clock and seed.
            if (!earth->detailReady) {
                if (!bakeStrip(p,earth->detail,512,0,1,-1)) return false;
                earth->detailReady=true;
            }
            ctx->PSSetShaderResources(10,1,&earth->detail.read.p);
        }
        const float key[]={p.camera[3],p.style[0],p.layer[2]};
        if (memcmp(key,atlasKey,sizeof key)) {
            memcpy(atlasKey,key,sizeof key);
            epoch[0]=epoch[1]=INT64_MIN;
        }
        if (request && step.first==asvc_weather::Schedule::preview) {
            p.orbit[3]=0; // sample the complete geographic preview directly
            return true;
        }
        const float period=6.28318530718f;
        float minute=p.style[2]*(360.f/period);
        int64_t first=request ? int64_t(floor(request->time/asvc_weather::interval)) : int64_t(floorf(minute));
        int current=first&1, next=1-current;
        const int strips=12;
        bool budget=true;
        for (int i=0;i<2;i++) {
            int64_t tick=request ? first+i : (first+i)%360;
            int slot=tick&1;
            if (request && i && step.first==step.second) break;
            if (epoch[slot]!=tick) {
                epoch[slot]=tick;
                readyStrips[slot]=0;
            }
            if (budget && readyStrips[slot]<strips) {
                float phase=request ? float(i) : float(tick)*(period/360);
                if (!bakeStrip(p,atlas[slot],1536,readyStrips[slot],strips,phase)) return false;
                ++readyStrips[slot];
                budget=false;
            }
        }
        ID3D11ShaderResourceView* maps[2];
        if (request && readyStrips[current]<strips) {
            p.orbit[3]=0;
            return true;
        }
        if (readyStrips[current]<strips) {
            // On entry and during fast time warp use a complete, lower
            // resolution snapshot of the current sky, never stale tiles.
            if (!bakeStrip(p,preview,384,0,1,p.style[2])) return false;
            maps[0]=maps[1]=preview.read.p;
            p.orbit[1]=0;
            p.orbit[3]=.25f;
        } else {
            maps[0]=atlas[current].read.p;
            maps[1]=readyStrips[next]==strips && (!request || step.first!=step.second) ? atlas[next].read.p : maps[0];
            p.orbit[1]=request ? step.blend : minute-float(first);
            p.orbit[3]=1;
        }
        ctx->PSSetShaderResources(8,2,maps);
        return true;
    }

    // Unity supplies the actual emission texture. The active render target
    // during a plugin event may already have switched back to camera color.
    struct Capture {
        Ref<ID3D11ShaderResourceView> view;
        ID3D11Texture2D* texture=nullptr; // held by view
        UINT width=0, height=0;
        int ids[32]={};

        bool bind(ID3D11Device* device, int id, ID3D11Texture2D* next) {
            if (texture!=next) {
                view.clear();
                texture=nullptr;
                memset(ids,0,sizeof ids);
                if (!next) return true;
                D3D11_TEXTURE2D_DESC desc;
                next->GetDesc(&desc);
                if (desc.SampleDesc.Count!=1 ||
                    (desc.Format!=DXGI_FORMAT_R16G16B16A16_FLOAT &&
                     desc.Format!=DXGI_FORMAT_R16G16B16A16_TYPELESS)) return false;
                D3D11_SHADER_RESOURCE_VIEW_DESC srv={};
                srv.Format=DXGI_FORMAT_R16G16B16A16_FLOAT;
                srv.ViewDimension=D3D11_SRV_DIMENSION_TEXTURE2D;
                srv.Texture2D.MipLevels=1;
                if (FAILED(device->CreateShaderResourceView(next,&srv,&view.p))) return false;
                texture=next;
                width=desc.Width;
                height=desc.Height;
            }
            if (next) ids[id&31]=id;
            return true;
        }
        bool matches(UINT id,UINT w,UINT h) const {
            return view.p && ids[id&31]==int(id) && width==w && height==h;
        }
    } plume, backdrop;
    bool paired[32]={};

    Ref<ID3D11RenderTargetView> extinction;
    UINT flareFrame=0;
    bool bindFlare(ID3D11Texture2D* texture) {
        extinction.clear();
        if (!texture) return true;
        D3D11_TEXTURE2D_DESC desc;
        texture->GetDesc(&desc);
        if (desc.Width!=4 || desc.Height!=4 || desc.SampleDesc.Count!=1 ||
            !(desc.BindFlags&D3D11_BIND_RENDER_TARGET)) return false;
        D3D11_RENDER_TARGET_VIEW_DESC view={};
        view.ViewDimension=D3D11_RTV_DIMENSION_TEXTURE2D;
        view.Format=desc.Format;
        if (view.Format==DXGI_FORMAT_R8G8B8A8_TYPELESS) view.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
        if (view.Format==DXGI_FORMAT_B8G8R8A8_TYPELESS) view.Format=DXGI_FORMAT_B8G8R8A8_UNORM;
        return SUCCEEDED(device->CreateRenderTargetView(texture,&view,&extinction.p));
    }

    void attenuateFlare(UINT id,const Params& frame) {
        if (!extinction.p || !age || lastId+1!=id || flareFrame==id ||
            distanceSquared(previous.camera,frame.camera)>1000*1000 ||
            distanceSquared(previous.sun,frame.sun)>.0001f) return;
        D3D11_VIEWPORT viewport={0,0,4,4,0,1};
        ctx->RSSetViewports(1,&viewport);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vertex.p,nullptr,0);
        ctx->UpdateSubresource(constants.p,0,nullptr,&previous,0,0);
        ctx->PSSetConstantBuffers(0,1,&constants.p);
        ctx->PSSetSamplers(0,1,&sampler.p);
        ctx->PSSetShaderResources(3,1,&history[head].read.p);
        ctx->PSSetShader(flare.p,nullptr,0);
        ctx->OMSetRenderTargets(1,&extinction.p,nullptr);
        ctx->OMSetBlendState(blend.p,nullptr,~0u);
        ctx->Draw(3,0);
        Ref<ID3D11CommandList> commands;
        if (SUCCEEDED(ctx->FinishCommandList(FALSE,&commands.p))) {
            immediate->ExecuteCommandList(commands.p,TRUE);
            flareFrame=id;
        }
    }

    bool draw(Params p, UINT id,const EarthRequest* request) {
        bool paused=p.options[0]<0;
        if (paused) p.options[0]=-p.options[0];
        Ref<ID3D11RenderTargetView> screen;
        Ref<ID3D11DepthStencilView> dsv;
        immediate->OMGetRenderTargets(1,&screen.p,&dsv.p);
        if (!screen.p || !dsv.p) {
            snprintf(message,sizeof message,"Camera target missing (color %d depth %d)",!!screen.p,!!dsv.p);
            return false;
        }
        Ref<ID3D11Resource> surface;
        screen->GetResource(&surface.p);
        D3D11_TEXTURE2D_DESC desc;
        ((ID3D11Texture2D*)surface.p)->GetDesc(&desc);
        UINT w=desc.Width,h=desc.Height;
        UINT div=(UINT)p.options[0];
        if (!div || div>4 || !w || !h) return false;
        UINT rw=(w+div-1)/div, rh=(h+div-1)/div;
        // Scale the handoff with cloud size and keep the volume through
        // the highest configured cloud. Map cameras always use shells.
        const float* eye=p.camera;
        float altitude=sqrtf(eye[0]*eye[0]+eye[1]*eye[1]+eye[2]*eye[2])-eye[3];
        float ceiling=fmaxf(p.options[3],p.layer[1]+.46f*(p.layer[1]-p.layer[0]));
        float start=fmaxf(40000*p.style[0],ceiling+10000);
        // Keep the full ground-based zoom range in volume on Earth.
        // Scale the floor down on smaller worlds, including stock Kerbin.
        start=fmaxf(start,fminf(160000.f,eye[3]*.026f));
        float x=fminf(1,fmaxf(0,(altitude-start)/(30000*p.style[0])));
        p.orbit[0]=p.style[3]==5 ? 0 : p.forward[3]!=0 ? 1 : x*x*(3-2*x);
        bool orbital=p.orbit[0]>=1;
        bool restore=p.forward[3]==0 && p.style[3]==0 && plume.matches(id,w,h) &&
            (!paired[id&31] || backdrop.matches(id,w,h));
        p.foreground[0]=restore ? (paired[id&31] ? 2.f : 1.f) : 0.f;
        bool single=orbital && div==1;
        const bool filter=!orbital && p.forward[3]==0 && p.style[3]==0;
        if (!filter) age=0;
        if (!single && (rw!=width || rh!=height || filter!=temporal)) {
            width=height=0;
            age=0;
            for (int i=0;i<2;i++) {
                history[i].clear(); ranges[i].clear();
                if (filter && (!history[i].create(device.p,rw,rh,DXGI_FORMAT_R16G16B16A16_FLOAT)
                    || !ranges[i].create(device.p,rw,rh,DXGI_FORMAT_R32G32B32A32_FLOAT))) return false;
            }
            if (!color.create(device.p,rw,rh,DXGI_FORMAT_R16G16B16A16_FLOAT) ||
                !meta.create(device.p,rw,rh,filter ? DXGI_FORMAT_R32G32B32A32_FLOAT : DXGI_FORMAT_R32G32_FLOAT)) return false;
            temporal=filter;
            width=rw; height=rh;
        }
        if (!prepareDepth(dsv.p,w,h)) return false;
        p.target[0]=(float)w; p.target[1]=(float)h;
        p.target[2]=(float)last.SampleDesc.Count;
        D3D11_RENDER_TARGET_VIEW_DESC view;
        screen->GetDesc(&view);
        p.target[3]=(view.Format==DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                     view.Format==DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
        // Only local daylight needs a sun-space transmittance map.
        float horizon=eye[0]*p.sun[0]+eye[1]*p.sun[1]+eye[2]*p.sun[2];
        float limit=eye[3]+40000*p.style[0];
        bool local=p.forward[3]==0 && (p.style[3]==0 || p.style[3]==3) && horizon>0 &&
            eye[0]*eye[0]+eye[1]*eye[1]+eye[2]*eye[2]<limit*limit;
        if (!local) p.effects[0]=p.effects[1]=0;
        // Tall storms cast onto the lower deck independently of air and surface effects.
        bool lightMap=local && (p.effects[0]>0 || p.effects[1]>0 || p.options[3]>p.layer[1]);
        p.temporal[2]=lightMap ? 1.f : 0.f;
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vertex.p,nullptr,0);
        ctx->PSSetConstantBuffers(0,1,&constants.p);
        ctx->PSSetSamplers(0,1,&sampler.p);
        ctx->PSSetShaderResources(0,1,&noise.p);
        ctx->PSSetShaderResources(last.SampleDesc.Count>1 ? 2 : 1,1,&depthView.p);
        asvc_weather::Schedule pending;
        asvc_weather::Schedule::Step step;
        if (request && earth) {
            pending=earth->schedule;
            if (!earth->record(ctx.p,*request,pending,step)) request=nullptr;
        } else request=nullptr;
        bool previewEarth=request && step.first==asvc_weather::Schedule::preview;
        bool earthReset = usingEarth!=(request!=nullptr) || step.reset || previewEarth!=coarse;
        if (earthReset) {
            age=0;
            // In static replay mode keep the baked 8192x4096 global atlas cached across scene switches!
            if (!(request && earth && earth->replayMode))
                epoch[0]=epoch[1]=INT64_MIN;
        }
        if (request) {
            p.temporal[3]=earth->replayMode ? float(earth->replayH) : (previewEarth ? 90.f : 360.f);
            p.orbit[1]=step.blend;
            // Ensure the 8192x4096 replay atlas is always baked/bound for both orbit and distantDeck() in flight.
            if (earth->replayMode)
                prepareReplayAtlas(p);
        }
        bool hadHistory = age > 0;
        bool historyReset = !filter || !age || id!=lastId+1 || !continues(p);
        if (historyReset) age=0;
        if (age) {
            memcpy(p.oldCamera,previous.camera,sizeof p.oldCamera);
            memcpy(p.oldRight,previous.right,sizeof p.oldRight);
            memcpy(p.oldUp,previous.up,sizeof p.oldUp);
            memcpy(p.oldForward,previous.forward,sizeof p.oldForward);
            p.temporal[0]=(float)(age>9 ? 9 : age);
            p.temporal[1]=(float)(age%1008u); // whole 2x2, 3x3 and 4x4 cycles
        }
        if (p.orbit[0]>0 && !prepareWeather(p,request,step)) {
            if (!request) return false;
            p.orbit[3]=0; // resource pressure: use the condition maps without an orbital bake
        }
        // In steady flight render a rotating sub-grid, then reconstruct
        // the normal history resolution. Keep full updates on cuts, warp,
        // rapid motion and diagnostic views. Bake passes borrow orbit.z,
        // so always set it again before tracing the blended flight image.
        UINT stride=1;
        // Stored-field stages retire the moving sub-grid; the legacy sparse
        // path stays available through Configure(0) for A/B captures.
        bool slow=request ? (earth->replayMode || (!previewEarth && fabs(request->time-earth->schedule.previous)<.5)) :
            fabsf(p.style[2]-previous.style[2])<.00015f;
        // A pure FOV zoom keeps the eye and forward axis fixed while the view
        // basis scales. The sparse sub-grid then mixes observations from older
        // projections, softening edges while zooming. Treat any visible FOV
        // change like other view motion and trace the full grid on those frames.
        float upNow=p.up[0]*p.up[0]+p.up[1]*p.up[1]+p.up[2]*p.up[2];
        float upOld=previous.up[0]*previous.up[0]+previous.up[1]*previous.up[1]+previous.up[2]*previous.up[2];
        bool fovChange=!(experiment & 32) && filter && age && upOld>1e-12f &&
            distanceSquared(p.camera,previous.camera)<1e-4f &&
            distanceSquared(p.forward,previous.forward)<1e-8f &&
            directionDot(p.right,previous.right)>.99999f && directionDot(p.up,previous.up)>.99999f &&
            upOld>upNow*1.075f; // fast zoom-in only
        if (!fovChange && !(experiment & 4) && slow && filter && age>=2 &&
            distanceSquared(p.camera,previous.camera)<10000 &&
            distanceSquared(p.forward,previous.forward)<.0025f &&
            distanceSquared(p.up,previous.up)<.0025f &&
            distanceSquared(p.right,previous.right)<.0025f) {
            // Reproject smooth climbs at every target size. Keep the denser grid for
            // fast pans and the transition between volume and shells.
            stride=age>=6 && p.orbit[0]==0 &&
                distanceSquared(p.camera,previous.camera)<3600 &&
                distanceSquared(p.forward,previous.forward)<.0004f &&
                distanceSquared(p.up,previous.up)<.0004f &&
                distanceSquared(p.right,previous.right)<.0004f ? 3 : 2;
        }
        // On settled views with enough spatial support, spread a refresh
        // over 16 frames (<1.5 m/frame, <7 deg/s). Keep denser updates on
        // motion and while settling the paused image (pause cache waits 12 frames).
        if (!fovChange && !(experiment & 4) && stride==3 && !paused && age>=12 && rw>=1280 && rh>=720 &&
            distanceSquared(p.camera,previous.camera)<2.25f &&
            distanceSquared(p.forward,previous.forward)<.000004f &&
            distanceSquared(p.up,previous.up)<.000004f &&
            distanceSquared(p.right,previous.right)<.000004f)
            stride=4;
        p.orbit[2]=stride>1 ? float(stride) : 0.f;
        // Pause still renders the game and its UI. Reuse a converged
        // cloud image only for an unchanged local view and weather.
        // Re-read scene depth and resolve every frame for foreground FX.
        bool still=paused && filter && age &&
            !memcmp(&p,&previous,offsetof(Params,oldCamera)) &&
            (!request || (!previewEarth && request->time==earth->schedule.previous &&
                          p.orbit[1]==previous.orbit[1]));
        stillFrames=still ? (stillFrames<12 ? stillFrames+1 : 12) : 0;
        bool reuse=stillFrames==12;
        // Lighting volume: a 128x128x96 tangent-radial grid evaluated once per
        // voxel (LightSlice) instead of a 15-probe sun march per lit sample.
        // Horizontal axes lie in the local tangent plane and Z spans [0, ceiling],
        // so horizontal cloud decks never slice diagonally across voxel planes.
        // Rebuilds write the inactive buffer a few slices per frame and are
        // published only after the command list executes.
        LightState next=lights;
        const float lightExtent=32000.f, lightSpan=ceiling+200.f;
        const int lightW=128, lightD=96, lightBudget=16;
        const bool lightBand = altitude <= ceiling + lightExtent*.5f + 500.f;
        bool lightFilling=false;
        if (!(experiment & 1) || !filter || p.orbit[0] >= 1.f || !lightBand) {
            next.bound=false; next.build=-1; next.slices=0;
        } else if (!single && !reuse) {
            bool skipped = !hadHistory || id != lastId + 1;
            bool structural = memcmp(p.layer, next.layer, sizeof next.layer) != 0 ||
                p.options[3] != next.stormTop || p.style[0] != next.scale ||
                p.camera[3] != next.radius || p.temporal[3] != next.earth ||
                (p.effects[1] > 0.f) != next.bounce;
            auto sunDist2 = [&](const float* s) {
                return (p.sun[0]-s[0])*(p.sun[0]-s[0])
                     + (p.sun[1]-s[1])*(p.sun[1]-s[1])
                     + (p.sun[2]-s[2])*(p.sun[2]-s[2]);
            };
            bool hardReset = earthReset || skipped || structural;
            if (hardReset) {
                next.bound=false; next.build=-1; next.slices=0;
            } else if (next.bound) {
                // Drop the active volume if its own weather/sun/anchor has
                // drifted too far (never sample an hours-old volume in time warp).
                bool activeBad = lightDrifted(p.camera, next.activeBasis, .38f*lightExtent) ||
                    fabsf(p.style[2]-next.activePhase) > .035f ||
                    sunDist2(next.activeSun) > .01f ||
                    fabsf(p.orbit[1]-next.activeBlend) > .08f;
                if (activeBad) next.bound=false;
            }
            const LightBasis& refBasis = next.build >= 0 ? next.buildBasis : next.activeBasis;
            float refPhase = next.build >= 0 ? next.buildPhase : next.activePhase;
            float refBlend = next.build >= 0 ? next.buildBlend : next.activeBlend;
            const float* refSun = next.build >= 0 ? next.buildSun : next.activeSun;
            // Relax thresholds while a 6-frame rebuild is already in flight so
            // steady cruise or time warp finishes fresh volumes instead of
            // restarting forever.
            float driftLimit = next.build >= 0 ? .34f*lightExtent : .18f*lightExtent;
            float phaseLimit = next.build >= 0 ? .06f : .015f;
            float sunLimit   = next.build >= 0 ? .01f : 1e-4f;
            float blendLimit = next.build >= 0 ? .08f : .02f;
            bool drifted = (next.bound || next.build >= 0) &&
                lightDrifted(p.camera, refBasis, driftLimit);
            bool stale = (next.bound || next.build >= 0) &&
                (fabsf(p.style[2]-refPhase) > phaseLimit ||
                 sunDist2(refSun) > sunLimit ||
                 fabsf(p.orbit[1]-refBlend) > blendLimit);
            // During extreme time warp (>0.004 phase/frame -> >0.024 across 6 frames),
            // avoid burning build work on a volume that will already be stale on publish.
            float phaseRate = (!hardReset && hadHistory && id == lastId + 1)
                ? fabsf(p.style[2] - previous.style[2]) : 0.f;
            bool extremeWarp = phaseRate > .005f;
            bool restart = !extremeWarp && ((!next.bound && next.build < 0) || drifted || stale);
            if (extremeWarp) {
                next.bound = false; next.build = -1; next.slices = 0;
            } else if (restart) {
                float anchor[4] = { p.camera[0], p.camera[1], p.camera[2], p.camera[3] };
                if (!hardReset && hadHistory && id == lastId + 1) {
                    float dx = p.camera[0] - previous.camera[0];
                    float dy = p.camera[1] - previous.camera[1];
                    float dz = p.camera[2] - previous.camera[2];
                    float step = sqrtf(dx*dx + dy*dy + dz*dz);
                    if (step > 1.f && step < 4000.f) {
                        float lead = fminf(3.f * step, 3500.f) / step;
                        anchor[0] += dx * lead;
                        anchor[1] += dy * lead;
                        anchor[2] += dz * lead;
                    }
                }
                next.buildBasis = makeLightBasis(anchor, lightSpan);
                next.buildPhase=p.style[2]; next.buildBlend=p.orbit[1];
                next.buildSun[0]=p.sun[0]; next.buildSun[1]=p.sun[1]; next.buildSun[2]=p.sun[2];
                memcpy(next.layer, p.layer, sizeof next.layer);
                next.stormTop=p.options[3]; next.scale=p.style[0];
                next.radius=p.camera[3]; next.earth=p.temporal[3];
                next.bounce=p.effects[1] > 0.f;
                next.build=1-next.active; next.slices=0;
            }
            lightFilling=next.build >= 0;
        }
        if (lightFilling && !lightVolume[0].read.p) {
            for (int i=0;i<2;i++)
                if (!lightVolume[i].create(device.p,lightW,lightW,lightD,DXGI_FORMAT_R16G16B16A16_FLOAT)) return false;
        }
        ASVC_STAMP(0);
        ASVC_STAMP(5);
        if (lightFilling) {
            D3D11_VIEWPORT tile={0,0,(float)lightW,(float)lightW,0,1};
            ctx->RSSetViewports(1,&tile);
            ctx->PSSetShader(lightFill.p,nullptr,0);
            for (int i=0;i<3;i++) {
                p.lightEast[i]=next.buildBasis.east[i];
                p.lightNorth[i]=next.buildBasis.north[i];
                p.lightUp[i]=next.buildBasis.up[i];
            }
            p.lightEast[3]=lightExtent;
            p.lightNorth[3]=next.buildBasis.span;
            p.lightUp[3]=0;
            const int passes = lightD / lightBudget;
            for (int k=0;k<lightBudget && next.slices<lightD;k++) {
                // Interleave altitudes across rebuild frames so dense low-deck
                // slices are spread evenly instead of spiking the first frame.
                UINT z = (UINT)((next.slices % lightBudget) * passes + (next.slices / lightBudget));
                p.lightInfo[0]=(float)z; p.lightInfo[1]=1.f/lightD; p.lightInfo[2]=(float)lightD; p.lightInfo[3]=0;
                ctx->UpdateSubresource(constants.p,0,nullptr,&p,0,0);
                Ref<ID3D11RenderTargetView> slice;
                if (!lightVolume[next.build].slice(device.p,DXGI_FORMAT_R16G16B16A16_FLOAT,0,z,slice))
                    return false;
                ctx->OMSetRenderTargets(1,&slice.p,nullptr);
                ctx->Draw(3,0);
                ++next.slices;
            }
            ctx->OMSetRenderTargets(0,nullptr,nullptr);
            if (next.slices>=lightD) {
                next.active=next.build;
                next.activeBasis=next.buildBasis;
                next.activePhase=next.buildPhase;
                next.activeBlend=next.buildBlend;
                for (int i=0;i<3;i++) next.activeSun[i]=next.buildSun[i];
                next.bound=true; next.build=-1; next.slices=0;
            }
        }
        ASVC_STAMP(6);
        for (int i=0;i<3;i++) {
            p.lightEast[i]=next.activeBasis.east[i];
            p.lightNorth[i]=next.activeBasis.north[i];
            p.lightUp[i]=next.activeBasis.up[i];
        }
        p.lightEast[3]=lightExtent;
        p.lightNorth[3]=next.activeBasis.span;
        p.lightUp[3]=0;
        p.lightInfo[0]=0; p.lightInfo[1]=1.f/lightD; p.lightInfo[2]=(float)lightD; p.lightInfo[3]=next.bound ? 1.f : 0.f;
        ctx->UpdateSubresource(constants.p,0,nullptr,&p,0,0);
        if (lightMap && !reuse) {
            D3D11_VIEWPORT tile={0,0,256,256,0,1};
            ctx->RSSetViewports(1,&tile);
            ctx->OMSetRenderTargets(1,&sunlight.write.p,nullptr);
            ctx->PSSetShader(transmission.p,nullptr,0);
            ctx->Draw(3,0);
        }
        D3D11_VIEWPORT viewport={0,0,(float)rw,(float)rh,0,1};
        ASVC_STAMP(1);
        ctx->RSSetViewports(1,&viewport);
        UINT output=reuse ? head : 1-head;
        if (!single && !reuse) {
            ID3D11RenderTargetView* targets[]={color.write.p,meta.write.p};
            ctx->OMSetRenderTargets(2,targets,nullptr);
            if (lightMap) ctx->PSSetShaderResources(7,1,&sunlight.read.p);
            ID3D11ShaderResourceView* lightView=next.bound ? lightVolume[next.active].read.p : nullptr;
            ctx->PSSetShaderResources(17,1,&lightView);
            ctx->PSSetShaderResources(20,1,&blueNoise.p);
            if (stride>1) {
                D3D11_VIEWPORT compact={0,0,float((rw+stride-1)/stride),float((rh+stride-1)/stride),0,1};
                ctx->RSSetViewports(1,&compact);
            }
            ctx->PSSetShader(orbital ? orbit.p : march.p,nullptr,0);
            ctx->Draw(3,0);
            ASVC_STAMP(2);
            if (filter) {
                if (stride>1) ctx->RSSetViewports(1,&viewport);
                ID3D11RenderTargetView* next[]={history[1-head].write.p,ranges[1-head].write.p};
                ctx->OMSetRenderTargets(2,next,nullptr);
                ID3D11ShaderResourceView* inputs[]={color.read.p,meta.read.p,history[head].read.p,ranges[head].read.p};
                ctx->PSSetShaderResources(3,4,inputs);
                ctx->PSSetShader(accumulate.p,nullptr,0);
                ctx->Draw(3,0);
            }
        }
        viewport.Width=(float)w; viewport.Height=(float)h;
        if (single || reuse) ASVC_STAMP(2);
        ASVC_STAMP(3);
        ctx->RSSetViewports(1,&viewport);
        ctx->OMSetRenderTargets(1,&screen.p,nullptr);
        ctx->OMSetBlendState(blend.p,nullptr,~0u);
        ID3D11ShaderResourceView* results[]={filter ? history[output].read.p : color.read.p,
                                            filter ? ranges[output].read.p : meta.read.p};
        if (!single) ctx->PSSetShaderResources(3,2,results);
        if (restore) {
            ctx->PSSetShaderResources(11,1,&plume.view.p);
            if (paired[id&31]) ctx->PSSetShaderResources(16,1,&backdrop.view.p);
        }
        ctx->PSSetShader(single ? ((p.style[3]>6.5f && globalAtlas.p) ? globalAtlas.p : direct.p) : resolve.p,nullptr,0);
        ctx->Draw(3,0);
        Ref<ID3D11CommandList> commands;
        ASVC_STAMP(4);
        CHECK(ctx->FinishCommandList(FALSE,&commands.p));
        immediate->ExecuteCommandList(commands.p,TRUE);
        usingEarth=request!=nullptr;
        coarse=previewEarth;
        lights=next;
        if (earth) {
            earth->schedule=request ? pending : asvc_weather::Schedule{};
            if (request) {
                earth->body=request->body;
                earth->seed=request->seed;
            }
        }
        if (filter) {
            previous=p;
            lastId=id;
            head=output;
            if (!reuse) ++age;
        }
        snprintf(message,sizeof message,"Rendering %ux%u -> %ux%u color %d depth %d samples %u history %s mode %s weather %s stride %u%s%s%s",
                 rw,rh,w,h,view.Format,last.Format,last.SampleDesc.Count,
                 reuse ? "paused" : !filter ? "off" : age>1 ? "active" : "reset",
                 orbital ? "orbit" : p.orbit[0]>0 ? "transition" : "volume",
                 request ? (earth->replayMode ? "era5-replay" : previewEarth ? "earth-preview" : "earth") : "procedural",stride,
                 restore ? (paired[id&31] ? " particles" : " plume") : "",
                 flareFrame==id ? " flare" : "", next.bound ? " light" : "");
        return true;
    }
};

static Renderer renderer;
static Params frames[32];
static EarthRequest requests[32];
static bool earthFrames[32];
static int ids[32];
static bool ready;

static void __stdcall drawEvent(int id) {
    Guard lock;
    if (id<0) {
        int frame=~id;
        if (ready && ids[frame&31]==frame) renderer.attenuateFlare(frame,frames[frame&31]);
        return;
    }
    int slot=id&31;
    if (ready && ids[slot]==id && !renderer.draw(frames[slot],(UINT)id,earthFrames[slot] ? &requests[slot] : nullptr)) {
        // A recording can fail after writing a strip. Discard all pending
        // commands and never publish a partly updated schedule or atlas.
        Ref<ID3D11CommandList> discard;
        renderer.ctx->FinishCommandList(FALSE,&discard.p);
        if (renderer.earth) {
            renderer.earth->schedule={};
            renderer.earth->detailReady=false;
        }
        renderer.epoch[0]=renderer.epoch[1]=INT64_MIN;
        renderer.age=0;
    }
    if (ids[slot]==id) renderer.plume.ids[slot]=renderer.backdrop.ids[slot]=0;
}
// Compile the requested shader set once on cold entry. The Earth shader
// also contains the procedural path for bodies without an active provider.
static bool setup(ID3D11Resource* anchor,const void* bytes,const char* src,EarthProvider* provider) {
    Ref<ID3D11Device> device;
    anchor->GetDevice(&device.p);
    if (!ready || renderer.device.p!=device.p) {
        renderer.~Renderer();
        new (&renderer) Renderer();
        memset(ids,0,sizeof ids);
        ready=renderer.init(anchor,bytes,src,provider);
        return ready;
    }
    return !provider || renderer.shaders(src,provider);
}
API void* Setup(ID3D11Resource* anchor, const void* bytes, const char* src) {
    Guard lock;
    diagClear(); // [DIAG-TEMP]
    LARGE_INTEGER t0 = {}, t1 = {};
    QueryPerformanceCounter(&t0);
    bool ok = setup(anchor,bytes,src,nullptr);
    QueryPerformanceCounter(&t1);
    if (startupLen + 1 < sizeof(startupLog)) {
        int n = snprintf(startupLog + startupLen, sizeof(startupLog) - startupLen,
                         "Setup=%.0fms ", diagNowMs(t0, t1));
        if (n > 0) startupLen += size_t(n) < sizeof(startupLog) - startupLen ? size_t(n) : sizeof(startupLog) - startupLen - 1;
    }
    return ok ? (void*)drawEvent : nullptr;
}
API void* SetupEarth(ID3D11Resource* anchor,const void* bytes,const char* src,const uint8_t* data,int size) {
    Guard lock;
    diagClear(); // [DIAG-TEMP]
    LARGE_INTEGER t0 = {}, t1 = {}, t2 = {};
    QueryPerformanceCounter(&t0);
    if (!src || !data || (size!=asvc_weather::atlasBytes && !EarthProvider::isReplay(data,size))) return nullptr;
    void* memory=malloc(sizeof(EarthProvider));
    if (!memory) return nullptr;
    auto* candidate=new (memory) EarthProvider;
    Ref<ID3D11Device> device;
    anchor->GetDevice(&device.p);
    bool initOk = candidate->init(device.p,data,size);
    QueryPerformanceCounter(&t1);
    if (startupLen + 1 < sizeof(startupLog)) {
        int n = snprintf(startupLog + startupLen, sizeof(startupLog) - startupLen,
                         "earthInit=%.0fms ", diagNowMs(t0, t1));
        if (n > 0) startupLen += size_t(n) < sizeof(startupLog) - startupLen ? size_t(n) : sizeof(startupLog) - startupLen - 1;
    }
    if (!initOk || !setup(anchor,bytes,src,candidate)) {
        candidate->~EarthProvider();
        free(memory);
        return nullptr;
    }
    renderer.clearEarth();
    renderer.earth=candidate;
    QueryPerformanceCounter(&t2);
    if (startupLen + 1 < sizeof(startupLog)) {
        int n = snprintf(startupLog + startupLen, sizeof(startupLog) - startupLen,
                         "SetupEarth=%.0fms ", diagNowMs(t0, t2));
        if (n > 0) startupLen += size_t(n) < sizeof(startupLog) - startupLen ? size_t(n) : sizeof(startupLog) - startupLen - 1;
    }
    return (void*)drawEvent;
}
API int Reload(const char* src) {
    Guard lock;
    return ready && renderer.shaders(src,renderer.earth);
}
API int BindFlare(ID3D11Texture2D* texture) {
    Guard lock;
    return ready && renderer.bindFlare(texture);
}
API int SubmitExhaust(int id, ID3D11Texture2D* texture) {
    Guard lock;
    if (!ready || (texture && (id<=0 || ids[id&31]!=id))) return false;
    if (texture) renderer.paired[id&31]=false;
    return renderer.plume.bind(renderer.device.p,id,texture);
}
API int SubmitParticles(int id, ID3D11Texture2D* black, ID3D11Texture2D* white) {
    Guard lock;
    if (!ready) return false;
    if (!black && !white) return renderer.backdrop.bind(renderer.device.p,0,nullptr);
    if (id<=0 || ids[id&31]!=id || !black || !white || black==white) return false;
    renderer.paired[id&31]=true;
    return renderer.backdrop.bind(renderer.device.p,id,white) &&
           renderer.plume.bind(renderer.device.p,id,black);
}
API void SubmitFrame(int id, const float* values) {
    Guard lock;
    memcpy(&frames[id&31],values,offsetof(Params,target));
    earthFrames[id&31]=false;
    ids[id&31]=id;
}
API void SubmitEarth(int id,const float* values,double time,uint64_t seed,int body,const float* axes) {
    Guard lock;
    int slot=id&31;
    memcpy(&frames[slot],values,offsetof(Params,target));
    EarthRequest& request=requests[slot];
    request.time=time;
    request.seed=seed;
    request.body=body;
    memcpy(request.axes,axes,sizeof request.axes);
    earthFrames[slot]=true;
    ids[slot]=id;
}
API void Status(char* dst, int capacity) {
    Guard lock;
    snprintf(dst,capacity,"%s",message);
}
// [DIAG-TEMP] Startup timing diagnostics — remove before release
API void StartupTimings(char* dst, int capacity) {
    Guard lock;
    snprintf(dst,capacity,"%s",startupLog);
}
API int Validate(const char* src) {
    Ref<ID3DBlob> a,b,c,d,e,f,g,h,i,j,k;
    bool ok = compile(src,"Triangle","vs_5_0",a) && compile(src,"March","ps_5_0",b) &&
              compile(src,"Accumulate","ps_5_0",d) &&
              compile(src,"Transmission","ps_5_0",e) &&
              compile(src,"BakeWeather","ps_5_0",f) &&
              compile(src,"Orbit","ps_5_0",g) &&
              compile(src,"DirectOrbit","ps_5_0",h) &&
              compile(src,"Flare","ps_5_0",i) &&
              compile(src,"LightSlice","ps_5_0",j) &&
              compile(src,"Resolve","ps_5_0",c);
    if (ok && strstr(src, "#define ASVC_EARTH")) ok = compile(src,"GlobalAtlas","ps_5_0",k);
    return ok;
}

// Development switch for A/B captures: bit0 lighting volume, bit1 density
// field, bit2 fixed-resolution integration, bit3 shell unification, bit4 STBN.
API void Configure(int flags) {
    Guard lock;
    experiment=flags;
    renderer.resetHistory();
}
