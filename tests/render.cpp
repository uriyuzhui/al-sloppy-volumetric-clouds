// Exercise the production render callback without Unity. Run from project root.
#include "../native/renderer.cpp"
#include <math.h>
#include <stdlib.h>

static char* readFile(const char* name) {
    FILE* f=fopen(name,"rb");
    if(!f) { perror(name); exit(1); }
    fseek(f,0,SEEK_END);
    long len=ftell(f);
    rewind(f);
    char* data=(char*)calloc(len+1,1);
    if(!data || fread(data,1,len,f)!=(size_t)len) exit(1);
    fclose(f);
    return data;
}

static bool run() {
    Ref<ID3D11Device> device;
    Ref<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL level;
    CHECK(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,0,nullptr,0,D3D11_SDK_VERSION,
                            &device.p,&level,&ctx.p));
    const int w=960,h=540;
    D3D11_TEXTURE2D_DESC info={};
    info.Width=w;info.Height=h;info.MipLevels=info.ArraySize=info.SampleDesc.Count=1;
    info.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
    info.BindFlags=D3D11_BIND_RENDER_TARGET;
    Ref<ID3D11Texture2D> color,z,read;
    Ref<ID3D11RenderTargetView> target;
    Ref<ID3D11DepthStencilView> dsv;
    CHECK(device->CreateTexture2D(&info,nullptr,&color.p));
    CHECK(device->CreateRenderTargetView(color.p,nullptr,&target.p));
    info.Usage=D3D11_USAGE_STAGING; info.BindFlags=0; info.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    CHECK(device->CreateTexture2D(&info,nullptr,&read.p));
    info.Usage=D3D11_USAGE_DEFAULT; info.CPUAccessFlags=0;
    info.Format=DXGI_FORMAT_D24_UNORM_S8_UINT; info.BindFlags=D3D11_BIND_DEPTH_STENCIL;
    CHECK(device->CreateTexture2D(&info,nullptr,&z.p));
    CHECK(device->CreateDepthStencilView(z.p,nullptr,&dsv.p));
    char* noise=readFile(".build/billow.raw");
    char* src=readFile("GameData/AlSloppyVolumetricClouds/PluginData/asvc.hlsl");
    if(!Setup(color.p,noise,src)) return false;
    free(noise);free(src);
    ctx->OMSetRenderTargets(1,&target.p,dsv.p);
    float heights[]={80,2600,7150,120000,1400000,180,80,100,11000,400000,17000000,3450,5400,5400};
    float pitch[]={.33f,.04f,-.32f,-.78f,-1.5708f,.25f,.33f,.36f,-.52f,-1.5708f,-1.5708f,-.09f,-.33f,-.33f};
    for(int i=0;i<14;i++) {
        float c=cosf(pitch[i]),s=sinf(pitch[i]);
        float sy=(i==5 || i==11)?.05f:.65f;
        Params p={{0,600000+heights[i],0,600000},{.96f,0,0,.1f},{0,.54f*c,-.54f*s,750000},
                  {0,s,c,i==4?1.f:0.f},{.6f,sy,sqrtf(.64f-sy*sy),.38f},{1550,5550,.45f,.0026f},
                  {1,80,0,0},{i==4?1.f:2.f,0,.85f,0},{}};
        if(i>=7 && i<=10) {
            Params earth={{0,6371000+heights[i],0,6371000},{.96f,0,0,i==10?1200.f:.1f},
                          {0,.54f*c,-.54f*s,i==10?6e12f:3000000.f},
                          {0,s,c,i==10?1.f:0.f},{.6f,sy,sqrtf(.64f-sy*sy),.25f},
                          {1350,6900,.36f,.0017f},{1.65f,96,0,0},{i==10?1.f:2.f,0,0,0},{}};
            p=earth;
        }
        if (i>=12) {
            p.sun[0]=i==12?.96f:-.96f; p.sun[1]=.28f; p.sun[2]=p.sun[3]=0;
            p.layer[2]=.68f;
        }
        float blue[]={.25f,.56f,.86f,1},sea[]={.09f,.22f,.31f,1},dusk[]={.61f,.38f,.42f,1};
        ctx->ClearRenderTargetView(target.p,i==5?dusk:((i>=2 && i<5) || i>=8?sea:blue));
        ctx->ClearDepthStencilView(dsv.p,D3D11_CLEAR_DEPTH,i==6?.03f:0,0);
        Submit(i,(float*)&p); drawEvent(i);
        if(strncmp(message,"Rendering",9)) return false;
        Ref<ID3D11RenderTargetView> check;
        ctx->OMGetRenderTargets(1,&check.p,nullptr);
        if(check.p!=target.p) { strcpy(message,"Leaked render state"); return false; }
        ctx->CopyResource(read.p,color.p);
        D3D11_MAPPED_SUBRESOURCE map;
        CHECK(ctx->Map(read.p,0,D3D11_MAP_READ,0,&map));
        char path[80];snprintf(path,sizeof path,".build/view%d.rgba",i);
        FILE* out=fopen(path,"wb");
        if(!out) return false;
        for(int y=0;y<h;y++) fwrite((char*)map.pData+y*map.RowPitch,4,w,out);
        fclose(out);
        ctx->Unmap(read.p,0);
    }
    return true;
}
int main() {
    bool ok=run();
    puts(message);
    return !ok;
}
