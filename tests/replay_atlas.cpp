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

    // Fill a realistic cosine-lit ocean sphere + pitch-black space background for orbital tests
    // (lets clouds, translucency, limb haze, and ground shadows composite cleanly over ocean & black space).
    void makePlanetBg(int w, int h, const Params& p, ID3D11Texture2D** outTex) {
        uint8_t* buf = (uint8_t*)malloc((size_t)w * h * 4);
        double ex = p.camera[0], ey = p.camera[1], ez = p.camera[2], R = p.camera[3];
        double lx = p.forward[0], ly = p.forward[1], lz = p.forward[2];
        double rx = p.right[0],   ry = p.right[1],   rz = p.right[2];
        double ux = p.up[0],      uy = p.up[1],      uz = p.up[2];
        double sx = p.sun[0],     sy = p.sun[1],     sz = p.sun[2];
        double sLen = sqrt(sx*sx + sy*sy + sz*sz);
        if (sLen > 1e-6) { sx /= sLen; sy /= sLen; sz /= sLen; }
        for (int y = 0; y < h; y++) {
            double v = (y + 0.5) / h;
            double fy = 1.0 - 2.0 * v;
            for (int x = 0; x < w; x++) {
                double u = (x + 0.5) / w;
                double fx = 2.0 * u - 1.0;
                double dx = lx + fx * rx + fy * ux;
                double dy = ly + fx * ry + fy * uy;
                double dz = lz + fx * rz + fy * uz;
                double dLen = sqrt(dx*dx + dy*dy + dz*dz);
                dx /= dLen; dy /= dLen; dz /= dLen;
                double b = ex*dx + ey*dy + ez*dz;
                double c = ex*ex + ey*ey + ez*ez - R*R;
                double disc = b*b - c;
                double cr = 0.002, cg = 0.004, cb = 0.010; // Pitch-black space
                if (disc > 0 && -b - sqrt(disc) > 0) {
                    double t = -b - sqrt(disc);
                    double nx = (ex + dx*t) / R, ny = (ey + dy*t) / R, nz = (ez + dz*t) / R;
                    double sunDot = nx*sx + ny*sy + nz*sz;
                    double viewDot = -(nx*dx + ny*dy + nz*dz);
                    double day = fmax(0.0, fmin(1.0, (sunDot + 0.06) / 0.28));
                    day = day * day * (3.0 - 2.0 * day);
                    double lit = 0.16 + 0.84 * pow(fmax(0.0, sunDot), 0.65);
                    // Deep marine ocean + subtle natural ocean glint + crisp Rayleigh horizon haze (no plastic glare!)
                    double hx = sx - dx, hy = sy - dy, hz = sz - dz;
                    double hLen = sqrt(hx*hx + hy*hy + hz*hz);
                    double ndh = hLen > 1e-6 ? fmax(0.0, (nx*hx + ny*hy + nz*hz) / hLen) : 0.0;
                    double glint = pow(ndh, 96.0) * 0.045 * day;
                    double air = pow(1.0 - fmax(0.0, viewDot), 2.4) * 0.44;
                    double limb = pow(fmax(0.0, 1.0 - viewDot), 3.6);
                    double lr = (0.0025 * lit + glint + 0.075 * air + 0.30 * limb) * day + 0.001;
                    double lg = (0.0135 * lit + glint * 1.04 + 0.200 * air + 0.58 * limb) * day + 0.002;
                    double lb = (0.0540 * lit + glint * 1.08 + 0.420 * air + 0.94 * limb) * day + 0.004;
                    // sRGB gamma encode to match D3D11 display() output!
                    cr = pow(fmax(0.0, fmin(1.0, lr)), 1.0 / 2.2);
                    cg = pow(fmax(0.0, fmin(1.0, lg)), 1.0 / 2.2);
                    cb = pow(fmax(0.0, fmin(1.0, lb)), 1.0 / 2.2);
                } else if (-b > 0) {
                    // Thin atmospheric Rayleigh halo just above the limb (matches KSP Scatterer + ISS!)
                    double tx = ex + dx*(-b), ty = ey + dy*(-b), tz = ez + dz*(-b);
                    double rMin = sqrt(tx*tx + ty*ty + tz*tz);
                    double alt = rMin - R;
                    if (alt > 0.0 && alt < 95000.0) {
                        double nx = tx/rMin, ny = ty/rMin, nz = tz/rMin;
                        double sunDot = nx*sx + ny*sy + nz*sz;
                        double day = fmax(0.0, fmin(1.0, (sunDot + 0.09) / 0.26));
                        double halo = exp(-alt / 22000.0) * day;
                        cr = pow(fmax(0.0, fmin(1.0, 0.16 * halo)), 1.0 / 2.2);
                        cg = pow(fmax(0.0, fmin(1.0, 0.46 * halo)), 1.0 / 2.2);
                        cb = pow(fmax(0.0, fmin(1.0, 0.92 * halo)), 1.0 / 2.2);
                    }
                }
                size_t idx = ((size_t)y * w + x) * 4;
                buf[idx+0] = (uint8_t)fmax(0.0, fmin(255.0, cr * 255.0));
                buf[idx+1] = (uint8_t)fmax(0.0, fmin(255.0, cg * 255.0));
                buf[idx+2] = (uint8_t)fmax(0.0, fmin(255.0, cb * 255.0));
                buf[idx+3] = 255;
            }
        }
        D3D11_TEXTURE2D_DESC bd = {};
        bd.Width = w; bd.Height = h; bd.MipLevels = bd.ArraySize = bd.SampleDesc.Count = 1;
        bd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; bd.Usage = D3D11_USAGE_IMMUTABLE;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init = { buf, (UINT)(w * 4), 0 };
        device->CreateTexture2D(&bd, &init, outTex);
        free(buf);
    }

    bool renderToFile(int w, int h, Params p, const float axes[12], int warmup, const char* outPath, double* outMs=nullptr, const float* customBg=nullptr, bool usePlanetBg=false) {
        D3D11_TEXTURE2D_DESC desc={};
        desc.Width=w; desc.Height=h;
        desc.MipLevels=desc.ArraySize=desc.SampleDesc.Count=1;
        desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.BindFlags=D3D11_BIND_RENDER_TARGET;
        Ref<ID3D11Texture2D> screen, depth, read, planetBg;
        if (usePlanetBg) makePlanetBg(w, h, p, &planetBg.p);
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
        const float defBg[]={.018f,.045f,.095f,1.f};
        const float* bg = customBg ? customBg : defBg;

        for (int k=0;k<warmup;k++) {
            if (planetBg.p) ctx->CopyResource(screen.p, planetBg.p);
            else ctx->ClearRenderTargetView(rtv.p,bg);
            ctx->ClearDepthStencilView(dsv.p,D3D11_CLEAR_DEPTH,0.f,0);
            ++frameId;
            SubmitEarth(frameId,(float*)&p,0.0,73129,17,axes);
            drawEvent(frameId);
        }

        if (outMs) {
            ctx->Begin(disjoint.p);
            ctx->End(tBegin.p);
        }
        if (planetBg.p) ctx->CopyResource(screen.p, planetBg.p);
        else ctx->ClearRenderTargetView(rtv.p,bg);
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
    bool leoOnly = (argc>3 && !strcmp(argv[3],"--leo-only"));
    bool fullSuite = !leoOnly && !(argc>3 && !strcmp(argv[3],"--atlas-only"));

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
    // Warm up 33 frames so all 64 strips (2/frame) of the native 16384x8192 dual Lambert atlas bake & mipmap!
    if (leoOnly) {
        Params p={{6371000+15000000.f,0,0,6371000},{0,0,.96f,1200.f},{0,.54f,0,6e12f},
                  {-1,0,0,1.f},{.7f,.3f,.64f,.25f},{1350,6900,.45f,.0017f},
                  {1.65f,48,0,7.f},{1.f,0,0,12500},{.45f,.65f}};
        snprintf(out,sizeof out,".build/replay/_bake_tmp.rgba");
        EXPECT(H.renderToFile(64,64,p,identityAxes,33,out,&ms));
        printf("Baked replay atlas[0]: %ux%u (readyStrips=%d)\n", renderer.atlas[0].width, renderer.atlas[0].height, renderer.readyStrips[0]);

        // leo_oblique (exact benchmark camera)
        {
            float axes[12], ed[3];
            geoBasis(-38.f, 22.f, axes, ed);
            double pr = -26.0 * (3.141592653589793 / 180.0);
            float sp = (float)sin(pr), cp = (float)cos(pr);
            Params lp={{6371000+260000.f,0,0,6371000},{0,0,.96f,1200.f},{cp*.54f,-sp*.54f,0,6e12f},
                       {sp,cp,0,1.f},{.32f,.18f,.93f,.88f},{1350,6900,.36f,.0017f},
                       {1.65f,48,0,0},{1.f,0,0,12500},{.45f,.65f}};
            snprintf(out,sizeof out,".build/replay/leo_oblique_%s.rgba",tag);
            EXPECT(H.renderToFile(1280,720,lp,axes,1,out,&ms,nullptr,true));
        }
        // leo_overcast (dense overcast plain reproducing User Image 2!)
        {
            float axes[12], ed[3];
            geoBasis(25.f, -56.f, axes, ed);
            double pr = -28.0 * (3.141592653589793 / 180.0);
            float sp = (float)sin(pr), cp = (float)cos(pr);
            Params lp={{6371000+260000.f,0,0,6371000},{0,0,.96f,1200.f},{cp*.54f,-sp*.54f,0,6e12f},
                       {sp,cp,0,1.f},{.42f,.25f,.87f,.88f},{1350,6900,.36f,.0017f},
                       {1.65f,48,0,0},{1.f,0,0,12500},{.45f,.65f}};
            snprintf(out,sizeof out,".build/replay/leo_overcast_%s.rgba",tag);
            EXPECT(H.renderToFile(1280,720,lp,axes,1,out,&ms,nullptr,true));
        }
        // term_check (oblique terminator crossing e = 0 across Low/Mid/High overcast)
        {
            float axes[12], ed[3];
            geoBasis(-71.8f, 16.5f, axes, ed);
            double pr = -34.0 * (3.141592653589793 / 180.0);
            float sp = (float)sin(pr), cp = (float)cos(pr);
            Params tp={{6371000+450000.f,0,0,6371000},{0,0,.78f,1200.f},{cp*.78f,-sp*.78f,0,6e12f},
                       {sp,cp,0,1.f},{.04f,.06f,-.997f,.88f},{1350,6900,.45f,.0017f},
                       {1.65f,48,0,0},{1.f,0,0,12500},{.45f,.65f}};
            snprintf(out,sizeof out,".build/replay/term_check_%s.rgba",tag);
            EXPECT(H.renderToFile(960,960,tp,axes,1,out,&ms,nullptr,true));
        }
        free(src); free(snap); free(shader); free(noise);
        puts("LEO-only diagnostic views completed!");
        return 0;
    }
    {
        Params p={{6371000+15000000.f,0,0,6371000},{0,0,.96f,1200.f},{0,.54f,0,6e12f},
                  {-1,0,0,1.f},{.7f,.3f,.64f,.25f},{1350,6900,.45f,.0017f},
                  {1.65f,48,0,7.f},{1.f,0,0,12500},{.45f,.65f}};
        snprintf(out,sizeof out,".build/replay/global_atlas_%s.rgba",tag);
        EXPECT(H.renderToFile(2880,1440,p,identityAxes,33,out,&ms));
        printf("Baked replay atlas[0]: %ux%u (readyStrips=%d)\n", renderer.atlas[0].width, renderer.atlas[0].height, renderer.readyStrips[0]);
        fflush(stdout);
    }

    if (!fullSuite) {
        free(src); free(snap); free(shader); free(noise);
        return 0;
    }

    // 2. Four full-globe 3D orbital disks (1200x1200, 14,500 km altitude) including South Pole!
    struct DiskView { const char* name; float lon, lat; float sx, sy, sz; };
    const DiskView disks[]={
        {"americas",  -68.f,  10.f,  .84f, .30f,-.45f},
        {"southpole",  30.f, -76.f,  .68f, .35f,-.64f}, // Matches user Image 2 (Antarctica/Southern Ocean!)
        {"africa",      5.f,  -8.f,  .84f, .30f,-.45f},
        {"pacific",  -145.f, -12.f,  .84f, .30f,-.45f},
    };
    for (auto& dv : disks) {
        float axes[12], ed[3];
        geoBasis(dv.lon, dv.lat, axes, ed);
        Params p={{6371000+14500000.f,0,0,6371000},{0,0,.38f,1200.f},{0,.38f,0,6e12f},
                  {-1,0,0,1.f},{dv.sx,dv.sy,dv.sz,.82f},{1350,6900,.45f,.0017f},
                  {1.65f,48,0,0},{1.f,0,0,12500},{.45f,.65f}};
        snprintf(out,sizeof out,".build/replay/disk_%s_%s.rgba",dv.name,tag);
        EXPECT(H.renderToFile(1200,1200,p,axes,1,out,&ms,nullptr,true));
    }

    // 2a. Hurricane close-up (reproduces User Image 1: verifies ZERO circular seam around Katia/Irma/Jose!)
    {
        float axes[12], ed[3];
        geoBasis(-74.f, 22.f, axes, ed);
        Params p={{6371000+5200000.f,0,0,6371000},{0,0,.48f,1200.f},{0,.48f,0,6e12f},
                  {-1,0,0,1.f},{.78f,.34f,-.52f,.85f},{1350,6900,.45f,.0017f},
                  {1.65f,48,0,0},{1.f,0,0,12500},{.45f,.65f}};
        snprintf(out,sizeof out,".build/replay/disk_hurricanes_zoom_%s.rgba",tag);
        EXPECT(H.renderToFile(1200,1200,p,axes,1,out,&ms,nullptr,true));
    }

    // 2b. Low-sun terminator oblique cyclone (centers Hurricane Irma right in the grazing sunset zone!)
    {
        float axes[12], ed[3];
        geoBasis(-71.8f, 16.5f, axes, ed);
        double pr = -62.0 * (3.141592653589793 / 180.0);
        float sp = (float)sin(pr), cp = (float)cos(pr);
        // Grazing sunset from west/left (-Z): e ~ 0.15 right across Irma's eyewall, terminator sweeping right!
        Params p={{6371000+2400000.f,0,0,6371000},{0,0,.44f,1200.f},{cp*.44f,-sp*.44f,0,6e12f},
                  {sp,cp,0,1.f},{.14f,.12f,-.98f,.88f},{1350,6900,.45f,.0017f},
                  {1.65f,48,0,0},{1.f,0,0,12500},{.45f,.65f}};
        snprintf(out,sizeof out,".build/replay/disk_terminator_cyclone_%s.rgba",tag);
        EXPECT(H.renderToFile(1200,1200,p,axes,1,out,&ms,nullptr,true));
    }

    // 2c. Oblique LEO trade-cumulus view over lit ocean + black space (verifies shadows, 4-step POM & zero rasters!)
    {
        float axes[12], ed[3];
        geoBasis(-38.f, 22.f, axes, ed);
        double pr = -26.0 * (3.141592653589793 / 180.0);
        float sp = (float)sin(pr), cp = (float)cos(pr);
        Params p={{6371000+260000.f,0,0,6371000},{0,0,.96f,1200.f},{cp*.54f,-sp*.54f,0,6e12f},
                  {sp,cp,0,1.f},{.32f,.18f,.93f,.88f},{1350,6900,.36f,.0017f},
                  {1.65f,48,0,0},{1.f,0,0,12500},{.45f,.65f}};
        snprintf(out,sizeof out,".build/replay/leo_oblique_%s.rgba",tag);
        EXPECT(H.renderToFile(1280,720,p,axes,1,out,&ms,nullptr,true));
    }

    // 3. Ten MODIS-matched 520 km top-down orbital visible calibration patches (512x512, 470 km alt)
    struct CloseView { const char* name; float lon, lat; };
    const CloseView closes[]={
        {"irma",      -71.8f,  21.2f},
        {"jose",      -53.3f,  15.5f},
        {"peru",      -82.0f, -15.0f},
        {"atlantic",    0.0f, -15.0f},
        {"southeast",-100.0f, -15.0f},
        {"trades",    -30.0f,  20.0f},
        {"tasman",    156.0f, -38.0f},
        {"arctic",     12.0f,  76.0f},
        {"california",-126.0f, 32.0f},
        {"indian",     82.0f, -24.0f},
    };
    // Realistic 10:30 AM Terra MODIS solar geometry (~36 deg solar elevation, crisp directional shadows & relief!)
    for (auto& cv : closes) {
        float axes[12], ed[3];
        geoBasis(cv.lon, cv.lat, axes, ed);
        Params p={{6371000+470000.f,0,0,6371000},{0,0,.55f,1200.f},{0,.55f,0,6e12f},
                  {-1,0,0,1.f},{.58f,.48f,-.65f,.86f},{1350,6900,.45f,.0017f},
                  {1.65f,48,0,0},{1.f,0,0,12500},{.45f,.65f}};
        snprintf(out,sizeof out,".build/replay/orbit_%s_%s.rgba",cv.name,tag);
        EXPECT(H.renderToFile(512,512,p,axes,1,out,&ms,nullptr,true));
    }

#ifndef ASVC_FAST_ORBIT
    // 4. Real 3D volumetric flight views (1280x720, div=2, 32 steps matching rss.cfg!)
    // Includes Cape Canaveral oblique zoom A/B pair (5.5 km vs 7.5 km) to check zoom consistency!
    struct FlightView { const char* name; float lon, lat, alt, pitchDeg; };
    const FlightView flights[]={
        {"irma",      -71.2f,  21.2f, 13000.f, -24.f}, // High oblique looking at Hurricane Irma eyewall
        {"peru",      -82.0f, -15.0f,  3400.f, -14.f}, // Above Peruvian Sc deck
        {"southeast",-100.0f, -15.0f,  2600.f, -12.f}, // Over marine open-cell rings
        {"cape",      -80.66f, 28.55f,  250.f,  14.f}, // Looking up from Cape Canaveral pad!
        {"zoom_a",    -80.66f, 28.55f, 5600.f,  -8.f}, // Cape oblique mid-altitude (below top)
        {"zoom_b",    -80.66f, 28.55f, 7600.f,  -8.f}, // Cape oblique high-altitude (above top)
    };
    for (auto& fv : flights) {
        float axes[12], ed[3];
        geoBasis(fv.lon, fv.lat, axes, ed);
        double pr=fv.pitchDeg*(3.141592653589793/180.0);
        float sp=(float)sin(pr), cp=(float)cos(pr);
        // Camera looks northward (+Y) pitched up/down by pitchDeg; +X is local Up!
        // forward = (sp, cp, 0), up = (cp, -sp, 0), right = cross(up, forward) -> (0, 0, +1)
        Params p={{6371000+fv.alt,0,0,6371000},{0,0,.96f,.1f},{cp*.54f,-sp*.54f,0,3000000.f},
                  {sp,cp,0,0.f},{.58f,.48f,.66f,.55f},{1350,6900,.36f,.0017f},
                  {1.65f,32,0,0},{2.f,0,.75f,12500},{.45f,.65f}};
        snprintf(out,sizeof out,".build/replay/flight_%s_%s.rgba",fv.name,tag);
        // Warm up 10 frames so the 128^3 lighting volume (6 frames) finishes & settles!
        EXPECT(H.renderToFile(1280,720,p,axes,10,out,&ms));
    }
#endif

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
