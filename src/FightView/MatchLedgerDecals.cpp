#include "FightView/MatchLedgerDecals.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <iterator>
#include "Assets/MatchLedgerGameFiles.h"
#include "FightView/MatchLedgerMapLook.h"
#include "Support/MatchLedgerMath.h"

namespace MatchLedger::Decals {
    namespace {
        using Effects::Vec3;
        using Math::Cross;
        using Math::Dot;
        using Math::Length;
        using Math::Normalized;
        using Point = Math::Vec3;

        Point PointOf(const Vec3& v) {
            return {v.x, v.y, v.z};
        }

        Point PointOf(const float (&v)[3]) {
            return {v[0], v[1], v[2]};
        }

        // Grows a box to hold a point.
        void Hold(Vec3& low, Vec3& high, Point at) {
            low = {(std::min)(low.x, at.x), (std::min)(low.y, at.y), (std::min)(low.z, at.z)};
            high = {(std::max)(high.x, at.x), (std::max)(high.y, at.y), (std::max)(high.z, at.z)};
        }

        bool Apart(const Vec3& low, const Vec3& high, Point otherLow, Point otherHigh) {
            return low.x > otherHigh.x || high.x < otherLow.x || low.y > otherHigh.y || high.y < otherLow.y || low.z > otherHigh.z || high.z < otherLow.z;
        }

        struct Corner {
            std::array<float, 3> in{}; // From the decal's middle, along its axes.
            Point normal;
            std::array<float, 4> color{};
        };

        Corner Between(const Corner& a, const Corner& b, float share) {
            Corner corner;
            for (std::size_t i = 0; i < 3; ++i)
                corner.in[i] = a.in[i] + (b.in[i] - a.in[i]) * share;
            corner.normal = Lerp(a.normal, b.normal, share);
            for (std::size_t i = 0; i < 4; ++i)
                corner.color[i] = a.color[i] + (b.color[i] - a.color[i]) * share;
            return corner;
        }

        // A triangle with a corner more for each side of the box that cuts one off.
        struct Polygon {
            std::array<Corner, 9> corners;
            std::size_t count = 0;

            void Add(const Corner& corner) {
                if (count < corners.size()) corners[count++] = corner;
            }
        };

        // Keeps the part of it below `most` along an axis, or above -most.
        Polygon Below(const Polygon& polygon, std::size_t axis, float sign, float most) {
            Polygon kept;
            for (std::size_t i = 0; i < polygon.count; ++i) {
                const Corner& a = polygon.corners[i];
                const Corner& b = polygon.corners[(i + 1) % polygon.count];
                const float beyondA = a.in[axis] * sign - most;
                const float beyondB = b.in[axis] * sign - most;
                if (beyondA <= 0) kept.Add(a);
                if ((beyondA <= 0) != (beyondB <= 0)) kept.Add(Between(a, b, beyondA / (beyondA - beyondB)));
            }
            return kept;
        }

        // Whether a decal shows at this age, fading once its effect has stopped (UTgSpecialFx::InitDecalFadeOut).
        bool Shows(const Effects::Decal& decal, const Effects::Placement& placement, std::optional<float>& opacity) {
            if (placement.age < 0) return false;
            if (decal.lifetime > 0) return placement.age < decal.lifetime;
            const float stopped = placement.age - placement.activeFor;
            if (stopped < 0) return true;
            if (stopped >= decal.fadeOut) return false;
            opacity = 1 - stopped / decal.fadeOut;
            return true;
        }
    } // namespace

    Surfaces::Surfaces(const MapLook::Scene& scene) {
        constexpr std::uint32_t PatchIndices = 64 * 3;
        std::map<std::uint32_t, std::uint32_t> copied; // Where a draw's indices are here, which its mesh's placements share.
        for (const MapLook::Draw& draw : scene.draws) {
            if (!draw.takesDecals || draw.indexCount == 0) continue;
            const auto source = std::span(scene.indices).subspan(draw.firstIndex, draw.indexCount);
            const auto [least, most] = std::ranges::minmax(source);
            const auto [range, added] = copied.try_emplace(draw.firstIndex, static_cast<std::uint32_t>(indices_.size()));
            if (added) std::ranges::transform(source, std::back_inserter(indices_), [least = least](std::uint32_t index) { return index - least; });

            Placed placed;
            placed.center = {draw.center[0], draw.center[1], draw.center[2]};
            placed.radius = draw.radius;
            placed.firstVertex = static_cast<std::uint32_t>(vertices_.size());
            placed.firstPatch = static_cast<std::uint32_t>(patches_.size());
            placed.flipped = draw.flipped;
            for (std::uint32_t index = least; index <= most; ++index) {
                const MapLook::Vertex& from = scene.vertices[static_cast<std::size_t>(static_cast<std::int64_t>(draw.baseVertex) + index)];
                Vertex& vertex = vertices_.emplace_back();
                std::ranges::copy(from.position, vertex.at);
                std::ranges::copy(from.normal, vertex.normal);
                std::ranges::copy(from.color, vertex.color);
            }
            for (std::uint32_t first = 0; first < draw.indexCount; first += PatchIndices) {
                Patch patch;
                patch.firstIndex = range->second + first;
                patch.indexCount = (std::min)(PatchIndices, draw.indexCount - first);
                const Vertex* vertices = vertices_.data() + placed.firstVertex;
                const Point start = PointOf(vertices[indices_[patch.firstIndex]].at);
                patch.low = patch.high = {start.x, start.y, start.z};
                for (std::uint32_t i = 1; i < patch.indexCount; ++i)
                    Hold(patch.low, patch.high, PointOf(vertices[indices_[patch.firstIndex + i]].at));
                patches_.push_back(patch);
            }
            placed.patchCount = static_cast<std::uint32_t>(patches_.size()) - placed.firstPatch;
            placed_.push_back(placed);
        }
        vertices_.shrink_to_fit();
        indices_.shrink_to_fit();
        patches_.shrink_to_fit();
        placed_.shrink_to_fit();
    }

    std::size_t Surfaces::Bytes() const {
        return vertices_.size() * sizeof(Vertex) + indices_.size() * sizeof(std::uint32_t) + patches_.size() * sizeof(Patch) + placed_.size() * sizeof(Placed);
    }

    std::vector<EffectLook::ParticleVertex> Surfaces::Cut(const Box& box, const Effects::Decal& decal) const {
        // Where a decal starts to go as a surface turns away from it and where it is gone (its BlendRange), as cosines: 45
        // and 0 degrees for one of an effect that goes on, 70 and 1 for the others.
        const float gone = decal.lifetime > 0 ? 0.342020f : 0.707107f;
        const float whole = decal.lifetime > 0 ? 0.999848f : 1.0f;
        constexpr float LeastFacing = 0.001f;

        const Point at = PointOf(box.at);
        const std::array<Point, 3> axes{PointOf(box.axes[0]), PointOf(box.axes[1]), PointOf(box.axes[2])};
        const Point outward = axes[2] * -1.0f;
        Point reach{};
        for (std::size_t axis = 0; axis < 3; ++axis)
            reach = reach + Point{std::abs(axes[axis].x), std::abs(axes[axis].y), std::abs(axes[axis].z)} * box.half[axis];
        const Point low = at - reach, high = at + reach;
        const float radius = std::hypot(box.half[0], box.half[1], box.half[2]);

        std::vector<EffectLook::ParticleVertex> out;
        const auto add = [&](const Corner& corner) {
            const Point place = at + axes[0] * corner.in[0] + axes[1] * corner.in[1] + axes[2] * corner.in[2];
            const Point normal = Normalized(corner.normal, outward);
            const Point right = axes[0] - normal * Dot(axes[0], normal);
            const Point down = normal * Dot(axes[1], normal) - axes[1];
            const float facing = std::clamp((Dot(outward, normal) - gone) / (whole - gone), 0.0f, 1.0f);
            EffectLook::ParticleVertex vertex{};
            vertex.position[0] = place.x;
            vertex.position[1] = place.y;
            vertex.position[2] = place.z;
            vertex.uv[0] = 0.5f + corner.in[0] / (2 * box.half[0]);
            vertex.uv[1] = 0.5f - corner.in[1] / (2 * box.half[1]);
            vertex.uv[2] = facing;
            vertex.uv[3] = corner.in[2];
            std::ranges::copy(corner.color, vertex.color);
            std::ranges::fill(vertex.dynamic, 1.0f);
            vertex.right[0] = right.x;
            vertex.right[1] = right.y;
            vertex.right[2] = right.z;
            vertex.up[0] = down.x;
            vertex.up[1] = down.y;
            vertex.up[2] = down.z;
            out.push_back(vertex);
        };

        for (const Placed& placed : placed_) {
            const Point apart = PointOf(placed.center) - at;
            if (Dot(apart, apart) > (placed.radius + radius) * (placed.radius + radius)) continue;
            const Vertex* vertices = vertices_.data() + placed.firstVertex;
            for (const Patch& patch : std::span(patches_).subspan(placed.firstPatch, placed.patchCount)) {
                if (Apart(patch.low, patch.high, low, high)) continue;
                for (std::uint32_t i = patch.firstIndex; i < patch.firstIndex + patch.indexCount; i += 3) {
                    // The game winds a face the other way round from its normal, but for a mirrored mesh's.
                    std::array<const Vertex*, 3> corners{vertices + indices_[i], vertices + indices_[i + 1], vertices + indices_[i + 2]};
                    if (!placed.flipped) std::swap(corners[1], corners[2]);
                    const std::array<Point, 3> places{PointOf(corners[0]->at), PointOf(corners[1]->at), PointOf(corners[2]->at)};
                    const Point face = Cross(places[1] - places[0], places[2] - places[0]);
                    if (Dot(face, outward) <= LeastFacing * Length(face)) continue;

                    Polygon polygon;
                    for (std::size_t c = 0; c < 3; ++c) {
                        const Point from = places[c] - at;
                        Corner corner;
                        corner.in = {Dot(from, axes[0]), Dot(from, axes[1]), Dot(from, axes[2])};
                        corner.normal = Normalized({static_cast<float>(corners[c]->normal[0]), static_cast<float>(corners[c]->normal[1]), static_cast<float>(corners[c]->normal[2])}, outward);
                        for (std::size_t channel = 0; channel < 4; ++channel)
                            corner.color[channel] = decal.surfaceColor ? static_cast<float>(corners[c]->color[channel]) / 255 : 1.0f;
                        polygon.Add(corner);
                    }
                    for (std::size_t axis = 0; axis < 3 && polygon.count; ++axis)
                        for (const float sign : {1.0f, -1.0f})
                            polygon = Below(polygon, axis, sign, box.half[axis]);
                    for (std::size_t c = 2; c < polygon.count; ++c) {
                        add(polygon.corners[0]);
                        add(polygon.corners[c - 1]);
                        add(polygon.corners[c]);
                    }
                }
            }
        }
        return out;
    }

    void LayUnder(Effects::Placement& placement) {
        const float across = std::clamp(placement.forward.y, -1.0f, 1.0f);
        placement.up = {across, -std::copysign(std::sqrt(1 - across * across), placement.forward.x), 0};
        placement.forward = {0, 0, -1};
    }

    struct Layer::Reading {
        std::shared_ptr<const Surfaces> surfaces;
        std::atomic<bool> done{false};
    };

    void Layer::UseMap(std::shared_ptr<const MapLook::Scene> scene) {
        Forget();
        reading_ = std::make_shared<Reading>();
        GameFiles::RunAside([reading = reading_, scene = std::move(scene)] {
            reading->surfaces = std::make_shared<const Surfaces>(*scene);
            reading->done.store(true, std::memory_order_release);
        });
    }

    void Layer::Forget() {
        reading_.reset();
        GameFiles::FreeInBackground(std::move(surfaces_));
        surfaces_.reset();
        kept_.clear();
        owed_ = false;
    }

    bool Layer::Arrived() {
        if (!reading_ || !reading_->done.load(std::memory_order_acquire)) return false;
        surfaces_ = std::move(reading_->surfaces);
        reading_.reset();
        return std::exchange(owed_, false);
    }

    const Picture& Layer::Lay(std::span<const Effects::Placement> effects) {
        picture_.marks.clear();
        laid_.clear();
        numbers_.clear();
        for (auto& [key, kept] : kept_)
            kept.shown = false;

        for (const Effects::Placement& placement : effects) {
            const auto loaded = Effects::Read(placement.system);
            if (!loaded.system || !loaded.system->decal) continue;
            const Effects::Decal& decal = *loaded.system->decal;
            Mark mark;
            if (!Shows(decal, placement, mark.opacity)) continue;
            mark.material = static_cast<int>(placement.relation);
            if (loaded.system->look->materials[static_cast<std::size_t>(mark.material)].shadings[static_cast<std::size_t>(EffectLook::Factory::Decal)] < 0) continue;
            if (!surfaces_) {
                owed_ = true;
                continue;
            }

            const Vec3 &forward = placement.forward, &up = placement.up;
            const Key key{placement.system, {placement.at.x, placement.at.y, placement.at.z, forward.x, forward.y, forward.z, up.x, up.y, up.z, placement.scale}};
            const std::array<float, 3> half{decal.width / 2 * placement.scale, decal.height / 2 * placement.scale, decal.thickness / 2};
            auto [found, added] = kept_.try_emplace(key);
            Kept& kept = found->second;
            if (added) {
                const Point right = Cross(PointOf(up), PointOf(forward));
                kept.vertices = surfaces_->Cut({placement.at, {Vec3{right.x, right.y, right.z}, up, forward}, half}, decal);
                kept.number = ++cutsMade_;
                if (!kept.vertices.empty()) {
                    const Point start = PointOf(kept.vertices.front().position);
                    kept.low = kept.high = {start.x, start.y, start.z};
                }
                for (const EffectLook::ParticleVertex& vertex : kept.vertices)
                    Hold(kept.low, kept.high, PointOf(vertex.position));
            }
            kept.shown = true;
            if (kept.vertices.empty()) continue;
            mark.system = loaded.system;
            mark.age = placement.age;
            mark.low = kept.low;
            mark.high = kept.high;
            mark.vertexCount = static_cast<std::uint32_t>(kept.vertices.size());
            if (!picture_.marks.empty()) mark.firstVertex = picture_.marks.back().firstVertex + picture_.marks.back().vertexCount;
            picture_.marks.push_back(std::move(mark));
            laid_.push_back(&kept);
            numbers_.push_back(kept.number);
        }

        if (numbers_ != lastNumbers_) {
            picture_.vertices.clear();
            for (const Kept* kept : laid_)
                picture_.vertices.insert(picture_.vertices.end(), kept->vertices.begin(), kept->vertices.end());
            ++picture_.version;
            std::swap(numbers_, lastNumbers_);
        }
        std::erase_if(kept_, [](const auto& each) { return !each.second.shown; });
        return picture_;
    }
} // namespace MatchLedger::Decals
