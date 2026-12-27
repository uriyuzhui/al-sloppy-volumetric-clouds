// Exercise the production render callback without Unity. Run from project root.
#define ASVC_PROFILE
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

// Place the camera at the equator facing south. Rotate the entire local
// frame including sunlight to keep the viewing geometry comparable.
static void equator(Params& p, float longitude, float south=0) {
    float* axes[]={p.camera,p.right,p.up,p.forward,p.sun};
    for(float* v : axes) {
        float x=v[0], y=v[1];
        float z=v[2]*cosf(south)+y*sinf(south);
        y=y*cosf(south)-v[2]*sinf(south);
        v[0]=y*cosf(longitude)+x*sinf(longitude);
        v[1]=-z;
        v[2]=y*sinf(longitude)-x*cosf(longitude);
    }
}

// Populate reversed-Z sea depth for the RSS horizon test. Near the limb
// even adjacent rays can see very different ground distances.
static bool seaDepth(ID3D11Device* device, ID3D11DeviceContext* ctx,
                     ID3D11Texture2D* z, float pitch, double height, double span=1.08) {
    D3D11_TEXTURE2D_DESC info;
    z->GetDesc(&info);
    const UINT w=info.Width,h=info.Height;
    const double radius=6371000, c=cos(pitch), s=sin(pitch);
    const double offset=height*(2*radius+height);
    float* data=(float*)calloc(w*h,sizeof(float));
    if (!data) return false;
    for(UINT y=0;y<h;y++) {
        double v=(h*.5-(y+.5))*span/h;
        double along=-(radius+height)*(s+v*c);
        if (along<=0) continue;
        for(UINT x=0;x<w;x++) {
            double u=(x+.5-w*.5)*span/h;
            double disc=along*along-(1+u*u+v*v)*offset;
            if (disc<=0) continue;
            double depth=offset/(along+sqrt(disc));
            data[y*w+x]=float((.1/depth-.1/3000000)/(1-.1/3000000));
        }
    }
    D3D11_SUBRESOURCE_DATA initial={data,UINT(w*sizeof(float)),0};
    Ref<ID3D11Texture2D> sea;
    HRESULT created=device->CreateTexture2D(&info,&initial,&sea.p);
    free(data);
    CHECK(created);
    ctx->CopyResource(z,sea.p);
    return true;
}

// Simulate Scatterer's 4x4 per-camera texture. The existing RGB
// extinction is multiplied once, even if an event is repeated.
static bool checkFlare(ID3D11Device* device,ID3D11DeviceContext* ctx) {
    Target map;
    if (!map.create(device,4,4,DXGI_FORMAT_R8G8B8A8_UNORM) ||
        !renderer.history[0].create(device,16,16,DXGI_FORMAT_R16G16B16A16_FLOAT)) return false;
    Ref<ID3D11Resource> surface;
    map.write->GetResource(&surface.p);
    auto texture=(ID3D11Texture2D*)surface.p;
    if (!BindFlare(texture)) return false;
    D3D11_TEXTURE2D_DESC desc;
    texture->GetDesc(&desc);
    desc.Usage=D3D11_USAGE_STAGING; desc.BindFlags=0; desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    Ref<ID3D11Texture2D> read;
    CHECK(device->CreateTexture2D(&desc,nullptr,&read.p));
    Params p={};
    p.right[0]=p.up[1]=p.forward[2]=p.sun[2]=p.options[0]=1;
    p.target[0]=p.target[1]=16;
    renderer.age=1;
    renderer.previous=p;
    for(int i=0;i<=2;i++) {
        int id=9000+i;
        renderer.lastId=id-1;
        float sky[]={.8f,.6f,.4f,1}, bank[]={0,0,0,.5f*i};
        ctx->ClearRenderTargetView(map.write.p,sky);
        ctx->ClearRenderTargetView(renderer.history[0].write.p,bank);
        SubmitFrame(id,(float*)&p);
        drawEvent(~id); drawEvent(~id);
        ctx->CopyResource(read.p,texture);
        D3D11_MAPPED_SUBRESOURCE result;
        CHECK(ctx->Map(read.p,0,D3D11_MAP_READ,0,&result));
        bool ok=true;
        for(int y=0;y<4;y++) for(int x=0;x<16;x++) {
            int value=((unsigned char*)result.pData)[y*result.RowPitch+x];
            float expected=255*sky[x%4]*(x%4==3 ? 1 : 1-bank[3]);
            if (fabsf(value-expected)>1) ok=false;
        }
        ctx->Unmap(read.p,0);
        if (!ok) { puts("Solar extinction mismatch"); return false; }
    }
    BindFlare(nullptr);
    renderer.history[0].clear();
    renderer.age=renderer.lastId=renderer.flareFrame=0;
    puts("Verified clear, partial and opaque solar extinction");
    return true;
}

// Camera already contains the foreground. Compare the production callback
// against drawing the same effects last, including a frame with stale SRVs.
static bool checkParticles(ID3D11Device* device,ID3D11DeviceContext* ctx,
                           ID3D11Texture2D* color,ID3D11Texture2D* read,
                           ID3D11RenderTargetView* target,ID3D11DepthStencilView* depth,int w,int h) {
    Target black,white;
    if (!black.create(device,w,h,DXGI_FORMAT_R16G16B16A16_FLOAT) ||
        !white.create(device,w,h,DXGI_FORMAT_R16G16B16A16_FLOAT)) return false;
    Ref<ID3D11Resource> b,t;
    black.write->GetResource(&b.p);
    white.write->GetResource(&t.p);
    auto onBlack=(ID3D11Texture2D*)b.p, onWhite=(ID3D11Texture2D*)t.p;
    auto base=(unsigned char*)malloc(w*h*4);
    if (!base) return false;
    Params p={{0,6371020,0,6371000},{.96f,0,0,.1f},{0,.54f,0,750000},
              {0,0,1,0},{.6f,.8f,0,0},{1350,6900,.55f,.0017f},
              {1.65f,32,0,0},{2,0,0,12500},{0,0}};
    ctx->ClearDepthStencilView(depth,D3D11_CLEAR_DEPTH,0,0);
    const float sky[]={.16f,.32f,.54f,1};
    // F.rgb, transmission. Preserve arbitrary alpha in the capture buffers.
    const float cases[][4]={{0,0,0,1},{.08f,.06f,.05f,.35f},{.7f,.22f,.06f,0},
                             {.16f,.04f,0,1},{0,0,0,1}};
    for (int div=1;div<=4;div++) for (int i=0;i<5;i++) {
        int id=10000+div*100+i*2; // cold history for identical comparisons
        p.options[0]=float(div);
        SubmitFrame(id,(float*)&p);
        const float* fx=cases[i];
        float screen[]={0,0,0,1}, light[]={0,0,0,0};
        for (int k=0;k<3;k++) {
            screen[k]=fx[k]+fx[3]*sky[k];
            light[k]=fx[k]+fx[3];
        }
        ctx->ClearRenderTargetView(target,screen);
        if (i>=1 && i<=3) {
            ctx->ClearRenderTargetView(black.write.p,fx);
            ctx->ClearRenderTargetView(white.write.p,light);
            if (i==3 ? !SubmitExhaust(id,onBlack) : !SubmitParticles(id,onBlack,onWhite)) return false;
        }
        drawEvent(id);
        if (strncmp(message,"Rendering",9) || !!strstr(message," particles")!=(i==1 || i==2) ||
            !!strstr(message," plume")!=(i==3)) return false;
        ctx->CopyResource(read,color);
        D3D11_MAPPED_SUBRESOURCE pixels;
        CHECK(ctx->Map(read,0,D3D11_MAP_READ,0,&pixels));
        int errors=0, changed=0;
        for (int y=0;y<h;y++) {
            auto row=(unsigned char*)pixels.pData+y*pixels.RowPitch;
            auto ref=base+y*w*4;
            if (!i) memcpy(ref,row,w*4);
            for (int x=0;x<w*4;x++) {
                int c=x%4;
                float expected=c==3 ? 255 : fminf(255,255*fx[c]+fx[3]*ref[x]);
                if (fabsf(expected-row[x])>2) ++errors;
                if (fabsf(ref[x]-255*sky[c])>30) ++changed;
            }
        }
        ctx->Unmap(read,0);
        if (errors || changed<1000) {
            printf("Foreground divisor %d case %d: %d errors, %d cloud channels\n",div,i,errors,changed);
            free(base);
            return false;
        }
    }
    free(base);
    puts("Verified transparent smoke, opaque fire, additive plume and stale captures at divisors 1-4");
    return SubmitParticles(0,nullptr,nullptr) && SubmitExhaust(0,nullptr);
}

enum class Sequence { none, sky, limb, wind, nearBank, grazing, edge, shadow, zoom, transition, climb, highZoom, highLimb, handoff, all };

static bool runMotion(ID3D11Device* device, ID3D11DeviceContext* ctx,
                      ID3D11Texture2D* color, ID3D11Texture2D* read,
                      ID3D11RenderTargetView* target, ID3D11DepthStencilView* dsv,
                      ID3D11Query* clock) {
    puts("case frame light_ms trace_ms total_ms active");
    const float sky[]={.14f,.31f,.53f,1};
    auto measure = [&](const char* tag, int id, const Params& p, int frameIdx) -> bool {
        ctx->ClearRenderTargetView(target,sky);
        ctx->ClearDepthStencilView(dsv,D3D11_CLEAR_DEPTH,0,0);
        ctx->Begin(clock);
        SubmitFrame(id,(float*)&p); drawEvent(id);
        if (strncmp(message,"Rendering",9)) return false;
        ctx->End(clock);
        ctx->CopyResource(read,color);
        D3D11_MAPPED_SUBRESOURCE map;
        CHECK(ctx->Map(read,0,D3D11_MAP_READ,0,&map));
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT data;
        UINT64 t[7];
        bool ok = ctx->GetData(clock,&data,sizeof data,0)==S_OK && !data.Disjoint;
        for (int k=0;k<7 && ok;k++) ok = ctx->GetData(stamps[k].p,&t[k],sizeof(UINT64),0)==S_OK;
        ctx->Unmap(read,0);
        if (!ok) return false;
        double lightMs = 1000.*(t[6]-t[5])/data.Frequency;
        double traceMs = 1000.*(t[2]-t[1])/data.Frequency;
        double totalMs = 1000.*(t[4]-t[0])/data.Frequency;
        int active = strstr(message," light") ? 1 : 0;
        printf("%s %d %.4f %.4f %.4f %d\n",tag,frameIdx,lightMs,traceMs,totalMs,active);
        return true;
    };
    const float pitch=-.54f, el=.32f, az=1.4f;
    Params deck={{0,6371000+5200,0,6371000},{.95f,0,0,.1f},
                 {0,.534375f*cosf(pitch),-.534375f*sinf(pitch),750000},
                 {0,sinf(pitch),cosf(pitch),0},
                 {cosf(el)*sinf(az),sinf(el),cosf(el)*cosf(az),.25f},
                 {1350,6900,.85f,.0017f},{1.65f,32,0,0},{2,0,0,12500},{.45f,.65f}};
    equator(deck,1);
    // 1. Cold rebuild + steady cruise crossing the 5.76 km drift boundary.
    int id=50000;
    for (int f=0;f<32;f++) {
        Params p=deck;
        if (f>=12) p.camera[0]+=400.f*(f-11);
        if (!measure("cruise",id++,p,f)) return false;
    }
    // 2. Sudden 20-deg camera yaw snap after settling (screen history resets, light must stay bound).
    id=60000;
    for (int f=0;f<20;f++) {
        Params p=deck;
        if (f>=12) {
            float yaw=.35f, ct=cosf(yaw), st=sinf(yaw);
            for (int k=0;k<3;k++) {
                float r=p.right[k], fw=p.forward[k];
                p.right[k]=r*ct-fw*st; p.forward[k]=r*st+fw*ct;
            }
        }
        if (!measure("yaw_snap",id++,p,f)) return false;
    }
    // 3. High-altitude view (65 km): lighting volume must not bake.
    id=70000;
    Params high=deck;
    high.camera[0]=0; high.camera[1]=6371000+65000; high.camera[2]=0;
    for (int f=0;f<10;f++) {
        if (!measure("high65km",id++,high,f)) return false;
    }
    return true;
}

// Gameplay camera motion at the shipped 1440p, divisor 2 and 32 steps.
// Each case settles, then orbits, climbs or flies like a KSP chase camera
// at 60 frames per second. Selected poses are also rendered held still
// from a cold start, giving a settled reference for the moving frame.
static bool runFlight(ID3D11DeviceContext* ctx, ID3D11Texture2D* color, ID3D11Texture2D* read,
                      ID3D11RenderTargetView* target, ID3D11DepthStencilView* dsv,
                      ID3D11Query* clock) {
    struct Flight { const char* name; float altitude, pitch, yawRate, climb, dolly; };
    const Flight flights[]={
        {"orbit15",3100,-.04f,.25f,0,0},   // degrees per frame, metres per frame
        {"orbit30",3100,-.04f,.5f,0,0},
        {"orbit60",3100,-.04f,1,0,0},
        {"orbit120",3100,-.04f,2,0,0},
        {"ascent",2600,-.10f,.1f,10,0},
        {"combo",2600,-.10f,1,10,0},
        {"dolly",3100,-.04f,0,0,6},
    };
    // A settled 4x4 refresh needs about 9 observations of every pixel.
    const int warm=24, moving=36, settle=160;
    const int refs[]={3,11,19,27,35};
    const float sky[]={.16f,.31f,.45f,1};
    puts("flight frame total_ms stride");
    int base=900000;
    for (const Flight& f : flights) {
        auto pose=[&](int tick, int clockTick) {
            float yaw=f.yawRate*.017453293f*tick, pitch=f.pitch;
            float c=cosf(pitch), s=sinf(pitch), cy=cosf(yaw), sy=sinf(yaw);
            Params p={{0,6371000+f.altitude+f.climb*tick,0,6371000},{.96f*cy,0,-.96f*sy,.1f},
                {-.54f*s*sy,.54f*c,-.54f*s*cy,3000000},{c*sy,s,c*cy,0},
                {.6f,.65f,sqrtf(.64f-.65f*.65f),.25f},{1350,6900,.85f,.0017f},
                {1.65f,32,4.85e-6f*clockTick,0},{2,0,0,12500},{.45f,.65f}};
            // A chase camera circles its vessel 25 m away, then flies on.
            p.camera[0]+=-25*c*sy+f.dolly*tick*sinf(.3f);
            p.camera[2]+=-25*c*cy+f.dolly*tick*cosf(.3f);
            equator(p,.53f);
            return p;
        };
        auto frame=[&](const Params& p, int id, FILE* out, bool timed) -> bool {
            ctx->ClearRenderTargetView(target,sky);
            ctx->ClearDepthStencilView(dsv,D3D11_CLEAR_DEPTH,0,0);
            if (timed) ctx->Begin(clock);
            SubmitFrame(id,(float*)&p); drawEvent(id);
            if (strncmp(message,"Rendering",9)) return false;
            if (timed) ctx->End(clock);
            if (!out) return true;
            ctx->CopyResource(read,color);
            D3D11_MAPPED_SUBRESOURCE map;
            CHECK(ctx->Map(read,0,D3D11_MAP_READ,0,&map));
            bool ok=true;
            if (timed) {
                D3D11_QUERY_DATA_TIMESTAMP_DISJOINT data;
                UINT64 a,b;
                ok=ctx->GetData(clock,&data,sizeof data,0)==S_OK && !data.Disjoint &&
                   ctx->GetData(stamps[0].p,&a,sizeof a,0)==S_OK &&
                   ctx->GetData(stamps[4].p,&b,sizeof b,0)==S_OK;
                const char* stride=strstr(message,"stride ");
                if (ok) printf("%s %d %.4f %d\n",f.name,id-base-warm,1000.*(b-a)/data.Frequency,
                               stride ? atoi(stride+7) : 0);
            }
            for (int y=360;y<1080 && ok;y++)
                ok=fwrite((char*)map.pData+y*map.RowPitch+640*4,4,1280,out)==1280;
            ctx->Unmap(read,0);
            return ok;
        };
        char name[96];
        snprintf(name,sizeof name,".build/flight_%s.rgba",f.name);
        FILE* out=fopen(name,"wb");
        snprintf(name,sizeof name,".build/flight_%s_ref.rgba",f.name);
        FILE* ref=fopen(name,"wb");
        if (!out || !ref) return false;
        for (int k=0;k<warm+moving;k++) {
            int tick=k<warm ? 0 : k-warm+1;
            if (!frame(pose(tick,k),base+k,k<warm ? nullptr : out,k>=warm)) return false;
        }
        for (int r : refs) {
            int id=base+1000+100*r;
            for (int k=0;k<settle;k++)
                if (!frame(pose(r+1,warm+r),id+k,k+1==settle ? ref : nullptr,false)) return false;
        }
        fclose(out); fclose(ref);
        puts(message); fflush(stdout);
        base+=10000;
    }
    return true;
}

// Sampling and temporal consistency across dolly zoom, FOV zoom, pure rotation
// and fast time warp at the shipped 1440p, divisor 2 and 32 steps. Selected
// poses are also rendered at native 160-step cold ground truth (div 1, no
// history) so shape drift during motion cannot hide behind settled return frames.
static bool runConsistency(ID3D11DeviceContext* ctx, ID3D11Texture2D* color, ID3D11Texture2D* read,
                           ID3D11RenderTargetView* target, ID3D11DepthStencilView* dsv,
                           ID3D11Query* clock, bool fast, int liveSteps = 32, int liveDiv = 2,
                           bool sampling = false) {
    const char* cases[]={"zoom_near","zoom_mid","zoom_high","fov_zoom","fov_high",
                         "rotate_yaw","rotate_pitch","warp_fast","zoom_ceil","zoom_far",
                         "shadow_dolly","shadow_lowsun","shadow_pan"};
    const int ncases = 13;
    const int warm=24, moving=24;
    const int refs[]={0,8,12,16,23};
    const float sky[]={.16f,.31f,.45f,1};
    puts(sampling ? "case mode frame total_ms stride history prep_ms march_ms accum_ms resolve_ms"
                  : "case frame total_ms stride");
    int base=1200000;
    for (int ci=0; ci<ncases; ci++) {
        // Full mode (--consistency) covers all 13 cases; fast32 replaces the cold
        // native 160-step references with converged same-divisor ones.
        int sc = ci;
        if (sampling && sc!=1 && sc!=4 && sc!=6) continue;
        const char* mode = nullptr;
        int sampleTick = 0;
        auto pose=[&](int tick, bool truth) {
            float R=6371000.f, layerX=1350.f, layerY=6900.f, ext=.0017f, stormTop=12500.f;
            float alt=3100, pitch=-.08f, yaw=0, fovScale=1.f, phase=0, sunY=.65f, sunW=.25f;
            float cover=.65f, scale=1.65f, dolly=0, shafts=.45f;
            float camX=0, camZ=0, lon=.53f;
            if (sc==0) { // zoom_near: pull back from 300 m to 2100 m across the 550-1250 m front band
                alt=1900; pitch=.075f; yaw=-.5f; cover=.56f; camX=462; camZ=-443; lon=0;
                dolly=75.f*tick;
            } else if (sc==1) { // zoom_mid: smooth flight dolly out above deck (7.4 -> 8.2 km)
                alt=7400; pitch=-.14f; cover=.55f; sunY=.47f; lon=0;
                dolly=250.f*tick;
            } else if (sc==2) { // zoom_high: high-altitude sunset zoom out (35 -> 56 km)
                alt=35000; pitch=-.47f; cover=.72f; sunY=.08f; scale=2.f; lon=0;
                dolly=2000.f*tick;
            } else if (sc==3) { // fov_zoom: pure FOV zoom in & out (1.0 -> 0.45 -> 1.0) at fixed eye
                alt=5200; pitch=-.22f; cover=.62f; sunY=.45f;
                float u=tick<=12 ? tick/12.f : (24-tick)/12.f;
                fovScale=1.f - .55f*u;
            } else if (sc==4) { // fov_high: high-altitude FOV zoom (1.0 -> 0.40 -> 1.0)
                alt=55000; pitch=-.45f; cover=.68f; sunY=.12f; scale=2.f; lon=0;
                float u=tick<=12 ? tick/12.f : (24-tick)/12.f;
                fovScale=1.f - .60f*u;
            } else if (sc==5) { // rotate_yaw: pure 90 deg/s yaw (zero translation)
                alt=3100; pitch=-.08f; cover=.72f; yaw=1.5f*.017453293f*tick;
            } else if (sc==6) { // rotate_pitch: pure pitch sweep (-0.25 -> +0.15 rad) across descent/horizon
                alt=4200; pitch=-.25f + (.40f/24.f)*tick; cover=.68f;
            } else if (sc==7) { // warp_fast: rapid weather phase evolution at fixed camera
                alt=4800; pitch=-.18f; cover=.65f; sunY=.42f;
                phase=.008f*tick;
            } else if (sc==8) { // zoom_ceil: dolly crossing ceiling() 12.5 km (8.5 -> 20 km) & descent->overhead
                alt=8500; pitch=-.36f; cover=.65f; sunY=.25f; lon=0;
                dolly=1400.f*tick;
            } else if (sc==9) { // zoom_far: oblique high-alt FOV zoom crossing lod & farBlend
                alt=65000; pitch=-.24f; cover=.70f; sunY=.18f; scale=1.65f; lon=0;
                float u=tick<=12 ? tick/12.f : (24-tick)/12.f;
                fovScale=1.f - .60f*u;
            } else if (sc==10) { // shadow_dolly: Kerbin zoom out (5 -> 38 km) crossing above & sunMap localWeight
                R=600000.f; layerX=1550.f; layerY=5550.f; ext=.0026f; stormTop=8950.f; scale=1.f;
                alt=5000; pitch=-.65f; cover=.44f; sunY=.36f; sunW=.50f; shafts=0; lon=0;
                dolly=2400.f*tick;
            } else if (sc==11) { // shadow_lowsun: low-sun ocean shadows magnified via FOV zoom
                alt=26000; pitch=-.48f; cover=.56f; sunY=.12f; sunW=.50f; scale=2.f; shafts=0; lon=0;
                float u=tick<=12 ? tick/12.f : (24-tick)/12.f;
                fovScale=1.f - .60f*u;
            } else if (sc==12) { // shadow_pan: stride=2 horizontal flight + yaw crossing sunBasis snaps & mapWeight
                alt=5500; pitch=-.42f; cover=.48f; sunY=.40f; sunW=.50f; shafts=0; lon=0;
                camX=75.f*tick; yaw=.5f*.017453293f*tick;
            }
            if (sampling) {
                // Slow lens sweep and reversal. Hold the peak through a cut.
                float u = fminf(1.f,fminf(tick,16-tick)/6.f);
                fovScale = (sc==4 ? .42f : .65f) - .09f*u;
                dolly = 0;
                if (sc==6) pitch = -.08f+.01f*tick;
            }
            float c=cosf(pitch), s=sinf(pitch), cy=cosf(yaw), sy=sinf(yaw);
            Params p={{camX,R+alt,camZ,R},
                {.96f*fovScale*cy,0,-.96f*fovScale*sy,.1f},
                {-.54f*fovScale*s*sy,.54f*fovScale*c,-.54f*fovScale*s*cy,3000000},
                {c*sy,s,c*cy,0},
                {.6f,sunY,sqrtf(fmaxf(0.f,.64f-sunY*sunY)),sunW},
                {layerX,layerY,cover,ext},
                {scale,truth ? 160.f : float(liveSteps),phase,0},
                {truth ? 1.f : float(liveDiv),0,0,stormTop},
                {shafts,.65f}};
            for (int a=0;a<3;a++) p.camera[a]-=p.forward[a]*dolly;
            if (lon!=0) equator(p,lon);
            return p;
        };
        auto frame=[&](const Params& p, int id, FILE* out, bool timed) -> bool {
            ctx->ClearRenderTargetView(target,sky);
            ctx->ClearDepthStencilView(dsv,D3D11_CLEAR_DEPTH,0,0);
            if (timed) ctx->Begin(clock);
            SubmitFrame(id,(float*)&p); drawEvent(id);
            if (strncmp(message,"Rendering",9)) return false;
            if (timed) ctx->End(clock);
            if (!out) return true;
            ctx->CopyResource(read,color);
            D3D11_MAPPED_SUBRESOURCE map;
            CHECK(ctx->Map(read,0,D3D11_MAP_READ,0,&map));
            bool ok=true;
            if (timed) {
                D3D11_QUERY_DATA_TIMESTAMP_DISJOINT data;
                UINT64 a,b;
                ok=ctx->GetData(clock,&data,sizeof data,0)==S_OK && !data.Disjoint &&
                   ctx->GetData(stamps[0].p,&a,sizeof a,0)==S_OK &&
                   ctx->GetData(stamps[4].p,&b,sizeof b,0)==S_OK;
                const char* stride=strstr(message,"stride ");
                if (ok && sampling) {
                    UINT64 t[5]={a,0,0,0,b};
                    for (int i=1;i<4;i++)
                        ok &= ctx->GetData(stamps[i].p,&t[i],sizeof(UINT64),0)==S_OK;
                    if (ok) {
                        double ms=1000./data.Frequency;
                        printf("%s %s %d %.4f %d %.0f %.4f %.4f %.4f %.4f\n",cases[sc],mode,sampleTick,
                               ms*(b-a),stride ? atoi(stride+7) : 0,renderer.previous.temporal[0],
                               ms*(t[1]-a),ms*(t[2]-t[1]),ms*(t[3]-t[2]),ms*(b-t[3]));
                    }
                } else if (ok) printf("%s %d %.4f %d\n",cases[sc],id-base-warm,1000.*(b-a)/data.Frequency,
                               stride ? atoi(stride+7) : 0);
            }
            for (int y=360;y<1080 && ok;y++)
                ok=fwrite((char*)map.pData+y*map.RowPitch+640*4,4,1280,out)==1280;
            ctx->Unmap(read,0);
            return ok;
        };
        char name[96];
        if (sampling) {
            const char* modes[] = {"raw","full","sparse","ref"};
            for (int m=0;m<4;m++) {
                mode = modes[m];
                Configure(m==1 ? 5 : 1);
                snprintf(name,sizeof name,".build/sample_%s_%s.rgba",cases[sc],mode);
                FILE* capture=fopen(name,"wb");
                if (!capture) return false;
                // A gap resets history without disabling the lighting volume.
                bool cold = m==0 || m==3;
                for (int k=cold ? 0 : -16;k<=16;k++) {
                    sampleTick = k<0 ? 0 : k;
                    Params p=pose(sampleTick,false);
                    if (m==3) p.style[1]=160;
                    base += cold || k==8 ? 2 : 1;
                    if (!frame(p,base,k<0 ? nullptr : capture,k>=0)) {
                        fclose(capture);
                        return false;
                    }
                }
                if (fclose(capture)) return false;
            }
            continue;
        }
        snprintf(name,sizeof name,".build/cons_%s.rgba",cases[sc]);
        FILE* out=fopen(name,"wb");
        if (!out) return false;
        for (int k=0;k<warm+moving;k++) {
            int tick=k<warm ? 0 : k-warm;
            if (!frame(pose(tick,false),base+k,k<warm ? nullptr : out,k>=warm)) return false;
        }
        fclose(out);
        if (fast) {
            // Fast 32-step settled reference at tick=12 (plus cold frame at tick=12) to isolate temporal lag.
            snprintf(name,sizeof name,".build/cons_%s_set32.rgba",cases[sc]);
            FILE* s32=fopen(name,"wb");
            if (!s32) return false;
            Params p12=pose(12,false);
            for (int k=0;k<16;k++) {
                if (!frame(p12,base+4000+k,(k==0 || k==15) ? s32 : nullptr,false)) return false;
            }
            // For zoom_near, also render a matched-size Hitchcock dolly pair (t=0 wide vs t=16 narrowed)
            // aimed at the foreground cloud (~900 m at t=0 -> ~2100 m at t=16, ratio 900/2100 = 0.4286).
            if (sc==0) {
                Params pDolly=pose(16,false);
                float f=900.f/2100.f;
                for (int a=0;a<3;a++) { pDolly.right[a]*=f; pDolly.up[a]*=f; }
                for (int k=0;k<16;k++) {
                    if (!frame(pDolly,base+5000+k,k==15 ? s32 : nullptr,false)) return false;
                }
            }
            fclose(s32);
        }
        {
            // Settled 160-step reference at the live path's divisor 2: same internal
            // resolution and temporal support, so 32-vs-160 step bias is separable from
            // the div-2 vs native resolution gap and from cold-reference jitter.
            snprintf(name,sizeof name,".build/cons_%s_ref2.rgba",cases[sc]);
            FILE* ref2=fopen(name,"wb");
            if (!ref2) return false;
            for (int ri=0;ri<5;ri++) {
                // The fast checker only compares tick 12. Keep its original
                // frame IDs and settling history for the same jitter phase.
                if (fast && refs[ri]!=12) continue;
                Params q=pose(refs[ri],true);
                q.options[0]=2.f;
                for (int k=0;k<16;k++)
                    if (!frame(q,base+3000+ri*40+k,k==15 ? ref2 : nullptr,false)) return false;
            }
            fclose(ref2);
        }
        if (!fast) {
            snprintf(name,sizeof name,".build/cons_%s_ref.rgba",cases[sc]);
            FILE* ref=fopen(name,"wb");
            if (!ref) return false;
            // Cold 160-step native ground truth at each reference tick (unique non-consecutive IDs).
            for (int ri=0;ri<5;ri++) {
                int id=base+2000+ri*10;
                if (!frame(pose(refs[ri],true),id,ref,false)) return false;
            }
            fclose(ref);
        }
        puts(message); fflush(stdout);
        base+=10000;
    }
    return true;
}

static bool run(bool detail, bool uhd, bool benchmark, bool sweep, Sequence scene, int flags = -1, int motion = 0,
                int divMask = 0x1e, const int* reqSteps = nullptr, int reqStepCount = 0, bool compileOnly = false) {
    const bool sequence=scene!=Sequence::none;
    const bool allSeq=scene==Sequence::all;
    const bool limbInit=sequence && !allSeq && scene!=Sequence::sky && scene!=Sequence::edge && scene!=Sequence::zoom &&
                        scene!=Sequence::shadow && scene!=Sequence::climb && scene!=Sequence::highZoom;
    Ref<ID3D11Device> device;
    Ref<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL level;
    CHECK(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,0,nullptr,0,D3D11_SDK_VERSION,
                            &device.p,&level,&ctx.p));
    // Two extra pixels per edge cover the native 5x5 resolve.
    const int w=(sequence || motion>=2) ? 2560 : uhd ? 1924 : (detail || benchmark) ? 1920 : 960;
    const int h=(sequence || motion>=2) ? 1440 : uhd ? 1084 : (detail || benchmark) ? 1080 : 540;
    D3D11_TEXTURE2D_DESC info={};
    info.Width=w;info.Height=h;info.MipLevels=info.ArraySize=info.SampleDesc.Count=1;
    info.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
    info.BindFlags=D3D11_BIND_RENDER_TARGET;
    Ref<ID3D11Texture2D> color,z,z32,read;
    Ref<ID3D11RenderTargetView> target;
    Ref<ID3D11DepthStencilView> dsv,dsv32;
    CHECK(device->CreateTexture2D(&info,nullptr,&color.p));
    CHECK(device->CreateRenderTargetView(color.p,nullptr,&target.p));
    info.Usage=D3D11_USAGE_STAGING; info.BindFlags=0; info.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    CHECK(device->CreateTexture2D(&info,nullptr,&read.p));
    info.Usage=D3D11_USAGE_DEFAULT; info.CPUAccessFlags=0;
    info.Format=limbInit ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_D24_UNORM_S8_UINT; info.BindFlags=D3D11_BIND_DEPTH_STENCIL;
    CHECK(device->CreateTexture2D(&info,nullptr,&z.p));
    CHECK(device->CreateDepthStencilView(z.p,nullptr,&dsv.p));
    if (allSeq) {
        info.Format=DXGI_FORMAT_D32_FLOAT;
        CHECK(device->CreateTexture2D(&info,nullptr,&z32.p));
        CHECK(device->CreateDepthStencilView(z32.p,nullptr,&dsv32.p));
    }
    char* noise=readFile(".build/billow.raw");
    char* src=readFile("GameData/AlSloppyVolumetricClouds/PluginData/asvc.hlsl");
    if(!Setup(color.p,noise,src)) return false;
    if(flags>=0) Configure(flags);
    free(noise);free(src);
    if (compileOnly) return true;
    if (!sequence && !benchmark && !motion && !checkFlare(device.p,ctx.p)) return false;
    Ref<ID3D11Query> clock;
    if (benchmark || motion) {
        D3D11_QUERY_DESC q={D3D11_QUERY_TIMESTAMP_DISJOINT,0};
        CHECK(device->CreateQuery(&q,&clock.p));
        q.Query=D3D11_QUERY_TIMESTAMP;
        for(auto& t:stamps) CHECK(device->CreateQuery(&q,&t.p));
    }
    ctx->OMSetRenderTargets(1,&target.p,dsv.p);
    int consSteps = reqStepCount > 0 ? reqSteps[0] : 32;
    int consDiv = 2;
    for (int d = 1; d <= 4; ++d) if (divMask & (1 << d)) { consDiv = d; break; }
    if (motion==1) return runMotion(device.p,ctx.p,color.p,read.p,target.p,dsv.p,clock.p);
    if (motion==2) return runFlight(ctx.p,color.p,read.p,target.p,dsv.p,clock.p);
    if (motion==3) return runConsistency(ctx.p,color.p,read.p,target.p,dsv.p,clock.p,false,consSteps,consDiv);
    if (motion==4) return runConsistency(ctx.p,color.p,read.p,target.p,dsv.p,clock.p,true,consSteps,consDiv);
    if (motion==5) return runConsistency(ctx.p,color.p,read.p,target.p,dsv.p,clock.p,false,consSteps,
                                        divMask==0x1e ? 2 : consDiv,true);
    if (!sequence && !benchmark && !detail && !uhd &&
        !checkParticles(device.p,ctx.p,color.p,read.p,target.p,dsv.p,w,h)) return false;
    if (sequence) {
        const Sequence allList[] = {
            Sequence::sky, Sequence::climb, Sequence::edge, Sequence::zoom,
            Sequence::highZoom, Sequence::nearBank, Sequence::wind, Sequence::limb,
            Sequence::highLimb, Sequence::handoff, Sequence::transition, Sequence::shadow,
            Sequence::grazing
        };
        const Sequence singleList[] = { scene };
        const Sequence* list = allSeq ? allList : singleList;
        const int listCount = allSeq ? int(sizeof allList / sizeof allList[0]) : 1;
        const int defaultSteps[] = {32, 48, 96};
        const int defaultAllSteps[] = {32};
        const int* stepsPtr = reqStepCount > 0 ? reqSteps : (allSeq ? defaultAllSteps : defaultSteps);
        const int stepsCount = reqStepCount > 0 ? reqStepCount : (allSeq ? 1 : 3);
        int sceneIdBase = 0;
        for (int si = 0; si < listCount; ++si) {
            const Sequence cur = list[si];
            const bool transition=cur==Sequence::transition;
            const bool highZoom=cur==Sequence::highZoom;
            const bool handoff=cur==Sequence::handoff;
            const bool highLimb=cur==Sequence::highLimb || handoff;
            const bool climb=cur==Sequence::climb || highZoom;
            const bool zoom=cur==Sequence::zoom;
            const bool edge=cur==Sequence::edge || zoom;
            const bool shadow=cur==Sequence::shadow;
            const bool limb=cur!=Sequence::sky && !edge && !shadow && !climb;
            const bool wind=cur==Sequence::wind;
            const bool closeView=cur==Sequence::nearBank;
            const bool grazing=cur==Sequence::grazing;
            ID3D11Texture2D* curZ = (allSeq && limb) ? z32.p : z.p;
            ID3D11DepthStencilView* curDsv = (allSeq && limb) ? dsv32.p : dsv.p;
            ctx->OMSetRenderTargets(1,&target.p,curDsv);
            // The grazing sweep starts cold, pans, then advances weather
            // by 20 simulated seconds per frame to force history rejection.
            struct Sweep {
                const char* prefix;
                int warmup, tilt, pan, crop;
                float altitude, initial, increment;
            };
            Sweep view={limb ? "limb" : "sequence",32,80,24,480,11000,-.115f,.0008f};
            if (wind)      view={"wind",32,144,24,336,5200,-.233f,.0008f};
            if (closeView) view={"near",32,48,24,800,3100,.12f,-.016f};
            if (grazing)   view={"grazing",0,24,12,388,3650,-.07f,.005f};
            if (edge)      view={"edge",22,24,8,320,1900,.075f,0};
            if (zoom)      view={"zoom",22,23,10,790,1900,.075f,0};
            // No wind or camera motion. Across a whole 4x4 refresh cycle
            // the same rays should keep the same shadow on the water.
            if (shadow)    view={"shadow",32,48,1,540,900,-.12f,0};
            if (transition) view={"transition",24,54,4,80,175000,-.549f,.0008f};
            if (climb)      view={"climb",22,23,12,644,7400,-.08f,0};
            if (highLimb) view={"highlimb",26,60,1,0,67000,-.47f,0};
            // Just inside the blend, a missing volume hit used to push
            // cloud ranges almost to zero. Include both ice and the sea.
            if (handoff) view={"handoff",32,76,1,0,160200,-.640f,0};
            if (highZoom) view={"highzoom",8,9,12,680,62000,-.47f,0};
            for(int bi=0;bi<stepsCount;++bi) {
                int budget=stepsPtr[bi];
                if (closeView && budget!=32) continue;
                if ((wind || grazing || edge || transition || climb || highLimb) && budget==96) continue;
                char name[80];
                snprintf(name,sizeof name,".build/%s%d.rgba",view.prefix,budget);
                FILE* file=fopen(name,"wb");
                if (!file) return false;
                int div=budget==96 ? 1 : 2;
                for(int k=0;k<view.tilt+2*view.pan;k++) {
                    int motion=k<view.tilt ? 0 : k<view.tilt+view.pan ? k-view.tilt : view.pan;
                    float pitch=view.initial+view.increment*motion;
                    float c=cosf(pitch),s=sinf(pitch);
                    Params p={{0,6371000+view.altitude,0,6371000},{.96f,0,0,.1f},{0,.54f*c,-.54f*s,3000000},
                        {0,s,c,0},{.6f,.09f,sqrtf(.64f-.09f*.09f),.25f},
                        {1350,6900,.36f,.0017f},{1.65f,float(budget),0,0},{float(div),0,0,12500},{.45f,.65f}};
                    const float sky[]={.16f,.31f,.45f,1};
                    const float daylight[]={.33f,.47f,.56f,1};
                    const float blueSky[]={.145f,.35f,.66f,1};
                    if (transition || climb || highLimb) {
                        p.layer[2]=.49f;
                        p.sun[1]=.47f; p.sun[2]=sqrtf(.64f-.47f*.47f);
                        if (highLimb || highZoom) {
                            p.style[0]=2; p.layer[2]=highZoom ? .72f : .52f;
                            p.sun[1]=highZoom ? .045f : .09f;
                            p.sun[2]=sqrtf(.64f-p.sun[1]*p.sun[1]); p.sun[3]=.5f;
                            p.camera[0]=.2f*k; p.style[2]=.000004f*k;
                        }
                        if (handoff) {
                            p.right[0]=1.0264f; p.up[1]=.57735f*c; p.up[2]=-.57735f*s;
                            p.sun[1]=.75f; p.sun[2]=sqrtf(.64f-.75f*.75f);
                        }
                        if (climb) {
                            int tick=k-view.warmup;
                            float travel=(highZoom ? 2400.f : 1500.f)*(tick<0 ? 0 : tick<=12 ? tick : 24-tick);
                            for(int axis=0;axis<3;axis++) p.camera[axis]-=p.forward[axis]*travel;
                        }
                    }
                    if (shadow) {
                        p.layer[2]=.49f;
                        p.sun[1]=.38f; p.sun[2]=sqrtf(.64f-.38f*.38f); p.sun[3]=.5f;
                        p.effects[0]=0;
                    }
                    if (edge) {
                        // A 1 m density scan at this height first detects the
                        // bank at x=452 m, 10 m to the left of the camera.
                        p.camera[0]=462; p.camera[2]=-443;
                        p.layer[2]=.56f;
                        float yaw=-.5f+(zoom ? 0 : .003f*motion), ct=cosf(yaw), st=sinf(yaw);
                        p.right[0]=.96f*ct; p.right[2]=-.96f*st;
                        p.up[0]=-.54f*st*s; p.up[2]=-.54f*ct*s;
                        p.forward[0]=st*c; p.forward[2]=ct*c;
                        if (zoom) {
                            // Pull back from the bank, then return to exactly
                            // the same position without changing the weather.
                            int tick=k-view.warmup;
                            float distance=35.f*(tick<0 ? 0 : tick<=10 ? tick : 20-tick);
                            for(int axis=0;axis<3;axis++) p.camera[axis]-=p.forward[axis]*distance;
                        }
                    }
                    if (closeView || edge) {
                        p.sun[1]=.65f;
                        p.sun[2]=sqrtf(.64f-.65f*.65f);
                    }
                    if (closeView) {
                        // Sweep across a humid bank and expose new pixels along the bottom.
                        p.layer[2]=.85f;
                        equator(p,.53f);
                    }
                    if (wind || (grazing && k>=view.tilt+view.pan)) {
                        int tick=grazing ? k-view.tilt-view.pan+1 : k;
                        p.camera[0]=(grazing ? 320.f : .32f)*tick;
                        p.style[2]=(grazing ? .00582f : .00000582f)*tick;
                    }
                    ctx->ClearRenderTargetView(target.p,edge ? blueSky : (wind || grazing) ? daylight : sky);
                    if (limb) {
                        if ((k==0 || (k>view.tilt && k<=view.tilt+view.pan)) && !seaDepth(device.p,ctx.p,curZ,pitch,view.altitude,handoff ? 1.15470054 : 1.08)) return false;
                    } else ctx->ClearDepthStencilView(curDsv,D3D11_CLEAR_DEPTH,0,0);
                    if(k>=view.warmup) ctx->Begin(clock.p);
                    int id=sceneIdBase+budget*1000+k;
                    SubmitFrame(id,(float*)&p); drawEvent(id);
                    if(strncmp(message,"Rendering",9)) return false;
                    if(k>=view.warmup) ctx->End(clock.p);
                    if(k<view.warmup) continue;
                    ctx->CopyResource(read.p,color.p);
                    D3D11_MAPPED_SUBRESOURCE map;
                    CHECK(ctx->Map(read.p,0,D3D11_MAP_READ,0,&map));
                    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT data;
                    UINT64 a,b;
                    if(ctx->GetData(clock.p,&data,sizeof data,0)!=S_OK || data.Disjoint ||
                       ctx->GetData(stamps[0].p,&a,sizeof a,0)!=S_OK ||
                       ctx->GetData(stamps[4].p,&b,sizeof b,0)!=S_OK) return false;
                    printf("%d %d %.4f\n",budget,k,1000.*(b-a)/data.Frequency);
                    for(int y=view.crop;y<view.crop+(handoff ? 1440 : 640);y++)
                        if(fwrite((char*)map.pData+y*map.RowPitch+640*4,4,1280,file)!=1280) return false;
                    ctx->Unmap(read.p,0);
                }
                fclose(file);
                puts(message); fflush(stdout);
            }
            sceneIdBase += 200000;
        }
        return true;
    }
    struct View { float height, pitch; };
    const View views[]={
        {80,.33f},{2600,.04f},{7150,-.32f},{120000,-.78f},{1400000,-1.5708f},{180,.25f},{80,.33f},
        {100,.36f},{11000,-.52f},{400000,-1.5708f},{17000000,-1.5708f},
        {3450,-.09f},{5400,-.33f},{5400,-.33f},
        {6300,-.16f},{6300,-.16f},{6300,-.16f},{6300,-.16f},{6300,-.16f},
        {10500,-.16f},{9300,-.16f},{6300,-.16f},
        {900,.32f},{900,.32f},{900,.30f},{900,.32f},
        {4770,.07f},{4430,.065f}
    };
    const int stills=int(sizeof views/sizeof views[0]);
    // Revisit the close-up at the shipped resolution. Settle, pitch up
    // twelve screen pixels, cover the camera, then skip one render event.
    const int budgets[]={0,8,16,32,48,128};
    if (benchmark) puts("override divisor view sun_ms trace_ms history_ms composite_ms light_ms field_ms");
    for(int bi=0;bi<(sweep ? 6 : 1);bi++)
    for(int div=1;div<=(benchmark && !sweep ? 4 : 1);div++)
    if (!benchmark || sweep || (divMask & (1 << div)))
    for(int frame=0;frame<stills+76;frame++) {
        int budget=budgets[bi];
        if (sweep && frame==91) continue;
        if (benchmark && frame!=0 && frame!=2 && frame!=5 && frame!=8 && frame!=19 && frame!=26 && frame!=89 && frame!=91 && frame!=27) continue;
        if (div>1 && frame!=0 && frame!=8 && frame!=26 && frame!=89) continue;
        if (uhd && frame!=26 && frame!=27 && frame!=53 && frame!=79 && frame!=88 && frame!=89) continue;
        if (detail && frame!=19 && frame!=22 && frame!=26 && frame!=27 && frame!=53 && frame!=79 && frame!=88 && frame!=89) continue;
        const int j=frame-stills;
        const int probe=j-25;
        const int i=j<0 ? frame : probe<0 ? 26 : probe<6 ? 0 : probe<10 ? 4 : probe<14 ? 10 : 4;
        float c=cosf(views[i].pitch),s=sinf(views[i].pitch);
        float sy=(i==5 || i==11)?.05f:.65f;
        Params p={{0,600000+views[i].height,0,600000},{.96f,0,0,.1f},{0,.54f*c,-.54f*s,750000},
                  {0,s,c,i==4?1.f:0.f},{.6f,sy,sqrtf(.64f-sy*sy),.38f},{1550,5550,.45f,.0026f},
                  {1,80,0,0},{i==4?1.f:2.f,0,.85f,8950},{.8f,.65f}};
        if((i>=7 && i<=10) || i==19 || i==20) {
            Params earth={{0,6371000+views[i].height,0,6371000},{.96f,0,0,i==10?1200.f:.1f},
                          {0,.54f*c,-.54f*s,i==10?6e12f:3000000.f},
                          {0,s,c,i==10?1.f:0.f},{.6f,sy,sqrtf(.64f-sy*sy),.25f},
                          {1350,6900,.36f,.0017f},{1.65f,96,0,0},{i==10?1.f:2.f,0,0,12500},{.45f,.65f}};
            p=earth;
        }
        if (i==12 || i==13) {
            p.sun[0]=i==12?.96f:-.96f; p.sun[1]=.28f; p.sun[2]=p.sun[3]=0;
            p.layer[2]=.68f;
            equator(p,0);
        }
        // Follow one system in the wind frame, with illumination held fixed.
        if (i>=14 && i<=18) {
            equator(p,1.1519173f,i==14?0:24000/p.camera[3]);
            if (i==16) p.options[3]=p.layer[1]; // no towers
            if (i==17) p.style[2]=.5235988f; // half an hour later
            if (i==18) p.style[2]=6.2831853f; // end of the six-hour cycle
        }
        if (i==19 || i==20) equator(p,i==19?4.5029495f:3.1415927f,20000/p.camera[3]);
        if (i==21) equator(p,.9424778f);
        // Backlit cloud boundaries, including a full-resolution reference.
        if (i>=22 && i<=25) {
            p.right[0]=.69f;
            p.up[1]=.388125f*c; p.up[2]=-.388125f*s;
            p.sun[0]=.38f; p.sun[2]=sqrtf(1-.38f*.38f-sy*sy);
            if (i==23) p.options[0]=1;
            if (i==24) equator(p,.9424778f,20000/p.camera[3]);
            else equator(p,0,(i==25?8000:28000)/p.camera[3]);
        }
        // Look along the edge of the storm shell where long camera steps
        // can leave horizontal bands across the faces of nearby towers.
        if (i==26 || i==27) {
            const bool close=i==26;
            float el=close?.66f:.4f, az=close?-1.43f:1.05f;
            float tangent=close?.32f:.53f;
            p.right[0]=tangent;
            p.up[1]=.5625f*tangent*c; p.up[2]=-.5625f*tangent*s;
            p.sun[0]=cosf(el)*sinf(az); p.sun[1]=sinf(el); p.sun[2]=cosf(el)*cosf(az);
            p.style[1]=160; p.style[2]=close?.24f:0;
            p.options[0]=1;
            if (j>=0) {
                p.style[1]=80;
                p.options[0]=2;
                float pitch=views[i].pitch+(j>=18 && j<=20 ? .008f : 0);
                p.forward[1]=sinf(pitch); p.forward[2]=cosf(pitch);
                p.up[1]=.5625f*tangent*cosf(pitch);
                p.up[2]=-.5625f*tangent*sinf(pitch);
                if(j==23) p.style[2]+=1;
            }
            equator(p,close?1.164f:1.162f,(close?28000:22000)/p.camera[3]);
        }
        if (probe>=0 && probe<6) {
            // Paired renders from below the cloud base. Compare shafts
            // alone, surface reflection alone, and both at night.
            float elevation=probe<2 ? .22f : probe<4 ? .72f : -.45f;
            float azimuth=probe<2 ? .07f : .64f;
            p.sun[0]=cosf(elevation)*sinf(azimuth);
            p.sun[1]=sinf(elevation);
            p.sun[2]=cosf(elevation)*cosf(azimuth);
            p.sun[3]=0; // isolate the air and cloud terms from ground shadows
            p.effects[0]=(probe==0 || probe==4) ? .8f : 0;
            p.effects[1]=(probe==2 || probe==4) ? .65f : 0;
            if (probe<2) {
                p.layer[2]=.51f;
                equator(p,1.15f,5000/p.camera[3]);
            } else equator(p,0,8000/p.camera[3]);
        }
        if (probe>=6 && probe<16) {
            // Four quarter-turns per body. The opacity diagnostic removes
            // terrain and lighting from the latitude profile.
            p.camera[1]=6*p.camera[3];
            p.right[0]=.32f;
            p.up[1]=.18f*c; p.up[2]=-.18f*s;
            if (probe<14) p.style[3]=1;
            else {
                // Two times from one equatorial orbit, in the wind frame.
                p.style[2]=probe==14 ? 0 : 1.57079633f;
                p.sun[0]=.48f; p.sun[1]=sqrtf(1-.48f*.48f-.11f*.11f); p.sun[2]=.11f;
            }
            equator(p,probe<14 ? 1.57079633f*((probe-6)%4) : .68f);
        }
        if (probe>=16 && probe<18) {
            // The low sun projects a storm onto a separate bank to the
            // right. Isolate cloud lighting from terrain, air and bounce.
            const float pitch=-.54f, el=.305f, az=-1.08f;
            Params deck={{0,613600,0,600000},{.65f,0,0,.1f},
                         {0,.365625f*cosf(pitch),-.365625f*sinf(pitch),750000},
                         {0,sinf(pitch),cosf(pitch),0},
                         {cosf(el)*sinf(az),sinf(el),cosf(el)*cosf(az),0},
                         {1550,5550,.92f,.0026f},{1,160,0,0},
                         {1,0,.85f,probe==16 ? 8950.f : 5550.f}};
            equator(deck,1.151f,20000/deck.camera[3]);
            p=deck;
        }
        if (probe>=18 && probe<26) {
            // View eight ordinary banks from directly overhead. Disable
            // deep cells to isolate the distribution of low clouds.
            Params bank={{0,620000,0,600000},{1,0,0,.1f},{0,0,.5625f,750000},
                         {0,-1,0,0},{.6f,.8f,0,0},
                         {1550,5550,.45f,.0026f},{1,80,0,1},
                         {1,0,0,5550}};
            equator(bank,(probe-18)*.78539816f);
            p=bank;
        }
        if (frame==79) {
            // Look obliquely across a stratocumulus bank. The near
            // edge and the deck interior occupy distinct test regions.
            const float pitch=-.47f, el=.36f, az=-1.1f;
            Params bank={{0,610500,0,600000},{.75f,0,0,.1f},
                         {0,.421875f*cosf(pitch),-.421875f*sinf(pitch),750000},
                         {0,sinf(pitch),cosf(pitch),0},
                         {cosf(el)*sinf(az),sinf(el),cosf(el)*cosf(az),.38f},
                         {1550,5550,.45f,.0026f},{1,160,0,0},
                         {1,0,.85f,8950},{.8f,.65f}};
            equator(bank,3.14159f);
            p=bank;
        }
        if (frame>=80 && frame<90) {
            // Four latitude sections per body, then two views into a
            // humid Earth deck to test short camera rays for banding.
            bool earth=frame>=84;
            float radius=earth ? 6371000.f : 600000.f;
            float pitch=frame==89 ? -.54f : -1.57079633f;
            const float el=.32f, az=1.4f;
            Params bank={{0,radius+5200,0,radius},{.95f,0,0,.1f},
                         {0,.534375f*cosf(pitch),-.534375f*sinf(pitch),750000},
                         {0,sinf(pitch),cosf(pitch),0},
                         {cosf(el)*sinf(az),sinf(el),cosf(el)*cosf(az),.25f},
                         {1350,6900,.36f,.0017f},{1.65f,96,0,0},{2,0,0,12500},{.45f,.65f}};
            if(earth) p=bank;
            if(frame<88) {
                p.style[3]=5;
                p.options[0]=1;
                int slice=(frame-80)%4;
                if (slice==3) p.layer[2]=.85f;
                equator(p,0,.34f*slice);
            } else {
                p.layer[2]=.85f;
                equator(p,1);
            }
        }
        if (frame>=90) {
            // Matched equatorial flight/map, weather key changes, depth
            // occlusion, flight handoff and the texture-only altitude.
            bool scaled=frame>=91 && frame<=98;
            float height=frame==99 ? 184000 : frame==100 ? 209480 : frame==101 ? 209520 :
                         frame==102 ? 2000000 : frame==103 ? 17000000 : 400000;
            Params orbit={{0,6371000+height,0,6371000},{.96f,0,0,scaled?1200.f:.1f},
                          {0,0,.54f,scaled?6e12f:3000000.f},{0,-1,0,scaled?1.f:0.f},
                          {.6f,.65f,sqrtf(.64f-.65f*.65f),.25f},
                          {1350,6900,.36f,.0017f},{1.65f,96,0,0},{1,0,0,12500},{.45f,.65f}};
            p=orbit;
            equator(p,1.15f);
            if(frame==92) p.options[0]=2;
            if(frame==94) p.layer[2]=.8f;
            if(frame==95) p.style[2]=6.28318530718f;
            if(frame==96 || frame==97) p.style[2]=(frame==96 ? .9999f : 1.0001f)*.017453293f;
            if(frame==98) p.style[2]=2.4f;
        }
        float blue[]={.25f,.56f,.86f,1},sea[]={.09f,.22f,.31f,1},dusk[]={.61f,.38f,.42f,1};
        // Identical camera and weather for all three detail comparisons.
        // Native renders have no history. Let the shipping mode settle.
        const float* sky=i==5?dusk:((i>=2 && i<5) || (i>=8 && i<22)?sea:blue);
        float ocean[]={.14f,.31f,.53f,1};
        if (frame==79 || frame>=88) sky=ocean;
        if(uhd) {
            // Render the same frustum at 4K, 8K and 16K in overlapping
            // tiles. These probes have no scene depth or camera history.
            // Keep allocations and individual draws small even at 16K.
            const int tw=w-4, th=h-4;
            for(int scale=1;scale<=4;scale*=2) {
                LARGE_INTEGER freq,start,end;
                QueryPerformanceFrequency(&freq);
                QueryPerformanceCounter(&start);
                const int tiles=2*scale;
                unsigned char* output=(unsigned char*)malloc(3840*2160*4);
                if(!output) return false;
                for(int ty=0;ty<tiles;ty++) for(int tx=0;tx<tiles;tx++) {
                    Params tile=p;
                    tile.options[0]=1;
                    tile.style[1]=160;
                    for(int k=0;k<3;k++) {
                        tile.forward[k]+=p.right[k]*((2*tx+1.f)/tiles-1)+p.up[k]*(1-(2*ty+1.f)/tiles);
                        tile.right[k]*=float(w)/(tw*tiles);
                        tile.up[k]*=float(h)/(th*tiles);
                    }
                    ctx->ClearRenderTargetView(target.p,sky);
                    ctx->ClearDepthStencilView(dsv.p,D3D11_CLEAR_DEPTH,0,0);
                    const int id=ty*tiles+tx;
                    SubmitFrame(id,(float*)&tile);
                    // Test-only tile origin lives outside the submitted 36 floats.
                    Params& queued=frames[id&31];
                    queued.foreground[2]=float(tx*tw-2);
                    queued.foreground[3]=float(ty*th-2);
                    drawEvent(id);
                    queued.foreground[2]=queued.foreground[3]=0;
                    if(!strstr(message,"Rendering 1924x1084 -> 1924x1084")) return false;
                    ctx->CopyResource(read.p,color.p);
                    D3D11_MAPPED_SUBRESOURCE map;
                    CHECK(ctx->Map(read.p,0,D3D11_MAP_READ,0,&map));
                    const unsigned char* data=(const unsigned char*)map.pData;
                    for(int y=0;y<th;y+=scale) for(int x=0;x<tw;x+=scale) {
                        unsigned sum[4]={};
                        for(int j=0;j<scale;j++) for(int i2=0;i2<scale;i2++) {
                            auto rgb=data+(y+j+2)*map.RowPitch+(x+i2+2)*4;
                            for(int c=0;c<4;c++) sum[c]+=rgb[c];
                        }
                        auto dst=output+4*(((ty*th+y)/scale)*3840+(tx*tw+x)/scale);
                        for(int c=0;c<4;c++) dst[c]=(sum[c]+scale*scale/2)/(scale*scale);
                    }
                    ctx->Unmap(read.p,0);
                }
                QueryPerformanceCounter(&end);
                printf("View %d, %dx per axis, %.2fs including readback and box filter\n",
                    frame,scale,double(end.QuadPart-start.QuadPart)/freq.QuadPart);
                fflush(stdout);
                char path[80];
                snprintf(path,sizeof path,".build/uhd%d-%dx.rgba",frame,scale);
                FILE* out=fopen(path,"wb");
                if(!out || fwrite(output,4,3840*2160,out)!=3840*2160) return false;
                fclose(out);
                free(output);
            }
            continue;
        }
        const char* modes[]={"default","native","fine"};
        if(benchmark) {
            p.options[0]=float(div);
            p.style[3]=0;
        }
        const int runs=benchmark ? 28 : detail ? 3 : 1;
        for(int mode=0; mode<runs; mode++) {
            // Settle both weather textures before comparing individual
            // frames. Leave the time warp frame cold to test the preview.
            int count=(frame==3 || frame==4 || frame==9 || frame==10 ||
                       (frame>=59 && frame<=68) || frame==90 || frame==94 ||
                       frame==95 || frame==97 || frame==102) ? 24 : 1;
            int id=frame+(j>=22)+(probe>=0 ? probe+1 : 0);
            if(detail) {
                p.options[0]=mode==0 ? 2 : 1;
                p.style[1]=mode==2 ? 160 : (i==19 || frame>=88 ? 96 : 80);
                count=mode==0 ? 16 : 1;
                id=frame*100+mode*20;
            }
            if(benchmark) {
                count=mode==0 ? 24 : 1;
                id=frame*100+(mode ? 23+mode : 0);
                if (frame==27) {
                    // Constant translation across a nearby cloud bank.
                    p.camera[0]+=25;
                    p.style[1]=80;
                }
                if (budget) p.style[1]=float(budget);
                if (mode) ctx->Begin(clock.p);
            }
            for(int k=0;k<count;k++) {
                ctx->ClearRenderTargetView(target.p,sky);
                ctx->ClearDepthStencilView(dsv.p,D3D11_CLEAR_DEPTH,(i==6 || j==20 || frame==93) ? .03f : 0,0);
                SubmitFrame(id+k,(float*)&p); drawEvent(id+k);
                if(strncmp(message,"Rendering",9)) return false;
            }
            if(benchmark && mode) ctx->End(clock.p);
            if(frame>=90 && !strstr(message,frame==99 || frame==100 ? "mode transition" : "mode orbit")) {
                strcpy(message,"Incorrect orbital handoff"); return false;
            }
            if(detail && mode!=0 && !strstr(message,"1920x1080 -> 1920x1080")) return false;
            Ref<ID3D11RenderTargetView> check;
            ctx->OMGetRenderTargets(1,&check.p,nullptr);
            if(check.p!=target.p) { strcpy(message,"Leaked render state"); return false; }
            if(j>=1 && j<16) continue;
            ctx->CopyResource(read.p,color.p);
            D3D11_MAPPED_SUBRESOURCE map;
            CHECK(ctx->Map(read.p,0,D3D11_MAP_READ,0,&map));
            // Map above waits for GPU completion. Timestamps exclude readback.
            if(benchmark) {
                if(mode) {
                    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT data;
                    UINT64 t[7];
                    if(ctx->GetData(clock.p,&data,sizeof data,0)!=S_OK || data.Disjoint) return false;
                    for(int k=0;k<7;k++)
                        if(ctx->GetData(stamps[k].p,&t[k],sizeof(UINT64),0)!=S_OK) return false;
                    if(mode>=10) {
                        printf("%d %d %d",budget,div,frame);
                        // sun | trace | history | composite | light | field
                        const int a[6]={1,2,3,4,6,5}, b[6]={6,1,2,3,5,0};
                        for(int k=0;k<6;k++) printf(" %.5f",1000.*(t[a[k]]-t[b[k]])/data.Frequency);
                        puts("");
                    }
                }
                if(mode+1==runs) { puts(message); fflush(stdout); }
                if(mode+1<runs) { ctx->Unmap(read.p,0); continue; }
            }
            char path[80];
            if(sweep) snprintf(path,sizeof path,".build/steps%d-%d.rgba",budget,frame);
            else if(benchmark) snprintf(path,sizeof path,".build/bench%d-%d.rgba",div,frame);
            else if(detail) snprintf(path,sizeof path,".build/detail%d-%s.rgba",frame,modes[mode]);
            else snprintf(path,sizeof path,".build/view%d.rgba",frame);
            FILE* out=fopen(path,"wb");
            if(!out) return false;
            for(int y=0;y<h;y++) fwrite((char*)map.pData+y*map.RowPitch,4,w,out);
            fclose(out);
            ctx->Unmap(read.p,0);
        }
    }
    return true;
}
int main(int argc, char** argv) {
    int flags=-1;
    int divMask=0x1e; // default: divs 1,2,3,4 (backwards compatible)
    int reqSteps[8]={};
    int reqStepCount=0;
    bool compileOnly=false;
    const char* mode="";
    for(int i=1;i<argc;i++) {
        if(!strcmp(argv[i],"--flags") && i+1<argc) { flags=atoi(argv[++i]); continue; }
        if(!strcmp(argv[i],"--shader-cache") && i+1<argc) { SetShaderCache(argv[++i]); continue; }
        if(!strcmp(argv[i],"--compile-only")) { compileOnly=true; continue; }
        if(!strcmp(argv[i],"--divisor") && i+1<argc) {
            divMask=0;
            const char* p=argv[++i];
            while(*p) {
                int v=atoi(p);
                if(v>=1 && v<=4) divMask |= (1<<v);
                while(*p && *p!=',') ++p;
                if(*p==',') ++p;
            }
            if(!divMask) divMask=(1<<2);
            continue;
        }
        if(!strcmp(argv[i],"--steps") && i+1<argc) {
            reqStepCount=0;
            const char* p=argv[++i];
            while(*p && reqStepCount<8) {
                int v=atoi(p);
                if(v>0) reqSteps[reqStepCount++]=v;
                while(*p && *p!=',') ++p;
                if(*p==',') ++p;
            }
            continue;
        }
        mode=argv[i];
    }
    Sequence scene=Sequence::none;
    if (!strcmp(mode,"--all-seq")) scene=Sequence::all;
    if (!strcmp(mode,"--sequence")) scene=Sequence::sky;
    if (!strcmp(mode,"--limb")) scene=Sequence::limb;
    if (!strcmp(mode,"--wind")) scene=Sequence::wind;
    if (!strcmp(mode,"--near")) scene=Sequence::nearBank;
    if (!strcmp(mode,"--grazing")) scene=Sequence::grazing;
    if (!strcmp(mode,"--edge")) scene=Sequence::edge;
    if (!strcmp(mode,"--shadow")) scene=Sequence::shadow;
    if (!strcmp(mode,"--zoom")) scene=Sequence::zoom;
    if (!strcmp(mode,"--transition")) scene=Sequence::transition;
    if (!strcmp(mode,"--climb")) scene=Sequence::climb;
    if (!strcmp(mode,"--highzoom")) scene=Sequence::highZoom;
    if (!strcmp(mode,"--highlimb")) scene=Sequence::highLimb;
    if (!strcmp(mode,"--handoff")) scene=Sequence::handoff;
    bool sweep=!strcmp(mode,"--sweep");
    int motion=!strcmp(mode,"--motion") ? 1 : !strcmp(mode,"--flight") ? 2 :
               !strcmp(mode,"--consistency") ? 3 : !strcmp(mode,"--sampling") ? 5 :
               (!strcmp(mode,"--consistency-fast") || !strcmp(mode,"--consistency32")) ? 4 : 0;
    bool ok=run(!strcmp(mode,"--detail"), !strcmp(mode,"--uhd"),
                scene!=Sequence::none || sweep || !strcmp(mode,"--benchmark") || motion,sweep,scene,flags,motion,
                divMask,reqSteps,reqStepCount,compileOnly);
    puts(message);
    return !ok;
}
