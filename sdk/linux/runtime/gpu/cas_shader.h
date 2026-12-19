#pragma once

#include "cas_hlsl.h"

#include <string>

namespace gpu {

inline constexpr const char* kCasVertexEntry = "CasVS";
inline constexpr const char* kCasPixelEntry = "CasPS";
inline constexpr const char* kCasVertexSource = R"(
struct O { float4 p : SV_Position; };
O CasVS(uint id : SV_VertexID) {
    O o; float2 t = float2((id << 1) & 2, id & 2);
    o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
)";
inline const std::string& CasPixelSource() {
    static constexpr const char* kCasPsPrefix = R"(
cbuffer B : register(b1) { uint4 const0; uint4 const1; int4 bounds; };
Texture2D img : register(t0);
#define A_GPU 1
#define A_HLSL 1
)";
    static constexpr const char* kCasPsMid = R"(
AF3 CasLoad(ASU2 p) {
    ASU2 cp = clamp(p, ASU2(0, 0), bounds.xy);
    return img.Load(int3(cp, 0)).rgb;
}
void CasInput(inout AF1 r, inout AF1 g, inout AF1 b) {
    // g_buffers[1] is VK_FORMAT_B8G8R8A8_UNORM holding gamma-encoded color;
    // convert to linear via AMD's gamma 2.0 approximation before CAS filtering.
    r *= r; g *= g; b *= b;
}
)";
    static constexpr const char* kCasPsSuffix = R"(
struct O { float4 p : SV_Position; };
float4 CasPS(O i) : SV_Target {
    ASU2 ip = ASU2(i.p.xy);
    AF3 c;
    CasFilter(c.r, c.g, c.b, ip, const0, const1, true);
    c = sqrt(max(c, AF3(0.0, 0.0, 0.0)));
    AF1 a = img.Load(int3(clamp(ip, ASU2(0, 0), bounds.xy), 0)).a;
    return float4(c, a);
}
)";
    static const std::string ffxA(reinterpret_cast<const char*>(kFfxAHlslBytes));
    static const std::string ffxCas(reinterpret_cast<const char*>(kFfxCasHlslBytes));
    static const std::string source = std::string(kCasPsPrefix) + ffxA + "\n" + kCasPsMid + ffxCas + "\n" + kCasPsSuffix;
    return source;
}

}  // namespace gpu
