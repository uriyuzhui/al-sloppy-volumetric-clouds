// D3D11 resources owned by Renderer. No Unity calls or GPU readbacks.
#pragma once
#include "weather.h"
#include "asvr.h"

struct EarthRequest {
    double time;
    uint64_t seed;
    int body;
    float axes[3][4]; // directions of 0 E, north, 90 E in the moving frame
};

struct ReplayHeader {
    char magic[4];     // "ASVR"
    uint32_t version;  // 1
    uint32_t width;
    uint32_t height;
    uint32_t stormCount;
    uint32_t reserved[3];
    float storms[8][8]; // [0..2]=geo center, [3]=peak wind, [4..6]=shear axis, [7]=eye radius km
};

struct GeographyBuffer {
    float axes[3][4];         // [0].w=replayMode, [1].w=stormCount, [2].w=1/replayH
    float stormCore[8][4];
    float stormAxis[8][4];
    float replayTime[4];      // x=blend, y=dtSeconds, z=hasAux+2*hasFlow, w=1/blendLoH
    float replayAdvect[4];    // x=bakeTimeMod, y=liveTimeMod, z=orbitDeltaT (+900/-900/0), w=orbitAlpha
    float flightRotLow[3][4]; // body-space 3x3 inverse wind rotation ([0].w=flightAdvectActive)
    float flightRotMid[3][4]; // body-space 3x3 inverse mid wind rotation
    float flightDelta[4];     // xyz=per-frame body-space low cloud shift (m), w=|xyz|
};
static_assert(sizeof(GeographyBuffer) % 16 == 0, "GeographyBuffer must be 16-byte aligned");

struct EarthProvider {
    using Schedule=asvc_weather::Schedule;
    struct Pair {
        Target layers, state;
        asvc_weather::Frame params;
    } maps[4];
    struct ReplaySlot {
        Ref<ID3D11Texture2D> tex[6]; // layers, state, sem, vert, aux, flow
        Ref<ID3D11ShaderResourceView> srv[6];
        uint32_t frameIdx = UINT32_MAX;
    } replaySlot[3];
    Ref<ID3D11ShaderResourceView> atlas[2];
    Ref<ID3D11ShaderResourceView> replayMaps[4]; // ASVR v1 immutable: layers, state, sem, vert
    Ref<ID3D11ShaderResourceView> neutralSrv;    // 1x1 fallback for missing optional maps
    Ref<ID3D11Buffer> constants, geography;
    Ref<ID3D11RasterizerState> scissors;
    Ref<ID3D11PixelShader> generate;
    Ref<ID3D11PixelShader> blendHi, blendLo;
    Target flightAux; // humidity and precipitation at live replay time
    Target blended[4], blendedVel; // ASVR v2 live pre-blended maps + combined velocity (t25)
    Target bakeBlended[4], bakeBlendedVel; // ASVR v2 pinned-epoch bake maps + velocity
    UINT blendHiW=0, blendHiH=0, blendLoW=0, blendLoH=0;
    uint32_t blendedK0=UINT32_MAX, blendedK1=UINT32_MAX;
    float blendedT=-1.f;
    uint32_t bakeK0=UINT32_MAX, bakeK1=UINT32_MAX;
    float bakeT=-1.f;
    bool liveUsingBlend=false;
    int liveS0=0;
    GeographyBuffer lastGb={};
    Target detail;
    bool detailReady=false;
    bool replayMode=false;
    bool replayV2=false;
    bool hasAux=false;
    bool hasThermo=false;
    bool hasFlow=false;
    UINT replayW=0, replayH=0, stormCount=0;
    float stormCore[8][4]={};
    float stormAxis[8][4]={};
    AsvrStream stream;
    uint8_t* cpuBuf[3]={nullptr,nullptr,nullptr};
    uint32_t cpuFrame[3]={UINT32_MAX,UINT32_MAX,UINT32_MAX};
    uint32_t lastK0=UINT32_MAX, lastK1=UINT32_MAX;
    float lastBlend=0.f;
    uint8_t data[asvc_weather::atlasBytes];
    Schedule schedule;
    uint64_t seed=0;
    int body=0;

    ~EarthProvider() {
        for (int i=0;i<3;i++) {
            if (cpuBuf[i]) { free(cpuBuf[i]); cpuBuf[i]=nullptr; }
        }
        stream.close();
    }

    static bool isReplay(const void* bytes,int size) {
        if (!bytes || size <= (int)sizeof(ReplayHeader)) return false;
        ReplayHeader h;
        memcpy(&h,bytes,sizeof h);
        if (memcmp(h.magic,"ASVR",4)!=0 || h.version!=1) return false;
        if (h.width<16 || h.height<8 || h.width>4096 || h.height>2048 || h.stormCount>8) return false;
        size_t expected=sizeof(ReplayHeader)+size_t(4)*h.width*h.height*4;
        return size_t(size)==expected;
    }

    bool createNeutralSrv(ID3D11Device* device) {
        uint8_t zero[4]={128,128,0,0};
        D3D11_TEXTURE2D_DESC td={};
        td.Width=td.Height=td.MipLevels=td.ArraySize=td.SampleDesc.Count=1;
        td.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
        td.Usage=D3D11_USAGE_IMMUTABLE;
        td.BindFlags=D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init={zero,4,0};
        Ref<ID3D11Texture2D> t;
        CHECK(device->CreateTexture2D(&td,&init,&t.p));
        CHECK(device->CreateShaderResourceView(t.p,nullptr,&neutralSrv.p));
        return true;
    }

    bool init(ID3D11Device* device,const void* bytes,int size) {
        if (!bytes) return false;
        D3D11_BUFFER_DESC cb={};
        cb.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
        cb.ByteWidth=sizeof(GeographyBuffer);
        CHECK(device->CreateBuffer(&cb,nullptr,&geography.p));

        if (isReplay(bytes,size)) {
            if (!createNeutralSrv(device)) return false;
            ReplayHeader h;
            memcpy(&h,bytes,sizeof h);
            replayMode=true;
            replayV2=false;
            replayW=h.width;
            replayH=h.height;
            stormCount=h.stormCount;
            for (UINT i=0;i<8;i++) {
                memcpy(stormCore[i],&h.storms[i][0],16);
                memcpy(stormAxis[i],&h.storms[i][4],16);
            }
            D3D11_TEXTURE2D_DESC desc={};
            desc.Width=h.width;
            desc.Height=h.height;
            desc.MipLevels=desc.ArraySize=desc.SampleDesc.Count=1;
            desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
            desc.Usage=D3D11_USAGE_IMMUTABLE;
            desc.BindFlags=D3D11_BIND_SHADER_RESOURCE;
            const uint8_t* ptr=(const uint8_t*)bytes+sizeof(ReplayHeader);
            size_t mapBytes=size_t(h.width)*h.height*4;
            for (int i=0;i<4;i++) {
                Ref<ID3D11Texture2D> texture;
                D3D11_SUBRESOURCE_DATA src={ptr+i*mapBytes,h.width*4,0};
                CHECK(device->CreateTexture2D(&desc,&src,&texture.p));
                CHECK(device->CreateShaderResourceView(texture.p,nullptr,&replayMaps[i].p));
            }
            return true;
        }

        if (size!=sizeof(data)) return false;
        D3D11_TEXTURE2D_DESC desc={};
        desc.Width=asvc_weather::width;
        desc.Height=12*asvc_weather::height;
        desc.MipLevels=desc.ArraySize=desc.SampleDesc.Count=1;
        desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.Usage=D3D11_USAGE_IMMUTABLE;
        desc.BindFlags=D3D11_BIND_SHADER_RESOURCE;
        for (int i=0;i<2;i++) {
            Ref<ID3D11Texture2D> texture;
            D3D11_SUBRESOURCE_DATA src={(const uint8_t*)bytes+i*sizeof(data)/2,4*desc.Width,0};
            CHECK(device->CreateTexture2D(&desc,&src,&texture.p));
            CHECK(device->CreateShaderResourceView(texture.p,nullptr,&atlas[i].p));
        }
        for (int i=0;i<4;i++) {
            UINT h=i==Schedule::preview ? 90 : 360;
            if (!maps[i].layers.create(device,2*h,h,desc.Format) ||
                !maps[i].state.create(device,2*h,h,desc.Format)) return false;
        }
        cb.ByteWidth=sizeof(asvc_weather::Frame);
        CHECK(device->CreateBuffer(&cb,nullptr,&constants.p));
        D3D11_RASTERIZER_DESC rs={};
        rs.CullMode=D3D11_CULL_NONE;
        rs.FillMode=D3D11_FILL_SOLID;
        rs.DepthClipEnable=rs.ScissorEnable=TRUE;
        CHECK(device->CreateRasterizerState(&rs,&scissors.p));
        memcpy(data,bytes,size);
        return true;
    }

    bool initFile(ID3D11Device* device,const char* utf8Path,bool softMix) {
        if (!stream.open(utf8Path)) return false;
        if (!createNeutralSrv(device)) return false;
        D3D11_BUFFER_DESC cb={};
        cb.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
        cb.ByteWidth=sizeof(GeographyBuffer);
        CHECK(device->CreateBuffer(&cb,nullptr,&geography.p));

        const AsvrMapDesc* lay = stream.findMap(ASVR_MAP_LAYERS);
        if (!lay) return false;
        replayMode=true;
        replayV2=true;
        replayW=lay->width;
        replayH=lay->height;
        hasAux=(stream.findMap(ASVR_MAP_AUX)!=nullptr);
        hasThermo=(stream.findMap(ASVR_MAP_THERMO)!=nullptr);
        hasFlow=(stream.findMap(ASVR_MAP_FLOW)!=nullptr);

        static const int slotIds[6]={ASVR_MAP_LAYERS,ASVR_MAP_STATE,ASVR_MAP_SEM,ASVR_MAP_VERT,ASVR_MAP_AUX,ASVR_MAP_FLOW};
        for (int s=0;s<3;s++) {
            replaySlot[s].frameIdx=UINT32_MAX;
            for (int m=0;m<6;m++) {
                const AsvrMapDesc* md=stream.findMap(slotIds[m]);
                if (!md) {
                    replaySlot[s].srv[m]=neutralSrv;
                    continue;
                }
                D3D11_TEXTURE2D_DESC desc={};
                desc.Width=md->width;
                desc.Height=md->height;
                desc.MipLevels=desc.ArraySize=desc.SampleDesc.Count=1;
                desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
                desc.Usage=D3D11_USAGE_DEFAULT;
                desc.BindFlags=D3D11_BIND_SHADER_RESOURCE;
                CHECK(device->CreateTexture2D(&desc,nullptr,&replaySlot[s].tex[m].p));
                CHECK(device->CreateShaderResourceView(replaySlot[s].tex[m].p,nullptr,&replaySlot[s].srv[m].p));
            }
            cpuBuf[s]=(uint8_t*)malloc(stream.frameRawBytes);
            if (!cpuBuf[s]) return false;
            cpuFrame[s]=UINT32_MAX;
        }
        const AsvrMapDesc* st=stream.findMap(ASVR_MAP_STATE);
        const AsvrMapDesc* sem=stream.findMap(ASVR_MAP_SEM);
        const AsvrMapDesc* vert=stream.findMap(ASVR_MAP_VERT);
        blendHiW=lay->width; blendHiH=lay->height;
        if (sem && sem->width>blendHiW) blendHiW=sem->width;
        if (sem && sem->height>blendHiH) blendHiH=sem->height;
        blendLoW=st ? st->width : lay->width;
        blendLoH=st ? st->height : lay->height;
        if (vert && vert->width>blendLoW) blendLoW=vert->width;
        if (vert && vert->height>blendLoH) blendLoH=vert->height;
        // A one-byte step in a live regime weight can move a whole bank
        // through the steep part of the fade at once. Keep the interpolated
        // fractions precise. The source frames and atlas bake stay RGBA8.
        DXGI_FORMAT liveSem=softMix ? DXGI_FORMAT_R16G16B16A16_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
        if (!blended[0].create(device,blendHiW,blendHiH,DXGI_FORMAT_R8G8B8A8_UNORM) ||
            !blended[2].create(device,blendHiW,blendHiH,liveSem) ||
            !blended[1].create(device,blendLoW,blendLoH,DXGI_FORMAT_R8G8B8A8_UNORM) ||
            !blended[3].create(device,blendLoW,blendLoH,DXGI_FORMAT_R8G8B8A8_UNORM) ||
            !flightAux.create(device,blendLoW,blendLoH,DXGI_FORMAT_R8G8_UNORM) ||
            !blendedVel.create(device,blendLoW,blendLoH,DXGI_FORMAT_R8G8B8A8_UNORM) ||
            !bakeBlended[0].create(device,blendHiW,blendHiH,DXGI_FORMAT_R8G8B8A8_UNORM) ||
            !bakeBlended[2].create(device,blendHiW,blendHiH,DXGI_FORMAT_R8G8B8A8_UNORM) ||
            !bakeBlended[1].create(device,blendLoW,blendLoH,DXGI_FORMAT_R8G8B8A8_UNORM) ||
            !bakeBlended[3].create(device,blendLoW,blendLoH,DXGI_FORMAT_R8G8B8A8_UNORM) ||
            !bakeBlendedVel.create(device,blendLoW,blendLoH,DXGI_FORMAT_R8G8B8A8_UNORM))
            return false;
        blendedK0=blendedK1=UINT32_MAX; blendedT=-1.f;
        bakeK0=bakeK1=UINT32_MAX; bakeT=-1.f;
        return true;
    }

    static void nlerp3(const float* a,const float* b,float t,float* out) {
        float x=a[0]+(b[0]-a[0])*t;
        float y=a[1]+(b[1]-a[1])*t;
        float z=a[2]+(b[2]-a[2])*t;
        float l=sqrtf(x*x+y*y+z*z);
        if (l>1e-6f) { out[0]=x/l; out[1]=y/l; out[2]=z/l; }
        else { out[0]=a[0]; out[1]=a[1]; out[2]=a[2]; }
    }

    bool ensureSlot(ID3D11DeviceContext* ctx,int slot,uint32_t frameIdx) {
        if (replaySlot[slot].frameIdx==frameIdx && cpuFrame[slot]==frameIdx) return true;
        if (!stream.readFrame(frameIdx,cpuBuf[slot],stream.frameRawBytes)) return false;
        cpuFrame[slot]=frameIdx;
        static const int slotIds[6]={ASVR_MAP_LAYERS,ASVR_MAP_STATE,ASVR_MAP_SEM,ASVR_MAP_VERT,ASVR_MAP_AUX,ASVR_MAP_FLOW};
        for (int m=0;m<6;m++) {
            const AsvrMapDesc* md=stream.findMap(slotIds[m]);
            if (!md || !replaySlot[slot].tex[m].p) continue;
            const uint8_t* ptr=cpuBuf[slot]+stream.mapOffset(slotIds[m]);
            ctx->UpdateSubresource(replaySlot[slot].tex[m].p,0,nullptr,ptr,UINT(md->width)*4,0);
        }
        replaySlot[slot].frameIdx=frameIdx;
        return true;
    }

    void interpolateStormsInto(uint32_t k0,uint32_t k1,float t,UINT& outCount,float outCore[8][4],float outAxis[8][4]) const {
        const AsvrFrameEntry& e0=stream.index[k0];
        const AsvrFrameEntry& e1=stream.index[k1];
        UINT n=e0.stormCount>e1.stormCount ? e0.stormCount : e1.stormCount;
        if (n>8) n=8;
        outCount=n;
        for (UINT i=0;i<8;i++) {
            const float* c0=&e0.storms[i][0];
            const float* c1=&e1.storms[i][0];
            const float* a0=&e0.storms[i][4];
            const float* a1=&e1.storms[i][4];
            float p0=c0[3], p1=c1[3];
            if (p0>0.f && p1>0.f) {
                float dotC=c0[0]*c1[0]+c0[1]*c1[1]+c0[2]*c1[2];
                if (dotC>0.985f) { // same storm within ~10 deg
                    nlerp3(c0,c1,t,outCore[i]);
                    outCore[i][3]=p0+(p1-p0)*t;
                    nlerp3(a0,a1,t,outAxis[i]);
                    outAxis[i][3]=a0[3]+(a1[3]-a0[3])*t;
                } else {
                    const float* cs=(t<0.5f) ? c0 : c1;
                    const float* as=(t<0.5f) ? a0 : a1;
                    float fade=(t<0.5f) ? (1.f-2.f*t) : (2.f*t-1.f);
                    outCore[i][0]=cs[0]; outCore[i][1]=cs[1]; outCore[i][2]=cs[2];
                    outCore[i][3]=cs[3]*fade;
                    memcpy(outAxis[i],as,16);
                }
            } else if (p0>0.f) {
                outCore[i][0]=c0[0]; outCore[i][1]=c0[1]; outCore[i][2]=c0[2];
                outCore[i][3]=p0*(1.f-t);
                memcpy(outAxis[i],a0,16);
            } else if (p1>0.f) {
                outCore[i][0]=c1[0]; outCore[i][1]=c1[1]; outCore[i][2]=c1[2];
                outCore[i][3]=p1*t;
                memcpy(outAxis[i],a1,16);
            } else {
                memset(outCore[i],0,16);
                memset(outAxis[i],0,16);
            }
        }
    }

    void interpolateStorms(uint32_t k0,uint32_t k1,float t) {
        interpolateStormsInto(k0,k1,t,stormCount,stormCore,stormAxis);
    }

    static void setIdentity3x4(float m[3][4]) {
        memset(m,0,48);
        m[0][0]=m[1][1]=m[2][2]=1.f;
    }

    static void sampleMapBilinear(const uint8_t* ptr,int w,int h,double latDeg,double lonDeg,float out4[4]) {
        double u=(lonDeg+180.0)/360.0;
        u=u-floor(u);
        double v=(90.0-latDeg)/180.0;
        if (v<0.0) v=0.0; if (v>1.0) v=1.0;
        double fx=u*w-0.5, fy=v*h-0.5;
        int x0=(int)floor(fx), y0=(int)floor(fy);
        double tx=fx-x0, ty=fy-y0;
        int x1=(x0+1)%w; if (x0<0) x0+=w; x0%=w;
        if (y0<0) y0=0; if (y0>=h) y0=h-1;
        int y1=y0+1; if (y1>=h) y1=h-1;
        const uint8_t* p00=ptr+(y0*w+x0)*4;
        const uint8_t* p10=ptr+(y0*w+x1)*4;
        const uint8_t* p01=ptr+(y1*w+x0)*4;
        const uint8_t* p11=ptr+(y1*w+x1)*4;
        for (int c=0;c<4;c++) {
            double top=p00[c]*(1.0-tx)+p10[c]*tx;
            double bot=p01[c]*(1.0-tx)+p11[c]*tx;
            out4[c]=(float)((top*(1.0-ty)+bot*ty)/255.0);
        }
    }

    // Returns [u_low, v_low, u_high, v_high, surface_rh, rain_rate, t2m_k, rh_upper]
    bool sampleAtmosphere(double latDeg,double lonDeg,double /*altM*/,float out8[8]) const {
        if (!replayV2 || !cpuBuf[0] || lastK0==UINT32_MAX) return false;
        int s0=-1, s1=-1;
        for (int s=0;s<3;s++) {
            if (cpuFrame[s]==lastK0) s0=s;
            if (cpuFrame[s]==lastK1) s1=s;
        }
        if (s0<0) return false;
        if (s1<0) s1=s0;
        float t=lastBlend;
        auto sampleBlended=[&](int mapId,float res[4]) {
            const AsvrMapDesc* md=stream.findMap(mapId);
            if (!md) { memset(res,0,16); return false; }
            size_t off=stream.mapOffset(mapId);
            float a[4]={},b[4]={};
            sampleMapBilinear(cpuBuf[s0]+off,md->width,md->height,latDeg,lonDeg,a);
            if (s1!=s0 && t>1e-4f) {
                sampleMapBilinear(cpuBuf[s1]+off,md->width,md->height,latDeg,lonDeg,b);
                for (int c=0;c<4;c++) res[c]=a[c]+(b[c]-a[c])*t;
            } else memcpy(res,a,16);
            return true;
        };
        float st[4]={},aux[4]={},th[4]={};
        sampleBlended(ASVR_MAP_STATE,st);
        bool okAux=sampleBlended(ASVR_MAP_AUX,aux);
        bool okTh=sampleBlended(ASVR_MAP_THERMO,th);
        out8[0]=(st[2]-0.5f)*64.f;
        out8[1]=(st[3]-0.5f)*64.f;
        out8[2]=okAux ? (aux[0]-0.5f)*100.f : out8[0];
        out8[3]=okAux ? (aux[1]-0.5f)*100.f : out8[1];
        out8[4]=okAux ? aux[2] : 0.6f;
        out8[5]=okAux ? aux[3]*aux[3] : 0.f;
        out8[6]=okTh ? (210.f + th[0]*120.f) : 288.f;
        out8[7]=okTh ? th[1] : 0.4f;
        return true;
    }

    bool sampleAtmosphereSmoothed(double latDeg,double lonDeg,float out8[8]) const {
        float c[8]={}, e[8]={}, w[8]={}, n[8]={}, s[8]={};
        if (!sampleAtmosphere(latDeg,lonDeg,0.0,c)) return false;
        double d=1.5;
        double cosL=fmax(0.2,cos(latDeg*(3.141592653589793/180.0)));
        double dl=d/cosL;
        sampleAtmosphere(latDeg,lonDeg+dl,0.0,e);
        sampleAtmosphere(latDeg,lonDeg-dl,0.0,w);
        sampleAtmosphere(fmin(88.0,latDeg+d),lonDeg,0.0,n);
        sampleAtmosphere(fmax(-88.0,latDeg-d),lonDeg,0.0,s);
        for (int i=0;i<8;i++) out8[i]=0.4f*c[i]+0.15f*(e[i]+w[i]+n[i]+s[i]);
        return true;
    }

    bool runBlendPass(ID3D11DeviceContext* ctx,int s0,int s1,uint32_t k0,uint32_t k1,float blend,
                      Target dst[4],Target& dstVel,uint32_t& cacheK0,uint32_t& cacheK1,float& cacheT,
                      const GeographyBuffer& gb) {
        if (!blendHi.p || !blendLo.p) return false;
        if (cacheK0==k0 && cacheK1==k1 && fabsf(cacheT-blend)<1e-5f) return true;
        ctx->UpdateSubresource(geography.p,0,nullptr,&gb,0,0);
        ctx->PSSetConstantBuffers(2,1,&geography.p);
        ID3D11ShaderResourceView* pair[]={
            replaySlot[s0].srv[0].p,replaySlot[s0].srv[1].p,
            replaySlot[s1].srv[0].p,replaySlot[s1].srv[1].p
        };
        ctx->PSSetShaderResources(12,4,pair);
        ID3D11ShaderResourceView* extra[]={replaySlot[s0].srv[2].p,replaySlot[s0].srv[3].p};
        ctx->PSSetShaderResources(18,2,extra);
        ID3D11ShaderResourceView* dyn[]={
            replaySlot[s1].srv[2].p,replaySlot[s1].srv[3].p,
            replaySlot[s0].srv[4].p,replaySlot[s1].srv[4].p,
            replaySlot[s0].srv[5].p
        };
        ctx->PSSetShaderResources(21,5,dyn);

        D3D11_VIEWPORT vpHi={0,0,(float)blendHiW,(float)blendHiH,0,1};
        ctx->RSSetViewports(1,&vpHi);
        ID3D11RenderTargetView* outHi[]={dst[0].write.p,dst[2].write.p};
        ctx->OMSetRenderTargets(2,outHi,nullptr);
        ctx->PSSetShader(blendHi.p,nullptr,0);
        ctx->Draw(3,0);

        D3D11_VIEWPORT vpLo={0,0,(float)blendLoW,(float)blendLoH,0,1};
        ctx->RSSetViewports(1,&vpLo);
        ID3D11RenderTargetView* outLo[]={dst[1].write.p,dst[3].write.p,dstVel.write.p,dst==blended ? flightAux.write.p : nullptr};
        ctx->OMSetRenderTargets(dst==blended ? 4 : 3,outLo,nullptr);
        ctx->PSSetShader(blendLo.p,nullptr,0);
        ctx->Draw(3,0);

        ID3D11RenderTargetView* none3[]={nullptr,nullptr,nullptr};
        ctx->OMSetRenderTargets(3,none3,nullptr);
        cacheK0=k0; cacheK1=k1; cacheT=blend;
        return true;
    }

    int findOrLoadSlot(ID3D11DeviceContext* ctx,uint32_t frameIdx,int protectA=-1,int protectB=-1) {
        for (int s=0;s<3;s++)
            if (replaySlot[s].frameIdx==frameIdx) return s;
        for (int s=0;s<3;s++) {
            if (s==protectA || s==protectB) continue;
            if (!ensureSlot(ctx,s,frameIdx)) return -1;
            return s;
        }
        return -1;
    }

    bool bindReplayEpoch(ID3D11DeviceContext* ctx,double bakeUT,const float axes[3][4],const float advect[4]) {
        if (!replayV2) return false;
        uint32_t k0=0,k1=0;
        float blend=0.f;
        stream.resolveTime(bakeUT,k0,k1,blend);
        int liveKeep0=-1, liveKeep1=-1;
        for (int s=0;s<3;s++) {
            if (cpuFrame[s]==lastK0) liveKeep0=s;
            if (cpuFrame[s]==lastK1) liveKeep1=s;
        }
        int s0=findOrLoadSlot(ctx,k0,liveKeep0,liveKeep1);
        if (s0<0) return false;
        int s1=(k1==k0) ? s0 : findOrLoadSlot(ctx,k1,liveKeep0,s0);
        if (s1<0) return false;
        UINT sc=0;
        float core[8][4]={},axis[8][4]={};
        interpolateStormsInto(k0,k1,blend,sc,core,axis);
        GeographyBuffer gb={};
        memcpy(gb.axes,axes,sizeof gb.axes);
        gb.axes[0][3]=1.f;
        gb.axes[1][3]=(float)sc;
        gb.axes[2][3]=1.f/(float)blendHiH;
        memcpy(gb.stormCore,core,sizeof core);
        memcpy(gb.stormAxis,axis,sizeof axis);
        gb.replayTime[0]=(k0==k1) ? 0.f : blend;
        gb.replayTime[1]=(float)stream.header.dtSeconds;
        gb.replayTime[2]=(hasAux ? 1.f : 0.f) + (hasFlow ? 2.f : 0.f);
        gb.replayTime[3]=1.f/(float)blendLoH;
        memcpy(gb.replayAdvect,advect,16);
        setIdentity3x4(gb.flightRotLow);
        setIdentity3x4(gb.flightRotMid);
        // Always run blend pass so bakeBlendedVel (t25) is populated even at exact keyframe blend==0!
        if (!runBlendPass(ctx,s0,s1,k0,k1,gb.replayTime[0],bakeBlended,bakeBlendedVel,bakeK0,bakeK1,bakeT,gb))
            return false;
        ctx->UpdateSubresource(geography.p,0,nullptr,&gb,0,0);
        ctx->PSSetConstantBuffers(2,1,&geography.p);
        ID3D11ShaderResourceView* active[]={
            bakeBlended[0].read.p,bakeBlended[1].read.p,
            bakeBlended[0].read.p,bakeBlended[1].read.p
        };
        ctx->PSSetShaderResources(12,4,active);
        ID3D11ShaderResourceView* activeExtra[]={bakeBlended[2].read.p,bakeBlended[3].read.p};
        ctx->PSSetShaderResources(18,2,activeExtra);
        ID3D11ShaderResourceView* dyn[]={nullptr,nullptr,nullptr,nullptr,bakeBlendedVel.read.p};
        ctx->PSSetShaderResources(21,5,dyn);
        return true;
    }

    void bindLiveReplay(ID3D11DeviceContext* ctx,const GeographyBuffer& gb) {
        ctx->UpdateSubresource(geography.p,0,nullptr,&gb,0,0);
        ctx->PSSetConstantBuffers(2,1,&geography.p);
        if (replayV2) {
            ID3D11ShaderResourceView* active[]={
                blended[0].read.p,blended[1].read.p,
                blended[0].read.p,blended[1].read.p
            };
            ctx->PSSetShaderResources(12,4,active);
            ID3D11ShaderResourceView* activeExtra[]={blended[2].read.p,blended[3].read.p};
            ctx->PSSetShaderResources(18,2,activeExtra);
            ID3D11ShaderResourceView* dyn[]={nullptr,nullptr,flightAux.read.p,nullptr,blendedVel.read.p};
            ctx->PSSetShaderResources(21,5,dyn);
        } else {
            ID3D11ShaderResourceView* pair[]={
                replayMaps[0].p,replayMaps[1].p,replayMaps[0].p,replayMaps[1].p
            };
            ctx->PSSetShaderResources(12,4,pair);
            ID3D11ShaderResourceView* extra[]={replayMaps[2].p,replayMaps[3].p};
            ctx->PSSetShaderResources(18,2,extra);
            ID3D11ShaderResourceView* dyn[]={replayMaps[2].p,replayMaps[3].p,neutralSrv.p,neutralSrv.p,neutralSrv.p};
            ctx->PSSetShaderResources(21,5,dyn);
        }
    }

    // Pending is a copy. The caller publishes it after ExecuteCommandList.
    bool record(ID3D11DeviceContext* ctx,const EarthRequest& request,Schedule& pending,
                Schedule::Step& step) {
        if (replayMode && !replayV2) {
            step={};
            step.first=step.second=0;
            step.write=-1;
            step.blend=0.f;
            step.time=request.time;
            step.reset=(body!=request.body);
            pending.initialized=true;
            pending.previous=request.time;
            GeographyBuffer gb={};
            memcpy(gb.axes,request.axes,sizeof request.axes);
            gb.axes[0][3]=1.f;
            gb.axes[1][3]=(float)stormCount;
            gb.axes[2][3]=1.f/(float)replayH;
            memcpy(gb.stormCore,stormCore,sizeof stormCore);
            memcpy(gb.stormAxis,stormAxis,sizeof stormAxis);
            setIdentity3x4(gb.flightRotLow);
            setIdentity3x4(gb.flightRotMid);
            lastGb=gb;
            bindLiveReplay(ctx,gb);
            return true;
        }
        if (replayV2) {
            uint32_t k0=0,k1=0;
            float blend=0.f;
            stream.resolveTime(request.time,k0,k1,blend);
            int s0=findOrLoadSlot(ctx,k0);
            if (s0<0) return false;
            int s1=(k1==k0) ? s0 : findOrLoadSlot(ctx,k1,s0);
            if (s1<0) return false;
            lastK0=k0; lastK1=k1; lastBlend=blend;
            interpolateStorms(k0,k1,blend);

            step={};
            step.first=(int)k0;
            step.second=(int)k1;
            step.write=-1;
            step.blend=blend;
            step.time=request.time;
            step.reset=(body!=request.body);
            pending.initialized=true;
            pending.previous=request.time;
            GeographyBuffer gb={};
            memcpy(gb.axes,request.axes,sizeof request.axes);
            gb.axes[0][3]=1.f;
            gb.axes[1][3]=(float)stormCount;
            gb.axes[2][3]=1.f/(float)blendHiH;
            memcpy(gb.stormCore,stormCore,sizeof stormCore);
            memcpy(gb.stormAxis,stormAxis,sizeof stormAxis);
            gb.replayTime[0]=(k0==k1) ? 0.f : blend;
            gb.replayTime[1]=(float)stream.header.dtSeconds;
            gb.replayTime[2]=(hasAux ? 1.f : 0.f) + (hasFlow ? 2.f : 0.f);
            gb.replayTime[3]=1.f/(float)blendLoH;
            setIdentity3x4(gb.flightRotLow);
            setIdentity3x4(gb.flightRotMid);

            // Always run blend pass (cached by k0/k1/t) so blendedVel (t25) is valid even at blend == 0!
            runBlendPass(ctx,s0,s1,k0,k1,gb.replayTime[0],blended,blendedVel,blendedK0,blendedK1,blendedT,gb);
            liveUsingBlend=true;
            liveS0=s0;
            lastGb=gb;
            bindLiveReplay(ctx,gb);
            return true;
        }
        if (body!=request.body || seed!=request.seed) pending=Schedule{};
        step=pending.advance(request.time,0);
        if (step.first<0) return false;
        if (step.write>=0) {
            Pair& dst=maps[step.write];
            if (!step.strip && !asvc_weather::evaluate(dst.params,data,sizeof(data),step.time,request.seed))
                return false;
            ctx->UpdateSubresource(constants.p,0,nullptr,&dst.params,0,0);
            ctx->PSSetConstantBuffers(1,1,&constants.p);
            ID3D11ShaderResourceView* inputs[]={atlas[0].p,atlas[1].p};
            ctx->PSSetShaderResources(8,2,inputs);
            int h=step.write==Schedule::preview ? 90 : 360;
            D3D11_VIEWPORT viewport={0,0,float(2*h),float(h),0,1};
            D3D11_RECT rect={0,90*step.strip,2*h,90*(step.strip+1)};
            ctx->RSSetViewports(1,&viewport);
            ctx->RSSetState(scissors.p);
            ctx->RSSetScissorRects(1,&rect);
            ID3D11RenderTargetView* out[]={dst.layers.write.p,dst.state.write.p};
            ctx->OMSetRenderTargets(2,out,nullptr);
            ctx->PSSetShader(generate.p,nullptr,0);
            ctx->Draw(3,0);
            ctx->OMSetRenderTargets(0,nullptr,nullptr);
            ctx->RSSetState(nullptr);
        }
        GeographyBuffer gb={};
        memcpy(gb.axes,request.axes,sizeof request.axes);
        gb.axes[0][3]=0.f;
        ctx->UpdateSubresource(geography.p,0,nullptr,&gb,0,0);
        ctx->PSSetConstantBuffers(2,1,&geography.p);
        Pair& a=maps[step.first];
        Pair& b=maps[step.second];
        ID3D11ShaderResourceView* pair[]={a.layers.read.p,a.state.read.p,b.layers.read.p,b.state.read.p};
        ctx->PSSetShaderResources(12,4,pair);
        ID3D11ShaderResourceView* none[]={nullptr,nullptr};
        ctx->PSSetShaderResources(18,2,none);
        ID3D11ShaderResourceView* none4[]={nullptr,nullptr,nullptr,nullptr};
        ctx->PSSetShaderResources(21,4,none4);
        return true;
    }
};
