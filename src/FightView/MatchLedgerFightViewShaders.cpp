#include "FightView/MatchLedgerFightViewInternal.h"

#include <d3dcompiler.h>

namespace MatchLedger::FightView::Detail {
    namespace {
        const char ShaderSource[] = R"(
cbuffer Scene : register(b0) {
    row_major float4x4 worldToClip;
    float4 eyeAndLook;  // The eye, and whether the picture finishes through the map's table.
    float4 rayForward;  // A pixel's ray from the eye is forward + right * x + up * y, for x and y from -1 to 1 across the view. w: whether the picture holds light itself, past white too.
    float4 rayRight;
    float4 rayUp;
    float4 depthToView; // Distance along forward is x / (y + depth). Then one over the view's width and height.
};
// One model's light where it stands, and what an ability does to its look.
cbuffer ModelLight : register(b1) {
    float4 toLight;       // In the map's axes. w: how many of the point lights count.
    float4 lightColor;
    float4 harmonics[7];  // As the game's character shader takes them, in the game's axes.
    float4 glowAdded;     // Light added all over. a: times the material's own glow.
    float4 glowTint;      // Times the diffuse image.
    float4 glowRim;       // Times the material's rim light.
    float4 pointWhere[4]; // In the map's axes. w: one over the reach.
    float4 pointColor[4]; // a: the falloff's exponent.
};
cbuffer Material : register(b2) {
    float4 materialEmissive;
    float4 materialTransmission;
    float4 materialRim;    // a: the falloff's power.
    float4 materialPowers; // The specular power, the one its mask picks, and 1 in z for mat_pc_master_v2.
};
cbuffer Caster : register(b3) {
    row_major float4x4 worldToShadow; // Across the caster's tile in x and y, through the caster from 0 to 1 in z.
    row_major float4x4 shadowToWorld;
    float4 tile;                      // In the atlas: its size, then its corner.
    float4 leftInShadow;              // a: the z up to which the shadow is whole.
    float4 shadowEnd;                 // x: z where gone, y: inverse fade span, z: 1 / atlas width.
};
Texture2D image : register(t0);
Buffer<float4> jointRows : register(t1);
Texture2D normalMap : register(t2);
Texture2D specularMap : register(t3);
Texture2D maskMap : register(t4);
Texture2D lookup : register(t5);
Texture2D<float> sceneDepth : register(t6);
Texture2DMS<float> sceneDepthMs : register(t6);
Texture2D<float> shadowAtlas : register(t7);
SamplerState linearWrap : register(s0);
SamplerState lookupFilter : register(s1);
SamplerComparisonState shadowCompare : register(s2);
struct MapInput { float3 position : POSITION; float4 normal : NORMAL; float2 uv : TEXCOORD0; };
struct MapOutput { float4 position : SV_Position; float3 normal : NORMAL; float2 uv : TEXCOORD0; };
static const float3 sun = normalize(float3(0.4, 0.8, 0.3));
float Shade(float3 normal) {
    return 0.62 + 0.55 * abs(dot(normalize(normal), sun));
}
MapOutput MapVS(MapInput input) {
    MapOutput output;
    output.position = mul(worldToClip, float4(input.position, 1));
    output.normal = input.normal.xyz;
    output.uv = input.uv;
    return output;
}
// An encoded colour as the picture takes it: as it is, or decoded where the picture holds light itself.
float4 Painted(float4 color) {
    if (rayForward.w < 0.5) return color;
    return float4(color.rgb < 0.04045 ? color.rgb / 12.92 : pow((color.rgb + 0.055) / 1.055, 2.4), color.a);
}
float4 MapPS(MapOutput input) : SV_Target {
    return Painted(float4(image.Sample(linearWrap, input.uv).rgb * Shade(input.normal), 1));
}
float4 CutoutPS(MapOutput input) : SV_Target {
    const float4 color = image.Sample(linearWrap, input.uv);
    clip(color.a - 0.5);
    return Painted(float4(color.rgb * Shade(input.normal), 1));
}
float4 GreyPS(MapOutput input) : SV_Target {
    return Painted(float4(float3(0.42, 0.42, 0.42) * Shade(input.normal), 1));
}
struct ActorInput { float3 position : POSITION; float3 normal : NORMAL; float4 color : COLOR; };
struct ActorOutput { float4 position : SV_Position; float3 normal : NORMAL; float4 color : COLOR; };
ActorOutput ActorVS(ActorInput input) {
    ActorOutput output;
    output.position = mul(worldToClip, float4(input.position, 1));
    output.normal = input.normal;
    output.color = input.color;
    return output;
}
float4 ActorPS(ActorOutput input) : SV_Target {
    return Painted(float4(input.color.rgb * (0.6 + 0.5 * saturate(dot(normalize(input.normal), sun))), 1));
}
struct SkinInput {
    float3 position : POSITION;
    float4 normal : NORMAL;
    float2 uv : TEXCOORD0;
    uint4 joints : BLENDINDICES;
    float4 weights : BLENDWEIGHT;
    float4 rootX : ROOT0;
    float4 rootY : ROOT1;
    float4 rootZ : ROOT2;
    uint firstRow : FIRSTROW;
    float4 color : COLOR;
};
void SkinInWorld(SkinInput input, out float3 world, out float3 normal) {
    float4 x = 0, y = 0, z = 0;
    for (uint i = 0; i < 4; ++i) {
        const int row = input.firstRow + input.joints[i] * 3;
        x += jointRows.Load(row) * input.weights[i];
        y += jointRows.Load(row + 1) * input.weights[i];
        z += jointRows.Load(row + 2) * input.weights[i];
    }
    const float4 rest = float4(input.position, 1);
    const float4 posed = float4(dot(x, rest), dot(y, rest), dot(z, rest), 1);
    const float3 turned = float3(dot(x.xyz, input.normal.xyz), dot(y.xyz, input.normal.xyz), dot(z.xyz, input.normal.xyz));
    world = float3(dot(input.rootX, posed), dot(input.rootY, posed), dot(input.rootZ, posed));
    normal = float3(dot(input.rootX.xyz, turned), dot(input.rootY.xyz, turned), dot(input.rootZ.xyz, turned));
}
struct LitOutput { float4 position : SV_Position; float3 normal : NORMAL; float2 uv : TEXCOORD0; float3 world : TEXCOORD1; };
LitOutput SkinVS(SkinInput input) {
    LitOutput output;
    SkinInWorld(input, output.world, output.normal);
    output.position = mul(worldToClip, float4(output.world, 1));
    output.uv = input.uv;
    return output;
}
// As the picture's linear view encodes light, for what draws through the other one.
float3 Encoded(float3 light) {
    light = saturate(light);
    return light < 0.0031308 ? light * 12.92 : 1.055 * pow(light, 1 / 2.4) - 0.055;
}
// The light from everywhere but the one direction, on a surface facing along a normal in the map's axes.
float3 Surrounding(float3 normal) {
    return Surrounding(harmonics, normal.xzy);
}
// The game's t_ramp image, a grey ramp, in linear light.
float Ramp(float u) {
    static const float Steps[9] = {0, 16, 41, 82, 115, 156, 197, 222, 250};
    const float at = saturate(u) * 8, step = min(floor(at), 7);
    return pow(lerp(Steps[step], Steps[step + 1], at - step) / 255, 2.2);
}
// As the game's shader: nothing raised to any power stays nothing.
float Raised(float base, float power) {
    return base < 0.000001 ? 0 : pow(base, power);
}
float3 FromPointLights(float3 world, float3 normal) {
    float3 light = 0;
    for (int i = 0; i < int(toLight.w); ++i) {
        const float3 away = pointWhere[i].xyz - world;
        const float reach = saturate(1 - dot(away, away) * pointWhere[i].w * pointWhere[i].w);
        light += pointColor[i].rgb * Raised(reach, pointColor[i].a) * saturate(dot(normal, normalize(away)));
    }
    return light;
}
// The game's character material (mat_pc_master at its highest quality, lit by a light environment), without its
// cube maps: so metal keeps its diffuse light and hair has no halo.
float3 Lit(LitOutput input, float4 diffuse, bool front) {
    const bool secondMaster = materialPowers.z > 0.5;
    float3 flat = normalize(input.normal);
    if (!front) flat = -flat;
    // No tangents are stored: the image's own axes across the surface come from how it and the surface change over the screen.
    const float3 acrossX = ddx(input.world), acrossY = ddy(input.world);
    const float2 imageX = ddx(input.uv), imageY = ddy(input.uv);
    const float3 sideX = cross(acrossY, flat), sideY = cross(flat, acrossX);
    const float3 tangent = sideX * imageX.x + sideY * imageY.x, bitangent = sideX * imageX.y + sideY * imageY.y;
    const float longest = max(dot(tangent, tangent), dot(bitangent, bitangent));
    // Both turn over on a mirrored surface and on a back face.
    const float turn = dot(acrossX, sideX) < 0 ? -1 : 1;
    float3 bump = normalMap.Sample(linearWrap, input.uv).rgb * 2 - 1;
    // The second master's normal maps keep two channels and rebuild the third.
    if (secondMaster) bump.z = sqrt(max(1 - dot(bump.xy, bump.xy), 0.001));
    const float3 normal = longest > 0 ? (tangent * bump.x + bitangent * bump.y) * (turn * rsqrt(longest)) + flat * bump.z : flat;
    const float3 unit = normalize(normal);
    const float4 specular = specularMap.Sample(linearWrap, input.uv);
    if (secondMaster) {
        // mat_pc_master_v2: the diffuse image takes the light all round at full strength, and the main light only its
        // highlight, of power 3 + 37 x the first mask's blue. Its N.L term is scaled by the engine's diffuse override, 0 in play.
        const float3 toEye = normalize(eyeAndLook.xyz - input.world);
        const float3 mirrored = 2 * dot(unit, toEye) * unit - toEye;
        const float highlight = Raised(saturate(dot(mirrored, toLight.xyz)), pow(specular.a, 2.2) * 37 + 3);
        const float3 base = diffuse.rgb * glowTint.rgb;
        return base * Surrounding(unit) + glowAdded.rgb + specular.rgb * highlight * lightColor.rgb + base * FromPointLights(input.world, unit);
    }
    // Metal, glow, rim and skin, stored as the game's images encode them.
    const float4 masks = pow(maskMap.Sample(linearWrap, input.uv), 2.2);
    const float powerMask = pow(specular.a, 2.2);
    const float3 toEyeFar = eyeAndLook.xyz - input.world;
    const float3 toEye = normalize(toEyeFar);
    const float3 mirrored = 2 * dot(unit, toEye) * unit - toEye;
    const float grazing = 1 - max(dot(normal, toEye), 0);
    const float kept = 1 - saturate(grazing * (1 + length(toEyeFar) * 0.2));
    const float facing = dot(normal, toLight.xyz);
    const float wrapped = (saturate(facing) + 0.3) * 0.25;
    const float3 skin = lerp(materialTransmission.rgb, wrapped, saturate(facing + facing));
    const float3 base = diffuse.rgb * glowTint.rgb;
    const float3 direct = base * lerp(wrapped, skin, masks.a);
    const float highlight = Raised(saturate(dot(mirrored, toLight.xyz)), lerp(materialPowers.x, materialPowers.y, powerMask));
    const float3 fromLight = direct + kept * specular.rgb * highlight;
    const float3 rim = Ramp(normal.y) * kept * Raised(grazing, materialRim.a) * masks.b * materialRim.rgb * glowRim.rgb;
    const float3 glow = glowAdded.rgb + masks.g * materialEmissive.rgb * glowAdded.a;
    return (base * 0.45 + rim) * Surrounding(unit) + glow + fromLight * lightColor.rgb + base * FromPointLights(input.world, unit);
}
float4 LitPS(LitOutput input, bool front : SV_IsFrontFace) : SV_Target {
    return float4(Lit(input, image.Sample(linearWrap, input.uv), front), 1);
}
float4 LitCutoutPS(LitOutput input, bool front : SV_IsFrontFace) : SV_Target {
    const float4 diffuse = image.Sample(linearWrap, input.uv);
    clip(diffuse.a - 0.5);
    return float4(Lit(input, diffuse, front), 1);
}
// Depth alone, into the caster's tile of the shadow atlas.
float4 ShadowCastVS(SkinInput input) : SV_Position {
    float3 world, normal;
    SkinInWorld(input, world, normal);
    return mul(worldToShadow, float4(world, 1));
}
// The box a caster's shadow can fall in. Its far sides, so that an eye inside it still gets every pixel once.
float4 ShadowBoxVS(uint vertex : SV_VertexID) : SV_Position {
    static const uint Corners[36] = {0, 2, 1, 1, 2, 3, 4, 5, 6, 5, 7, 6, 0, 1, 4, 1, 5, 4, 2, 6, 3, 3, 6, 7, 0, 4, 2, 2, 4, 6, 1, 3, 5, 3, 7, 5};
    const uint corner = Corners[vertex];
    const float3 at = float3(corner & 1 ? 1 : -1, corner & 2 ? 1 : -1, corner & 4 ? shadowEnd.x : 0);
    return mul(worldToClip, float4(mul(shadowToWorld, float4(at, 1)).xyz, 1));
}
// From the eye to what a pixel shows.
float3 AwayAt(float4 position, float depth) {
    const float along = depthToView.x / (depthToView.y + depth);
    const float2 across = float2(position.x * depthToView.z * 2 - 1, 1 - position.y * depthToView.w * 2);
    return (rayForward.xyz + rayRight.xyz * across.x + rayUp.xyz * across.y) * along;
}
// What the picture keeps where the shadow falls, to multiply its light by: the game's modulated shadow.
float4 ShadowAt(float4 position, float depth) {
    static const float Edge = 0.985, Bias = 0.012;
    const float Texel = shadowEnd.z;
    const float3 world = eyeAndLook.xyz + AwayAt(position, depth);
    const float3 at = mul(worldToShadow, float4(world, 1)).xyz;
    clip(min(Edge - max(abs(at.x), abs(at.y)), min(at.z, shadowEnd.x - at.z)));
    const float2 uv = (float2(at.x, -at.y) * 0.5 + 0.5) * tile.xy + tile.zw;
    // Nine filtered taps a texel apart, so an edge fades over four texels and shows none of them.
    float shadowed = 0;
    for (int y = -1; y <= 1; ++y)
        for (int x = -1; x <= 1; ++x)
            shadowed += shadowAtlas.SampleCmpLevelZero(shadowCompare, uv + float2(x, y) * Texel, min(at.z, 0.999) - Bias);
    const float past = saturate((at.z - leftInShadow.a) * shadowEnd.y);
    const float strength = shadowed / 9 * (1 - past * past) * (1 - past * past);
    return float4(lerp(1, leftInShadow.rgb, strength), 1);
}
float4 ShadowPS(float4 position : SV_Position) : SV_Target {
    return ShadowAt(position, sceneDepth.Load(int3(position.xy, 0)));
}
float4 ShadowMsPS(float4 position : SV_Position) : SV_Target {
    return ShadowAt(position, sceneDepthMs.Load(int2(position.xy), 0));
}
cbuffer Darkness : register(b9) {
    float4 darkness; // x: map metres from the eye to where it starts; y: each metre past that leaves e^-y of the light.
};
// What the picture's light keeps in the dark.
float4 DarknessAt(float4 position, float depth) {
    const float past = max(0, length(AwayAt(position, depth)) - darkness.x);
    return float4((float3)exp(-past * darkness.y), 1);
}
float4 DarknessPS(float4 position : SV_Position) : SV_Target {
    return DarknessAt(position, sceneDepth.Load(int3(position.xy, 0)));
}
float4 DarknessMsPS(float4 position : SV_Position, uint sample : SV_SampleIndex) : SV_Target {
    return DarknessAt(position, sceneDepthMs.Load(int2(position.xy), sample));
}
// Where a model is on the picture, for the stencil alone.
float4 SkinMarkVS(SkinInput input) : SV_Position {
    float3 world, normal;
    SkinInWorld(input, world, normal);
    return mul(worldToClip, float4(world, 1));
}
)"
                                    // The compiler takes no longer piece of text than this in one.
                                    R"(
struct RingInput {
    float4 ring : POSITION; // The way round in xy, the place across the band in z, the brightness in w.
    float4 rootX : ROOT0;
    float4 rootY : ROOT1;
    float4 rootZ : ROOT2;
    float4 color : COLOR;
};
ActorOutput RingVS(RingInput input) {
    // A mesh's origin lies a little under the floor (ChampionAssets::MeshBelowCylinder).
    const float3 center = float3(input.rootX.w, input.rootY.w + 0.05, input.rootZ.w);
    // The same few pixels wide from any distance.
    const float halfWidth = max(0.012, mul(worldToClip, float4(center, 1)).w * 0.0012);
    const float radius = 0.42 + input.ring.z * halfWidth;
    ActorOutput output;
    output.position = mul(worldToClip, float4(center.x + input.ring.x * radius, center.y, center.z + input.ring.y * radius, 1));
    output.normal = float3(0, 1, 0);
    output.color = float4(input.color.rgb * input.ring.w, 1);
    return output;
}
struct PropInput {
    float3 position : POSITION;
    float4 normal : NORMAL;
    float2 uv : TEXCOORD0;
    float4 rootX : ROOT0;
    float4 rootY : ROOT1;
    float4 rootZ : ROOT2;
    float radius : RADIUS;
    float4 color : COLOR;
};
struct PropOutput { float4 position : SV_Position; float3 normal : NORMAL; float2 uv : TEXCOORD0; float4 color : COLOR; };
// Never smaller than a hand's width, nor on screen than a few pixels, so a shell a few centimetres long can still be
// followed from afar: the game's effects draw them larger than their meshes, by sizes not read here.
PropOutput PropVS(PropInput input) {
    static const float SmallestShare = 0.009, SmallestRadius = 0.08;
    const float3 center = float3(input.rootX.w, input.rootY.w, input.rootZ.w);
    const float grow = max(1, max(SmallestRadius, SmallestShare * mul(worldToClip, float4(center, 1)).w) / max(input.radius, 0.001));
    const float3 local = input.position * grow;
    PropOutput output;
    output.position = mul(worldToClip, float4(center + float3(dot(input.rootX.xyz, local), dot(input.rootY.xyz, local), dot(input.rootZ.xyz, local)), 1));
    output.normal = float3(dot(input.rootX.xyz, input.normal.xyz), dot(input.rootY.xyz, input.normal.xyz), dot(input.rootZ.xyz, input.normal.xyz));
    output.uv = input.uv;
    output.color = input.color;
    return output;
}
// Not the character material: its image under the same light, as the engine's plain materials take it.
float4 PropImagePS(PropOutput input) : SV_Target {
    const float3 normal = normalize(input.normal);
    return Painted(float4(Encoded(image.Sample(linearWrap, input.uv).rgb * (Surrounding(normal) + lightColor.rgb * saturate(dot(normal, toLight.xyz)))), 1));
}
float4 PropFlatPS(PropOutput input) : SV_Target {
    return Painted(float4(input.color.rgb * Shade(input.normal), 1));
}
// Barriers and shields: one flat see-through colour, its strength in the alpha.
float4 PieceTintPS(PropOutput input) : SV_Target {
    return Painted(input.color);
}
// A few pixels across at any distance, facing the eye: as near a single line of sight as samples can be counted over.
float4 SightVS(float3 where : WHERE, uint vertex : SV_VertexID) : SV_Position {
    static const float2 Corners[6] = {float2(-1, -1), float2(1, -1), float2(-1, 1), float2(-1, 1), float2(1, -1), float2(1, 1)};
    static const float HalfSize = 0.002;
    float4 place = mul(worldToClip, float4(where, 1));
    place.xy += Corners[vertex] * HalfSize * place.w;
    return place;
}
float4 ScreenVS(uint vertex : SV_VertexID) : SV_Position {
    const float2 uv = float2((vertex << 1) & 2, vertex & 2);
    return float4(uv.x * 2 - 1, 1 - uv.y * 2, 0, 1);
}
Texture2D<float4> scene : register(t0);
// The end of the game's main post process pass over the whole picture: gamma, then the map's colour table.
float4 Finished(float3 light) {
    const float3 gamma = pow(saturate(light), 0.45454547);
    const float slice = floor(gamma.b * 14.9999);
    const float2 at = float2(slice * 0.0625 + gamma.r * 0.05859375 + 0.001953125, gamma.g * 0.9375 + 0.03125);
    const float3 below = lookup.SampleLevel(lookupFilter, at, 0).rgb, above = lookup.SampleLevel(lookupFilter, at + float2(0.0625, 0), 0).rgb;
    return float4(lerp(below, above, gamma.b * 15 - slice), 1);
}
float4 TonePS(float4 position : SV_Position) : SV_Target {
    const float3 light = scene.Load(int3(position.xy, 0)).rgb;
    return eyeAndLook.w < 0.5 ? float4(Encoded(light), 1) : Finished(light);
}
Texture2D<float4> finishedPicture : register(t0);
// The picture's grey by UE3's luminance weights, which the blend factor mixes in by the desaturation.
float4 DesaturatePS(float4 position : SV_Position) : SV_Target {
    return float4((float3)dot(finishedPicture.Load(int3(position.xy, 0)).rgb, float3(0.3, 0.59, 0.11)), 1);
}
float4 CopyPS(float4 position : SV_Position) : SV_Target {
    return Painted(finishedPicture.Load(int3(position.xy, 0)));
}
cbuffer Grade : register(b8) {
    float4 grade; // x: what linear light is multiplied by; y: contrast; z: saturation; w: warmth.
    float4 gradeFrame; // x: vignette; yz: one over the picture's width and height; w: how far down the highlights are eased, 0 to 1.
};
float3 SteeperMiddle(float3 color) {
    return color * color * (3 - 2 * color);
}
// A photo's settings on the finished picture: light, warmth and the darker corners in linear light, then contrast and
// saturation as the eye sees them.
float4 GradePS(float4 position : SV_Position) : SV_Target {
    static const float3 LinearGrey = float3(0.2126, 0.7152, 0.0722);
    float3 color = pow(finishedPicture.Load(int3(position.xy, 0)).rgb, 2.2);
    const float3 warm = float3(1 + 0.4 * grade.w, 1, 1 - 0.4 * grade.w);
    color *= grade.x * warm / dot(warm, LinearGrey);
    const float fromMiddle = length(position.xy * gradeFrame.yz - 0.5) * 1.4142;
    color *= 1 - gradeFrame.x * 0.95 * smoothstep(0.3, 1.05, fromMiddle);
    // Brighter light eases towards white instead of clipping at it.
    if (gradeFrame.w > 0) {
        const float room = 0.4 * gradeFrame.w;
        color = min(color, 1 - room) + room * (1 - exp(-max(0, color - (1 - room)) / room));
    }
    color = pow(saturate(color), 1 / 2.2);
    color = grade.y >= 0 ? lerp(color, SteeperMiddle(SteeperMiddle(color)), grade.y) : lerp(color, 0.46, -0.6 * grade.y);
    color = lerp((float3)dot(color, float3(0.3, 0.59, 0.11)), color, 1 + grade.z);
    // Half a step of grain, so that a stretched dark or a soft corner shows no bands.
    const float grain = frac(52.9829189 * frac(dot(position.xy, float2(0.06711056, 0.00583715)))) - 0.5;
    return float4(saturate(color + grain / 255), 1);
}
)"
                                    R"(
cbuffer Focus : register(b7) {
    // x: the sharp distance in map metres; y: metres either side of it that stay sharp; z: pixels of blur per share of the
    // distance past that; w: the most. Pixels of the whole picture.
    float4 focus;
    float4 focusHalf; // xy: one over the half-size layers' width and height; z: the rings FocusBokehPS gathers over; w: whether the picture given is light, not yet encoded.
};
Texture2D<float> focusDepth : register(t1);
Texture2DMS<float> focusDepthMs : register(t2);
// The half-size picture as it is blurred, then what it blurred to behind the sharp stretch as the two are laid over the
// picture, and in front of it.
Texture2D<float4> focusLayer : register(t10);
Texture2D<float4> focusNearLayer : register(t11);
SamplerState focusFilter : register(s3);
static const float FocusHighlight = 0.6;
// A thin lens's circle of confusion, as pixels across: positive behind the sharp stretch, negative in front of it. It
// starts from nothing at the stretch's ends and grows gently at first, so there is no line where blurring begins.
float FocusBlur(float depth) {
    const float along = depthToView.x / (depthToView.y + depth);
    const float off = along - focus.x;
    const float past = max(0, abs(off) - focus.y);
    return sign(off) * min(focus.w, past * past / (past + focus.y) / along * focus.z);
}
float FocusDepthAt(int2 at, bool multisampled) {
    return multisampled ? focusDepthMs.Load(at, 0) : focusDepth.Load(int3(at, 0));
}
float3 FocusSeenAt(int2 at) {
    const float3 color = finishedPicture.Load(int3(at, 0)).rgb;
    return focusHalf.w < 0.5 ? color : Encoded(color);
}
// Each pixel of the half-size layer: the four it covers in linear light, highlights brighter as a lens's bright spots
// are, leaning towards the blurrier ones; and the blur of the one that blurs most, a near one before a far one.
float4 FocusHalved(float4 position, bool multisampled) {
    const int2 at = int2(position.xy) * 2, last = int2(round(1 / depthToView.zw)) - 1;
    float3 sum = 0;
    float weight = 0, nearest = 0, farthest = 0;
    [unroll] for (int i = 0; i < 4; ++i) {
        const int2 tap = min(at + int2(i & 1, i >> 1), last);
        const float blur = FocusBlur(FocusDepthAt(tap, multisampled));
        const float3 seen = FocusSeenAt(tap);
        const float bright = smoothstep(0.8, 1, max(seen.r, max(seen.g, seen.b)));
        const float counts = abs(blur) + 0.5;
        sum += pow(seen, 2.2) * (1 + FocusHighlight * bright) * counts;
        weight += counts;
        nearest = min(nearest, blur);
        farthest = max(farthest, blur);
    }
    return float4(sum / weight, (-nearest > farthest ? nearest : farthest) * 0.5);
}
float4 FocusHalvePS(float4 position : SV_Position) : SV_Target {
    return FocusHalved(position, false);
}
float4 FocusHalveMsPS(float4 position : SV_Position) : SV_Target {
    return FocusHalved(position, true);
}
struct FocusLayers {
    float4 far : SV_Target0;
    float4 near : SV_Target1;
};
// A lens's blur, gathered over a disc as wide as the most there is, in rings that cover it evenly. Behind the sharp stretch
// a tap counts as far as the lesser blur of it and the pixel reaches, so nothing sharp spreads over what blurs behind it.
// In front of it each tap spreads its light over its own disc, over sharp things too, and how much of the pixel those
// discs cover is its share of the near layer.
FocusLayers FocusBokehPS(float4 position : SV_Position) {
    const int rings = int(focusHalf.z);
    const float taps = 1 + 3.5 * rings * (rings + 1);
    const float most = focus.w * 0.5;
    const float own = focusLayer.Load(int3(position.xy, 0)).a;
    float4 far = 0, near = 0;
    [loop] for (int ring = 0; ring <= rings; ++ring) {
        const int count = max(1, ring * 7);
        const float radius = most * ring / rings;
        [loop] for (int i = 0; i < count; ++i) {
            const float angle = (i + 0.5 * (ring & 1)) * 6.2831853 / count;
            const float4 tap = focusLayer.SampleLevel(focusFilter, (position.xy + float2(cos(angle), sin(angle)) * radius) * focusHalf.xy, 0);
            far += float4(tap.rgb, 1) * saturate(max(0, min(own, tap.a)) - radius + 1);
            const float reach = -tap.a;
            if (reach < 1) continue;
            const float spread = max(1, taps * (reach / most) * (reach / most));
            near += float4(tap.rgb, 1) * saturate(reach - radius + 1) / spread;
        }
    }
    FocusLayers layers;
    layers.far = float4(far.rgb / far.a, 1);
    // Premultiplied, so that it fades out cleanly at its edges when filtered.
    const float covered = saturate(near.a);
    layers.near = near.a > 0 ? float4(near.rgb / near.a * covered, covered) : 0;
    return layers;
}
// The sharp picture with the far layer laid over where it blurs and the near layer over that, each taken through a small
// tent that smooths out the rings' taps.
float4 FocusCombined(float4 position, bool multisampled) {
    const int2 at = int2(position.xy);
    const float3 sharp = pow(FocusSeenAt(at), 2.2);
    const float blur = FocusBlur(FocusDepthAt(at, multisampled));
    const float2 uv = position.xy * depthToView.zw, nudge = depthToView.zw * 0.75;
    const float2 offsets[4] = {-nudge, float2(nudge.x, -nudge.y), float2(-nudge.x, nudge.y), nudge};
    float3 far = 0;
    float4 near = 0;
    [unroll] for (int i = 0; i < 4; ++i) {
        far += focusLayer.SampleLevel(focusFilter, uv + offsets[i], 0).rgb * 0.25;
        near += focusNearLayer.SampleLevel(focusFilter, uv + offsets[i], 0) * 0.25;
    }
    const float3 behind = lerp(sharp, far, smoothstep(1, 3, blur));
    return float4(pow(saturate(behind * (1 - near.a) + near.rgb), 1 / 2.2), 1);
}
float4 FocusCombinePS(float4 position : SV_Position) : SV_Target {
    return FocusCombined(position, false);
}
float4 FocusCombineMsPS(float4 position : SV_Position) : SV_Target {
    return FocusCombined(position, true);
}
Texture2D<uint2> modelStencil : register(t3);
Texture2DMS<uint2> modelStencilMs : register(t4);
// The models' own stencil numbers, StencilFirstModel up to StencilPastModels.
float IsModel(uint stencil) {
    return stencil >= 0x80 && stencil < 0xC0 ? 1 : 0;
}
// The finished picture where a model shows, as much of each pixel as its samples cover, and nothing elsewhere.
float4 ModelsPS(float4 position : SV_Position) : SV_Target {
    return float4(finishedPicture.Load(int3(position.xy, 0)).rgb, IsModel(modelStencil.Load(int3(position.xy, 0)).g));
}
float4 ModelsMsPS(float4 position : SV_Position) : SV_Target {
    uint width, height, samples;
    modelStencilMs.GetDimensions(width, height, samples);
    float covered = 0;
    for (uint sample = 0; sample < samples; ++sample)
        covered += IsModel(modelStencilMs.Load(int2(position.xy), sample).g);
    return float4(finishedPicture.Load(int3(position.xy, 0)).rgb, covered / samples);
}
SamplerState clampLinear : register(s3);
cbuffer Outlines : register(b4) {
    float4 outlineOf[64]; // By stencil number from StencilFirstOutline up: the light it gives.
    float4 glowScale;     // x: the picture's pixels to each of the glow's; yz: one over the glow's size, in the picture's pixels.
};
Texture2D<uint2> outlineMarks : register(t8);
Texture2DMS<uint2> outlineMarksMs : register(t8);
Texture2D<float4> outlineGlow : register(t0);
float3 OutlineAt(float2 texel, bool multisampled) {
    const int2 at = int2(texel * glowScale.x);
    const uint mark = (multisampled ? outlineMarksMs.Load(at, 0).g : outlineMarks.Load(int3(at, 0)).g) ^ 0x40;
    return mark < 64 ? outlineOf[mark].rgb : 0;
}
// The game's silhouettes, drawn flat at half of the picture's width and height and then spread by two passes of these weights,
// each of which doubles the light and stops at 1.
float4 OutlineSpread(float2 texel, bool multisampled) {
    static const float Weights[5] = {0.1117, 0.2365, 0.3036, 0.2365, 0.1117};
    float3 spread = 0;
    [unroll] for (int down = 0; down < 5; ++down) {
        float3 across = 0;
        [unroll] for (int right = 0; right < 5; ++right)
            across += OutlineAt(texel + float2(right - 2, down - 2), multisampled) * Weights[right];
        spread += min(1, across * 2) * Weights[down];
    }
    return float4(min(1, spread * 2), 0);
}
float4 OutlineGlowPS(float4 position : SV_Position) : SV_Target {
    return OutlineSpread(position.xy, false);
}
float4 OutlineGlowMsPS(float4 position : SV_Position) : SV_Target {
    return OutlineSpread(position.xy, true);
}
float4 OutlinePS(float4 position : SV_Position) : SV_Target {
    return outlineGlow.SampleLevel(clampLinear, position.xy * glowScale.yz, 0);
}
cbuffer Bloom : register(b6) {
    float4 bloomLight;    // Times what the picture gives. w: light up to here gives none.
    float4 bloomFrame;    // xy: one over the size of the surfaces it is made in; z: how dark the picture has to be for all of it to show; w: the taps of a pass of its blur.
    float4 bloomTaps[16]; // x: where, in texels from the middle; y: its share.
};
Texture2D<float4> bloomed : register(t1);
// What sixteen of the picture's pixels give, from four taps of the picture at half its size as the game takes them, each
// here of four halves. Its surfaces for this hold light up to four.
float4 BloomGatherPS(float4 position : SV_Position) : SV_Target {
    const float2 middle = (position.xy - 1) * 4;
    float3 gathered = 0;
    [unroll] for (int i = 0; i < 4; ++i) {
        const float2 side = float2(i & 1, i >> 1) * 2 - 1;
        float3 light = 0;
        [unroll] for (int j = 0; j < 4; ++j) {
            const float2 far = float2(j & 1, j >> 1), share = lerp(0.34, 0.66, far);
            light += clamp(scene.SampleLevel(clampLinear, (middle + side * (1 + 2 * far)) * depthToView.zw, 0).rgb, 0, 4) * share.x * share.y;
        }
        gathered += light * saturate((max(light.r, max(light.g, light.b)) - bloomLight.w) * 0.5);
    }
    return float4(min(gathered * 0.25 * bloomLight.rgb, 4), 0);
}
float4 BloomSpread(float2 texel, float2 along) {
    float4 spread = 0;
    [loop] for (int tap = 0; tap < int(bloomFrame.w); ++tap)
        spread += scene.SampleLevel(clampLinear, (texel + along * bloomTaps[tap].x) * bloomFrame.xy, 0) * bloomTaps[tap].y;
    return spread;
}
float4 BloomAcrossPS(float4 position : SV_Position) : SV_Target {
    return BloomSpread(position.xy, float2(1, 0));
}
float4 BloomDownPS(float4 position : SV_Position) : SV_Target {
    return BloomSpread(position.xy, float2(0, 1));
}
float4 ToneBloomPS(float4 position : SV_Position) : SV_Target {
    const float3 light = scene.Load(int3(position.xy, 0)).rgb;
    const float shown = saturate(bloomFrame.z * exp2(-3 * dot(light, float3(0.3, 0.59, 0.11))));
    return Finished(light + bloomed.SampleLevel(clampLinear, (position.xy * 0.25 + 1) * bloomFrame.xy, 0).rgb * shown);
}
cbuffer Stealth : register(b5) {
    float4 stealthOutline; // The material instance's baseloutline_color, in linear light. w: seconds.
    float4 stealthVisible; // x: SCAL_Visible.
};
Texture2D behind : register(t9); // The picture before the stealthed model.
// mat_stealth as it shows on a model: what is behind it, bent by the surface and shivering, under its outline colour,
// which covers more of it and goes past white towards the edges.
float4 StealthPS(LitOutput input, bool front : SV_IsFrontFace) : SV_Target {
    float3 normal = normalize(input.normal);
    if (!front) normal = -normal;
    const float grazing = 1 - saturate(dot(normal, normalize(eyeAndLook.xyz - input.world)));
    const float seconds = stealthOutline.w;
    const float2 slant = float2(dot(normal, normalize(rayRight.xyz)), -dot(normal, normalize(rayUp.xyz)));
    const float2 shiver = float2(sin(seconds * 9 + input.world.y * 40 + input.world.x * 23), cos(seconds * 7 + input.world.z * 37 - input.world.x * 19));
    const float2 at = input.position.xy * depthToView.zw + slant * 0.02 + shiver * 0.006;
    const float3 seen = behind.SampleLevel(clampLinear, at, 0).rgb;
    const float3 tint = 1 - exp(-stealthOutline.rgb * (0.18 + 1.1 * grazing * grazing));
    const float cover = (0.6 + 0.35 * grazing) * stealthVisible.x;
    return float4(seen * (1 - cover) + tint * cover, 1);
}
// An overlay material the game's shaders can't draw, added over what is behind as linear light: its colour (the Stealth block's
// outline, its w the seconds), faint where the surface faces the eye and strong where it turns away, in bands drifting along it.
float4 OverlayPS(LitOutput input, bool front : SV_IsFrontFace) : SV_Target {
    float3 normal = normalize(input.normal);
    if (!front) normal = -normal;
    const float edge = 1 - saturate(dot(normal, normalize(eyeAndLook.xyz - input.world)));
    const float bands = 0.7 + 0.3 * sin(input.world.y * 9 + input.world.x * 5 - stealthOutline.w * 3);
    return float4(stealthOutline.rgb * (0.1 + 0.9 * edge * edge) * bands, 1);
}
)";

        CompiledShaders CompileShaders() {
            static constexpr const char* Entries[ShaderCount] = {"MapVS",           "ActorVS",      "SkinVS",         "SkinMarkVS",   "RingVS",         "SightVS",          "PropVS",    "ShadowCastVS", "ShadowBoxVS",  "ScreenVS",      "MapPS",         "CutoutPS",    "GreyPS",     "ActorPS",    "PropImagePS",
                                                                 "PropFlatPS",      "PieceTintPS",  "LitPS",          "LitCutoutPS",  "ShadowPS",       "OutlinePS",        "StealthPS", "OverlayPS",    "TonePS",       "DesaturatePS",  "CopyPS",        "GradePS",     "DarknessPS", "ShadowMsPS", "OutlineGlowPS",
                                                                 "OutlineGlowMsPS", "FocusHalvePS", "FocusHalveMsPS", "FocusBokehPS", "FocusCombinePS", "FocusCombineMsPS", "ModelsPS",  "ModelsMsPS",   "DarknessMsPS", "BloomGatherPS", "BloomAcrossPS", "BloomDownPS", "ToneBloomPS"};
            const std::string source = std::string(MapLight::SurroundingHlsl) + ShaderSource;
            CompiledShaders compiled;
            for (int id = 0; id < ShaderCount && SUCCEEDED(compiled.result); ++id)
                compiled.result = D3DCompile(source.data(), source.size(), nullptr, nullptr, nullptr, Entries[id], id < MapPs ? "vs_4_0" : id >= ShadowMsPs ? "ps_5_0" : "ps_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &compiled.code[static_cast<std::size_t>(id)], nullptr);
            return compiled;
        }

    } // namespace

    // Compiling takes about half a second of one core, far too long for the presentation thread. Never destroyed, like the renderer.
    const std::shared_future<CompiledShaders>& ShadersCompiledAway() {
        static const auto* compiled = new std::shared_future<CompiledShaders>(std::async(std::launch::async, CompileShaders).share());
        return *compiled;
    }

} // namespace MatchLedger::FightView::Detail
