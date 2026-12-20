// Exercise the opt-in RSS path through the same callback KSP uses.
#include "../native/renderer.cpp"

#define PLUGIN "dist/earth-preview/GameData/AlSloppyVolumetricClouds/PluginData/"
#define EXPECT(test) do { if (!(test)) { fprintf(stderr,"Earth check failed at %d: %s\n",__LINE__,#test); return false; } } while(0)

static char* load(const char* path,long expected=0) {
    FILE* f=fopen(path,"rb");
    if (!f) { perror(path); exit(1); }
    fseek(f,0,SEEK_END);
    long n=ftell(f);
    if (expected && n!=expected) exit(1);
    rewind(f);
    char* data=(char*)calloc(n+1,1);
    if (!data || fread(data,1,n,f)!=size_t(n)) exit(1);
    fclose(f);
    return data;
}

static bool run(bool full,bool bench,bool rss,bool matrix) {
    const int w=bench?3840:full?1920:640,h=w*9/16;
    Ref<ID3D11Device> device;
    Ref<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL level;
    CHECK(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,0,nullptr,0,D3D11_SDK_VERSION,
                            &device.p,&level,&ctx.p));
    D3D11_TEXTURE2D_DESC desc={};
    desc.Width=w; desc.Height=h;
    desc.MipLevels=desc.ArraySize=desc.SampleDesc.Count=1;
    desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.BindFlags=D3D11_BIND_RENDER_TARGET;
    Ref<ID3D11Texture2D> screen,depth,read;
    Ref<ID3D11RenderTargetView> rtv;
    Ref<ID3D11DepthStencilView> dsv;
    CHECK(device->CreateTexture2D(&desc,nullptr,&screen.p));
    CHECK(device->CreateRenderTargetView(screen.p,nullptr,&rtv.p));
    desc.BindFlags=0; desc.Usage=D3D11_USAGE_STAGING; desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    CHECK(device->CreateTexture2D(&desc,nullptr,&read.p));
    desc.Format=DXGI_FORMAT_D24_UNORM_S8_UINT;
    desc.BindFlags=D3D11_BIND_DEPTH_STENCIL; desc.Usage=D3D11_USAGE_DEFAULT; desc.CPUAccessFlags=0;
    CHECK(device->CreateTexture2D(&desc,nullptr,&depth.p));
    CHECK(device->CreateDepthStencilView(depth.p,nullptr,&dsv.p));
    char* source=nullptr;
    if (rss) {
        char* noise=load(".build/billow.raw",128*128*128*4);
        source=load("GameData/AlSloppyVolumetricClouds/PluginData/asvc.hlsl");
        EXPECT(Setup(screen.p,noise,source));
        free(noise);
        if (matrix) {
            free(source);
            const UINT sizes[][2]={{853,479},{1280,720},{1920,1080},{2560,1440},{3840,2160}};
            int id=0;
            for(auto& size:sizes) {
                Target output;
                EXPECT(output.create(device.p,size[0],size[1],DXGI_FORMAT_R8G8B8A8_UNORM));
                desc.Width=size[0]; desc.Height=size[1];
                Ref<ID3D11Texture2D> z;
                Ref<ID3D11DepthStencilView> view;
                CHECK(device->CreateTexture2D(&desc,nullptr,&z.p));
                CHECK(device->CreateDepthStencilView(z.p,nullptr,&view.p));
                ctx->OMSetRenderTargets(1,&output.write.p,view.p);
                ctx->ClearDepthStencilView(view.p,D3D11_CLEAR_DEPTH,0,0);
                for(UINT d=1; d<=4; ++d) {
                    Params p={{609700,0,0,600000},{0,0,.96f,.1f},{.54f,0,0,3000000},
                        {0,1,0,0},{.8f,.48f,.36f,.25f},{1550,5550,.7f,.0026f},
                        {1,80,0,0},{float(d),0,.85f,8950},{.8f,.65f}};
                    auto framesFor=[&](int n) {
                        while(n--) {
                            SubmitFrame(++id,(float*)&p);
                            drawEvent(id);
                            EXPECT(!strncmp(message,"Rendering",9));
                        }
                        return true;
                    };
                    EXPECT(framesFor(1) && renderer.age==1 && !renderer.previous.orbit[2]);
                    EXPECT(renderer.width==(size[0]+d-1)/d && renderer.height==(size[1]+d-1)/d);
                    EXPECT(framesFor(2) && renderer.previous.orbit[2]==2);
                    EXPECT(framesFor(4) && renderer.previous.orbit[2]==3);
                    const bool large=renderer.width>=1280 && renderer.height>=720;
                    EXPECT(framesFor(6) && renderer.previous.orbit[2]==(large ? 4 : 3));
                    p.camera[0]+=25;
                    EXPECT(framesFor(1) && renderer.previous.orbit[2]==3);
                    p.options[0]*=-1;
                    EXPECT(framesFor(13) && strstr(message,"history paused"));
                    printf("divisor %u: %s\n",d,message); fflush(stdout);
                    p.camera[0]+=200;
                    EXPECT(framesFor(1) && !strstr(message,"history paused") && !renderer.previous.orbit[2]);
                }
            }
            return true;
        }
    } else {
        char* noise=load(PLUGIN "billow.raw",128*128*128*4);
        char* shader=load(PLUGIN "asvc.hlsl");
        char* generator=load(PLUGIN "synoptic.hlsl");
        auto* atlas=(uint8_t*)load(PLUGIN "earth.bin",asvc_weather::atlasBytes);
        size_t length=strlen(shader)+strlen(generator)+64;
        source=(char*)malloc(length);
        snprintf(source,length,"#define ASVC_EARTH 1\n%s\n%s",shader,generator);
        if (!bench) EXPECT(Setup(screen.p,noise,shader));
        EXPECT(!SetupEarth(screen.p,noise,source,atlas,8));
        EXPECT(!SetupEarth(screen.p,noise,"invalid",atlas,asvc_weather::atlasBytes));
        EXPECT(!renderer.earth);
        EXPECT(SetupEarth(screen.p,noise,source,atlas,asvc_weather::atlasBytes));
        free(noise); free(shader); free(generator); free(atlas);
    }
    ctx->OMSetRenderTargets(1,&rtv.p,dsv.p);
    const float bg[]={.025f,.075f,.14f,1.f};
    const float axes[]={1,0,0,0,0,1,0,0,0,0,1,0};
    int id=0;
    uint64_t seed=73129;
    double ut=250*86400.+15;
    uint64_t hash=0;
    bool paused=false;
    int testDiv=0;
    Target emission;
    uint8_t* referenceRed=nullptr;
    bool withPlume=false;
    auto draw=[&](float height,bool scaled,int count,const char* name,bool climate=true,
                  const float* basis=nullptr,float z=0.f,float climb=0.f,int twilight=0) -> bool {
        Params p={{6371000+height,0,0,6371000},{0,0,.96f,scaled?1200.f:.1f},{0,.54f,0,scaled?6e12f:3000000.f},
            {-1,0,0,scaled?1.f:0.f},{.8f,.48f,.36f,.25f},{1350,6900,.36f,.0017f},
            {1.65f,96,0,0},{scaled||full?1.f:2.f,0,0,12500},{.45f,.65f}};
        if (rss) {
            climate=false;
            // Force a cloudy flight location independent of the
            // seasonal test's geographic axes and local time.
            if (!scaled) p.layer[2]=.85f;
            if (paused) p.options[0]=-p.options[0];
        }
        bool shadowTest = name && !strncmp(name,"shadow-",7);
        const float sand[]={.64f,.52f,.39f,1.f};
        if (shadowTest) {
            p.sun[0]=.18f; p.sun[1]=0; p.sun[2]=.9836666f;
            if (!strcmp(name,"shadow-off")) p.sun[3]=0;
        }
        if (twilight) {
            p.sun[0]=.025f;
            p.sun[1]=0;
            p.sun[2]=twilight*.99968745f;
        }
        if (bench && height<1000 && height!=250) {
            // Sky from the pad, tilted up 30 degrees.
            p.forward[0]=.5f; p.forward[1]=.8660254f;
            p.up[0]=.4676537f; p.up[1]=-.27f;
        }
        if (bench && height==250) {
            p.forward[0]=0; p.forward[1]=1;
            p.up[0]=.54f; p.up[1]=0;
        }
        if (emission.write.p) {
            p.layer[2]=.85f;
            if (testDiv) p.options[0]=paused ? -testDiv : testDiv;
        }
        if (climb || paused || emission.write.p || (name && !strcmp(name,"oblique"))) {
            // Tangent view during ascent, with the horizon near mid-frame.
            p.forward[0]=-.14f; p.forward[1]=.99015f;
            p.up[0]=.53468f; p.up[1]=.0756f;
        }
        for (int k=0;k<count;k++) {
            p.camera[0]=6371000+height+climb*k;
            if (climb) ut+=.04;
            if (rss) p.style[2]=float(fmod(ut,21600.)*(6.28318530718/21600.));
            const float lit[]={bg[0]+.125f,bg[1],bg[2],1};
            ctx->ClearRenderTargetView(rtv.p,withPlume?lit:shadowTest?sand:bg);
            ctx->ClearDepthStencilView(dsv.p,D3D11_CLEAR_DEPTH,z,0);
            ++id;
            if (climate) SubmitEarth(id,(float*)&p,ut,seed,17,basis?basis:axes);
            else SubmitFrame(id,(float*)&p);
            if (withPlume) {
                const float red[]={.125f,0,0,0};
                ctx->OMSetRenderTargets(1,&emission.write.p,dsv.p);
                ctx->ClearRenderTargetView(emission.write.p,red);
                Ref<ID3D11Resource> texture;
                emission.write->GetResource(&texture.p);
                EXPECT(SubmitExhaust(id,(ID3D11Texture2D*)texture.p));
                ctx->OMSetRenderTargets(1,&rtv.p,dsv.p);
            }
            drawEvent(id);
            EXPECT(bool(strstr(message," plume"))==withPlume);
            EXPECT(!strncmp(message,"Rendering",9));
            EXPECT(renderer.usingEarth==climate);
        }
        if (!name) return true;
        Ref<ID3D11RenderTargetView> after;
        ctx->OMGetRenderTargets(1,&after.p,nullptr);
        EXPECT(after.p==rtv.p);
        ctx->CopyResource(read.p,screen.p);
        D3D11_MAPPED_SUBRESOURCE pixels;
        CHECK(ctx->Map(read.p,0,D3D11_MAP_READ,0,&pixels));
        char path[128];
        snprintf(path,sizeof path,".build/%s-%s.rgba",rss?"rss":"earth",name);
        FILE* f=fopen(path,"wb");
        EXPECT(f);
        hash=14695981039346656037ULL;
        int changed=0;
        for (int y=0;y<h;y++) {
            auto* row=(uint8_t*)pixels.pData+y*pixels.RowPitch;
            EXPECT(fwrite(row,4,w,f)==w);
            for (int x=0;x<w;x++) {
                if (referenceRed) {
                    auto& base=referenceRed[y*w+x];
                    if (!withPlume) base=row[4*x];
                    else EXPECT(abs(int(row[4*x])-(base>223 ? 255 : int(base)+32))<=2);
                }
                hash=(hash^row[4*x])*1099511628211ULL;
                EXPECT(row[4*x+3]==255);
                changed+=abs(int(row[4*x])-6)>2;
            }
        }
        fclose(f);
        ctx->Unmap(read.p,0);
        printf("%s: %d changed pixels, %s\n",name,changed,message);
        EXPECT(z ? !changed : changed>100);
        return true;
    };

    if (bench) {
        // Measure GPU work only. Never issue synchronous queries in the plugin.
        const float cape[]={.1426f,-.0776f,.9867f,0,.478f,.8783f,0,0,-.8666f,.4717f,.1623f,0};
        ut=420540;
        const char* scenes[]={"map","pad","horizon","deck","inside","breakout","overcast","ascent"};
        for (auto scene : scenes) {
            const bool map=scene[0]=='m';
            float climb=scene[0]=='a'?20.f:scene[0]=='i'?5.f:scene[0]=='b'||scene[0]=='o'?14.f:0.f;
            float height=map?3700000:scene[0]=='p'?15:scene[0]=='h'?250:scene[0]=='i'?1500:scene[0]=='b'?3150:scene[0]=='o'?7550:climb?180000:12000;
            auto batch=[&](int count,const char* name=nullptr) {
                bool ok=draw(height,map,count,name,true,cape,0,climb);
                height+=climb*count;
                return ok;
            };
            if (rss && map) height=8300000;
            EXPECT(batch(map||climb?34:10));
            Ref<ID3D11Query> disjoint,begin,end;
            D3D11_QUERY_DESC q={D3D11_QUERY_TIMESTAMP_DISJOINT,0};
            CHECK(device->CreateQuery(&q,&disjoint.p));
            q.Query=D3D11_QUERY_TIMESTAMP;
            CHECK(device->CreateQuery(&q,&begin.p));
            CHECK(device->CreateQuery(&q,&end.p));
            auto timeBatch=[&](const char* label) -> bool {
                ctx->Begin(disjoint.p);
                ctx->End(begin.p);
                EXPECT(batch(10));
                ctx->End(end.p);
                ctx->End(disjoint.p);
                auto wait=[&](ID3D11Query* query,void* dest,UINT size) {
                    HRESULT hr;
                    while ((hr=ctx->GetData(query,dest,size,0))==S_FALSE) Sleep(1);
                    return hr==S_OK;
                };
                D3D11_QUERY_DATA_TIMESTAMP_DISJOINT freq;
                UINT64 a,b;
                EXPECT(wait(disjoint.p,&freq,sizeof freq) && !freq.Disjoint);
                EXPECT(wait(begin.p,&a,sizeof a) && wait(end.p,&b,sizeof b));
                printf("%s %.3f ms/frame\n",label,100.*(b-a)/freq.Frequency);
                return true;
            };
            for (int n=0;n<3;n++) EXPECT(timeBatch(scene));
            EXPECT(batch(1,scene));
            if (rss && map) {
                EXPECT(draw(17000000,true,1,"distant"));
                EXPECT(draw(400000,true,1,"zoom"));
            } else if (map) {
                EXPECT(draw(11000000,true,1,"disk",true,cape));
                EXPECT(draw(400000,true,1,"zoom",true,cape));
                EXPECT(draw(400000,true,1,"oblique",true,cape));
                EXPECT(draw(400000,true,1,"shadow-off",true,cape));
                EXPECT(draw(400000,true,1,"shadow-on",true,cape));
                EXPECT(draw(750000,true,1,"dawn",true,cape,0,0,1));
                EXPECT(draw(750000,true,1,"dusk",true,cape,0,0,-1));
            }
            if (!map && height<60000) EXPECT(renderer.previous.orbit[2]==(climb<8 ? 4 : 3));
            if (climb && height>=60000) EXPECT(strstr(message,"mode transition") && renderer.previous.orbit[2]==2);
            if (rss && !strcmp(scene,"overcast")) {
                climb=0;
                paused=true;
                EXPECT(batch(15));
                EXPECT(strstr(message,"history paused"));
                UINT age=renderer.age;
                for (int n=0;n<3;n++) EXPECT(timeBatch("paused"));
                EXPECT(batch(1,"paused"));
                uint64_t settled=hash;
                EXPECT(batch(1,"repeat") && hash==settled && renderer.age==age);
                // Even when paused, scene depth and camera changes matter.
                EXPECT(draw(height,false,1,"occluded",false,nullptr,.01f,climb));
                EXPECT(strstr(message,"history paused"));
                height+=100;
                EXPECT(batch(1) && !strstr(message,"history paused"));
                EXPECT(batch(15) && strstr(message,"history paused"));
                paused=false;
                EXPECT(batch(1) && !strstr(message,"history paused"));
            }
            fflush(stdout);
        }
        free(source);
        return true;
    }
    EXPECT(draw(17000000,true,1,"preview"));
    EXPECT(renderer.coarse);
    EXPECT(draw(17000000,true,32,"globe"));
    uint64_t globe=hash;
    EXPECT(!renderer.coarse && renderer.readyStrips[0]==12 && renderer.readyStrips[1]==12);
    EXPECT(renderer.earth->schedule.ready(250*1440+1));
    EXPECT(renderer.earth->detailReady);
    ut+=30;
    EXPECT(draw(17000000,true,1,"blend") && hash!=globe);
    ut+=16;
    EXPECT(draw(17000000,true,1,"minute"));
    EXPECT(renderer.readyStrips[1]==12 && renderer.readyStrips[0]==1);
    ut-=16;
    ut-=30;
    EXPECT(draw(17000000,true,28,nullptr));
    EXPECT(draw(400000,true,1,"orbit"));
    EXPECT(draw(400000,false,1,"local-orbit"));
    EXPECT(draw(184000,false,1,"handoff"));
    EXPECT(strstr(message,"mode transition"));
    EXPECT(renderer.previous.orbit[2]==0);
    EXPECT(draw(184020,false,5,"climbing",true,nullptr,0,20));
    EXPECT(renderer.previous.orbit[2]==(2));
    EXPECT(draw(184300,false,1,nullptr));
    EXPECT(renderer.previous.orbit[2]==0);
    EXPECT(draw(12000,false,7,"flight"));
    EXPECT(renderer.age==(7));
    EXPECT(renderer.previous.orbit[2]==3);
    EXPECT(draw(12000,false,1,"occluded",true,nullptr,.1f));
    EXPECT(draw(12000,false,1,"uncovered"));
    // Replay the same cloud history with and without a one-frame
    // foreground occluder. The first uncovered frame must be identical.
    if (!full) {
        ++id;
        EXPECT(draw(12000,false,8,nullptr));
        EXPECT(draw(12000,false,1,"reference-clear"));
        uint64_t reference=hash;
        ++id;
        EXPECT(draw(12000,false,7,nullptr));
        EXPECT(draw(12000,false,1,"foreground",true,nullptr,.01f));
        EXPECT(draw(12000,false,1,"after-foreground") && hash==reference);
    }
    EXPECT(draw(12015,false,1,"moving"));
    EXPECT(draw(12165,false,1,"rapid"));
    if (!full) EXPECT(renderer.previous.orbit[2]==0);
    ut+=12345678;
    EXPECT(draw(12000,false,1,nullptr));
    EXPECT(renderer.coarse && renderer.age==(1));
    ut=250*86400.+15;
    EXPECT(draw(17000000,true,33,"return") && hash==globe);
    EXPECT(!Reload("invalid"));
    EXPECT(draw(17000000,true,1,"retained") && hash==globe);
    const float rotated[]={0,0,1,0,0,1,0,0,-1,0,0,0};
    EXPECT(draw(17000000,true,1,"rotated",true,rotated) && hash!=globe);
    ++seed;
    EXPECT(draw(17000000,true,1,"seed"));
    EXPECT(renderer.coarse);
    EXPECT(draw(17000000,true,1,"fallback",false));
    EXPECT(!renderer.earth->schedule.initialized);
    if (!full) {
        // Compare a constant additive input in empty and cloud-covered
        // pixels. Reuse identical weather and start each run cold.
        EXPECT(emission.create(device.p,w,h,DXGI_FORMAT_R16G16B16A16_FLOAT));
        referenceRed=(uint8_t*)malloc(w*h);
        EXPECT(referenceRed);
        ++id;
        EXPECT(draw(12000,false,1,"no-exhaust",false));
        int sky=0, cloudy=0;
        for (int i=0;i<w*h;i++) {
            sky+=referenceRed[i]==6;
            cloudy+=referenceRed[i]>85;
        }
        EXPECT(sky>100 && cloudy>100);
        uint64_t baseline=hash;
        withPlume=true;
        ++id;
        EXPECT(draw(12000,false,1,"exhaust",false));
        free(referenceRed);
        referenceRed=nullptr;
        withPlume=false;
        ++id;
        EXPECT(draw(12000,false,1,"engine-off",false) && hash==baseline);
        EXPECT(SubmitExhaust(0,nullptr) && !renderer.plume.view.p);
        for (int divisor=1;divisor<=4;divisor++) {
            testDiv=divisor;
            EXPECT(draw(12000,false,1,nullptr,false));
            EXPECT(renderer.width==UINT((w+divisor-1)/divisor) && renderer.age==1);
            EXPECT(draw(12000,false,2,nullptr,false) && renderer.previous.orbit[2]==2);
            EXPECT(draw(12000,false,5,nullptr,false) && renderer.previous.orbit[2]==3);
            paused=true;
            EXPECT(draw(12000,false,14,"still",false) && strstr(message,"history paused"));
            baseline=hash;
            EXPECT(draw(12000,false,1,"reuse",false) && hash==baseline);
            EXPECT(draw(12020,false,1,nullptr,false) && !strstr(message,"history paused"));
            paused=false;
            EXPECT(draw(12300,false,1,nullptr,false) && renderer.previous.orbit[2]==0);
        }
    }
    free(source);
    return true;
}
int main(int argc,char** argv) {
    bool matrix=argc==2 && !strcmp(argv[1],"--divisors");
    bool rss=argc==2 && !strcmp(argv[1],"--rss-bench");
    if (!run(argc==2 && !strcmp(argv[1],"--full"),rss || (argc==2 && !strcmp(argv[1],"--bench")),rss||matrix,matrix)) {
        fprintf(stderr,"%s\n",message); return 1;
    }
    puts("Earth renderer checks passed");
    return 0;
}
