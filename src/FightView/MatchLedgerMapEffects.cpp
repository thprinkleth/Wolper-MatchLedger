#include "FightView/MatchLedgerMapEffects.h"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <numbers>
#include <optional>
#include <span>
#include <unordered_map>
#include "Support/MatchLedgerMath.h"

namespace MatchLedger::MapEffects {
    namespace {
        // Seconds the map's effects have run when the match's clock starts: past any particle's life, so all are settled.
        constexpr float SettledFor = 60;
        // Short of Effects' "never stops", so that a particle made to live until its effect stops lives on.
        constexpr float UntilItGoes = 1e7f;
        // How far from its place an effect not read yet may reach, in engine units.
        constexpr float UnknownReach = 2000;
        // An effect this small for its distance is about two pixels across in a view 1920 wide.
        constexpr float SmallestShare = 0.002f;

        struct Placed {
            Effects::SystemId system = 0;
            MapLook::Emitter emitter;
        };

        // A read system's, at a scale of 1.
        struct Extent {
            float reach = 0;    // From its place.
            float farthest = 0; // Past this distance from the eye every emitter is culled; 0 for none culled so.
        };

        // The last time an emitter ran, on the match's clock.
        struct Run {
            float from = -SettledFor;
            std::optional<float> until;
            int team = 0; // Whose, where the match decides it.
        };

        // None for one the map's gates have not switched on yet.
        std::optional<Run> LastRun(const MapLook::Emitter& emitter, std::span<const Playback::GateChange> gates, float clock) {
            if (emitter.runs == MapLook::Runs::Always) return Run{};
            const bool whileOpen = emitter.runs == MapLook::Runs::GateOpen;
            std::optional<Run> run;
            if (!whileOpen) run.emplace();
            for (const auto& change : gates) {
                if (change.at > clock) break;
                if (change.kind != emitter.gate) continue;
                if (change.open == whileOpen) {
                    run = Run{(std::max)(change.at, -SettledFor), std::nullopt, change.team};
                } else if (run && change.at > run->from) {
                    run->until = change.at;
                } else {
                    run.reset();
                }
            }
            return run;
        }

        std::mutex mutex;
        std::string usedMap;
        std::vector<Placed> placed;
        std::unordered_map<Effects::SystemId, Extent> extents;

        float Distance(const Effects::Vec3& a, const Effects::Vec3& b) {
            return Math::Distance({a.x, a.y, a.z}, {b.x, b.y, b.z});
        }

        // Played over a loop's worth of moments, the farthest any particle reaches with its size.
        float ReachOf(const Effects::System& system, Effects::Placement placement) {
            constexpr float Moments[] = {0, 0.8f, 1.7f, 2.9f, 4.1f};
            float reach = 0;
            Effects::Frame frame;
            placement.at = {};
            placement.scale = 1;
            placement.stretch = {1, 1, 1};
            placement.activeFor = UntilItGoes;
            for (const float moment : Moments) {
                placement.age = SettledFor + moment;
                frame.Clear();
                Effects::Simulate(system, placement, nullptr, frame);
                for (const auto& batch : frame.batches) {
                    const Effects::Emitter& emitter = system.emitters[static_cast<std::size_t>(batch.emitter)];
                    for (std::uint32_t i = batch.first; i < batch.first + batch.count; ++i) {
                        if (emitter.kind == Effects::Kind::Mesh) {
                            const auto& mesh = frame.meshes[i];
                            float scale = 0;
                            for (int column = 0; column < 3; ++column)
                                scale = (std::max)(scale, std::hypot(mesh.transform[0][column], mesh.transform[1][column], mesh.transform[2][column]));
                            const float radius = emitter.mesh >= 0 ? system.meshes[static_cast<std::size_t>(emitter.mesh)].radius : 0;
                            reach = (std::max)(reach, Distance({mesh.transform[0][3], mesh.transform[1][3], mesh.transform[2][3]}, placement.at) + radius * scale);
                        } else if (emitter.kind == Effects::Kind::Sprite) {
                            const auto& sprite = frame.sprites[i];
                            reach = (std::max)(reach, Distance(sprite.at, placement.at) + (std::max)(sprite.width, sprite.height));
                        } else {
                            const auto& point = frame.points[i];
                            reach = (std::max)(reach, Distance(point.at, placement.at) + point.halfWidth);
                        }
                    }
                }
            }
            return reach;
        }

        Extent ExtentOf(const Effects::System& system, const Effects::Placement& placement) {
            Extent extent{ReachOf(system, placement)};
            for (const Effects::Emitter& emitter : system.emitters) {
                if (!emitter.farCulled) return {extent.reach, 0};
                extent.farthest = (std::max)(extent.farthest, emitter.farCull);
            }
            return extent;
        }
    } // namespace

    void UseMap(const std::string& map, std::vector<MapLook::Emitter> emitters) {
        std::scoped_lock lock(mutex);
        usedMap = map;
        placed.clear();
        extents.clear();
        placed.reserve(emitters.size());
        std::vector<Effects::Placed> systems;
        for (auto& emitter : emitters) {
            placed.push_back({Effects::Intern(emitter.system), std::move(emitter)});
            systems.push_back({placed.back().system, 1});
        }

        // Read ahead once the tool has nothing else to do; one coming into view is asked for in turn.
        Effects::Request(systems, GameFiles::Priority::Idle);
    }

    void Place(const std::string& map, const FightView::Camera& camera, double clock, std::span<const Playback::GateChange> gates, int viewersTeam, bool mayLoad, std::vector<Effects::Placement>& out) {
        std::scoped_lock lock(mutex);
        if (map != usedMap || placed.empty()) return;
        const Position eyeAt = FightView::EyeOf(camera);
        const Effects::Vec3 eye{static_cast<float>(eyeAt.x), static_cast<float>(eyeAt.y), static_cast<float>(eyeAt.z)};
        // Through eyes the view looks along yaw and pitch; from outside, back at its target.
        const float toward = camera.firstPerson ? 1.0f : -1.0f, flat = std::cos(camera.pitch);
        const Effects::Vec3 forward{toward * flat * std::cos(camera.yaw), toward * flat * std::sin(camera.yaw), toward * std::sin(camera.pitch)};
        // The view's corners, in a view no taller than it is wide.
        const float halfAcross = camera.fieldOfView * 0.5f * std::numbers::pi_v<float> / 180;
        const float corner = std::atan(std::tan(halfAcross) * std::numbers::sqrt2_v<float>);
        for (std::size_t index = 0; index < placed.size(); ++index) {
            const Placed& each = placed[index];
            const MapLook::Emitter& emitter = each.emitter;
            const Effects::Vec3 at{emitter.at[0], emitter.at[1], emitter.at[2]};
            const float distance = Distance(at, eye);
            const auto known = extents.find(each.system);
            if (known != extents.end() && known->second.farthest > 0 && distance > known->second.farthest) continue;
            const float reach = (known != extents.end() ? known->second.reach : UnknownReach) * emitter.scale * *std::max_element(emitter.stretch.begin(), emitter.stretch.end());
            if (distance > reach) {
                if (reach < distance * SmallestShare) continue;
                const float along = ((at.x - eye.x) * forward.x + (at.y - eye.y) * forward.y + (at.z - eye.z) * forward.z) / distance;
                if (std::acos(std::clamp(along, -1.0f, 1.0f)) > corner + std::asin(reach / distance)) continue;
            }
            const auto loaded = Effects::Read(each.system);
            if (loaded.status == Effects::Status::Missing) continue;
            if (loaded.status == Effects::Status::Loading && mayLoad) {
                const Effects::Placed asked{each.system, 1};
                Effects::Request(std::span(&asked, 1));
            }
            const auto run = LastRun(emitter, gates, static_cast<float>(clock));
            if (!run) continue;
            Effects::Placement placement;
            placement.system = each.system;
            placement.at = at;
            placement.forward = {emitter.forward[0], emitter.forward[1], emitter.forward[2]};
            placement.up = {emitter.up[0], emitter.up[1], emitter.up[2]};
            placement.age = static_cast<float>(clock) - run->from;
            placement.activeFor = run->until ? *run->until - run->from : UntilItGoes;
            if (run->until && loaded.system && Effects::Over(*loaded.system, placement.age, placement.activeFor)) continue;
            placement.scale = emitter.scale;
            placement.stretch = {emitter.stretch[0], emitter.stretch[1], emitter.stretch[2]};
            placement.seed = static_cast<std::uint32_t>(index) * 2654435761u ^ 0x6d2b79f5u;
            const int team = run->team ? run->team : emitter.taskForce;
            placement.relation = team && viewersTeam > 0 && team != viewersTeam ? Effects::Relation::Enemy : Effects::Relation::Friendly;
            if (loaded.system && known == extents.end()) extents.emplace(each.system, ExtentOf(*loaded.system, placement));
            placement.fromEye = distance;
            out.push_back(placement);
        }
    }

    void Release() {
        std::scoped_lock lock(mutex);
        usedMap.clear();
        placed = {};
        extents = {};
    }
} // namespace MatchLedger::MapEffects
