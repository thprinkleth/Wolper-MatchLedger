#include "FightView/MatchLedgerFightViewInternal.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace MatchLedger::FightView {
    namespace Detail {
        float AcrossScale(float degrees) {
            return 1 / std::tan(degrees * RadiansPerDegree * 0.5f);
        }

        EyeFrame FrameOf(const Camera& camera, float farPlane) {
            const Float3 target = ToMap(camera.target);
            const float reach = camera.distance * MetresPerUnit, flat = std::cos(camera.pitch);
            const Float3 along{flat * std::cos(camera.yaw), std::sin(camera.pitch), flat * std::sin(camera.yaw)};
            EyeFrame frame;
            frame.eye = camera.firstPerson ? target : Float3{target.x + reach * along.x, target.y + reach * along.y, target.z + reach * along.z};
            frame.back = camera.firstPerson ? Float3{-along.x, -along.y, -along.z} : Normalized(frame.eye - target);
            frame.right = Normalized(Cross({0, 1, 0}, frame.back));
            frame.up = Cross(frame.back, frame.right);
            if (camera.firstPerson && camera.roll != 0) {
                // As the engine's roll turns a view: its up toward its right.
                const float c = std::cos(camera.roll), s = std::sin(camera.roll);
                const Float3 right = frame.right, up = frame.up;
                frame.right = {right.x * c - up.x * s, right.y * c - up.y * s, right.z * c - up.z * s};
                frame.up = {right.x * s + up.x * c, right.y * s + up.y * c, right.z * s + up.z * c};
            }

            frame.nearPlane = camera.firstPerson ? EyesNearPlane : NearPlane;
            frame.farPlane = farPlane;
            frame.scale = AcrossScale(camera.fieldOfView);
            return frame;
        }

        Matrix WorldToClip(const EyeFrame& frame, float aspect) {
            const float depth = frame.farPlane / (frame.nearPlane - frame.farPlane);
            Matrix result;
            const float rows[3][4] = {{frame.right.x, frame.right.y, frame.right.z, -Dot(frame.right, frame.eye)}, {frame.up.x, frame.up.y, frame.up.z, -Dot(frame.up, frame.eye)}, {frame.back.x, frame.back.y, frame.back.z, -Dot(frame.back, frame.eye)}};
            for (int column = 0; column < 4; ++column) {
                result.m[0][column] = rows[0][column] * frame.scale;
                result.m[1][column] = rows[1][column] * frame.scale * aspect;
                result.m[2][column] = rows[2][column] * depth + (column == 3 ? frame.nearPlane * depth : 0);
                result.m[3][column] = -rows[2][column];
            }
            return result;
        }

        Matrix WorldToClip(const Camera& camera, float aspect) {
            return WorldToClip(FrameOf(camera), aspect);
        }

        // A stage of a load: its seconds, the mean over seven maps at 172 frames a second, and how far
        // through it the clock alone may carry the bar, for what nothing measures. The rest takes a
        // measure, or the end of the stage. The tool's reports on an export come in lumps with long
        // silences between them, at the start on some maps and after the first few on others.

        void PlaceShadow(CasterConstants& constants, Float3 middle, Float3 along, float reach) {
            const Float3 side = Normalized(Cross(std::abs(along.y) < 0.99f ? Float3{0, 1, 0} : Float3{1, 0, 0}, along)), up = Cross(along, side);
            const Float3 axes[3] = {side, up, along};
            const float spans[3] = {reach, reach, 2 * reach}, starts[3] = {0, 0, 0.5f};
            const Float3 corner{middle.x - along.x * reach, middle.y - along.y * reach, middle.z - along.z * reach};
            for (int axis = 0; axis < 3; ++axis) {
                const float in[4] = {axes[axis].x / spans[axis], axes[axis].y / spans[axis], axes[axis].z / spans[axis], starts[axis] - Dot(axes[axis], middle) / spans[axis]};
                std::copy(in, in + 4, constants.worldToShadow.m[axis]);
                constants.shadowToWorld.m[0][axis] = axes[axis].x * spans[axis];
                constants.shadowToWorld.m[1][axis] = axes[axis].y * spans[axis];
                constants.shadowToWorld.m[2][axis] = axes[axis].z * spans[axis];
            }

            constants.shadowToWorld.m[0][3] = corner.x;
            constants.shadowToWorld.m[1][3] = corner.y;
            constants.shadowToWorld.m[2][3] = corner.z;
            constants.worldToShadow.m[3][3] = constants.shadowToWorld.m[3][3] = 1;
        }

        MaterialConstants MaterialOf(const ChampionModel::Shading& shading) {
            return {{shading.emissive[0], shading.emissive[1], shading.emissive[2], 0}, {shading.transmission[0], shading.transmission[1], shading.transmission[2], 0}, {shading.rim[0], shading.rim[1], shading.rim[2], shading.rim[3]}, {shading.specularPower, shading.specularPowerHigh, shading.secondMaster ? 1.0f : 0.0f, 0}};
        }

        // A light as a model's shaders take it: the one direction turned to the map's axes, with the lights that reach the place most.
        ModelConstants LitBy(const MapLight::Light& light, const Glow& glow, Float3 at, std::span<const PointLight> lights) {
            ModelConstants constants;
            constants.toLight = {light.toLight[0], light.toLight[2], light.toLight[1]};
            std::copy(light.color.begin(), light.color.end(), constants.lightColor);
            std::memcpy(constants.harmonics, light.harmonics.data(), sizeof(constants.harmonics));
            std::copy(glow.added.begin(), glow.added.end(), constants.glowAdded);
            constants.glowRamp = glow.ramp;
            std::copy(glow.tint.begin(), glow.tint.end(), constants.glowTint);
            std::copy(glow.rim.begin(), glow.rim.end(), constants.glowRim);
            float strengths[MostPointLights]{};
            int count = 0;
            for (const PointLight& point : lights) {
                const Float3 where = ToMap(point.where), away = where - at;
                const float reach = point.reach * MetresPerUnit;
                if (reach <= 0 || Dot(away, away) >= reach * reach) continue;
                const float strength = std::pow(1 - Dot(away, away) / (reach * reach), point.falloff) * (point.color[0] + point.color[1] + point.color[2]);
                // With every slot taken, the weakest gives way to a stronger one.
                const auto slot = count < MostPointLights ? count++ : static_cast<int>(std::min_element(strengths, strengths + MostPointLights) - strengths);
                if (strengths[slot] >= strength && strengths[slot] > 0) continue;
                strengths[slot] = strength;
                const float placed[4] = {where.x, where.y, where.z, 1 / reach}, colored[4] = {point.color[0], point.color[1], point.color[2], point.falloff};
                std::copy(placed, placed + 4, constants.pointWhere[slot]);
                std::copy(colored, colored + 4, constants.pointColor[slot]);
            }

            constants.pointLights = static_cast<float>(count);
            return constants;
        }

        // The game's shaders take no lights but the one and the harmonics, so the lights reaching a model join its harmonics,
        // from where each is and as strong as it is at the model's middle.
        MapLight::Light WithPointLights(MapLight::Light light, Float3 at, std::span<const PointLight> lights) {
            for (const PointLight& point : lights) {
                const Float3 away = ToMap(point.where) - at;
                const float reach = point.reach * MetresPerUnit, squared = Dot(away, away);
                if (reach <= 0 || squared >= reach * reach || squared <= 0) continue;
                const float strength = std::pow(1 - squared / (reach * reach), point.falloff);
                const Float3 d = Normalized(away);
                // The engine's basis, in the game's axes.
                const float x = d.x, y = d.z, z = d.y;
                const float basis[9] = {0.282095f, -0.488603f * y, 0.488603f * z, -0.488603f * x, 1.092548f * x * y, -1.092548f * y * z, 0.315392f * (3 * z * z - 1), -1.092548f * x * z, 0.546274f * (x * x - y * y)};
                for (std::size_t c = 0; c < 3; ++c) {
                    const float color = point.color[c] * strength;
                    light.harmonics[0][c] += basis[0] * color;
                    for (std::size_t k = 0; k < 4; ++k) {
                        light.harmonics[1 + 2 * c][k] += basis[1 + k] * color;
                        light.harmonics[2 + 2 * c][k] += basis[5 + k] * color;
                    }
                }
            }
            return light;
        }

        // Of the harmonics, only the constant term and the linear one from down to up, as Actor::skyLight is lit.
        void KeepSkyLight(MapLight::Light& light) {
            for (std::size_t c = 0; c < 3; ++c) {
                light.harmonics[1 + 2 * c] = {0, light.harmonics[1 + 2 * c][1], 0, 0};
                light.harmonics[2 + 2 * c] = {};
            }
        }

        // Facing along a direction in the map's axes, upright as far as it can be.
        // Turned by `turn` radians about its side, or about its up when flat; a negative turn about the side tips its top forward.
        PropInstance PropFacing(Float3 center, Float3 along, float radius, ImU32 color, float turn, bool flat) {
            Float3 forward = Dot(along, along) > 1e-12f ? Normalized(along) : Float3{1, 0, 0};
            const Float3 helper = std::abs(forward.y) < 0.99f ? Float3{0, 1, 0} : Float3{1, 0, 0};
            Float3 up = Normalized(helper - Float3{forward.x * Dot(forward, helper), forward.y * Dot(forward, helper), forward.z * Dot(forward, helper)});
            Float3 side = Cross(forward, up);
            if (turn != 0) {
                const float c = std::cos(turn), s = std::sin(turn);
                Float3& other = flat ? side : up;
                const Float3 turned{forward.x * c + other.x * s, forward.y * c + other.y * s, forward.z * c + other.z * s};
                other = {other.x * c - forward.x * s, other.y * c - forward.y * s, other.z * c - forward.z * s};
                forward = turned;
            }
            return {{{forward.x, up.x, side.x, center.x}, {forward.y, up.y, side.y, center.y}, {forward.z, up.z, side.z, center.z}}, radius, color};
        }

        // Far past anything PropVS would grow to keep in sight: a piece is drawn at its own size.
        // An instance for a world-sized piece, positioned with its own scale and orientation.
        // A mesh's place as the engine turns it (FRotationMatrix), in the map's axes. The exporter swaps the engine's Y and Z for
        // the mesh as for the world, so its local X, Y and Z go along the engine's turned X, Z and Y.
        PropInstance PieceInstance(const Position& where, float yaw, float pitch, float roll, float scale, ImU32 color, float tall) {
            const float sp = std::sin(pitch * RadiansPerDegree), cp = std::cos(pitch * RadiansPerDegree), sy = std::sin(yaw * RadiansPerDegree), cy = std::cos(yaw * RadiansPerDegree), sr = std::sin(roll * RadiansPerDegree), cr = std::cos(roll * RadiansPerDegree);
            const Float3 x{cp * cy, cp * sy, sp}, y{sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, -sr * cp}, z{-(cr * sp * cy + sr * sy), cy * sr - cr * sp * sy, cr * cp};
            const auto swapped = [](Float3 v) { return Float3{v.x, v.z, v.y}; };
            const Float3 columns[3] = {swapped(x), swapped(z), swapped(y)};
            const float columnScales[3] = {scale, scale * tall, scale};
            const Float3 center = ToMap(where);
            PropInstance instance{{}, PieceRadius, color};
            const float origin[3] = {center.x, center.y, center.z};
            for (int row = 0; row < 3; ++row) {
                for (int column = 0; column < 3; ++column) {
                    const Float3& axis = columns[column];
                    instance.root[row][column] = (row == 0 ? axis.x : row == 1 ? axis.y : axis.z) * columnScales[column];
                }
                instance.root[row][3] = origin[row];
            }
            return instance;
        }

        // A plain round shape for a held shield, of radius 1.
        ChampionAssets::PieceMesh SphereMesh() {
            constexpr int Around = 32, Down = 16;
            constexpr float Pi = 3.14159265f;
            ChampionAssets::PieceMesh mesh;
            for (int ring = 0; ring <= Down; ++ring)
                for (int side = 0; side <= Around; ++side) {
                    const float latitude = Pi * ring / Down, longitude = 2 * Pi * side / Around;
                    const float normal[3] = {std::sin(latitude) * std::cos(longitude), std::cos(latitude), std::sin(latitude) * std::sin(longitude)};
                    MapScene::Vertex vertex{};
                    for (int axis = 0; axis < 3; ++axis) {
                        vertex.position[axis] = normal[axis];
                        vertex.normal[axis] = static_cast<std::int8_t>(std::lround(normal[axis] * 127));
                    }
                    mesh.vertices.push_back(vertex);
                }
            for (int ring = 0; ring < Down; ++ring)
                for (int side = 0; side < Around; ++side) {
                    const auto a = static_cast<std::uint32_t>(ring * (Around + 1) + side), b = a + 1, c = a + Around + 1, d = c + 1;
                    mesh.indices.insert(mesh.indices.end(), {a, c, b, b, c, d});
                }
            mesh.sections.push_back({0, static_cast<std::uint32_t>(mesh.indices.size()), -1});
            return mesh;
        }

        // An upright diamond, a hand high, for a deployable with nothing of its own to show.
        ChampionAssets::PieceMesh MarkerMesh() {
            constexpr float HalfWidth = 0.06f, Top = 0.26f, Middle = 0.13f;
            const float points[6][3] = {{0, Top, 0}, {HalfWidth, Middle, 0}, {0, Middle, HalfWidth}, {-HalfWidth, Middle, 0}, {0, Middle, -HalfWidth}, {0, 0, 0}};
            constexpr std::uint32_t Faces[8][3] = {{0, 1, 2}, {0, 2, 3}, {0, 3, 4}, {0, 4, 1}, {5, 2, 1}, {5, 3, 2}, {5, 4, 3}, {5, 1, 4}};
            ChampionAssets::PieceMesh mesh;
            // A vertex per corner of each face, so that each face is flat.
            for (const auto& face : Faces) {
                Float3 corner[3];
                for (int i = 0; i < 3; ++i)
                    corner[i] = {points[face[i]][0], points[face[i]][1], points[face[i]][2]};
                const Float3 normal = Normalized(Cross(corner[1] - corner[0], corner[2] - corner[0]));
                for (const auto& at : corner) {
                    MapScene::Vertex vertex{};
                    vertex.position[0] = at.x;
                    vertex.position[1] = at.y;
                    vertex.position[2] = at.z;
                    vertex.normal[0] = static_cast<std::int8_t>(std::lround(normal.x * 127));
                    vertex.normal[1] = static_cast<std::int8_t>(std::lround(normal.y * 127));
                    vertex.normal[2] = static_cast<std::int8_t>(std::lround(normal.z * 127));
                    mesh.indices.push_back(static_cast<std::uint32_t>(mesh.vertices.size()));
                    mesh.vertices.push_back(vertex);
                }
            }

            mesh.sections.push_back({0, static_cast<std::uint32_t>(mesh.indices.size()), -1});
            return mesh;
        }

        // Half the way across a mesh's box at rest, in its own metres.
        float RestRadius(const ChampionModel::Body& body) {
            if (body.vertices.empty()) return 0;
            Float3 low{body.vertices[0].position[0], body.vertices[0].position[1], body.vertices[0].position[2]}, high = low;
            for (const auto& vertex : body.vertices) {
                low = {(std::min)(low.x, vertex.position[0]), (std::min)(low.y, vertex.position[1]), (std::min)(low.z, vertex.position[2])};
                high = {(std::max)(high.x, vertex.position[0]), (std::max)(high.y, vertex.position[1]), (std::max)(high.z, vertex.position[2])};
            }
            return 0.5f * std::sqrt(Dot(high - low, high - low));
        }

        ModelInstance InstanceOf(const Actor& actor, const ChampionAssets::Model& model, std::uint32_t firstRow, float scale) {
            // Bodies are exported facing along their +Z, a quarter turn round from their mesh, and their feet at 0. A mount stands
            // where its rider's feet would.
            constexpr float MeshToBody = 90;
            if (scale <= 0) scale = model.scale > 0 ? model.scale : 1;
            const Position feet{actor.where.x, actor.where.y, actor.where.z - model.Feet()};
            const PropInstance turned = PieceInstance(feet, actor.yaw - MeshToBody, actor.meshPitch, actor.meshRoll, scale, actor.color);
            ModelInstance instance{{}, firstRow, actor.color};
            std::memcpy(instance.root, turned.root, sizeof instance.root);
            return instance;
        }

        // A rider on a seat has their feet on it, wherever the mount's pose puts it.
        void SitOn(ModelInstance& rider, const ModelInstance& mount, const std::array<float, 3>& seat) {
            for (int row = 0; row < 3; ++row)
                rider.root[row][3] = mount.root[row][0] * seat[0] + mount.root[row][1] * seat[1] + mount.root[row][2] * seat[2] + mount.root[row][3];
        }

        // Dark edges keep the band readable on a floor as bright as the team's colour.
        std::vector<RingVertex> RingVertices() {
            constexpr int Sides = 48;
            constexpr float Tau = 6.2831855f, DarkEdge = 0.3f;
            struct Band {
                float inner, outer, brightness;
            };

            constexpr Band Bands[] = {{-1.5f, -1, DarkEdge}, {-1, 1, 1}, {1, 1.5f, DarkEdge}};
            std::vector<RingVertex> vertices;
            for (const auto& band : Bands) {
                for (int side = 0; side < Sides; ++side) {
                    const float from = side * Tau / Sides, to = (side + 1) * Tau / Sides;
                    const RingVertex a{std::cos(from), std::sin(from), band.inner, band.brightness}, b{std::cos(to), std::sin(to), band.inner, band.brightness};
                    const RingVertex c{a.x, a.z, band.outer, band.brightness}, d{b.x, b.z, band.outer, band.brightness};
                    vertices.insert(vertices.end(), {a, b, c, b, d, c});
                }
            }
            return vertices;
        }

        void AddTriangle(std::vector<ActorVertex>& out, const ActorVertex& a, const ActorVertex& b, const ActorVertex& c) {
            out.push_back(a);
            out.push_back(b);
            out.push_back(c);
        }

        void AddCapsule(std::vector<ActorVertex>& out, const Actor& actor) {
            constexpr int Sides = 16, Rings = 5;
            constexpr float HalfPi = 1.5707964f, Tau = 6.2831855f;
            const Float3 center = ToMap(actor.where);
            const float straight = CapsuleHalfHeight - CapsuleRadius;
            const auto at = [&](int ring, int side) {
                // Rings run from the bottom pole to the top one, with the straight part in the middle.
                const bool upper = ring > Rings;
                const float latitude = (upper ? ring - Rings - 1 : ring - Rings) * HalfPi / Rings, around = side * Tau / Sides;
                const Float3 normal{std::cos(latitude) * std::cos(around), std::sin(latitude), std::cos(latitude) * std::sin(around)};
                const float lift = upper ? straight : -straight;
                return ActorVertex{{center.x + normal.x * CapsuleRadius, center.y + lift + normal.y * CapsuleRadius, center.z + normal.z * CapsuleRadius}, normal, actor.color};
            };

            for (int ring = 0; ring < Rings * 2 + 1; ++ring) {
                for (int side = 0; side < Sides; ++side) {
                    const auto a = at(ring, side), b = at(ring, side + 1), c = at(ring + 1, side), d = at(ring + 1, side + 1);
                    AddTriangle(out, a, b, c);
                    AddTriangle(out, b, d, c);
                }
            }

            // A point at eye height, showing where the player looks.
            constexpr float DegreesToRadians = 0.017453292f, Reach = 0.75f, Width = 0.16f;
            const float yaw = actor.yaw * DegreesToRadians, pitch = actor.pitch * DegreesToRadians;
            const Float3 look{std::cos(pitch) * std::cos(yaw), std::sin(pitch), std::cos(pitch) * std::sin(yaw)};
            const Float3 eye{center.x, center.y + CapsuleHalfHeight * 0.6f, center.z};
            const Float3 side = Normalized(Cross(look, {0, 1, 0})), top = Cross(side, look);
            const ImU32 tip = (actor.color & 0xff000000) | 0x00ffffff;
            const ActorVertex apex{{eye.x + look.x * Reach, eye.y + look.y * Reach, eye.z + look.z * Reach}, look, tip};
            constexpr int ConeSides = 8;
            for (int i = 0; i < ConeSides; ++i) {
                const auto edge = [&](int index) {
                    const float angle = index * Tau / ConeSides, c = std::cos(angle) * Width, s = std::sin(angle) * Width;
                    const Float3 offset{side.x * c + top.x * s, side.y * c + top.y * s, side.z * c + top.z * s};
                    const Float3 start{eye.x + look.x * CapsuleRadius, eye.y + look.y * CapsuleRadius, eye.z + look.z * CapsuleRadius};
                    return ActorVertex{{start.x + offset.x, start.y + offset.y, start.z + offset.z}, Normalized(offset), tip};
                };

                AddTriangle(out, edge(i), edge(i + 1), apex);
            }
        }

    } // namespace Detail

    namespace {
        using namespace Detail;
    } // namespace

    std::optional<ImVec2> Project(const Camera& camera, ImVec2 size, const Position& where) {
        const Matrix m = WorldToClip(camera, size.x / size.y);
        const Float3 p = ToMap(where);
        const auto row = [&](int index) { return m.m[index][0] * p.x + m.m[index][1] * p.y + m.m[index][2] * p.z + m.m[index][3]; };
        const float w = row(3);
        if (w < NearPlane) return std::nullopt;
        return ImVec2((row(0) / w * 0.5f + 0.5f) * size.x, (0.5f - row(1) / w * 0.5f) * size.y);
    }

    Position EyeOf(const Camera& camera) {
        if (camera.firstPerson) return camera.target;
        const double flat = std::cos(camera.pitch);
        return {camera.target.x + camera.distance * flat * std::cos(camera.yaw), camera.target.y + camera.distance * flat * std::sin(camera.yaw), camera.target.z + camera.distance * std::sin(camera.pitch)};
    }

    Camera ThroughEyes(const Position& eye, float yaw, float pitch) {
        Camera camera;
        camera.target = eye;
        camera.yaw = camera.pitch = 0;
        camera.firstPerson = true;
        Turn(camera, yaw, pitch, 0);
        return camera;
    }

    void Turn(Camera& camera, float yaw, float pitch, float roll) {
        // Short of straight up or down, where the view's sideways direction is undefined.
        constexpr float SteepestPitch = 1.55f;
        camera.yaw += yaw * RadiansPerDegree;
        camera.pitch = std::clamp(camera.pitch + pitch * RadiansPerDegree, -SteepestPitch, SteepestPitch);
        camera.roll += roll * RadiansPerDegree;
    }

    void Orbit(Camera& camera, float deltaX, float deltaY) {
        constexpr float RadiansPerPixel = 0.008f;
        camera.yaw += deltaX * RadiansPerPixel;
        camera.pitch = std::clamp(camera.pitch + deltaY * RadiansPerPixel, -PitchLimit, PitchLimit);
    }

    void Look(Camera& camera, float deltaX, float deltaY) {
        // Slower through a narrower view, so the picture moves as far under the pointer at any.
        const float radiansPerPixel = 0.0032f * AcrossScale(GameFieldOfView) / AcrossScale(camera.fieldOfView);
        const auto eyeOffset = [&camera] { return Position{camera.distance * std::cos(camera.pitch) * std::cos(camera.yaw), camera.distance * std::cos(camera.pitch) * std::sin(camera.yaw), camera.distance * std::sin(camera.pitch)}; };
        const Position before = eyeOffset();
        camera.yaw += deltaX * radiansPerPixel;
        camera.pitch = std::clamp(camera.pitch + deltaY * radiansPerPixel, -PitchLimit, PitchLimit);
        const Position after = eyeOffset();
        camera.target.x += before.x - after.x;
        camera.target.y += before.y - after.y;
        camera.target.z += before.z - after.z;
    }

    void Fly(Camera& camera, float forward, float right, float up, float units) {
        const float c = std::cos(camera.yaw), s = std::sin(camera.yaw);
        camera.target.x += (-c * forward + s * right) * units;
        camera.target.y += (-s * forward - c * right) * units;
        camera.target.z += up * units;
    }

    void Pan(Camera& camera, float deltaX, float deltaY, float viewWidth) {
        constexpr float PanSensitivity = 1.35f;
        const float unitsPerPixel = PanSensitivity * camera.distance * 2 / AcrossScale(camera.fieldOfView) / (std::max)(viewWidth, 1.0f);
        const float c = std::cos(camera.yaw), s = std::sin(camera.yaw);
        camera.target.x += (-s * deltaX - c * deltaY) * unitsPerPixel;
        camera.target.y += (c * deltaX - s * deltaY) * unitsPerPixel;
    }

    void Zoom(Camera& camera, float wheel) {
        constexpr float Nearest = 300, Farthest = 40000;
        camera.distance = std::clamp(camera.distance * std::pow(0.88f, wheel), Nearest, Farthest);
    }

    float FitDistance(double span, float aspect) {
        // Filling the whole wide view would bring the eye down among the map's trees and roofs.
        constexpr float ShareOfView = 0.35f;
        return static_cast<float>(span) * 0.5f / ShareOfView * AcrossScale(GameFieldOfView) * (std::max)(aspect, 1.0f);
    }

} // namespace MatchLedger::FightView
