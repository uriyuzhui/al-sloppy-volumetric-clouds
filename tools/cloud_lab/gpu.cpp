#include <d3d11.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <string.h>
#include "../../native/bluenoise.h"

// One device for the lifetime of the viewer. Reuse both textures between edits.
static ID3D11Device *device;
static ID3D11DeviceContext *ctx;
static ID3D11Texture2D *target, *readback;
static UINT width, height;
static char error[8192];

#define TRY(call) do { HRESULT hr=(call); if(FAILED(hr)) { \
    snprintf(error,sizeof(error),"%s failed (%08lx)",#call,hr); return error; } } while(0)

extern "C" __declspec(dllexport) const char* Init(const char* src, int size, const void* noise, int software) {
    D3D_FEATURE_LEVEL level=D3D_FEATURE_LEVEL_11_0;
    auto create=[&](D3D_DRIVER_TYPE driver) {
        return D3D11CreateDevice(nullptr,driver,nullptr,0,&level,1,D3D11_SDK_VERSION,&device,nullptr,&ctx);
    };
    if(software || FAILED(create(D3D_DRIVER_TYPE_HARDWARE))) TRY(create(D3D_DRIVER_TYPE_WARP));
    ID3DBlob *code=nullptr, *log=nullptr;
    HRESULT status=D3DCompile(src,size,"density.hlsl",nullptr,nullptr,"render","cs_5_0",
                              D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&code,&log);
    if(FAILED(status) && log) return (const char*)log->GetBufferPointer();
    TRY(status);
    if(log) log->Release();
    ID3D11ComputeShader *shader;
    TRY(device->CreateComputeShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,&shader));
    ctx->CSSetShader(shader,nullptr,0);
    shader->Release();
    code->Release();
    D3D11_TEXTURE3D_DESC desc={128,128,128,1,DXGI_FORMAT_R8G8B8A8_UNORM,
                               D3D11_USAGE_IMMUTABLE,D3D11_BIND_SHADER_RESOURCE};
    D3D11_SUBRESOURCE_DATA data={noise,512,65536};
    ID3D11Texture3D *volume;
    TRY(device->CreateTexture3D(&desc,&data,&volume));
    ID3D11ShaderResourceView *view;
    TRY(device->CreateShaderResourceView(volume,nullptr,&view));
    ctx->CSSetShaderResources(0,1,&view);
    view->Release();
    volume->Release();
    // Match the flight shader's t20 blue-noise lookup at temporal frame zero.
    D3D11_TEXTURE2D_DESC bn={64,64,1,1,DXGI_FORMAT_R8G8_UNORM,{1,0},
                             D3D11_USAGE_IMMUTABLE,D3D11_BIND_SHADER_RESOURCE};
    D3D11_SUBRESOURCE_DATA bnData={blueNoise64,64*2,0};
    ID3D11Texture2D *tile;
    TRY(device->CreateTexture2D(&bn,&bnData,&tile));
    TRY(device->CreateShaderResourceView(tile,nullptr,&view));
    ctx->CSSetShaderResources(20,1,&view);
    view->Release();
    tile->Release();
    D3D11_SAMPLER_DESC sample={D3D11_FILTER_MIN_MAG_MIP_LINEAR,D3D11_TEXTURE_ADDRESS_WRAP,
        D3D11_TEXTURE_ADDRESS_WRAP,D3D11_TEXTURE_ADDRESS_WRAP,0,1,D3D11_COMPARISON_NEVER};
    ID3D11SamplerState *sampler;
    TRY(device->CreateSamplerState(&sample,&sampler));
    ctx->CSSetSamplers(0,1,&sampler);
    sampler->Release();
    return nullptr;
}

extern "C" __declspec(dllexport) const char* Draw(UINT w, UINT h, const float* params, unsigned char* pixels) {
    if(w!=width || h!=height) {
        width=height=0;
        if(target) { target->Release(); target=nullptr; }
        if(readback) { readback->Release(); readback=nullptr; }
        D3D11_TEXTURE2D_DESC desc={w,h,1,1,DXGI_FORMAT_R8G8B8A8_UNORM,{1,0},
                                   D3D11_USAGE_DEFAULT,D3D11_BIND_UNORDERED_ACCESS};
        TRY(device->CreateTexture2D(&desc,nullptr,&target));
        ID3D11UnorderedAccessView *view;
        TRY(device->CreateUnorderedAccessView(target,nullptr,&view));
        ctx->CSSetUnorderedAccessViews(0,1,&view,nullptr);
        view->Release();
        desc.Usage=D3D11_USAGE_STAGING;
        desc.BindFlags=0;
        desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
        TRY(device->CreateTexture2D(&desc,nullptr,&readback));
        width=w; height=h;
    }
    D3D11_BUFFER_DESC desc={128*4,D3D11_USAGE_IMMUTABLE,D3D11_BIND_CONSTANT_BUFFER};
    D3D11_SUBRESOURCE_DATA data={params};
    ID3D11Buffer *buffer;
    TRY(device->CreateBuffer(&desc,&data,&buffer));
    ctx->CSSetConstantBuffers(0,1,&buffer);
    buffer->Release();
    ctx->Dispatch((w+7)/8,(h+7)/8,1);
    ctx->CopyResource(readback,target);
    D3D11_MAPPED_SUBRESOURCE mapped;
    TRY(ctx->Map(readback,0,D3D11_MAP_READ,0,&mapped));
    for(UINT y=0;y<h;y++) memcpy(pixels+y*w*4,(char*)mapped.pData+y*mapped.RowPitch,w*4);
    ctx->Unmap(readback,0);
    return nullptr;
}
