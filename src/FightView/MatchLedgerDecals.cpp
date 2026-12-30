#include "FightView/MatchLedgerDecals.h"

#include <algorithm>
#include <atomic>
#include <cmath>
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

        bool Apart(const auto& a, const auto& b) {
            return a.low.x > b.high.x || a.high.x < b.low.x || a.low.y > b.high.y || a.high.y < b.low.y || a.low.z > b.high.z || a.high.z < b.low.z;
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

            // Leaves the part of it below `most` along an axis, or above -most.
            void CutOff(std::size_t axis, float sign, float most) {
                const auto beyond = [&](const Corner& corner) { return corner.in[axis] * sign - most; };
                if (std::none_of(corners.begin(), corners.begin() + count, [&](const Corner& corner) { return beyond(corner) > 0; })) return;
                const Polygon whole = *this;
                count = 0;
                for (std::size_t i = 0; i < whole.count; ++i) {
                    const Corner& a = whole.corners[i];
                    const Corner& b = whole.corners[(i + 1) % whole.count];
                    const float beyondA = beyond(a), beyondB = beyond(b);
                    if (beyondA <= 0) Add(a);
                    if ((beyondA <= 0) != (beyondB <= 0)) Add(Between(a, b, beyondA / (beyondA - beyondB)));
                }
            }
        };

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

        // The box's middle plane, for one that isn't cut out of the map.
        std::vector<EffectLook::ParticleVertex> Square(const Box& box) {
            constexpr std::array<std::array<float, 2>, 6> Corners{{{-1, -1}, {-1, 1}, {1, 1}, {-1, -1}, {1, 1}, {1, -1}}};
            const Point at = PointOf(box.at), right = PointOf(box.axes[0]), up = PointOf(box.axes[1]);
            std::vector<EffectLook::ParticleVertex> out;
            for (const auto& [across, along] : Corners) {
                const Point place = at + right * (across * box.half[0]) + up * (along * box.half[1]);
                out.push_back({{place.x, place.y, place.z}, {0.5f + across / 2, 0.5f - along / 2, 1, 0}, {1, 1, 1, 1}, {1, 1, 1, 1}, {right.x, right.y, right.z}, {-up.x, -up.y, -up.z}, 0});
            }
            return out;
        }
    } // namespace

    Surfaces::Surfaces(const MapLook::Scene& scene) {
        std::size_t corners = 0;
        for (const MapLook::Draw& draw : scene.draws)
            if (draw.takesDecals) corners += draw.indexCount;
        triangles_.reserve(corners / 3);
        for (const MapLook::Draw& draw : scene.draws) {
            if (!draw.takesDecals || draw.indexCount == 0) continue;
            const auto source = std::span(scene.indices).subspan(draw.firstIndex, draw.indexCount);
            const auto [least, most] = std::ranges::minmax(source);
            const std::uint32_t moved = static_cast<std::uint32_t>(vertices_.size()) - least;
            for (std::uint32_t index = least; index <= most; ++index) {
                const MapLook::Vertex& from = scene.vertices[static_cast<std::size_t>(static_cast<std::int64_t>(draw.baseVertex) + index)];
                Vertex& vertex = vertices_.emplace_back();
                std::ranges::copy(from.position, vertex.at);
                std::ranges::copy(from.normal, vertex.normal);
                std::ranges::copy(from.color, vertex.color);
            }
            // The game winds a face the other way round from its normal, but for a mirrored mesh's.
            const std::size_t second = draw.flipped ? 1 : 2;
            for (std::size_t i = 0; i + 2 < source.size(); i += 3)
                triangles_.push_back({source[i] + moved, source[i + second] + moved, source[i + 3 - second] + moved});
        }
        if (triangles_.empty()) return;
        vertices_.shrink_to_fit();
        PutNeighboursTogether();
        do {
            std::vector<Bounds> level;
            const std::size_t covered = levels_.empty() ? triangles_.size() : levels_.back().size();
            for (std::size_t i = 0; i < covered; ++i) {
                const Bounds one = levels_.empty() ? BoundsOf(triangles_[i]) : levels_.back()[i];
                if (i % Run == 0) level.push_back(one);
                Hold(level.back().low, level.back().high, PointOf(one.low));
                Hold(level.back().low, level.back().high, PointOf(one.high));
            }
            levels_.push_back(std::move(level));
        } while (levels_.back().size() > 1);
    }

    std::size_t Surfaces::Bytes() const {
        std::size_t bytes = vertices_.size() * sizeof(Vertex) + triangles_.size() * sizeof(Triangle);
        for (const auto& level : levels_)
            bytes += level.size() * sizeof(Bounds);
        return bytes;
    }

    Surfaces::Bounds Surfaces::BoundsOf(const Triangle& triangle) const {
        const Point first = PointOf(vertices_[triangle[0]].at);
        Bounds bounds{{first.x, first.y, first.z}, {first.x, first.y, first.z}};
        Hold(bounds.low, bounds.high, PointOf(vertices_[triangle[1]].at));
        Hold(bounds.low, bounds.high, PointOf(vertices_[triangle[2]].at));
        return bounds;
    }

    // Orders the triangles along a curve that fills the map's box, by the interleaved bits of their middles (a Morton code).
    void Surfaces::PutNeighboursTogether() {
        constexpr float Cells = 1024; // On each side.
        const auto spread = [](std::uint32_t cell) {
            cell = (cell | cell << 16) & 0x030000ff;
            cell = (cell | cell << 8) & 0x0300f00f;
            cell = (cell | cell << 4) & 0x030c30c3;
            return (cell | cell << 2) & 0x09249249;
        };
        Bounds whole = BoundsOf(triangles_.front());
        for (const Vertex& vertex : vertices_)
            Hold(whole.low, whole.high, PointOf(vertex.at));
        const float side = (std::max)({whole.high.x - whole.low.x, whole.high.y - whole.low.y, whole.high.z - whole.low.z, 1.0f});
        const auto cellOf = [&](float low, float high, float least) {
            const float across = ((low + high) / 2 - least) / side;
            return spread(static_cast<std::uint32_t>((std::min)(across * Cells, Cells - 1)));
        };

        std::vector<std::pair<std::uint32_t, std::uint32_t>> order(triangles_.size()); // Its code, and which.
        for (std::size_t i = 0; i < order.size(); ++i) {
            const Bounds bounds = BoundsOf(triangles_[i]);
            const std::uint32_t code = cellOf(bounds.low.x, bounds.high.x, whole.low.x) | cellOf(bounds.low.y, bounds.high.y, whole.low.y) << 1 | cellOf(bounds.low.z, bounds.high.z, whole.low.z) << 2;
            order[i] = {code, static_cast<std::uint32_t>(i)};
        }
        std::ranges::sort(order);
        std::vector<Triangle> ordered(triangles_.size());
        std::ranges::transform(order, ordered.begin(), [this](const auto& each) { return triangles_[each.second]; });
        triangles_ = std::move(ordered);
    }

    template<typename Visit>
    void Surfaces::Near(const Bounds& bounds, std::size_t level, std::size_t box, const Visit& visit) const {
        const Bounds& around = levels_[level][box];
        if (Apart(around, bounds)) return;
        const std::size_t first = box * Run;
        const std::size_t past = (std::min)(first + Run, level ? levels_[level - 1].size() : triangles_.size());
        for (std::size_t i = first; i < past; ++i) {
            if (level) {
                Near(bounds, level - 1, i, visit);
            } else if (!Apart(BoundsOf(triangles_[i]), bounds)) {
                visit(triangles_[i]);
            }
        }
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

        const auto cut = [&](const Triangle& triangle) {
            const std::array<const Vertex*, 3> corners{&vertices_[triangle[0]], &vertices_[triangle[1]], &vertices_[triangle[2]]};
            const std::array<Point, 3> places{PointOf(corners[0]->at), PointOf(corners[1]->at), PointOf(corners[2]->at)};
            const Point face = Cross(places[1] - places[0], places[2] - places[0]);
            if (Dot(face, outward) <= LeastFacing * Length(face)) return;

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
                    polygon.CutOff(axis, sign, box.half[axis]);
            for (std::size_t c = 2; c < polygon.count; ++c) {
                add(polygon.corners[0]);
                add(polygon.corners[c - 1]);
                add(polygon.corners[c]);
            }
        };
        if (!levels_.empty()) Near({{low.x, low.y, low.z}, {high.x, high.y, high.z}}, levels_.size() - 1, 0, cut);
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

    std::span<const Mark> Layer::Lay(std::span<const Effects::Placement> effects) {
        marks_.clear();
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
            if (!decal.flat && !surfaces_) {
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
                const Box box{placement.at, {Vec3{right.x, right.y, right.z}, up, forward}, half};
                kept.vertices = decal.flat ? Square(box) : surfaces_->Cut(box, decal);
                kept.cut = ++cutsMade_;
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
            mark.vertices = kept.vertices;
            mark.cut = kept.cut;
            mark.low = kept.low;
            mark.high = kept.high;
            marks_.push_back(std::move(mark));
        }
        std::erase_if(kept_, [](const auto& each) { return !each.second.shown; });
        return marks_;
    }
} // namespace MatchLedger::Decals
