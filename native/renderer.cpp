// Al Sloppy Volumetric Clouds. All D3D draws run on Unity's render thread.
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stddef.h>
#include <float.h>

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

static SRWLOCK mutex = SRWLOCK_INIT;
struct Guard {
    Guard() { AcquireSRWLockExclusive(&mutex); }
    ~Guard() { ReleaseSRWLockExclusive(&mutex); }
};
static char message[4096] = "Waiting for camera";
struct Params {
    float camera[4], right[4], up[4], forward[4], sun[4], layer[4], style[4], options[4];
    float effects[4]; // shaft strength, ground reflection, tile offset XY
    float target[4]; // filled on the render thread
    float oldCamera[4], oldRight[4], oldUp[4], oldForward[4], temporal[4];
};
static float distanceSquared(const float* a,const float* b) {
    float x=a[0]-b[0], y=a[1]-b[1], z=a[2]-b[2];
    return x*x+y*y+z*z;
}
struct Target {
    Ref<ID3D11RenderTargetView> write;
    Ref<ID3D11ShaderResourceView> read;
    void clear() { write.clear(); read.clear(); }
    bool create(ID3D11Device* device, UINT w, UINT h, DXGI_FORMAT format) {
        D3D11_TEXTURE2D_DESC info = {};
        info.Width=w; info.Height=h; info.Format=format;
        info.MipLevels=info.ArraySize=info.SampleDesc.Count=1;
        info.BindFlags=D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        Ref<ID3D11Texture2D> texture;
        CHECK(device->CreateTexture2D(&info,nullptr,&texture.p));
        read.clear(); write.clear();
        CHECK(device->CreateRenderTargetView(texture.p,nullptr,&write.p));
        CHECK(device->CreateShaderResourceView(texture.p,nullptr,&read.p));
        return true;
    }
};

static bool compile(const char* src, const char* entry, const char* profile, Ref<ID3DBlob>& blob) {
    Ref<ID3DBlob> log;
    HRESULT hr=D3DCompile(src,strlen(src),"asvc.hlsl",nullptr,nullptr,entry,profile,
                          D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&blob.p,&log.p);
    if (FAILED(hr)) {
        snprintf(message,sizeof message,"%s",log.p ? (char*)log->GetBufferPointer() : "Compiler failed");
        return false;
    }
    return true;
}

struct Renderer {
    Ref<ID3D11Device> device;
    Ref<ID3D11DeviceContext> immediate, ctx;
    Ref<ID3D11Buffer> constants;
    Ref<ID3D11SamplerState> sampler;
    Ref<ID3D11ShaderResourceView> noise, depthView;
    Ref<ID3D11Texture2D> depth;
    Ref<ID3D11BlendState> blend;
    Ref<ID3D11VertexShader> vertex;
    Ref<ID3D11PixelShader> transmission, march, accumulate, resolve;
    Target sunlight, color, meta, history[2], ranges[2];
    UINT width=0, height=0, head=0, age=0, lastId=0;
    bool temporal=false;
    Params previous = {};
    D3D11_TEXTURE2D_DESC last = {};

    bool shaders(const char* src) {
        Ref<ID3DBlob> v, m, a, r, t;
        if (!compile(src,"Triangle","vs_5_0",v) || !compile(src,"March","ps_5_0",m)
            || !compile(src,"Transmission","ps_5_0",t)
            || !compile(src,"Accumulate","ps_5_0",a)
            || !compile(src,"Resolve","ps_5_0",r)) return false;
        Ref<ID3D11VertexShader> vs;
        Ref<ID3D11PixelShader> ps, ts, rs, light;
        CHECK(device->CreatePixelShader(t->GetBufferPointer(),t->GetBufferSize(),nullptr,&light.p));
        CHECK(device->CreateVertexShader(v->GetBufferPointer(),v->GetBufferSize(),nullptr,&vs.p));
        CHECK(device->CreatePixelShader(m->GetBufferPointer(),m->GetBufferSize(),nullptr,&ps.p));
        CHECK(device->CreatePixelShader(a->GetBufferPointer(),a->GetBufferSize(),nullptr,&ts.p));
        CHECK(device->CreatePixelShader(r->GetBufferPointer(),r->GetBufferSize(),nullptr,&rs.p));
        transmission.take(light); vertex.take(vs); march.take(ps); accumulate.take(ts); resolve.take(rs);
        age=0;
        return true;
    }

    bool init(ID3D11Resource* anchor, const void* bytes, const char* src) {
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
        return shaders(src);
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
        const Params& q=previous;
        float dt=p.style[2]-q.style[2];
        return p.camera[3]==q.camera[3] && distanceSquared(p.camera,q.camera)<1000*1000
            && distanceSquared(p.forward,q.forward)<.05f && distanceSquared(p.sun,q.sun)<.0001f
            && dt>-.002f && dt<.002f && p.style[0]==q.style[0] && p.style[1]==q.style[1]
            && !memcmp(p.effects,q.effects,sizeof p.effects)
            && !memcmp(p.options,q.options,sizeof p.options) && !memcmp(p.layer,q.layer,sizeof p.layer)
            && !memcmp(p.target,q.target,sizeof p.target);
    }

    bool draw(Params p, UINT id) {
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
        const bool filter=div>1 && p.forward[3]==0 && p.style[3]==0;
        if (rw!=width || rh!=height || filter!=temporal) {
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
        const float* eye=p.camera;
        float horizon=eye[0]*p.sun[0]+eye[1]*p.sun[1]+eye[2]*p.sun[2];
        float limit=eye[3]+40000*p.style[0];
        bool local=p.forward[3]==0 && (p.style[3]==0 || p.style[3]==3) && horizon>0 &&
            eye[0]*eye[0]+eye[1]*eye[1]+eye[2]*eye[2]<limit*limit;
        if (!local) p.effects[0]=p.effects[1]=0;
        // Tall storms cast onto the lower deck independently of air and surface effects.
        bool lightMap=local && (p.effects[0]>0 || p.effects[1]>0 || p.options[3]>p.layer[1]);
        p.temporal[2]=lightMap ? 1.f : 0.f;
        if (!filter || !age || id!=lastId+1 || !continues(p)) age=0;
        if (age) {
            memcpy(p.oldCamera,previous.camera,sizeof p.oldCamera);
            memcpy(p.oldRight,previous.right,sizeof p.oldRight);
            memcpy(p.oldUp,previous.up,sizeof p.oldUp);
            memcpy(p.oldForward,previous.forward,sizeof p.oldForward);
            p.temporal[0]=(float)(age>9 ? 9 : age);
            p.temporal[1]=(float)(age&255u);
        }
        ctx->UpdateSubresource(constants.p,0,nullptr,&p,0,0);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vertex.p,nullptr,0);
        ctx->PSSetConstantBuffers(0,1,&constants.p);
        ctx->PSSetSamplers(0,1,&sampler.p);
        ctx->PSSetShaderResources(0,1,&noise.p);
        ctx->PSSetShaderResources(last.SampleDesc.Count>1 ? 2 : 1,1,&depthView.p);
        if (lightMap) {
            D3D11_VIEWPORT tile={0,0,256,256,0,1};
            ctx->RSSetViewports(1,&tile);
            ctx->OMSetRenderTargets(1,&sunlight.write.p,nullptr);
            ctx->PSSetShader(transmission.p,nullptr,0);
            ctx->Draw(3,0);
        }
        D3D11_VIEWPORT viewport={0,0,(float)rw,(float)rh,0,1};
        ctx->RSSetViewports(1,&viewport);
        ID3D11RenderTargetView* targets[]={color.write.p,meta.write.p};
        ctx->OMSetRenderTargets(2,targets,nullptr);
        if (lightMap) ctx->PSSetShaderResources(7,1,&sunlight.read.p);
        ctx->PSSetShader(march.p,nullptr,0);
        ctx->Draw(3,0);
        if (filter) {
            ID3D11RenderTargetView* next[]={history[1-head].write.p,ranges[1-head].write.p};
            ctx->OMSetRenderTargets(2,next,nullptr);
            ID3D11ShaderResourceView* inputs[]={color.read.p,meta.read.p,history[head].read.p,ranges[head].read.p};
            ctx->PSSetShaderResources(3,4,inputs);
            ctx->PSSetShader(accumulate.p,nullptr,0);
            ctx->Draw(3,0);
        }
        viewport.Width=(float)w; viewport.Height=(float)h;
        ctx->RSSetViewports(1,&viewport);
        ctx->OMSetRenderTargets(1,&screen.p,nullptr);
        ctx->OMSetBlendState(blend.p,nullptr,~0u);
        ID3D11ShaderResourceView* results[]={filter ? history[1-head].read.p : color.read.p,
                                            filter ? ranges[1-head].read.p : meta.read.p};
        ctx->PSSetShaderResources(3,2,results);
        ctx->PSSetShader(resolve.p,nullptr,0);
        ctx->Draw(3,0);
        Ref<ID3D11CommandList> commands;
        CHECK(ctx->FinishCommandList(FALSE,&commands.p));
        immediate->ExecuteCommandList(commands.p,TRUE);
        if (filter) {
            previous=p;
            lastId=id;
            head=1-head;
            ++age;
        }
        snprintf(message,sizeof message,"Rendering %ux%u -> %ux%u color %d depth %d samples %u history %s",
                 rw,rh,w,h,view.Format,last.Format,last.SampleDesc.Count,
                 !filter ? "off" : age>1 ? "active" : "reset");
        return true;
    }
};

static Renderer renderer;
static Params frames[32];
static int ids[32];
static bool ready;

static void __stdcall drawEvent(int id) {
    Guard lock;
    if (ready && ids[id&31]==id) renderer.draw(frames[id&31],(UINT)id);
}
API void* Setup(ID3D11Resource* anchor, const void* bytes, const char* src) {
    Guard lock;
    if (!ready) ready=renderer.init(anchor,bytes,src);
    return ready ? (void*)drawEvent : nullptr;
}
API int Reload(const char* src) {
    Guard lock;
    return ready && renderer.shaders(src);
}
API void SubmitFrame(int id, const float* values) {
    Guard lock;
    memcpy(&frames[id&31],values,offsetof(Params,target));
    ids[id&31]=id;
}
API void Status(char* dst, int capacity) {
    Guard lock;
    snprintf(dst,capacity,"%s",message);
}
API int Validate(const char* src) {
    Ref<ID3DBlob> a,b,c,d,e;
    return compile(src,"Triangle","vs_5_0",a) && compile(src,"March","ps_5_0",b) &&
           compile(src,"Accumulate","ps_5_0",d) &&
           compile(src,"Transmission","ps_5_0",e) &&
           compile(src,"Resolve","ps_5_0",c);
}
