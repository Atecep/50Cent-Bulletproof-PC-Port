#pragma once
#include "smaa_hlsl.h"

#include <string>

namespace gpu {

inline constexpr const char* kSmaaVertexEntries[] = {"EdgeVS", "BlendVS", "NeighVS"};
inline constexpr const char* kSmaaPixelEntries[] = {"EdgePS", "BlendPS", "NeighPS"};

inline const std::string& SmaaShaderSource(bool fragment) {
    static constexpr const char* kPreamble = R"(
cbuffer B : register(b1) { float4 rtMetrics; };
#define SMAA_RT_METRICS rtMetrics
#define SMAA_PRESET_HIGH 1
#define SMAA_CUSTOM_SL 1
SamplerState LinearSampler : register(s0);
SamplerState PointSampler : register(s1);
Texture2D tex0 : register(t0);
Texture2D tex1 : register(t1);
Texture2D tex2 : register(t2);

// Each pass has fixed bindings. Keep the reference signatures with unused
// placeholders so glslang never copies an opaque image into a local variable.
#define SMAATexture2D(tex) int unused_##tex
#define SMAATexturePass2D(tex) 0
#define SMAA_TEX_tex tex0
#define SMAA_TEX_colorTex tex0
#define SMAA_TEX_depthTex tex0
#define SMAA_TEX_edgesTex tex0
#define SMAA_TEX_areaTex tex1
#define SMAA_TEX_searchTex tex2
#define SMAA_TEX_blendTex tex1
#define SMAA_TEX_currentColorTex tex0
#define SMAA_TEX_previousColorTex tex1
#define SMAASampleLevelZero(tex, coord) SMAA_TEX_##tex.SampleLevel(LinearSampler, coord, 0)
#define SMAASampleLevelZeroPoint(tex, coord) SMAA_TEX_##tex.SampleLevel(PointSampler, coord, 0)
#define SMAASampleLevelZeroOffset(tex, coord, offset) SMAA_TEX_##tex.SampleLevel(LinearSampler, coord, 0, offset)
#define SMAASample(tex, coord) SMAA_TEX_##tex.Sample(LinearSampler, coord)
#define SMAASamplePoint(tex, coord) SMAA_TEX_##tex.Sample(PointSampler, coord)
#define SMAASampleOffset(tex, coord, offset) SMAA_TEX_##tex.Sample(LinearSampler, coord, offset)
#define SMAA_FLATTEN [flatten]
#define SMAA_BRANCH [branch]
)";
    static constexpr const char* kPassEntry = R"(
struct EdgeOut { float4 p : SV_Position; float2 uv : TEXCOORD0; float4 off0 : TEXCOORD1; float4 off1 : TEXCOORD2; float4 off2 : TEXCOORD3; };
struct BlendOut { float4 p : SV_Position; float2 uv : TEXCOORD0; float2 pixcoord : TEXCOORD1; float4 off0 : TEXCOORD2; float4 off1 : TEXCOORD3; float4 off2 : TEXCOORD4; };
struct NeighOut { float4 p : SV_Position; float2 uv : TEXCOORD0; float4 off : TEXCOORD1; };
#if SMAA_INCLUDE_VS
EdgeOut EdgeVS(uint id : SV_VertexID) {
    EdgeOut o; float2 t = float2((id << 1) & 2, id & 2);
    o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1); o.uv = t;
    float4 off[3]; SMAAEdgeDetectionVS(t, off);
    o.off0 = off[0]; o.off1 = off[1]; o.off2 = off[2]; return o;
}
BlendOut BlendVS(uint id : SV_VertexID) {
    BlendOut o; float2 t = float2((id << 1) & 2, id & 2);
    o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1); o.uv = t;
    float4 off[3]; SMAABlendingWeightCalculationVS(t, o.pixcoord, off);
    o.off0 = off[0]; o.off1 = off[1]; o.off2 = off[2]; return o;
}
NeighOut NeighVS(uint id : SV_VertexID) {
    NeighOut o; float2 t = float2((id << 1) & 2, id & 2);
    o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1); o.uv = t;
    SMAANeighborhoodBlendingVS(t, o.off); return o;
}
#endif
#if SMAA_INCLUDE_PS
float4 EdgePS(EdgeOut i) : SV_Target {
    float4 off[3] = { i.off0, i.off1, i.off2 };
    return float4(SMAAColorEdgeDetectionPS(i.uv, off, 0), 0, 1);
}
float4 BlendPS(BlendOut i) : SV_Target {
    float4 off[3] = { i.off0, i.off1, i.off2 };
    return SMAABlendingWeightCalculationPS(i.uv, i.pixcoord, off, 0, 0, 0, float4(0, 0, 0, 0));
}
float4 NeighPS(NeighOut i) : SV_Target {
    return SMAANeighborhoodBlendingPS(i.uv, i.off, 0, 0);
}
#endif
)";
    static const std::string reference(reinterpret_cast<const char*>(kSmaaReferenceHlslBytes));
    static const std::string vertex = std::string("#define SMAA_INCLUDE_VS 1\n#define SMAA_INCLUDE_PS 0\n") +
                                      kPreamble + reference + kPassEntry;
    static const std::string pixel = std::string("#define SMAA_INCLUDE_VS 0\n#define SMAA_INCLUDE_PS 1\n") +
                                     kPreamble + reference + kPassEntry;
    return fragment ? pixel : vertex;
}

}  // namespace gpu
