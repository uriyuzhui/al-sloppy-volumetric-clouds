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
#include "flight_atmosphere.h"
#include "inflate.h"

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
#include <d3d11shader.h>
static Ref<ID3D11Query> stamps[8];
static bool profileColumns=false;
static void reportMarch(const char* name, ID3DBlob* code) {
    Ref<ID3D11ShaderReflection> reflection;
    D3D11_SHADER_DESC desc={};
    if (code && SUCCEEDED(D3DReflect(code->GetBufferPointer(),code->GetBufferSize(),
                                    IID_ID3D11ShaderReflection,(void**)&reflection.p))
             && SUCCEEDED(reflection->GetDesc(&desc)))
        printf("DXBC %s slots=%u temps=%u\n",name,desc.InstructionCount,desc.TempRegisterCount);
}
// Clear-sky ablation only. Normal flight uses the replay atlas too.
enum class ProfilePass { Normal, OrbitOnly, FlightOnly, Muted, ForceOrbit };
static ProfilePass profilePass = ProfilePass::Normal;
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
// Development switch (Configure): bit0 lighting volume, bit1 density field,
// bit2 fixed-resolution integration, bit3 shell unification, bit4 STBN,
// bit5 keep the sparse sub-grid during FOV zoom, bit6 profile-only adaptive flight columns.
// Default: the lighting volume (stage 1), which passed its gates.
static int experiment = 1;
struct Params {
    float camera[4], right[4], up[4], forward[4], sun[4], layer[4], style[4], options[4];
    float effects[4]; // shaft strength, ground reflection, direct sunlight probes, camera termination
    float target[4]; // filled on the render thread
    float oldCamera[4], oldRight[4], oldUp[4], oldForward[4], temporal[4];
    float orbit[4]; // flight blend, time interpolation, bake phase or flight stride, bake height or map scale
    float foreground[4]; // x: negative particle count, 0 none, 1 additive, 2 black/white pair. y: ray overlay. zw: tiled test offset
    // Stored-field volumes, written on the render thread only (C# never submits these).
    float lightEast[4], lightNorth[4], lightUp[4], lightInfo[4]; // tangent-radial lighting volume
    float horizonSettings[4]; // opacity loss, sky band weight, scattering enabled, low-altitude depth scale
    float replayShells[4]; // xyz deck altitudes in metres, w local mask span in radii (render-only)
    float orbitDetail[16]; // four float4s of replay filter and shadow edges, metres per pixel
    float cumulusNoise[4]; // cumulus frequency and width, global width and frequency scales
    float jitter[4]; // xy current and zw previous projection offset in NDC (render-only)
    float flightLighting[4]; // x: underside relief, yzw reserved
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
// Bound the distance to the closest possible cloud across the viewport.
// A ray is normalize(forward + u*right + v*up), where |u|,|v| <= 1.
// Its inward radial component cannot exceed the sum below. Curvature
// only moves the shell farther away than its tangent plane. Cap the
// increase at 2x near the limb, even if the whole view misses the shell.
static float cloudRangeBound(const Params& p,float ice) {
    float r=sqrtf(p.camera[0]*p.camera[0]+p.camera[1]*p.camera[1]+p.camera[2]*p.camera[2]);
    float gap=r-p.camera[3]-ice;
    if (gap<=0) return 0;
    auto radial=[&](const float* v) {
        return (p.camera[0]*v[0]+p.camera[1]*v[1]+p.camera[2]*v[2])/r;
    };
    float inward=-radial(p.forward)+fabsf(radial(p.right))+fabsf(radial(p.up));
    return gap/fminf(1.f,fmaxf(.5f,inward));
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
    bool bound = false, bounce = false, regional = false;
    int active = 0, build = -1, slices = 0;
    LightBasis activeBasis, buildBasis;
    float activePhase = 0, activeBlend = 0, activeSun[3] = {};
    float buildPhase = 0, buildBlend = 0, buildSun[3] = {};
    double activeWindAccum = 0, buildWindAccum = 0;
    float cumulusNoise[4] = {};
    float layer[4] = {}, stormTop = 0, scale = 0, radius = 0, earth = 0;
};

static void quatFromAxisAngleD(const double ax[3], double ang, double q[4]) {
    double half = 0.5 * ang, s = sin(half);
    q[0] = ax[0] * s; q[1] = ax[1] * s; q[2] = ax[2] * s; q[3] = cos(half);
}
static void quatMulD(const double a[4], const double b[4], double out[4]) {
    double x = a[3]*b[0] + a[0]*b[3] + a[1]*b[2] - a[2]*b[1];
    double y = a[3]*b[1] - a[0]*b[2] + a[1]*b[3] + a[2]*b[0];
    double z = a[3]*b[2] + a[0]*b[1] - a[1]*b[0] + a[2]*b[3];
    double w = a[3]*b[3] - a[0]*b[0] - a[1]*b[1] - a[2]*b[2];
    double l = sqrt(x*x + y*y + z*z + w*w);
    if (l > 1e-12) { out[0]=x/l; out[1]=y/l; out[2]=z/l; out[3]=w/l; }
    else { out[0]=out[1]=out[2]=0.0; out[3]=1.0; }
}
static void quatToMat3D(const double q[4], double R[3][3]) {
    double x=q[0], y=q[1], z=q[2], w=q[3];
    R[0][0]=1.0-2.0*(y*y+z*z); R[0][1]=2.0*(x*y-z*w);     R[0][2]=2.0*(x*z+y*w);
    R[1][0]=2.0*(x*y+z*w);     R[1][1]=1.0-2.0*(x*x+z*z); R[1][2]=2.0*(y*z-x*w);
    R[2][0]=2.0*(x*z-y*w);     R[2][1]=2.0*(y*z+x*w);     R[2][2]=1.0-2.0*(x*x+y*y);
}
static void geoRotToBody3x4(const double qGeo[4], const float axes[3][4], float out[3][4]) {
    double Rg[3][3], tmp[3][3];
    quatToMat3D(qGeo, Rg);
    for (int i=0;i<3;i++) for (int j=0;j<3;j++) {
        double s=0.0;
        for (int k=0;k<3;k++) s += Rg[i][k] * (double)axes[k][j];
        tmp[i][j] = s;
    }
    for (int i=0;i<3;i++) {
        for (int j=0;j<3;j++) {
            double s=0.0;
            for (int k=0;k<3;k++) s += (double)axes[k][i] * tmp[k][j];
            out[i][j] = (float)s;
        }
        out[i][3] = 0.f;
    }
}
static void stepWindQuatD(const double camGn[3], const double gE[3], const double gN[3],
                          double uMs, double vMs, double dtSim, double q[4], double* outSpeed) {
    double vx = gE[0]*uMs + gN[0]*vMs;
    double vy = gE[1]*uMs + gN[1]*vMs;
    double vz = gE[2]*uMs + gN[2]*vMs;
    double spd = sqrt(vx*vx + vy*vy + vz*vz);
    if (outSpeed) *outSpeed = spd;
    if (spd < 1e-4 || fabs(dtSim) < 1e-9) return;
    double ux = vx/spd, uy = vy/spd, uz = vz/spd;
    double ax[3] = {
        camGn[1]*uz - camGn[2]*uy,
        camGn[2]*ux - camGn[0]*uz,
        camGn[0]*uy - camGn[1]*ux
    };
    double al = sqrt(ax[0]*ax[0] + ax[1]*ax[1] + ax[2]*ax[2]);
    if (al < 1e-6) return;
    ax[0]/=al; ax[1]/=al; ax[2]/=al;
    double ang = -(spd * dtSim) / 6371000.0;
    double qInc[4], qNext[4];
    quatFromAxisAngleD(ax, ang, qInc);
    quatMulD(qInc, q, qNext);
    for (int i=0;i<4;i++) q[i] = qNext[i];
}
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

static bool shaderCacheOverride = false;
static char shaderCacheDir[MAX_PATH] = {};
API void SetShaderCache(const char* dir) {
    Guard lock;
    shaderCacheOverride = true;
    if (dir && dir[0]) snprintf(shaderCacheDir, sizeof shaderCacheDir, "%s", dir);
    else shaderCacheDir[0] = '\0';
}

static uint64_t cacheFnv1a(const void* data, size_t len, uint64_t h) {
    const uint8_t* p = (const uint8_t*)data;
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}
static bool modulePath(wchar_t* outDir, size_t cap, const wchar_t* name) {
    HMODULE hm = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)&modulePath, &hm))
        return false;
    DWORD n = GetModuleFileNameW(hm, outDir, (DWORD)cap);
    if (!n || n >= cap) return false;
    wchar_t* slash = nullptr;
    for (wchar_t* q = outDir; *q; ++q)
        if (*q == L'\\' || *q == L'/') slash = q;
    if (!slash) return false;
    *slash = 0;
    size_t len = wcslen(outDir);
    if (len + wcslen(name) >= cap) return false;
    wcscpy(outDir + len, name);
    return true;
}
struct ShaderKey { uint64_t lo, hi; };
static void cacheFilePath(ShaderKey& key, bool repair, const char* src, size_t srcLen, const char* entry, const char* profile,
                          UINT flags, bool replay, wchar_t* outDir, size_t dirCap, wchar_t* outFile, size_t fileCap) {
    outDir[0] = 0; outFile[0] = 0;
    if (shaderCacheOverride) {
        if (!shaderCacheDir[0]) return;
        int wn = MultiByteToWideChar(CP_UTF8, 0, shaderCacheDir, -1, outDir, (int)dirCap);
        if (wn <= 0) {
            wn = MultiByteToWideChar(CP_ACP, 0, shaderCacheDir, -1, outDir, (int)dirCap);
            if (wn <= 0) { outDir[0] = 0; return; }
        }
    } else if (!modulePath(outDir, dirCap, L"\\shader_cache")) {
        return;
    }
    uint64_t h0 = 14695981039346656037ULL;
    uint64_t h1 = 0x9e3779b97f4a7c15ULL;
    const char ver[] = "asvc-dxbc-v2";
    const uint8_t repByte = replay ? 1 : 0;
    h0 = cacheFnv1a(ver, sizeof(ver), h0); h1 = cacheFnv1a(ver, sizeof(ver), h1);
    h0 = cacheFnv1a(&flags, sizeof(flags), h0); h1 = cacheFnv1a(&flags, sizeof(flags), h1);
    h0 = cacheFnv1a(&repByte, 1, h0); h1 = cacheFnv1a(&repByte, 1, h1);
    h0 = cacheFnv1a(profile, strlen(profile) + 1, h0); h1 = cacheFnv1a(profile, strlen(profile) + 1, h1);
    h0 = cacheFnv1a(entry, strlen(entry) + 1, h0); h1 = cacheFnv1a(entry, strlen(entry) + 1, h1);
    h0 = cacheFnv1a(src, srcLen, h0); h1 = cacheFnv1a(src, srcLen, h1);
    h1 ^= h1 >> 33; h1 *= 0xff51afd7ed558ccdULL; h1 ^= h1 >> 33;
    key={h0,h1};
    wchar_t wEntry[64] = {};
    for (int i = 0; i < 63 && entry[i]; ++i) wEntry[i] = (wchar_t)entry[i];
    int written=_snwprintf(outFile, fileCap, L"%ls\\%016llx%016llx_%ls_%ls.%ls", outDir,
               (unsigned long long)h0, (unsigned long long)h1, wEntry, replay ? L"R1" : L"R0",
               repair ? L"asvc" : L"dxbc");
    if (written<0 || (size_t)written>=fileCap) outFile[0]=0;
}

#include "shader_bundle.h"

using CompileProgress = void (*)(int index, int total);

static bool compile(const char* src, const char* entry, const char* profile, Ref<ID3DBlob>& blob,
                    bool replay=false, CompileProgress progress=nullptr, int index=0, int total=0,
                    ShaderBundle* bundle=nullptr) {
    const UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3;
    const size_t srcLen = strlen(src);
    wchar_t cDir[MAX_PATH], cFile[MAX_PATH];
    ShaderKey key={};
    cacheFilePath(key,bundle!=nullptr,src,srcLen, entry, profile, flags, replay, cDir, MAX_PATH, cFile, MAX_PATH);
    if (bundle && bundle->read(key,profile,blob)) return true;
    // Runtime repairs include a checksum. Keep raw development DXBC files separate.
    if (cFile[0]) {
        FILE* f = _wfopen(cFile, L"rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            long sz = ftell(f) - (bundle ? 4 : 0);
            if (sz > 32 && sz < 16 * 1024 * 1024 && fseek(f, 0, SEEK_SET) == 0) {
                if (SUCCEEDED(D3DCreateBlob((SIZE_T)sz, &blob.p)) &&
                    (long)fread(blob->GetBufferPointer(), 1, (size_t)sz, f) == sz) {
                    uint32_t checksum=0;
                    if (!bundle || (fread(&checksum,4,1,f)==1 &&
                        checksum==shaderChecksum(key,blob.p) && validShader(blob.p,profile))) {
                        if (bundle) ++bundle->local;
                        fclose(f);
                        return true;
                    }
                }
                blob.clear();
            }
            fclose(f);
        }
    }
    if (bundle) ++bundle->rebuilt;
    if (progress) progress(index,total);
    Ref<ID3DBlob> log;
    const D3D_SHADER_MACRO macros[] = { {"ASVC_REPLAY","1"}, {nullptr,nullptr} };
    HRESULT hr=D3DCompile(src,srcLen,"asvc.hlsl",replay ? macros : nullptr,nullptr,entry,profile,
                          flags,0,&blob.p,&log.p);
    if (FAILED(hr)) {
        snprintf(message,sizeof message,"%s",log.p ? (char*)log->GetBufferPointer() : "Compiler failed");
        return false;
    }
    if (cFile[0] && blob.p && blob->GetBufferSize() > 32) {
        CreateDirectoryW(cDir, nullptr);
        wchar_t tmpFile[MAX_PATH + 32];
        _snwprintf(tmpFile, MAX_PATH + 32, L"%ls.%lu.tmp", cFile, (unsigned long)GetCurrentProcessId());
        tmpFile[MAX_PATH + 31] = 0;
        FILE* wf = _wfopen(tmpFile, L"wb");
        if (wf) {
            size_t bsz = blob->GetBufferSize();
            bool ok = fwrite(blob->GetBufferPointer(), 1, bsz, wf) == bsz;
            if (bundle) {
                uint32_t checksum=shaderChecksum(key,blob.p);
                ok=ok && fwrite(&checksum,4,1,wf)==1;
            }
            if (fclose(wf)!=0) ok=false;
            if (ok && MoveFileExW(tmpFile,cFile,MOVEFILE_REPLACE_EXISTING)) {
                if (bundle) ++bundle->saved;
            } else DeleteFileW(tmpFile);
        }
    }
    return true;
}

#include "earth.h"
#include "bluenoise.h"

// CPU-only. Use the same entry points for the loading screen, setup and hot reload.
struct ShaderCode {
    struct Blob : Ref<ID3DBlob> {
        Blob& operator=(Blob&& other) { take(other); return *this; }
    };
    Blob sky, masks, atlas, hi, lo, vertex, bake, orbit, direct, march, local,
         blend, transmission, accumulate, flare, light, resolve, stockVS, stockPS;

    bool load(const char* src,bool rep,CompileProgress progress=nullptr) {
        struct Pass { const char* entry; Blob& blob; bool enabled=true; const char* profile="ps_5_0"; };
        Pass passes[] = {
            {"SkyView",sky,rep}, {"RegionalMasks",masks,rep}, {"GlobalAtlas",atlas,rep},
            {"BlendReplayHi",hi,rep}, {"BlendReplayLo",lo,rep},
            {"Triangle",vertex,true,"vs_5_0"}, {"BakeWeather",bake},
            {"Orbit",orbit}, {"DirectOrbit",direct},
#ifndef ASVC_FAST_ORBIT
            {rep ? "MarchReplay" : "March",march}, {"MarchLocal",local,rep},
            {"BlendOrbit",blend}, {"Transmission",transmission},
            {"Accumulate",accumulate}, {"Flare",flare},
            {"LightSlice",light}, {"StockVS",stockVS,rep,"vs_5_0"},
            {"StockPS",stockPS,rep}, {"Resolve",resolve},
#endif
        };
        ShaderBundle bundle;
        bool runtime=rep && !shaderCacheOverride;
        if (runtime) bundle.open();
        int total=0;
        for (auto& pass : passes) if (pass.enabled) ++total;
        int index=0;
        for (auto& pass : passes) {
            if (!pass.enabled) continue;
            if (!compile(src,pass.entry,pass.profile,pass.blob,rep,progress,++index,
                         total,runtime ? &bundle : nullptr)) return false;
        }
        if (runtime && progress)
            snprintf(message,sizeof message,"asvc.shaders %s. Bundled %u, local %u, recompiled %u, saved %u.",
                     bundle.status,bundle.hits,bundle.local,bundle.rebuilt,bundle.saved);
        return true;
    }
};

// Single-use handoff under Guard. Even a read-only install compiles just once per launch.
static ShaderCode prepared;
static char* preparedSource=nullptr;
API int PrepareReplayShaders(const char* src,CompileProgress progress) {
    Guard lock;
    free(preparedSource);
    preparedSource=nullptr;
    ShaderCode code;
    if (!src || !code.load(src,true,progress)) return 0;
    preparedSource=_strdup(src);
    if (!preparedSource) { strcpy(message,"Cannot retain shader source"); return 0; }
    prepared=static_cast<ShaderCode&&>(code);
    return 1;
}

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
    Ref<ID3D11CommandList> initNoise;
    Ref<ID3D11Buffer> constants;
    Ref<ID3D11SamplerState> sampler;
    Ref<ID3D11ShaderResourceView> noise, blueNoise, depthView;
    Ref<ID3D11Texture2D> depth;
    Ref<ID3D11BlendState> blend;
    Ref<ID3D11VertexShader> vertex;
    Ref<ID3D11PixelShader> transmission, march, localMarch, accumulate, resolve, flare, lightFill;
    Ref<ID3D11PixelShader> bake, orbit, direct, globalAtlas, blendOrbit;
    Target regionTex, skyView;
    Ref<ID3D11ShaderResourceView> skyOptics, cloudTransmission;
    double opticsRadiusKm=0;
    using SkyTables = FlightAtmosphere<64,128,1,1,24,48>;
    static constexpr int airSize=32;
    float cloudDepth[airSize][airSize][airSize];
    float cloudDepthScale=-1;
    Ref<ID3D11PixelShader> buildSky;
    Ref<ID3D11PixelShader> buildMasks;
    // Allocate the third slot on demand for time warp lookahead.
    Target atlas[3], preview;
    // Low-flight coverage must not change with the global warp LOD.
    struct FlightWindow {
        Target map;
        int64_t tick=INT64_MIN;
        float origin[4]={};
    } windows[2];
    bool warpMasks=false;
    int readyStrips[3]={};
    int64_t epoch[3]={INT64_MIN,INT64_MIN,INT64_MIN};
    int64_t readyBucket=INT64_MIN;
    int64_t previewEpoch=INT64_MIN;
    int64_t nxtMixTick=INT64_MIN;
    float nxtMix=0.f;
    UINT mapRefresh=0;
    int dynAtlasSize=4096;
    int warpSize=0, slowFrames=0;
    bool fastStep=false;
    float atlasKey[7]={};
    double windQuatLow[4]={0,0,0,1}, windQuatMid[4]={0,0,0,1};
    double lastWindUT=NAN, flightWindAccum=0.0;
    int lastWindBody=0;
    Target sunlight, color, meta, history[2], ranges[2];
    Target blendColor, blendMeta, shellColor, shellMeta;
    Volume lightVolume[2];
    LightState lights;
    UINT width=0, height=0, head=0, age=0, lastId=0, stillFrames=0;
    bool temporal=false;
    Params previous = {};
    D3D11_TEXTURE2D_DESC last = {};
    void resetHistory() {
        age=0;
        warpMasks=false;
        windows[0].tick=windows[1].tick=INT64_MIN;
        epoch[0]=epoch[1]=epoch[2]=INT64_MIN;
        readyBucket=INT64_MIN;
        previewEpoch=INT64_MIN;
        warpSize=slowFrames=0;
        fastStep=false;
        nxtMixTick=INT64_MIN;
        nxtMix=0.f;
        mapRefresh=0;
        stillFrames=0;
        lights=LightState{};
        windQuatLow[0]=windQuatLow[1]=windQuatLow[2]=0.0; windQuatLow[3]=1.0;
        windQuatMid[0]=windQuatMid[1]=windQuatMid[2]=0.0; windQuatMid[3]=1.0;
        lastWindUT=NAN; flightWindAccum=0.0; lastWindBody=0;
    }

    // Square the height coordinates for more resolution near sea level.
    static double airHeight(int i) { return 16*SkyTables::sq(double(i)/(airSize-1)); }

    // Only an explicit settings change needs a new 64 KiB texture.
    bool prepareCloudTransmission(float scale) {
        if (cloudTransmission.p && cloudDepthScale==scale) return true;
        _Float16 pixels[airSize][airSize][airSize];
        for (int z=0;z<airSize;z++) for (int y=0;y<airSize;y++) for (int x=0;x<airSize;x++)
            pixels[z][y][x]=SkyTables::cloudTransmissionAt(cloudDepth[z][y][x],airHeight(x),scale);
        D3D11_TEXTURE3D_DESC desc={};
        desc.Width=desc.Height=desc.Depth=airSize;
        desc.MipLevels=1; desc.Format=DXGI_FORMAT_R16_FLOAT;
        desc.Usage=D3D11_USAGE_IMMUTABLE; desc.BindFlags=D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA initial={pixels,sizeof(pixels[0][0]),sizeof(pixels[0])};
        Ref<ID3D11Texture3D> tex;
        Ref<ID3D11ShaderResourceView> view;
        CHECK(device->CreateTexture3D(&desc,&initial,&tex.p));
        CHECK(device->CreateShaderResourceView(tex.p,nullptr,&view.p));
        cloudTransmission.take(view);
        cloudDepthScale=scale;
        return true;
    }

    // The first replay frame supplies the planet radius independently of shader code.
    bool prepareSkyOptics(double radiusKm) {
        if (skyOptics.p && opticsRadiusKm==radiusKm) return true;
        // The separate flight-only depth table is only used on Earth.
        for (int z=0;z<airSize;z++) for (int y=0;y<airSize;y++) for (int x=0;x<airSize;x++)
            cloudDepth[z][y][x]=(float)SkyTables::cloudOpticalDepth(
                6371.,airHeight(x),airHeight(y),800.*z/(airSize-1));
        if (!prepareCloudTransmission(.5f)) return false;
        // Match the two texel-centred grids in SkyView. Keep the larger CPU
        // reference out of the runtime, including its full view table.
        struct Storage {
            SkyTables table;
            float pixels[90][129][4];
        };
        void* memory=calloc(1,sizeof(Storage));
        if (!memory) return false;
        Storage* data=new(memory) Storage;
        data->table.prepare(radiusKm);
        for (int y=0;y<90;y++) for (int x=0;x<(y<65 ? 129 : 49);x++) {
            const auto& sample=y<65 ? data->table.solar[y][x] : data->table.diffuse[y-65][x];
            for (int c=0;c<3;c++) data->pixels[y][x][c]=(float)sample.v[c];
        }
        D3D11_TEXTURE2D_DESC desc={};
        desc.Width=129; desc.Height=90;
        desc.MipLevels=desc.ArraySize=desc.SampleDesc.Count=1;
        desc.Format=DXGI_FORMAT_R32G32B32A32_FLOAT;
        desc.Usage=D3D11_USAGE_IMMUTABLE; desc.BindFlags=D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA initial={data->pixels,sizeof(data->pixels[0]),0};
        Ref<ID3D11Texture2D> tex;
        HRESULT result=device->CreateTexture2D(&desc,&initial,&tex.p);
        free(memory);
        CHECK(result);
        Ref<ID3D11ShaderResourceView> view;
        CHECK(device->CreateShaderResourceView(tex.p,nullptr,&view.p));
        skyOptics.take(view);
        opticsRadiusKm=radiusKm;
        return true;
    }

    bool shaders(const char* src,EarthProvider* provider=nullptr) {
        const bool rep = provider && provider->replayMode;
        Ref<ID3D11PixelShader> generator, gAtlas, bHi, bLo;
        if (provider && !rep) {
            Ref<ID3DBlob> code;
            if (!compile(src,"WeatherProbe","ps_5_0",code,false)) return false;
            CHECK(device->CreatePixelShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,&generator.p));
        }
        ShaderCode code;
        if (rep && preparedSource && !strcmp(preparedSource,src)) {
            code=static_cast<ShaderCode&&>(prepared);
            free(preparedSource);
            preparedSource=nullptr;
        } else if (!code.load(src,rep)) return false;

        auto pixel=[&](Ref<ID3DBlob>& blob,Ref<ID3D11PixelShader>& shader) {
            return device->CreatePixelShader(blob->GetBufferPointer(),blob->GetBufferSize(),nullptr,&shader.p);
        };
        Ref<ID3D11PixelShader> masks,sky;
        if (rep) {
            CHECK(pixel(code.sky,sky));
            CHECK(pixel(code.masks,masks));
            CHECK(pixel(code.atlas,gAtlas));
            CHECK(pixel(code.hi,bHi));
            CHECK(pixel(code.lo,bLo));
        }
        Ref<ID3D11VertexShader> vs;
        Ref<ID3D11PixelShader> ps, localPS, bos, ts, rs, light, bs, os, ds, fs, ls;
        CHECK(device->CreateVertexShader(code.vertex->GetBufferPointer(),code.vertex->GetBufferSize(),nullptr,&vs.p));
        CHECK(pixel(code.bake,bs));
        CHECK(pixel(code.orbit,os));
        CHECK(pixel(code.direct,ds));
#ifndef ASVC_FAST_ORBIT
#ifdef ASVC_PROFILE
        reportMarch(rep ? "MarchReplay" : "March",code.march.p);
        if (rep) reportMarch("MarchLocal",code.local.p);
#endif
        CHECK(pixel(code.flare,fs));
        CHECK(pixel(code.transmission,light));
        CHECK(pixel(code.march,ps));
        if (rep) CHECK(pixel(code.local,localPS));
        CHECK(pixel(code.blend,bos));
        CHECK(pixel(code.accumulate,ts));
        CHECK(pixel(code.resolve,rs));
        CHECK(pixel(code.light,ls));
        Ref<ID3D11VertexShader> sv;
        Ref<ID3D11PixelShader> sp;
        if (code.stockVS.p) {
            CHECK(device->CreateVertexShader(code.stockVS->GetBufferPointer(),code.stockVS->GetBufferSize(),nullptr,&sv.p));
            CHECK(pixel(code.stockPS,sp));
        }
        stockVS.take(sv);
        stockPS.take(sp);
#endif
        transmission.take(light); vertex.take(vs); march.take(ps); localMarch.take(localPS);
        blendOrbit.take(bos); accumulate.take(ts); resolve.take(rs);
        flare.take(fs); bake.take(bs); orbit.take(os); direct.take(ds); lightFill.take(ls);
        globalAtlas.take(gAtlas);
        buildMasks.take(masks);
        buildSky.take(sky);
        if (provider) {
            provider->generate.take(generator);
            provider->blendHi.take(bHi);
            provider->blendLo.take(bLo);
            provider->blendedK0=provider->blendedK1=UINT32_MAX;
            provider->blendedT=-1.f;
            provider->bakeK0=provider->bakeK1=UINT32_MAX;
            provider->bakeT=-1.f;
            provider->schedule={};
            provider->detailReady=false;
        }
        warpMasks=false;
        windows[0].tick=windows[1].tick=INT64_MIN;
        epoch[0]=epoch[1]=epoch[2]=INT64_MIN;
        readyBucket=INT64_MIN;
        previewEpoch=INT64_MIN;
        warpSize=slowFrames=0;
        fastStep=false;
        nxtMixTick=INT64_MIN;
        nxtMix=0.f;
        mapRefresh=0;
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
        // Replay orbit samples levels 0..2. The device can be reused across
        // weather providers, so prepare the chain even on procedural startup.
        tex.MipLevels=3; tex.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
        tex.BindFlags=D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        tex.MiscFlags=D3D11_RESOURCE_MISC_GENERATE_MIPS;
        Ref<ID3D11Texture3D> volume;
        CHECK(device->CreateTexture3D(&tex,nullptr,&volume.p));
        CHECK(device->CreateShaderResourceView(volume.p,nullptr,&noise.p));
        // Setup runs on Unity's main thread. Record here, execute once on the render thread.
        ctx->UpdateSubresource(volume.p,0,nullptr,bytes,128*4,128*128*4);
        ctx->GenerateMips(noise.p);
        CHECK(ctx->FinishCommandList(FALSE,&initNoise.p));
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

    bool sameScene(const Params& p) const {
        // Camera motion is tested separately from lighting, time and geometry.
        const Params& q=previous;
        float dt=p.style[2]-q.style[2];
        return p.camera[3]==q.camera[3] && distanceSquared(p.sun,q.sun)<.0001f
            && dt>-.002f && dt<.002f && p.style[0]==q.style[0] && p.style[1]==q.style[1]
            && p.foreground[1]==q.foreground[1] && !memcmp(p.effects,q.effects,sizeof p.effects)
            && !memcmp(p.options,q.options,sizeof p.options) && !memcmp(p.layer,q.layer,sizeof p.layer)
            && !memcmp(p.target,q.target,sizeof p.target)
            && p.horizonSettings[0]==q.horizonSettings[0] && p.horizonSettings[2]==q.horizonSettings[2]
            && p.horizonSettings[3]==q.horizonSettings[3]
            && p.flightLighting[0]==q.flightLighting[0]
            && !memcmp(p.cumulusNoise,q.cumulusNoise,sizeof p.cumulusNoise)
            && !memcmp(p.orbitDetail,q.orbitDetail,sizeof p.orbitDetail)
            && !memcmp(p.replayShells,q.replayShells,3*sizeof(float));
    }

    // During a KSP camera orbit the eye moves opposite to the change
    // in view direction. A long camera arm can cross the history cut
    // every frame. Recognize the motion without relaxing that cut.
    bool distantSpin(const Params& p,float ice) const {
        const Params& q=previous;
        if (p.orbit[0]!=0 || q.orbit[0]!=0 ||
            cloudRangeBound(p,ice)<10000 || cloudRangeBound(q,ice)<10000) return false;
        float travel[3], turn[3];
        for (int i=0;i<3;++i) {
            travel[i]=q.camera[i]-p.camera[i];
            turn[i]=p.forward[i]-q.forward[i];
        }
        float angle2=distanceSquared(p.forward,q.forward);
        if (angle2<1e-8f || angle2>.12f) return false;
        float travel2=distanceSquared(p.camera,q.camera);
        return travel2<100.f*100.f || (travel2<angle2*300000.f*300000.f &&
            directionDot(travel,turn)>.95f);
    }

    // Render one horizontal strip into the final texture. Only expose
    // completed maps to the camera, including after a shader reload.
    bool bakeStrip(Params& p, Target& map, int size, int strip, int count, float phase, int span=1) {
        if (!map.write.p || map.width!=UINT(2*size) || map.height!=UINT(size)) {
            map.clear();
            if (!map.create(device.p,2*size,size,DXGI_FORMAT_R8G8B8A8_UNORM,true)) return false;
        }
        p.orbit[2]=phase;
        p.orbit[3]=(float)size;
        ctx->UpdateSubresource(constants.p,0,nullptr,&p,0,0);
        float rows=(float)size/count;
        D3D11_VIEWPORT tile={0,strip*rows,2.f*size,span*rows,0,1};
        ctx->RSSetViewports(1,&tile);
        ctx->OMSetRenderTargets(1,&map.write.p,nullptr);
        ctx->PSSetShader(bake.p,nullptr,0);
        ctx->Draw(3,0);
        ctx->OMSetRenderTargets(0,nullptr,nullptr);
        if (strip+span==count) ctx->GenerateMips(map.read.p);
        return true;
    }

    // Reproduce the full-resolution pair for the 12 km low/mid filters.
    // Both disks are needed at the equator. The 0.041-radian patch, wind
    // displacement and bilinear mip taps fit inside each 256-texel window.
    bool bindFlightWindows(Params& mask, double time, const float axes[3][4], GeographyBuffer live) {
        float gn[3]={};
        float r=sqrtf(mask.camera[0]*mask.camera[0]+mask.camera[1]*mask.camera[1]+mask.camera[2]*mask.camera[2]);
        for (int i=0;i<3;i++)
            for (int j=0;j<3;j++) gn[i]+=axes[i][j]*mask.camera[j]/r;
        // oldCamera is unused by the bake and mask passes. Snap the
        // origins to whole mip blocks so moving the patch preserves detail.
        for (int i=0;i<2;i++) {
            float scale=.46f*4096/sqrtf(fmaxf(.5f,1+(i ? -gn[1] : gn[1])));
            mask.oldCamera[2*i]=2048+4096*i+32*roundf(gn[0]*scale/32)-128;
            mask.oldCamera[2*i+1]=2048+32*roundf(gn[2]*scale/32)-128;
        }
        int64_t tick=(int64_t)floor(time/900.);
        ID3D11ShaderResourceView* pair[2];
        for (int i=0;i<2;i++) {
            FlightWindow& w=windows[(tick+i)&1];
            if (w.tick!=tick+i || memcmp(w.origin,mask.oldCamera,sizeof w.origin)) {
                double ut=(tick+i)*900.;
                float t=float(fmod(ut,86400.));
                if (t<0) t+=86400;
                float adv[4]={t,t,900,0};
                if (!earth->bindReplayEpoch(ctx.p,ut,axes,adv) ||
                    !bakeStrip(mask,w.map,256,0,1,2.f)) return false;
                w.tick=tick+i;
                memcpy(w.origin,mask.oldCamera,sizeof w.origin);
            }
            pair[i]=w.map.read.p;
        }
        live.replayAdvect[2]=900;
        mask.orbit[1]=live.replayAdvect[3];
        mask.orbit[2]=-1;
        mask.orbit[3]=4096.f/1536.f;
        earth->bindLiveReplay(ctx.p,live);
        ctx->PSSetShaderResources(8,2,pair);
        return true;
    }

    // Bake and cache either a single 16384x8192 atlas (static ASVR v1) or a
    // flow-warped pair up to 8192x4096 each (dynamic ASVR v2).
    // Never writes into a slot currently bound for display, and pins BlendReplay
    // to each epoch's exact UT so strips 0..N-1 never skew across time.
    int replayAtlasSize = 8192;
    bool prepareReplayAtlas(Params& p, double time, const float axes[3][4], GeographyBuffer& liveGb,
                            int warpDivisor, ID3D11ShaderResourceView* maps[2]) {
        if (earth->replayV2) {
            const double epochSec = 900.0;
            // Orbit selects texture size by KSP rate. Actual weather seconds
            // per render still determine how quickly to prepare future maps.
            double delta=earth->schedule.initialized ? time-earth->schedule.previous : 0.;
            bool pacedWarp=warpDivisor && delta>=5. && (warpDivisor>1 || fastStep || epoch[2]!=INT64_MIN);
            if (warpDivisor) {
                if (warpDivisor==1) warpSize=0;
                else if (delta>0) warpSize=4096/warpDivisor;
            } else if (fastStep || warpSize) {
                // Flight and legacy clients use the original delta thresholds.
                if (delta>=80.) warpSize=512;
                else if (delta>=8. && (warpSize!=512 || delta<48.)) warpSize=1024;
            }
            fastStep=delta>=8.;
            if (delta>=5. || delta<0 || (warpDivisor>1 && delta>0)) slowFrames=0;
            else if (slowFrames<3) ++slowFrames;
            if (delta<0 || slowFrames>=3) {
                warpSize=0;
                if (atlas[2].height>1024) {
                    atlas[2].clear();
                    epoch[2]=INT64_MIN;
                }
            }
            int dynSize = warpSize ? warpSize : dynAtlasSize;
            // Count fixed fractions of an epoch so the budget can change
            // mid-bake. Each batch is one viewport with integer row bounds.
            constexpr int strips=256;
            int64_t tick0 = (int64_t)floor(time / epochSec);
            int64_t tick1 = tick0 + 1;
            float alpha = (float)((time - (double)tick0 * epochSec) / epochSec);
            if (alpha < 0.f) alpha = 0.f;
            if (alpha > 1.f) alpha = 1.f;
            int cur = (int)(tick0 & 1), nxt = 1 - cur;
            bool curReady = (epoch[cur] == tick0 && readyStrips[cur] >= strips);
            bool nxtReady = (epoch[nxt] == tick1 && readyStrips[nxt] >= strips);

            // Promote the lookahead by swapping ownership. Even an
            // unfinished bake can resume if the clock accelerated.
            if ((!warpSize && warpDivisor!=1) || !curReady || atlas[2].height!=UINT(dynSize))
                epoch[2]=INT64_MIN;
            if (!nxtReady && epoch[2]==tick1) {
                Target& a=atlas[nxt];
                Target& b=atlas[2];
                if (a.height!=b.height) a.clear();
                auto swap=[](auto& x, auto& y) { auto tmp=x; x=y; y=tmp; };
                swap(a.write.p,b.write.p);
                swap(a.read.p,b.read.p);
                swap(a.width,b.width);
                swap(a.height,b.height);
                epoch[nxt]=tick1;
                readyStrips[nxt]=readyStrips[2];
                epoch[2]=INT64_MIN;
                nxtReady=readyStrips[nxt]==strips;
            }
            // Keep a complete current atlas on entry. On return to normal
            // time use the existing preview path until full detail is ready.
            if (!warpSize && atlas[cur].height && atlas[cur].height!=UINT(dynSize)) {
                epoch[cur]=INT64_MIN;
                curReady=false;
            }
            if (atlas[nxt].height!=UINT(dynSize) && (!nxtReady || !warpSize)) {
                epoch[nxt]=INT64_MIN;
                nxtReady=false;
            }
            if (!curReady && atlas[cur].height!=UINT(dynSize)) epoch[cur]=INT64_MIN;
            auto bakeEpochInto = [&](int slot, int64_t tick, int maxStrips) -> bool {
                if (epoch[slot] != tick) {
                    epoch[slot] = tick;
                    readyStrips[slot] = 0;
                }
                double bakeUT = (double)tick * epochSec;
                double tMod = fmod(bakeUT, 86400.0);
                if (tMod < 0.0) tMod += 86400.0;
                float adv[4] = { (float)tMod, (float)tMod, (float)epochSec, 0.f };
                if (!earth->bindReplayEpoch(ctx.p, bakeUT, axes, adv)) return false;
                Params bp = p;
                int span=strips-readyStrips[slot];
                if (span>maxStrips) span=maxStrips;
                // At divisor 32 each of the 128 rows covers two logical
                // strips. Keep viewport boundaries on whole texels.
                if (dynSize==128) span+=(span & 1);
                if (!bakeStrip(bp, atlas[slot], dynSize, readyStrips[slot], strips, 0.f, span)) {
                    // Optional lookahead must never downgrade the displayed pair.
                    if (slot==2 || dynSize<=2048 || readyStrips[slot]!=0) return false;
                    atlas[slot].clear();
                    dynAtlasSize = dynSize = 2048;
                    if (!bakeStrip(bp, atlas[slot], dynSize, 0, strips, 0.f, span)) return false;
                }
                readyStrips[slot]+=span;
                return true;
            };

            // The two Lambert disks are widest in the middle. Budget by
            // covered area so central strips don't spike the frame time.
            // Catch up over several epochs on late entry instead of trying
            // to bake two full maps before the first rollover.
            auto warpBudget = [&](int slot, int64_t tick) {
                auto area=[](int row) {
                    double y=2.*row/strips-1.;
                    return (acos(-y)+y*sqrt(1.-y*y))/3.141592653589793;
                };
                int start=epoch[slot]==tick ? readyStrips[slot] : 0;
                double done=area(start);
                double frames=(1.-alpha)*epochSec/delta;
                // Allow 35% extra work when behind. At 10000x this permits
                // a map in four draws at 60 FPS or two at 30 FPS.
                double budget=1.35*delta/epochSec;
                if (slot==2) budget=fmin(budget,(1.-done)/fmax(1.,frames-1.));
                int end=start+1;
                while (end<strips && area(end)<done+budget) ++end;
                return end-start;
            };

            // Spread cold preparation across 16 frames per map. Near a
            // normal epoch boundary the future map has almost zero weight,
            // so budget just 16 rows/frame. Catch up during time warp.
            bool warp=fabs(delta)>=1.;
            if (!curReady) {
                int budget=warpSize ? strips : warp && epoch[cur]==tick0 ? 64 : 16;
                if (pacedWarp && !warpSize) budget=warpBudget(cur,tick0);
                bakeEpochInto(cur,tick0,budget);
                curReady = (epoch[cur] == tick0 && readyStrips[cur] >= strips);
            } else if (!nxtReady) {
                // Budget the next map by simulated time, not a 1 s/frame
                // cliff. At 50x and 30-60 FPS, spread the work across
                // roughly two simulated minutes. Keep headroom for late
                // arrival, reverse seeks and large warp steps.
                int budget=warp ? 32 : 16;
                if (delta>0 && alpha<.35f) {
                    double window=120.+12.*delta;
                    budget=(int)ceil(strips*delta/window);
                    if (budget<1) budget=1;
                }
                // Entry or a missed deadline. Keep advection live while
                // preparing the first future epoch.
                if (pacedWarp) budget=warpBudget(nxt,tick1);
                else if (warpSize && !warpDivisor) budget=warpSize==512 ? strips : 32;
                else if (fastStep) budget=1; // Wait one draw to distinguish a seek.
                bakeEpochInto(nxt, tick1, budget);
                nxtReady = (epoch[nxt] == tick1 && readyStrips[nxt] >= strips);
            } else if ((pacedWarp || (warpSize && !warpDivisor)) && (epoch[2]!=tick1+1 || readyStrips[2]<strips)) {
                // Time remaining until the currently displayed pair rolls.
                // Pace t+2 over available draws, reserving one for jitter.
                double frames=floor((1.-alpha)*epochSec/fmax(1.,delta));
                int left=epoch[2]==tick1+1 ? strips-readyStrips[2] : strips;
                int budget=(int)ceil(left/fmax(1.,frames-1.));
                int floorBudget=warpSize==512 ? 64 : 16;
                if (budget<floorBudget) budget=floorBudget;
                if (pacedWarp) budget=warpBudget(2,tick1+1);
                bakeEpochInto(2,tick1+1,budget);
            }

            double liveMod = fmod(time, 86400.0);
            if (liveMod < 0.0) liveMod += 86400.0;
            if (warpSize) warpMasks=true;
            else if (curReady && nxtReady && nxtMix==1.f) warpMasks=false;
            if (curReady && nxtReady) {
                if (nxtMixTick != tick1) {
                    nxtMixTick = tick1;
                    nxtMix = (warpSize || alpha < 0.02f || (pacedWarp && alpha*epochSec<=delta)) ? 1.f : 0.125f;
                } else if (nxtMix < 1.f) {
                    nxtMix = fminf(1.f, nxtMix + 0.125f);
                }
                maps[0] = atlas[cur].read.p;
                maps[1] = atlas[nxt].read.p;
                liveGb.replayAdvect[0] = (float)liveMod;
                liveGb.replayAdvect[1] = (float)liveMod;
                liveGb.replayAdvect[2] = (float)epochSec;
                liveGb.replayAdvect[3] = alpha;
                p.orbit[1] = alpha * nxtMix;
                p.orbit[3] = (float)atlas[cur].height / 1536.f;
            } else if (curReady) {
                nxtMix = 0.f;
                nxtMixTick = INT64_MIN;
                maps[0] = maps[1] = atlas[cur].read.p;
                liveGb.replayAdvect[0] = (float)liveMod;
                liveGb.replayAdvect[1] = (float)liveMod;
                liveGb.replayAdvect[2] = -(float)epochSec;
                liveGb.replayAdvect[3] = alpha;
                p.orbit[1] = 0.f;
                p.orbit[3] = (float)atlas[cur].height / 1536.f;
            } else {
                nxtMix = 0.f;
                nxtMixTick = INT64_MIN;
                if (previewEpoch != tick0) {
                    double bakeUT = (double)tick0 * epochSec;
                    double tMod = fmod(bakeUT, 86400.0);
                    if (tMod < 0.0) tMod += 86400.0;
                    float adv[4] = { (float)tMod, (float)tMod, (float)epochSec, 0.f };
                    if (earth->bindReplayEpoch(ctx.p, bakeUT, axes, adv)) {
                        Params bp = p;
                        if (bakeStrip(bp, preview, 1024, 0, 1, 0.f)) previewEpoch = tick0;
                    }
                }
                maps[0] = maps[1] = preview.read.p;
                liveGb.replayAdvect[0] = (float)liveMod;
                liveGb.replayAdvect[1] = (float)liveMod;
                liveGb.replayAdvect[2] = -(float)epochSec;
                liveGb.replayAdvect[3] = alpha;
                p.orbit[1] = 0.f;
                p.orbit[3] = 1024.f / 1536.f;
            }
            earth->bindLiveReplay(ctx.p, liveGb);
            ctx->PSSetShaderResources(8, 2, maps);
            return true;
        }

        int replaySize = replayAtlasSize;
        int replayStrips = replaySize >= 8192 ? 64 : 32;
        int64_t targetEpoch = 0x5245504C41590002LL;
        if (epoch[0] != targetEpoch) {
            epoch[0] = targetEpoch;
            readyStrips[0] = 0;
            previewEpoch = INT64_MIN;
        }
        Params bp = p;
        if (readyStrips[0] < replayStrips) {
            for (int k=0; k<2 && readyStrips[0]<replayStrips; k++) {
                if (!bakeStrip(bp,atlas[0],replaySize,readyStrips[0],replayStrips,0.f)) {
                    if (replaySize > 4096 && readyStrips[0] == 0) {
                        atlas[0].clear();
                        replayAtlasSize = replaySize = 4096;
                        replayStrips = 32;
                        if (!bakeStrip(bp,atlas[0],replaySize,0,replayStrips,0.f)) return false;
                    } else return false;
                }
                ++readyStrips[0];
            }
            if (readyStrips[0] >= replayStrips) readyBucket = targetEpoch;
        }
        if (readyStrips[0] < replayStrips) {
            if (previewEpoch != targetEpoch) {
                if (!bakeStrip(bp,preview,1024,0,1,0.f)) return false;
                previewEpoch = targetEpoch;
            }
            maps[0]=maps[1]=preview.read.p;
            p.orbit[1]=0.f;
            p.orbit[3]=1024.f/1536.f;
        } else {
            maps[0]=maps[1]=atlas[0].read.p;
            p.orbit[1]=0.f;
            p.orbit[3]=(float)replaySize/1536.f;
        }
        liveGb.replayAdvect[0]=liveGb.replayAdvect[1]=liveGb.replayAdvect[2]=liveGb.replayAdvect[3]=0.f;
        earth->bindLiveReplay(ctx.p, liveGb);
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
        const float key[]={p.camera[3],p.style[0],p.layer[2],p.cumulusNoise[0],p.cumulusNoise[1],
                           p.cumulusNoise[2],p.cumulusNoise[3]};
        if (memcmp(key,atlasKey,sizeof key)) {
            memcpy(atlasKey,key,sizeof key);
            epoch[0]=epoch[1]=epoch[2]=INT64_MIN;
            readyBucket=INT64_MIN;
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

    // Frame IDs follow SubmitEarth. Hold the Unity textures until the queued
    // camera event has consumed its own copy of the sorted particle list.
    struct StockBatch {
        struct Particle { float center[4], color[4], axes[4]; };
        Particle* data=nullptr;
        UINT capacity=0, count=0;
        Ref<ID3D11ShaderResourceView> sprites[2];
        ~StockBatch() { free(data); }
        void reset() { count=0; for (auto& s:sprites) s.clear(); }
    } batches[32];
    struct Sprite {
        ID3D11Texture2D* texture=nullptr;
        Ref<ID3D11ShaderResourceView> view;
        bool bind(ID3D11Device* device,ID3D11Texture2D* next) {
            if (texture==next) return true;
            D3D11_TEXTURE2D_DESC desc;
            next->GetDesc(&desc);
            D3D11_SHADER_RESOURCE_VIEW_DESC srv={};
            srv.ViewDimension=D3D11_SRV_DIMENSION_TEXTURE2D;
            srv.Texture2D.MipLevels=desc.MipLevels;
            switch (desc.Format) {
                case DXGI_FORMAT_BC1_TYPELESS: srv.Format=DXGI_FORMAT_BC1_UNORM; break;
                case DXGI_FORMAT_BC3_TYPELESS: srv.Format=DXGI_FORMAT_BC3_UNORM; break;
                case DXGI_FORMAT_R8G8B8A8_TYPELESS: srv.Format=DXGI_FORMAT_R8G8B8A8_UNORM; break;
                case DXGI_FORMAT_B8G8R8A8_TYPELESS: srv.Format=DXGI_FORMAT_B8G8R8A8_UNORM; break;
                default: srv.Format=desc.Format;
            }
            Ref<ID3D11ShaderResourceView> fresh;
            CHECK(device->CreateShaderResourceView(next,&srv,&fresh.p));
            view.take(fresh);
            texture=next;
            return true;
        }
    } sprites[2];
    Target stockFront;
    Ref<ID3D11VertexShader> stockVS;
    Ref<ID3D11PixelShader> stockPS;
    Ref<ID3D11Buffer> stockBuffer;
    Ref<ID3D11ShaderResourceView> stockView;
    Ref<ID3D11RasterizerState> stockRaster;
    Ref<ID3D11DepthStencilState> stockDepth;

    bool prepareStock() {
        if (stockView.p) return true;
        if (!stockFront.create(device.p,64,64,DXGI_FORMAT_R16G16B16A16_FLOAT)) return false;
        D3D11_RASTERIZER_DESC raster={};
        raster.FillMode=D3D11_FILL_SOLID;
        raster.CullMode=D3D11_CULL_NONE;
        raster.DepthClipEnable=raster.MultisampleEnable=TRUE;
        stockRaster.clear();
        CHECK(device->CreateRasterizerState(&raster,&stockRaster.p));
        D3D11_DEPTH_STENCIL_DESC depthState={};
        depthState.DepthEnable=TRUE;
        depthState.DepthFunc=D3D11_COMPARISON_GREATER_EQUAL;
        stockDepth.clear();
        CHECK(device->CreateDepthStencilState(&depthState,&stockDepth.p));
        D3D11_BUFFER_DESC desc={};
        desc.StructureByteStride=sizeof(StockBatch::Particle);
        desc.ByteWidth=4096*desc.StructureByteStride;
        desc.BindFlags=D3D11_BIND_SHADER_RESOURCE;
        desc.MiscFlags=D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        stockBuffer.clear();
        CHECK(device->CreateBuffer(&desc,nullptr,&stockBuffer.p));
        CHECK(device->CreateShaderResourceView(stockBuffer.p,nullptr,&stockView.p));
        return true;
    }

    void drawStock(StockBatch& batch,Params p,ID3D11RenderTargetView* screen,ID3D11DepthStencilView* z) {
        D3D11_BOX region={0,0,0,UINT(batch.count*sizeof(*batch.data)),1,1};
        ctx->UpdateSubresource(stockBuffer.p,0,&region,batch.data,0,0);
        p.foreground[0]=-float(batch.count);
        ctx->UpdateSubresource(constants.p,0,nullptr,&p,0,0);
        D3D11_VIEWPORT vp={0,0,64,float((batch.count+63)/64),0,1};
        ctx->RSSetViewports(1,&vp);
        ctx->OMSetBlendState(nullptr,nullptr,~0u);
        ctx->OMSetRenderTargets(1,&stockFront.write.p,nullptr);
        ctx->PSSetShaderResources(31,1,&stockView.p);
        ctx->PSSetShader(march.p,nullptr,0);
        ctx->Draw(3,0);

        vp.Width=p.target[0]; vp.Height=p.target[1];
        ctx->RSSetViewports(1,&vp);
        ctx->RSSetState(stockRaster.p);
        ID3D11ShaderResourceView* empty[2]={};
        ctx->PSSetShaderResources(1,2,empty);
        ctx->OMSetRenderTargets(1,&screen,z);
        ctx->OMSetBlendState(blend.p,nullptr,~0u);
        ctx->OMSetDepthStencilState(stockDepth.p,0);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        ctx->VSSetConstantBuffers(0,1,&constants.p);
        ID3D11ShaderResourceView* inputs[]={stockView.p,stockFront.read.p};
        ctx->VSSetShaderResources(31,2,inputs);
        ID3D11ShaderResourceView* textures[]={batch.sprites[0].p,batch.sprites[1].p};
        ctx->PSSetShaderResources(33,2,textures);
        ctx->VSSetShader(stockVS.p,nullptr,0);
        ctx->PSSetShader(stockPS.p,nullptr,0);
        ctx->DrawInstanced(4,batch.count,0,0);
    }

    bool draw(Params p, UINT id,const EarthRequest* request) {
        if (initNoise.p) {
            immediate->ExecuteCommandList(initNoise.p,TRUE);
            initNoise.clear();
        }
#ifdef ASVC_PROFILE
        // Omit the live replay blend draws as well as the atlas and cloud passes.
        if (profilePass==ProfilePass::Muted) request=nullptr;
#endif
        // Replay-only metadata in the otherwise unused lower integration
        // bound. Zero and legacy positive altitudes retain the delta policy.
        float divisor=-p.layer[0];
        int warpDivisor=(divisor==1 || divisor==2 || divisor==4 || divisor==8 || divisor==16 || divisor==32)
            ? int(divisor) : 0;
        if (request && earth && earth->replayMode) {
            // Replay also frees the upper bound. Legacy clients send a
            // positive height, while new clients tag optical depth as -1..-2.
            p.horizonSettings[3]=p.layer[1]<=-1.f && p.layer[1]>=-2.f ? -1.f-p.layer[1] : .5f;
            // Fixed coordinates for the integrator and light volume, not
            // cloud boundaries. Preserve their calibration on each planet.
            // Weather supplies the actual local condensation level and depth.
            bool small=p.camera[3]<1000000.f;
            if (!prepareSkyOptics(small ? 600. : 6371.)) return false;
            p.layer[0]=small ? 1550.f : 1350.f;
            p.layer[1]=small ? 5550.f : 6900.f;
            p.options[3]=small ? 8950.f : 12500.f;
            // In replay only, layer.z carries closed-deck strength. Old
            // clients still submit procedural coverage in [0,1]. Ignore it.
            p.layer[2]=p.layer[2]<=-1.f && p.layer[2]>=-2.f ? -1.f-p.layer[2] : 0.f;
            // Replay derives its phase from UT, leaving the submitted
            // phase free for live horizon controls. Legacy phases use
            // [-2*pi,2*pi], outside both tagged intervals.
            float code=-p.style[2];
            bool enabled=code>=10 && code<=11, disabled=code>=12 && code<=13;
            p.horizonSettings[0]=enabled ? code-10 : disabled ? code-12 : .61f;
            p.horizonSettings[2]=!small && !disabled ? 1.f : 0.f;
            // SubmitWeather has already scaled UT by replaySpeed. All detail
            // motion must stop with that clock, including the cell pulses.
            p.style[2]=earth->replayV2 ? float(fmod(request->time,21600.)*(6.283185307179586/21600.)) : 0.f;
        }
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
#ifdef ASVC_PROFILE
        if (profilePass==ProfilePass::ForceOrbit) p.orbit[0]=1;
        if (profilePass==ProfilePass::FlightOnly || profilePass==ProfilePass::Muted) p.orbit[0]=0;
#endif
        bool orbital=p.orbit[0]>=1;
        // Preserve normal history, adaptive sampling and lighting decisions.
        // Only local flight has a one-to-one mapping to the compact ray grid.
        if (p.style[3]==8 || p.style[3]==9) {
            if (p.forward[3]==0 && p.orbit[0]==0) p.foreground[1]=p.style[3]-7;
            p.style[3]=0;
        }
        bool restore=p.forward[3]==0 && p.style[3]==0 && plume.matches(id,w,h) &&
            (!paired[id&31] || backdrop.matches(id,w,h));
        p.foreground[0]=restore ? (paired[id&31] ? 2.f : 1.f) : 0.f;
        const bool semantic=p.style[3]==6 && request && earth && earth->replayMode && globalAtlas.p;
        bool single=semantic || (orbital && div==1);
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
            blendColor.clear(); blendMeta.clear(); shellColor.clear(); shellMeta.clear();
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
        // Replay cumulus uses a world-space lookup during LightSlice and
        // Transmission as well as March. Bind it before any of those passes.
        ctx->PSSetShaderResources(20,1,&blueNoise.p);
        ctx->PSSetShaderResources(last.SampleDesc.Count>1 ? 2 : 1,1,&depthView.p);
        asvc_weather::Schedule pending;
        asvc_weather::Schedule::Step step;
        if (request && earth) {
            pending=earth->schedule;
            if (!earth->record(ctx.p,*request,pending,step)) request=nullptr;
        } else request=nullptr;
        // SubmitEarth has three unused row padding values. Legacy clients
        // supply zeros. Keep the public frame prefix and matrix layout intact.
        if (request && earth->replayMode) {
            const auto& a=request->axes;
            bool custom=a[0][3]>0 && a[0][3]<a[1][3] && a[1][3]<a[2][3] && a[2][3]<=50000;
            const bool small=p.camera[3]<1000000.f;
            p.replayShells[0]=custom ? a[0][3] : (small ? 3000.f : 2500.f);
            p.replayShells[1]=custom ? a[1][3] : (small ? 11500.f : 6500.f);
            p.replayShells[2]=custom ? a[2][3] : (small ? 22000.f : 12500.f);
        }
        if (!request || !filter || !buildSky.p || eye[3]<6300000 || eye[3]>6450000)
            p.horizonSettings[1]=p.horizonSettings[2]=0;
        else {
            float u=fminf(1.f,fmaxf(0.f,(altitude-1500.f)/4500.f));
            p.horizonSettings[1]=p.horizonSettings[2]*u*u*(3.f-2.f*u)*(1.f-p.orbit[0]);
        }
        bool previewEarth=request && step.first==asvc_weather::Schedule::preview;
        bool earthReset = usingEarth!=(request!=nullptr) || step.reset || previewEarth!=coarse;
        if (earthReset) {
            age=0;
            // In static replay mode keep the baked 8192x4096 global atlas cached across scene switches!
            if (!(request && earth && earth->replayMode)) {
                epoch[0]=epoch[1]=epoch[2]=INT64_MIN;
                readyBucket=INT64_MIN;
                previewEpoch=INT64_MIN;
            }
        }
        GeographyBuffer liveGb={};
        float flightDeltaMag=0.f;
        double nextWindQ[2][4]={{windQuatLow[0],windQuatLow[1],windQuatLow[2],windQuatLow[3]},
                                {windQuatMid[0],windQuatMid[1],windQuatMid[2],windQuatMid[3]}};
        double nextWindUT=lastWindUT, nextWindAccum=flightWindAccum;
        int nextWindBody=lastWindBody;
        if (request) {
            p.temporal[3]=earth->replayMode ? float(earth->replayH) : (previewEarth ? 90.f : 360.f);
            p.orbit[1]=step.blend;
            liveGb=earth->lastGb;
            if (earth->replayV2) {
                double camR=sqrt((double)p.camera[0]*p.camera[0]+(double)p.camera[1]*p.camera[1]+(double)p.camera[2]*p.camera[2]);
                double nb[3]={camR>1.0?p.camera[0]/camR:1.0, camR>1.0?p.camera[1]/camR:0.0, camR>1.0?p.camera[2]/camR:0.0};
                double camGn[3]={
                    request->axes[0][0]*nb[0]+request->axes[0][1]*nb[1]+request->axes[0][2]*nb[2],
                    request->axes[1][0]*nb[0]+request->axes[1][1]*nb[1]+request->axes[1][2]*nb[2],
                    request->axes[2][0]*nb[0]+request->axes[2][1]*nb[1]+request->axes[2][2]*nb[2]
                };
                double latDeg=asin(fmax(-1.0,fmin(1.0,camGn[1])))*(180.0/3.141592653589793);
                double lonDeg=atan2(camGn[2],camGn[0])*(180.0/3.141592653589793);
                double dtSim=isfinite(lastWindUT) ? (request->time - lastWindUT) : 0.0;
                bool resetWind=!isfinite(lastWindUT) || lastWindBody!=request->body || fabs(dtSim)>3600.0;
                if (resetWind) {
                    nextWindQ[0][0]=nextWindQ[0][1]=nextWindQ[0][2]=0.0; nextWindQ[0][3]=1.0;
                    nextWindQ[1][0]=nextWindQ[1][1]=nextWindQ[1][2]=0.0; nextWindQ[1][3]=1.0;
                    nextWindAccum=0.0;
                } else if (dtSim!=0.0) {
                    float atm[8]={};
                    if (earth->sampleAtmosphereSmoothed(latDeg,lonDeg,atm)) {
                        double gE[3]={-camGn[2], 0.0, camGn[0]};
                        double el=sqrt(gE[0]*gE[0]+gE[2]*gE[2]);
                        if (el>1e-4) { gE[0]/=el; gE[2]/=el; }
                        else { gE[0]=0.0; gE[1]=0.0; gE[2]=1.0; }
                        double gN[3]={
                            gE[1]*camGn[2]-gE[2]*camGn[1],
                            gE[2]*camGn[0]-gE[0]*camGn[2],
                            gE[0]*camGn[1]-gE[1]*camGn[0]
                        };
                        double uL=atm[0], vL=atm[1];
                        double uM=0.45*atm[0]+0.55*atm[2], vM=0.45*atm[1]+0.55*atm[3];
                        double sL=0.0;
                        stepWindQuatD(camGn,gE,gN,uL,vL,dtSim,nextWindQ[0],&sL);
                        stepWindQuatD(camGn,gE,gN,uM,vM,dtSim,nextWindQ[1],nullptr);
                        // Angular advection follows the source Earth grid. Reprojection
                        // and light-field invalidation use metres on the target body.
                        double metres = p.camera[3]/6371000.0;
                        nextWindAccum += sL * fabs(dtSim) * metres;
                        double vg[3]={
                            (gE[0]*uL+gN[0]*vL)*dtSim,
                            (gE[1]*uL+gN[1]*vL)*dtSim,
                            (gE[2]*uL+gN[2]*vL)*dtSim
                        };
                        for (double& v : vg) v *= metres;
                        liveGb.flightDelta[0]=(float)(request->axes[0][0]*vg[0]+request->axes[1][0]*vg[1]+request->axes[2][0]*vg[2]);
                        liveGb.flightDelta[1]=(float)(request->axes[0][1]*vg[0]+request->axes[1][1]*vg[1]+request->axes[2][1]*vg[2]);
                        liveGb.flightDelta[2]=(float)(request->axes[0][2]*vg[0]+request->axes[1][2]*vg[1]+request->axes[2][2]*vg[2]);
                        flightDeltaMag=(float)(sL * fabs(dtSim) * metres);
                        liveGb.flightDelta[3]=flightDeltaMag;
                    }
                }
                nextWindUT=request->time;
                nextWindBody=request->body;
                geoRotToBody3x4(nextWindQ[0],request->axes,liveGb.flightRotLow);
                liveGb.flightRotLow[0][3]=1.f;
                geoRotToBody3x4(nextWindQ[1],request->axes,liveGb.flightRotMid);
                earth->bindLiveReplay(ctx.p, liveGb);
            }
        }
        bool hadHistory = age > 0;
        // F1 always requests 32 probes. Editable ULTRA defaults to the same budget.
        // Trace every pixel even on consecutive frames at that setting.
        const bool screenshot=p.effects[2]==32.f;
        bool same=!screenshot && filter && age && id==lastId+1 && sameScene(p) && flightDeltaMag<=120.f;
        // Keep the original, altitude-scaled history rejection distance.
        float cut=1000.f + .10f*fmaxf(0.f, altitude - p.layer[1]);
        const float travel2=distanceSquared(p.camera,previous.camera);
        bool historyReset = !same || travel2>=cut*cut ||
            distanceSquared(p.forward,previous.forward)>=.05f;
        if (historyReset) age=0;
        if (age) {
            memcpy(p.oldCamera,previous.camera,sizeof p.oldCamera);
            memcpy(p.oldRight,previous.right,sizeof p.oldRight);
            memcpy(p.oldUp,previous.up,sizeof p.oldUp);
            memcpy(p.oldForward,previous.forward,sizeof p.oldForward);
            p.temporal[0]=(float)(age>9 ? 9 : age);
            p.temporal[1]=(float)(age%1008u); // whole 2x2, 3x3 and 4x4 cycles
        }
        p.jitter[2]=age ? previous.jitter[0] : p.jitter[0];
        p.jitter[3]=age ? previous.jitter[1] : p.jitter[1];
        if (p.orbit[0]>0 && !prepareWeather(p,request,step)) {
            if (!request) return false;
            p.orbit[3]=0; // resource pressure: use the condition maps without an orbital bake
        }
        // Cap valid flight updates from 60 m/frame onward. A full trace at
        // high speed can itself increase displacement on the following frame.
        // The steady-flight rules below may still choose a cheaper grid.
        constexpr float fastTravel=60.f;
        UINT stride=!historyReset && !(experiment & 4) && travel2>=fastTravel*fastTravel ? 2 : 1;
        bool slow=request ? ((earth->replayMode && !earth->replayV2) || (!previewEarth && fabs(request->time-earth->schedule.previous)<.5 && flightDeltaMag<4.f)) :
            fabsf(p.style[2]-previous.style[2])<.00015f;
        // A pure FOV zoom keeps the eye and forward axis fixed while the view
        // basis scales. The sparse sub-grid then mixes observations from older
        // projections, softening edges while zooming.
        float upNow=p.up[0]*p.up[0]+p.up[1]*p.up[1]+p.up[2]*p.up[2];
        float upOld=previous.up[0]*previous.up[0]+previous.up[1]*previous.up[1]+previous.up[2]*previous.up[2];
        bool fovChange=!(experiment & 32) && filter && age && upOld>1e-12f &&
            travel2<1e-4f &&
            distanceSquared(p.forward,previous.forward)<1e-8f &&
            directionDot(p.right,previous.right)>.99999f && directionDot(p.up,previous.up)>.99999f &&
            upOld>upNow*1.075f; // fast zoom-in only
        // Alternate columns during moderate zoom. Keep full traces on cuts,
        // large magnification jumps and shallow views above the deck where
        // distant clouds lose their silhouettes under horizontal decimation.
        bool halfWidth = fovChange && age>=3 && slow && !(experiment & 4) &&
            upOld<=upNow*1.24f && (altitude<=ceiling || directionDot(eye,p.forward)<-.32f);
        if (halfWidth) stride=2;
        float ice=fmaxf(ceiling+200.f,p.layer[1]+3600.f*p.style[0]);
        bool fixedLens=upNow>0 && fabsf(upNow-upOld)<.001f*upNow;
        if (!fovChange && !(experiment & 4) && slow && filter &&
            (age>=2 || (age==1 && previous.orbit[2]==2))) {
            float turn2=fmaxf(distanceSquared(p.forward,previous.forward),
                fmaxf(distanceSquared(p.up,previous.up),distanceSquared(p.right,previous.right)));
            // Above all layers, translation in metres overestimates parallax.
            // Bound the gap to the ice veil from below for both eyes. Convert
            // central trace pixels to metres using the narrower vertical FOV.
            // Never relax the cut, warp, lens change or shell transition gates.
            float pixel=0.f;
            if (p.orbit[0]==0 && previous.orbit[0]==0 && fixedLens) {
                float gap=fminf(cloudRangeBound(p,ice),cloudRangeBound(previous,ice));
                pixel=2.f*sqrtf(fminf(upNow,upOld))*gap/rh;
            }
            // Use a smaller entry than exit budget for the 3x3 grid.
            float three=fmaxf(fastTravel,pixel*(previous.orbit[2]>=3 ? 3.3f : 2.85f));
            if (turn2<.0025f) {
                bool gentle=turn2<.0004f;
                stride=age>=6 && p.orbit[0]==0 && travel2<three*three && gentle ? 3 : 2;
            }
            // A settled Kerbin handoff draws both volume and shells on the
            // same grid. Refresh it in nine phases, keeping the 16-phase
            // cycle exclusive to settled volume views.
            if (age>=12 && rw>=1280 && rh>=720 && travel2<2.25f && turn2<.000004f) {
                if (stride==3 && !paused) stride=4;
                else if (stride==2 && p.orbit[0]>0 && fixedLens && p.style[1]<=32 &&
                         request && earth->replayV2 && eye[3]==600000.f) stride=3;
            }
        }
        // The cost of tracing every ray during a spin can itself enlarge
        // the next camera step. Decouple the sampling grid from history
        // validity. On a cut Accumulate uses only current-frame neighbours.
        if (stride==1 && same && fixedLens && !(experiment & 4) &&
            (slow || (request && earth->replayV2 && !previewEarth &&
             fabs(request->time-earth->schedule.previous)<.25 && flightDeltaMag<32.f)) &&
            distantSpin(p,ice)) stride=2;
#ifdef ASVC_PROFILE
        // Compare the old 2x1 trial against the shipping 2x2 travel cap.
        // Keep the existing cut, zoom and cheaper grid decisions intact.
        if ((experiment & 64) && !(experiment & 4) && stride==2 && same &&
            age>=3 && request && earth->replayV2 && slow && fixedLens &&
            altitude>=1500 && altitude<12000 && upNow>=.16f && p.style[1]<64) {
            float limit=previous.orbit[2]==2.5f ? 150.f : 130.f;
            float angularStep=3.f*sqrtf(upNow)/rh; // 1.5 vertical trace pixels
            float rotation2=fmaxf(distanceSquared(p.forward,previous.forward),
                fmaxf(distanceSquared(p.up,previous.up),distanceSquared(p.right,previous.right)));
            if (travel2>=100.f*100.f && travel2<limit*limit && rotation2<angularStep*angularStep) {
                halfWidth=true;
            }
        }
        // Cost control only. What if we also replaced the cheaper grids?
        if (profileColumns && same && age>=3 && fixedLens && slow) {
            stride=2;
            halfWidth=true;
        }
#endif
        // Fast travel can exceed the history cut for several consecutive
        // frames. Still reject history, but trace alternate columns on these
        // steps to keep vertical detail without paying for a full grid.
        const bool dollyReset=historyReset && same && stride==1 && !(experiment & 4) &&
            previous.orbit[0]==0 && travel2<4000.f*4000.f;
        float gridTag=0;
        if (!request && !(earth && earth->replayMode) && (dollyReset || (stride==2 && !halfWidth && age)) && slow &&
            fixedLens && p.orbit[0]==0 && altitude>p.layer[1] &&
            travel2>100.f*100.f &&
            distanceSquared(p.forward,previous.forward)<.0004f) {
            float delta[3];
            for (int i=0;i<3;++i) delta[i]=p.camera[i]-previous.camera[i];
            if (fabsf(directionDot(delta,p.forward))>.95f) {
                if (dollyReset) {
                    stride=2;
                    halfWidth=true;
                } else gridTag=travel2<1000.f*1000.f ? .25f : .75f;
            }
        }
        // 2.5 selects alternating columns. The other fractional tags
        // distinguish moderate and fast axial travel on the same 2x2 grid.
        p.orbit[2]=halfWidth ? 2.5f : stride>1 ? float(stride)+gridTag : 0.f;
        // Pause still renders the game and its UI. Reuse a converged
        // cloud image only for an unchanged local view and weather.
        // Re-read scene depth and resolve every frame for foreground FX.
        // Do not freeze a preview while the two full maps are still filling.
        bool still=paused && filter && age && (!request || !earth->replayV2 || nxtMix==1.f) &&
            !memcmp(&p,&previous,offsetof(Params,oldCamera)) &&
            !memcmp(p.horizonSettings,previous.horizonSettings,sizeof p.horizonSettings) &&
            p.jitter[0]==previous.jitter[0] && p.jitter[1]==previous.jitter[1] &&
            (!request || (!previewEarth && request->time==earth->schedule.previous &&
                          (earth->replayMode || p.orbit[1]==previous.orbit[1]) && flightDeltaMag==0.f));
        stillFrames=still ? (stillFrames<12 ? stillFrames+1 : 12) : 0;
        StockBatch& stock=batches[id&31];
        bool reuse=stillFrames==12 && !stock.count;
        float priorMix=nxtMix;
        ID3D11ShaderResourceView* replayMaps[2]={};
        ASVC_STAMP(7); // Live weather ready, before replay atlas updates.
#ifdef ASVC_PROFILE
        if (profilePass==ProfilePass::FlightOnly || profilePass==ProfilePass::Muted) {
            p.orbit[3]=0;
        } else
#endif
        // Ensure the replay atlas is baked/bound for both orbit and distantDeck() in flight (skip on paused reuse).
        if (request && earth->replayMode) {
            if (!reuse) {
                prepareReplayAtlas(p, request->time, request->axes, liveGb,orbital ? warpDivisor : 0,replayMaps);
                // Reset pause convergence if the background atlas bake just swapped buffers or finished.
                if (still && (p.orbit[1]!=previous.orbit[1] || p.orbit[3]!=previous.orbit[3])) stillFrames=0;
            } else {
                p.orbit[1]=previous.orbit[1];
                p.orbit[3]=previous.orbit[3];
            }
        }
        // A preview replacement or delayed second epoch can move clouds
        // under a stationary eye. Limit stale history for four 2x2 cycles.
        // Normal rollovers publish at very low weight without a mix ramp.
        if (request && earth->replayV2 && filter && age && !reuse) {
            bool ramp=nxtMix>priorMix && (priorMix>0 || nxtMix<1);
            if (p.orbit[3]!=previous.orbit[3] || ramp) mapRefresh=16;
            if (mapRefresh) {
                if (stride>2) {
                    stride=2;
                    p.orbit[2]=2;
                }
                p.temporal[0]=fminf(1.f,p.temporal[0]);
                --mapRefresh;
            }
        } else mapRefresh=0;
        // Lighting volume: a 128x128x96 tangent-radial grid evaluated once per
        // voxel (LightSlice) instead of a 15-probe sun march per lit sample.
        // Horizontal axes lie in the local tangent plane and Z spans [0, ceiling],
        // so horizontal cloud decks never slice diagonally across voxel planes.
        // Rebuilds write the inactive buffer a few slices per frame and are
        // published only after the command list executes.
        LightState next=lights;
        // A 128 km footprint trades fine shadow gradients for cheaper light
        // queries during fast RSS camera orbits. Keep the local 32 km grid
        // below this band. Restrict the coarse grid to wide downward views
        // with a complete annual atlas, outside the orbital transition.
        // TODO(P7): Preserve shadow gradients within the 1 km cells. The
        // interpolated light suppresses speckle but also flattens real cloud
        // ridges and replaces small shadows with broad patches.
        const float localLimit=ceiling+16500.f;
        const bool regional = filter && request && earth->replayV2 && !previewEarth &&
            p.orbit[3]>0 && nxtMix==1.f && p.orbit[0]==0 && slow && p.style[1]<=48 &&
            eye[3]>6300000.f && eye[3]<6450000.f && altitude>localLimit && altitude<160000.f &&
            upNow>.12f && directionDot(eye,p.forward)<-.32f;
        const float lightExtent=regional ? 128000.f : 32000.f, lightSpan=ceiling+200.f;
        const int lightW=128, lightD=96, lightBudget=16;
        const bool lightBand = regional || altitude<=localLimit;
        // Track the viewed deck, rather than the eye swinging around it.
        // Clamp the projection so shallow views cannot launch distant builds.
        float anchor[4] = {eye[0],eye[1],eye[2],eye[3]};
        if (regional) {
            float deck = .5f*(p.layer[0]+p.layer[1]);
            float travel = (altitude-deck)/fmaxf(.5f,-directionDot(eye,p.forward));
            for (int i=0;i<3;i++) anchor[i]+=travel*p.forward[i];
        }
        // Prewarm during a hold. Hysteresis avoids toggling as the camera
        // slows. Restore direct lighting on a stop or a lens change.
        // TODO(P7): Check the handoff during deceleration and reversal.
        // Compare the 115 km outward and 65 km return views against direct
        // lighting before changing the speed or field-of-view limits.
        bool wasRegional=lights.regional && previous.lightInfo[3]>0;
        float threshold=wasRegional ? 750.f : 1000.f;
        bool rapid=regional && same && fixedLens &&
            distanceSquared(p.camera,previous.camera)>threshold*threshold;
        bool lightFilling=false;
        if (!(experiment & 1) || !filter || p.orbit[0] >= 1.f || !lightBand) {
            next.bound=false; next.build=-1; next.slices=0;
        } else if (!single && !reuse) {
            bool skipped = !hadHistory || id != lastId + 1;
            bool structural = regional!=next.regional || memcmp(p.layer, next.layer, sizeof next.layer) != 0 ||
                memcmp(p.cumulusNoise,next.cumulusNoise,sizeof next.cumulusNoise) ||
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
                bool activeBad = lightDrifted(anchor, next.activeBasis, .38f*lightExtent) ||
                    fabsf(p.style[2]-next.activePhase) > .035f ||
                    sunDist2(next.activeSun) > .01f ||
                    fabsf(p.orbit[1]-next.activeBlend) > .08f ||
                    fabs(nextWindAccum-next.activeWindAccum) > 600.0;
                if (activeBad) next.bound=false;
            }
            const LightBasis& refBasis = next.build >= 0 ? next.buildBasis : next.activeBasis;
            float refPhase = next.build >= 0 ? next.buildPhase : next.activePhase;
            float refBlend = next.build >= 0 ? next.buildBlend : next.activeBlend;
            double refWindAccum = next.build >= 0 ? next.buildWindAccum : next.activeWindAccum;
            const float* refSun = next.build >= 0 ? next.buildSun : next.activeSun;
            // Relax thresholds while a 6-frame rebuild is already in flight so
            // steady cruise or time warp finishes fresh volumes instead of
            // restarting forever.
            float driftLimit = next.build >= 0 ? .34f*lightExtent : .18f*lightExtent;
            float phaseLimit = next.build >= 0 ? .06f : .015f;
            float sunLimit   = next.build >= 0 ? .01f : 1e-4f;
            float blendLimit = next.build >= 0 ? .08f : .02f;
            double windLimit = next.build >= 0 ? 450.0 : 180.0;
            bool drifted = (next.bound || next.build >= 0) &&
                lightDrifted(anchor, refBasis, driftLimit);
            bool stale = (next.bound || next.build >= 0) &&
                (fabsf(p.style[2]-refPhase) > phaseLimit ||
                 sunDist2(refSun) > sunLimit ||
                 fabsf(p.orbit[1]-refBlend) > blendLimit ||
                 fabs(nextWindAccum-refWindAccum) > windLimit);
            // During extreme time warp (>0.004 phase/frame -> >0.024 across 6 frames),
            // avoid burning build work on a volume that will already be stale on publish.
            float phaseRate = (!hardReset && hadHistory && id == lastId + 1)
                ? fabsf(p.style[2] - previous.style[2]) : 0.f;
            bool extremeWarp = phaseRate > .005f || flightDeltaMag > 100.f;
            // Avoid chasing a panning view or a slow translation when it
            // will only use direct light. Start a replacement immediately
            // when crossing the sun-map boundary changes ground bounce.
            bool refresh = !regional || rapid || hardReset ||
                (distanceSquared(p.camera,previous.camera)<2.25f &&
                 distanceSquared(p.forward,previous.forward)<.000004f);
            bool restart = refresh && !extremeWarp && ((!next.bound && next.build < 0) || drifted || stale);
            if (extremeWarp || (!refresh && (drifted || stale))) {
                next.bound = false; next.build = -1; next.slices = 0;
            } else if (restart) {
                next.regional=regional;
                if (!regional && !hardReset && hadHistory && id == lastId + 1) {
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
                next.buildWindAccum=nextWindAccum;
                next.buildSun[0]=p.sun[0]; next.buildSun[1]=p.sun[1]; next.buildSun[2]=p.sun[2];
                memcpy(next.layer, p.layer, sizeof next.layer);
                memcpy(next.cumulusNoise,p.cumulusNoise,sizeof next.cumulusNoise);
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
        // Orbital replay uses the same optics even with flight haze off.
        if (p.horizonSettings[2]>0 || (request && earth->replayMode && p.orbit[0]>0))
            ctx->PSSetShaderResources(27,1,&skyOptics.p);
        if (p.horizonSettings[2]>0) {
            if (!prepareCloudTransmission(p.horizonSettings[3])) return false;
            if (!skyView.read.p && !skyView.create(device.p,65,193,DXGI_FORMAT_R16G16B16A16_FLOAT))
                return false;
            if (!reuse) {
                D3D11_VIEWPORT lut={0,0,65,193,0,1};
                ctx->RSSetViewports(1,&lut);
                ctx->UpdateSubresource(constants.p,0,nullptr,&p,0,0);
                ctx->OMSetRenderTargets(1,&skyView.write.p,nullptr);
                ctx->PSSetShader(buildSky.p,nullptr,0);
                ctx->Draw(3,0);
                ctx->OMSetRenderTargets(0,nullptr,nullptr);
            }
            ctx->PSSetShaderResources(28,1,&skyView.read.p);
            ctx->PSSetShaderResources(29,1,&cloudTransmission.p);
        }
        // Reuse both advected regional masks across the flight and lighting
        // probes in this frame. A failed allocation keeps the direct path.
        p.replayShells[3]=0;
        bool cacheMasks=request && earth->replayV2 && buildMasks.p && filter && !reuse &&
                        p.orbit[3]>0 && altitude<30000.f;
#ifdef ASVC_PROFILE
        cacheMasks=cacheMasks && profilePass!=ProfilePass::OrbitOnly;
#endif
        if (cacheMasks && (regionTex.read.p || regionTex.create(device.p,512,512,DXGI_FORMAT_R16G16_UNORM))) {
            p.replayShells[3]=.041f;
            Params mask=p;
            bool windowed=warpMasks && bindFlightWindows(mask,request->time,request->axes,liveGb);
            if (warpMasks && !windowed) earth->bindLiveReplay(ctx.p,liveGb);
            D3D11_VIEWPORT patch={0,0,512,512,0,1};
            ctx->RSSetViewports(1,&patch);
            ctx->UpdateSubresource(constants.p,0,nullptr,windowed ? &mask : &p,0,0);
            ctx->OMSetRenderTargets(1,&regionTex.write.p,nullptr);
            ctx->PSSetShader(buildMasks.p,nullptr,0);
            ctx->Draw(3,0);
            ctx->OMSetRenderTargets(0,nullptr,nullptr);
            ctx->PSSetShaderResources(26,1,&regionTex.read.p);
            if (windowed) {
                earth->bindLiveReplay(ctx.p,liveGb);
                ctx->PSSetShaderResources(8,2,replayMaps);
            }
        }
        ASVC_STAMP(0);
        ASVC_STAMP(5);
        UINT output=reuse ? head : 1-head;
#ifdef ASVC_PROFILE
        // Retain setup and timestamp boundaries, without reading stale history.
        if (profilePass==ProfilePass::Muted || (profilePass==ProfilePass::OrbitOnly && !orbital)) {
            ASVC_STAMP(6); ASVC_STAMP(1); ASVC_STAMP(2); ASVC_STAMP(3);
        } else {
#endif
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
                next.activeWindAccum=next.buildWindAccum;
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
        // TODO(P7): Measure how long coarse shading persists in history
        // after direct lighting resumes. Avoid a full-grid stall on stop.
        // Keep the shared 15-probe volume ready for ordinary flight, but
        // use the full direct sunlight budget throughout the screenshot.
        bool useLight=!screenshot && next.bound && (!regional || rapid);
        p.lightInfo[0]=0; p.lightInfo[1]=1.f/lightD; p.lightInfo[2]=(float)lightD;
        p.lightInfo[3]=useLight ? 1.f : 0.f;
        ctx->UpdateSubresource(constants.p,0,nullptr,&p,0,0);
        if (lightMap && !reuse) {
            D3D11_VIEWPORT tile={0,0,256,256,0,1};
            ctx->RSSetViewports(1,&tile);
            ctx->OMSetRenderTargets(1,&sunlight.write.p,nullptr);
            ctx->PSSetShader(transmission.p,nullptr,0);
            ctx->Draw(3,0);
            ctx->OMSetRenderTargets(0,nullptr,nullptr);
        }
        D3D11_VIEWPORT viewport={0,0,(float)rw,(float)rh,0,1};
        ASVC_STAMP(1);
        ctx->RSSetViewports(1,&viewport);
        if (!single && !reuse) {
            bool blendShells = !orbital && p.orbit[0] > 0.f && blendOrbit.p;
            if (lightMap) ctx->PSSetShaderResources(7,1,&sunlight.read.p);
            ID3D11ShaderResourceView* lightView=useLight ? lightVolume[next.active].read.p : nullptr;
            ctx->PSSetShaderResources(17,1,&lightView);
            if (stride>1) {
                UINT rows=halfWidth ? rh : (rh+stride-1)/stride;
                D3D11_VIEWPORT compact={0,0,float((rw+stride-1)/stride),float(rows),0,1};
                ctx->RSSetViewports(1,&compact);
            }
            ID3D11PixelShader* flight = !request && localMarch.p ? localMarch.p : march.p;
            if (blendShells) {
                DXGI_FORMAT metaFmt = filter ? DXGI_FORMAT_R32G32B32A32_FLOAT : DXGI_FORMAT_R32G32_FLOAT;
                if ((!blendColor.write.p && !blendColor.create(device.p,rw,rh,DXGI_FORMAT_R16G16B16A16_FLOAT)) ||
                    (!blendMeta.write.p  && !blendMeta.create(device.p,rw,rh,metaFmt)) ||
                    (!shellColor.write.p && !shellColor.create(device.p,rw,rh,DXGI_FORMAT_R16G16B16A16_FLOAT)) ||
                    (!shellMeta.write.p  && !shellMeta.create(device.p,rw,rh,metaFmt))) return false;
                ID3D11RenderTargetView* bTargets[]={blendColor.write.p,blendMeta.write.p};
                ctx->OMSetRenderTargets(2,bTargets,nullptr);
                ctx->PSSetShader(flight,nullptr,0);
                ctx->Draw(3,0);
                ID3D11RenderTargetView* sTargets[]={shellColor.write.p,shellMeta.write.p};
                ctx->OMSetRenderTargets(2,sTargets,nullptr);
                ctx->PSSetShader(orbit.p,nullptr,0);
                ctx->Draw(3,0);
                ID3D11RenderTargetView* targets[]={color.write.p,meta.write.p};
                ctx->OMSetRenderTargets(2,targets,nullptr);
                ID3D11ShaderResourceView* bInputs[]={blendColor.read.p,blendMeta.read.p,shellColor.read.p,shellMeta.read.p};
                ctx->PSSetShaderResources(3,4,bInputs);
                ctx->PSSetShader(blendOrbit.p,nullptr,0);
                ctx->Draw(3,0);
                ID3D11ShaderResourceView* nulls[4]={};
                ctx->PSSetShaderResources(3,4,nulls);
            } else {
                ID3D11RenderTargetView* targets[]={color.write.p,meta.write.p};
                ctx->OMSetRenderTargets(2,targets,nullptr);
                ctx->PSSetShader(orbital ? orbit.p : flight,nullptr,0);
                ctx->Draw(3,0);
            }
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
#ifdef ASVC_EXHAUST_BENCH
        drawPlume(ctx.p,screen.p,dsv.p,constants.p,true);
#endif
        if (restore) {
            ctx->PSSetShaderResources(11,1,&plume.view.p);
            if (paired[id&31]) ctx->PSSetShaderResources(16,1,&backdrop.view.p);
        }
        ctx->PSSetShader(single ? ((semantic || (p.style[3]>6.5f && globalAtlas.p)) ? globalAtlas.p : direct.p) : resolve.p,nullptr,0);
        ctx->Draw(3,0);
#ifdef ASVC_EXHAUST_BENCH
        drawPlume(ctx.p,screen.p,dsv.p,constants.p,false);
#endif
        if (stock.count && stockVS.p) drawStock(stock,p,screen.p,dsv.p);
#ifdef ASVC_PROFILE
        }
        if (profilePass==ProfilePass::ForceOrbit) { previous=p; lastId=id; }
#endif
        Ref<ID3D11CommandList> commands;
        ASVC_STAMP(4);
        CHECK(ctx->FinishCommandList(FALSE,&commands.p));
        immediate->ExecuteCommandList(commands.p,TRUE);
        usingEarth=request!=nullptr;
        coarse=previewEarth;
        lights=next;
        if (request && earth && earth->replayV2) {
            for (int i=0;i<4;i++) { windQuatLow[i]=nextWindQ[0][i]; windQuatMid[i]=nextWindQ[1][i]; }
            lastWindUT=nextWindUT; flightWindAccum=nextWindAccum; lastWindBody=nextWindBody;
        }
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
        snprintf(message,sizeof message,"Rendering %ux%u -> %ux%u color %d depth %d samples %u history %s mode %s weather %s stride %u%s%s%s%s",
                 rw,rh,w,h,view.Format,last.Format,last.SampleDesc.Count,
                 reuse ? "paused" : !filter ? "off" : age>1 ? "active" : "reset",
                 semantic ? "semantics" : orbital ? "orbit" : p.orbit[0]>0 ? "transition" : "volume",
                 request ? (earth->replayMode ? "era5-replay" : previewEarth ? "earth-preview" : "earth") : "procedural",stride,
                 halfWidth ? "x1" : "", restore ? (paired[id&31] ? " particles" : " plume") : "",
                 flareFrame==id ? " flare" : "", screenshot ? " screenshot" : next.bound ? " light" : "");
        return true;
    }
};

static Renderer renderer;
static Params frames[32];
static float frameJitter[32][2];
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
    if (ready && ids[slot]==id) {
        Params p=frames[slot];
        p.jitter[0]=frameJitter[slot][0];
        p.jitter[1]=frameJitter[slot][1];
        if (!renderer.draw(p,(UINT)id,earthFrames[slot] ? &requests[slot] : nullptr)) {
        // A recording can fail after writing a strip. Discard all pending
        // commands and never publish a partly updated schedule or atlas.
        Ref<ID3D11CommandList> discard;
        renderer.ctx->FinishCommandList(FALSE,&discard.p);
        if (renderer.earth) {
            renderer.earth->schedule={};
            renderer.earth->detailReady=false;
            renderer.earth->blendedK0=renderer.earth->blendedK1=UINT32_MAX;
            renderer.earth->blendedT=-1.f;
        }
        renderer.epoch[0]=renderer.epoch[1]=renderer.epoch[2]=INT64_MIN;
        renderer.age=0;
        }
    }
    if (ids[slot]==id) {
        renderer.plume.ids[slot]=renderer.backdrop.ids[slot]=0;
        renderer.batches[slot].reset();
    }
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
    return setup(anchor,bytes,src,nullptr) ? (void*)drawEvent : nullptr;
}
API void* SetupEarth(ID3D11Resource* anchor,const void* bytes,const char* src,const uint8_t* data,int size) {
    Guard lock;
    if (!src || !data || (size!=asvc_weather::atlasBytes && !EarthProvider::isReplay(data,size))) return nullptr;
    void* memory=malloc(sizeof(EarthProvider));
    if (!memory) return nullptr;
    auto* candidate=new (memory) EarthProvider;
    Ref<ID3D11Device> device;
    anchor->GetDevice(&device.p);
    if (!candidate->init(device.p,data,size) || !setup(anchor,bytes,src,candidate)) {
        candidate->~EarthProvider();
        free(memory);
        return nullptr;
    }
    renderer.clearEarth();
    renderer.earth=candidate;
    return (void*)drawEvent;
}
API void* SetupEarthFile(ID3D11Resource* anchor,const void* bytes,const char* src,const char* path) {
    Guard lock;
    if (!src || !path || !path[0]) return nullptr;
    void* memory=malloc(sizeof(EarthProvider));
    if (!memory) return nullptr;
    auto* candidate=new (memory) EarthProvider;
    Ref<ID3D11Device> device;
    anchor->GetDevice(&device.p);
    bool softMix=strstr(src,"#define ASVC_SOFT_MIX 1")!=nullptr;
    if (!candidate->initFile(device.p,path,softMix) || !setup(anchor,bytes,src,candidate)) {
        candidate->~EarthProvider();
        free(memory);
        return nullptr;
    }
    renderer.clearEarth();
    renderer.earth=candidate;
    return (void*)drawEvent;
}
API int SampleAtmosphere(double latDeg,double lonDeg,double altM,float* out8) {
    Guard lock;
    if (!ready || !renderer.earth || !out8) return 0;
    return renderer.earth->sampleAtmosphere(latDeg,lonDeg,altM,out8) ? 1 : 0;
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
API int SubmitStockParticles(int id,const Renderer::StockBatch::Particle* data,UINT count,
                             ID3D11Texture2D* smoke,ID3D11Texture2D* fire) {
    Guard lock;
    int slot=id&31;
    if (!ready || id<=0 || ids[slot]!=id || !earthFrames[slot] || !renderer.stockVS.p ||
        !data || !count || count>4096 || !renderer.prepareStock()) return false;
    auto& batch=renderer.batches[slot];
    batch.reset();
    ID3D11Texture2D* textures[]={smoke,fire};
    for (int i=0;i<2;i++) if (textures[i]) {
        auto& sprite=renderer.sprites[i];
        if (!sprite.bind(renderer.device.p,textures[i])) return false;
        batch.sprites[i].p=sprite.view.p;
        sprite.view->AddRef();
    }
    if (batch.capacity<count) {
        UINT capacity=(count+255)&~255u;
        auto* next=(Renderer::StockBatch::Particle*)realloc(batch.data,capacity*sizeof(*data));
        if (!next) return false;
        batch.data=next;
        batch.capacity=capacity;
    }
    memcpy(batch.data,data,count*sizeof(*data));
    batch.count=count;
    return true;
}
API void SubmitFrame(int id, const float* values) {
    Guard lock;
    int slot=id&31;
    renderer.batches[slot].reset();
    memcpy(&frames[slot],values,offsetof(Params,target));
    frameJitter[slot][0]=frameJitter[slot][1]=0.f;
    earthFrames[slot]=false;
    ids[slot]=id;
}
// Snapshot at submission so an in-flight frame never sees a later profile reload.
// Keep the original frame prefix and SubmitEarth ABI for existing callers.
static float orbitDetail[16]={470,810,1590,2270,1350,1950,320,620,790,1280,470,1250,640,1410,680,1480};
static float cumulusNoise[4]={1.f,.065f,1.f,1.f};
static float undersideRelief=-1.f; // Legacy clients use the original Kerbin-only default.
API int SetOrbitDetail(const float* edges,int count) {
    // Older clients omit the global scales or all cloud controls.
    if (!edges || (count!=16 && count!=18 && count!=20 && count!=21)) return false;
    if (count==21 && !(edges[20]>=0 && edges[20]<=1)) return false;
    if (count>=20 && !(edges[18]>=0 && edges[18]<=10 && edges[19]>=0 && edges[19]<=10)) return false;
    if (count>=18 && !(edges[16]>=.001f && edges[16]<=.5f &&
                       edges[17]>=.001f && edges[17]<=.3f)) return false;
    for (int i=0;i<16;i+=2)
        if (!(edges[i]>=0 && edges[i]<edges[i+1] && edges[i+1]<=100000)) return false;
    Guard lock;
    memcpy(orbitDetail,edges,sizeof orbitDetail);
    cumulusNoise[0]=count>=18 ? edges[16]/.093f : 1.f;
    cumulusNoise[1]=count>=18 ? edges[17] : .065f;
    cumulusNoise[2]=count>=20 ? edges[18] : 1.f;
    cumulusNoise[3]=count>=20 ? edges[19] : 1.f;
    undersideRelief=count==21 ? edges[20] : -1.f;
    return true;
}
API void SubmitEarth(int id,const float* values,double time,uint64_t seed,int body,const float* axes) {
    Guard lock;
    int slot=id&31;
    renderer.batches[slot].reset();
    memcpy(&frames[slot],values,offsetof(Params,target));
    memcpy(frames[slot].orbitDetail,orbitDetail,sizeof orbitDetail);
    memcpy(frames[slot].cumulusNoise,cumulusNoise,sizeof cumulusNoise);
    frames[slot].flightLighting[0]=undersideRelief>=0 ? undersideRelief : (values[3]==600000.f ? 1.f : 0.f);
    EarthRequest& request=requests[slot];
    request.time=time;
    request.seed=seed;
    request.body=body;
    memcpy(request.axes,axes,sizeof request.axes);
    frameJitter[slot][0]=frameJitter[slot][1]=0.f;
    earthFrames[slot]=true;
    ids[slot]=id;
}
API void SubmitJitter(int id, float jx, float jy) {
    Guard lock;
    int slot=id&31;
    if (id<=0 || ids[slot]!=id) return;
    frameJitter[slot][0]=isfinite(jx) ? jx : 0.f;
    frameJitter[slot][1]=isfinite(jy) ? jy : 0.f;
}
API void Status(char* dst, int capacity) {
    Guard lock;
    snprintf(dst,capacity,"%s",message);
}
API int Validate(const char* src) {
    Ref<ID3DBlob> a,b,bo,c,d,e,f,g,h,i,j,k;
    bool ok = compile(src,"Triangle","vs_5_0",a) && compile(src,"March","ps_5_0",b) &&
              compile(src,"BlendOrbit","ps_5_0",bo) &&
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
