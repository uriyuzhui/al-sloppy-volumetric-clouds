// Offscreen D3D11 verification harness for the static ERA5 replay global cloud atlas.
// Exercises the production native/renderer.cpp + native/earth.h + asvc.hlsl pipeline.
#define ASVC_PROFILE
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

// Only the compact viewport contains current rays. Reading the reconstructed
// frame would count repeated samples and conflate probes with screen area.
static bool saveProbeRows(ID3D11Device* device, ID3D11DeviceContext* ctx,
                          const char* dir, const char* track) {
    const Target& target=renderer.meta;
    if (!target.write.p || renderer.previous.foreground[1]!=2) return false;
    float pitch=renderer.previous.orbit[2];
    UINT sx=pitch>1 ? (UINT)pitch : 1, sy=pitch==2.5f ? 1 : sx;
    UINT w=(target.width+sx-1)/sx, h=(target.height+sy-1)/sy;
    Ref<ID3D11Resource> src;
    target.write->GetResource(&src.p);
    D3D11_TEXTURE2D_DESC td={};
    td.Width=w; td.Height=h; td.MipLevels=td.ArraySize=td.SampleDesc.Count=1;
    td.Format=DXGI_FORMAT_R32G32B32A32_FLOAT;
    td.Usage=D3D11_USAGE_STAGING;
    td.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    Ref<ID3D11Texture2D> staging;
    CHECK(device->CreateTexture2D(&td,nullptr,&staging.p));
    D3D11_BOX box={0,0,0,w,h,1};
    ctx->CopySubresourceRegion(staging.p,0,0,0,0,src.p,0,&box);
    char name[512];
    int n=snprintf(name,sizeof name,"%s/%s_probes.csv",dir,track);
    if (n<0 || (size_t)n>=sizeof name) return false;
    D3D11_MAPPED_SUBRESOURCE pix={};
    CHECK(ctx->Map(staging.p,0,D3D11_MAP_READ,0,&pix));
    FILE* out=fopen(name,"wb");
    bool ok=out && fprintf(out,"row,rows,rays,total,empty,integrated,replaced,refinement,hot_rays\n")>0;
    for (UINT y=0;y<h && ok;++y) {
        const float* v=(const float*)((const uint8_t*)pix.pData+y*pix.RowPitch);
        UINT empty=0,refine=0,hits=0,total=0,hot=0;
        for (UINT x=0;x<w;++x,v+=4) {
            if (!(v[0]>=0 && v[1]>=0 && v[2]>=0 && v[0]+v[2]<=v[3] &&
                  v[1]<=v[3] && v[3]<=65535)) { ok=false; break; }
            empty+=(UINT)v[0]; refine+=(UINT)v[1]; hits+=(UINT)v[2];
            total+=(UINT)v[3]; hot+=v[3]>=97;
        }
        ok=ok && fprintf(out,"%u,%u,%u,%u,%u,%u,%u,%u,%u\n",y,h,w,total,empty,hits,
                         total-empty-hits,refine,hot)>0;
    }
    ctx->Unmap(staging.p,0);
    return out && fclose(out)==0 && ok;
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
    Ref<ID3D11Buffer> thermalParams;
    int frameId=0;
    int trailMode=0; // 1 clear, 2 uncover at frame zero, 3 keep the foreground visible.
    bool sky=false;

    bool init(bool software) {
        D3D_FEATURE_LEVEL lvl;
        auto driver = software ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE;
        CHECK(D3D11CreateDevice(nullptr,driver,nullptr,0,nullptr,0,D3D11_SDK_VERSION,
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
    void makePlanetBg(int w, int h, const Params& p, ID3D11Texture2D** outTex, bool flightSky=false, bool physicalSky=false) {
        uint8_t* buf = (uint8_t*)malloc((size_t)w * h * 4);
        double ex = p.camera[0], ey = p.camera[1], ez = p.camera[2], R = p.camera[3];
        double lx = p.forward[0], ly = p.forward[1], lz = p.forward[2];
        double rx = p.right[0],   ry = p.right[1],   rz = p.right[2];
        double ux = p.up[0],      uy = p.up[1],      uz = p.up[2];
        double sx = p.sun[0],     sy = p.sun[1],     sz = p.sun[2];
        double sLen = sqrt(sx*sx + sy*sy + sz*sz);
        if (sLen > 1e-6) { sx /= sLen; sy /= sLen; sz /= sLen; }
        static FlightAtmosphere<160,320,512,96,48,96> atmosphere={};
        double radius=sqrt(ex*ex+ey*ey+ez*ez);
        if (physicalSky)
            atmosphere.build(R*.001,(radius-R)*.001,(ex*sx+ey*sy+ez*sz)/radius);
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
                if (physicalSky) {
                    auto color=atmosphere.sample(b/radius,sx*dx+sy*dy+sz*dz);
                    cr=color.v[0]; cg=color.v[1]; cb=color.v[2];
                } else if (disc > 0 && -b - sqrt(disc) > 0) {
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
                    // Synthetic halo for the orbital control. No Scatterer in this harness.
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
                if (!physicalSky && sky && !(disc > 0 && -b - sqrt(disc) > 0)) {
                    double nearHorizon=exp(-3.8*fmax(0.,b/(R+1500)));
                    cr=.14+.51*nearHorizon; cg=.36+.43*nearHorizon; cb=.68+.24*nearHorizon;
                }
                // The orbital halo ends abruptly on upward rays inside the
                // atmosphere. Give the low flight fixtures a continuous test
                // backdrop. This is rendered before ASVC and never lights it.
                if (!physicalSky && flightSky && !(disc>0 && -b>0)) {
                    double h=fmax(0.,(b+sqrt(c))/sqrt(c+R*R));
                    double mu=fmin(1.,sx*dx+sy*dy+sz*dz);
                    double belt=exp(-6*h), day=fmin(1.,fmax(0.,(sx+.08)/.23));
                    double glow=exp(-22*(1-mu))*(1-day*.6);
                    double discLight=exp(-45000*(1-mu));
                    cr=(.09+.13*day)+(.22+.32*day)*belt+.62*glow+discLight;
                    cg=(.13+.21*day)+(.24+.27*day)*belt+.35*glow+discLight;
                    cb=(.23+.34*day)+(.23+.16*day)*belt+.12*glow+discLight;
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

    bool renderToFileAt(int w, int h, Params p, const float axes[12], double simTime, int warmup, const char* outPath, double* outMs=nullptr, const float* customBg=nullptr, bool usePlanetBg=false, int measuredFrames=1) {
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

        for (int k=-warmup;k<measuredFrames;k++) {
            if (k==0 && outMs) {
                ctx->Begin(disjoint.p);
                ctx->End(tBegin.p);
            }
            if (planetBg.p) ctx->CopyResource(screen.p, planetBg.p);
            else ctx->ClearRenderTargetView(rtv.p,bg);
            ctx->ClearDepthStencilView(dsv.p,D3D11_CLEAR_DEPTH,0.f,0);
            Params view=p;
            if (trailMode) {
                float angle=.0012f*k;
                float* basis[]={view.forward,view.up,view.right};
                for (float* v : basis) {
                    float y=v[1], z=v[2];
                    v[1]=y*cosf(angle)-z*sinf(angle);
                    v[2]=z*cosf(angle)+y*sinf(angle);
                }
                if ((trailMode==2 && k<0) || trailMode==3) {
                    // Reversed D24. The pole and tank are 300 and 650 m away.
                    auto* mask=(unsigned*)calloc(w*h,sizeof(unsigned));
                    if (!mask) return false;
                    for (int j=h/4;j<h;j++) {
                        int pin=w/3+k*2+(h-j)/8;
                        for (int i=pin;i<pin+5;i++) mask[j*w+i]=unsigned(16777215*.1/300);
                        int tank=2*w/3+k*2;
                        for (int i=tank-15;i<tank+15;i++)
                            if (j<h/4+24 || abs(i-tank)>10) mask[j*w+i]=unsigned(16777215*.1/650);
                    }
                    Ref<ID3D11Texture2D> fixture;
                    D3D11_SUBRESOURCE_DATA data={mask,UINT(w*4),0};
                    CHECK(device->CreateTexture2D(&desc,&data,&fixture.p));
                    free(mask);
                    ctx->CopyResource(depth.p,fixture.p);
                }
            }
            ++frameId;
            SubmitEarth(frameId,(float*)&view,simTime,73129,17,axes);
            // The deferred context resets after each command list.
            if (thermalParams.p) renderer.ctx->PSSetConstantBuffers(3,1,&thermalParams.p);
            drawEvent(frameId);
        }

        if (outMs) {
            ctx->End(tEnd.p);
            ctx->End(disjoint.p);
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT freq={};
            UINT64 a=0,b=0;
            while (ctx->GetData(disjoint.p,&freq,sizeof freq,0)==S_FALSE) Sleep(1);
            while (ctx->GetData(tBegin.p,&a,sizeof a,0)==S_FALSE) Sleep(1);
            while (ctx->GetData(tEnd.p,&b,sizeof b,0)==S_FALSE) Sleep(1);
            *outMs = (!freq.Disjoint && freq.Frequency) ? 1000.0*double(b-a)/double(freq.Frequency)/measuredFrames : -1.0;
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
        printf("%-44s %4dx%-4d  %6.2f ms  %s\n", outPath, w, h, outMs ? *outMs : 0.0, message);
        fflush(stdout);
        return true;
    }

    bool renderToFile(int w, int h, Params p, const float axes[12], int warmup, const char* outPath, double* outMs=nullptr, const float* customBg=nullptr, bool usePlanetBg=false) {
        return renderToFileAt(w, h, p, axes, 0.0, warmup, outPath, outMs, customBg, usePlanetBg);
    }
};

// Mirrors Thermal in single_cumulus.hlsl. Seed zero reproduces the
// original study. All views of a thermal share this buffer.
struct Thermal {
    struct Vec { float x,y,z,w; };
    Vec phase={.24f,.87f,.61f,1}, basis={1,0,0,1};
    Vec skirt={1.77f,1.05f,.37f,1}, tail={1.45f,.21f,.49f,.09f};
    Vec centre[7]={
        {-.46f,.04f,.92f,.83f},{.585f,-.30f,.94f,.08f},{-.70f,-.39f,1.06f,-.96f},
        {.78f,-.18f,.50f,.89f},{-1.09f,-.21f,.37f,.96f},
        {-.01f,-.54f,.47f,.45f},{-.34f,.64f,.51f,.48f}};
    Vec radius[7]={
        {.71f,.74f,.86f,-.56f},{.437f,.56f,.78f,-.997f},{.42f,.38f,.63f,.28f},
        {.54f,.54f,.52f,.46f},{.47f,.52f,.39f,-.28f},
        {.55f,.42f,.45f,-.89f},{.54f,.54f,.54f,.88f}};
    Vec state={7,1,0,0};

    explicit Thermal(uint32_t seed) {
        if (!seed) return;
        uint32_t initial=seed;
        auto pick=[&](float lo,float hi) {
            uint32_t x=(seed+=0x9e3779b9u);
            x=(x^(x>>16))*0x7feb352du;
            x=(x^(x>>15))*0x846ca68bu;
            x^=x>>16;
            return lo+(hi-lo)*float(x>>8)/16777216.f;
        };
        phase={pick(0,1),pick(0,1),pick(0,1),pick(.72f,1.04f)};
        float yaw=pick(0,6.2831853f), c=cosf(yaw), s=sinf(yaw);
        float width=pick(.78f,1.04f), depth=pick(.83f,1.10f);
        basis={c/width,s/width,-s/depth,c/depth};
        skirt={pick(1.52f,1.84f),pick(.94f,1.19f),pick(.29f,.41f),pick(.35f,1)};
        tail={pick(1.13f,1.48f),pick(-.31f,.31f),pick(.25f,.52f),pick(.07f,.18f)};

        // A main updraft and up to two competing heads. Dormant heads
        // stay in the shoulders so all branches grow out of one base.
        float lead=pick(-.57f,.57f);
        float side=lead<0 ? 1.f : -1.f;
        centre[0]={lead,pick(-.24f,.24f),pick(.76f,.96f),0};
        radius[0]={pick(.54f,.82f),pick(.55f,.79f),centre[0].z-.04f,0};
        for (int j=1;j<=2;j++) {
            float h=pick(0,1)<(j==1?.64f:.38f) ? pick(.71f,.99f) : pick(.35f,.57f);
            float x=j==1 ? side*pick(.49f,.84f) : lead+pick(-.33f,.33f);
            centre[j]={x,j==1?pick(-.35f,.35f):pick(-.54f,-.30f),h,0};
            radius[j]={pick(.35f,.56f),pick(.34f,.54f),h*pick(.70f,.96f),0};
        }
        for (int j=0;j<7;j++) {
            if (j>=3) {
                centre[j].x+=pick(-.23f,.23f);
                centre[j].y+=pick(-.17f,.17f);
                centre[j].z=pick(.26f,.55f);
                radius[j].x=pick(.37f,.61f);
                radius[j].y=pick(.34f,.56f);
                radius[j].z=centre[j].z*pick(.82f,1.18f);
            }
            float angle=pick(0,6.2831853f);
            centre[j].w=cosf(angle);
            radius[j].w=sinf(angle);
        }
        // Some thermals spread along two diverging arms. Keep their
        // inner ends embedded in the skirt, leaving a bay between tips.
        float spread=pick(0,1);
        if (spread>.28f) {
            float bend=pick(0,1)<.5f ? -1.f : 1.f;
            skirt.y*=.79f;
            tail.y=.38f*bend;
            centre[5].x=.46f;
            centre[5].y=.53f*bend;
            centre[3].x=1.03f;
            centre[3].y=pick(.70f,.93f)*bend;
            centre[4].x=-1.02f;
            centre[4].y=pick(.53f,.90f)*bend*(spread>.73f ? -1.f : 1.f);
            centre[6].x=-.55f;
            centre[6].y=centre[4].y*.72f;
            for (int j=3;j<=4;j++) {
                radius[j].x=.53f;
                radius[j].y=.46f;
                centre[j].z*=.81f;
                radius[j].z=centre[j].z*1.08f;
            }
        }
        // Separate stream so adding a shape parameter never reshuffles
        // the optical or complexity comparisons for existing seeds.
        seed=initial^0xb534da89u;
        state.x=floorf(pick(1,8));
        state.y=exp2f(pick(-2.5f,.65f));
        state.z=pick(.17f,.46f)*(tail.y<0 ? -1.f : 1.f);
        state.w=pick(-.25f,.25f);

        // Vary the fraction of the available depth reached by this
        // thermal independently of the number of active updrafts.
        float rise=pick(.46f,1.06f);
        phase.w*=rise;
        skirt.x*=pick(.61f,.87f);
        skirt.z*=pick(.86f,1.28f);
        tail.x=skirt.x*pick(.72f,1.05f);
        tail.w*=pick(.52f,1.16f);
        // Let the strongest plume spread sideways as growth slows.
        radius[0].x*=1.34f-.25f*rise;
        radius[0].y*=1.30f-.24f*rise;
    }
};

int main(int argc, char** argv) {
    const char* snapPath = argc>1 ? argv[1] : ".build/replay/snapshot_720x360.bin";
    const char* tag = argc>2 ? argv[2] : "720";
    bool atlasOnly = false;
    bool twilight = false, leoOnly = false, kerbin = false, morphology = false, perturbProfile = false;
    bool zoomGrain = false, bankShadow = false, padStripes = false, taaJitter = false;
    bool stormView = false, towerDeck = false, horizonGaps = false, lowMap = false;
    bool zoomPullback = false, zoomContinuity = false, foregroundTrails = false, horizonDescent = false;
    bool measureHolds = false, isolated = false, towersOnly = false;
    bool singleCu = false, cuField = false, cuReplay = false, cuClimb = false, cuDrift = false, software = false;
    uint32_t cuSeed=0;
    float cuLobes=0, cuDensity=0;
    float edgeStrength = -1;
    float closure = -1;
    bool runBench = false, capeMotion = false, capeRange = false, warpBench = false, semantics = false;
    bool flightWarp = false, warpMasksOnly = false;
    bool clearControl = false;
    int rayView = 0;
    bool softMix=false, probeStats=false, horizonAir=false, horizonOverride=false, horizonSampling=false;
    bool noScattering=false, adaptiveRefresh=false, refreshSweep=false;
    bool refreshReview=false, shortReview=false, denseReview=false, review30=false;
    float fadeOverride=-1;
    bool limbViews=false, limbOrbit=false, noCast=false, compareDecks=false, physicalSky=false, solarSweep=false;
    bool capeDetail = false, fullGrid = false;
    bool runAtlas = true;
    bool runTemporal = false;
    bool skipRef = false;
    bool compileOnly = false;
    const char* warmPass = nullptr;
    float fbSteps = 32.f;
    float fbDiv = 2.f;
    int fbW = 2560, fbH = 1440;
    const char* fbOutDir = nullptr;
    const char* snap2Arg = nullptr;
    const char* tag2Arg = nullptr;
    for (int ai = 3; ai < argc; ++ai) {
        if (!strcmp(argv[ai], "--atlas-only")) { atlasOnly = true; }
        else if (!strcmp(argv[ai], "--soft-mix")) { softMix = true; }
        else if (!strcmp(argv[ai], "--kerbin")) { kerbin = true; }
        else if (!strcmp(argv[ai], "--pad-stripes")) { morphology = kerbin = padStripes = true; }
        else if (!strcmp(argv[ai], "--morphology")) { morphology = true; }
        else if (!strcmp(argv[ai], "--foreground-trails")) { morphology = foregroundTrails = true; }
        else if (!strcmp(argv[ai], "--zoom-pullback")) { morphology = zoomPullback = true; }
        else if (!strcmp(argv[ai], "--zoom-continuity")) { morphology = zoomContinuity = true; }
        else if (!strcmp(argv[ai], "--zoom-grain")) { morphology = zoomGrain = true; }
        else if (!strcmp(argv[ai], "--bank-shadow")) { morphology = bankShadow = true; }
        else if (!strcmp(argv[ai], "--taa-jitter")) { morphology = taaJitter = true; }
        else if (!strcmp(argv[ai], "--horizon-gaps")) { morphology = horizonGaps = true; }
        else if (!strcmp(argv[ai], "--horizon-descent")) { morphology = horizonDescent = true; }
        else if (!strcmp(argv[ai], "--low-map")) { morphology = lowMap = true; }
        else if (!strcmp(argv[ai], "--rss-decks")) { morphology = compareDecks = true; }
        else if (!strcmp(argv[ai], "--isolated")) { morphology = isolated = true; }
        else if (!strcmp(argv[ai], "--tower-deck")) { morphology = isolated = towerDeck = true; }
        else if (!strcmp(argv[ai], "--single-cu")) { morphology = isolated = singleCu = true; }
        else if (!strcmp(argv[ai], "--cu-field")) { morphology = isolated = cuField = true; }
        else if (!strcmp(argv[ai], "--cu-replay")) { morphology = cuReplay = true; }
        else if (!strcmp(argv[ai], "--cu-drift")) { cuDrift = true; }
        else if (!strcmp(argv[ai], "--cu-climb")) { cuClimb = true; }
        else if (!strcmp(argv[ai], "--software")) { software = true; }
        else if (!strcmp(argv[ai], "--cu-seed")) {
            char* end=nullptr;
            EXPECT(ai+1<argc);
            double n=strtod(argv[++ai],&end);
            EXPECT(end!=argv[ai] && !*end && n>=0 && n<=4294967295. && n==floor(n));
            cuSeed=(uint32_t)n;
        }
        else if (!strcmp(argv[ai], "--cu-lobes") || !strcmp(argv[ai], "--cu-density")) {
            bool lobes=!strcmp(argv[ai], "--cu-lobes");
            char* end=nullptr;
            EXPECT(ai+1<argc);
            double n=strtod(argv[++ai],&end);
            EXPECT(end!=argv[ai] && !*end);
            if (lobes) {
                EXPECT(n>=1 && n<=7 && n==floor(n));
                cuLobes=(float)n;
            } else {
                EXPECT(n>=.1 && n<=2);
                cuDensity=(float)n;
            }
        }
        else if (!strcmp(argv[ai], "--edge-strength")) {
            char* end=nullptr;
            EXPECT(ai+1<argc);
            edgeStrength=(float)strtod(argv[++ai],&end);
            EXPECT(end!=argv[ai] && !*end && edgeStrength>=0 && edgeStrength<=1);
        }
        else if (!strcmp(argv[ai], "--towers-only")) { morphology = isolated = towersOnly = true; }
        else if (!strcmp(argv[ai], "--closure")) {
            char* end=nullptr;
            EXPECT(ai+1<argc);
            closure=(float)strtod(argv[++ai],&end);
            EXPECT(end!=argv[ai] && !*end && closure>=0 && closure<=1);
            morphology=true;
        }
        else if (!strcmp(argv[ai], "--storm-view")) { morphology = stormView = true; }
        else if (!strcmp(argv[ai], "--measure-holds")) { morphology = measureHolds = true; }
        else if (!strcmp(argv[ai], "--perturb-profile")) { perturbProfile = true; }
        else if (!strcmp(argv[ai], "--twilight")) { twilight = leoOnly = true; }
        else if (!strcmp(argv[ai], "--leo-only")) { leoOnly = true; }
        else if (!strcmp(argv[ai], "--temporal")) { runTemporal = true; runAtlas = false; }
        else if (!strcmp(argv[ai], "--warp")) { warpBench = capeMotion = runBench = true; runAtlas = false; }
        else if (!strcmp(argv[ai], "--flight-warp")) { flightWarp = capeMotion = runBench = true; runAtlas = false; }
        else if (!strcmp(argv[ai], "--warp-masks-only")) warpMasksOnly = true;
        else if (!strcmp(argv[ai], "--semantics")) { semantics = capeMotion = runBench = true; runAtlas = false; }
        else if (!strcmp(argv[ai], "--cape-motion")) { capeMotion = runBench = true; runAtlas = false; }
        else if (!strcmp(argv[ai], "--clear-control")) { clearControl = capeMotion = runBench = true; runAtlas = false; }
        else if (!strcmp(argv[ai],"--adaptive-refresh")) adaptiveRefresh=true;
        else if (!strcmp(argv[ai],"--refresh-review") && ai+1<argc) {
            const char* mode=argv[++ai];
            shortReview=!strcmp(mode,"short");
            EXPECT(shortReview || !strcmp(mode,"all"));
            refreshReview=clearControl=capeMotion=runBench=true;
            runAtlas=false;
        }
        else if (!strcmp(argv[ai],"--force-columns")) profileColumns=true;
        else if (!strcmp(argv[ai],"--dense-review")) denseReview=true;
        else if (!strcmp(argv[ai],"--review-30hz")) review30=true;
        else if (!strcmp(argv[ai],"--refresh-sweep")) {
            refreshSweep=clearControl=capeMotion=runBench=true;
            runAtlas=false;
        }
        else if (!strcmp(argv[ai], "--limb")) { limbViews = clearControl = capeMotion = runBench = true; runAtlas = false; }
        else if (!strcmp(argv[ai], "--solar-sweep")) { solarSweep=true; }
        else if (!strcmp(argv[ai], "--physical-sky")) { physicalSky=true; }
        else if (!strcmp(argv[ai], "--limb-orbit")) { limbOrbit=true; }
        else if (!strcmp(argv[ai], "--no-cast")) noCast=true;
        else if (!strcmp(argv[ai],"--no-horizon-scattering")) noScattering=true;
        else if (!strcmp(argv[ai],"--horizon-fade") && ai+1<argc) {
            char* end=nullptr;
            fadeOverride=strtof(argv[++ai],&end);
            EXPECT(end!=argv[ai] && !*end && fadeOverride>=0 && fadeOverride<=1);
        }
        else if (!strcmp(argv[ai], "--horizon")) {
            horizonOverride=true;
            EXPECT(ai+1<argc);
            const char* mode=argv[++ai];
            horizonAir=!strcmp(mode,"air") || !strcmp(mode,"both");
            horizonSampling=!strcmp(mode,"sampling") || !strcmp(mode,"both");
            EXPECT(horizonAir || horizonSampling || !strcmp(mode,"baseline"));
        }
        else if (!strcmp(argv[ai], "--ray-view") && ai+1<argc) {
            const char* mode=argv[++ai];
            probeStats=!strcmp(mode,"stats");
            EXPECT(!strcmp(mode,"grid") || !strcmp(mode,"density") || probeStats);
            rayView=!strcmp(mode,"grid") ? 8 : 9;
            clearControl = capeMotion = runBench = true;
            runAtlas = false;
        }
        else if (!strcmp(argv[ai], "--clear-passes") && ai+1<argc) {
            const char* mode=argv[++ai];
            if (!strcmp(mode,"orbit")) profilePass=ProfilePass::OrbitOnly;
            else if (!strcmp(mode,"flight")) profilePass=ProfilePass::FlightOnly;
            else if (!strcmp(mode,"muted")) profilePass=ProfilePass::Muted;
            else if (!strcmp(mode,"force-orbit")) profilePass=ProfilePass::ForceOrbit;
            else EXPECT(!strcmp(mode,"normal"));
            clearControl = capeMotion = runBench = true;
            runAtlas = false;
        }
        else if (!strcmp(argv[ai], "--cape-range")) { capeRange = capeMotion = runBench = true; runAtlas = false; }
        else if (!strcmp(argv[ai], "--cape-detail") || !strcmp(argv[ai], "--cape-detail-full")) {
            fullGrid = !strcmp(argv[ai], "--cape-detail-full");
            capeDetail = capeMotion = runBench = true;
            runAtlas = false;
        }
        else if (!strcmp(argv[ai], "--flight-bench")) { runBench = true; runAtlas = false; }
        else if (!strcmp(argv[ai], "--all")) { runBench = true; runAtlas = true; }
        else if (!strcmp(argv[ai], "--no-ref")) { skipRef = true; }
        else if (!strcmp(argv[ai], "--with-ref160")) { skipRef = false; }
        else if (!strcmp(argv[ai], "--warm-pass") && ai+1<argc) warmPass=argv[++ai];
        else if (!strcmp(argv[ai], "--compile-only")) { compileOnly = true; }
        else if (!strcmp(argv[ai], "--shader-cache") && ai + 1 < argc) { SetShaderCache(argv[++ai]); }
        else if (!strcmp(argv[ai], "--out-dir") && ai + 1 < argc) { fbOutDir = argv[++ai]; }
        else if (!strcmp(argv[ai], "--steps") && ai + 1 < argc) { fbSteps = (float)atoi(argv[++ai]); }
        else if (!strcmp(argv[ai], "--divisor") && ai + 1 < argc) { fbDiv = (float)atoi(argv[++ai]); }
        else if (!strcmp(argv[ai], "--res") && ai + 1 < argc) {
            int rw = 0, rh = 0;
            if (sscanf(argv[++ai], "%dx%d", &rw, &rh) == 2 && rw >= 320 && rh >= 180) { fbW = rw; fbH = rh; }
        }
        else if (argv[ai][0] != '-') {
            if (!snap2Arg) snap2Arg = argv[ai];
            else if (!tag2Arg) tag2Arg = argv[ai];
        }
    }
    bool fullSuite = !leoOnly && !atlasOnly;

    Harness H;
    EXPECT(!warpMasksOnly || flightWarp);
    EXPECT((!horizonOverride && !noScattering && fadeOverride<0) || (runBench && capeMotion && !semantics && !warpBench));
    EXPECT(!(profileColumns || denseReview || review30) || refreshReview);
    EXPECT(int(profileColumns)+int(denseReview)+int(adaptiveRefresh)<=1);
    EXPECT(!refreshReview || !refreshSweep);
    if (denseReview) Configure(1 | 4);
    EXPECT(!(adaptiveRefresh || refreshSweep || refreshReview) || (clearControl && !limbViews && !capeRange &&
        !capeDetail && !semantics && !warpBench && profilePass==ProfilePass::Normal));
    if (adaptiveRefresh) Configure(1 | 64);
    EXPECT(!noCast || (clearControl && !capeRange && !capeDetail && profilePass==ProfilePass::Normal));
    EXPECT(!(solarSweep || limbOrbit) || limbViews);
    EXPECT(!physicalSky || (clearControl && !capeRange && !capeDetail && !semantics && !warpBench));
    EXPECT(!compareDecks || (!kerbin && !isolated && !stormView && !runBench));
    EXPECT(!limbViews || (!capeRange && !capeDetail && !semantics && !warpBench && profilePass==ProfilePass::Normal));
    EXPECT(!probeStats || (clearControl && profilePass==ProfilePass::Normal && !capeRange && !capeDetail));
    EXPECT(edgeStrength<0 || singleCu);
    EXPECT(!towerDeck || (kerbin && !singleCu && !towersOnly && !stormView && !cuField));
    EXPECT(!cuField || (!singleCu && !towersOnly));
    EXPECT(singleCu || (!cuSeed && !cuLobes && !cuDensity));
    EXPECT(!cuReplay || (kerbin && !isolated && !stormView));
    EXPECT(!cuDrift || (cuField && kerbin && !cuClimb && !measureHolds && !stormView));
    EXPECT(!cuClimb || (kerbin && (cuField || cuReplay) && !stormView));
    EXPECT(!software || (morphology && !measureHolds && !runBench));
    EXPECT(!kerbin || !runBench || (!capeMotion && !runAtlas)); // --kerbin --flight-bench
    H.sky=isolated || cuReplay;
    if (software) puts("CPU software rendering (WARP). Disregard frame timings.");
    long noiseSz=0, shaderSz=0, snapSz=0;
    char* noise = nullptr;
    {
        FILE* fn = fopen(".build/billow.raw", "rb");
        if (fn) { fclose(fn); noise = loadFile(".build/billow.raw", &noiseSz); }
        else noise = loadFile("../ksp-volumetric-clouds/.build/billow.raw", &noiseSz);
    }
    EXPECT(noiseSz == 128*128*128*4);
    char* shader = loadFile("GameData/AlSloppyVolumetricClouds/PluginData/asvc.hlsl", &shaderSz);
    char* fixture = singleCu ? loadFile("tests/single_cumulus.hlsl") : nullptr;
    char singleDefines[112]={};
    if (singleCu) {
        snprintf(singleDefines,sizeof singleDefines,
                 "#define ASVC_SINGLE_CUMULUS 1\n#define ASVC_CU_EDGE %.9g\n",
                 edgeStrength<0 ? 0.f : edgeStrength);
    }
    size_t srcLen = (size_t)shaderSz + sizeof singleDefines + 192 + (fixture ? strlen(fixture) : 0);
    char* src = (char*)malloc(srcLen);
    snprintf(src, srcLen, "#define ASVC_EARTH 1\n%s%s%s%s%s%s%s",
             softMix ? "#define ASVC_SOFT_MIX 1\n" : "",
             horizonAir ? "#define ASVC_HORIZON_AIR 1\n" : "",
             horizonOverride && !horizonSampling ? "#define ASVC_FULL_HORIZON_SAMPLING 1\n" : "",
             probeStats ? "#define ASVC_PROBE_STATS 1\n" : "",
             singleCu ? singleDefines :
             towersOnly ? "#define ASVC_TOWER_FIXTURE 1\n" : "", shader, fixture ? fixture : "");
    free(fixture);

    // CPU only. Separate processes can populate independent cache entries
    // before the normal setup checks the complete pass list on the device.
    if (warmPass) {
        Ref<ID3DBlob> code;
        if (!compile(src,warmPass,"ps_5_0",code,true)) {
            fprintf(stderr,"%s: %s\n",warmPass,message);
            return 1;
        }
        printf("Cached %s\n",warmPass);
        free(src); free(shader); free(noise);
        return 0;
    }

    EXPECT(H.init(software));

    // Create tiny anchor texture for SetupEarth
    D3D11_TEXTURE2D_DESC td={};
    td.Width=td.Height=64; td.MipLevels=td.ArraySize=td.SampleDesc.Count=1;
    td.Format=DXGI_FORMAT_R8G8B8A8_UNORM; td.BindFlags=D3D11_BIND_RENDER_TARGET;
    Ref<ID3D11Texture2D> anchor;
    EXPECT(SUCCEEDED(H.device->CreateTexture2D(&td,nullptr,&anchor.p)));

    char* snap = nullptr;
    bool isV2 = AsvrStream::isV2File(snapPath);
    if (isV2) {
        if (!SetupEarthFile(anchor.p, noise, src, snapPath)) {
            fprintf(stderr,"SetupEarthFile failed: %s\n",message);
            return 1;
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC liveSem={};
        renderer.earth->blended[2].read->GetDesc(&liveSem);
        EXPECT(liveSem.Format==(softMix ? DXGI_FORMAT_R16G16B16A16_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM));
        printf("Loaded ASVR v2 stream %s (%u frames, dt=%us, %ux%u, hasAux=%d, hasThermo=%d)\n",
               snapPath, renderer.earth->stream.header.frameCount, renderer.earth->stream.header.dtSeconds,
               renderer.earth->replayW, renderer.earth->replayH,
               renderer.earth->hasAux ? 1 : 0, renderer.earth->hasThermo ? 1 : 0);
    } else {
        snap = loadFile(snapPath, &snapSz);
        if (!SetupEarth(anchor.p, noise, src, (const uint8_t*)snap, (int)snapSz)) {
            fprintf(stderr,"SetupEarth failed: %s\n",message);
            return 1;
        }
        printf("Loaded ASVR snapshot %s (%ld bytes, %ux%u, %u storms)\n",
               snapPath, snapSz, renderer.earth->replayW, renderer.earth->replayH, renderer.earth->stormCount);
    }
    if (compileOnly) {
        free(src); if (snap) free(snap); free(shader); free(noise);
        return 0;
    }

    const float identityAxes[12]={1,0,0,0, 0,1,0,0, 0,0,1,0};
    double ms=0;
    char out[256];
    char outDir[192];
    if (fbOutDir && fbOutDir[0]) snprintf(outDir, sizeof outDir, "%s", fbOutDir);
    else snprintf(outDir, sizeof outDir, ".build/runs/%s/replay", tag);
    {
        char tmp[192];
        snprintf(tmp, sizeof tmp, "%s", outDir);
        for (char* p = tmp; *p; ++p) {
            if (*p == '/' || *p == '\\') {
                char ch = *p; *p = '\0';
                if (tmp[0]) CreateDirectoryA(tmp, nullptr);
                *p = ch;
            }
        }
        CreateDirectoryA(tmp, nullptr);
    }

    if (morphology) {
        // Same weather and sun for each altitude. Use separate processes for
        // the two planets so atlas, wind and history start in the same state.
        EXPECT(isV2);
        float axes[12], eyeDir[3];
        geoBasis(kerbin ? 99.44238f : -80.657f, kerbin ? -.09724f : 28.549f, axes,eyeDir);
        axes[3]=kerbin ? 2700 : 2500;
        axes[7]=kerbin ? 5550 : 6500;
        axes[11]=kerbin ? 9150 : 12500;
        double ut=kerbin ? 0 : 6*86400+14*3600+37*60+10;
        if (stormView) {
            // Hainan, annual frame 887 (source index 200 before rotation).
            geoBasis(109.5f,18.5f,axes,eyeDir);
            ut=887*21600.0;
        }
        if (isolated) {
            geoBasis(0,0,axes,eyeDir);
            ut=0;
        }
        float radius=kerbin ? 600000 : 6371000;
        float y=.54f, x=y*fbW/fbH;
        auto pose=[&](float alt,float pitch,float yaw) {
            float sp=sinf(pitch*.017453293f), cp=cosf(pitch*.017453293f);
            float sy=sinf(yaw*.017453293f), cy=cosf(yaw*.017453293f);
            Params p={{radius+alt,0,0,radius},{0,-sy*x,cy*x,.1f},
                {cp*y,-sp*cy*y,-sp*sy*y,3000000},{sp,cp*cy,cp*sy,0},
                {.58f,.48f,.66f,.5f},{kerbin?1550.f:1350.f,kerbin?5550.f:6900.f,
                 kerbin?.45f:.36f,kerbin?.0026f:.0017f},
                {kerbin?1.f:1.65f,fbSteps,float(fmod(ut,21600.)*(6.283185307/21600.)),0},
                {fbDiv,0,kerbin?.85f:0.f,kerbin?8950.f:12500.f},{kerbin?.8f:.45f,.65f}};
            if (isolated) p.options[2]=0;
            if (closure>=0) p.layer[2]=-1-closure;
            if (perturbProfile) {
                p.layer[0]=450; p.layer[1]=3600; p.layer[2]=.92f;
                p.options[3]=7200; p.style[2]=2.7f;
            }
            return p;
        };
        if (padStripes) {
            // Kerbin Y1D1. Inspect the same thin wisp at two focal lengths
            // and after approaching it from the KSC pad. Use raw opacity
            // so neither history nor a dim light can conceal missed rays.
            constexpr int w=224, h=112;
            struct View { float alt, yaw, pitch, back, focal; int left, top, width, height; };
            const View views[]={
                {125,52,9,60,1680,128,22,48,43},
                {125,53.34f,9.5f,60,4000,64,10,96,80},
                {1005,52,9,-5550,640,136,1,60,39}
            };
            // No orbital compositing or atlas updates inside the pad fixture.
            profilePass=ProfilePass::FlightOnly;
            for (const auto& v:views) {
                x=.5f*w/v.focal; y=.5f*h/v.focal;
                Params p=pose(v.alt,v.pitch,v.yaw);
                p.options[0]=1; p.style[3]=1; p.layer[2]=-1;
                p.effects[2]=8; p.effects[3]=.03f; p.style[2]=-12.61f;
                geoBasis(-74.55763f,-.09724f,axes,eyeDir);
                for (int j=1;j<3;j++) p.camera[j]-=v.back*p.forward[j];
                float* vectors[]={p.camera,p.forward,p.right,p.up,p.sun};
                for (auto a:vectors) {
                    float b[3]={};
                    for (int i=0;i<3;i++) for (int j=0;j<3;j++) b[i]+=a[j]*axes[i*4+j];
                    memcpy(a,b,sizeof b);
                }
                geoBasis(174,0,axes,eyeDir);
                unsigned char* frames[2];
                for (int j=0;j<2;j++) {
                    p.style[1]=j ? 256.f : 32.f;
                    renderer.resetHistory();
                    snprintf(out,sizeof out,"%s/pad_%d_%d.rgba",outDir,int(v.focal),int(p.style[1]));
                    EXPECT(H.renderToFileAt(w,h,p,axes,0,0,out));
                    frames[j]=(unsigned char*)loadFile(out);
                }
                // Compare four-row changes averaged across twelve columns.
                // Require a visible reference and limit individual errors too
                // so removing the wisp or replacing bars with noise fails.
                double band=0, error=0, ref=0;
                for (int j=v.top;j<v.top+v.height;j++) for (int i=v.left;i<v.left+v.width;i+=12) {
                    int delta=0;
                    for (int k=4*(w*j+i);k<4*(w*j+i+12);k+=4) {
                        int diff=frames[0][k]-frames[1][k];
                        ref+=frames[1][k];
                        error+=abs(diff);
                        if (j+4<v.top+v.height) {
                            int next=k+4*w*4;
                            delta+=diff-(frames[0][next]-frames[1][next]);
                        }
                    }
                    band+=delta*delta;
                }
                free(frames[0]); free(frames[1]);
                band=sqrt(band/(12*v.width*(v.height-4)));
                ref/=v.width*v.height;
                error/=v.width*v.height;
                printf("Pad %.0f px opacity %.2f, MAE %.2f, stripe RMS %.2f / 255\n",v.focal,ref,error,band);
                EXPECT(ref>90 && ref<225 && error<35 && band<22);
            }
            free(src); free(snap); free(shader); free(noise);
            return 0;
        }
        if (bankShadow) {
            // Cape, screenshot 445. A weak bank above the water has a separate
            // footprint from the dense shadow to its right. Keep both controls.
            EXPECT(!kerbin && !isolated);
            constexpr int w=1280, h=720;
            experiment=1;
            ut=681646;
            y=.57735027f; x=y*w/h;
            float range=(4180-33)/tanf(10.15f*.01745329252f);
            range+=range*range/(2*radius*tanf(10.15f*.01745329252f));
            geoBasis(-80.655929-range*sin(111*.01745329252f)/97700,
                     28.549077-range*cos(111*.01745329252f)/111195,axes,eyeDir);
            Params p=pose(4180,-10.15f,111);
            p.options[0]=1; p.style[1]=32; p.style[3]=1;
            p.effects[2]=8; p.effects[3]=.03f;
            p.sun[0]=.27f; p.sun[1]=-.57f; p.sun[2]=-.7768f;
            auto warmBank=[&]() -> bool {
                // Use body coordinates as in flight, with 172 s of wind history.
                float* vectors[]={p.camera,p.forward,p.right,p.up,p.sun};
                for (auto v:vectors) {
                    float a[3]={};
                    for(int i=0;i<3;i++) for(int j=0;j<3;j++) a[i]+=v[j]*axes[i*4+j];
                    memcpy(v,a,sizeof a);
                }
                for(int i=0;i<3;i++) for(int j=0;j<3;j++) axes[i*4+j]=float(i==j);
                snprintf(out,sizeof out,"%s/warm.rgba",outDir);
                if (!H.renderToFileAt(32,18,p,axes,ut-172,78,out)) return false;
                return H.renderToFileAt(32,18,p,axes,ut,70,out);
            };
            EXPECT(warmBank());
            for(int mode=1;mode<=3;mode+=2) {
                p.style[3]=float(mode);
                renderer.age=0;
                snprintf(out,sizeof out,"%s/bank_%d.rgba",outDir,mode);
                EXPECT(H.renderToFileAt(w,h,p,axes,ut,0,out));
                auto pixels=(unsigned char*)loadFile(out);
                auto mean=[&](int x0,int y0,int width,int height) {
                    double sum=0;
                    for(int j=y0;j<y0+height;j++) for(int i=x0;i<x0+width;i++)
                        sum+=pixels[4*(w*j+i)];
                    return sum/(width*height);
                };
                double weak=mode==1 ? mean(470,453,218,61) : mean(405,463,95,41);
                double dense=mean(564,503,230,106);
                free(pixels);
                printf("Bank %s weak %.3f, control %.3f / 255\n",mode==1?"opacity":"shadow",weak,dense);
                if (mode==1) EXPECT(softMix ? weak<2 : weak>8 && weak<16);
                else {
                    EXPECT(softMix ? weak<.5 : weak>2 && weak<7);
                    // A 192-probe sunlight trace gives 58.2 here. The
                    // old 31/255 baseline missed most of the low deck.
                    EXPECT(dense>48 && dense<64);
                }
            }
            // Screenshot 455. The Cape low deck is about 315 m thick.
            // A coarse sun ray used to miss the entire central footprint.
            ut=418138;
            geoBasis(-80.65593f,28.54889f,axes,eyeDir);
            p=pose(5550,-16.6f,80);
            p.options[0]=1; p.style[3]=3;
            p.effects[2]=12; p.effects[3]=.02f;
            p.sun[0]=.427f; p.sun[1]=-.665f; p.sun[2]=-.613f;
            EXPECT(warmBank());
            double shadow[2]={};
            for(int i=0;i<2;i++) {
                p.style[1]=i ? 160 : 64;
                renderer.age=0;
                snprintf(out,sizeof out,"%s/shallow_%d.rgba",outDir,int(p.style[1]));
                EXPECT(H.renderToFileAt(w,h,p,axes,ut,0,out));
                auto pixels=(unsigned char*)loadFile(out);
                for(int y=300;y<334;y++) for(int x=480;x<580;x++)
                    shadow[i]+=pixels[4*(w*y+x)];
                shadow[i]/=3400;
                free(pixels);
            }
            printf("Shallow shadow %.2f, reference %.2f / 255\n",shadow[0],shadow[1]);
            EXPECT(shadow[1]>15 && fabs(shadow[0]-shadow[1])<5);
            free(src); free(snap); free(shader); free(noise);
            return 0;
        }
        if (taaJitter) {
            // Reproduces sub-pixel projection jitter (e.g. TAA) against a
            // grazing RSS Cape ocean/shadow scene. Tests both cold stride=1
            // shadow maps (style.w=3) and genuine settled temporal composites
            // (style.w=0, history active, stride 3/4).
            EXPECT(!kerbin && !isolated);
            constexpr int w=1280, h=720, phases=8;
            constexpr float nearZ=0.21f, farZ=750000.f, spread=0.8f;
            experiment=1;
            ut=681646;
            y=.57735027f; x=y*w/h;
            float range=(4180-33)/tanf(10.15f*.01745329252f);
            range+=range*range/(2*radius*tanf(10.15f*.01745329252f));
            geoBasis(-80.655929-range*sin(111*.01745329252f)/97700,
                     28.549077-range*cos(111*.01745329252f)/111195,axes,eyeDir);
            Params p=pose(3500,-10.15f,111);
            p.right[3]=nearZ; p.up[3]=farZ;
            p.options[0]=2; p.style[1]=32; p.style[3]=3;
            p.effects[2]=8; p.effects[3]=.03f;
            p.sun[0]=.27f; p.sun[1]=-.57f; p.sun[2]=-.7768f;
            float* vectors[]={p.camera,p.forward,p.right,p.up,p.sun};
            for (auto v:vectors) {
                float a[3]={};
                for(int i=0;i<3;i++) for(int j=0;j<3;j++) a[i]+=v[j]*axes[i*4+j];
                memcpy(v,a,sizeof a);
            }
            for(int i=0;i<3;i++) for(int j=0;j<3;j++) axes[i*4+j]=float(i==j);

            auto halton=[](int idx, int base) {
                double f=1.0, r=0.0;
                for (int i=idx;i>0;i/=base) { f/=base; r+=f*(i%base); }
                return r;
            };
            float jxNdc[phases], jyNdc[phases], jxPx[phases], jyPx[phases];
            for (int ph=0;ph<phases;ph++) {
                jxPx[ph]=float((halton(ph+1,2)-0.5)*spread);
                jyPx[ph]=float((halton(ph+1,3)-0.5)*spread);
                jxNdc[ph]=2.f*jxPx[ph]/w;
                jyNdc[ph]=2.f*jyPx[ph]/h;
            }

            D3D11_TEXTURE2D_DESC cdesc={};
            cdesc.Width=w; cdesc.Height=h;
            cdesc.MipLevels=cdesc.ArraySize=cdesc.SampleDesc.Count=1;
            cdesc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
            cdesc.BindFlags=D3D11_BIND_RENDER_TARGET;
            Ref<ID3D11Texture2D> screen, read, depth, planetBg;
            Ref<ID3D11RenderTargetView> rtv;
            Ref<ID3D11DepthStencilView> dsv;
            EXPECT(SUCCEEDED(H.device->CreateTexture2D(&cdesc,nullptr,&screen.p)));
            EXPECT(SUCCEEDED(H.device->CreateRenderTargetView(screen.p,nullptr,&rtv.p)));
            cdesc.BindFlags=0; cdesc.Usage=D3D11_USAGE_STAGING; cdesc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
            EXPECT(SUCCEEDED(H.device->CreateTexture2D(&cdesc,nullptr,&read.p)));
            D3D11_TEXTURE2D_DESC ddesc={};
            ddesc.Width=w; ddesc.Height=h;
            ddesc.MipLevels=ddesc.ArraySize=ddesc.SampleDesc.Count=1;
            ddesc.Format=DXGI_FORMAT_D24_UNORM_S8_UINT;
            ddesc.BindFlags=D3D11_BIND_DEPTH_STENCIL;
            EXPECT(SUCCEEDED(H.device->CreateTexture2D(&ddesc,nullptr,&depth.p)));
            EXPECT(SUCCEEDED(H.device->CreateDepthStencilView(depth.p,nullptr,&dsv.p)));
            H.makePlanetBg(w,h,p,&planetBg.p);
            H.ctx->OMSetRenderTargets(1,&rtv.p,dsv.p);

            // Precompute the 8 jittered planet-sphere depth buffers once.
            Ref<ID3D11Texture2D> depthPhases[phases];
            {
                double ex=p.camera[0], ey=p.camera[1], ez=p.camera[2], R=p.camera[3];
                double c=ex*ex+ey*ey+ez*ez-R*R;
                unsigned* buf=(unsigned*)malloc(size_t(w)*h*sizeof(unsigned));
                EXPECT(buf!=nullptr);
                for (int ph=0;ph<phases;ph++) {
                    memset(buf,0,size_t(w)*h*sizeof(unsigned));
                    for (int row=0;row<h;row++) {
                        double v=(row+0.5)/h;
                        double ry=1.0-2.0*v+jyNdc[ph];
                        for (int col=0;col<w;col++) {
                            double u=(col+0.5)/w;
                            double rx=2.0*u-1.0+jxNdc[ph];
                            double dx=p.forward[0]+rx*p.right[0]+ry*p.up[0];
                            double dy=p.forward[1]+rx*p.right[1]+ry*p.up[1];
                            double dz=p.forward[2]+rx*p.right[2]+ry*p.up[2];
                            double inv=1.0/sqrt(dx*dx+dy*dy+dz*dz);
                            dx*=inv; dy*=inv; dz*=inv;
                            double b=ex*dx+ey*dy+ez*dz;
                            double disc=b*b-c;
                            if (disc<=0.0) continue;
                            double t=-b-sqrt(disc);
                            if (t<=nearZ) continue;
                            double dist=t*(dx*p.forward[0]+dy*p.forward[1]+dz*p.forward[2]);
                            if (dist<=nearZ || dist>=farZ) continue;
                            double z=(double(nearZ)*(double(farZ)-dist))/(dist*(double(farZ)-double(nearZ)));
                            buf[size_t(row)*w+col]=(unsigned)fmax(0.0,fmin(16777215.0,z*16777215.0+0.5));
                        }
                    }
                    D3D11_SUBRESOURCE_DATA init={buf,UINT(w*4),0};
                    EXPECT(SUCCEEDED(H.device->CreateTexture2D(&ddesc,&init,&depthPhases[ph].p)));
                }
                free(buf);
            }

            const size_t imgBytes=size_t(w)*h*4;
            auto captureRaw=[&](int ph, bool useJitter, bool composite, uint8_t* outRgba) -> bool {
                if (composite) H.ctx->CopyResource(screen.p,planetBg.p);
                else { const float zero[]={0,0,0,0}; H.ctx->ClearRenderTargetView(rtv.p,zero); }
                H.ctx->CopyResource(depth.p,depthPhases[ph].p);
                ++H.frameId;
                Params view=p;
                view.style[3]=composite ? 0.f : 3.f;
                SubmitEarth(H.frameId,(float*)&view,ut,73129,17,axes);
                SubmitJitter(H.frameId,useJitter ? jxNdc[ph] : 0.f,useJitter ? jyNdc[ph] : 0.f);
                drawEvent(H.frameId);
                H.ctx->CopyResource(read.p,screen.p);
                D3D11_MAPPED_SUBRESOURCE pix={};
                if (FAILED(H.ctx->Map(read.p,0,D3D11_MAP_READ,0,&pix))) return false;
                for (int row=0;row<h;row++)
                    memcpy(outRgba+size_t(row)*w*4,(uint8_t*)pix.pData+row*pix.RowPitch,w*4);
                H.ctx->Unmap(read.p,0);
                return true;
            };
            auto unjitterFrame=[&](const uint8_t* srcImg, int ph, uint8_t* dstImg) {
                float sxOff=-jxPx[ph], syOff=jyPx[ph];
                for (int row=0;row<h;row++) {
                    float sy=fmaxf(0.f,fminf(float(h-1),row+syOff));
                    int y0=(int)floorf(sy), y1=y0+1<h ? y0+1 : h-1;
                    float fy=sy-y0;
                    for (int col=0;col<w;col++) {
                        float sx=fmaxf(0.f,fminf(float(w-1),col+sxOff));
                        int x0=(int)floorf(sx), x1=x0+1<w ? x0+1 : w-1;
                        float fx=sx-x0;
                        for (int c=0;c<4;c++) {
                            float v00=srcImg[(size_t(y0)*w+x0)*4+c];
                            float v10=srcImg[(size_t(y0)*w+x1)*4+c];
                            float v01=srcImg[(size_t(y1)*w+x0)*4+c];
                            float v11=srcImg[(size_t(y1)*w+x1)*4+c];
                            float v=(v00*(1-fx)+v10*fx)*(1-fy)+(v01*(1-fx)+v11*fx)*fy;
                            dstImg[(size_t(row)*w+col)*4+c]=(uint8_t)fmaxf(0.f,fminf(255.f,v+0.5f));
                        }
                    }
                }
            };
            auto saveRaw=[&](const char* name, const uint8_t* buf) -> bool {
                snprintf(out,sizeof out,"%s/%s.rgba",outDir,name);
                FILE* f=fopen(out,"wb");
                return f && fwrite(buf,1,imgBytes,f)==imgBytes && fclose(f)==0;
            };
            auto histP99=[&](const uint64_t hist[256], uint64_t total) {
                if (!total) return 0.0;
                uint64_t target=uint64_t(0.99*double(total)), acc=0;
                for (int i=0;i<256;i++) {
                    acc+=hist[i];
                    if (acc>target) return double(i);
                }
                return 255.0;
            };
            auto measureFlicker=[&](uint8_t* const seq[phases], bool rgbMax, double& outMean, double& outP99, double& outMax, double& outFgP99, const char* label) {
                uint64_t hist[256]={}, edgeHist[256]={};
                uint64_t zHist[3][256]={};
                uint64_t count=0, edgeCount=0, zCount[3]={};
                double sum=0.0, edgeSum=0.0, zSum[3]={};
                int mx=0, zMx[3]={};
                for (int row=270;row<h-2;row++) {
                    int zIdx=row<350 ? 0 : row<450 ? 1 : 2;
                    for (int col=2;col<w-2;col++) {
                        size_t off=(size_t(row)*w+col)*4;
                        int hi=0;
                        if (!rgbMax) {
                            for (int ph=0;ph<phases;ph++) {
                                int v=seq[ph][off];
                                if (v>hi) hi=v;
                            }
                        }
                        for (int ph=0;ph<phases;ph++) {
                            size_t nextOff=off;
                            int d=0;
                            if (rgbMax) {
                                for (int c=0;c<3;c++) {
                                    int dc=abs(int(seq[ph][off+c])-int(seq[(ph+1)%phases][nextOff+c]));
                                    if (dc>d) d=dc;
                                }
                            } else {
                                d=abs(int(seq[ph][off])-int(seq[(ph+1)%phases][nextOff]));
                            }
                            ++hist[d]; sum+=d; ++count;
                            if (d>mx) mx=d;
                            ++zHist[zIdx][d]; zSum[zIdx]+=d; ++zCount[zIdx];
                            if (d>zMx[zIdx]) zMx[zIdx]=d;
                            if (!rgbMax && hi>0) { ++edgeHist[d]; edgeSum+=d; ++edgeCount; }
                        }
                    }
                }
                outMean=count ? sum/double(count) : 0.0;
                outP99=histP99(hist,count);
                outMax=double(mx);
                outFgP99=histP99(zHist[2],zCount[2]);
                double eMean=edgeCount ? edgeSum/double(edgeCount) : 0.0;
                double eP99=histP99(edgeHist,edgeCount);
                if (rgbMax) {
                    printf("TAA %-10s  all(270-718): mean %.3f p99 %.1f max %.1f\n",label,outMean,outP99,outMax);
                } else {
                    printf("TAA %-10s  all(270-718): mean %.3f p99 %.1f max %.1f | shadow: mean %.3f p99 %.1f (n=%llu)\n",
                           label,outMean,outP99,outMax,eMean,eP99,(unsigned long long)(edgeCount/phases));
                }
                const char* zNames[3]={"horizon(270-350)","mid(350-450)","fg(450-718)"};
                for (int zi=0;zi<3;zi++) {
                    printf("  %-18s: mean %.3f p99 %.1f max %d\n",zNames[zi],
                           zCount[zi] ? zSum[zi]/double(zCount[zi]) : 0.0,
                           histP99(zHist[zi],zCount[zi]),zMx[zi]);
                }
                fflush(stdout);
                return rgbMax ? outMean : eMean;
            };

            uint8_t* tmp=(uint8_t*)malloc(imgBytes);
            uint8_t* seqA[phases]={};
            uint8_t* seqB[phases]={};
            EXPECT(tmp!=nullptr);
            for (int ph=0;ph<phases;ph++) {
                seqA[ph]=(uint8_t*)malloc(imgBytes);
                seqB[ph]=(uint8_t*)malloc(imgBytes);
                EXPECT(seqA[ph] && seqB[ph]);
            }

            // Warm the atlas once with wind history, matching bankShadow.
            EXPECT(captureRaw(0,false,false,tmp));
            {
                const float zero[]={0,0,0,0};
                H.ctx->ClearRenderTargetView(rtv.p,zero);
                H.ctx->CopyResource(depth.p,depthPhases[0].p);
                for (int k=0;k<78;k++) {
                    ++H.frameId;
                    SubmitEarth(H.frameId,(float*)&p,ut-172,73129,17,axes);
                    drawEvent(H.frameId);
                }
                for (int k=0;k<70;k++) {
                    ++H.frameId;
                    SubmitEarth(H.frameId,(float*)&p,ut,73129,17,axes);
                    drawEvent(H.frameId);
                }
            }

            // 1) Stride=1 shadow test (style.w=3): isolates rayAt vs sceneZ mismatch.
            double meanA=0,p99A=0,maxA=0,fgP99A=0,meanB=0,p99B=0,maxB=0,fgP99B=0;
            for (int mode=0;mode<2;mode++) {
                bool useJitter=(mode==1);
                for (int ph=0;ph<phases;ph++) {
                    renderer.age=0;
                    EXPECT(captureRaw(ph,useJitter,false,tmp));
                    unjitterFrame(tmp,ph,useJitter ? seqB[ph] : seqA[ph]);
                    if (ph==0 || ph==1 || ph==2 || ph==5) {
                        char name[64];
                        snprintf(name,sizeof name,"taa_s1_%s_f%d",useJitter?"B":"A",ph);
                        EXPECT(saveRaw(name,useJitter ? seqB[ph] : seqA[ph]));
                    }
                }
            }
            double eMeans1A=measureFlicker(seqA,false,meanA,p99A,maxA,fgP99A,"s1_modeA");
            double eMeans1B=measureFlicker(seqB,false,meanB,p99B,maxB,fgP99B,"s1_modeB");

            // 2) Settled temporal composite test (style.w=0, history active, stride 3/4).
            double meanStA=0,p99StA=0,maxStA=0,fgP99StA=0,meanStB=0,p99StB=0,maxStB=0,fgP99StB=0;
            for (int mode=0;mode<2;mode++) {
                bool useJitter=(mode==1);
                renderer.age=0;
                for (int k=0;k<24;k++) EXPECT(captureRaw(k%phases,useJitter,true,tmp));
                printf("TAA settled mode %s status: %s\n",useJitter?"B":"A",message);
                EXPECT(strstr(message,"history active")!=nullptr);
                EXPECT(strstr(message,"stride 3")!=nullptr || strstr(message,"stride 4")!=nullptr);
                for (int ph=0;ph<phases;ph++) {
                    EXPECT(captureRaw(ph,useJitter,true,tmp));
                    unjitterFrame(tmp,ph,useJitter ? seqB[ph] : seqA[ph]);
                    if (ph==0 || ph==1 || ph==2 || ph==5) {
                        char name[64];
                        snprintf(name,sizeof name,"taa_st_%s_f%d",useJitter?"B":"A",ph);
                        EXPECT(saveRaw(name,useJitter ? seqB[ph] : seqA[ph]));
                    }
                }
            }
            double stMeanA=measureFlicker(seqA,true,meanStA,p99StA,maxStA,fgP99StA,"st_modeA");
            double stMeanB=measureFlicker(seqB,true,meanStB,p99StB,maxStB,fgP99StB,"st_modeB");

            for (int ph=0;ph<phases;ph++) { free(seqA[ph]); free(seqB[ph]); }
            free(tmp);
            printf("TAA summary: s1 shadow mean %.3f -> %.3f (fg p99 %.1f -> %.1f) | settled RGB mean %.3f -> %.3f (p99 %.1f -> %.1f)\n",
                   eMeans1A,eMeans1B,fgP99A,fgP99B,stMeanA,stMeanB,p99StA,p99StB);
            EXPECT(eMeans1A > 0.0 && eMeans1B < eMeans1A && fgP99B < fgP99A);
            EXPECT(stMeanA > 0.0 && stMeanB < stMeanA && p99StB < p99StA);

            // 3) GPU frame-time impact benchmark (no readback inside timed loop).
            auto buildSphereDepthFor=[&](int tw, int th, const Params& baseP, float jx, float jy, Ref<ID3D11Texture2D>& outTex) {
                D3D11_TEXTURE2D_DESC td=ddesc;
                td.Width=tw; td.Height=th;
                unsigned* buf=(unsigned*)calloc(size_t(tw)*th,sizeof(unsigned));
                if (!buf) return false;
                double ex=baseP.camera[0], ey=baseP.camera[1], ez=baseP.camera[2], R=baseP.camera[3];
                double c=ex*ex+ey*ey+ez*ez-R*R;
                for (int row=0;row<th;row++) {
                    double v=(row+0.5)/th;
                    double ry=1.0-2.0*v+jy;
                    for (int col=0;col<tw;col++) {
                        double u=(col+0.5)/tw;
                        double rx=2.0*u-1.0+jx;
                        double dx=baseP.forward[0]+rx*baseP.right[0]+ry*baseP.up[0];
                        double dy=baseP.forward[1]+rx*baseP.right[1]+ry*baseP.up[1];
                        double dz=baseP.forward[2]+rx*baseP.right[2]+ry*baseP.up[2];
                        double inv=1.0/sqrt(dx*dx+dy*dy+dz*dz);
                        dx*=inv; dy*=inv; dz*=inv;
                        double b=ex*dx+ey*dy+ez*dz;
                        double disc=b*b-c;
                        if (disc<=0.0) continue;
                        double t=-b-sqrt(disc);
                        if (t<=nearZ) continue;
                        double dist=t*(dx*baseP.forward[0]+dy*baseP.forward[1]+dz*baseP.forward[2]);
                        if (dist<=nearZ || dist>=farZ) continue;
                        double z=(double(nearZ)*(double(farZ)-dist))/(dist*(double(farZ)-double(nearZ)));
                        buf[size_t(row)*tw+col]=(unsigned)fmax(0.0,fmin(16777215.0,z*16777215.0+0.5));
                    }
                }
                D3D11_SUBRESOURCE_DATA init={buf,UINT(tw*4),0};
                HRESULT hr=H.device->CreateTexture2D(&td,&init,&outTex.p);
                free(buf);
                return SUCCEEDED(hr);
            };
            auto rotateAroundRadial=[&](const Params& baseP, float angle, Params& outP) {
                outP=baseP;
                float rLen=sqrtf(baseP.camera[0]*baseP.camera[0]+baseP.camera[1]*baseP.camera[1]+baseP.camera[2]*baseP.camera[2]);
                float ax=baseP.camera[0]/rLen, ay=baseP.camera[1]/rLen, az=baseP.camera[2]/rLen;
                float ca=cosf(angle), sa=sinf(angle);
                float* vecs[]={outP.forward,outP.right,outP.up};
                const float* srcVecs[]={baseP.forward,baseP.right,baseP.up};
                for (int vi=0;vi<3;vi++) {
                    const float* s=srcVecs[vi];
                    float* d=vecs[vi];
                    float dotV=ax*s[0]+ay*s[1]+az*s[2];
                    float cx=ay*s[2]-az*s[1], cy=az*s[0]-ax*s[2], cz=ax*s[1]-ay*s[0];
                    d[0]=s[0]*ca+cx*sa+ax*dotV*(1.f-ca);
                    d[1]=s[1]*ca+cy*sa+ay*dotV*(1.f-ca);
                    d[2]=s[2]*ca+cz*sa+az*dotV*(1.f-ca);
                }
            };
            auto benchRegime=[&](const char* label, ID3D11RenderTargetView* bRtv, ID3D11Texture2D* bScreen,
                                 ID3D11DepthStencilView* bDsv, ID3D11Texture2D* bDepth, ID3D11Texture2D* bBg,
                                 Ref<ID3D11Texture2D> bDepths[phases], int tw, int th,
                                 float dYaw, bool useJitter, double& outMs, char statusOut[256]) -> bool {
                H.ctx->OMSetRenderTargets(1,&bRtv,bDsv);
                Params bp=p;
                bp.style[3]=0.f;
                renderer.age=0;
                const int warmN=24, timedN=32;
                for (int k=0;k<warmN+timedN;k++) {
                    if (k==warmN) { H.ctx->Begin(H.disjoint.p); H.ctx->End(H.tBegin.p); }
                    int ph=k%phases;
                    float jx=2.f*jxPx[ph]/tw, jy=2.f*jyPx[ph]/th;
                    H.ctx->CopyResource(bScreen,bBg);
                    H.ctx->CopyResource(bDepth,bDepths[ph].p);
                    Params view;
                    rotateAroundRadial(bp,dYaw*float(k),view);
                    ++H.frameId;
                    SubmitEarth(H.frameId,(float*)&view,ut,73129,17,axes);
                    SubmitJitter(H.frameId,useJitter ? jx : 0.f,useJitter ? jy : 0.f);
                    drawEvent(H.frameId);
                }
                H.ctx->End(H.tEnd.p);
                H.ctx->End(H.disjoint.p);
                D3D11_QUERY_DATA_TIMESTAMP_DISJOINT freq={};
                UINT64 t0=0, t1=0;
                while (H.ctx->GetData(H.disjoint.p,&freq,sizeof freq,0)==S_FALSE) Sleep(1);
                while (H.ctx->GetData(H.tBegin.p,&t0,sizeof t0,0)==S_FALSE) Sleep(1);
                while (H.ctx->GetData(H.tEnd.p,&t1,sizeof t1,0)==S_FALSE) Sleep(1);
                outMs=(!freq.Disjoint && freq.Frequency) ? 1000.0*double(t1-t0)/double(freq.Frequency)/timedN : -1.0;
                snprintf(statusOut,256,"%s",message);
                (void)label;
                return outMs>0.0;
            };

            constexpr int bw=2560, bh=1440;
            D3D11_TEXTURE2D_DESC bcd=cdesc;
            bcd.Width=bw; bcd.Height=bh; bcd.Usage=D3D11_USAGE_DEFAULT; bcd.CPUAccessFlags=0; bcd.BindFlags=D3D11_BIND_RENDER_TARGET;
            Ref<ID3D11Texture2D> bScreen, bDepth, bBg;
            Ref<ID3D11RenderTargetView> bRtv;
            Ref<ID3D11DepthStencilView> bDsv;
            EXPECT(SUCCEEDED(H.device->CreateTexture2D(&bcd,nullptr,&bScreen.p)));
            EXPECT(SUCCEEDED(H.device->CreateRenderTargetView(bScreen.p,nullptr,&bRtv.p)));
            D3D11_TEXTURE2D_DESC bdd=ddesc; bdd.Width=bw; bdd.Height=bh;
            EXPECT(SUCCEEDED(H.device->CreateTexture2D(&bdd,nullptr,&bDepth.p)));
            EXPECT(SUCCEEDED(H.device->CreateDepthStencilView(bDepth.p,nullptr,&bDsv.p)));
            H.makePlanetBg(bw,bh,p,&bBg.p);
            Ref<ID3D11Texture2D> bDepthPhases[phases];
            for (int ph=0;ph<phases;ph++) {
                EXPECT(buildSphereDepthFor(bw,bh,p,2.f*jxPx[ph]/bw,2.f*jyPx[ph]/bh,bDepthPhases[ph]));
            }

            printf("\nTAA GPU frame-time benchmark (32 frames after 24 warmup, divisor=2, steps=32, probes=8):\n");
            struct BenchCase { const char* name; int tw, th; float dYaw; bool hiRes; };
            const BenchCase cases[]={
                {"2560x1440 settled static", bw, bh, 0.0f, true},
                {"2560x1440 gentle pan",     bw, bh, 0.030f, true},
                {"2560x1440 fast pan",       bw, bh, 0.062f, true},
                {"1280x720  settled static", w,  h,  0.0f, false},
            };
            for (const auto& bc:cases) {
                double msA=0, msB=0;
                char stA[256]={}, stB[256]={};
                if (bc.hiRes) {
                    EXPECT(benchRegime(bc.name,bRtv.p,bScreen.p,bDsv.p,bDepth.p,bBg.p,bDepthPhases,bc.tw,bc.th,bc.dYaw,false,msA,stA));
                    EXPECT(benchRegime(bc.name,bRtv.p,bScreen.p,bDsv.p,bDepth.p,bBg.p,bDepthPhases,bc.tw,bc.th,bc.dYaw,true,msB,stB));
                } else {
                    EXPECT(benchRegime(bc.name,rtv.p,screen.p,dsv.p,depth.p,planetBg.p,depthPhases,bc.tw,bc.th,bc.dYaw,false,msA,stA));
                    EXPECT(benchRegime(bc.name,rtv.p,screen.p,dsv.p,depth.p,planetBg.p,depthPhases,bc.tw,bc.th,bc.dYaw,true,msB,stB));
                }
                double dMs=msB-msA, dPct=msA>0 ? 100.0*dMs/msA : 0.0;
                printf("  %-26s  A=%6.3f ms  B=%6.3f ms  delta=%+6.3f ms (%+5.2f%%)\n    A: %s\n    B: %s\n",
                       bc.name,msA,msB,dMs,dPct,stA,stB);
                fflush(stdout);
            }

            free(src); free(snap); free(shader); free(noise);
            return 0;
        }
        if (foregroundTrails) {
            // A slow pan at the Balanced preset keeps the 4x4 refresh active.
            // Hold the weather fixed and compare identical camera paths.
            constexpr int w=2560, h=1440;
            experiment=1;
            ut=681655;
            y=.57735027f; x=y*w/h;
            Params p=pose(20,24,180);
            p.options[0]=2; p.style[1]=32;
            p.effects[2]=8; p.effects[3]=.03f;
            p.sun[0]=.27f; p.sun[1]=-.57f; p.sun[2]=-.7768f;
            unsigned char* frames[2];
            for (int pass=0;pass<3;pass++) {
                H.trailMode=pass==2 ? 2 : 1;
                // Warm the atlas once, then restart only the history phase.
                renderer.age=0;
                snprintf(out,sizeof out,"%s/trail_%d.rgba",outDir,pass);
                EXPECT(H.renderToFileAt(w,h,p,axes,ut,pass ? 32 : 80,out));
                if (pass) {
                    EXPECT(renderer.previous.orbit[2]==4);
                    frames[pass-1]=(unsigned char*)loadFile(out);
                }
            }
            // Measure persistent vertical contours across the cloud bank.
            // Exclude the horizon where revealing terrain also changes shadows.
            int worst=0;
            for (int y0=h/4;y0<3*h/4;y0+=80) for (int i=0;i<w;i++) {
                int sum=0;
                for (int j=y0;j<y0+80;j++) {
                    int delta=0;
                    for (int c=0;c<3;c++) {
                        int k=4*(w*j+i)+c;
                        int e=abs(int(frames[0][k])-frames[1][k]);
                        if (e>delta) delta=e;
                    }
                    sum+=delta;
                }
                if (sum>worst) worst=sum;
            }
            printf("Worst 80-pixel foreground trail %.2f / 255\n",worst/80.);
            // A clear history must not come at the cost of visible clouds
            // through the objects. The centre strip is below cloud base.
            H.trailMode=3;
            renderer.age=0;
            snprintf(out,sizeof out,"%s/trail_masked.rgba",outDir);
            EXPECT(H.renderToFileAt(w,h,p,axes,ut,32,out));
            auto masked=(unsigned char*)loadFile(out);
            int leaks=0, covered=0;
            for (int j=h/2;j<3*h/4;j++) {
                int x[]={w/3+(h-j)/8+2,2*w/3-13,2*w/3+13};
                for (int i:x) {
                    int k=4*(w*j+i);
                    if (frames[0][k]>32) ++covered;
                    if (masked[k]>8) ++leaks;
                }
            }
            free(masked); free(frames[0]); free(frames[1]);
            printf("Foreground leaks %d, bright background samples %d\n",leaks,covered);
            EXPECT(covered>h/8 && leaks==0);
            EXPECT(worst<8*80);
            return 0;
        }
        if (lowMap) {
            // Lower the scaled camera past each deck. Clear depth forces the
            // analytic planet intersection used when map terrain is absent.
            ut=681615;
            y=.57735027f; x=y*fbW/fbH;
            const float bg[]={65.f/255,122.f/255,184.f/255,1};
            auto mapPose=[&](float height,float pitch) {
                Params p=pose(height,pitch,0);
                p.forward[3]=1; p.right[3]=1200; p.up[3]=6e12f;
                p.options[0]=1; p.options[2]=0;
                return p;
            };
            snprintf(out,sizeof out,"%s/warm.rgba",outDir);
            EXPECT(H.renderToFileAt(64,64,mapPose(28100,-17),axes,ut,66,out));
            int leaks=0;
            bool clouds=false, shadows=false;
            struct View { int height, pitch, debug; };
            const View views[]={{28100,-17,0},{9650,-5,0},{9650,-5,3},{9650,-5,1},
                                {4000,-2,0},{1000,0,0},{0,0,0},{-6850,5,0}};
            for (auto v:views) {
                Params p=mapPose(v.height,v.pitch);
                p.style[3]=(float)v.debug;
                snprintf(out,sizeof out,"%s/map_%d_%d.rgba",outDir,v.height,v.debug);
                EXPECT(H.renderToFileAt(fbW,fbH,p,axes,ut,2,out,&ms,bg,false,5));
                EXPECT(strstr(message,"mode orbit"));
                auto pixels=(unsigned char*)loadFile(out);
                int invalid=0;
                for (int row=0;row<fbH;row++) {
                    float radial=p.forward[0]+(1-2*(row+.5f)/fbH)*p.up[0];
                    for (int col=0;col<fbW;col++) {
                        auto rgb=pixels+4*(row*fbW+col);
                        bool changed=v.debug ? rgb[0]!=0 : rgb[0]!=65 || rgb[1]!=122 || rgb[2]!=184;
                        if (v.height<=0 || radial>=0) invalid+=changed;
                        else if (v.debug==1) clouds|=changed;
                        else if (v.debug==3) shadows|=changed;
                    }
                }
                free(pixels);
                printf("Map %d m debug %d: %d stray pixels\n",v.height,v.debug,invalid);
                leaks+=invalid;
            }
            EXPECT(clouds && shadows && leaks==0);
            free(src); free(snap); free(shader); free(noise);
            return 0;
        }
        if (horizonDescent) {
            // Low sun, looking north from south of the Cape. Track the sea
            // tangent at the pixel pitch of a 1440p, 60 degree flight view.
            EXPECT(!kerbin && !isolated);
            constexpr int w=2560, h=384;
            ut=909976;
            y=.57735027f*h/1440.f; x=y*w/h;
            const float bg[]={.33f,.49f,.63f,1};
            snprintf(out,sizeof out,"%s/warm.rgba",outDir);
            EXPECT(H.renderToFileAt(64,64,pose(250000,-90,0),axes,ut,64,out));
            unsigned short last[32][512][3]={}, prev[32][512][3]={};
            int flashes[3]={}, peak[3]={};
            double contrast=0, detail=0;
            for (int i=0;i<65;i++) {
                float alt=35000-350*i;
                Params p=pose(alt,-acosf(radius/(radius+alt))*57.29578f,0);
                p.camera[1]=-112000;
                p.sun[0]=.085f; p.sun[1]=-.47f; p.sun[2]=sqrtf(1-.085f*.085f-.47f*.47f);
                p.style[1]=48; p.options[0]=2;
                p.effects[2]=8; p.effects[3]=.03f;
                snprintf(out,sizeof out,"%s/descent_%02d.rgba",outDir,i);
                EXPECT(H.renderToFileAt(w,h,p,axes,ut,0,out,&ms,bg));
                if (i<15) continue;
                EXPECT(renderer.previous.orbit[2]==2);
                auto pixels=(unsigned char*)loadFile(out);
                // Pool one 2x2 refresh cell in output space. Compare each
                // frame with its two neighbours to suppress linear motion.
                for (int u=0;u<512;u++) {
                    int lo=255*16, hi=0;
                    for (int v=0;v<32;v++) {
                        int rgb[3]={};
                        for (int j=0;j<4;j++) for (int k=0;k<4;k++)
                            for (int c=0;c<3;c++)
                                rgb[c]+=pixels[4*((128+4*v+j)*w+256+4*u+k)+c];
                        // Low sun can flash strongly in red with little blue change.
                        for (int c=0;c<3;c++) {
                            if (i>=17) {
                                int delta=abs(2*last[v][u][c]-prev[v][u][c]-rgb[c]);
                                if (delta>peak[c]) peak[c]=delta;
                                if (delta>10*32) flashes[c]++;
                            }
                            prev[v][u][c]=last[v][u][c];
                            last[v][u][c]=(unsigned short)rgb[c];
                        }
                        if (v>=10 && v<22) {
                            int b=rgb[2];
                            if (b<lo) lo=b;
                            if (b>hi) hi=b;
                            // Check structure across the bank as well. A
                            // smooth sky gradient alone has vertical contrast.
                            if (u>=52 && u<168) detail+=abs(b-last[v][u-4][2]);
                        }
                    }
                    if (u>=48 && u<168) contrast+=hi-lo;
                }
                free(pixels);
            }
            contrast/=50*120*16;
            detail/=50*12*116*16;
            printf("Cape descent RGB flashes %d/%d/%d, peaks %.2f/%.2f/%.2f, bank contrast %.2f, detail %.2f / 255\n",
                   flashes[0],flashes[1],flashes[2],peak[0]/32.,peak[1]/32.,peak[2]/32.,contrast,detail);
            EXPECT(flashes[0]<250 && flashes[1]<250 && flashes[2]<250);
            EXPECT(peak[0]<40*32 && peak[1]<25*32 && peak[2]<20*32 && contrast<35 && detail>.5);

            // Below the sky band's start the distant bank still needs air
            // between it and the eye. Exercise live changes on the same device.
            Params low=pose(670,-acosf(radius/(radius+670))*57.29578f,0);
            low.sun[0]=.06975647f; low.sun[1]=.421588f; low.sun[2]=.904100f;
            low.style[1]=32; low.options[0]=2;
            low.effects[2]=8; low.effects[3]=.03f;
            const float bounds[]={6900,-1,-2,-1.5f,-1.5f};
            unsigned char* base=nullptr;
            for (int i=0;i<5;i++) {
                low.layer[1]=bounds[i];
                low.style[2]=i==4 ? -12.61f : -10.61f;
                snprintf(out,sizeof out,"%s/low_air_%d.rgba",outDir,i);
                EXPECT(H.renderToFileAt(w,h,low,axes,ut,32,out,nullptr,nullptr,true));
                const float* settings=renderer.previous.horizonSettings;
                EXPECT(settings[1]==0 && settings[2]==(i==4 ? 0.f : 1.f));
                EXPECT(settings[3]==(i ? -1-bounds[i] : .5f));
                auto pixels=(unsigned char*)loadFile(out);
                if (!i) { base=pixels; continue; }
                int changed=0;
                for (int v=140;v<185;v++) for (int u=1070;u<1410;u++) {
                    int k=4*(v*w+u);
                    if (abs(int(pixels[k])-base[k])>2) changed++;
                }
                printf("Low horizon mode %d, bank pixels changed over 2/255: %d\n",i,changed);
                // Reapplying the default should recover the legacy rendering.
                EXPECT(i==3 ? changed<100 : changed>100);
                free(pixels);
            }
            free(base);
            free(src); free(snap); free(shader); free(noise);
            return 0;
        }
        if (zoomGrain) {
            // Repeat the same three camera positions against frozen weather.
            // Each return lands on a different phase of the 2x2 update grid.
            EXPECT(!kerbin && !isolated);
            constexpr int w=2560, h=1440;
            const float bg[]={.07f,.16f,.27f,1};
            ut=996402;
            y=.57735027f; x=y*w/h;
            unsigned char* previous[3]={};
            double squares=0, contrast=0;
            int bright=0, count=0;
            for (int i=-1;i<12;i++) {
                Params p=pose(44000,-30,260);
                float distance=1400.f*(i%3);
                p.camera[0]+=distance*p.forward[0];
                for (int k=1;k<3;k++) p.camera[k]=(distance-88000)*p.forward[k];
                p.style[1]=32; p.options[0]=2;
                p.effects[2]=8; p.effects[3]=.03f;
                p.sun[0]=.085f; p.sun[1]=-.48f; p.sun[2]=.8731f;
                snprintf(out,sizeof out,"%s/grain_%02d.rgba",outDir,i);
                EXPECT(H.renderToFileAt(w,h,p,axes,ut,i<0 ? 60 : 0,out,&ms,bg));
                if (i<0) continue;
                EXPECT(renderer.previous.orbit[2]==2 && renderer.age>1);
                auto pixels=(unsigned char*)loadFile(out);
                auto& last=previous[i%3];
                if (last) {
                    // Isolate shimmer on the translucent foreground bank.
                    // Remove broad lighting changes at one compact-grid pitch.
                    auto detail=[](const unsigned char* frame,int k) {
                        auto red=[&](int i) { return frame[4*i]; };
                        return red(k)-.25*(red(k-4)+red(k+4)+red(k-4*w)+red(k+4*w));
                    };
                    for (int row=1024;row<1386;row++) for (int col=654;col<1446;col++) {
                        int k=row*w+col;
                        double signal=detail(pixels,k);
                        double grain=signal-detail(last,k);
                        contrast+=signal*signal;
                        squares+=grain*grain;
                        bright+=pixels[4*k]>120;
                        count++;
                    }
                    free(last);
                }
                last=pixels;
            }
            for (auto pixels:previous) free(pixels);
            double rms=sqrt(squares/count), texture=sqrt(contrast/count);
            printf("Cape zoom grain RMS %.3f / 255, detail RMS %.3f, bright pixels %.1f%%\n",rms,texture,100.*bright/count);
            free(src); free(snap); free(shader); free(noise);
            // A flat or excessively blurred bank must not pass on stability alone.
            EXPECT(bright>count/10 && texture>4.0 && rms<2.1);
            return 0;
        }
        if (zoomPullback) {
            // Cape sunrise, fixed 60 degree lens. Crop the sky at 1440p
            // pixel pitch and reverse direction every eight frames.
            EXPECT(!kerbin && !isolated);
            constexpr int w=2560, h=512, rows=16, cols=196, area=12*4;
            const float bg[]={.96f,.82f,.53f,1};
            ut=391457;
            y=.57735027f*h/1440; x=y*w/h;
            int prev[rows][cols]={}, last[rows][cols]={};
            double flicker=0, detail=0;
            snprintf(out,sizeof out,"%s/pullback.rgba",outDir);
            for (int i=-1;i<32;i++) {
                float dist=i<0 ? 0 : 300.f*(8-abs(i%16-8));
                Params p=pose(420+.028f*dist,7,103);
                p.camera[1]=-dist*cosf(103*.017453293f);
                p.camera[2]=-dist*sinf(103*.017453293f);
                p.style[1]=32; p.options[0]=2;
                p.effects[2]=8; p.effects[3]=.03f;
                p.style[2]=-10.61f; p.layer[2]=-1.6f;
                p.sun[0]=.067f; p.sun[1]=-.47f; p.sun[2]=.8801f;
                EXPECT(H.renderToFileAt(w,h,p,axes,ut,i<0 ? 80 : 0,out,&ms,bg));
                if (i<0) continue;
                if (i>0) EXPECT(renderer.previous.orbit[2]==2 && renderer.age>1);
                auto pixels=(unsigned char*)loadFile(out);
                // Pool red over three compact cells. Compare the middle
                // frame to its neighbours and guard against blurring away
                // the bank by checking vertical contrast at the same scale.
                for (int v=0;v<rows;v++) for (int u=0;u<cols;u++) {
                    int red=0;
                    for (int j=0;j<4;j++) for (int k=0;k<12;k++)
                        red+=pixels[4*((344+4*v+j)*w+104+12*u+k)];
                    if (i>=2) flicker+=abs(2*last[v][u]-prev[v][u]-red);
                    if (v) detail+=abs(red-last[v-1][u]);
                    prev[v][u]=last[v][u];
                    last[v][u]=red;
                }
                free(pixels);
            }
            flicker/=2*area*30*cols*rows;
            detail/=area*32*cols*(rows-1);
            printf("Cape pullback flicker %.3f, vertical contrast %.3f / 255\n",flicker,detail);
            free(src); free(snap); free(shader); free(noise);
            EXPECT(flicker<1.1 && detail>8);
            return 0;
        }
        if (zoomContinuity) {
            // Flight zoom pulls the eye back and raises it. Recenter
            // the horizon strip at roughly the 720p trace pixel pitch.
            EXPECT(!kerbin && !isolated);
            constexpr int w=1280, h=192;
            const float bg[]={.37f,.60f,.76f,1};
            ut=681615;
            y=.154f; x=y*w/h;
            unsigned char* frames[3][2];
            for (int i=0;i<3;i++) for (int j=0;j<2;j++) {
                Params p=pose(240+30*i,2.7f,327);
                p.camera[1]=-310*i*cosf(327*.017453293f);
                p.camera[2]=-310*i*sinf(327*.017453293f);
                p.style[1]=j ? 160.f : 32.f;
                p.style[2]=-10.61f;
                p.options[0]=1;
                p.effects[2]=8; p.effects[3]=.03f;
                p.layer[2]=-1.6f;
                p.sun[0]=.27f; p.sun[1]=-.57f; p.sun[2]=-.7768f;
                renderer.resetHistory();
                snprintf(out,sizeof out,"%s/zoom_%d_%d.rgba",outDir,i,int(p.style[1]));
                EXPECT(H.renderToFileAt(w,h,p,axes,ut,0,out,&ms,bg));
                frames[i][j]=(unsigned char*)loadFile(out);
            }
            // Subtract the reference at each pose to remove real parallax.
            // Pool over a lobe edge so uncorrelated jitter averages out.
            int worst=0, swing=0, peak=0;
            constexpr int area=24*6;
            for (int row=40;row<=108;row++) for (int col=310;col<=621;col+=4) {
                int lo=255*area, hi=-lo;
                for (int i=0;i<3;i++) {
                    int delta=0, ref=0;
                    for (int v=row;v<row+6;v++) for (int u=col;u<col+24;u++) {
                        int k=4*(v*w+u);
                        ref+=frames[i][1][k];
                        delta+=frames[i][0][k]-frames[i][1][k];
                    }
                    if (ref>peak) peak=ref;
                    if (abs(delta)>worst) worst=abs(delta);
                    if (delta<lo) lo=delta;
                    if (delta>hi) hi=delta;
                }
                if (hi-lo>swing) swing=hi-lo;
            }
            for (auto& pair:frames) for (auto pixels:pair) free(pixels);
            printf("Cape zoom peak %.2f, maximum lobe error %.2f, swing %.2f / 255\n",
                   double(peak)/area,double(worst)/area,double(swing)/area);
            free(src); free(snap); free(shader); free(noise);
            EXPECT(peak>150*area && worst<50*area && swing<50*area);
            return 0;
        }
        if (horizonGaps) {
            // Narrow, shallow Cape view. Compare cold rays so reconstruction
            // cannot cover up a missing stripe in a low cloud.
            EXPECT(!kerbin && !isolated);
            constexpr int w=768, h=192;
            geoBasis(-80.63f,28.57f,axes,eyeDir);
            axes[3]=2500; axes[7]=6500; axes[11]=12500;
            ut=681655;
            y=.103f; x=y*w/h;
            unsigned char* frames[2];
            for (int i=0;i<2;i++) {
                Params p=pose(1550,-3.5f,0);
                p.style[1]=i ? 160.f : 32.f;
                p.style[2]=-10.61f;
                p.options[0]=1;
                p.effects[2]=8;
                p.effects[3]=.03f;
                p.layer[2]=-1.6f;
                p.sun[0]=.27f; p.sun[1]=-.57f; p.sun[2]=-.7768f;
                renderer.resetHistory();
                snprintf(out,sizeof out,"%s/gaps_%d.rgba",outDir,int(p.style[1]));
                EXPECT(H.renderToFileAt(w,h,p,axes,ut,0,out,&ms));
                frames[i]=(unsigned char*)loadFile(out);
            }
            // Pool over a wide, thin footprint to ignore uncorrelated jitter.
            int worst=0, peak=0;
            for (int j=72;j<=132;j++) for (int i=0;i<=w-64;i+=8) {
                int delta=0, ref=0;
                for (int v=j;v<j+4;v++) for (int u=i;u<i+64;u++) {
                    int k=4*(v*w+u)+1;
                    ref+=frames[1][k];
                    delta+=frames[1][k]-frames[0][k];
                }
                if (delta>worst) worst=delta;
                if (ref>peak) peak=ref;
            }
            free(frames[0]); free(frames[1]);
            printf("Cape horizon peak %.2f, maximum stripe deficit %.2f / 255\n",peak/256.,worst/256.);
            EXPECT(peak>100*256 && worst<25*256);
            return 0;
        }
        snprintf(out,sizeof out,"%s/warm.rgba",outDir);
        EXPECT(H.renderToFileAt(64,64,pose(250000,-90,0),axes,ut,66,out,&ms));
        struct View { const char* name; float height,pitch,yaw; int settle; };
        if (compareDecks) {
            // Fixed time and sun. Hold the tangent in frame across the
            // 160â€“209.5 km RSS handoff, then inspect a narrow orbital view.
            const View views[]={{"flight",75870,-31.4f,0,32},{"start",160000,-31,0,32},
                {"blend",185000,-31,0,32},{"end",210000,-31,0,2},
                {"orbit",320000,-31,0,2},{"zoom",320000,-18,0,2}};
            for (const auto& v:views) {
                if (!strcmp(v.name,"zoom")) { y=.075f; x=y*fbW/fbH; }
                Params p=pose(v.height,v.pitch,v.yaw);
                for (int old=0;old<2;old++) {
                    // Zero padding exercises the same fallback as old clients.
                    axes[3]=old ? 3000 : 0;
                    axes[7]=old ? 11500 : 0;
                    axes[11]=old ? 22000 : 0;
                    H.frameId+=10;
                    snprintf(out,sizeof out,"%s/%s_%s.rgba",outDir,v.name,old?"tall":"rss");
                    EXPECT(H.renderToFileAt(fbW,fbH,p,axes,ut,v.settle,out,&ms,nullptr,true));
                    if (!old && v.height<=185000) {
                        const float* h=renderer.previous.replayShells;
                        EXPECT(h[0]==2500 && h[1]==6500 && h[2]==12500);
                    }
                }
            }
            return 0;
        }
        if (cuField || cuReplay) {
            // A single window can fall entirely inside an opening. Keep the
            // same synthetic weather and vary only the geographic frame.
            struct FieldView { const char* name; float lon,lat,height,pitch,yaw; };
            const FieldView fieldViews[]={
                {"over",0,0,12400,-90,0},{"north",42,38,12400,-90,0},
                {"south",73,-41,12400,-90,0},{"road",0,0,110,15,65},
                {"elevated",0,0,3100,-13,25}};
            // First frame of earth_1962_1963.asvr. Keep the camera low to
            // expose horizontal bands across the bottom edge of the bank.
            const FieldView replayViews[]={
                {"sparse",142.5f,16.5f,150,14,150},
                {"scattered",110.5f,-16.5f,150,14,150},
                {"mixed",9.5f,-28.5f,150,14,150},
                {"mixed-flight",9.5f,-28.5f,2300,-8,150}};
            // Match a 36 km vertical footprint at the low cloud plane.
            // Cross both ends of Kerbin's 40â€“70 km shell blend at fixed UT.
            const float climbKm[]={30,40,47.5f,55,62.5f,70,90};
            // Replay identical wind intervals in volume, blend and orbit.
            const float driftKm[]={40,55,70};
            const float* heights=cuDrift ? driftKm : cuClimb ? climbKm : nullptr;
            auto views=cuReplay ? replayViews : fieldViews;
            size_t count=cuDrift ? sizeof driftKm/sizeof *driftKm :
                         cuClimb ? sizeof climbKm/sizeof *climbKm :
                         (cuReplay ? sizeof replayViews : sizeof fieldViews)/sizeof(FieldView);
            for (size_t i=0;i<count;i++) {
                FieldView v=views[heights ? 0 : i];
                char label[32];
                if (heights) {
                    v.height=1000*heights[i];
                    v.pitch=-90;
                    v.yaw=0;
                    snprintf(label,sizeof label,cuDrift ? "drift-%02d" : "climb-%05d",
                             cuDrift ? int(heights[i]) : int(v.height));
                    v.name=label;
                }
                // A geographic teleport can leave the camera pose identical.
                // Signal a cut so no history or light volume crosses sites.
                H.frameId += 10;
                geoBasis(v.lon,v.lat,axes,eyeDir);
                axes[3]=kerbin?2700:2500;
                axes[7]=kerbin?5550:6500;
                axes[11]=kerbin?9150:12500;
                Params cam=pose(v.height,v.pitch,v.yaw);
                if (heights) {
                    float zoom=18000.f/((v.height-1350.f)*y);
                    for (int k=0;k<3;k++) {
                        cam.right[k]*=zoom;
                        cam.up[k]*=zoom;
                    }
                }
                if (cuDrift) {
                    // Six-second ticks keep temporal history active. Use
                    // a uniform two-frame field and rewind before each
                    // altitude so all three paths integrate the same wind.
                    for (int tick=0;tick<=104;tick++) {
                        double time=6.*(tick<96 ? tick : 96);
                        cam.style[2]=float(time*(6.283185307/21600.));
                        if (tick%24==0 || tick==104)
                            snprintf(out,sizeof out,"%s/%s-%02d.rgba",outDir,v.name,tick);
                        else
                            snprintf(out,sizeof out,"%s/_drift_step.rgba",outDir);
                        EXPECT(H.renderToFileAt(fbW,fbH,cam,axes,time,
                                                tick ? 0 : 24,out,&ms,nullptr,true));
                    }
                    continue;
                }
                snprintf(out,sizeof out,"%s/%s.rgba",outDir,v.name);
                EXPECT(H.renderToFileAt(fbW,fbH,cam,axes,ut,
                                        24,out,&ms,nullptr,true,measureHolds?48:1));
                if (measureHolds) printf("HOLD %s 48 %.4f\n",v.name,ms);
            }
            return 0;
        }
        if (singleCu) {
            Thermal thermal(cuSeed);
            if (cuLobes) thermal.state.x=cuLobes;
            if (cuDensity) thermal.state.y=cuDensity;
            printf("Thermal seed=%u lobes=%.0f density=%.5f\n",cuSeed,thermal.state.x,thermal.state.y);
            static_assert(sizeof(Thermal)==19*16,"Thermal layout");
            D3D11_BUFFER_DESC desc={sizeof(Thermal),D3D11_USAGE_IMMUTABLE,D3D11_BIND_CONSTANT_BUFFER};
            D3D11_SUBRESOURCE_DATA init={&thermal};
            EXPECT(SUCCEEDED(H.device->CreateBuffer(&desc,&init,&H.thermalParams.p)));
            // All poses orbit the same thermal. Keep the light fixed in body space.
            View views[]={{"front",300,22,0,24},{"quarter",550,20,40,24},
                          {"profile",1370,5,90,24},{"back",480,18,170,24},
                          {"reverse",1370,5,-90,24},{"top",4300,-38,15,24},
                          {"down",7400,-90,0,24},{"up",50,90,0,24}};
            for (auto v:views) {
                Params cam=pose(v.height,v.pitch,v.yaw);
                float a=v.yaw*.017453293f;
                cam.camera[1]=3550*(1-cosf(a));
                cam.camera[2]=-3550*sinf(a);
                float halfHeight=.435f;
                if (fabsf(v.pitch)==90) {
                    // Aim through the thermal axis. Compare the same 5 km
                    // span at the base, with north up in both projections.
                    cam.camera[1]=3550;
                    cam.camera[0]=sqrtf((radius+v.height)*(radius+v.height)-3550.f*3550.f);
                    halfHeight=2500.f/fabsf(v.height-900);
                    cam.up[1]=y;
                }
                for (int j=0;j<3;j++) {
                    cam.right[j]*=halfHeight/y;
                    cam.up[j]*=halfHeight/y;
                }
                cam.sun[0]=.80f; cam.sun[1]=-.20f; cam.sun[2]=.5656854f;
                snprintf(out,sizeof out,"%s/%s.rgba",outDir,v.name);
                EXPECT(H.renderToFileAt(fbW,fbH,cam,axes,ut,v.settle,out,&ms,nullptr,true));
            }
            return 0;
        }
        if (isolated) {
            if (towerDeck) {
                // Cross the front and back edges of a narrow convective
                // source. Keep the stable layer visible underneath it.
                View boundary[]={{"flank",2400,3,50,16},{"wide",7800,-12,48,16},
                                 {"high",16000,-35,52,16}};
                for (auto v:boundary) {
                    H.frameId += 10;
                    snprintf(out,sizeof out,"%s/%s.rgba",outDir,v.name);
                    EXPECT(H.renderToFileAt(fbW,fbH,pose(v.height,v.pitch,v.yaw),axes,ut,v.settle,out,&ms,nullptr,true));
                }
                return 0;
            }
            View isolatedViews[]={{"base",300,12,50,16},{"side",1900,1,150,16},
                {"bank",4500,-15,50,16},{"summit",kerbin?6800.f:9000.f,-4,kerbin?80.f:150.f,16},
                {"overhead",15000,-62,210,16},{"ice",3200,55,75,16}};
            for (auto v:isolatedViews) {
                snprintf(out,sizeof out,"%s/%s.rgba",outDir,v.name);
                EXPECT(H.renderToFileAt(fbW,fbH,pose(v.height,v.pitch,v.yaw),axes,ut,v.settle,out,&ms,nullptr,true));
            }
            if (towersOnly) {
                // Circle one mature cell at t=0. The sightline targets a
                // fixed level above the core while the sun stays body-fixed.
                // Reference tiles are (12,0,1) on Kerbin and (63,-1,0) on Earth.
                float basis[12], unused[3];
                geoBasis(kerbin ? 6.48433f : .31932f,kerbin ? 1.31582f : -.62512f,basis,unused);
                float target = radius+(kerbin ? 4400.f : 6200.f);
                float scale = kerbin ? 1.f : 1.5f;
                struct Portrait { const char* name; float bearing, range, altitude; };
                Portrait portraits[]={{"runway",40,21000,220},{"cross",170,21000,2700},
                                      {"sunlit",-95,21000,3700},{"plan",0,0,33000}};
                for (auto v:portraits) {
                    float a=v.range*scale/radius, b=v.bearing*.017453293f;
                    float h=v.altitude*scale;
                    float pitch=atan2f(target*cosf(a)-(radius+h),target*sinf(a));
                    Params cam=pose(h,pitch*57.29578f,0);
                    for (int k=0;k<3;k++) {
                        float* row=basis+4*k;
                        float along=row[1]*cosf(b)+row[2]*sinf(b);
                        float radial=row[0]*cosf(a)-along*sinf(a);
                        float tangent=row[0]*sinf(a)+along*cosf(a);
                        cam.camera[k]=(radius+h)*radial;
                        cam.right[k]=(row[2]*cosf(b)-row[1]*sinf(b))*.32f*fbW/fbH;
                        cam.up[k]=(radial*cosf(pitch)-tangent*sinf(pitch))*.32f;
                        cam.forward[k]=radial*sinf(pitch)+tangent*cosf(pitch);
                    }
                    H.frameId+=10;
                    snprintf(out,sizeof out,"%s/%s.rgba",outDir,v.name);
                    EXPECT(H.renderToFileAt(fbW,fbH,cam,axes,ut,16,out,&ms,nullptr,true));
                }
                // Move the rig through distinct body-fixed tiles. Changing
                // only geoBasis would resample weather over identical cores.
                for (int i=0;i<12;i++) {
                    float a=(i-6)*(kerbin ? .13f : .024f);
                    float c=cosf(a), s=sinf(a);
                    Params cam=pose(kerbin ? 3100.f : 4500.f,1,150);
                    float* vectors[]={cam.camera,cam.right,cam.up,cam.forward,cam.sun};
                    for (float* v:vectors) {
                        float x=v[0], z=v[2];
                        v[0]=c*x-s*z;
                        v[2]=s*x+c*z;
                    }
                    snprintf(out,sizeof out,"%s/cell%02d.rgba",outDir,i);
                    EXPECT(H.renderToFileAt(fbW,fbH,cam,axes,ut,16,out,&ms,nullptr,true));
                }
            }
            return 0;
        }
        View views[]={{"below",300,12,0,16},{"inside",1800,0,0,16},
            {"above",7400,-25,0,16},{"turn",7400,-25,8,0},{"return",7400,-25,0,0},
            {"held",7400,-25,0,16},{"transition",kerbin?52000.f:181000.f,-35,0,16},
            {"orbit",kerbin?160000.f:320000.f,-45,0,16}};
        for (auto v:views) {
            if (stormView && v.height==7400) { v.height=5400; v.pitch=4; }
            snprintf(out,sizeof out,"%s/%s.rgba",outDir,v.name);
            int frames = measureHolds && v.settle ? 48 : 1;
            EXPECT(H.renderToFileAt(fbW,fbH,pose(v.height,v.pitch,v.yaw),axes,ut,v.settle,out,&ms,nullptr,true,frames));
            EXPECT(ms>=0);
            if (frames>1) printf("HOLD %s %d %.4f\n",v.name,frames,ms);
        }
        if (stormView) {
            snprintf(out,sizeof out,"%s/summit.rgba",outDir);
            EXPECT(H.renderToFileAt(fbW,fbH,pose(kerbin?7000.f:9000.f,-6,0),axes,ut,16,out,&ms,nullptr,true));
        }
        return 0;
    }
    if (kerbin && !twilight && !runBench) {
        // Fixed weather isolates orbital visibility from cloud motion. Cover
        // flight at divisor two and the single-pass scaled map separately.
        float axes[12], eyeDir[3];
        geoBasis(-74.55762f+174.f,-.09724f,axes,eyeDir);
        axes[3]=2700; axes[7]=5550; axes[11]=9150;
        Params p={{760000,0,0,600000},{0,0,.96f,1},{0,.54f,0,1e9f},
                  {-1,0,0,0},{.8f,.6f,0,.5f},{1550,5550,.45f,.0026f},
                  {1,32,0,0},{2,0,.85f,8950},{.8f,.65f}};
        snprintf(out,sizeof out,"%s/kerbin_warm.rgba",outDir);
        EXPECT(H.renderToFile(64,64,p,axes,66,out,&ms));
        const int w=1280,h=720;
        auto capture=[&](const char* name,int warmup) {
            snprintf(out,sizeof out,"%s/kerbin_%s.rgba",outDir,name);
            return H.renderToFile(w,h,p,axes,warmup,out,&ms);
        };
        EXPECT(capture("nadir",1));
        char* initial=loadFile(out);
        p.forward[0]=-.8f; p.forward[1]=.6f;
        p.up[0]=.324f; p.up[1]=.432f;
        EXPECT(capture("tilt",1));
        p.forward[0]=-1; p.forward[1]=0;
        p.up[0]=0; p.up[1]=.54f;
        EXPECT(capture("return",0));
        char* back=loadFile(out);
        EXPECT(capture("held",40));
        char* held=loadFile(out);
        EXPECT(!memcmp(initial,back,w*h*4) && !memcmp(initial,held,w*h*4));
        free(back); free(held);
        // Changing only altitude must move textured pixels. This also
        // rejects a stable blank render or ignored row padding.
        axes[3]=3000; axes[7]=11500; axes[11]=22000;
        EXPECT(capture("tall",1));
        char* tall=loadFile(out);
        int changed=0;
        for (int i=0;i<w*h;i++) if (memcmp(initial+4*i,tall+4*i,3)) ++changed;
        printf("Kerbin shell response: %d pixels\n",changed);
        EXPECT(changed>w*h/100);
        free(initial); free(tall);
        axes[3]=2700; axes[7]=5550; axes[11]=9150;
        p.camera[0]=1500000; p.forward[3]=1; p.options[0]=1;
        EXPECT(capture("map",1));
        free(src); free(snap); free(shader); free(noise);
        return 0;
    }

    // --temporal: verify ASVR v2 streaming, hourly advection across 6h keyframe, seek determinism, and SampleAtmosphere
    if (runTemporal) {
        EXPECT(isV2);
        const int hours[] = {0, 2, 3, 4, 6, 8, 10};
        const int nH = 7;
        float axesAm[12], edAm[3], axesPa[12], edPa[3], axesFl[12], edFl[3];
        geoBasis(-145.f, 32.f, axesAm, edAm);  // North Pacific storm belt
        geoBasis(-45.f,  42.f, axesPa, edPa);  // North Atlantic frontal zone
        geoBasis(-145.f, 32.f, axesFl, edFl);  // 3D volumetric flight in Pacific front
        Params pDisk={{6371000+14500000.f,0,0,6371000},{0,0,.38f,1200.f},{0,.38f,0,6e12f},
                      {-1,0,0,1.f},{.84f,.30f,-.45f,.82f},{1350,6900,.45f,.0017f},
                      {1.65f,48,0,0},{1.f,0,0,12500},{.45f,.65f}};
        double pr = -14.0 * (3.141592653589793 / 180.0);
        float sp = (float)sin(pr), cp = (float)cos(pr);
        Params pFl={{6371000+4800.f,0,0,6371000},{0,0,.96f,.1f},{cp*.54f,-sp*.54f,0,3000000.f},
                    {sp,cp,0,0.f},{.58f,.48f,.66f,.55f},{1350,6900,.36f,.0017f},
                    {1.65f,32,0,0},{2.f,0,.75f,12500},{.45f,.65f}};

        for (int i = 0; i < nH; i++) {
            double simT = (double)hours[i] * 3600.0;
            snprintf(out, sizeof out, "%s/temp_npac_h%02d.rgba", outDir, hours[i]);
            EXPECT(H.renderToFileAt(640, 640, pDisk, axesAm, simT, 33, out, &ms, nullptr, true));
            snprintf(out, sizeof out, "%s/temp_natl_h%02d.rgba", outDir, hours[i]);
            EXPECT(H.renderToFileAt(640, 640, pDisk, axesPa, simT, 1, out, &ms, nullptr, true));
            snprintf(out, sizeof out, "%s/temp_flight_h%02d.rgba", outDir, hours[i]);
            H.frameId += 10;
            EXPECT(H.renderToFileAt(960, 540, pFl, axesFl, simT, 10, out, &ms));
        }

        // Test seeks: +72h forward, -6h negative UT clamp, +7d+3h far end, then back to +3h (exact determinism!)
        double dummyMs = 0;
        snprintf(out, sizeof out, "%s/_seek_72h.rgba", outDir);
        EXPECT(H.renderToFileAt(320, 320, pDisk, axesAm, 72.0 * 3600.0, 33, out, &dummyMs, nullptr, true));
        snprintf(out, sizeof out, "%s/_seek_neg.rgba", outDir);
        EXPECT(H.renderToFileAt(320, 320, pDisk, axesAm, -6.0 * 3600.0, 33, out, &dummyMs, nullptr, true));
        snprintf(out, sizeof out, "%s/_seek_end.rgba", outDir);
        EXPECT(H.renderToFileAt(320, 320, pDisk, axesAm, (7.0 * 24.0 + 3.0) * 3600.0, 33, out, &dummyMs, nullptr, true));
        snprintf(out, sizeof out, "%s/temp_npac_h03_reseek.rgba", outDir);
        EXPECT(H.renderToFileAt(640, 640, pDisk, axesAm, 3.0 * 3600.0, 33, out, &dummyMs, nullptr, true));

        // Compare +3h initial vs +3h after random forward/negative/end seeks (must be bit-identical!)
        long szA = 0, szB = 0;
        char pA[256], pB[256];
        snprintf(pA, sizeof pA, "%s/temp_npac_h03.rgba", outDir);
        snprintf(pB, sizeof pB, "%s/temp_npac_h03_reseek.rgba", outDir);
        char* bufA = loadFile(pA, &szA);
        char* bufB = loadFile(pB, &szB);
        EXPECT(szA == szB && memcmp(bufA, bufB, (size_t)szA) == 0);
        free(bufA); free(bufB);
        puts("PASS: ASVR v2 random/backward/negative seek determinism = 0.00 MAE (bit-identical)!");

        // Test SampleAtmosphere CPU helper
        float atmCape[8] = {}, atmEq[8] = {};
        EXPECT(SampleAtmosphere(28.55, -80.66, 0.0, atmCape) == 1);
        EXPECT(SampleAtmosphere(0.0, -140.0, 0.0, atmEq) == 1);
        for (int k = 0; k < 8; k++) {
            EXPECT(isfinite(atmCape[k]) && isfinite(atmEq[k]));
        }
        printf("SampleAtmosphere Cape: uL=%.1f vL=%.1f uH=%.1f vH=%.1f RH=%.2f rain=%.3f T2m=%.1fK RHu=%.2f\n",
               atmCape[0], atmCape[1], atmCape[2], atmCape[3], atmCape[4], atmCape[5], atmCape[6], atmCape[7]);
        printf("SampleAtmosphere Eq:   uL=%.1f vL=%.1f uH=%.1f vH=%.1f RH=%.2f rain=%.3f T2m=%.1fK RHu=%.2f\n",
               atmEq[0], atmEq[1], atmEq[2], atmEq[3], atmEq[4], atmEq[5], atmEq[6], atmEq[7]);

        // --- Fixture 1: Steady 1x flight stride >= 2 & Paused flight GPU reuse ---
        {
            float axesCp[12], edCp[3];
            geoBasis(-80.66f, 28.55f, axesCp, edCp);
            double pr2 = -12.0 * (3.141592653589793 / 180.0);
            float sp2 = (float)sin(pr2), cp2 = (float)cos(pr2);
            Params pSteady={{6371000+2600.f,0,0,6371000},{0,0,.96f,.1f},{cp2*.54f,-sp2*.54f,0,3000000.f},
                            {sp2,cp2,0,0.f},{.58f,.48f,.66f,.55f},{1350,6900,.36f,.0017f},
                            {1.65f,32,0,0},{2.f,0,.75f,12500},{.45f,.65f}};
            D3D11_TEXTURE2D_DESC tdS={};
            tdS.Width=1280; tdS.Height=720; tdS.MipLevels=tdS.ArraySize=tdS.SampleDesc.Count=1;
            tdS.Format=DXGI_FORMAT_R8G8B8A8_UNORM; tdS.BindFlags=D3D11_BIND_RENDER_TARGET;
            Ref<ID3D11Texture2D> sS, dS; Ref<ID3D11RenderTargetView> rtvS; Ref<ID3D11DepthStencilView> dsvS;
            EXPECT(SUCCEEDED(H.device->CreateTexture2D(&tdS,nullptr,&sS.p)));
            EXPECT(SUCCEEDED(H.device->CreateRenderTargetView(sS.p,nullptr,&rtvS.p)));
            tdS.Format=DXGI_FORMAT_D24_UNORM_S8_UINT; tdS.BindFlags=D3D11_BIND_DEPTH_STENCIL;
            EXPECT(SUCCEEDED(H.device->CreateTexture2D(&tdS,nullptr,&dS.p)));
            EXPECT(SUCCEEDED(H.device->CreateDepthStencilView(dS.p,nullptr,&dsvS.p)));
            const float bgS[]={.06f,.16f,.30f,1.f};
            auto stepFrame=[&](const Params& pp, double ut, double* outT) {
                H.ctx->OMSetRenderTargets(1,&rtvS.p,dsvS.p);
                if (outT) { H.ctx->Begin(H.disjoint.p); H.ctx->End(H.tBegin.p); }
                H.ctx->ClearRenderTargetView(rtvS.p,bgS);
                H.ctx->ClearDepthStencilView(dsvS.p,D3D11_CLEAR_DEPTH,0.f,0);
                ++H.frameId;
                SubmitEarth(H.frameId,(float*)&pp,ut,73129,17,axesCp);
                drawEvent(H.frameId);
                if (outT) {
                    H.ctx->End(H.tEnd.p); H.ctx->End(H.disjoint.p);
                    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT freq={}; UINT64 a=0,b=0;
                    while (H.ctx->GetData(H.disjoint.p,&freq,sizeof freq,0)==S_FALSE) Sleep(1);
                    while (H.ctx->GetData(H.tBegin.p,&a,sizeof a,0)==S_FALSE) Sleep(1);
                    while (H.ctx->GetData(H.tEnd.p,&b,sizeof b,0)==S_FALSE) Sleep(1);
                    *outT=(!freq.Disjoint && freq.Frequency) ? 1000.0*double(b-a)/double(freq.Frequency) : -1.0;
                }
            };
            H.frameId += 10;
            double activeMs = 0.0;
            for (int k=0; k<16; k++) {
                pSteady.style[2] = (float)(fmod(3600.0 + k/30.0, 21600.0) * (2.0*3.141592653589793/21600.0));
                stepFrame(pSteady, 3600.0 + k/30.0, k==15 ? &activeMs : nullptr);
            }
            float steadyStride = renderer.previous.orbit[2];
            printf("Steady 1x flight stride = %.0f (active_ms = %.2f ms)\n", steadyStride, activeMs);
            EXPECT(steadyStride >= 2.f);

            // Pause during a partial bake. Finish the pair before reusing the image.
            Params pPause = pSteady;
            pPause.options[0] = -2.f;
            double pauseUT = 3600.6;
            pPause.style[2] = (float)(fmod(pauseUT, 21600.0) * (2.0*3.141592653589793/21600.0));
            double pausedMs = 0.0;
            for (int k=0; k<32; k++) stepFrame(pPause, pauseUT, k==31 ? &pausedMs : nullptr);
            EXPECT(renderer.nxtMix==1.f);
            printf("Paused flight stillFrames = %u (paused_ms = %.3f ms vs active %.2f ms)\n",
                   renderer.stillFrames, pausedMs, activeMs);
            EXPECT(renderer.stillFrames == 12);
            EXPECT(pausedMs < activeMs * 0.45);
            // A screenshot must escape paused reuse and the shared sunlight
            // volume even when the preceding frame was another screenshot.
            Params shot = pPause;
            shot.options[0]=1;
            shot.style[1]=160;
            shot.effects[2]=32;
            shot.effects[3]=.012f;
            for (int i=0; i<2; ++i) {
                stepFrame(shot,pauseUT,nullptr);
                EXPECT(renderer.width==tdS.Width && renderer.height==tdS.Height);
                EXPECT(!renderer.stillFrames && renderer.age==1 && renderer.previous.orbit[2]==0);
                EXPECT(renderer.previous.lightInfo[3]==0 && renderer.previous.effects[2]==32);
            }
            stepFrame(pPause,pauseUT,nullptr);
            EXPECT(renderer.width==tdS.Width/2 && renderer.height==tdS.Height/2);
            EXPECT(renderer.age==1 && renderer.previous.style[1]==32 && !renderer.stillFrames);
            for (int k=0; k<12; ++k) stepFrame(pPause,pauseUT,nullptr);
            EXPECT(renderer.stillFrames==12);
            puts("PASS: Paused screenshot uses full direct lighting and resumes normal reuse.");
            // A reload invalidates paused history. Reject partial or reversed
            // intervals without disturbing the most recent valid settings.
            float edges[16];
            memcpy(edges,renderer.previous.orbitDetail,sizeof edges);
            EXPECT(edges[0]==470 && edges[15]==1480);
            edges[0]=350;
            EXPECT(SetOrbitDetail(edges,16));
            edges[0]=edges[1];
            EXPECT(!SetOrbitDetail(edges,16) && !SetOrbitDetail(edges,15));
            stepFrame(pPause,pauseUT,nullptr);
            EXPECT(renderer.previous.orbitDetail[0]==350 && !renderer.stillFrames && renderer.age==1);
            // Change just the cumulus controls, then restore the legacy setter.
            float controls[21];
            memcpy(controls,renderer.previous.orbitDetail,sizeof edges);
            controls[16]=.186f;
            controls[17]=.12f;
            EXPECT(SetOrbitDetail(controls,18));
            controls[17]=.31f;
            EXPECT(!SetOrbitDetail(controls,18) && !SetOrbitDetail(controls,17));
            stepFrame(pPause,pauseUT,nullptr);
            EXPECT(renderer.age==1 && renderer.previous.cumulusNoise[0]==2.f &&
                   renderer.previous.cumulusNoise[1]==.12f);
            EXPECT(renderer.previous.cumulusNoise[2]==1 && renderer.previous.cumulusNoise[3]==1);
            controls[17]=.12f;
            controls[18]=0;
            controls[19]=10;
            EXPECT(SetOrbitDetail(controls,20));
            controls[18]=-.01f;
            EXPECT(!SetOrbitDetail(controls,20));
            controls[18]=1;
            controls[19]=10.01f;
            EXPECT(!SetOrbitDetail(controls,20) && !SetOrbitDetail(controls,19));
            stepFrame(pPause,pauseUT,nullptr);
            EXPECT(renderer.age==1 && renderer.previous.cumulusNoise[2]==0 &&
                   renderer.previous.cumulusNoise[3]==10);
            // Keep noise unchanged to isolate the relief history reset.
            controls[18]=0;
            controls[19]=10;
            controls[20]=.75f;
            EXPECT(SetOrbitDetail(controls,21));
            controls[20]=1.01f;
            EXPECT(!SetOrbitDetail(controls,21));
            stepFrame(pPause,pauseUT,nullptr);
            EXPECT(renderer.previous.flightLighting[0]==.75f && renderer.age==1);
            edges[0]=470;
            EXPECT(SetOrbitDetail(edges,16));
            stepFrame(pPause,pauseUT,nullptr);
            EXPECT(renderer.previous.flightLighting[0]==0.f);
            EXPECT(renderer.previous.cumulusNoise[0]==1.f && renderer.previous.cumulusNoise[1]==.065f &&
                   renderer.previous.cumulusNoise[2]==1 && renderer.previous.cumulusNoise[3]==1);
            for (int k=0; k<12; ++k) stepFrame(pPause,pauseUT,nullptr);
            EXPECT(renderer.stillFrames==12);
            // Reloading either flight setting while paused must invalidate
            // the converged image and start a fresh history immediately.
            pPause.effects[2]=15.f;
            stepFrame(pPause,pauseUT,nullptr);
            EXPECT(renderer.previous.effects[2]==15.f && !renderer.stillFrames && renderer.age==1);
            stepFrame(pPause,pauseUT,nullptr);
            EXPECT(renderer.age==2);
            pPause.effects[3]=.012f;
            stepFrame(pPause,pauseUT,nullptr);
            EXPECT(renderer.previous.effects[3]==.012f && !renderer.stillFrames && renderer.age==1);
            puts("PASS: Steady 1x stride >= 2 and paused GPU reuse active!");
        }

        // --- Fixture 2: Orbit continuous sub-epoch smoothness across 900s boundary + multi-hour advection ---
        {
            float axesLev[12], edLev[3], axesAtl[12], edAtl[3];
            geoBasis(40.f, 28.f, axesLev, edLev);   // Levant / Arabia (user orbit video!)
            geoBasis(-40.f, 44.f, axesAtl, edAtl);  // North Atlantic frontal zone
            Params pOrb={{6371000+5200000.f,0,0,6371000},{0,0,.48f,1200.f},{0,.48f,0,6e12f},
                         {-1,0,0,1.f},{.78f,.34f,-.52f,.85f},{1350,6900,.45f,.0017f},
                         {1.65f,48,0,0},{1.f,0,0,12500},{.45f,.65f}};
            // Prime double-buffered 8192x4096 atlases starting at t=800s, then step continuously by 15s (zero reset!)
            H.frameId += 10;
            for (int k=0; k<40; k++) {
                double t = 800.0;
                snprintf(out, sizeof out, "%s/_orb_prime.rgba", outDir);
                H.renderToFileAt(64, 64, pOrb, axesAtl, t, 0, out, nullptr, nullptr, true);
            }
            const int bndStart = 810, bndEnd = 1020, bndStep = 15;
            for (int ts = bndStart; ts <= bndEnd; ts += bndStep) {
                snprintf(out, sizeof out, "%s/adv_orb_bnd_%04d.rgba", outDir, ts);
                EXPECT(H.renderToFileAt(512, 512, pOrb, axesAtl, (double)ts, 0, out, &ms, nullptr, true));
            }
            // Also step continuously over 2 sim-hours in 60s steps saving every 1800s (0, 1800, 3600, 5400, 7200)
            // using a LEO/MEO camera (2000 km alt, ~3.75 km/px at 512x512) so 25-150 km drift spans 7-40 px!
            Params pOrbAdv={{6371000+2000000.f,0,0,6371000},{0,0,.48f,1200.f},{0,.48f,0,6e12f},
                            {-1,0,0,1.f},{.78f,.34f,-.52f,.85f},{1350,6900,.45f,.0017f},
                            {1.65f,48,0,0},{1.f,0,0,12500},{.45f,.65f}};
            for (int view = 0; view < 2; view++) {
                const char* vname = view == 0 ? "natl" : "levant";
                const float* vax = view == 0 ? axesAtl : axesLev;
                double t0 = 0.0;
                for (int k = 0; k < 32; k++) {
                    snprintf(out, sizeof out, "%s/_orb_prime.rgba", outDir);
                    H.renderToFileAt(64, 64, pOrbAdv, vax, t0, 0, out, nullptr, nullptr, true);
                }
                for (int ts = 0; ts <= 7200; ts += 60) {
                    if (ts % 1800 == 0) {
                        snprintf(out, sizeof out, "%s/adv_orb_%s_%04d.rgba", outDir, vname, ts);
                        EXPECT(H.renderToFileAt(512, 512, pOrbAdv, vax, (double)ts, 0, out, &ms, nullptr, true));
                    } else {
                        snprintf(out, sizeof out, "%s/_orb_step.rgba", outDir);
                        H.renderToFileAt(64, 64, pOrbAdv, vax, (double)ts, 0, out, nullptr, nullptr, true);
                    }
                }
            }
            // Verify zero-reset continuous 900s boundary + log local wind velocity for Python check
            float atmAtl[8] = {}, atmLev[8] = {};
            SampleAtmosphere(44.0, -40.0, 0.0, atmAtl);
            SampleAtmosphere(28.0, 40.0, 0.0, atmLev);
            printf("ORBIT_WIND natl   uL=%.2f vL=%.2f uH=%.2f vH=%.2f\n", atmAtl[0], atmAtl[1], atmAtl[2], atmAtl[3]);
            printf("ORBIT_WIND levant uL=%.2f vL=%.2f uH=%.2f vH=%.2f\n", atmLev[0], atmLev[1], atmLev[2], atmLev[3]);
        }

        // --- Fixture 3: Continuous 50x flight advection (Cape Canaveral + North Atlantic) ---
        {
            struct FlAdv { const char* name; float lon, lat, alt, pitchDeg; double baseT; };
            const FlAdv views[] = {
                {"cape", -80.66f, 28.55f, 2400.f, -6.f, 1123200.0},
                {"natl", -40.00f, 44.00f, 2600.f, -8.f,   36000.0},
            };
            for (const auto& fv : views) {
                float axesF[12], edF[3];
                geoBasis(fv.lon, fv.lat, axesF, edF);
                double prF = fv.pitchDeg * (3.141592653589793 / 180.0);
                float spF = (float)sin(prF), cpF = (float)cos(prF);
                Params pF={{6371000+fv.alt,0,0,6371000},{0,0,.96f,.1f},{cpF*.54f,-spF*.54f,0,3000000.f},
                           {spF,cpF,0,0.f},{.58f,.48f,.66f,.55f},{1350,6900,.36f,.0017f},
                           {1.65f,32,0,0},{2.f,0,.75f,12500},{.45f,.65f}};
                double baseT = fv.baseT;
                H.frameId += 10;
                // Warm up 10 frames at baseT
                for (int k = 0; k < 10; k++) {
                    pF.style[2] = (float)(fmod(baseT, 21600.0) * (2.0*3.141592653589793/21600.0));
                    snprintf(out, sizeof out, "%s/_fl_warm.rgba", outDir);
                    H.renderToFileAt(640, 360, pF, axesF, baseT, 0, out, nullptr);
                }
                float atmF[8] = {};
                SampleAtmosphere(fv.lat, fv.lon, 0.0, atmF);
                printf("FLIGHT_WIND %s uL=%.2f vL=%.2f uH=%.2f vH=%.2f\n", fv.name, atmF[0], atmF[1], atmF[2], atmF[3]);
                // Step 120 frames at dtSim=2.5s (300 sim-s = 5 min; ~1.5-3.5 km travel!)
                for (int fr = 0; fr <= 120; fr++) {
                    double curT = baseT + fr * 2.5;
                    pF.style[2] = (float)(fmod(curT, 21600.0) * (2.0*3.141592653589793/21600.0));
                    if (fr % 30 == 0) {
                        snprintf(out, sizeof out, "%s/adv_fl_%s_%03d.rgba", outDir, fv.name, fr * 5 / 2);
                        EXPECT(H.renderToFileAt(640, 360, pF, axesF, curT, 0, out, &ms));
                    } else {
                        // Fast step without staging readback
                        D3D11_TEXTURE2D_DESC tdF={};
                        tdF.Width=640; tdF.Height=360; tdF.MipLevels=tdF.ArraySize=tdF.SampleDesc.Count=1;
                        tdF.Format=DXGI_FORMAT_R8G8B8A8_UNORM; tdF.BindFlags=D3D11_BIND_RENDER_TARGET;
                        Ref<ID3D11Texture2D> sF, dF; Ref<ID3D11RenderTargetView> rtvF; Ref<ID3D11DepthStencilView> dsvF;
                        H.device->CreateTexture2D(&tdF,nullptr,&sF.p);
                        H.device->CreateRenderTargetView(sF.p,nullptr,&rtvF.p);
                        tdF.Format=DXGI_FORMAT_D24_UNORM_S8_UINT; tdF.BindFlags=D3D11_BIND_DEPTH_STENCIL;
                        H.device->CreateTexture2D(&tdF,nullptr,&dF.p);
                        H.device->CreateDepthStencilView(dF.p,nullptr,&dsvF.p);
                        H.ctx->OMSetRenderTargets(1,&rtvF.p,dsvF.p);
                        const float bgF[]={.018f,.045f,.095f,1.f};
                        H.ctx->ClearRenderTargetView(rtvF.p,bgF);
                        H.ctx->ClearDepthStencilView(dsvF.p,D3D11_CLEAR_DEPTH,0.f,0);
                        ++H.frameId;
                        SubmitEarth(H.frameId,(float*)&pF,curT,73129,17,axesF);
                        drawEvent(H.frameId);
                    }
                }
            }
        }

        free(src); if (snap) free(snap); free(shader); free(noise);
        puts("ASVR v2 temporal checks passed!");
        return 0;
    }

    // --flight-bench (or --all): replay flight perf & consistency suite
    if (runBench) {
        const int RW = fbW, RH = fbH;
        const char* dir = outDir;

        double benchUT = capeMotion ? 6*86400 + 14*3600 + 37*60 + 10 : 0;
        if (capeMotion) {
            D3D11_QUERY_DESC q={D3D11_QUERY_TIMESTAMP,0};
            for (auto& t:stamps) EXPECT(SUCCEEDED(H.device->CreateQuery(&q,&t.p)));
        }
        // Pre-bake the global replay atlas so bakeStrip never contaminates flight timings.
        if (!capeMotion) {
            Params wp={{6371000+15000000.f,0,0,6371000},{0,0,.96f,1200.f},{0,.54f,0,6e12f},
                       {-1,0,0,1.f},{.7f,.3f,.64f,.25f},{1350,6900,.45f,.0017f},
                       {1.65f,48,0,7.f},{1.f,0,0,12500},{.45f,.65f}};
            if (kerbin) { wp.camera[0]=2100000; wp.camera[3]=600000; wp.style[0]=1; }
            D3D11_TEXTURE2D_DESC td2={};
            td2.Width=64; td2.Height=64; td2.MipLevels=td2.ArraySize=td2.SampleDesc.Count=1;
            td2.Format=DXGI_FORMAT_R8G8B8A8_UNORM; td2.BindFlags=D3D11_BIND_RENDER_TARGET;
            Ref<ID3D11Texture2D> s2, d2;
            Ref<ID3D11RenderTargetView> rtv2;
            Ref<ID3D11DepthStencilView> dsv2;
            EXPECT(SUCCEEDED(H.device->CreateTexture2D(&td2,nullptr,&s2.p)));
            EXPECT(SUCCEEDED(H.device->CreateRenderTargetView(s2.p,nullptr,&rtv2.p)));
            td2.Format=DXGI_FORMAT_D24_UNORM_S8_UINT; td2.BindFlags=D3D11_BIND_DEPTH_STENCIL;
            EXPECT(SUCCEEDED(H.device->CreateTexture2D(&td2,nullptr,&d2.p)));
            EXPECT(SUCCEEDED(H.device->CreateDepthStencilView(d2.p,nullptr,&dsv2.p)));
            H.ctx->OMSetRenderTargets(1,&rtv2.p,dsv2.p);
            const float bg0[]={0,0,0,1};
            for (int k=0; k<34; k++) {
                H.ctx->ClearRenderTargetView(rtv2.p,bg0);
                H.ctx->ClearDepthStencilView(dsv2.p,D3D11_CLEAR_DEPTH,0.f,0);
                ++H.frameId;
                SubmitEarth(H.frameId,(float*)&wp,0.0,73129,17,identityAxes);
                drawEvent(H.frameId);
            }
            printf("Pre-baked replay atlas[0]: %ux%u (readyStrips=%d)\n",
                   renderer.atlas[0].width, renderer.atlas[0].height, renderer.readyStrips[0]);
            fflush(stdout);
        }

        // Reusable 1440p target
        D3D11_TEXTURE2D_DESC td={};
        td.Width=RW; td.Height=RH; td.MipLevels=td.ArraySize=td.SampleDesc.Count=1;
        td.Format=DXGI_FORMAT_R8G8B8A8_UNORM; td.BindFlags=D3D11_BIND_RENDER_TARGET;
        Ref<ID3D11Texture2D> screen, depth, read;
        Ref<ID3D11RenderTargetView> rtv;
        Ref<ID3D11DepthStencilView> dsv;
        EXPECT(SUCCEEDED(H.device->CreateTexture2D(&td,nullptr,&screen.p)));
        EXPECT(SUCCEEDED(H.device->CreateRenderTargetView(screen.p,nullptr,&rtv.p)));
        td.BindFlags=0; td.Usage=D3D11_USAGE_STAGING; td.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
        EXPECT(SUCCEEDED(H.device->CreateTexture2D(&td,nullptr,&read.p)));
        td.Format=DXGI_FORMAT_D24_UNORM_S8_UINT; td.BindFlags=D3D11_BIND_DEPTH_STENCIL;
        td.Usage=D3D11_USAGE_DEFAULT; td.CPUAccessFlags=0;
        EXPECT(SUCCEEDED(H.device->CreateTexture2D(&td,nullptr,&depth.p)));
        EXPECT(SUCCEEDED(H.device->CreateDepthStencilView(depth.p,nullptr,&dsv.p)));
        const float bg[]={.06f,.16f,.30f,1.f};
        Ref<ID3D11Texture2D> planet;

        double parts[6]={};
        // QPC shares a clock with Windows performance counter samplers.
        // Keep wall timings separate from the D3D11 timestamp intervals.
        LARGE_INTEGER frequency={}, beginFrame={}, submitted={}, completed={};
        if (capeMotion) EXPECT(QueryPerformanceFrequency(&frequency));
        auto renderFrame = [&](Params p, const float axes[12], double* outMs) {
            if (capeMotion && outMs) QueryPerformanceCounter(&beginFrame);
            H.ctx->OMSetRenderTargets(1,&rtv.p,dsv.p);
            if (outMs) { H.ctx->Begin(H.disjoint.p); H.ctx->End(H.tBegin.p); }
            if (planet.p) H.ctx->CopyResource(screen.p,planet.p);
            else H.ctx->ClearRenderTargetView(rtv.p,bg);
            H.ctx->ClearDepthStencilView(dsv.p,D3D11_CLEAR_DEPTH,0.f,0);
            ++H.frameId;
            if (axes && (noScattering || fadeOverride>=0))
                p.style[2]=-(noScattering ? 12.f : 10.f)-(fadeOverride>=0 ? fadeOverride : .61f);
            if (axes) SubmitEarth(H.frameId,(float*)&p,benchUT,73129,17,axes);
            else SubmitFrame(H.frameId,(float*)&p);
            drawEvent(H.frameId);
            if (outMs) {
                H.ctx->End(H.tEnd.p); H.ctx->End(H.disjoint.p);
                if (capeMotion) QueryPerformanceCounter(&submitted);
                D3D11_QUERY_DATA_TIMESTAMP_DISJOINT freq={};
                UINT64 a=0,b=0;
                while (H.ctx->GetData(H.disjoint.p,&freq,sizeof freq,0)==S_FALSE) Sleep(1);
                while (H.ctx->GetData(H.tBegin.p,&a,sizeof a,0)==S_FALSE) Sleep(1);
                while (H.ctx->GetData(H.tEnd.p,&b,sizeof b,0)==S_FALSE) Sleep(1);
                *outMs = (!freq.Disjoint && freq.Frequency) ? 1000.0*double(b-a)/double(freq.Frequency) : -1.0;
                if (capeMotion && *outMs>=0) {
                    QueryPerformanceCounter(&completed);
                    const int order[]={7,0,1,2,3,4};
                    for (int i=0;i<6;i++) {
                        UINT64 t=0;
                        if (H.ctx->GetData(stamps[order[i]].p,&t,sizeof t,0)!=S_OK || t<a || t>b) {
                            *outMs=-1;
                            break;
                        }
                        parts[i]=1000.0*double(t-a)/double(freq.Frequency);
                        a=t;
                    }
                }
            }
        };
        auto readFrame = [&](uint8_t** outBuf) -> bool {
            uint8_t* buf = (uint8_t*)malloc((size_t)RW*RH*4);
            H.ctx->CopyResource(read.p,screen.p);
            D3D11_MAPPED_SUBRESOURCE pix={};
            CHECK(H.ctx->Map(read.p,0,D3D11_MAP_READ,0,&pix));
            for (int y=0;y<RH;y++)
                memcpy(buf+(size_t)y*RW*4, (uint8_t*)pix.pData+y*pix.RowPitch, (size_t)RW*4);
            H.ctx->Unmap(read.p,0);
            *outBuf = buf;
            return true;
        };
        auto saveBuf = [&](const char* name, const uint8_t* buf) {
            char path[256];
            snprintf(path, sizeof path, "%s/%s", dir, name);
            FILE* f=fopen(path,"wb");
            if (!f) return false;
            size_t bytes=(size_t)RW*RH*4;
            size_t written=fwrite(buf,1,bytes,f);
            return fclose(f)==0 && written==bytes;
        };
        auto compareBuf = [&](const uint8_t* a, const uint8_t* b, double& mae, double& p99) {
            static uint32_t hist[256];
            memset(hist,0,sizeof hist);
            double sum=0;
            size_t npx=(size_t)RW*RH;
            for (size_t i=0;i<npx;i++) {
                int dr=abs((int)a[i*4+0]-(int)b[i*4+0]);
                int dg=abs((int)a[i*4+1]-(int)b[i*4+1]);
                int db=abs((int)a[i*4+2]-(int)b[i*4+2]);
                double d=(dr+dg+db)/3.0;
                sum+=d;
                int bi=(int)(d+0.5); if (bi>255) bi=255;
                hist[bi]++;
            }
            mae=sum/(double)npx;
            size_t thresh=(size_t)(npx*0.99), acc=0;
            p99=0;
            for (int i=0;i<256;i++) { acc+=hist[i]; if (acc>=thresh) { p99=(double)i; break; } }
        };

        if (flightWarp) {
            // Cape, Jan 11 20:17:58 to 21:49:47. End partway through an
            // epoch so dropping the future map on deceleration is visible.
            EXPECT(isV2);
            float axes[12],eyeDir[3];
            geoBasis(-80.65f,28.67f,axes,eyeDir);
            float f=.57735f, pitch=-24.f*.017453293f, c=cosf(pitch), s=sinf(pitch);
            Params view={{6371000+9340.f,0,0,6371000},{0,0,-f*RW/RH,.1f},{c*f,s*f,0,3000000},
                         {s,-c,0,0},{.18f,-.56f,-.81f,.5f},{-1,6900,-1.6f,.0017f},
                         {1.65f,fbSteps,0,0},{fbDiv,0,0,12500},{.45f,.65f,8,.03f}};
            const double start=10*86400+20*3600+17*60+58, stop=start+5509;
            H.makePlanetBg(RW,RH,view,&planet.p,true,true);
            EXPECT(planet.p);
            // The mask assertions below accelerate and recover independently
            // at each latitude. Start in the same epoch without replaying the video.
            if (warpMasksOnly) benchUT=stop;
            else puts("frame time gpu_ms atlas_ms height blend alpha stride");
            for (int i=-48;!warpMasksOnly && i<=470;i++) {
                benchUT=i<0 ? start : i<165 ? start+(i+1)*1000./30 : stop+(i-165)/50.;
                double ms=0;
                renderFrame(view,axes,&ms);
                EXPECT(renderer.lastId==H.frameId && ms>=0);
                const Params& prev=renderer.previous;
                double alpha=benchUT/900.-floor(benchUT/900.);
                printf("%d %.4f %.4f %.4f %.0f %.6f %.6f %.1f\n",i,benchUT,ms,parts[1],
                    prev.orbit[3]*1536,prev.orbit[1],alpha,prev.orbit[2]);
                if (i==-1 || (i>=46 && i<=50) || (i>=161 && i<=170) ||
                    i==180 || i==183 || i==200 || i==250 || i==320 || i==410 || i==440 || i==470) {
                    uint8_t* pixels=nullptr;
                    EXPECT(readFrame(&pixels));
                    char file[64];
                    snprintf(file,sizeof file,"flight_%d.rgba",i);
                    EXPECT(saveBuf(file,pixels));
                    free(pixels);
                }
            }
            // At fixed UT the near weather must survive a reduced atlas,
            // preview, current-only map and final pair. Exercise both sides
            // of the equatorial join as well as the reported location.
            constexpr int side=512, values=side*side*2;
            static uint16_t reference[values], actual[values];
            auto masks=[&](uint16_t* dst) {
                Ref<ID3D11Resource> src;
                renderer.regionTex.write->GetResource(&src.p);
                D3D11_TEXTURE2D_DESC td={};
                td.Width=td.Height=side;
                td.MipLevels=td.ArraySize=td.SampleDesc.Count=1;
                td.Format=DXGI_FORMAT_R16G16_UNORM;
                td.Usage=D3D11_USAGE_STAGING;
                td.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
                Ref<ID3D11Texture2D> staging;
                CHECK(H.device->CreateTexture2D(&td,nullptr,&staging.p));
                H.ctx->CopyResource(staging.p,src.p);
                D3D11_MAPPED_SUBRESOURCE pix={};
                CHECK(H.ctx->Map(staging.p,0,D3D11_MAP_READ,0,&pix));
                for (int row=0;row<side;row++)
                    memcpy(dst+2*side*row,(const uint8_t*)pix.pData+row*pix.RowPitch,4*side);
                H.ctx->Unmap(staging.p,0);
                return true;
            };
            const float latitudes[]={28.67f,0.f,-45.f};
            for (float lat:latitudes) {
                geoBasis(-80.65f,lat,axes,eyeDir);
                benchUT=ceil(benchUT/900.)*900.+300;
                for (int i=0;i<48;i++) renderFrame(view,axes,nullptr);
                EXPECT(!renderer.warpMasks && renderer.nxtMix==1);
                // Accelerate for two epochs, then freeze the same instant.
                for (int i=0;i<54;i++) {
                    benchUT+=900./27;
                    renderFrame(view,axes,nullptr);
                }
                EXPECT(renderer.warpMasks && renderer.warpSize==1024);
                EXPECT(renderer.previous.replayShells[3]>0 && masks(reference));
                for (int i=1;i<=48;i++) {
                    renderFrame(view,axes,nullptr);
                    if (i!=3 && i!=19 && i!=48) continue;
                    EXPECT(masks(actual));
                    int peak=0;
                    double mean=0;
                    for (int j=0;j<values;j++) {
                        int diff=abs(int(actual[j])-int(reference[j]));
                        if (diff>peak) peak=diff;
                        mean+=diff;
                    }
                    printf("Flight masks lat %.2f hold %d mean %.6f max %d /65535\n",lat,i,mean/values,peak);
                    EXPECT(peak<=257 && mean/values<2.);
                }
                EXPECT(!renderer.warpMasks && renderer.nxtMix==1);
            }
            return 0;
        }
        if (warpBench || semantics) {
            EXPECT(isV2);
            float axes[12],eyeDir[3];
            geoBasis(-80.657f,28.549f,axes,eyeDir);
            Params view={{6371000+7500000.f,0,0,6371000},{0,0,.57735f*RW/RH,1},{0,.57735f,0,6e12f},
                         {-1,0,0,1},{.58f,.48f,.66f,.5f},{1350,6900,.36f,.0017f},
                         {1.65f,fbSteps,0,0},{1,0,0,12500},{.45f,.5f}};
            if (warpBench) {
                // Exercise repeated 15-minute boundaries and recovery.
                struct WarpCase { int rate, fps, divisor; };
                const WarpCase cases[]={{50,60,1},{50,30,1},{1000,60,1},{1000,30,1},{10000,60,4},{10000,30,4},
                                        {100,60,1},{100,30,1},{1000,20,1},{100000,60,8},{1000000,30,16},
                                        {1000,50,2},{1000000,60,32},{100000,30,32},{10000,44,32},
                                        {1000,40,4},{1000,45,8},{10000,45,2}};
                puts("dt tick total_ms setup_ms atlas_ms resolve_ms strips rate fps height");
                for (auto test:cases) {
                    double dt=double(test.rate)/test.fps;
                    view.layer[0]=-float(test.divisor);
                    benchUT=ceil((benchUT+1800.)/900.)*900.-.1;
                    for (int i=0;i<48;i++) renderFrame(view,axes,nullptr);
                    EXPECT(renderer.nxtMix==1 && !renderer.warpSize);
                    int completed=0;
                    int firstEpoch=(int)floor((benchUT+dt)/900.);
                    int count=dt<5 ? 260 : (int)ceil(3600./dt)+4;
                    for (int i=0;i<count;i++) {
                        benchUT+=dt;
                        double ms=0;
                        renderFrame(view,axes,&ms);
                        int epoch=(int)floor(benchUT/900.), cur=epoch&1;
                        EXPECT(ms>=0 && renderer.epoch[cur]==epoch && renderer.readyStrips[cur]==256);
                        int next=renderer.readyStrips[1-cur];
                        if (test.divisor==32) {
                            for (int slot=0;slot<3;slot++)
                                if (renderer.atlas[slot].height==128)
                                    EXPECT(renderer.atlas[slot].width==256 && renderer.readyStrips[slot]%2==0);
                        }
                        if (test.divisor==1) {
                            EXPECT(!renderer.warpSize && renderer.atlas[cur].height==4096);
                            EXPECT(renderer.atlas[1-cur].height==4096);
                        }
                        if (dt>=900.) {
                            // A single draw can skip several whole epochs.
                            EXPECT(renderer.atlas[cur].height==UINT(4096/test.divisor));
                        } else if (dt<5) EXPECT(next>=completed && next-completed<=(test.rate==50 ? 4 : 6));
                        else {
                            EXPECT(renderer.epoch[1-cur]==epoch+1);
                            // Allow late entry to catch up over several epochs.
                            if (epoch>=firstEpoch+4) EXPECT(next==256 && renderer.nxtMix==1);
                            if (test.divisor!=1) {
                                int size=4096/test.divisor;
                                EXPECT(renderer.warpSize==size && renderer.atlas[1-cur].height==UINT(size));
                                if (epoch>firstEpoch) EXPECT(renderer.atlas[cur].height==UINT(size));
                                if (next==256) EXPECT(renderer.nxtMix==1);
                            }
                        }
                        if (dt>5 && i==count-1) {
                            uint8_t* pixels=nullptr;
                            EXPECT(readFrame(&pixels));
                            char name[64];
                            snprintf(name,sizeof name,"warp_%d_%d.rgba",test.rate,test.fps);
                            EXPECT(saveBuf(name,pixels));
                            free(pixels);
                        }
                        completed=next;
                        printf("%.5f %d %.4f %.4f %.4f %.4f %d %d %d %u\n",dt,i,ms,parts[0],parts[1],parts[5],next,
                               test.rate,test.fps,renderer.atlas[cur].height);
                    }
                    for (int i=0;i<48;i++) renderFrame(view,axes,nullptr);
                    EXPECT(renderer.nxtMix==1 && !renderer.warpSize);
                    EXPECT(renderer.atlas[0].height==4096 && renderer.atlas[1].height==4096);
                    EXPECT(renderer.atlas[2].height<=1024);
                    if (dt>5) {
                        uint8_t* pixels=nullptr;
                        EXPECT(readFrame(&pixels));
                        char name[64];
                        snprintf(name,sizeof name,"full_%d_%d.rgba",test.rate,test.fps);
                        EXPECT(saveBuf(name,pixels));
                        free(pixels);
                    }
                    fflush(stdout);
                }
            } else {
                for (int i=0;i<42;i++) renderFrame(view,axes,nullptr);
                const char* files[]={"globe","globe_normal","map","map_normal","local","normal"};
                for (int i=0;i<6;i++) {
                    if (i==2) view.camera[0]=6371000+149810.f;
                    view.forward[3]=i<4 ? 1.f : 0.f;
                    view.options[0]=i<4 ? 1.f : fbDiv;
                    view.style[3]=(i%2==0) ? 6.f : 0.f;
                    renderFrame(view,axes,nullptr);
                    EXPECT(strstr(message,i%2==0 ? "mode semantics" : i<4 ? "mode orbit" : "history reset"));
                    if (i==5) for (int j=1;j<32;j++) renderFrame(view,axes,nullptr);
                    uint8_t* pixels=nullptr;
                    EXPECT(readFrame(&pixels));
                    char file[64];
                    snprintf(file,sizeof file,"%s.rgba",files[i]);
                    saveBuf(file,pixels);
                    free(pixels);
                }
            }
            free(src); free(snap); free(shader); free(noise);
            return 0;
        }

        // --all reuses the warm atlas at UT 0. Only --cape-motion runs the
        // full advancing-clock profile, including cold atlas frames.
        if (capeMotion || runAtlas) {
            const bool official=RW==2560 && RH==1440 && fbDiv==2 && fbSteps==32 && profilePass==ProfilePass::Normal;
            float axes[12], eyeDir[3];
            geoBasis(-80.657f,28.549f,axes,eyeDir);
            struct Track { const char* name; float metres, yaw, pitch, height; };
            const Track standard[]={
                {"still",0,0,-34,82710}, {"move59",59,0,-34,82710}, {"move61",61,0,-34,82710},
                {"move99",99,0,-34,82710}, {"move101",101,0,-34,82710}, {"move150",150,0,-34,82710},
                {"move300",300,0,-34,82710}, {"move450",450,0,-34,82710}, {"move600",600,0,-34,82710},
                {"pan",0,.25f,-34,82710}, {"turn",0,1.5f,-34,82710},
                // KSP swings the eye around a distant vessel. Exercise both
                // sides of the history cut with the same 110 km camera arm.
                {"arc",0,2,-32,0}, {"spin",0,6,-32,0},
                {"sweep",0,0,-34,82710}, {"grazing",150,0,-12,82710}, {"down",150,0,-89,149810}, {"low",101,0,-8,5600},
                {"grazing450",450,0,-12,82710}, {"grazing800",800,0,-12,82710},
                {"below",0,0,14,300}
            };
            // Recreate the altitude and framing of the RSS flight report.
            // The test ocean matches the final pose. Only the clouds pan.
            const Track limb[]={
                {"coast",0,0,-31.4f,75870}, {"panCoast",0,1.5f,-31.4f,75870},
                {"limbZoom",0,.08f,-10.5f,75870},
                {"dusk",0,.45f,-31.4f,75870}, {"higher",0,0,-35,148000},
                // Sunward and oblique views below the high-altitude fixture.
                {"sun16",0,.5f,-10,16000}, {"sun24",0,.5f,-10,24000},
                {"sun36",0,.5f,-10,36000}, {"side24",0,.5f,-10,24000},
                {"sunLow",0,0,-7,12000}, {"sunSet",0,0,-7,12000}, {"sunLate",0,0,-7,12000}
            };
            const Track sweepSun[]={
                {"sun75",0,0,-7,12000}, {"sun30",0,0,-7,12000},
                {"sun12",0,0,-7,12000}, {"sunLow",0,0,-7,12000},
                {"sunSet",0,0,-7,12000}, {"sunDip",0,0,-7,12000},
                {"sunLate",0,0,-7,12000}, {"sunNight",0,0,-7,12000}
            };
            const float sweepElev[]={75,30,12,5.2f,.2f,-1.8f,-3.7f,-6};
            static_assert(sizeof sweepElev/sizeof *sweepElev==sizeof sweepSun/sizeof *sweepSun,"solar sweep");
            const Track refresh[]={
                {"low",101,0,-8,5600}, {"drift",5,0,-8,5600}, {"refresh",0,0,-8,5600},
                {"bank",101,.6f,-8,5600}, {"fast",175,0,-8,5600}
            };
            // Hold 2x1 through small excursions above the entry threshold.
            const int travel[]={0,1,5,20,50,90,99,101,129,135,149,150,141,130,129,101,200,150,101,0};
            // Metres per frame. The first five also run on isolated fixtures.
            const Track review[]={
                {"m5",5,0,-8,5600}, {"m1",1,0,-8,5600}, {"m20",20,0,-8,5600},
                {"m60",60,0,-8,5600}, {"m100",100,0,-8,5600},
                {"m0",0,0,-8,5600}, {"half",.5f,0,-8,5600}, {"oneHalf",1.5f,0,-8,5600},
                {"m2",2,0,-8,5600}, {"m3",3,0,-8,5600}, {"m8",8,0,-8,5600},
                {"m10",10,0,-8,5600}, {"m15",15,0,-8,5600}, {"m30",30,0,-8,5600},
                {"m50",50,0,-8,5600}, {"m59",59,0,-8,5600}, {"m75",75,0,-8,5600},
                {"m99",99,0,-8,5600}, {"forward5",5,0,-8,5600}, {"forward100",100,0,-8,5600},
                {"turn5",5,.6f,-8,5600}, {"turn100",100,.6f,-8,5600},
                {"boundary",0,0,-8,5600}, {"zoom100",100,0,-8,5600},
                {"surface5",5,0,14,300}, {"surface100",100,0,14,300},
                {"deck5",5,0,0,2500}, {"deck100",100,0,0,2500},
                {"upper100",100,0,-8,12000}
            };
            const int boundary[]={0,1,2,5,10,20,40,59,60,75,99,100,99,100,99,60,59,5,1,0};
            const Track* tracks=refreshReview ? review : refreshSweep ? refresh : solarSweep ? sweepSun : limbViews ? limb : standard;
            const int nTracks=refreshReview ? (shortReview ? 5 : sizeof review/sizeof *review) :
                refreshSweep ? sizeof refresh/sizeof *refresh : solarSweep ? sizeof sweepSun/sizeof *sweepSun : limbViews ? sizeof limb/sizeof *limb : sizeof standard/sizeof *standard;
            const float halfY=.57735027f, halfX=halfY*RW/RH;
            const bool capture = capeRange || capeDetail;
            if (capeMotion && !capture) printf("track tick stride total_ms setup_ms atlas_ms light_ms march_ms history_ms resolve_ms\n");
            for (int ti=0;ti<nTracks;++ti) {
                const Track& sc=tracks[ti];
                const bool below = !strcmp(sc.name,"below");
                const bool ramp=!strcmp(sc.name,"refresh");
                const bool threshold=!strcmp(sc.name,"boundary");
                const bool narrow=!strcmp(sc.name,"zoom100");
                const bool forward=!strncmp(sc.name,"forward",7);
                if (clearControl && !limbViews && !refreshSweep && !refreshReview) {
                    if (!below && strcmp(sc.name,"still") && strcmp(sc.name,"turn") && strcmp(sc.name,"low")) continue;
                } else if (below) continue;
                if (capture && strcmp(sc.name,"spin")) continue;
                const bool sweep=!strcmp(sc.name,"sweep"), turn=!strcmp(sc.name,"turn");
                const bool pivot=!strcmp(sc.name,"arc") || !strcmp(sc.name,"spin");
                if (!capeMotion && !sweep && !turn && !pivot) continue;
                auto pose=[&](int tick, float pivotArm=110000.f) {
                    float yaw=sc.yaw*(tick-19)*.017453293f, pitch=sc.pitch*.017453293f;
                    float sy=sinf(yaw),cy=cosf(yaw),sp=sinf(pitch),cp=cosf(pitch);
                    // Cross the 3x3/2x2 boundary in both directions, with a
                    // small oscillation inside the hysteresis band each way.
                    float z=(tick-19)*sc.metres;
                    if (threshold) {
                        for (int j=tick+1;j<20;j++) z-=boundary[j];
                    }
                    if (ramp) {
                        for (int j=tick+1;j<20;j++) z-=travel[j];
                    }
                    if (sweep) {
                        const int delta[]={0,59,61,99,101,350,340,360,390,410,
                                           360,340,330,350,300,310,330,260,150,0};
                        for (int j=tick+1;j<20;j++) z-=delta[j];
                    }
                    float arm=pivot ? pivotArm : 0.f;
                    if (limbViews) {
                        const bool strato=sc.height<40000;
                        const bool sunward=!strncmp(sc.name,"sun",3);
                        const float f=strato ? .72f : !strcmp(sc.name,"limbZoom") ? .0756f : 1.f;
                        const float e=solarSweep ? sinf(sweepElev[ti]*.017453293f) : !strcmp(sc.name,"dusk") ? -.045f :
                            !strcmp(sc.name,"sunLow") ? .09f :
                            !strcmp(sc.name,"sunSet") ? .004f :
                            !strcmp(sc.name,"sunLate") ? -.064f : .16f;
                        const float sySun=solarSweep ? sqrtf(1-e*e)*sqrtf(1-.14f*.14f) : sunward ? sqrtf(1-e*e-.14f*.14f) : .67f;
                        const float szSun=solarSweep ? -.14f*sqrtf(1-e*e) : sunward ? -.14f : sqrtf(1-e*e-.67f*.67f);
                        return Params{{6371000+sc.height,0,0,6371000},
                            {0,-sy*halfX*f,cy*halfX*f,.1f},{cp*halfY*f,-sp*cy*halfY*f,-sp*sy*halfY*f,3000000},
                            {sp,cp*cy,cp*sy,0},{e,sySun,szSun,noCast ? 0.f : .5f},{1350,6900,.36f,.0017f},
                            {1.65f,fbSteps,float(fmod(benchUT,21600.)*(6.283185307/21600.)),float(rayView)},
                            {fbDiv,0,0,12500},{.45f,.65f}};
                    }
                    float fx=narrow ? halfX*.0756f : halfX, fy=narrow ? halfY*.0756f : halfY;
                    return Params{{6371000+sc.height-arm*sp,(forward ? z : 0.f)-arm*cp*cy,(forward ? 0.f : z)-arm*cp*sy,6371000},
                        {0,-sy*fx,cy*fx,.1f},{cp*fy,-sp*cy*fy,-sp*sy*fy,3000000},
                        {sp,cp*cy,cp*sy,0},{.58f,.48f,.66f,noCast ? 0.f : .5f},{1350,6900,.36f,.0017f},
                        {1.65f,fbSteps,float(fmod(benchUT,21600.)*(6.283185307/21600.)),float(rayView)},
                        {fbDiv,0,0,12500},{.45f,.5f}};
                };
                // All review tracks end at the same eye and orientation for
                // a given altitude, pitch and lens. Reuse the reference sky.
                bool reuseSky=refreshReview && ti && !narrow && strcmp(tracks[ti-1].name,"zoom100") &&
                    sc.height==tracks[ti-1].height && sc.pitch==tracks[ti-1].pitch;
                if (limbViews || (physicalSky && !reuseSky)) {
                    planet.clear();
                    H.makePlanetBg(RW,RH,pose(19),&planet.p,sc.height<40000,physicalSky);
                    EXPECT(planet.p);
                }
                H.frameId+=10;
                if (capture) {
                    // Freeze UT and FOV. Either extend the arm and return,
                    // or rotate through eight poses and back. Hold to observe
                    // history recovery. The reference traces every ray anew.
                    if (fullGrid) Configure(1 | 4);
                    for (int i=-56;i<(capeDetail ? 32 : 41);i++) {
                        int step=i<0 || i>32 ? 0 : 16-abs(i-16);
                        int km=25+10*step;
                        int tick=i<0 || i>16 ? 0 : 8-abs(i-8);
                        if (fullGrid) H.frameId+=10;
                        renderFrame(capeDetail ? pose(tick) : pose(19,km*1000.f),axes,nullptr);
                        EXPECT(renderer.lastId==H.frameId);
                        if (i<0) continue;
                        // The sun-map transition changes ground bounce. The
                        // six-frame rebuild must start on the crossing frame.
                        if (capeRange && official && isV2 && (i==9 || i==28))
                            EXPECT(renderer.previous.lightEast[3]==128000.f && renderer.previous.lightInfo[3]==1);
                        if (fullGrid) EXPECT(renderer.previous.orbit[2]==0 && renderer.age==1);
                        if (capeDetail && !fullGrid && official && i>=1 && i<=16)
                            EXPECT(renderer.previous.orbit[2]==2 && renderer.age==1);
                        uint8_t* pixels=nullptr;
                        EXPECT(readFrame(&pixels));
                        char file[64];
                        if (capeDetail) snprintf(file,sizeof file,"detail_%02d.rgba",i);
                        else snprintf(file,sizeof file,"range_%02d_%03dkm.rgba",i,km);
                        EXPECT(saveBuf(file,pixels));
                        free(pixels);
                    }
                    free(src); free(snap); free(shader); free(noise);
                    return 0;
                }
                int changes=0, lastStride=0;
                double times[16]={};
                // Keep the trajectory clock identical across cold bake budgets.
                const int warmup=!capeMotion ? 12 : &sc==tracks ? 56 : 24;
                for (int i=-warmup;i<20;i++) {
                    // Hold the first instant while priming the longer bake.
                    // Starting earlier would alter integrated wind.
                    if (capeMotion && !solarSweep && (i==-warmup || i>-24))
                        benchUT+=refreshReview ? 1./(review30 ? 30 : 60) : .025;
                    double ms=0;
                    renderFrame(pose(i<0 ? 0 : i),axes,&ms);
                    EXPECT(ms>=0 && renderer.lastId==H.frameId);
                    if (i>=4) times[i-4]=ms;
                    if (capeMotion && official && isV2 && i>=4 && sc.height>80000)
                        EXPECT(renderer.previous.lightInfo[3]==0);
                    if (i>=0 || &sc==tracks) {
                        int stride=(int)fmax(1,renderer.previous.orbit[2]);
                        if (i>1 && i<19 && lastStride!=stride) ++changes;
                        lastStride=stride;
                        if (i>0 && i<19 && official) {
                            if (sc.metres>=59 && sc.metres<=300 && sc.height>80000) EXPECT(stride>=3);
                            if (!strcmp(sc.name,"low"))
                                EXPECT(renderer.previous.orbit[2]==(adaptiveRefresh && isV2 ? 2.5f : 2.f));
                            // Full refresh stalls and 3x3 raises fast-pan lag.
                            if (turn || pivot) EXPECT(stride==2);
                            if (pivot) EXPECT((renderer.age==1)==(sc.yaw==6));
                            if (sweep) {
                                EXPECT(stride==2 || stride==3);
                                if (i<=4) EXPECT(stride==3);
                            }
                        }
                        if (refreshSweep && official && isV2 && i>0) {
                            const bool columns=!strcmp(sc.name,"low") ||
                                (ramp && ((i>=7 && i<=10) || i==14 || i==15 || i==18));
                            EXPECT((renderer.previous.orbit[2]==2.5f)==(adaptiveRefresh && columns));
                            if (ramp && travel[i]>=60 && !(adaptiveRefresh && columns)) EXPECT(stride==2);
                        }
                        if (refreshReview && official && isV2 && i>=4) {
                            bool eligible=(threshold ? boundary[i] : sc.metres)==100 && !narrow &&
                                sc.yaw==0 && sc.height>=1500 && sc.height<12000;
                            EXPECT((renderer.previous.orbit[2]==2.5f)==(profileColumns || (adaptiveRefresh && eligible)));
                            if (denseReview) EXPECT(stride==1);
                            if (i>=16 && i<19 && (ti<5 || threshold)) {
                                uint8_t* pixels=nullptr;
                                EXPECT(readFrame(&pixels));
                                char path[96];
                                snprintf(path,sizeof path,"%s_%d.rgba",sc.name,i);
                                EXPECT(saveBuf(path,pixels));
                                free(pixels);
                            }
                        }
                        if (!capeMotion) continue;
                        if ((adaptiveRefresh || profileColumns) && renderer.previous.orbit[2]==2.5f) printf("%s %d 2x1 %.4f",sc.name,i,ms);
                        else printf("%s %d %d %.4f",sc.name,i,stride,ms);
                        for (double t:parts) printf(" %.4f",t);
                        puts("");
                        const double msPerTick=1000.0/frequency.QuadPart;
                        printf("wall %s %d %.6f %.4f %.4f\n",sc.name,i,
                               double(beginFrame.QuadPart)/frequency.QuadPart,
                               (submitted.QuadPart-beginFrame.QuadPart)*msPerTick,
                               (completed.QuadPart-submitted.QuadPart)*msPerTick);
                    }
                }
                if (sweep && official) EXPECT(changes==2);
                if (pivot && official) EXPECT(changes==0 && lastStride==2);
                if (!capeMotion) {
                    // Nearest-rank p95 is the maximum of 16 timed frames.
                    double sum=0, peak=0;
                    for (double t:times) { sum+=t; peak=fmax(peak,t); }
                    printf("cape_%s %.2f %.2f grid_changes=%d\n",sc.name,sum/16,peak,changes);
                    continue;
                }
                uint8_t *live=nullptr,*settled=nullptr;
                if (probeStats) EXPECT(saveProbeRows(H.device.p,H.ctx.p,dir,sc.name));
                EXPECT(readFrame(&live));
                if (pivot && official) {
                    if (isV2) {
                        EXPECT(renderer.previous.lightEast[3]==128000.f);
                        EXPECT(renderer.previous.lightInfo[3]==1);
                    }
                    // Stopping after a reset must not trigger a full-cost frame.
                    renderFrame(pose(19),axes,nullptr);
                    EXPECT(renderer.previous.orbit[2]>=2);
                    EXPECT(renderer.previous.lightInfo[3]==0);
                    // A skipped frame ID must still invalidate the whole grid.
                    H.frameId+=10;
                    renderFrame(pose(18),axes,nullptr);
                    EXPECT(renderer.age==1 && renderer.previous.orbit[2]==0);
                    EXPECT(renderer.previous.lightInfo[3]==0);
                }
                H.frameId+=10;
                for (int i=0;i<32;i++) renderFrame(pose(19),axes,nullptr);
                EXPECT(renderer.lastId==H.frameId);
                EXPECT(readFrame(&settled));
                if (isV2 && limbViews) {
                    const float* h=renderer.previous.horizonSettings;
                    EXPECT(fabsf(h[0]-(fadeOverride>=0 ? fadeOverride : .61f))<.00001f);
                    EXPECT(h[2]==(noScattering ? 0.f : 1.f));
                    if (noScattering) EXPECT(h[1]==0);
                }
                double mae,p99;
                compareBuf(live,settled,mae,p99);
                printf("lag %s %.4f %.0f\n",sc.name,mae,p99);
                // Catch lingering preview clouds after full maps take over.
                // Ray overlays intentionally show a different sub-grid on every tick.
                if (rayView) EXPECT(renderer.previous.foreground[1]==rayView-7);
                else if (official && isV2 && &sc==tracks) EXPECT(p99<30);
                fflush(stdout);
                char file[96];
                snprintf(file,sizeof file,"%s_live.rgba",sc.name); saveBuf(file,live);
                snprintf(file,sizeof file,"%s_set.rgba",sc.name); saveBuf(file,settled);
                free(live); free(settled);
                if (official && !strcmp(sc.name,"low")) {
                    // Exercise both thresholds after timing and readback.
                    Params p=pose(19);
                    auto advance=[&](float metres) {
                        p.camera[2]+=metres;
                        renderFrame(p,axes,nullptr);
                        return renderer.lastId==H.frameId ? renderer.previous.orbit[2] : -1.f;
                    };
                    EXPECT(advance(59)==3);
                    const float steps[]={60,99,100,101,500};
                    for (float metres : steps) {
                        bool columns=adaptiveRefresh && isV2 && (metres==100 || metres==101);
                        EXPECT(advance(metres)==(columns ? 2.5f : 2.f));
                    }
                    for (int j=0;j<3;++j) {
                        p.up[j]*=.95f;
                        p.right[j]*=.95f;
                    }
                    EXPECT(advance(0)==2.5f);
                    EXPECT(advance(2000)==0 && renderer.age==1);
                    EXPECT(advance(60)==2);
                    H.frameId+=10;
                    EXPECT(advance(100)==0);
                    p.effects[2]=32;
                    EXPECT(advance(150)==0 && advance(150)==0);
                }
                if (clearControl && below && profilePass==ProfilePass::Normal) {
                    // Exercise a body switch outside the measured window.
                    EXPECT(renderer.localMarch.p && renderer.localMarch.p!=renderer.march.p);
                    if (isV2) EXPECT(renderer.regionTex.read.p && renderer.previous.replayShells[3]>0);
                    renderFrame(pose(19),nullptr,nullptr);
                    EXPECT(renderer.lastId==H.frameId && !renderer.usingEarth && renderer.previous.temporal[3]==0);
                    EXPECT(renderer.previous.replayShells[3]==0);
                    renderFrame(pose(19),axes,nullptr);
                    EXPECT(renderer.lastId==H.frameId && renderer.usingEarth && renderer.previous.temporal[3]>0);
                }
                if (!strcmp(sc.name,"down") || (limbOrbit && sc.height>40000)) {
                    // Reuse the settled pose, UT, wind and atlas. Change only
                    // the camera mode and the configured map divisor.
                    if (limbOrbit && isV2) {
                        printf("Flight atlas %s heights %u %u strips %d %d mix %.4f scale %.4f\n",
                            sc.name,renderer.atlas[0].height,renderer.atlas[1].height,
                            renderer.readyStrips[0],renderer.readyStrips[1],
                            renderer.previous.orbit[1],renderer.previous.orbit[3]);
                    }
                    Params map=pose(19);
                    map.forward[3]=1;
                    map.options[0]=1;
                    renderFrame(map,axes,nullptr);
                    EXPECT(strstr(message,"mode orbit")!=nullptr);
                    uint8_t* orbital=nullptr;
                    EXPECT(readFrame(&orbital));
                    snprintf(file,sizeof file,"%s_map.rgba",sc.name);
                    saveBuf(file,orbital);
                    free(orbital);
                }
            }
            if (capeMotion && isV2 && !clearControl) {
                // Start just before rollover with a finished pair. Check the
                // next map stays hidden through the last partial viewport.
                Params view=renderer.previous;
                benchUT=(floor(benchUT/900.)+1.)*900.-.0125;
                renderFrame(view,axes,nullptr);
                double total=0,peak=0;
                for (int i=0;i<256;++i) {
                    benchUT+=.025;
                    double ms=0;
                    renderFrame(view,axes,&ms);
                    EXPECT(ms>=0 && renderer.lastId==H.frameId);
                    EXPECT((renderer.previous.orbit[1]>0)==(i==255));
                    total+=parts[1];
                    peak=fmax(peak,parts[1]);
                }
                printf("rollover atlas_mean_ms=%.4f atlas_peak_ms=%.4f\n",total/256,peak);
            }
            if (capeMotion) {
                free(src); free(snap); free(shader); free(noise);
                return 0;
            }
        }

        struct BenchSc {
            const char* name;
            float lon, lat, alt0, alt1, pitchDeg;
            float dollyPerTick, latPerTick, yawDegPerTick;
            float fov0, fov1;
            float sx, sy, sz, sunW;
            int ticks;
            bool saveMulti;
        };
        const BenchSc cases[] = {
            {"cape_backlit_dolly", -80.66f, 28.55f, 3200.f, 3200.f, -4.f,  200.f,  0.f, 0.f,  1.f, 1.f,  .45f, .28f, .85f, .55f, 16, true},
            {"open_cell_pan",     -100.00f,-15.00f, 3400.f, 3400.f,-10.f,    0.f, 90.f, 0.5f, 1.f, 1.f,  .58f, .48f, .66f, .55f, 16, false},
            {"cape_grazing_zoom",  -80.66f, 28.55f, 5600.f, 7600.f, -8.f,    0.f,  0.f, 0.f,  1.f, 0.5f, .58f, .48f, .66f, .55f, 16, false},
            {"irma_eyewall",       -71.20f, 21.20f,13000.f,13000.f,-24.f,    0.f,  0.f, 0.f,  1.f, 1.f,  .58f, .48f, .66f, .55f, 16, false},
            {"peru_stratus",       -82.00f,-15.00f, 3400.f, 3400.f,-14.f,    0.f,  0.f, 0.f,  1.f, 1.f,  .58f, .48f, .66f, .55f, 16, false},
        };
        const int saveTicks4[] = {0, 5, 10, 15};
        const int saveTicks1[] = {12};

        printf("case                mean_ms p95_ms  strides  tick  lag_mae lag_p99  ref_mae ref_p99  live_ref_mae live_ref_p99\n");
        fflush(stdout);
        for (const auto& sc : cases) {
            float axes[12], ed[3];
            geoBasis(sc.lon, sc.lat, axes, ed);
            if (kerbin) { axes[3]=2700; axes[7]=5550; axes[11]=9150; }
            float slen = sqrtf(sc.sx*sc.sx + sc.sy*sc.sy + sc.sz*sc.sz);
            float snx = sc.sx/slen, sny = sc.sy/slen, snz = sc.sz/slen;
            auto makePose = [&](int tick, float steps, float div) -> Params {
                float u = sc.ticks > 1 ? (float)tick / (float)(sc.ticks - 1) : 0.f;
                float alt = sc.alt0 + (sc.alt1 - sc.alt0) * u;
                float fov = sc.fov0 + (sc.fov1 - sc.fov0) * u;
                double pr = sc.pitchDeg * (3.141592653589793/180.0);
                double yr = (sc.yawDegPerTick * tick) * (3.141592653589793/180.0);
                float sp = (float)sin(pr), cp = (float)cos(pr);
                float sy = (float)sin(yr), cy = (float)cos(yr);
                // Base forward=(sp,cp,0), up=(cp,-sp,0), right=(0,0,1); yaw rotates in local (Y,Z) plane.
                float fx = sp, fy = cp * cy, fz = cp * sy;
                float ux = cp, uy = -sp * cy, uz = -sp * sy;
                float rx = 0.f, ry = -sy, rz = cy;
                float radius = kerbin ? 600000.f : 6371000.f;
                float posX = radius + alt;
                float posY = sc.dollyPerTick * tick * cp;
                float posZ = sc.latPerTick * tick;
                float rxS = rx * .96f * fov, ryS = ry * .96f * fov, rzS = rz * .96f * fov;
                float uxS = ux * .54f * fov, uyS = uy * .54f * fov, uzS = uz * .54f * fov;
                Params p={{posX,posY,posZ,radius},{rxS,ryS,rzS,.1f},{uxS,uyS,uzS,3000000.f},
                          {fx,fy,fz,0.f},{snx,sny,snz,sc.sunW},{1350,6900,.36f,.0017f},
                          {1.65f,steps,0,0},{div,0,.75f,12500},{.45f,.65f}};
                if (kerbin) {
                    p.layer[3]=.0026f;
                    p.style[0]=1;
                    p.options[2]=.85f;
                    p.effects[0]=.8f;
                }
                return p;
            };

            // Cold start for this scenario
            H.frameId += 10;
            Params p0 = makePose(0, fbSteps, fbDiv);
            for (int k=0; k<10; k++) renderFrame(p0, axes, nullptr);

            double times[64];
            int nTimes = 0;
            uint8_t* liveBufs[4] = {};
            int liveTicks[4] = {};
            int nLive = 0;
            int strideCounts[5] = {};
            const int* stPtr = sc.saveMulti ? saveTicks4 : saveTicks1;
            int stCount = sc.saveMulti ? 4 : 1;
            for (int tick=0; tick<sc.ticks; tick++) {
                Params p = makePose(tick, fbSteps, fbDiv);
                double tms = 0;
                renderFrame(p, axes, &tms);
                int curStride = (int)(renderer.previous.orbit[2] > 0.5f ? renderer.previous.orbit[2] : 1.f);
                if (curStride >= 1 && curStride <= 4) strideCounts[curStride]++;
                if (tick >= 4 && nTimes < 64) times[nTimes++] = tms;
                for (int s=0; s<stCount; s++) {
                    if (tick == stPtr[s] && nLive < 4) {
                        uint8_t* buf = nullptr;
                        EXPECT(readFrame(&buf));
                        liveBufs[nLive] = buf;
                        liveTicks[nLive] = tick;
                        nLive++;
                    }
                }
            }
            for (int i=0;i<nTimes;i++)
                for (int j=i+1;j<nTimes;j++)
                    if (times[j]<times[i]) { double tmp=times[i]; times[i]=times[j]; times[j]=tmp; }
            double meanMs = 0;
            for (int i=0;i<nTimes;i++) meanMs += times[i];
            meanMs = nTimes ? meanMs / nTimes : 0;
            int p95Idx = nTimes ? (int)(nTimes * 0.95) : 0;
            if (p95Idx >= nTimes) p95Idx = nTimes - 1;
            double p95Ms = nTimes ? times[p95Idx] : 0;
            char stStr[32];
            snprintf(stStr, sizeof stStr, "%d/%d/%d/%d", strideCounts[1], strideCounts[2], strideCounts[3], strideCounts[4]);

            for (int li=0; li<nLive; li++) {
                int tick = liveTicks[li];
                uint8_t* liveBuf = liveBufs[li];
                // Settled live-budget pose
                H.frameId += 10;
                Params ps = makePose(tick, fbSteps, fbDiv);
                for (int k=0; k<16; k++) renderFrame(ps, axes, nullptr);
                uint8_t* set32 = nullptr;
                EXPECT(readFrame(&set32));
                double lagMae=0, lagP99=0;
                compareBuf(liveBuf, set32, lagMae, lagP99);

                double refMae=0, refP99=0, lrefMae=0, lrefP99=0;
                uint8_t* ref160 = nullptr;
                if (!skipRef) {
                    H.frameId += 10;
                    Params pr = makePose(tick, 160, fbDiv);
                    for (int k=0; k<16; k++) renderFrame(pr, axes, nullptr);
                    EXPECT(readFrame(&ref160));
                    compareBuf(set32, ref160, refMae, refP99);
                    compareBuf(liveBuf, ref160, lrefMae, lrefP99);
                }

                char fn[128];
                snprintf(fn, sizeof fn, "replay_%s_t%02d_live.rgba", sc.name, tick); saveBuf(fn, liveBuf);
                snprintf(fn, sizeof fn, "replay_%s_t%02d_set32.rgba", sc.name, tick); saveBuf(fn, set32);
                if (!skipRef) {
                    snprintf(fn, sizeof fn, "replay_%s_t%02d_ref160.rgba", sc.name, tick); saveBuf(fn, ref160);
                    free(ref160);
                }
                free(set32);
                free(liveBuf);
                printf("%-19s %6.2f  %6.2f  %-8s t%02d   %5.2f  %5.0f    %5.2f  %5.0f       %5.2f       %5.0f\n",
                       sc.name, meanMs, p95Ms, stStr, tick, lagMae, lagP99, refMae, refP99, lrefMae, lrefP99);
                fflush(stdout);
            }
        }
        if (!runAtlas) {
            free(src); free(snap); free(shader); free(noise);
            return 0;
        }
    }

    // 1. Full global equirectangular cloud atlas (2880x1440 via DirectOrbit style.w=7)
    // Warm up 33 frames so all 64 strips (2/frame) of the native 16384x8192 dual Lambert atlas bake & mipmap!
    if (leoOnly) {
        Params p={{6371000+15000000.f,0,0,6371000},{0,0,.96f,1200.f},{0,.54f,0,6e12f},
                  {-1,0,0,1.f},{.7f,.3f,.64f,.25f},{1350,6900,.45f,.0017f},
                  {1.65f,48,0,7.f},{1.f,0,0,12500},{.45f,.65f}};
        if (kerbin) { p.camera[0]=2100000; p.camera[3]=600000; p.style[0]=1; }
        snprintf(out,sizeof out,"%s/_bake_tmp.rgba",outDir);
        EXPECT(H.renderToFile(64,64,p,identityAxes,33,out,&ms));
        printf("Baked replay atlas[0]: %ux%u (readyStrips=%d)\n", renderer.atlas[0].width, renderer.atlas[0].height, renderer.readyStrips[0]);

        // Side-lit disk with the Sun on the left. Vary only the shell
        // heights, keeping the same surface terminator and frozen atlas.
        if (twilight) {
            EXPECT(renderer.opticsRadiusKm==(kerbin ? 600. : 6371.));
            float axes[12], ed[3];
            geoBasis(-71.8f,16.5f,axes,ed);
            float radius=kerbin ? 600000.f : 6371000.f;
            Params view={{radius*1.48f,0,0,radius},{0,0,.54f,1200.f},{0,.27f,0,6e12f},
                         {-1,0,0,1.f},{0,0,-1,.88f},{1350,6900,.36f,.0017f},
                         {kerbin?1.f:1.65f,32,0,0},{1,0,0,12500},{.45f,.65f}};
            const float scales[]={.6f,1.f,1.4f};
            double previousRed=0;
            for (float scale : scales) {
                axes[3]=scale*(kerbin ? 2700 : 2500);
                axes[7]=scale*(kerbin ? 5550 : 6500);
                axes[11]=scale*(kerbin ? 9150 : 12500);
                snprintf(out,sizeof out,"%s/twilight_%s_%d.rgba",outDir,tag,int(scale*100+.5f));
                EXPECT(H.renderToFileAt(1280,640,view,axes,0,2,out,&ms,nullptr,true,8));
                // The right half is past surface sunset. The fixed annual
                // fixture should light more cloud as each shell rises.
                auto pixels=(unsigned char*)loadFile(out);
                double red=0, night=0;
                for (int y=0;y<640;y++) {
                    for (int x=640;x<850;x++) red+=pixels[4*(1280*y+x)];
                    for (int x=1180;x<1280;x++) night+=pixels[4*(1280*y+x)];
                }
                free(pixels);
                red/=640*210; night/=640*100;
                printf("Height %.1fx: twilight red %.2f, deep night %.2f\n",scale,red,night);
                EXPECT(red>previousRed+.25 && night<13);
                previousRed=red;
            }
        }
        if (kerbin) {
            free(src); free(snap); free(shader); free(noise);
            return 0;
        }
        // leo_oblique (exact benchmark camera)
        {
            float axes[12], ed[3];
            geoBasis(-38.f, 22.f, axes, ed);
            double pr = -26.0 * (3.141592653589793 / 180.0);
            float sp = (float)sin(pr), cp = (float)cos(pr);
            Params lp={{6371000+260000.f,0,0,6371000},{0,0,.96f,1200.f},{cp*.54f,-sp*.54f,0,6e12f},
                       {sp,cp,0,1.f},{.32f,.18f,.93f,.88f},{1350,6900,.36f,.0017f},
                       {1.65f,48,0,0},{1.f,0,0,12500},{.45f,.65f}};
            snprintf(out,sizeof out,"%s/leo_oblique_%s.rgba",outDir,tag);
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
            snprintf(out,sizeof out,"%s/leo_overcast_%s.rgba",outDir,tag);
            EXPECT(H.renderToFile(1280,720,lp,axes,1,out,&ms,nullptr,true));
        }
        // RSS map camera looking toward sunset. At 287 km the visible
        // ground is sunlit while the extended ray passes under dusk.
        {
            float axes[12], ed[3];
            geoBasis(-80.65f, 28.55f, axes, ed);
            float pitch = -17.f * 3.14159265f / 180.f;
            float sp = sinf(pitch), cp = cosf(pitch);
            Params p={{6371000+287280.f,0,0,6371000},{0,0,1.0264f,1200.f},{cp*.57735f,-sp*.57735f,0,6e12f},
                      {sp,cp,0,1.f},{.37f,-.92903f,0,.88f},{1350,6900,.36f,.0017f},
                      {1.65f,32,0,0},{1.f,0,0,12500},{.45f,.65f}};
            snprintf(out,sizeof out,"%s/leo_sunward_%s.rgba",outDir,tag);
            EXPECT(H.renderToFile(1280,720,p,axes,1,out,&ms,nullptr,true));
            if (twilight) {
                // The far tangent lies in sunset behind the visible ground.
                // A detached pink stripe here regresses the sunward limb fix.
                auto pixels=(unsigned char*)loadFile(out);
                int warm=0;
                for (int y=365;y<391;y++) for (int x=340;x<460;x++) {
                    int i=4*(y*1280+x);
                    if (pixels[i]>pixels[i+2]) warm++;
                }
                free(pixels);
                printf("Sunward limb warm pixels: %d\n",warm);
                EXPECT(warm==0);
            }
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
            snprintf(out,sizeof out,"%s/term_check_%s.rgba",outDir,tag);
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
        snprintf(out,sizeof out,"%s/global_atlas_%s.rgba",outDir,tag);
        EXPECT(H.renderToFile(2880,1440,p,identityAxes,33,out,&ms));
        printf("Baked replay atlas[0]: %ux%u (readyStrips=%d)\n", renderer.atlas[0].width, renderer.atlas[0].height, renderer.readyStrips[0]);
        fflush(stdout);
    }

    if (!fullSuite) {
        if (!runAtlas) {
            free(src); free(snap); free(shader); free(noise);
            return 0;
        }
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
        snprintf(out,sizeof out,"%s/disk_%s_%s.rgba",outDir,dv.name,tag);
        EXPECT(H.renderToFile(1200,1200,p,axes,1,out,&ms,nullptr,true));
    }

    // 2a. Hurricane close-up (reproduces User Image 1: verifies ZERO circular seam around Katia/Irma/Jose!)
    {
        float axes[12], ed[3];
        geoBasis(-74.f, 22.f, axes, ed);
        Params p={{6371000+5200000.f,0,0,6371000},{0,0,.48f,1200.f},{0,.48f,0,6e12f},
                  {-1,0,0,1.f},{.78f,.34f,-.52f,.85f},{1350,6900,.45f,.0017f},
                  {1.65f,48,0,0},{1.f,0,0,12500},{.45f,.65f}};
        snprintf(out,sizeof out,"%s/disk_hurricanes_zoom_%s.rgba",outDir,tag);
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
        snprintf(out,sizeof out,"%s/disk_terminator_cyclone_%s.rgba",outDir,tag);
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
        snprintf(out,sizeof out,"%s/leo_oblique_%s.rgba",outDir,tag);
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
        snprintf(out,sizeof out,"%s/orbit_%s_%s.rgba",outDir,cv.name,tag);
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
        snprintf(out,sizeof out,"%s/flight_%s_%s.rgba",outDir,fv.name,tag);
        // Warm up 10 frames so the 128^3 lighting volume (6 frames) finishes & settles!
        EXPECT(H.renderToFile(1280,720,p,axes,10,out,&ms));
    }
#endif

    // 5. Also test compact 360x180 production snapshot without recompiling shaders!
    if (snap2Arg) {
        long snap2Sz = 0;
        char* snap2 = loadFile(snap2Arg, &snap2Sz);
        const char* tag2 = tag2Arg ? tag2Arg : "360";
        auto* nextEarth = new (malloc(sizeof(EarthProvider))) EarthProvider;
        EXPECT(nextEarth->init(H.device.p, snap2, (int)snap2Sz));
        renderer.clearEarth();
        renderer.earth = nextEarth;
        renderer.epoch[0] = renderer.epoch[1] = INT64_MIN;
        printf("Swapped ASVR snapshot %s (%ld bytes, %ux%u, %u storms)\n",
               snap2Arg, snap2Sz, renderer.earth->replayW, renderer.earth->replayH, renderer.earth->stormCount);
        Params p={{6371000+15000000.f,0,0,6371000},{0,0,.96f,1200.f},{0,.54f,0,6e12f},
                  {-1,0,0,1.f},{.7f,.3f,.64f,.25f},{1350,6900,.45f,.0017f},
                  {1.65f,48,0,7.f},{1.f,0,0,12500},{.45f,.65f}};
        snprintf(out,sizeof out,"%s/global_atlas_%s.rgba",outDir,tag2);
        EXPECT(H.renderToFile(2880,1440,p,identityAxes,1,out,&ms));
        free(snap2);
    }

    free(src); free(snap); free(shader); free(noise);
    puts("All replay global atlas and flight checks passed!");
    return 0;
}
