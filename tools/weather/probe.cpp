// Offline only. Use ASVC's shader compiler, constants and D3D11 target helpers.
#include "../../native/renderer.cpp"
#include <stdlib.h>
#include "../../native/weather.h"

// Timestamp only GPU draws. Readback and query waits are offline diagnostics.
struct Timer {
    Ref<ID3D11Query> rate, stamp[4];
    bool create(ID3D11Device* device) {
        D3D11_QUERY_DESC desc={D3D11_QUERY_TIMESTAMP_DISJOINT,0};
        CHECK(device->CreateQuery(&desc,&rate.p));
        desc.Query=D3D11_QUERY_TIMESTAMP;
        for (auto& q: stamp) CHECK(device->CreateQuery(&desc,&q.p));
        return true;
    }
    bool fetch(ID3D11DeviceContext* ctx,ID3D11Query* q,void* data,UINT size) {
        HRESULT hr;
        while ((hr=ctx->GetData(q,data,size,0))==S_FALSE) Sleep(1);
        CHECK(hr);
        return true;
    }
    bool report(ID3D11DeviceContext* ctx,int camera,int trial,bool cached) {
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT clock;
        if (!fetch(ctx,rate.p,&clock,sizeof(clock))) return false;
        if (clock.Disjoint || !clock.Frequency) return true;
        UINT64 t[4];
        for (int i=0;i<4;i++) if (!fetch(ctx,stamp[i].p,t+i,sizeof(t[i]))) return false;
        double ms=1000./clock.Frequency;
        fprintf(stderr,"%d %d %d %.6f %.6f %.6f\n",camera,trial,int(cached),
                ms*(t[1]-t[0]),ms*(t[2]-t[1]),ms*(t[3]-t[2]));
        return true;
    }
};

static bool readback(ID3D11Device* device, ID3D11DeviceContext* ctx, Target& target,
                     D3D11_TEXTURE2D_DESC tex, UINT w, UINT h) {
    Ref<ID3D11Resource> result;
    target.write->GetResource(&result.p);
    tex.Width=w; tex.Height=h; tex.BindFlags=0;
    tex.Usage=D3D11_USAGE_STAGING; tex.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    Ref<ID3D11Texture2D> read;
    CHECK(device->CreateTexture2D(&tex,nullptr,&read.p));
    ctx->CopyResource(read.p,result.p);
    D3D11_MAPPED_SUBRESOURCE rgba;
    CHECK(ctx->Map(read.p,0,D3D11_MAP_READ,0,&rgba));
    for (UINT y=0;y<h;y++)
        if (fwrite((char*)rgba.pData+y*rgba.RowPitch,4,w,stdout)!=w) return false;
    ctx->Unmap(read.p,0);
    return true;
}

// Drive the native scheduler in submission order and return the last pair.
// A seek can replace a pending write. No readback occurs between strips.
static bool timeline(ID3D11Device* device,ID3D11DeviceContext* ctx,D3D11_TEXTURE2D_DESC tex,
                     int count,const uint8_t* atlas,ID3D11Buffer* constants) {
    using namespace asvc_weather;
    Target maps[4][2];
    for (int i=0;i<4;i++) {
        int h=i==Schedule::preview ? 90 : 360;
        for (auto& map: maps[i]) if (!map.create(device,2*h,h,tex.Format)) return false;
    }
    Schedule schedule;
    Schedule::Step step;
    Frame records[4]={};
    uint64_t priorSeed=0, priorVersion=0;
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    for (int i=0;i<count;i++) {
        struct Request { double ut; uint64_t seed,version; } req;
        if (fread(&req,1,sizeof(req),stdin)!=sizeof(req)) return false;
        LARGE_INTEGER start,end;
        QueryPerformanceCounter(&start);
        if (req.seed!=priorSeed || req.version!=priorVersion) schedule=Schedule{};
        priorSeed=req.seed;
        priorVersion=req.version;
        step=schedule.advance(req.ut,req.version);
        if (step.first<0) return false;
        if (step.write>=0 && !step.strip &&
            !evaluate(records[step.write],atlas,atlasBytes,step.time,req.seed)) return false;
        QueryPerformanceCounter(&end);
        double us=1e6*(end.QuadPart-start.QuadPart)/freq.QuadPart;
        fprintf(stderr,"%d %d %d %d %.9f %d %.6f\n",step.write,step.strip,step.first,
                step.second,step.blend,int(step.reset),us);
        if (step.write<0) continue;
        ctx->UpdateSubresource(constants,0,nullptr,&records[step.write],0,0);
        int h=step.write==Schedule::preview ? 90 : 360;
        D3D11_VIEWPORT viewport={0,0,float(2*h),float(h),0,1};
        D3D11_RECT rect={0,90*step.strip,2*h,90*(step.strip+1)};
        ctx->RSSetViewports(1,&viewport);
        ctx->RSSetScissorRects(1,&rect);
        auto& pair=maps[step.write];
        ID3D11RenderTargetView* outputs[]={pair[0].write.p,pair[1].write.p};
        ctx->OMSetRenderTargets(2,outputs,nullptr);
        ctx->Draw(3,0);
    }
    int indices[]={step.first,step.second};
    for (int slot: indices) {
        int h=slot==Schedule::preview ? 90 : 360;
        for (auto& map: maps[slot]) if (!readback(device,ctx,map,tex,2*h,h)) return false;
    }
    return true;
}

// Two simultaneous half-degree outputs. The atlas stays resident across seeks.
// Each record is three float4s followed by up to 24 storm frames of three float4s.
static bool synthesize(ID3D11Device* device, ID3D11DeviceContext* ctx, D3D11_TEXTURE2D_DESC tex,
                       int count, bool benchmark, int strips,const char* atlas) {
    float params[3+24*3][4];
    D3D11_BUFFER_DESC cb={};
    cb.ByteWidth=sizeof(params); cb.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
    Ref<ID3D11Buffer> frame;
    CHECK(device->CreateBuffer(&cb,nullptr,&frame.p));
    ctx->PSSetConstantBuffers(1,1,&frame.p);
    // Keep the full viewport so adjacent strips interpolate identical UVs.
    D3D11_RASTERIZER_DESC desc={};
    desc.FillMode=D3D11_FILL_SOLID; desc.CullMode=D3D11_CULL_NONE;
    desc.ScissorEnable=TRUE; desc.DepthClipEnable=TRUE;
    Ref<ID3D11RasterizerState> scissors;
    CHECK(device->CreateRasterizerState(&desc,&scissors.p));
    ctx->RSSetState(scissors.p);
    if (atlas) return timeline(device,ctx,tex,count,(const uint8_t*)atlas,frame.p);
    Target layers, wind;
    if (!layers.create(device,720,360,tex.Format) || !wind.create(device,720,360,tex.Format)) return false;
    ID3D11RenderTargetView* outputs[]={layers.write.p,wind.write.p};
    ctx->OMSetRenderTargets(2,outputs,nullptr);
    D3D11_VIEWPORT grid={0,0,720,360,0,1};
    ctx->RSSetViewports(1,&grid);
    Timer timer;
    if (benchmark && !timer.create(device)) return false;
    for (int i=0;i<count;i++) {
        if (fread(params,1,sizeof(params),stdin)!=sizeof(params)) return false;
        ctx->UpdateSubresource(frame.p,0,nullptr,params,0,0);
        for (int strip=0;strip<strips;strip++) {
            D3D11_RECT rect={0,360*strip/strips,720,360*(strip+1)/strips};
            ctx->RSSetScissorRects(1,&rect);
            if (benchmark) {
                ctx->Begin(timer.rate.p);
                ctx->End(timer.stamp[0].p);
            }
            ctx->Draw(3,0);
            if (benchmark) {
                for (int j=1;j<4;j++) ctx->End(timer.stamp[j].p);
                ctx->End(timer.rate.p);
                if (!timer.report(ctx,i,strip,false)) return false;
            }
        }
        if (!readback(device,ctx,layers,tex,720,360) || !readback(device,ctx,wind,tex,720,360)) return false;
    }
    return true;
}

static bool run(int side, const char* source, const char* noise, const char* input,
                bool software, bool band, int cameras, bool benchmark, int strips) {
    Ref<ID3D11Device> device;
    Ref<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL level;
    CHECK(D3D11CreateDevice(nullptr, software ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE,
                            nullptr,0,nullptr,0,D3D11_SDK_VERSION,&device.p,&level,&ctx.p));
    Ref<ID3DBlob> vs, ps;
    if (!compile(source,"Triangle","vs_5_0",vs) || !compile(source,"WeatherProbe","ps_5_0",ps))
        return false;
    Ref<ID3D11VertexShader> vertex;
    Ref<ID3D11PixelShader> pixel;
    CHECK(device->CreateVertexShader(vs->GetBufferPointer(),vs->GetBufferSize(),nullptr,&vertex.p));
    CHECK(device->CreatePixelShader(ps->GetBufferPointer(),ps->GetBufferSize(),nullptr,&pixel.p));
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(vertex.p,nullptr,0);
    ctx->PSSetShader(pixel.p,nullptr,0);

    Params p={};
    p.camera[3]=6371000;
    p.layer[0]=1350; p.layer[1]=6900; p.layer[2]=.36f; p.layer[3]=.0017f;
    p.style[0]=1.65f; p.options[3]=12500; p.orbit[3]=1536;

    D3D11_BUFFER_DESC cb={};
    cb.ByteWidth=sizeof(p); cb.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
    Ref<ID3D11Buffer> constants;
    CHECK(device->CreateBuffer(&cb,nullptr,&constants.p));

    ctx->PSSetConstantBuffers(0,1,&constants.p);

    D3D11_TEXTURE3D_DESC volume={};
    volume.Width=volume.Height=volume.Depth=128;
    volume.MipLevels=1; volume.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
    volume.BindFlags=D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data={noise,512,65536};
    Ref<ID3D11Texture3D> field;
    Ref<ID3D11ShaderResourceView> srv;
    CHECK(device->CreateTexture3D(&volume,&data,&field.p));
    CHECK(device->CreateShaderResourceView(field.p,nullptr,&srv.p));
    ctx->PSSetShaderResources(0,1,&srv.p);
    D3D11_SAMPLER_DESC desc={};
    desc.Filter=D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    desc.AddressU=desc.AddressV=desc.AddressW=D3D11_TEXTURE_ADDRESS_WRAP;
    desc.ComparisonFunc=D3D11_COMPARISON_NEVER;
    desc.MaxAnisotropy=1; desc.MaxLOD=FLT_MAX;
    Ref<ID3D11SamplerState> sampler;
    CHECK(device->CreateSamplerState(&desc,&sampler.p));
    ctx->PSSetSamplers(0,1,&sampler.p);

    D3D11_TEXTURE2D_DESC tex={};
    tex.Width=2*side; tex.Height=strips ? 12*side : side;
    tex.ArraySize=tex.SampleDesc.Count=tex.MipLevels=1;
    tex.Format=volume.Format; tex.BindFlags=D3D11_BIND_SHADER_RESOURCE;
    Ref<ID3D11Texture2D> maps[2];
    Ref<ID3D11ShaderResourceView> views[2];
    for (int i=0;i<2;i++) {
        data={input+i*tex.Width*tex.Height*4,tex.Width*4,0};
        CHECK(device->CreateTexture2D(&tex,&data,&maps[i].p));
        CHECK(device->CreateShaderResourceView(maps[i].p,nullptr,&views[i].p));
        ctx->PSSetShaderResources(8+i,1,&views[i].p);
    }
    if (strips) return synthesize(device.p,ctx.p,tex,cameras,benchmark,strips,strips<0 ? input : nullptr);
    Ref<ID3D11Texture2D> residual;
    Ref<ID3D11ShaderResourceView> detail;
    if (band) {
        D3D11_TEXTURE2D_DESC extra=tex;
        extra.Width*=2; extra.Height*=2;
        extra.Format=DXGI_FORMAT_R8_UNORM;
        data={input+side*side*16,extra.Width,0};
        CHECK(device->CreateTexture2D(&extra,&data,&residual.p));
        CHECK(device->CreateShaderResourceView(residual.p,nullptr,&detail.p));
        ctx->PSSetShaderResources(10,1,&detail.p);
    }
    // Compile the flight shader once for all requested cameras.
    bool local=cameras>0;
    Ref<ID3D11PixelShader> resolve,bake;
    Timer timer;
    if (benchmark && !timer.create(device.p)) return false;
    if (local) {
        Ref<ID3DBlob> psResolve,psBake;
        if (!compile(source,"LocalBake","ps_5_0",psBake)) return false;
        CHECK(device->CreatePixelShader(psBake->GetBufferPointer(),psBake->GetBufferSize(),nullptr,&bake.p));
        if (!compile(source,"LocalResolve","ps_5_0",psResolve)) return false;
        CHECK(device->CreatePixelShader(psResolve->GetBufferPointer(),psResolve->GetBufferSize(),nullptr,&resolve.p));
    }
    do {
        if (local && (fread(&p,1,sizeof(p),stdin)!=sizeof(p)
            || !(p.target[0]>=1 && p.target[0]<=4096)
            || !(p.target[1]>=1 && p.target[1]<=4096))) return false;
        Target target;
        const UINT w=local ? UINT(p.target[0]) : 1440;
        const UINT h=local ? UINT(p.target[1]) : 720;
        if (!target.create(device.p,w,h,tex.Format)) return false;
        D3D11_VIEWPORT viewport={0,0,float(w),float(h),0,1};
        Target light,guide,cache;
        if (local) {
            if (!light.create(device.p,w,h,DXGI_FORMAT_R16G16B16A16_FLOAT) ||
                !guide.create(device.p,w,h,DXGI_FORMAT_R32G32B32A32_FLOAT)) return false;
            if ((benchmark || p.orbit[2]>0) &&
                !cache.create(device.p,512,512,DXGI_FORMAT_R16G16B16A16_FLOAT)) return false;
        }
        // Alternate order within pairs. The last pair also produces images
        // for checking that filtering the weather preserves the render.
        for (int trial=0;trial<(benchmark ? 20 : 1);trial++) {
            if (benchmark) p.orbit[2]=float((trial^(trial>>1))&1);
            bool cached=local && p.orbit[2]>0;
            ctx->UpdateSubresource(constants.p,0,nullptr,&p,0,0);
            if (benchmark) {
                ctx->Begin(timer.rate.p);
                ctx->End(timer.stamp[0].p);
            }
            if (cached) {
                D3D11_VIEWPORT grid={0,0,512,512,0,1};
                ctx->RSSetViewports(1,&grid);
                ctx->OMSetRenderTargets(1,&cache.write.p,nullptr);
                ctx->PSSetShader(bake.p,nullptr,0);
                ctx->Draw(3,0);
            }
            if (benchmark) ctx->End(timer.stamp[1].p);
            ctx->RSSetViewports(1,&viewport);
            ctx->PSSetShader(pixel.p,nullptr,0);
            if (local) {
                ID3D11RenderTargetView* outputs[]={light.write.p,guide.write.p};
                ctx->OMSetRenderTargets(2,outputs,nullptr);
                if (cached) ctx->PSSetShaderResources(11,1,&cache.read.p);
                ctx->Draw(3,0);
            }
            if (benchmark) ctx->End(timer.stamp[2].p);
            ctx->OMSetRenderTargets(1,&target.write.p,nullptr);
            if (local) {
                ID3D11ShaderResourceView* inputs[]={light.read.p,guide.read.p};
                ctx->PSSetShaderResources(3,2,inputs);
                ctx->PSSetShader(resolve.p,nullptr,0);
            }
            ctx->Draw(3,0);
            if (benchmark) {
                ctx->End(timer.stamp[3].p);
                ctx->End(timer.rate.p);
                if (!timer.report(ctx.p,cameras,trial,cached)) return false;
            }
            ID3D11ShaderResourceView* empty[2]={};
            ctx->PSSetShaderResources(3,2,empty);
            ctx->PSSetShaderResources(11,1,empty);
            if (benchmark && trial<18) continue;
            if (!readback(device.p,ctx.p,target,tex,w,h)) return false;
        }
    } while (--cameras>0);
    return true;
}

// Binary pipe avoids keeping snapshots beside the executable.
#include <fcntl.h>
#include <io.h>
int main(int argc,char** argv) {
    if (argc!=5 && argc!=7) return 2;
    int side=atoi(argv[1]), length=atoi(argv[2]);
    if (side<1 || side>720 || length<1 || length>1000000) return 2;
    _setmode(_fileno(stdin),_O_BINARY);
    _setmode(_fileno(stdout),_O_BINARY);
    bool band=atoi(argv[4])!=0;
    int strips=0;
    if (argc==7 && (!strcmp(argv[5],"--climate") || !strcmp(argv[5],"--profile"))) strips=1;
    if (argc==7 && !strcmp(argv[5],"--strips")) strips=4;
    if (argc==7 && !strcmp(argv[5],"--timeline")) strips=-1;
    if (strips && (side!=120 || band)) return 2;
    size_t size=length+1+8388608+(strips ? 192 : band ? 24 : 16)*side*side;
    char* src=(char*)malloc(size);
    if (!src || fread(src,1,size,stdin)!=size || src[length]) return 2;
    char* noise=src+length+1;
    int cameras=argc==7 ? atoi(argv[6]) : 0;
    bool benchmark=argc==7 && (strips==4 || !strcmp(argv[5],"--bench") || !strcmp(argv[5],"--profile"));
    if (argc==7 && ((!strips && !benchmark && strcmp(argv[5],"--local")) || cameras<1 || cameras>64)) return 2;
    bool ok=run(side,src,noise,noise+8388608,atoi(argv[3])!=0,band,cameras,benchmark,strips);
    free(src);
    if (!ok) fprintf(stderr,"%s\n",message);
    return !ok;
}
