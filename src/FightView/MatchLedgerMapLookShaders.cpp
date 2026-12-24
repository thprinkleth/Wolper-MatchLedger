#include "FightView/MatchLedgerMapLookInternal.h"

#include <windows.h>

#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>
#include "FightView/MatchLedgerMapLight.h"

namespace MatchLedger::MapLook {
    namespace {
        namespace Shaders = GameShaders;
        using Detail::LightRange;

        constexpr const char* VertexSource = R"(
cbuffer Camera : register(b0) {
    row_major float4x4 worldToClip;
    float4 eyeInGameUnits;
    float4 fogParameters; // Density at the eye, falloff, light exponent, start distance.
    float4 oppositeColor; // With the least share of the scene in w.
    float4 lightColor;
    float4 lightDirection;
};
// Where the map's script has moved the draw's actor from where it was baked, in game units: the rows of a turn and a move.
cbuffer Moved : register(b1) {
    float4 movedX, movedY, movedZ;
};
float3 Moved(float3 p) { return float3(dot(movedX, float4(p, 1)), dot(movedY, float4(p, 1)), dot(movedZ, float4(p, 1))); }
float3 Turned(float3 v) { return float3(dot(movedX.xyz, v), dot(movedY.xyz, v), dot(movedZ.xyz, v)); }
// What the game's light environment has for a mesh with nothing baked into it.
cbuffer Place : register(b2) {
    float4 placeToLight, placeColor, placeHarmonics[7];
};
float3 PlaceLight(float3 normal) { return Surrounding(placeHarmonics, normal) + placeColor.rgb * saturate(dot(normal, placeToLight.xyz)); }
// What a see-through surface shows of the fog in front of it, the same sum as the fog pass makes per sample.
float4 VertexFog(float3 toPoint) {
    const float risen = abs(toPoint.z) > 0.01 ? toPoint.z : 0.01;
    const float falloff = risen * fogParameters.y;
    const float along = (1 - pow(2, -falloff)) / falloff;
    const float reach = max(length(toPoint), 0.01);
    const float away = pow(0.5 - 0.499 * dot(lightDirection.xyz, toPoint / reach), fogParameters.z);
    const float thickness = max(reach - fogParameters.w, 0) * fogParameters.x * along;
    const float through = max(min(pow(2, -thickness), 1), oppositeColor.w);
    return float4(lerp(lightColor.rgb, oppositeColor.rgb, away) * (1 - through), through);
}
struct In {
    float3 position : POSITION; float4 tangent : TANGENT; float4 normal : NORMAL; float4 color : COLOR;
    float2 uv0 : TEXCOORD0; float2 uv1 : TEXCOORD1; float2 uv2 : TEXCOORD2; float2 uv3 : TEXCOORD3;
#if LIGHT == 2
    float2 lightUv : TEXCOORD4;
#elif LIGHT == 1
    float4 lightA : TEXCOORD4; float4 lightB : TEXCOORD5;
#endif
};
struct Out { OUTPUTS float4 position : SV_Position; };
Out main(In input) {
    const float3 position = Moved(input.position);
    const float3 t = Turned(input.tangent.xyz), n = Turned(input.normal.xyz), b = cross(n, t) * (input.normal.w < 0 ? -1 : 1);
    const float3 toEye = eyeInGameUnits.xyz - position;
    const float4 clip = mul(worldToClip, float4(float3(position.x, position.z, position.y) * 0.01, 1));
#if LIGHT == 1
    const float3 lightA = input.lightA.rgb * input.lightA.rgb * input.lightA.a * LIGHT_RANGE;
    const float3 lightB = input.lightB.rgb * input.lightB.rgb * input.lightB.a * LIGHT_RANGE;
#elif LIGHT == 3
    // The game's shader lights a bumped normal m with lightA times the sum of lightB[i] * dot(m, Side[i])^2, whose three sides
    // lie around the surface's own normal. Their mean is one, so that a smooth surface gets the place's light, and what they
    // differ by turns with m as the place's light does.
    static const float3 Sides[3] = {float3(0, 0.816497, 0.57735), float3(-0.707107, -0.408248, 0.57735), float3(0.707107, -0.408248, 0.57735)};
    const float3 lightA = PlaceLight(n), grey = float3(0.3, 0.59, 0.11);
    float3 around;
    for (int side = 0; side < 3; ++side)
        around[side] = dot(PlaceLight(Sides[side].x * t + Sides[side].y * b + Sides[side].z * n), grey);
    const float3 lightB = max(0, 1 + 0.866025 * (around - dot(around, 1.0 / 3)) / max(dot(lightA, grey), 0.0001));
#endif
    Out output;
    ASSIGNS
    output.position = clip;
    return output;
}
)";
        std::string VertexOutput(const Shaders::ShaderInput& input, Light light) {
            if (input.semantic == "COLOR") return "input.color";
            if (input.semantic != "TEXCOORD") return "float4(0, 0, 0, 0)";
            switch (input.index) {
                case 10:
                    return "float4(t.x, b.x, n.x, 0)";
                case 11:
                    return "float4(t.z, b.z, n.z, 1)";
                case 6:
                    return "float4(dot(t, toEye), dot(b, toEye), dot(n, toEye), 1)";
                case 7:
                    return "float4(0, 0, 1, 0)";
                case 5:
                    // Keeps the point on screen, with its w in the game's units, as these shaders take it.
                    return "clip * 100";
                case 4:
                    return "VertexFog(-toEye)";
                default:
                    break;
            }
            if (light == Light::Texture) {
                if (input.index == 0) return "float4(input.lightUv, 0, 0)";
                if (input.index == 1) return "float4(input.uv0, input.uv1.yx)";
                if (input.index == 2) return "float4(input.uv2, input.uv3.yx)";
                return "float4(0, 0, 0, 0)";
            }
            if (input.index == 0) return "float4(input.uv0, input.uv1.yx)";
            if (input.index == 1) return "float4(input.uv2, input.uv3.yx)";
            if (light != Light::None && input.index == 2) return "float4(lightA, 0)";
            if (light != Light::None && input.index == 3) return "float4(lightB, 0)";
            return "float4(0, 0, 0, 0)";
        }

        constexpr const char* EffectSource = R"(
cbuffer Effect : register(b0) {
    float4 rayForward, rayRight, rayUp; // Game units per unit of view depth.
    float4 depthToView;
    float4 fogParameters; // Density at the eye, falloff, light exponent, start distance.
    float4 oppositeColor; // With the least share of the scene in w.
    float4 lightColor;
    float4 lightDirection;
};
cbuffer Table : register(b0) {
    float4 shadowsAndKeep;
    float4 inverseHighlights;
    float4 midtones;
    float4 greyWeights;
    float4 colorize;
    float4 tableShare; // Neutral grid, map's table.
};
void ScreenVS(uint vertex : SV_VertexID, out float4 position : SV_Position, out float2 uv : TEXCOORD0) {
    uv = float2((vertex << 1) & 2, vertex & 2);
    position = float4(uv.x * 2 - 1, 1 - uv.y * 2, 0, 1);
}
Texture2D<float> sceneDepth : register(t0);
Texture2DMS<float> sceneDepthMs : register(t0);
// The game's height fog: once per pixel on single-sample targets, or once per sample with multisampling.
float4 FogFromDepth(float depth, float2 uv) {
    const float viewDepth = depthToView.x / (depthToView.y - depth * depthToView.z);
    const float3 toPoint = (rayForward.xyz + rayRight.xyz * (uv.x * 2 - 1) + rayUp.xyz * (1 - uv.y * 2)) * viewDepth;
    const float risen = abs(toPoint.z) > 0.01 ? toPoint.z : 0.01;
    const float falloff = risen * fogParameters.y;
    const float along = (1 - pow(2, -falloff)) / falloff;
    const float reach = length(toPoint);
    const float away = pow(0.5 - 0.499 * dot(lightDirection.xyz, toPoint / reach), fogParameters.z);
    const float thickness = max(reach - fogParameters.w, 0) * fogParameters.x * along;
    const float through = max(min(pow(2, -thickness), 1), oppositeColor.w);
    return float4(lerp(lightColor.rgb, oppositeColor.rgb, away) * (1 - through), through);
}
float4 FogPS(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    return FogFromDepth(sceneDepth.Load(int3(position.xy, 0)), uv);
}
float4 FogMsPS(float4 position : SV_Position, float2 uv : TEXCOORD0, uint index : SV_SampleIndex) : SV_Target {
    return FogFromDepth(sceneDepthMs.Load(int2(position.xy), index), uv);
}
Texture2D mapTable : register(t0);
// As the game's table builder, which works in gamma space.
float4 LookupPS(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    const float2 grid = uv - float2(0.001953125, 0.03125);
    const float red = frac(grid.x * 16);
    float3 color = float3(red, grid.y, grid.x - red * 0.0625) * 1.0666667 * tableShare.x;
    if (tableShare.y > 0) color += mapTable.Load(int3(position.xy, 0)).rgb * tableShare.y;
    color = pow(max(saturate(color - shadowsAndKeep.rgb) * inverseHighlights.rgb, 0), midtones.rgb);
    color = color * shadowsAndKeep.a + dot(color, greyWeights.rgb);
    return float4(max(color * colorize.rgb, 0), 1);
}
// Sample 0 will do: what reads it only fades out softly against what's behind it.
float DepthPS(float4 position : SV_Position) : SV_Target {
    return sceneDepth.Load(int3(position.xy, 0));
}
float DepthMsPS(float4 position : SV_Position) : SV_Target {
    return sceneDepthMs.Load(int2(position.xy), 0);
}
cbuffer Camera : register(b0) { row_major float4x4 worldToClip; float4 eyeInGameUnits; };
cbuffer Moved : register(b1) { float4 movedX, movedY, movedZ; };
struct PlainIn { float3 position : POSITION; float4 normal : NORMAL; float4 color : COLOR; float2 uv : TEXCOORD0; };
struct PlainOut { float4 position : SV_Position; float3 normal : NORMAL; float4 color : COLOR; float2 uv : TEXCOORD0; };
PlainOut PlainVS(PlainIn input) {
    PlainOut output;
    const float4 at = float4(input.position, 1);
    const float3 position = float3(dot(movedX, at), dot(movedY, at), dot(movedZ, at));
    output.position = mul(worldToClip, float4(float3(position.x, position.z, position.y) * 0.01, 1));
    output.normal = float3(dot(movedX.xyz, input.normal.xyz), dot(movedY.xyz, input.normal.xyz), dot(movedZ.xyz, input.normal.xyz));
    output.color = input.color;
    output.uv = input.uv;
    return output;
}
Texture2D image : register(t0);
SamplerState imageFilter : register(s0);
// For a material the game's shader can't draw: its colour in linear light, keeping its alpha for its blend.
float4 PlainPS(PlainOut input) : SV_Target {
    const float4 color = image.Sample(imageFilter, input.uv);
    return float4(color.rgb * input.color.rgb, color.a * input.color.a);
}
)";
        std::vector<std::uint8_t> CompileEffect(const char* entry, const char* target) {
            Microsoft::WRL::ComPtr<ID3DBlob> code;
            if (FAILED(D3DCompile(EffectSource, std::strlen(EffectSource), nullptr, nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, nullptr))) throw std::runtime_error("The map's look could not be set up.");
            const auto* bytes = static_cast<const std::uint8_t*>(code->GetBufferPointer());
            return {bytes, bytes + code->GetBufferSize()};
        }

        const D3D11_INPUT_ELEMENT_DESC CommonElements[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0}, {"TANGENT", 0, DXGI_FORMAT_R8G8B8A8_SNORM, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0}, {"NORMAL", 0, DXGI_FORMAT_R8G8B8A8_SNORM, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 20, D3D11_INPUT_PER_VERTEX_DATA, 0},    {"TEXCOORD", 0, DXGI_FORMAT_R16G16_FLOAT, 0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0},  {"TEXCOORD", 1, DXGI_FORMAT_R16G16_FLOAT, 0, 28, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 2, DXGI_FORMAT_R16G16_FLOAT, 0, 32, D3D11_INPUT_PER_VERTEX_DATA, 0},   {"TEXCOORD", 3, DXGI_FORMAT_R16G16_FLOAT, 0, 36, D3D11_INPUT_PER_VERTEX_DATA, 0},  {"TEXCOORD", 4, DXGI_FORMAT_R32G32_FLOAT, 0, 40, D3D11_INPUT_PER_VERTEX_DATA, 0},
        };

        const D3D11_INPUT_ELEMENT_DESC VertexLightElements[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0}, {"TANGENT", 0, DXGI_FORMAT_R8G8B8A8_SNORM, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},  {"NORMAL", 0, DXGI_FORMAT_R8G8B8A8_SNORM, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0}, {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 20, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 0, DXGI_FORMAT_R16G16_FLOAT, 0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0},   {"TEXCOORD", 1, DXGI_FORMAT_R16G16_FLOAT, 0, 28, D3D11_INPUT_PER_VERTEX_DATA, 0},   {"TEXCOORD", 2, DXGI_FORMAT_R16G16_FLOAT, 0, 32, D3D11_INPUT_PER_VERTEX_DATA, 0}, {"TEXCOORD", 3, DXGI_FORMAT_R16G16_FLOAT, 0, 36, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 4, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 40, D3D11_INPUT_PER_VERTEX_DATA, 0}, {"TEXCOORD", 5, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 44, D3D11_INPUT_PER_VERTEX_DATA, 0},
        };

    } // namespace

    namespace Detail {

        std::optional<std::vector<std::uint8_t>> CompileVertexShader(const std::vector<Shaders::ShaderInput>& inputs, Light light) {
            std::string outputs, assigns;
            for (std::size_t i = 0; i < inputs.size(); ++i) {
                const std::string name = "a" + std::to_string(i);
                outputs += "float4 " + name + " : " + inputs[i].semantic + std::to_string(inputs[i].index) + "; ";
                assigns += "output." + name + " = " + VertexOutput(inputs[i], light) + "; ";
            }
            const std::string lightNumber = std::to_string(static_cast<int>(light)), range = std::to_string(LightRange);
            const D3D_SHADER_MACRO macros[] = {{"LIGHT", lightNumber.c_str()}, {"LIGHT_RANGE", range.c_str()}, {"OUTPUTS", outputs.c_str()}, {"ASSIGNS", assigns.c_str()}, {nullptr, nullptr}};
            const std::string source = std::string(MapLight::SurroundingHlsl) + VertexSource;
            Microsoft::WRL::ComPtr<ID3DBlob> code;
            if (FAILED(D3DCompile(source.data(), source.size(), nullptr, macros, nullptr, "main", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &code, nullptr))) return std::nullopt;
            const auto* bytes = static_cast<const std::uint8_t*>(code->GetBufferPointer());
            return std::vector<std::uint8_t>(bytes, bytes + code->GetBufferSize());
        }

        const EffectShaders* Effects() {
            static const auto* shaders = new EffectShaders{CompileEffect("ScreenVS", "vs_5_0"), CompileEffect("FogPS", "ps_5_0"), CompileEffect("FogMsPS", "ps_5_0"), CompileEffect("DepthPS", "ps_5_0"), CompileEffect("DepthMsPS", "ps_5_0"), CompileEffect("LookupPS", "ps_5_0"), CompileEffect("PlainVS", "vs_5_0"), CompileEffect("PlainPS", "ps_5_0")};
            return shaders;
        }

    } // namespace Detail

    std::pair<const D3D11_INPUT_ELEMENT_DESC*, unsigned> InputElements(Light light) {
        if (light == Light::Vertex) return {VertexLightElements, static_cast<unsigned>(std::size(VertexLightElements))};
        return {CommonElements, static_cast<unsigned>(std::size(CommonElements) - (light == Light::Texture ? 0 : 1))};
    }

    void LiveConstants(const LiveBlock& live, const LiveState& state, GameShaders::ParameterValues& scratch, std::vector<std::array<float, 4>>& constants) {
        // TgStaticMeshActor_CapturePoint's defaults: UncontestedCaptureColor, FriendlyCaptureColor and EnemyCaptureColor.
        constexpr std::array<std::array<float, 4>, 3> Colors{{{0.41f, 0.41f, 0.41f, 1}, {0.04f, 0.33f, 1, 1}, {1.23f, 0.12f, 0, 1}}};
        scratch.under = live.values.get();
        scratch.time = live.moves ? state.seconds : 0;
        scratch.vectors.clear();
        scratch.scalars.clear();
        if (live.point) {
            scratch.vectors["emissive_color"] = Colors[static_cast<std::size_t>(std::clamp(state.status, 0, 2))];
            scratch.scalars["capturepercent"] = state.status > 0 ? std::clamp(state.percent, 0.0f, 1.0f) : 0.0f;
        }
        if (live.team && state.viewersTeam) scratch.scalars["color_switch"] = live.team == state.viewersTeam ? 0.0f : 1.0f;

        constants = live.constants;
        GameShaders::Rewrite(*live.table, live.roots, scratch, constants);
        if (live.cameraRegister >= 0) std::copy(state.eye.begin(), state.eye.end(), constants[static_cast<std::size_t>(live.cameraRegister)].begin());
    }

} // namespace MatchLedger::MapLook
