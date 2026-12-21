// D3D11 resources owned by Renderer. No Unity calls or GPU readbacks.
#pragma once
#include "weather.h"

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
    float axes[3][4];    // [0].w=replayMode, [1].w=stormCount, [2].w=1/replayH
    float stormCore[8][4];
    float stormAxis[8][4];
};

struct EarthProvider {
    using Schedule=asvc_weather::Schedule;
    struct Pair {
        Target layers, state;
        asvc_weather::Frame params;
    } maps[4];
    Ref<ID3D11ShaderResourceView> atlas[2];
    Ref<ID3D11ShaderResourceView> replayMaps[4]; // layers, state, semantics, vertical
    Ref<ID3D11Buffer> constants, geography;
    Ref<ID3D11RasterizerState> scissors;
    Ref<ID3D11PixelShader> generate;
    Target detail;
    bool detailReady=false;
    bool replayMode=false;
    UINT replayW=0, replayH=0, stormCount=0;
    float stormCore[8][4]={};
    float stormAxis[8][4]={};
    uint8_t data[asvc_weather::atlasBytes];
    Schedule schedule;
    uint64_t seed=0;
    int body=0;

    static bool isReplay(const void* bytes,int size) {
        if (!bytes || size <= (int)sizeof(ReplayHeader)) return false;
        ReplayHeader h;
        memcpy(&h,bytes,sizeof h);
        if (memcmp(h.magic,"ASVR",4)!=0 || h.version!=1) return false;
        if (h.width<16 || h.height<8 || h.width>4096 || h.height>2048 || h.stormCount>8) return false;
        size_t expected=sizeof(ReplayHeader)+size_t(4)*h.width*h.height*4;
        return size_t(size)==expected;
    }

    bool init(ID3D11Device* device,const void* bytes,int size) {
        if (!bytes) return false;
        D3D11_BUFFER_DESC cb={};
        cb.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
        cb.ByteWidth=sizeof(GeographyBuffer);
        CHECK(device->CreateBuffer(&cb,nullptr,&geography.p));

        if (isReplay(bytes,size)) {
            ReplayHeader h;
            memcpy(&h,bytes,sizeof h);
            replayMode=true;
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

    // Pending is a copy. The caller publishes it after ExecuteCommandList.
    bool record(ID3D11DeviceContext* ctx,const EarthRequest& request,Schedule& pending,
                Schedule::Step& step) {
        if (replayMode) {
            step={};
            step.first=step.second=0;
            step.write=-1;
            step.blend=0.f;
            step.time=request.time;
            step.reset=(body!=request.body);
            GeographyBuffer gb={};
            memcpy(gb.axes,request.axes,sizeof request.axes);
            gb.axes[0][3]=1.f;
            gb.axes[1][3]=(float)stormCount;
            gb.axes[2][3]=1.f/(float)replayH;
            memcpy(gb.stormCore,stormCore,sizeof stormCore);
            memcpy(gb.stormAxis,stormAxis,sizeof stormAxis);
            ctx->UpdateSubresource(geography.p,0,nullptr,&gb,0,0);
            ctx->PSSetConstantBuffers(2,1,&geography.p);
            ID3D11ShaderResourceView* pair[]={
                replayMaps[0].p,replayMaps[1].p,replayMaps[0].p,replayMaps[1].p
            };
            ctx->PSSetShaderResources(12,4,pair);
            ID3D11ShaderResourceView* extra[]={replayMaps[2].p,replayMaps[3].p};
            ctx->PSSetShaderResources(18,2,extra);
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
        return true;
    }
};
