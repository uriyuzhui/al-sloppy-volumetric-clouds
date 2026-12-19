// D3D11 resources owned by Renderer. No Unity calls or GPU readbacks.
#pragma once
#include "weather.h"

struct EarthRequest {
    double time;
    uint64_t seed;
    int body;
    float axes[3][4]; // directions of 0 E, north, 90 E in the moving frame
};

struct EarthProvider {
    using Schedule=asvc_weather::Schedule;
    struct Pair {
        Target layers, state;
        asvc_weather::Frame params;
    } maps[4];
    Ref<ID3D11ShaderResourceView> atlas[2];
    Ref<ID3D11Buffer> constants, geography;
    Ref<ID3D11RasterizerState> scissors;
    Ref<ID3D11PixelShader> generate;
    Target detail;
    bool detailReady=false;
    uint8_t data[asvc_weather::atlasBytes];
    Schedule schedule;
    uint64_t seed=0;
    int body=0;

    bool init(ID3D11Device* device,const void* bytes,int size) {
        if (!bytes || size!=sizeof(data)) return false;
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
        D3D11_BUFFER_DESC cb={};
        cb.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
        cb.ByteWidth=sizeof(asvc_weather::Frame);
        CHECK(device->CreateBuffer(&cb,nullptr,&constants.p));
        cb.ByteWidth=sizeof(EarthRequest::axes);
        CHECK(device->CreateBuffer(&cb,nullptr,&geography.p));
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
        ctx->UpdateSubresource(geography.p,0,nullptr,request.axes,0,0);
        ctx->PSSetConstantBuffers(2,1,&geography.p);
        Pair& a=maps[step.first];
        Pair& b=maps[step.second];
        ID3D11ShaderResourceView* pair[]={a.layers.read.p,a.state.read.p,b.layers.read.p,b.state.read.p};
        ctx->PSSetShaderResources(12,4,pair);
        return true;
    }
};
