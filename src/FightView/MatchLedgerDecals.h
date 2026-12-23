#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>
#include "FightView/MatchLedgerEffects.h"

namespace MatchLedger::MapLook {
    struct Scene;
}

// The decals of a picture: what shots and explosions leave on the map, and what abilities show on the ground. Each is
// cut out of the map's own triangles, as the engine cuts it out of what it touches, so it lies over steps and edges and on
// nothing that isn't the map. EffectsGpu draws them.
namespace MatchLedger::Decals {
    // One decal of a picture.
    struct Mark {
        std::shared_ptr<const Effects::System> system;
        int material = 0; // In its look's.
        float age = 0;
        std::optional<float> opacity; // Set while it fades because its effect stopped.
        std::uint32_t firstVertex = 0;
        std::uint32_t vertexCount = 0; // Three to a triangle.
        Effects::Vec3 low, high;       // The box around them, in engine units.
    };

    struct Picture {
        std::vector<Mark> marks; // The later ones over the earlier.
        std::vector<EffectLook::ParticleVertex> vertices;
        std::uint64_t version = 0; // Another one whenever the vertices are.
    };

    // What a decal covers: its middle, and the axes of its picture (to the right, up, and into the surface), each with half
    // its size along it. Engine units.
    struct Box {
        Effects::Vec3 at;
        std::array<Effects::Vec3, 3> axes;
        std::array<float, 3> half{};
    };

    // What decals can lie on (MapLook::Draw::takesDecals), kept after the scene is gone.
    class Surfaces {
    public:
        explicit Surfaces(const MapLook::Scene& scene);
        // What a decal with this box shows, three corners a triangle.
        [[nodiscard]] std::vector<EffectLook::ParticleVertex> Cut(const Box& box, const Effects::Decal& decal) const;
        [[nodiscard]] std::size_t Bytes() const;

    private:
        struct Vertex {
            float at[3];
            std::int8_t normal[4];
            std::uint8_t color[4];
        };

        // Three vertices, in the order in which their face's cross product points out of the surface.
        using Triangle = std::array<std::uint32_t, 3>;

        struct Bounds {
            Effects::Vec3 low, high;
        };

        static constexpr std::size_t Run = 16;

        [[nodiscard]] Bounds BoundsOf(const Triangle& triangle) const;
        void PutNeighboursTogether();
        // Calls `visit` with each triangle whose bounds touch these, from one of the boxes of a level down.
        template<typename Visit>
        void Near(const Bounds& bounds, std::size_t level, std::size_t box, const Visit& visit) const;

        std::vector<Vertex> vertices_;
        std::vector<Triangle> triangles_; // Those near each other on the map near each other here.
        // The first level's boxes are each around a run of triangles, and those of the next around a run of these, up to a
        // level of one.
        std::vector<std::vector<Bounds>> levels_;
    };

    // Turns an effect's placement into that of a decal it brings: straight down, its picture turned with the effect
    // (UTgSpecialFx::ActivateDecal). Every decal's forward points into the surface, and its up to its picture's top.
    void LayUnder(Effects::Placement& placement);

    // The decals of one view. Presentation thread.
    class Layer {
    public:
        // The map that is shown now. Its surfaces are read on a worker, which holds the scene until then.
        void UseMap(std::shared_ptr<const MapLook::Scene> scene);
        void Forget();
        // True once, when the surfaces a picture was without have been read.
        [[nodiscard]] bool Arrived();
        // The decals among a picture's effects. It stays as it is until the next call.
        const Picture& Lay(std::span<const Effects::Placement> effects);

    private:
        struct Reading;
        // Which decal, and where: its middle, forward and up, and its scale.
        using Key = std::pair<Effects::SystemId, std::array<float, 10>>;
        // Its triangles, kept from picture to picture while it lies where it was.
        struct Kept {
            std::vector<EffectLook::ParticleVertex> vertices;
            Effects::Vec3 low, high;  // The box around them.
            std::uint64_t number = 0; // Its own.
            bool shown = false;       // In the picture laid now.
        };

        std::shared_ptr<Reading> reading_;
        std::shared_ptr<const Surfaces> surfaces_;
        bool owed_ = false;
        std::map<Key, Kept> kept_;
        std::uint64_t cutsMade_ = 0;
        std::vector<const Kept*> laid_;                    // This picture's, in its order.
        std::vector<std::uint64_t> numbers_, lastNumbers_; // Theirs, and those its vertices were put together of.
        Picture picture_;
    };
} // namespace MatchLedger::Decals
