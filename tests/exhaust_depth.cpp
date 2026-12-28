// Standalone D3D11 experiment. All distances in metres; launch via exhaust_depth.py.
#define ASVC_EXHAUST_BENCH
#include <d3d11.h>
static void drawPlume(ID3D11DeviceContext*,ID3D11RenderTargetView*,ID3D11DepthStencilView*,ID3D11Buffer*,bool);
#include "../native/renderer.cpp"
#define RUN ".build/runs/exhaust-depth/"
static char* load(const char* path) {
    FILE* f=fopen(path,"rb");
    if(!f){perror(path);exit(1);}
    fseek(f,0,SEEK_END); long n=ftell(f); rewind(f);
    char* data=(char*)calloc(n+1,1);
    if(!data || fread(data,1,n,f)!=(size_t)n)exit(1);
    fclose(f); return data;
}
struct Particle { float x,y,z,size,alpha,add; };
// Record the draw on the renderer command list so the exact weather, depth,
// noise and lighting resources used by this frame stay bound.
struct Pass {
    ID3D11InputLayout* layout;
    ID3D11VertexShader* vertex;
    ID3D11PixelShader* pixel;
    ID3D11DepthStencilState* ds;
    ID3D11RasterizerState* raster;
    ID3D11Buffer* instances;
    ID3D11Query *begin,*end;
    UINT n;
    bool before;
    Target* tile;
    ID3D11VertexShader* tileVS;
    ID3D11PixelShader* bake;
    ID3D11SamplerState* point;
};
static Pass pass;
// Match the radial profile in exhaust_depth.hlsl using an actual texture.
static bool makeSprite(ID3D11Device* device,Ref<ID3D11Texture2D>& sprite) {
    UINT pixels[64][64];
    for(int y=0;y<64;y++)for(int x=0;x<64;x++){
        float a=(x-31.5f)/32.f,b=(y-31.5f)/32.f;
        float k=fmaxf(0.f,1.f-a*a-b*b);
        pixels[y][x]=0xffffff|(UINT(k*k*255+.5f)<<24);
    }
    D3D11_TEXTURE2D_DESC t={};
    t.Width=t.Height=64;t.MipLevels=t.ArraySize=t.SampleDesc.Count=1;
    t.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
    t.BindFlags=D3D11_BIND_SHADER_RESOURCE;t.Usage=D3D11_USAGE_IMMUTABLE;
    D3D11_SUBRESOURCE_DATA input={pixels,256,0};
    CHECK(device->CreateTexture2D(&t,&input,&sprite.p));
    return true;
}
static void drawPlume(ID3D11DeviceContext* ctx,ID3D11RenderTargetView* screen,
                      ID3D11DepthStencilView* dsv,ID3D11Buffer* constants,bool before) {
    if(pass.before!=before)return;
    if(!pass.n){ctx->End(pass.begin);return;}
    UINT stride=sizeof(Particle),offset=0;
    ctx->End(pass.begin);
    ctx->OMSetRenderTargets(1,&screen,dsv);
    ctx->OMSetDepthStencilState(pass.ds,0);
    ctx->RSSetState(pass.raster);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ctx->IASetInputLayout(pass.layout);
    ctx->IASetVertexBuffers(0,1,&pass.instances,&stride,&offset);
    ctx->VSSetShader(pass.vertex,nullptr,0);
    ctx->VSSetConstantBuffers(0,1,&constants);
    if(pass.tile){
        D3D11_VIEWPORT small={0,0,256,256,0,1},full={0,0,2560,1440,0,1};
        if(pass.point)small.Width=small.Height=64;
        ctx->RSSetViewports(1,&small);
        ctx->OMSetRenderTargets(1,&pass.tile->write.p,nullptr);
        ctx->OMSetBlendState(nullptr,nullptr,~0u);
        ctx->VSSetShader(pass.tileVS,nullptr,0);
        ctx->PSSetShader(pass.bake,nullptr,0);
        ctx->DrawInstanced(4,pass.n,0,0);
        ctx->RSSetViewports(1,&full);
        ctx->OMSetRenderTargets(1,&screen,dsv);
        ctx->OMSetBlendState(renderer.blend.p,nullptr,~0u);
        ctx->VSSetShader(pass.vertex,nullptr,0);
        ctx->PSSetShaderResources(30,1,&pass.tile->read.p);
        if(pass.point)ctx->PSSetSamplers(0,1,&pass.point);
    }
    ctx->PSSetShader(pass.pixel,nullptr,0);
    ctx->DrawInstanced(4,pass.n,0,0);
    if(before) {
        ctx->OMSetRenderTargets(1,&screen,nullptr);
        ctx->OMSetDepthStencilState(nullptr,0);
        ctx->RSSetState(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetInputLayout(nullptr);
        ctx->VSSetShader(renderer.vertex.p,nullptr,0);
    }
    ctx->End(pass.end);
}
static bool run(int aa,int count,bool live) {
    constexpr UINT w=2560,h=1440;
    Ref<ID3D11Device> device;
    Ref<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL level;
    CHECK(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,0,nullptr,0,D3D11_SDK_VERSION,&device.p,&level,&ctx.p));
    D3D11_TEXTURE2D_DESC t={};
    t.Width=w;t.Height=h;t.ArraySize=t.MipLevels=1;t.SampleDesc.Count=aa;
    t.Format=DXGI_FORMAT_R8G8B8A8_UNORM;t.BindFlags=D3D11_BIND_RENDER_TARGET;
    Ref<ID3D11Texture2D> color,z,resolved,read;
    Ref<ID3D11RenderTargetView> target;
    Ref<ID3D11DepthStencilView> dsv;
    CHECK(device->CreateTexture2D(&t,nullptr,&color.p));
    CHECK(device->CreateRenderTargetView(color.p,nullptr,&target.p));
    t.Format=DXGI_FORMAT_D24_UNORM_S8_UINT;t.BindFlags=D3D11_BIND_DEPTH_STENCIL;
    CHECK(device->CreateTexture2D(&t,nullptr,&z.p));
    CHECK(device->CreateDepthStencilView(z.p,nullptr,&dsv.p));
    t.Format=DXGI_FORMAT_R8G8B8A8_UNORM;t.BindFlags=0;t.SampleDesc.Count=1;
    CHECK(device->CreateTexture2D(&t,nullptr,&resolved.p));
    t.Usage=D3D11_USAGE_STAGING;t.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    CHECK(device->CreateTexture2D(&t,nullptr,&read.p));
    SetShaderCache(".build/shader_cache");
    char* noise=load(".build/billow.raw");
    char* src=load(RUN "earth.hlsl");
    if(!SetupEarthFile(color.p,noise,src,"dist/GameData/AlSloppyVolumetricClouds/PluginData/Weather/era5_1962_1963.asvr")) return false;
    free(noise);free(src);
    char* shader=load(RUN "particle.hlsl");
    Ref<ID3D11VertexShader> vertex;
    Ref<ID3D11PixelShader> passes[2];
    Ref<ID3D11InputLayout> layout;
    Ref<ID3DBlob> code;
    if(!compile(shader,"PlumeVS","vs_5_0",code,true)) return false;
    CHECK(device->CreateVertexShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,&vertex.p));
    D3D11_INPUT_ELEMENT_DESC elements[]={
        {"POSITION",0,DXGI_FORMAT_R32G32B32A32_FLOAT,0,0,D3D11_INPUT_PER_INSTANCE_DATA,1},
        {"TEXCOORD",0,DXGI_FORMAT_R32G32_FLOAT,0,16,D3D11_INPUT_PER_INSTANCE_DATA,1}};
    CHECK(device->CreateInputLayout(elements,2,code->GetBufferPointer(),code->GetBufferSize(),&layout.p));
    for(int j=0;j<(live?1:2);j++){
        code.clear();
        if(!compile(shader,j?"DepthPlume":"PlainPlume","ps_5_0",code,true))return false;
        CHECK(device->CreatePixelShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,&passes[j].p));
    }
    free(shader);
    Ref<ID3D11SamplerState> point;
    D3D11_SAMPLER_DESC sample={};
    sample.Filter=D3D11_FILTER_MIN_MAG_MIP_POINT;
    sample.AddressU=sample.AddressV=sample.AddressW=D3D11_TEXTURE_ADDRESS_CLAMP;
    sample.ComparisonFunc=D3D11_COMPARISON_NEVER;
    sample.MaxAnisotropy=1;
    CHECK(device->CreateSamplerState(&sample,&point.p));
    Target tile,centers;
    if(!centers.create(device.p,64,64,DXGI_FORMAT_R16G16B16A16_FLOAT))return false;
    if(!tile.create(device.p,256,256,DXGI_FORMAT_R16G16B16A16_FLOAT))return false;
    Ref<ID3D11VertexShader> tileVS,cachedVS;
    Ref<ID3D11PixelShader> bake,cached;
    Ref<ID3D11Texture2D> sprite;
    if(live && !makeSprite(device.p,sprite))return false;
    shader=live?nullptr:load(RUN "tile.hlsl");
    for(int j=0;!live && j<2;j++) {
        code.clear();
        if(!compile(shader,j?"TileVS":"CachedVS","vs_5_0",code,true)) return false;
        CHECK(device->CreateVertexShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,j?&tileVS.p:&cachedVS.p));
        code.clear();
        if(!compile(shader,j?"BakeTile":"CachedPlume","ps_5_0",code,true))return false;
        CHECK(device->CreatePixelShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,j?&bake.p:&cached.p));
    }
    free(shader);
    Ref<ID3D11DepthStencilState> ds;
    D3D11_DEPTH_STENCIL_DESC dd={};dd.DepthEnable=true;dd.DepthFunc=D3D11_COMPARISON_GREATER_EQUAL;
    CHECK(device->CreateDepthStencilState(&dd,&ds.p));
    Ref<ID3D11RasterizerState> raster;
    D3D11_RASTERIZER_DESC rd={};rd.FillMode=D3D11_FILL_SOLID;rd.CullMode=D3D11_CULL_NONE;
    rd.MultisampleEnable=aa>1;rd.DepthClipEnable=true;
    CHECK(device->CreateRasterizerState(&rd,&raster.p));
    Ref<ID3D11Query> clock,stamp[4];
    D3D11_QUERY_DESC q={D3D11_QUERY_TIMESTAMP_DISJOINT,0};
    CHECK(device->CreateQuery(&q,&clock.p));
    q.Query=D3D11_QUERY_TIMESTAMP;
    for(auto& s:stamp) CHECK(device->CreateQuery(&q,&s.p));
    char path[256];
    snprintf(path,sizeof path,RUN "%stiming-%d.csv",live?"stock-":"",aa);
    FILE* csv=fopen(path,"w");
    if(!csv)return false;
    fprintf(csv,"case,aa,trial,mode,cloud_ms,fx_ms,total_ms\n");
    int id=0;
    for(int sc=0;sc<8;sc++){
        snprintf(path,sizeof path,RUN "scene-%d.bin",sc);
        FILE* file=fopen(path,"rb"); if(!file)return false;
        float pitch,height,coverage;
        UINT n;
        if(fread(&pitch,4,1,file)!=1 || fread(&height,4,1,file)!=1 ||
           fread(&coverage,4,1,file)!=1 || fread(&n,4,1,file)!=1 || !n || n>4096)return false;
        auto data=(Particle*)malloc(n*sizeof(Particle));
        if(fread(data,sizeof(Particle),n,file)!=n)return false;
        fclose(file);
        static Renderer::StockBatch::Particle fx[4096];
        if(live)for(UINT j=0;j<n;j++){
            auto& a=data[j];
            fx[j]={{a.x,a.y,a.z,a.size},{a.add?1.f:.77f,a.add?.68f:.75f,a.add?.32f:.72f,a.alpha},{1,0,1,a.add}};
        }
        D3D11_BUFFER_DESC bd={};bd.ByteWidth=n*sizeof(Particle);bd.Usage=D3D11_USAGE_IMMUTABLE;bd.BindFlags=D3D11_BIND_VERTEX_BUFFER;
        D3D11_SUBRESOURCE_DATA init={data,0,0};
        Ref<ID3D11Buffer> instances;
        CHECK(device->CreateBuffer(&bd,&init,&instances.p));free(data);
        // Same geographic basis as the replay_atlas mixed flight fixture.
        float lat=-28.5f*.017453293f,lon=9.5f*.017453293f;
        float cl=cosf(lat),sl=sinf(lat),co=cosf(lon),so=sinf(lon);
        float axes[]={cl*co,-sl*co,-so,2700,sl,cl,0,5550,cl*so,-sl*so,co,9150};
        float c=cosf(pitch),s=sinf(pitch),sy=.5f,cy=-.8660254f;
        float x=1.0264f,y=.57735f;
        Params p={{600000+height,0,0,600000},{0,-sy*x,cy*x,.1f},{c*y,-s*cy*y,-s*sy*y,750000},
                  {s,c*cy,c*sy,0},{.58f,.48f,.66f,.5f},{1550,5550,coverage,.0026f},
                  {1,32,0,0},{2,0,.85f,8950},{.8f,.65f,8,.03f}};
        const float sky[]={.19f,.37f,.63f,1};
        id+=10;
        for(int k=sc==0?-112:-32;k<(live?2:4)*count;k++){
            // Balanced Latin square: rotate each method across the four
            // history phases and distribute the preceding draw equally.
            static const int orders[]={0,1,3,2, 1,2,0,3, 2,3,1,0, 3,0,2,1};
            int mode=orders[(k+112)%16];
            if(live)mode%=2;
            ctx->ClearRenderTargetView(target.p,sky);
            ctx->ClearDepthStencilView(dsv.p,D3D11_CLEAR_DEPTH,0,0);
            ctx->OMSetRenderTargets(1,&target.p,dsv.p);
            pass={layout.p,mode>=2?cachedVS.p:vertex.p,mode>=2?cached.p:passes[mode].p,ds.p,raster.p,instances.p,stamp[1].p,stamp[2].p,n,
                  !mode && (sc==2 || sc==3 || sc>=6),mode==2?&tile:mode==3?&centers:nullptr,tileVS.p,bake.p,mode==3?point.p:nullptr};
            SubmitEarth(++id,(float*)&p,0,73129,17,axes);
            if(live && mode) {
                pass.n=0;
                if(!SubmitStockParticles(id,fx,n,sprite.p,sprite.p))return false;
            }
            ctx->Begin(clock.p);ctx->End(stamp[0].p);
            drawEvent(id);
            if(live && mode)ctx->End(stamp[2].p);
            ctx->End(stamp[3].p);ctx->End(clock.p);
            if(!strstr(message,"era5-replay"))return false;
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT freq;
            HRESULT hr;
            while((hr=ctx->GetData(clock.p,&freq,sizeof freq,0))==S_FALSE)Sleep(0);
            if(hr!=S_OK || freq.Disjoint)return false;
            UINT64 ts[4];
            for(int j=0;j<4;j++)if(ctx->GetData(stamp[j].p,&ts[j],8,0)!=S_OK)return false;
            if(k>=0)fprintf(csv,"%d,%d,%d,%d,%.6f,%.6f,%.6f\n",sc,aa,k/(live?2:4),mode,
                1000.*((ts[3]-ts[0])-(ts[2]-ts[1]))/freq.Frequency,1000.*(ts[2]-ts[1])/freq.Frequency,1000.*(ts[3]-ts[0])/freq.Frequency);
            // Do readbacks during warm-up, outside the timed trials.
            if(k>=-16 && k< -12){
                if(aa>1)ctx->ResolveSubresource(resolved.p,0,color.p,0,DXGI_FORMAT_R8G8B8A8_UNORM);
                ctx->CopyResource(read.p,aa>1?resolved.p:color.p);
                D3D11_MAPPED_SUBRESOURCE map;
                CHECK(ctx->Map(read.p,0,D3D11_MAP_READ,0,&map));
                snprintf(path,sizeof path,RUN "%sview-%d-%d-%d.rgba",live?"stock-":"",aa,sc,mode);
                FILE* out=fopen(path,"wb"); if(!out)return false;
                for(UINT y=0;y<h;y++)fwrite((char*)map.pData+y*map.RowPitch,4,w,out);
                fclose(out);ctx->Unmap(read.p,0);
            }
            ctx->ClearState();
        }
        fflush(csv);printf("case %d, %u particles: %s\n",sc,n,message);fflush(stdout);
    }
    fclose(csv);return true;
}
int main(int argc,char** argv){
    if(argc<3 || !run(atoi(argv[1]),atoi(argv[2]),argc==4 && !strcmp(argv[3],"--stock"))){puts(message);return 1;}
    return 0;
}
