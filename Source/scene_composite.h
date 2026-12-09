#pragma once
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include "shader_cache.h"
#include <cstdio>
#include <cstdint>
#include <cstring>
#include "smaa_embedded.h"
#include "../ThirdParty/smaa/Textures/AreaTex.h"
#include "../ThirdParty/smaa/Textures/SearchTex.h"

namespace owned {
// A clear rectangle in output (game) pixels mapped onto the smaller world
// target at a render scale below 100%, rounded outward.
inline D3D11_RECT scale_screen_rectangle(const D3D11_RECT& source, UINT from_width, UINT from_height,
                                         UINT to_width, UINT to_height) noexcept {
    const auto down = [](LONG value, UINT to, UINT from) {
        return static_cast<LONG>(static_cast<std::uint64_t>(value) * to / from);
    };
    const auto up = [](LONG value, UINT to, UINT from) {
        return static_cast<LONG>((static_cast<std::uint64_t>(value) * to + from - 1) / from);
    };
    return {down(source.left, to_width, from_width), down(source.top, to_height, from_height),
            up(source.right, to_width, from_width), up(source.bottom, to_height, from_height)};
}

// Renderer-owned world colour and SMAA 1x resources. Device resources survive
// resize; reset() releases them when the renderer releases its device.
// Caller saves/restores pipeline state and establishes the next pass's target.
// Below 100% render scale the world (width x height) is smaller than the
// output: SMAA/copy, sun rays and bloom resolve into a world-size LDR image,
// which upscale() filters to the output while copying the world depth into
// the output-size interface depth, before the first interface pass.
class SceneComposite {
    friend struct SceneCompositeSmokeAccess;
    template<class T> using Ptr = Microsoft::WRL::ComPtr<T>;
    Ptr<ID3D11Texture2D> color_, edges_, weights_, resolved_;
    Ptr<ID3D11RenderTargetView> color_rtv_, edges_rtv_, weights_rtv_, resolved_rtv_;
    Ptr<ID3D11ShaderResourceView> color_srv_, edges_srv_, weights_srv_, resolved_srv_, area_, search_;
    Ptr<ID3D11VertexShader> vs_;
    Ptr<ID3D11PixelShader> edge_ps_, weight_ps_, blend_ps_, copy_ps_, upscale_ps_, upscale_depth_ps_;
    Ptr<ID3D11PixelShader> motion_ps_, present_ps_, present_depth_ps_, stretch_ps_, fade_ps_;
    // Temporal upscaler (DLSS or FSR) only: render-size camera motion (RG16F,
    // render pixels, current -> previous) and the output-size upscaled image
    // the upscaler writes (the DLSS host or FSR through the UAV).
    Ptr<ID3D11Texture2D> motion_, dlss_output_;
    Ptr<ID3D11RenderTargetView> motion_rtv_;
    Ptr<ID3D11ShaderResourceView> motion_srv_, dlss_output_srv_;
    Ptr<ID3D11UnorderedAccessView> dlss_output_uav_;
    // DLSS only: object motion written by the world pass (posed records) and
    // the depth it was written at; the camera pass takes it where that depth
    // is still the world depth.
    Ptr<ID3D11Texture2D> object_motion_, object_depth_;
    Ptr<ID3D11RenderTargetView> object_motion_rtv_, object_depth_rtv_;
    Ptr<ID3D11ShaderResourceView> object_motion_srv_, object_depth_srv_;
    Ptr<ID3D11Buffer> metrics_, motion_constants_;
    Ptr<ID3D11SamplerState> linear_, point_;
    Ptr<ID3D11DepthStencilState> depth_copy_;
    UINT width_ = 0, height_ = 0, output_width_ = 0, output_height_ = 0;
public:
    ID3D11RenderTargetView* target() const { return color_rtv_.Get(); }
    ID3D11Texture2D* color() const { return color_.Get(); }
    ID3D11ShaderResourceView* color_view() const { return color_srv_.Get(); }
    // SMAA's lookup textures (memory_status residency summary).
    ID3D11ShaderResourceView* smaa_area_view() const { return area_.Get(); }
    ID3D11ShaderResourceView* smaa_search_view() const { return search_.Get(); }
    std::uint64_t storage_bytes() const { return color_?std::uint64_t(width_)*height_*(resolved_?14u:10u)+AREATEX_SIZE+SEARCHTEX_SIZE+
        (motion_?std::uint64_t(width_)*height_*12u+std::uint64_t(output_width_)*output_height_*4u:0u):0; }
    // The object motion targets (motion, depth), bound by the world pass.
    ID3D11RenderTargetView* object_motion_target() const { return object_motion_rtv_.Get(); }
    ID3D11RenderTargetView* object_depth_target() const { return object_depth_rtv_.Get(); }
    // Start of a world frame: no object motion anywhere.
    void clear_object_motion(ID3D11DeviceContext* context) const {
        const float zero[4]{}, far_away[4]{2.f, 2.f, 2.f, 2.f};
        if(object_motion_rtv_)context->ClearRenderTargetView(object_motion_rtv_.Get(),zero);
        if(object_depth_rtv_)context->ClearRenderTargetView(object_depth_rtv_.Get(),far_away);
    }
    bool scaled() const { return resolved_ != nullptr; }
    bool dlss() const { return dlss_output_ != nullptr; }
    ID3D11Texture2D* resolved() const { return resolved_.Get(); }
    ID3D11Texture2D* motion() const { return motion_.Get(); }
    ID3D11Texture2D* dlss_output() const { return dlss_output_.Get(); }
    ID3D11ShaderResourceView* resolved_view() const { return resolved_srv_.Get(); }
    ID3D11ShaderResourceView* motion_view() const { return motion_srv_.Get(); }
    ID3D11UnorderedAccessView* dlss_output_view() const { return dlss_output_uav_.Get(); }
    // Where SMAA/copy, sun rays and bloom write: the output itself at 100%.
    ID3D11RenderTargetView* resolve_target(ID3D11RenderTargetView* output) const {
        return resolved_ ? resolved_rtv_.Get() : output;
    }
    void reset() { *this = SceneComposite{}; }
    void reset_targets() {
        color_srv_.Reset(); edges_srv_.Reset(); weights_srv_.Reset(); resolved_srv_.Reset();
        color_rtv_.Reset(); edges_rtv_.Reset(); weights_rtv_.Reset(); resolved_rtv_.Reset();
        color_.Reset(); edges_.Reset(); weights_.Reset(); resolved_.Reset(); metrics_.Reset();
        motion_rtv_.Reset(); motion_srv_.Reset(); dlss_output_srv_.Reset(); dlss_output_uav_.Reset();
        motion_.Reset(); dlss_output_.Reset();
        object_motion_rtv_.Reset(); object_depth_rtv_.Reset(); object_motion_srv_.Reset(); object_depth_srv_.Reset();
        object_motion_.Reset(); object_depth_.Reset();
        width_ = height_ = output_width_ = output_height_ = 0;
    }
    // width x height is the world render size; the output (swap chain) size
    // defaults to it. A smaller world adds the resolved image and upscale().
    // dlss: the resolved image always exists (DLAA renders at output size),
    // plus the motion target and the host's output image.
    HRESULT create(ID3D11Device* device, UINT width, UINT height, UINT output_width = 0, UINT output_height = 0,
                   bool dlss = false) {
        reset_targets();
        if (!point_) {
            const HRESULT hr = create_device_resources(device);
            if (FAILED(hr)) { reset(); return hr; }
        }
        width_ = width; height_ = height;
        output_width_ = output_width ? output_width : width;
        output_height_ = output_height ? output_height : height;
        auto target = [&](DXGI_FORMAT format, Ptr<ID3D11Texture2D>& texture,
                          Ptr<ID3D11RenderTargetView>& rtv, Ptr<ID3D11ShaderResourceView>& srv) {
            D3D11_TEXTURE2D_DESC d{}; d.Width=width; d.Height=height;
            d.MipLevels=d.ArraySize=d.SampleDesc.Count=1; d.Format=format;
            d.BindFlags=D3D11_BIND_RENDER_TARGET|D3D11_BIND_SHADER_RESOURCE;
            HRESULT hr=device->CreateTexture2D(&d,nullptr,&texture);
            if(SUCCEEDED(hr))hr=device->CreateRenderTargetView(texture.Get(),nullptr,&rtv);
            if(SUCCEEDED(hr))hr=device->CreateShaderResourceView(texture.Get(),nullptr,&srv);
            return hr;
        };
        HRESULT hr=target(DXGI_FORMAT_R11G11B10_FLOAT,color_,color_rtv_,color_srv_);
        if(FAILED(hr))return hr;
        if(FAILED(hr=target(DXGI_FORMAT_R8G8_UNORM,edges_,edges_rtv_,edges_srv_)))return hr;
        if(FAILED(hr=target(DXGI_FORMAT_R8G8B8A8_UNORM,weights_,weights_rtv_,weights_srv_)))return hr;
        if((dlss||output_width_!=width||output_height_!=height)&&
           FAILED(hr=target(DXGI_FORMAT_B8G8R8A8_UNORM,resolved_,resolved_rtv_,resolved_srv_)))return hr;
        if(dlss){
            if(FAILED(hr=target(DXGI_FORMAT_R16G16_FLOAT,motion_,motion_rtv_,motion_srv_)))return hr;
            if(FAILED(hr=target(DXGI_FORMAT_R16G16_FLOAT,object_motion_,object_motion_rtv_,object_motion_srv_)))return hr;
            if(FAILED(hr=target(DXGI_FORMAT_R32_FLOAT,object_depth_,object_depth_rtv_,object_depth_srv_)))return hr;
            // The host writes the upscaled image through an unordered-access view.
            D3D11_TEXTURE2D_DESC d{};d.Width=output_width_;d.Height=output_height_;
            d.MipLevels=d.ArraySize=d.SampleDesc.Count=1;d.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
            d.BindFlags=D3D11_BIND_UNORDERED_ACCESS|D3D11_BIND_SHADER_RESOURCE;
            if(FAILED(hr=device->CreateTexture2D(&d,nullptr,&dlss_output_)))return hr;
            if(FAILED(hr=device->CreateShaderResourceView(dlss_output_.Get(),nullptr,&dlss_output_srv_)))return hr;
            if(FAILED(hr=device->CreateUnorderedAccessView(dlss_output_.Get(),nullptr,&dlss_output_uav_)))return hr;
            D3D11_BUFFER_DESC m{};m.ByteWidth=sizeof(float)*48;m.Usage=D3D11_USAGE_DYNAMIC;
            m.BindFlags=D3D11_BIND_CONSTANT_BUFFER;m.CPUAccessFlags=D3D11_CPU_ACCESS_WRITE;
            if(!motion_constants_&&FAILED(hr=device->CreateBuffer(&m,nullptr,&motion_constants_)))return hr;
        }
        const float values[]={1.f/width,1.f/height,float(width),float(height)};
        D3D11_BUFFER_DESC b{};b.ByteWidth=16;b.Usage=D3D11_USAGE_IMMUTABLE;b.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
        D3D11_SUBRESOURCE_DATA data{values,0,0};return device->CreateBuffer(&b,&data,&metrics_);
    }
private:
    // The SMAA source (empty when the library's sampler declarations are not found).
    static std::string build_shader_source() {
        std::string library=smaa_shader_library();
        // Explicit slots replace effect-framework sampler declarations only.
        const auto replace=[&](const char* name,const char* declaration) {
            const auto start=library.find(name);const auto end=library.find("};",start);
            if(start==std::string::npos||end==std::string::npos)return false;
            library.replace(start,end+2-start,declaration);return true;
        };
        if(!replace("SamplerState LinearSampler", "SamplerState LinearSampler : register(s0);" )||
           !replace("SamplerState PointSampler", "SamplerState PointSampler : register(s1);"))return std::string();
        return std::string(
            "#define SMAA_HLSL_4_1 1\n#define SMAA_PRESET_HIGH 1\n"
            "cbuffer Metrics : register(b0) { float4 metrics; };\n#define SMAA_RT_METRICS metrics\n")+library+R"(
Texture2D input0 : register(t0);
Texture2D input1 : register(t1);
Texture2D input2 : register(t2);
struct FullVertex { float4 position : SV_Position; float2 uv : TEXCOORD0; };
FullVertex sceneVS(uint id : SV_VertexID) {
    FullVertex o; o.uv=float2((id<<1)&2,id&2);
    o.position=float4(o.uv*float2(2,-2)+float2(-1,1),0,1);return o;
}
float2 edgePS(FullVertex i) : SV_Target {
    float4 offsets[3]; SMAAEdgeDetectionVS(i.uv,offsets);
    return SMAALumaEdgeDetectionPS(i.uv,offsets,input0);
}
float4 weightPS(FullVertex i) : SV_Target {
    float2 pixel;float4 offsets[3];SMAABlendingWeightCalculationVS(i.uv,pixel,offsets);
    return SMAABlendingWeightCalculationPS(i.uv,pixel,offsets,input0,input1,input2,0);
}
float4 blendPS(FullVertex i) : SV_Target {
    float4 offset;SMAANeighborhoodBlendingVS(i.uv,offset);
    return float4(saturate(SMAANeighborhoodBlendingPS(i.uv,offset,input0,input1).rgb),1);
}
float4 copyPS(FullVertex i) : SV_Target {
    return float4(saturate(input0.Load(int3(i.position.xy,0)).rgb),1);
}
// Render-scale upscale of the resolved world image (metrics: its size).
// Catmull-Rom from nine bilinear taps: a sharp bicubic whose negative lobes
// keep the edge contrast a plain bilinear stretch loses.
float3 catmullRom(float2 uv) {
    float2 position = uv * metrics.zw;
    float2 center = floor(position - .5) + .5;
    float2 f = position - center;
    float2 w0 = f * (-.5 + f * (1 - .5 * f));
    float2 w1 = 1 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (.5 + f * (2 - 1.5 * f));
    float2 w3 = f * f * (-.5 + .5 * f);
    float2 w12 = w1 + w2;
    float2 t0 = (center - 1) * metrics.xy, t3 = (center + 2) * metrics.xy;
    float2 t12 = (center + w2 / w12) * metrics.xy;
    float3 c = 0;
    c += input0.SampleLevel(LinearSampler, float2(t0.x, t0.y), 0).rgb * (w0.x * w0.y);
    c += input0.SampleLevel(LinearSampler, float2(t12.x, t0.y), 0).rgb * (w12.x * w0.y);
    c += input0.SampleLevel(LinearSampler, float2(t3.x, t0.y), 0).rgb * (w3.x * w0.y);
    c += input0.SampleLevel(LinearSampler, float2(t0.x, t12.y), 0).rgb * (w0.x * w12.y);
    c += input0.SampleLevel(LinearSampler, float2(t12.x, t12.y), 0).rgb * (w12.x * w12.y);
    c += input0.SampleLevel(LinearSampler, float2(t3.x, t12.y), 0).rgb * (w3.x * w12.y);
    c += input0.SampleLevel(LinearSampler, float2(t0.x, t3.y), 0).rgb * (w0.x * w3.y);
    c += input0.SampleLevel(LinearSampler, float2(t12.x, t3.y), 0).rgb * (w12.x * w3.y);
    c += input0.SampleLevel(LinearSampler, float2(t3.x, t3.y), 0).rgb * (w3.x * w3.y);
    return saturate(c);
}
float4 upscalePS(FullVertex i) : SV_Target { return float4(catmullRom(i.uv), 1); }
// The same, also giving interface passes the world depth (nearest world
// texel). Their stencil starts cleared.
Texture2D<float> worldDepth : register(t3);
struct UpscaleOutput { float4 color : SV_Target; float depth : SV_Depth; };
UpscaleOutput upscaleDepthPS(FullVertex i) {
    UpscaleOutput o; o.color = float4(catmullRom(i.uv), 1);
    int2 texel = min(int2(i.uv * metrics.zw), int2(metrics.zw) - 1);
    o.depth = worldDepth.Load(int3(texel, 0)); return o;
}
// DLSS camera motion (render size): from the jittered world depth and the
// unjittered current inverse and previous view-projection, the motion in
// render pixels from this frame's unjittered position to the previous one.
cbuffer CameraMotion : register(b1) {
    row_major float4x4 motionClipToWorld; row_major float4x4 motionPreviousWorldToClip;
    float4 motionJitter; // xy: this frame's viewport jitter (pixels), zw: render size
};
Texture2D<float2> objectMotion : register(t1);
Texture2D<float> objectDepth : register(t2);
float2 cameraMotionPS(FullVertex i) : SV_Target {
    float2 size = motionJitter.zw;
    float2 pixel = i.position.xy - motionJitter.xy;
    float depth = worldDepth.Load(int3(i.position.xy, 0));
    // A posed record wrote its own motion here and is still the visible
    // surface (its depth survived; D24 rounding is far below the tolerance).
    // Depth -1: fur strands (renderer_fur.cpp), which write no world depth,
    // cover the pixel with their own motion.
    const float written = objectDepth.Load(int3(i.position.xy, 0));
    if (written < 0 || abs(written - depth) <= 1e-6) return objectMotion.Load(int3(i.position.xy, 0));
    float2 uv = pixel / size;
    float4 world = mul(motionClipToWorld, float4(uv.x * 2 - 1, 1 - uv.y * 2, depth, 1));
    float4 previous = mul(motionPreviousWorldToClip, float4(world.xyz / world.w, 1));
    if (previous.w <= 1e-6) return 0;
    float2 previousPixel = float2(previous.x / previous.w * .5 + .5, .5 - previous.y / previous.w * .5) * size;
    return previousPixel - pixel;
}
// Frame generation's depth (render size): the world depth plane as R32_FLOAT.
// DLSS-FG reads the D24S8 world depth as a constant far depth (its input
// view shows it all white, its camera vectors lose all parallax); a
// single-channel float copy it reads.
float fgDepthPS(FullVertex i) : SV_Target { return worldDepth.Load(int3(i.position.xy, 0)); }
// The host's upscaled image (output size) to the output, and with depth the
// world depth (nearest world texel) to the interface depth.
float4 dlssPresentPS(FullVertex i) : SV_Target { return float4(input0.Load(int3(i.position.xy, 0)).rgb, 1); }
// DLSS bias-current-colour mask (D3D12): the world colour as the transparent
// effects started (t0) against the finished one (t1), the FSR reactive mask
// rule (tonemapped, largest channel; under .2 none, else .9).
float reactivePS(FullVertex i) : SV_Target {
    int3 p = int3(i.position.xy, 0);
    float3 a = input0.Load(p).rgb, b = input1.Load(p).rgb;
    a /= 1 + max(a.r, max(a.g, a.b)); b /= 1 + max(b.r, max(b.g, b.b));
    float3 d = abs(b - a);
    return max(d.r, max(d.g, d.b)) < .2 ? 0 : .9;
}
UpscaleOutput dlssPresentDepthPS(FullVertex i) {
    UpscaleOutput o; o.color = float4(input0.Load(int3(i.position.xy, 0)).rgb, 1);
    int2 texel = min(int2(i.uv * metrics.zw), int2(metrics.zw) - 1);
    o.depth = worldDepth.Load(int3(texel, 0)); return o;
}
// A scaled copy (the game's stretched Blt of part of the screen into another
// surface): the whole source at the viewport, nearest texel as the CPU copy.
float4 stretchPS(FullVertex i) : SV_Target { return input0.SampleLevel(PointSampler, i.uv, 0); }
// The game's modal backdrop fade (the interface surface fade, 32-bit X8R8G8B8 branch)
// on the captured screen: grey = (B + 4G + 2R) >> 4 on the 8-bit channels.
float4 fadePS(FullVertex i) : SV_Target {
    uint3 c = uint3(round(saturate(input0.Load(int3(i.position.xy, 0)).rgb) * 255));
    return float4(((c.b + 4 * c.g + 2 * c.r) >> 4).xxx / 255.0, 1);
}
)";
    }
public:
    // sceneVS, then the edge, weight, blend, copy and the two upscale passes;
    // none when the source is unavailable.
    static void shader_programs(std::vector<ShaderProgram>& out) {
        static const std::string source=build_shader_source();
        if(source.empty())return;
        out.push_back({source,"SMAA",nullptr,"sceneVS","vs_4_1",D3DCOMPILE_OPTIMIZATION_LEVEL3});
        for(const char* entry:{"edgePS","weightPS","blendPS","copyPS","upscalePS","upscaleDepthPS",
                               "cameraMotionPS","dlssPresentPS","dlssPresentDepthPS","reactivePS","stretchPS","fadePS","fgDepthPS"})
            out.push_back({source,"SMAA",nullptr,entry,"ps_4_1",D3DCOMPILE_OPTIMIZATION_LEVEL3});
    }
private:
    HRESULT create_device_resources(ID3D11Device* device) {
        HRESULT hr;
        auto lookup = [&](UINT w,UINT h,UINT pitch,DXGI_FORMAT format,const void* bytes,
                          Ptr<ID3D11ShaderResourceView>& srv) {
            D3D11_TEXTURE2D_DESC d{};d.Width=w;d.Height=h;d.Format=format;
            d.MipLevels=d.ArraySize=d.SampleDesc.Count=1;d.Usage=D3D11_USAGE_IMMUTABLE;
            d.BindFlags=D3D11_BIND_SHADER_RESOURCE;D3D11_SUBRESOURCE_DATA data{bytes,pitch,0};
            Ptr<ID3D11Texture2D> texture;HRESULT result=device->CreateTexture2D(&d,&data,&texture);
            return FAILED(result)?result:device->CreateShaderResourceView(texture.Get(),nullptr,&srv);
        };
        if(FAILED(hr=lookup(AREATEX_WIDTH,AREATEX_HEIGHT,AREATEX_PITCH,DXGI_FORMAT_R8G8_UNORM,areaTexBytes,area_)))return hr;
        if(FAILED(hr=lookup(SEARCHTEX_WIDTH,SEARCHTEX_HEIGHT,SEARCHTEX_PITCH,DXGI_FORMAT_R8_UNORM,searchTexBytes,search_)))return hr;
        std::vector<ShaderProgram> programs;
        shader_programs(programs);
        if(programs.empty())return E_FAIL;
        auto compile=[&](const ShaderProgram& program,Ptr<ID3DBlob>& code) {
            Ptr<ID3DBlob> error;HRESULT result=compile_shader(program,&code,&error);
            if(FAILED(result)&&error)OutputDebugStringA(static_cast<const char*>(error->GetBufferPointer()));
            return result;
        };
        Ptr<ID3DBlob> code;
        if(FAILED(hr=compile(programs[0],code)))return hr;
        if(FAILED(hr=create_shader(device,code->GetBufferPointer(),code->GetBufferSize(),nullptr,&vs_)))return hr;
        Ptr<ID3D11PixelShader>* shaders[]={&edge_ps_,&weight_ps_,&blend_ps_,&copy_ps_,&upscale_ps_,&upscale_depth_ps_,
                                           &motion_ps_,&present_ps_,&present_depth_ps_};
        for(unsigned i=0;i<9;++i){code.Reset();if(FAILED(hr=compile(programs[1+i],code)))return hr;
            if(FAILED(hr=create_shader(device,code->GetBufferPointer(),code->GetBufferSize(),nullptr,shaders[i]->GetAddressOf())))return hr;}
        // programs[10] is reactivePS (D3D12 only); [11] stretchPS; [12] fadePS; [13] fgDepthPS (D3D12 only).
        code.Reset();if(FAILED(hr=compile(programs[11],code)))return hr;
        if(FAILED(hr=create_shader(device,code->GetBufferPointer(),code->GetBufferSize(),nullptr,stretch_ps_.GetAddressOf())))return hr;
        code.Reset();if(FAILED(hr=compile(programs[12],code)))return hr;
        if(FAILED(hr=create_shader(device,code->GetBufferPointer(),code->GetBufferSize(),nullptr,fade_ps_.GetAddressOf())))return hr;
        D3D11_SAMPLER_DESC s{};s.AddressU=s.AddressV=s.AddressW=D3D11_TEXTURE_ADDRESS_CLAMP;
        s.MaxLOD=0;s.Filter=D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        if(FAILED(hr=device->CreateSamplerState(&s,&linear_)))return hr;
        D3D11_DEPTH_STENCIL_DESC depth{};depth.DepthEnable=TRUE;depth.DepthWriteMask=D3D11_DEPTH_WRITE_MASK_ALL;
        depth.DepthFunc=D3D11_COMPARISON_ALWAYS;
        if(FAILED(hr=device->CreateDepthStencilState(&depth,&depth_copy_)))return hr;
        s.Filter=D3D11_FILTER_MIN_MAG_MIP_POINT;return device->CreateSamplerState(&s,&point_);
    }
public:
    void render(ID3D11DeviceContext* context,ID3D11RenderTargetView* output,bool smaa) const {
        ID3D11ShaderResourceView* empty[3]{};
        context->OMSetRenderTargets(0,nullptr,nullptr);
        context->IASetInputLayout(nullptr);context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->VSSetShader(vs_.Get(),nullptr,0);context->GSSetShader(nullptr,nullptr,0);
        context->HSSetShader(nullptr,nullptr,0);context->DSSetShader(nullptr,nullptr,0);
        context->RSSetState(nullptr);D3D11_VIEWPORT viewport{0,0,float(width_),float(height_),0,1};
        context->RSSetViewports(1,&viewport);context->OMSetDepthStencilState(nullptr,0);
        context->OMSetBlendState(nullptr,nullptr,~0u);context->PSSetConstantBuffers(0,1,metrics_.GetAddressOf());
        ID3D11SamplerState* samplers[]={linear_.Get(),point_.Get()};context->PSSetSamplers(0,2,samplers);
        auto pass=[&](ID3D11RenderTargetView* target,ID3D11PixelShader* pixel,
                      ID3D11ShaderResourceView* a,ID3D11ShaderResourceView* b,ID3D11ShaderResourceView* c) {
            context->PSSetShaderResources(0,3,empty);context->OMSetRenderTargets(1,&target,nullptr);
            ID3D11ShaderResourceView* views[]={a,b,c};context->PSSetShaderResources(0,3,views);
            context->PSSetShader(pixel,nullptr,0);context->Draw(3,0);
        };
        if(smaa){const float zero[4]{};context->ClearRenderTargetView(edges_rtv_.Get(),zero);
            pass(edges_rtv_.Get(),edge_ps_.Get(),color_srv_.Get(),nullptr,nullptr);
            pass(weights_rtv_.Get(),weight_ps_.Get(),edges_srv_.Get(),area_.Get(),search_.Get());}
        pass(output,smaa?blend_ps_.Get():copy_ps_.Get(),color_srv_.Get(),smaa?weights_srv_.Get():nullptr,nullptr);
        context->PSSetShaderResources(0,3,empty);
    }
    // Scaled only: the resolved world image to the output, and the world
    // depth to the interface depth when both are given. One full-screen draw.
    void upscale(ID3D11DeviceContext* context,ID3D11RenderTargetView* output,
                 ID3D11ShaderResourceView* world_depth,ID3D11DepthStencilView* interface_depth) const {
        if(!resolved_)return;
        const bool depth=world_depth&&interface_depth;
        ID3D11ShaderResourceView* empty[4]{};
        context->PSSetShaderResources(0,4,empty);
        context->OMSetRenderTargets(1,&output,depth?interface_depth:nullptr);
        if(depth)context->ClearDepthStencilView(interface_depth,D3D11_CLEAR_STENCIL,1.f,0);
        context->IASetInputLayout(nullptr);context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->VSSetShader(vs_.Get(),nullptr,0);context->GSSetShader(nullptr,nullptr,0);
        context->HSSetShader(nullptr,nullptr,0);context->DSSetShader(nullptr,nullptr,0);
        context->RSSetState(nullptr);D3D11_VIEWPORT viewport{0,0,float(output_width_),float(output_height_),0,1};
        context->RSSetViewports(1,&viewport);context->OMSetDepthStencilState(depth?depth_copy_.Get():nullptr,0);
        context->OMSetBlendState(nullptr,nullptr,~0u);context->PSSetConstantBuffers(0,1,metrics_.GetAddressOf());
        ID3D11SamplerState* samplers[]={linear_.Get(),point_.Get()};context->PSSetSamplers(0,2,samplers);
        ID3D11ShaderResourceView* views[4]={resolved_srv_.Get(),nullptr,nullptr,depth?world_depth:nullptr};
        context->PSSetShaderResources(0,4,views);
        context->PSSetShader(depth?upscale_depth_ps_.Get():upscale_ps_.Get(),nullptr,0);context->Draw(3,0);
        context->PSSetShaderResources(0,4,empty);
    }
    // The whole of source into viewport of target, nearest texel (stretchPS).
    // False when the shaders are not created yet.
    bool stretch(ID3D11DeviceContext* context,ID3D11RenderTargetView* target,ID3D11ShaderResourceView* source,
                 const D3D11_VIEWPORT& viewport) const {
        if(!vs_||!stretch_ps_||!point_)return false;
        ID3D11ShaderResourceView* empty[1]{};
        context->PSSetShaderResources(0,1,empty);
        context->OMSetRenderTargets(1,&target,nullptr);
        context->IASetInputLayout(nullptr);context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->VSSetShader(vs_.Get(),nullptr,0);context->GSSetShader(nullptr,nullptr,0);
        context->HSSetShader(nullptr,nullptr,0);context->DSSetShader(nullptr,nullptr,0);
        context->RSSetState(nullptr);context->RSSetViewports(1,&viewport);context->OMSetDepthStencilState(nullptr,0);
        context->OMSetBlendState(nullptr,nullptr,~0u);
        ID3D11SamplerState* samplers[]={linear_.Get(),point_.Get()};context->PSSetSamplers(0,2,samplers);
        context->PSSetShaderResources(0,1,&source);
        context->PSSetShader(stretch_ps_.Get(),nullptr,0);context->Draw(3,0);
        context->PSSetShaderResources(0,1,empty);
        return true;
    }
    // The modal backdrop fade (fadePS): source texel for texel into target, both
    // width x height. False when the shaders are not created yet.
    bool fade(ID3D11DeviceContext* context,ID3D11RenderTargetView* target,ID3D11ShaderResourceView* source,
              UINT width,UINT height) const {
        if(!vs_||!fade_ps_)return false;
        ID3D11ShaderResourceView* empty[1]{};
        context->PSSetShaderResources(0,1,empty);
        context->OMSetRenderTargets(1,&target,nullptr);
        bind_full_screen(context,width,height,nullptr);
        context->OMSetBlendState(nullptr,nullptr,~0u);
        context->PSSetShaderResources(0,1,&source);
        context->PSSetShader(fade_ps_.Get(),nullptr,0);context->Draw(3,0);
        context->PSSetShaderResources(0,1,empty);
        return true;
    }
private:
    void bind_full_screen(ID3D11DeviceContext* context,UINT width,UINT height,ID3D11DepthStencilState* depth) const {
        context->IASetInputLayout(nullptr);context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->VSSetShader(vs_.Get(),nullptr,0);context->GSSetShader(nullptr,nullptr,0);
        context->HSSetShader(nullptr,nullptr,0);context->DSSetShader(nullptr,nullptr,0);
        context->RSSetState(nullptr);D3D11_VIEWPORT viewport{0,0,float(width),float(height),0,1};
        context->RSSetViewports(1,&viewport);context->OMSetDepthStencilState(depth,0);
        context->OMSetBlendState(nullptr,nullptr,~0u);context->PSSetConstantBuffers(0,1,metrics_.GetAddressOf());
    }
public:
    // DLSS only: the camera motion of every world pixel into motion().
    // clip_to_world: inverse of this frame's unjittered world_to_clip;
    // previous: last frame's unjittered world_to_clip (row_major, mul(M, v)).
    bool camera_motion(ID3D11DeviceContext* context,ID3D11ShaderResourceView* world_depth,const float clip_to_world[16],
                       const float previous[16],float jitter_x,float jitter_y) const {
        if(!motion_rtv_||!motion_constants_||!world_depth)return false;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if(FAILED(context->Map(motion_constants_.Get(),0,D3D11_MAP_WRITE_DISCARD,0,&mapped)))return false;
        float* values=static_cast<float*>(mapped.pData);
        std::memcpy(values,clip_to_world,64);std::memcpy(values+16,previous,64);
        values[32]=jitter_x;values[33]=jitter_y;values[34]=float(width_);values[35]=float(height_);
        context->Unmap(motion_constants_.Get(),0);
        ID3D11ShaderResourceView* empty[4]{};context->PSSetShaderResources(0,4,empty);
        context->OMSetRenderTargets(1,motion_rtv_.GetAddressOf(),nullptr);
        bind_full_screen(context,width_,height_,nullptr);
        context->PSSetConstantBuffers(1,1,motion_constants_.GetAddressOf());
        ID3D11ShaderResourceView* views[4]={nullptr,object_motion_srv_.Get(),object_depth_srv_.Get(),world_depth};context->PSSetShaderResources(0,4,views);
        context->PSSetShader(motion_ps_.Get(),nullptr,0);context->Draw(3,0);
        context->PSSetShaderResources(0,4,empty);
        ID3D11Buffer* none=nullptr;context->PSSetConstantBuffers(1,1,&none);
        return true;
    }
    void clear_motion(ID3D11DeviceContext* context) const {
        const float zero[4]{};if(motion_rtv_)context->ClearRenderTargetView(motion_rtv_.Get(),zero);
    }
    // DLSS only: the host's upscaled image to the output, and the world depth
    // to the interface depth when both are given (they differ below DLAA).
    void dlss_present(ID3D11DeviceContext* context,ID3D11RenderTargetView* output,
                      ID3D11ShaderResourceView* world_depth,ID3D11DepthStencilView* interface_depth) const {
        if(!dlss_output_srv_)return;
        const bool depth=world_depth&&interface_depth;
        ID3D11ShaderResourceView* empty[4]{};context->PSSetShaderResources(0,4,empty);
        context->OMSetRenderTargets(1,&output,depth?interface_depth:nullptr);
        if(depth)context->ClearDepthStencilView(interface_depth,D3D11_CLEAR_STENCIL,1.f,0);
        bind_full_screen(context,output_width_,output_height_,depth?depth_copy_.Get():nullptr);
        ID3D11ShaderResourceView* views[4]={dlss_output_srv_.Get(),nullptr,nullptr,depth?world_depth:nullptr};
        context->PSSetShaderResources(0,4,views);
        context->PSSetShader(depth?present_depth_ps_.Get():present_ps_.Get(),nullptr,0);context->Draw(3,0);
        context->PSSetShaderResources(0,4,empty);
    }
};
}
