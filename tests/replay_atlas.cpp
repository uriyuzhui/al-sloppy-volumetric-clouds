// Offscreen D3D11 verification harness for the static ERA5 replay global cloud atlas.
// Exercises the production native/renderer.cpp + native/earth.h + asvc.hlsl pipeline.
#include "../native/renderer.cpp"

#define EXPECT(test) do { if (!(test)) { fprintf(stderr,"Replay atlas check failed at %d: %s\n",__LINE__,#test); return 1; } } while(0)

static char* loadFile(const char* path, long* outSize=nullptr) {
    FILE* f=fopen(path,"rb");
    if (!f) { perror(path); exit(1); }
    fseek(f,0,SEEK_END);
    long n=ftell(f);
    rewind(f);
    char* data=(char*)calloc(n+1,1);
    if (!data || fread(data,1,n,f)!=size_t(n)) { fprintf(stderr,"Read failed: %s\n",path); exit(1); }
    fclose(f);
    if (outSize) *outSize=n;
    return data;
}

static void geoBasis(float lonDeg, float latDeg, float outAxes[12], float eyeDir[3]) {
    // Place the camera along +X (6371km + h, 0, 0) in moving camera coordinates,
    // and rotate the geographic axes so (lonDeg, latDeg) lies directly under +X!
    // asvc.hlsl geographic(n) = (dot(n, lon0), dot(n, north), dot(n, lon90)).
    // We want geographic(+X) = gCenter = (cos(lat)*cos(lon), sin(lat), cos(lat)*sin(lon)),
    // geographic(+Y) = gNorth, geographic(+Z) = gEast.
    // So the 3x3 matrix M with columns (gCenter, gNorth, gEast) has rows (lon0, north, lon90)!
    double lon=lonDeg*(3.141592653589793/180.0);
    double lat=latDeg*(3.141592653589793/180.0);
    double cl=cos(lat), sl=sin(lat), co=cos(lon), so=sin(lon);
    // Geographic unit vectors at target (lon, lat):
    double gx[3]={ cl*co, sl,  cl*so}; // radial up at target -> camera +X
    double gy[3]={-sl*co, cl, -sl*so}; // local north at target -> camera +Y
    double gz[3]={   -so, 0.,     co}; // local east  at target -> camera +Z
    // Rows of M are longitudeZero (idx 0), northPole (idx 1), longitudeEast (idx 2):
    for (int r=0;r<3;r++) {
        outAxes[r*4+0]=(float)gx[r];
        outAxes[r*4+1]=(float)gy[r];
        outAxes[r*4+2]=(float)gz[r];
        outAxes[r*4+3]=0.f;
    }
    eyeDir[0]=1.f; eyeDir[1]=0.f; eyeDir[2]=0.f;
}

struct Harness {
    Ref<ID3D11Device> device;
    Ref<ID3D11DeviceContext> ctx;
    Ref<ID3D11Query> disjoint, tBegin, tEnd;
    int frameId=0;

    bool init() {
        D3D_FEATURE_LEVEL lvl;
        CHECK(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,0,nullptr,0,D3D11_SDK_VERSION,
                                &device.p,&lvl,&ctx.p));
        D3D11_QUERY_DESC q={D3D11_QUERY_TIMESTAMP_DISJOINT,0};
        CHECK(device->CreateQuery(&q,&disjoint.p));
        q.Query=D3D11_QUERY_TIMESTAMP;
        CHECK(device->CreateQuery(&q,&tBegin.p));
        CHECK(device->CreateQuery(&q,&tEnd.p));
        return true;
    }

    bool renderToFile(int w, int h, Params p, const float axes[12], int warmup, const char* outPath, double* outMs=nullptr) {
        D3D11_TEXTURE2D_DESC desc={};
        desc.Width=w; desc.Height=h;
        desc.MipLevels=desc.ArraySize=desc.SampleDesc.Count=1;
        desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.BindFlags=D3D11_BIND_RENDER_TARGET;
        Ref<ID3D11Texture2D> screen, depth, read;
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

        ctx->OMSetRenderTargets(1,&rtv.p,dsv.p);
        const float bg[]={.018f,.045f,.095f,1.f};

        for (int k=0;k<warmup;k++) {
            ctx->ClearRenderTargetView(rtv.p,bg);
            ctx->ClearDepthStencilView(dsv.p,D3D11_CLEAR_DEPTH,0.f,0);
            ++frameId;
            SubmitEarth(frameId,(float*)&p,0.0,73129,17,axes);
            drawEvent(frameId);
        }

        if (outMs) {
            ctx->Begin(disjoint.p);
            ctx->End(tBegin.p);
        }
        ctx->ClearRenderTargetView(rtv.p,bg);
        ctx->ClearDepthStencilView(dsv.p,D3D11_CLEAR_DEPTH,0.f,0);
        ++frameId;
        SubmitEarth(frameId,(float*)&p,0.0,73129,17,axes);
        drawEvent(frameId);
        if (outMs) {
            ctx->End(tEnd.p);
            ctx->End(disjoint.p);
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT freq={};
            UINT64 a=0,b=0;
            while (ctx->GetData(disjoint.p,&freq,sizeof freq,0)==S_FALSE) Sleep(1);
            while (ctx->GetData(tBegin.p,&a,sizeof a,0)==S_FALSE) Sleep(1);
            while (ctx->GetData(tEnd.p,&b,sizeof b,0)==S_FALSE) Sleep(1);
            *outMs = (!freq.Disjoint && freq.Frequency) ? 1000.0*double(b-a)/double(freq.Frequency) : -1.0;
        }

        if (strncmp(message,"Rendering",9)!=0) {
            fprintf(stderr,"Draw failed (%s): %s\n",outPath,message);
            return false;
        }
        ctx->CopyResource(read.p,screen.p);
        D3D11_MAPPED_SUBRESOURCE pix={};
        CHECK(ctx->Map(read.p,0,D3D11_MAP_READ,0,&pix));
        FILE* f=fopen(outPath,"wb");
        if (!f) { perror(outPath); return false; }
        for (int y=0;y<h;y++) {
            auto* row=(uint8_t*)pix.pData+y*pix.RowPitch;
            fwrite(row,4,w,f);
        }
        fclose(f);
        ctx->Unmap(read.p,0);
        printf("%-36s %4dx%-4d  %6.2f ms  %s\n", outPath, w, h, outMs ? *outMs : 0.0, message);
        fflush(stdout);
        return true;
    }
};

int main(int argc, char** argv) {
    const char* snapPath = argc>1 ? argv[1] : ".build/replay/snapshot_720x360.bin";
    const char* tag = argc>2 ? argv[2] : "720";
    bool fullSuite = !(argc>3 && !strcmp(argv[3],"--atlas-only"));

    Harness H;
    EXPECT(H.init());

    // Create tiny anchor texture for SetupEarth
    D3D11_TEXTURE2D_DESC td={};
    td.Width=td.Height=64; td.MipLevels=td.ArraySize=td.SampleDesc.Count=1;
    td.Format=DXGI_FORMAT_R8G8B8A8_UNORM; td.BindFlags=D3D11_BIND_RENDER_TARGET;
    Ref<ID3D11Texture2D> anchor;
    EXPECT(SUCCEEDED(H.device->CreateTexture2D(&td,nullptr,&anchor.p)));

    long noiseSz=0, shaderSz=0, snapSz=0;
    char* noise = loadFile("../ksp-volumetric-clouds/.build/billow.raw", &noiseSz);
    EXPECT(noiseSz == 128*128*128*4);
    char* shader = loadFile("GameData/AlSloppyVolumetricClouds/PluginData/asvc.hlsl", &shaderSz);
    char* snap = loadFile(snapPath, &snapSz);

    size_t srcLen = (size_t)shaderSz + 64;
    char* src = (char*)malloc(srcLen);
    snprintf(src, srcLen, "#define ASVC_EARTH 1\n%s", shader);

    if (!SetupEarth(anchor.p, noise, src, (const uint8_t*)snap, (int)snapSz)) {
        fprintf(stderr,"SetupEarth failed: %s\n",message);
        return 1;
    }
    printf("Loaded ASVR snapshot %s (%ld bytes, %ux%u, %u storms)\n",
           snapPath, snapSz, renderer.earth->replayW, renderer.earth->replayH, renderer.earth->stormCount);

    const float identityAxes[12]={1,0,0,0, 0,1,0,0, 0,0,1,0};
    double ms=0;
    char out[256];

    // 1. Full global equirectangular cloud atlas (2880x1440 via DirectOrbit style.w=7)
    {
        Params p={{6371000+15000000.f,0,0,6371000},{0,0,.96f,1200.f},{0,.54f,0,6e12f},
                  {-1,0,0,1.f},{.7f,.3f,.64f,.25f},{1350,6900,.45f,.0017f},
                  {1.65f,48,0,7.f},{1.f,0,0,12500},{.45f,.65f}};
        snprintf(out,sizeof out,".build/replay/global_atlas_%s.rgba",tag);
        EXPECT(H.renderToFile(2880,1440,p,identityAxes,1,out,&ms));
    }

    if (!fullSuite) {
        free(src); free(snap); free(shader); free(noise);
        return 0;
    }

    // 2. Three full-globe 3D orbital disks (1200x1200, 14,500 km altitude)
    // First disk warms up 13 frames so all 12 strips of the 3072x1536 global Lambert atlas bake once & stay cached!
    struct DiskView { const char* name; float lon, lat; int warmup; };
    const DiskView disks[]={
        {"americas", -68.f,  10.f, 13},
        {"africa",     5.f,  -8.f,  1},
        {"pacific", -145.f, -12.f,  1},
    };
    for (auto& dv : disks) {
        float axes[12], ed[3];
        geoBasis(dv.lon, dv.lat, axes, ed);
        // Sun slightly west-north of camera for crisp 3D relief shading across the globe
        Params p={{6371000+14500000.f,0,0,6371000},{0,0,.38f,1200.f},{0,.38f,0,6e12f},
                  {-1,0,0,1.f},{.84f,.30f,-.45f,.45f},{1350,6900,.45f,.0017f},
                  {1.65f,48,0,0},{1.f,0,0,12500},{.45f,.65f}};
        snprintf(out,sizeof out,".build/replay/disk_%s_%s.rgba",dv.name,tag);
        EXPECT(H.renderToFile(1200,1200,p,axes,dv.warmup,out,&ms));
    }

    // 3. Six close-up orbital regime views (768x768, 420 km altitude, ~6-deg footprint)
    struct CloseView { const char* name; float lon, lat; };
    const CloseView closes[]={
        {"irma",      -71.8f,  21.2f},
        {"peru",      -82.0f, -15.0f},
        {"atlantic",    0.0f, -15.0f},
        {"southeast",-100.0f, -15.0f},
        {"trades",    -30.0f,  20.0f},
        {"tasman",    156.0f, -38.0f},
    };
    for (auto& cv : closes) {
        float axes[12], ed[3];
        geoBasis(cv.lon, cv.lat, axes, ed);
        Params p={{6371000+420000.f,0,0,6371000},{0,0,.55f,1200.f},{0,.55f,0,6e12f},
                  {-1,0,0,1.f},{.72f,.42f,-.55f,.55f},{1350,6900,.45f,.0017f},
                  {1.65f,48,0,0},{1.f,0,0,12500},{.45f,.65f}};
        snprintf(out,sizeof out,".build/replay/orbit_%s_%s.rgba",cv.name,tag);
        EXPECT(H.renderToFile(768,768,p,axes,1,out,&ms));
    }

    // 4. Four real 3D volumetric flight views (1280x720, div=2, 48 steps, Stage 1 lighting volume!)
    struct FlightView { const char* name; float lon, lat, alt, pitchDeg; };
    const FlightView flights[]={
        {"irma",      -71.2f,  21.2f, 13000.f, -24.f}, // High oblique looking at Hurricane Irma eyewall
        {"peru",      -82.0f, -15.0f,  3400.f, -14.f}, // Above Peruvian Sc deck
        {"southeast",-100.0f, -15.0f,  2600.f, -12.f}, // Over marine open-cell rings
        {"cape",      -80.66f, 28.55f,  250.f,  14.f}, // Looking up from Cape Canaveral pad!
    };
    for (auto& fv : flights) {
        float axes[12], ed[3];
        geoBasis(fv.lon, fv.lat, axes, ed);
        double pr=fv.pitchDeg*(3.141592653589793/180.0);
        float sp=(float)sin(pr), cp=(float)cos(pr);
        // Camera looks northward (+Y) pitched up/down by pitchDeg; +X is local Up!
        // forward = (sp, cp, 0), up = (cp, -sp, 0), right = cross(up, forward) -> (0, 0, +1)
        Params p={{6371000+fv.alt,0,0,6371000},{0,0,.96f,.1f},{cp*.54f,-sp*.54f,0,3000000.f},
                  {sp,cp,0,0.f},{.58f,.48f,.66f,.55f},{1200,6800,.45f,.0017f},
                  {1.65f,48,0,0},{2.f,0,.75f,12500},{.45f,.65f}};
        snprintf(out,sizeof out,".build/replay/flight_%s_%s.rgba",fv.name,tag);
        // Warm up 10 frames so the 128^3 lighting volume (8 frames) finishes & settles!
        EXPECT(H.renderToFile(1280,720,p,axes,10,out,&ms));
    }

    // 5. Also test compact 360x180 production snapshot without recompiling shaders!
    if (argc > 3 && strcmp(argv[3], "--atlas-only") != 0) {
        long snap2Sz = 0;
        char* snap2 = loadFile(argv[3], &snap2Sz);
        const char* tag2 = argc > 4 ? argv[4] : "360";
        auto* nextEarth = new (malloc(sizeof(EarthProvider))) EarthProvider;
        EXPECT(nextEarth->init(H.device.p, snap2, (int)snap2Sz));
        renderer.clearEarth();
        renderer.earth = nextEarth;
        renderer.epoch[0] = renderer.epoch[1] = INT64_MIN;
        printf("Swapped ASVR snapshot %s (%ld bytes, %ux%u, %u storms)\n",
               argv[3], snap2Sz, renderer.earth->replayW, renderer.earth->replayH, renderer.earth->stormCount);
        Params p={{6371000+15000000.f,0,0,6371000},{0,0,.96f,1200.f},{0,.54f,0,6e12f},
                  {-1,0,0,1.f},{.7f,.3f,.64f,.25f},{1350,6900,.45f,.0017f},
                  {1.65f,48,0,7.f},{1.f,0,0,12500},{.45f,.65f}};
        snprintf(out,sizeof out,".build/replay/global_atlas_%s.rgba",tag2);
        EXPECT(H.renderToFile(2880,1440,p,identityAxes,1,out,&ms));
        free(snap2);
    }

    free(src); free(snap); free(shader); free(noise);
    puts("All replay global atlas and flight checks passed!");
    return 0;
}
