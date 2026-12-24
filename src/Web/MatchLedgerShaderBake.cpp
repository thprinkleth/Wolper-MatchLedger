// The browser build's HLSL bake (wolper_web_hlsl_pack): runs every piece of the 3D view's shader setup with D3DCompile
// recording what it is asked, and writes that out for the Windows build host's compiler. node <this>.js <out.json>
//
// The vertex shaders made for the game's pixel shaders are asked for one input at a time, over every input their
// generators tell apart, which gives each template every expression it can be asked for (runtime/src/Web/D3D11/Hlsl.cpp).
// Their generators live in anonymous namespaces, so their sources are compiled here as part of this one.
#include "Assets/MatchLedgerChampionLook.cpp"
#include "FightView/MatchLedgerEffectLook.cpp"
#include "FightView/MatchLedgerEffectsGpu.cpp"

#include <initializer_list>
#include <string>
#include <vector>

#include "FightView/MatchLedgerFightViewInternal.h"
#include "FightView/MatchLedgerMapLookInternal.h"
#include "src/Web/D3D11/D3D11Web.h"

namespace {
    // The semantics and indices the game's pixel shaders read, and one no generator names, for their fallbacks.
    std::vector<MatchLedger::GameShaders::ShaderInput> EveryInput() {
        std::vector<MatchLedger::GameShaders::ShaderInput> inputs;
        for (const char* semantic : {"TEXCOORD", "COLOR", "NORMAL"}) {
            for (unsigned index = 0; index < 16; ++index) {
                for (const std::uint8_t used : {std::uint8_t{0}, std::uint8_t{0xf}})
                    inputs.push_back({semantic, index, index, used});
            }
        }
        return inputs;
    }
} // namespace

int main(int argc, char** argv) {
    using namespace MatchLedger;
    if (argc < 2) return 1;
    D3D11Web::RecordShaderRequests();
    FightView::Detail::ShadersCompiledAway().get();
    EffectsGpu::CompiledAway().get();
    MapLook::Detail::Effects();
    for (const GameShaders::ShaderInput& input : EveryInput()) {
        const std::vector<GameShaders::ShaderInput> one{input};
        for (const MapLook::Light light : {MapLook::Light::None, MapLook::Light::Vertex, MapLook::Light::Texture, MapLook::Light::Place})
            MapLook::Detail::CompileVertexShader(one, light);
        for (const bool mesh : {false, true})
            EffectLook::VertexShaderFor(one, mesh);
        for (const bool lit : {false, true})
            for (const bool seeThrough : {false, true})
                ChampionLook::VertexShaderFor(one, lit, seeThrough);
    }
    return D3D11Web::WriteShaderRequests(argv[1]) ? 0 : 1;
}
