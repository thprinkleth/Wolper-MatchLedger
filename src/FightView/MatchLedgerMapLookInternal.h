#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "Assets/MatchLedgerGameShaders.h"
#include "Assets/MatchLedgerPackageObjects.h"
#include "FightView/MatchLedgerMapLook.h"
#include "Support/MatchLedgerGlb.h"
#include "ext/json.hpp"

namespace MatchLedger::MapLook::Detail {

    using Json = nlohmann::json;

    // Vertex light is at most this bright, as a multiple of white.
    inline constexpr float LightRange = 32.0f;

    // A row-vector world matrix from the tool, as a transform in the game's axes.
    struct Placement {
        double linear[3][3]{};
        double offset[3]{};
        double cofactor[3][3]{};
        bool flipped = false;

        [[nodiscard]] std::array<float, 3> Apply(const float* p) const {
            std::array<float, 3> out{};
            for (int r = 0; r < 3; ++r) {
                out[r] = static_cast<float>(linear[r][0] * p[0] + linear[r][1] * p[1] + linear[r][2] * p[2] + offset[r]);
            }
            return out;
        }
    };

    std::optional<std::array<double, 16>> ReadMatrix(const Json& value);
    std::array<double, 16> Multiply(const std::array<double, 16>& a, const std::array<double, 16>& b);
    Placement MakePlacement(const std::array<double, 16>& view);

    std::optional<PackageObjects::Mesh> MeshFromGlb(const Glb::File& glb, std::vector<std::string>& sectionMaterials);
    void BakeVertices(std::vector<Vertex>& vertices, const PackageObjects::Mesh& mesh, const Placement& placement, const PackageObjects::Component* component, Light light);

    std::optional<std::vector<std::uint8_t>> CompileVertexShader(const std::vector<GameShaders::ShaderInput>& inputs, Light light);
    const EffectShaders* Effects();

} // namespace MatchLedger::MapLook::Detail
