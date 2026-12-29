#pragma once

#include <d3d11_1.h>
#include <windows.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "Assets/MatchLedgerChampionAssets.h"
#include "Assets/MatchLedgerChampionLook.h"
#include "Assets/MatchLedgerGameFiles.h"
#include "FightView/MatchLedgerD3D11Util.h"
#include "FightView/MatchLedgerDecals.h"
#include "FightView/MatchLedgerEffectsGpu.h"
#include "FightView/MatchLedgerFightView.h"
#include "FightView/MatchLedgerMapEffects.h"
#include "FightView/MatchLedgerMapLight.h"
#include "FightView/MatchLedgerMapLook.h"
#include "FightView/MatchLedgerMapLookGpu.h"
#include "FightView/MatchLedgerMapScene.h"
#include "FightView/MatchLedgerShotFlight.h"
#include "Product/MatchLedgerQuality.h"
#include "Support/MatchLedgerCrew.h"
#include "Support/MatchLedgerFightProbe.h"
#include "Support/MatchLedgerMath.h"

namespace MatchLedger::FightView::Detail {

    using Microsoft::WRL::ComPtr;
    using Float3 = Math::Vec3;
    using Math::Cross;
    using Math::Dot;
    using Math::Normalized;

    inline constexpr float PieceRadius = 1e6f;

    inline constexpr float MetresPerUnit = 0.01f, RadiansPerDegree = 0.017453292f, NearPlane = 0.5f, FarPlane = 3000;
    // The game's sky domes reach past 4 km.
    inline constexpr float LookFarPlane = 9000;
    // Eyes get close to walls.
    inline constexpr float EyesNearPlane = 0.1f;
    // Hands come right up to the eye, with nothing but what plays on them or over the view in the depth buffer to share its range.
    inline constexpr float HandsNearPlane = 0.02f, HandsFarPlane = 100;

    // Which of a picture's effects are drawn at once: the world's against its depth, all others against the hands'.
    enum class EffectPass {
        World,
        Lens,
        Hands
    };

    // The pawn's collision cylinder, in map metres.
    inline constexpr float CapsuleRadius = 0.35f, CapsuleHalfHeight = 0.68f;
    inline constexpr std::uint64_t IdleReleaseMs = 30000;
    // Past a hitch between two frames of a picture still loading, and any overlay frame drawn again without being
    // rebuilt, which still names the last picture's texture.
    inline constexpr std::uint64_t DrawnLatelyMs = 1000;
    inline constexpr auto MapUploadBudget = std::chrono::microseconds(1500);
    // Finer than the map's budget: a champion is ten pieces at most, and the capsule can wait.
    inline constexpr auto ModelUploadBudget = std::chrono::milliseconds(1);
    inline constexpr auto EffectUploadBudget = std::chrono::milliseconds(1);
    // The plain map shows meanwhile, so the wait costs nothing and a frame stays smooth.
    inline constexpr auto LookUploadBudget = std::chrono::microseconds(1500);
    inline constexpr auto RetireBudget = std::chrono::microseconds(500);
    inline constexpr float PitchLimit = 1.5f;
    // Stencil for the models' and pieces' marks. With this depth range, 32-bit floats would be no finer.
    inline constexpr DXGI_FORMAT DepthFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
    // Up to sixteen casters' depths in a 4x4 atlas; atlas size comes from quality settings and shadowEnd.z carries its texel size.
    inline constexpr UINT ShadowTilesAcross = 4;

    inline constexpr const char* Starting = "Starting";

    // The exported map keeps engine X, puts engine Z up and engine Y across.
    inline Float3 ToMap(const Position& p) {
        return Math::ToMap({static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)});
    }

    struct Matrix {
        float m[4][4]{};
    };

    struct Surface {
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11ShaderResourceView> view;
        ComPtr<ID3D11RenderTargetView> target;
    };

    struct EyeFrame {
        Float3 eye, back, right, up;
        // One over the tangent of half the angle across the view; up and down follows from the view's shape.
        float scale = 1, nearPlane = NearPlane, farPlane = FarPlane;
    };

    struct ActorVertex {
        Float3 position, normal;
        ImU32 color = 0;
    };

    // A model's place in the world and where its palette starts, read per draw by the vertex shaders.
    struct ModelInstance {
        float root[3][4];
        std::uint32_t firstRow = 0;
        ImU32 color = 0;
    };

    // A skinned model's vertices and its instance, for the view's own shaders and the game's (ChampionLook's) alike.
    inline constexpr D3D11_INPUT_ELEMENT_DESC SkinElements[] = {{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},    {"NORMAL", 0, DXGI_FORMAT_R8G8B8A8_SNORM, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},      {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
                                                                {"BLENDINDICES", 0, DXGI_FORMAT_R8G8B8A8_UINT, 0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0}, {"BLENDWEIGHT", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 28, D3D11_INPUT_PER_VERTEX_DATA, 0}, {"TANGENT", 0, DXGI_FORMAT_R8G8B8A8_SNORM, 0, 32, D3D11_INPUT_PER_VERTEX_DATA, 0},
                                                                {"TEXCOORD", 1, DXGI_FORMAT_R16G16_FLOAT, 0, 36, D3D11_INPUT_PER_VERTEX_DATA, 0},      {"ROOT", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1},   {"ROOT", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 16, D3D11_INPUT_PER_INSTANCE_DATA, 1},
                                                                {"ROOT", 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 32, D3D11_INPUT_PER_INSTANCE_DATA, 1},  {"FIRSTROW", 0, DXGI_FORMAT_R32_UINT, 1, 48, D3D11_INPUT_PER_INSTANCE_DATA, 1},        {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 52, D3D11_INPUT_PER_INSTANCE_DATA, 1}};
    struct RingVertex {
        float x, z, across, brightness;
    };

    // A projectile's model: its turn and place, and its size for the shader to keep it in sight.
    struct PropInstance {
        float root[3][4];
        float radius = 0;
        ImU32 color = 0;
    };

    // The shaders' constant blocks, field for field.
    struct SceneConstants {
        Matrix worldToClip;
        Float3 eye;
        float look = 0;
        float rayForward[4]{}, rayRight[4]{}, rayUp[4]{};
        float depthToView[4]{};
    };

    constexpr int MostPointLights = 4;
    struct ModelConstants {
        Float3 toLight{0, 1, 0};
        float pointLights = 0;
        float lightColor[4]{};
        float harmonics[7][4]{};
        float glowAdded[3]{};
        float glowRamp = 1;
        float glowTint[4]{1, 1, 1, 0};
        float glowRim[4]{1, 1, 1, 0};
        float pointWhere[MostPointLights][4]{};
        float pointColor[MostPointLights][4]{};
    };

    struct MaterialConstants {
        float emissive[4]{}, transmission[4]{}, rim[4]{}, powers[4]{};
    };

    struct CasterConstants {
        Matrix worldToShadow, shadowToWorld;
        float tile[4]{};
        float leftInShadow[3]{1, 1, 1};
        float wholeUntil = 0;
        float end = 0, perFade = 0, texel = 0, unused = 0;
    };

    // Stencil numbers: 0 for the map, then a range each for pieces, for the marks of outlined things and for models.
    inline constexpr UINT StencilFirstPiece = 1, StencilFirstOutline = 0x40, StencilFirstModel = 0x80, StencilPastModels = 0xc0;
    inline constexpr std::size_t MostOutlined = StencilFirstModel - StencilFirstOutline;

    struct OutlineConstants {
        std::array<std::array<float, 4>, MostOutlined> light{}; // By stencil number from StencilFirstOutline up.
        float pixelsPerTexel = 1;                               // Of the picture, to each of the glow's.
        float acrossGlow = 0, downGlow = 0;                     // One over the glow's size, in the picture's pixels.
        float unused = 0;
    };

    // The most taps a pass of the bloom's blur takes, each of two of its texels.
    inline constexpr std::size_t MostBloomTaps = 16;

    struct BloomConstants {
        std::array<float, 3> light{};
        float threshold = 0;
        float acrossTexel = 0, downTexel = 0; // One over the size of the surfaces it is made in.
        float blendThreshold = 0;
        float taps = 0;                                        // Of a pass of the blur.
        std::array<std::array<float, 4>, MostBloomTaps> tap{}; // Where, in texels from the middle, and its share.
    };

    // A place LightAt has lit, by its coordinates' bits.
    struct LitPlace {
        std::array<std::uint32_t, 3> at{};
        MapLight::Receiver receiver = MapLight::Receiver::Character;
        bool ownSunlight = false;
        bool operator==(const LitPlace&) const = default;
    };

    struct LitPlaceHash {
        std::size_t operator()(const LitPlace& place) const {
            std::uint64_t hash = static_cast<std::uint64_t>(place.receiver) << 1 | (place.ownSunlight ? 1 : 0);
            for (const std::uint32_t bits : place.at)
                hash = (hash ^ bits) * 0x100000001B3ull;
            return static_cast<std::size_t>(hash ^ hash >> 29);
        }
    };

    struct StealthConstants {
        std::array<float, 3> outline{};
        float seconds = 0;
        float visible = 1, unused[3]{};
    };

    // baseloutline_color of fx_gen_mat_instances' MIC_Stealth_Friend and MIC_Stealth_Enemy.
    constexpr std::array<float, 3> FriendStealthOutline{1.2f, 0.9f, 8}, EnemyStealthOutline{3, 0.4f, 0.3f};
    static_assert(sizeof(SceneConstants) == 144 && sizeof(ModelConstants) == 320 && sizeof(MaterialConstants) == 64 && sizeof(CasterConstants) == 176 && sizeof(BloomConstants) == 32 + 16 * MostBloomTaps);
    // A caster's tile around its middle: -1 to 1 across it either way, and 0 to 1 through the caster along the light.

    enum ShaderId {
        MapVs,
        ActorVs,
        SkinVs,
        SkinMarkVs,
        RingVs,
        SightVs,
        PropVs,
        ShadowCastVs,
        ShadowBoxVs,
        ScreenVs,
        MapPs,
        CutoutPs,
        GreyPs,
        ActorPs,
        PropImagePs,
        PropFlatPs,
        PieceTintPs,
        LitPs,
        LitCutoutPs,
        ShadowPs,
        OutlinePs,
        StealthPs,
        OverlayPs,
        TonePs,
        DesaturatePs,
        CopyPs,
        GradePs,
        DarknessPs,
        // Shader model 5, for a graphics card that runs the game's shaders or multisampled depth/stencil reads.
        ShadowMsPs,
        OutlineGlowPs,
        OutlineGlowMsPs,
        FocusHalvePs,
        FocusHalveMsPs,
        FocusBokehPs,
        FocusCombinePs,
        FocusCombineMsPs,
        ModelsPs,
        ModelsMsPs,
        DarknessMsPs,
        BloomGatherPs,
        BloomAcrossPs,
        BloomDownPs,
        ToneBloomPs,
        ShaderCount
    };

    struct CompiledShaders {
        std::array<ComPtr<ID3DBlob>, ShaderCount> code;
        HRESULT result = S_OK;
    };

    // What a body needs on the GPU, made in one go on a worker thread, which a free-threaded device allows: the game's
    // threads share their cores with the driver's copies and shader work, but no frame waits on them.
    struct MadeBody {
        std::atomic<bool> done{false};
        std::vector<ComPtr<ID3D11ShaderResourceView>> views, gameTextures, gameCubes;
        ComPtr<ID3D11Buffer> vertices, indices;
        std::vector<ComPtr<ID3D11Buffer>> materials;
        std::vector<ComPtr<ID3D11PixelShader>> gamePixel;
        std::vector<ComPtr<ID3D11VertexShader>> gameVertex;
        std::vector<ComPtr<ID3D11InputLayout>> gameLayouts;
        float radius = 0;
    };

    // What the picture's light is drawn in: a range that goes past white where the bloom wants to know how bright it is,
    // the game's own, whose rounding darkens what many see-through layers cover. A browser may not draw into that one.
    inline DXGI_FORMAT LightFormat(bool pastWhite) {
        if (!pastWhite) return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
#ifdef _WIN32
        return DXGI_FORMAT_R11G11B10_FLOAT;
#else
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
#endif
    }

    // Everything drawn at the picture's size, made in one go, so that a worker can make a new size while the last picture
    // stays up. Not whole when the GPU wouldn't take one of them.
    struct Targets {
        int width = 0, height = 0;
        UINT samples = 1;
        bool pastWhite = false;
        bool whole = false;
        ComPtr<ID3D11Texture2D> shown, multisampled, behind;
        ComPtr<ID3D11ShaderResourceView> shownView, pictureView, depthReadView, stencilReadView, behindView, behindLinearView, floatCopyView, frameDepthView;
        ComPtr<ID3D11RenderTargetView> shownTarget, drawTarget, linearTarget, floatCopyTarget, frameDepthTarget;
        ComPtr<ID3D11DepthStencilView> depthView, depthReadOnlyView;
    };

    struct MadeTargets {
        MadeTargets(int wantedWidth, int wantedHeight, UINT wantedSamples, bool wantedPastWhite) : width(wantedWidth), height(wantedHeight), samples(wantedSamples), pastWhite(wantedPastWhite) {}
        const int width, height;
        const UINT samples;
        const bool pastWhite;
        Targets targets;
        std::atomic<bool> done{false};
    };

    // Defined in MatchLedgerFightViewShaders.cpp
    const std::shared_future<CompiledShaders>& ShadersCompiledAway();

    // Defined in MatchLedgerFightViewCamera.cpp
    float AcrossScale(float degrees);
    EyeFrame FrameOf(const Camera& camera, float farPlane = FarPlane);
    Matrix WorldToClip(const EyeFrame& frame, float aspect);
    Matrix WorldToClip(const Camera& camera, float aspect);
    void PlaceShadow(CasterConstants& constants, Float3 middle, Float3 along, float reach);
    MaterialConstants MaterialOf(const ChampionModel::Shading& shading);
    ModelConstants LitBy(const MapLight::Light& light, const Glow& glow, Float3 at, std::span<const PointLight> lights);
    MapLight::Light WithPointLights(MapLight::Light light, Float3 at, std::span<const PointLight> lights);
    void KeepSkyLight(MapLight::Light& light);
    PropInstance PropFacing(Float3 center, Float3 along, float radius, ImU32 color, float turn = 0, bool flat = false);
    PropInstance PieceInstance(const Position& where, float yaw, float pitch, float roll, float scale, ImU32 color, float tall = 1);
    ChampionAssets::PieceMesh SphereMesh();
    ChampionAssets::PieceMesh MarkerMesh();
    float RestRadius(const ChampionModel::Body& body);
    ModelInstance InstanceOf(const Actor& actor, const ChampionAssets::Model& model, std::uint32_t firstRow, float scale = 0);
    void SitOn(ModelInstance& rider, const ModelInstance& mount, const std::array<float, 3>& seat);
    std::vector<RingVertex> RingVertices();
    void AddCapsule(std::vector<ActorVertex>& out, const Actor& actor);

    // Defined in MatchLedgerFightViewModels.cpp
    ComPtr<ID3D11ShaderResourceView> CreateImageView(ID3D11Device* device, const Image& image, bool colors);
    void MakeBody(ID3D11Device* device, const ChampionModel::Body& body, bool gameShading, MadeBody& made);

    class Renderer {
    public:
        Frame Draw(const std::string& map, double clock, const Camera& camera, std::span<const Actor> actors, std::span<const ShotShape> shots, std::span<const Piece> pieces, std::span<const Bubble> bubbles, std::span<const Effects::Placement> effects, ImVec2 size, ImU32 background, const Hands* hands, std::span<const Sight> sights, std::span<const PointLight> lights,
                   std::span<const PointState> points, std::span<const MoverState> movers);
        void DrawMapAhead(const std::string& map, double clock, const Camera& camera, ImU32 background, std::span<const PointState> points, std::span<const MoverState> movers);
        void SimulateAhead(const std::string& map, double clock, const Camera& camera, std::span<const Effects::Placement> effects, bool hands);
        void KeepReady(Readied wanted);
        void UploadAhead(std::span<const std::shared_ptr<const ChampionModel::Body>> bodies);
        std::optional<bool> CanBeSeen(int player) const;
        void ForgetSights();
        void OnPresent();
        void ReleaseMatch();
        [[nodiscard]] const std::string& LookProblem() const;

    private:
        static constexpr std::size_t GameSlots = 16;

        struct GameSection {
            const ChampionLook::Material* material = nullptr;
            ID3D11PixelShader* pixel = nullptr;
            ID3D11VertexShader* vertex = nullptr;
            ID3D11InputLayout* layout = nullptr;
            ID3D11Buffer* constants = nullptr;
            std::array<ID3D11ShaderResourceView*, GameSlots> views{};
            std::array<ID3D11SamplerState*, GameSlots> samplers{};
        };

        struct GpuBody {
            std::shared_ptr<const ChampionModel::Body> body; // Keeps its address, the key, from being reused.
            std::vector<ComPtr<ID3D11ShaderResourceView>> views;
            ComPtr<ID3D11Buffer> vertices, indices;
            std::vector<ComPtr<ID3D11Buffer>> materials; // One for each section.
            float radius = 0;                            // At rest, in its own metres.
            bool ready = false, failed = false;
            // The game's look, made after the rest. Per section, empty for one drawn with the view's own shaders.
            std::vector<ComPtr<ID3D11ShaderResourceView>> gameTextures, gameCubes;
            std::vector<ComPtr<ID3D11PixelShader>> gamePixel;
            std::vector<ComPtr<ID3D11VertexShader>> gameVertex;
            std::vector<ComPtr<ID3D11InputLayout>> gameLayouts;
            std::vector<ComPtr<ID3D11Buffer>> gameConstants;
            std::vector<std::optional<GameSection>> game;
            std::shared_ptr<MadeBody> made; // While a worker makes it.
        };

        struct Caster {
            CasterConstants constants;
            D3D11_VIEWPORT tile{};
            UINT stencil = 0;
        };

        struct GpuProp {
            std::shared_ptr<const ChampionAssets::ProjectileMesh> mesh; // Keeps its address, the key, from being reused.
            ComPtr<ID3D11Buffer> vertices, indices;
            ComPtr<ID3D11ShaderResourceView> view;
        };

        struct GpuPiece {
            std::shared_ptr<const ChampionAssets::PieceMesh> mesh; // Keeps its address, the key, from being reused. Null for the view's own shapes.
            ComPtr<ID3D11Buffer> vertices, indices;
            std::vector<ComPtr<ID3D11ShaderResourceView>> views;
            std::vector<ChampionAssets::PieceMesh::Section> sections;
            UINT indexCount = 0;
            float reach = 0; // From its origin, in its own metres.
        };

        struct PlacedPiece {
            const GpuPiece* gpu = nullptr;
            UINT instance = 0;
            Position where; // For its light.
            std::optional<Outline> outline;
        };

        struct PosedActor {
            const GpuBody* gpu = nullptr;       // Null draws a capsule.
            const GpuBody* weaponGpu = nullptr; // Null draws none.
            UINT weaponInstance = 0;            // In weaponInstances_.
            const GpuBody* mountGpu = nullptr;  // Null draws none.
            UINT mountInstance = 0;             // In weaponInstances_ too.
            std::shared_ptr<const ChampionAssets::Model> model;
            std::shared_ptr<const ChampionModel::Clips> clips; // As on Actor.
            ChampionModel::Pose pose;
            std::shared_ptr<const ChampionAssets::Mount> mount;
            ChampionModel::Pose mountPose;
            // The rider's palette, then the mount's.
            std::vector<ChampionModel::JointRows> palette;
            bool stale = false; // The palette is still another pose's.
            std::size_t riderEntries = 0;
            std::array<float, 3> seat{};
            std::uint32_t firstRow = 0;
            std::optional<Outline> outline;
            bool ring = true;
            bool riderHidden = false;
            Stealth stealth;
            Overlay overlay;
            // Its settings put its whole body in see-through materials, or in ones the game outlines nothing in.
            bool faded = false, unlined = false;
            bool Overlaid() const {
                return overlay.Any() && stealth.look == StealthLook::None;
            }
        };

        // A model, a piece or a shot's model as its outline needs it: one of the three.
        struct OutlinedThing {
            Outline light{};
            UINT instance = 0;
            const PosedActor* actor = nullptr;
            const GpuPiece* piece = nullptr;
            const GpuProp* prop = nullptr;
        };

        void MakeReadiedReady();
        bool UploadReadied();
        bool RehearseReadied();
        bool PrepareMap(const std::string& map, Frame& frame);
        void ReadLight();
        void PrepareLook(const std::string& map);
        float PlainUploadShare(const MapScene::Scene& scene) const;
        void UpdateLoadingBar(Frame& frame);
        void ForgetPlain();
        void ForgetLook();
        void ReleaseSomeObjects();
        [[nodiscard]] std::chrono::steady_clock::duration UploadBudget(std::chrono::steady_clock::duration most) const;
        void ForgetOwnBindings();
        bool EnsureDevice();
        HRESULT CreateDeviceObjects(const CompiledShaders& compiled);
        void BindLitInputs();
        void UnbindLitInputs();
        void WriteScene(const EyeFrame& eye, float aspect);
        MapLight::Light LightAt(const Position& where, MapLight::Receiver receiver, bool ownSunlight = true);
        MapLight::Light ThrownLight();
        MapLight::Light PawnLight(const std::optional<LightFade>& lit, const Position& otherwise);
        void WriteModelLight(const MapLight::Light& light, const Glow& glow, Float3 at, std::span<const PointLight> lights, Float3 origin = {});
        HRESULT CreateGameShadingObjects();
        [[nodiscard]] bool GameShading() const;
        [[nodiscard]] UINT ResolvedSamples(unsigned wanted) const;
        [[nodiscard]] int ScaledSize(int pixels) const;
        void EnsureShadowAtlas(UINT atlasSize);
        void ApplyQuality();
        // Champions and effects are read by these settings from now on, and those read by others go.
        void LimitLoads(const Quality::Settings& wanted);
        // Remakes the models' and effects' samplers at the quality's anisotropy. The map's are made with its look.
        void FilterTextures();
        HRESULT CreateShadowObjects();
        bool Upload(const MapScene::Scene& scene);
        bool EnsureTargets(int width, int height);
        void AdoptTargets(Targets made);
        void RetireTargets();
        void Render(const Camera& camera, std::span<const Actor> actors, std::span<const ShotShape> shots, std::span<const Piece> pieces, std::span<const Bubble> bubbles, std::span<const Effects::Placement> effects, const Hands* hands, int width, int height, ImU32 background, std::span<const Sight> sights = {}, std::span<const PointLight> lights = {}, std::span<const PointState> points = {},
                    std::span<const MoverState> movers = {});
        bool MakeSurface(Surface& surface, int width, int height, DXGI_FORMAT format);
        // By the game's own setting, and only where the graphics card runs its shaders.
        [[nodiscard]] bool WantsBloom() const;
        // The light round what is bright in the picture given into bloom_[0]. False where there is none to add.
        bool DrawBloom(ID3D11ShaderResourceView* picture);
        // The picture drawn so far into the one that shows, finished as the game finishes its own.
        void Tone();
        // The picture given into focused_, which takes the given one's encoding.
        bool Focus(ID3D11ShaderResourceView* picture, const Camera& camera, int width, int height);
        void FocusBehind(const Camera& camera, int width, int height);
        bool Regrade(const Grade& grade, int width, int height);
        ID3D11ShaderResourceView* FinishedView() const;
        bool SetModelsApart(int width, int height);
        bool Desaturate(float amount, int width, int height);
        // What the solid map of a picture goes by, besides the states of its points and movers at that clock.
        struct SolidMap {
            MapLookGpu::View view;
            double clock = 0;
            int viewersTeam = 0;
            ImU32 background = 0;
            bool operator==(const SolidMap&) const = default;
        };

        void Clear(ImU32 background);
        [[nodiscard]] MapLookGpu::Targets LookTargets() const;
        void DrawSolidMap(const SolidMap& solid, std::span<const PointState> points, std::span<const MoverState> movers);
        // The decals on it, its fog and what of it is see-through.
        void DrawLookOver(const MapLookGpu::View& view, const EyeFrame& eye, float aspect);
        void UploadModels(std::span<const Actor> actors, const Hands* hands);
        bool UploadBody(const std::shared_ptr<const ChampionModel::Body>& mesh, std::chrono::steady_clock::time_point started);
        void AdoptMadeBody(GpuBody& gpu);
        ID3D11SamplerState* GameSamplerFor(const StoredImage& image) const;
        bool UploadGameLook(GpuBody& gpu, const std::function<bool()>& spent);
        bool UploadGameLook(GpuBody& gpu, const ChampionLook::Look* look, std::size_t sections, const std::function<bool()>& spent);
        bool EnsureDynamicBuffer(ComPtr<ID3D11Buffer>& buffer, UINT& capacity, UINT bytes, UINT bindFlags);
        bool WriteActorVertices();
        bool EnsureRowsBuffer(ComPtr<ID3D11Buffer>& buffer, ComPtr<ID3D11ShaderResourceView>& view, UINT& capacity, std::uint32_t rows);
        bool WritePalettes();
        // Which model each actor draws and where. The palettes that changed are left to PoseActor, which any thread may call.
        void PlaceActors(std::span<const Actor> actors);
        static void PoseActor(PosedActor& posed);
        void UploadActors(std::span<const Actor> actors);
        void BindModel(const GpuBody& gpu, ID3D11Buffer* instances);
        void DrawCapsules();
        void DrawRings();
        // solidOnly leaves out the see-through sections, which cast no shadow and have no outline.
        void DrawWhole(const GpuBody& gpu, ID3D11Buffer* instances, UINT instance, bool solidOnly = false);
        void DrawWholeActor(const PosedActor& posed, UINT own, bool solidOnly = false);
        void DrawOutlines();
        void GatherOutlined();
        bool EnsureOutlineGlow();
        void MarkOutlined();
        // How far an actor's body and weapon are from its origin at most, in the model's units.
        static float ReachOf(const PosedActor& posed);
        // The part of the picture that the glow round a ball of this radius in the model's units reaches.
        D3D11_RECT GlowRect(const float root[3][4], float radius) const;
        void AddGlowRect(D3D11_RECT rect);
        void DrawSections(const GpuBody& gpu, ID3D11Buffer* instances, UINT instance, const MapLight::Light* gameLight, std::span<const ChampionLook::Setting> settings = {}, ID3D11RasterizerState* solidRaster = nullptr);
        // The see-through sections that mix the picture behind them in themselves (ChampionLook::Material::mixesItself).
        enum class Mixers : std::uint8_t {
            WithOthers,
            LeftOut,
            Alone
        };

        // A body's see-through sections, and with onDemand its on-demand ones (ChampionModel::ShownOnDemand), in their game
        // looks over what is drawn; the back faces only of a two-sided material, as the game culls them. True when it has mixers.
        bool DrawSeeThrough(const GpuBody& gpu, ID3D11Buffer* instances, UINT instance, const MapLight::Light& light, std::span<const ChampionLook::Setting> settings, bool onDemand = false, Mixers mixers = Mixers::WithOthers);
        void DrawSeeThroughActors(std::span<const Actor> actors, std::span<const PointLight> lights);
        // How a game material's look blends over the picture.
        ID3D11BlendState* GameBlend(ChampionLook::Blend blend) const;
        // The material a section of a body is drawn with: its own, or what a setting puts in its place, which stays until the
        // next call. Null for one with no game shader.
        const GameSection* WornSection(const GpuBody& gpu, std::size_t at, std::span<const ChampionLook::Setting> settings);
        static bool SeeThrough(const GameSection& section) {
            return section.material->blend >= ChampionLook::Blend::Translucent;
        }

        static bool Unlined(const GameSection& section) {
            return SeeThrough(section) || section.material->softMasked;
        }

        // Gives a material the images another one has under these parameters.
        static void TakeOverImages(GameSection& laid, const GameSection& own, std::span<const std::string> parameters);
        // The sections settings put such a material on, bits by their place in the mesh.
        std::uint32_t SectionsPutIn(bool (*such)(const GameSection&), std::span<const ChampionLook::Setting> settings);
        void BindGameSection(const GameSection& game, std::size_t section, const MapLight::Light& light, std::span<const ChampionLook::Setting> settings);
        void RestoreLitInputs();
        static UINT StencilOf(UINT instance);
        static UINT PieceStencilOf(UINT instance);
        void DrawModels(std::span<const Actor> actors, std::span<const PointLight> lights);
        // Those that write no depth come after everything solid, which would be drawn over them.
        void DrawOverlays(std::span<const Actor> actors, std::span<const PointLight> lights, bool writingDepth);
        void DrawOverlaid(const Overlay& overlay, const MapLight::Light& light, ID3D11Buffer* instances, std::span<const std::pair<const GpuBody*, UINT>> parts);
        void DrawSheens(std::span<const Actor> actors);
        void DrawSheen(const std::shared_ptr<const ChampionLook::Look>& look, const ChampionLook::Setting& share, const GpuBody* gpu, UINT instance);
        const GameSection* OverlaySection(const std::shared_ptr<const ChampionLook::Look>& look);
        // The picture so far into behind_.
        void CopyPicture();
        void BeginStealth();
        void WriteStealth(const Stealth& stealth);
        void EndStealth();
        void DrawShadowTiles(std::span<const Actor> actors);
        void DrawShadows();
        void DrawDarkness(const Darkness& darkness);
        void PrepareActors(std::span<const Actor> actors, Crew::Job& posing);
        void DrawActors(std::span<const Actor> actors, std::span<const PointLight> lights);
        void AskSights(std::span<const Sight> sights);
        ComPtr<ID3D11Query> TakeSightQuery();
        void ReadSights();
        void UploadProjectiles(std::span<const ShotShape> shots);
        GpuPiece UploadPieceMesh(const ChampionAssets::PieceMesh& mesh);
        void UploadPieces(std::span<const Piece> pieces);
        const GpuPiece* GpuOf(const std::shared_ptr<const ChampionAssets::PieceMesh>& mesh) const;
        void DrawPieceSections(const GpuPiece& gpu, UINT instance, bool images);
        void DrawPieces(std::span<const Piece> pieces, std::span<const Bubble> bubbles);
        void DrawSeeThrough();
        const GpuProp* PropOf(const ShotShape& shot) const;
        void DrawShots(std::span<const ShotShape> shots);
        void DrawProps();
        void DrawPropMesh(const GpuProp& prop, UINT indexCount, std::size_t first, std::size_t count);
        bool EffectsArrived(std::span<const Effects::Placement> effects) const;
        EffectsGpu::Renderer& EffectsRenderer();
        EffectsGpu::Targets EffectsTargets(int width, int height) const;
        // Before the depth is cleared, for the effects over the view that read it.
        void KeepSceneDepth(std::span<const Effects::Placement> effects, int width, int height);
        void KeepEffects(std::span<const Effects::Placement> effects);
        // Starts simulation_, unless it is this picture's already. The effects must stay until it is done.
        void SimulateEffects(const EyeFrame& eye, std::span<const Effects::Placement> effects, float aspect, double clock, bool drawsHands);
        // The light an effect's lit materials take. Any thread.
        static std::array<float, 3> AmbientAt(const MapLight::Field* field, const Effects::Vec3& at);
        void DrawEffects(const EyeFrame& scene, int width, int height, EffectPass pass);
        const GpuBody* WholeOnGpu(const std::shared_ptr<const ChampionModel::Body>& mesh) const;
        bool WriteHandPalette(const ChampionAssets::Hands& seen, const Hands& hands);
        bool WriteHandInstances(const EyeFrame& eye, std::size_t armsEntries, float lowered);
        // The weapon when it has mixers, which the game draws over the hands' effects: for DrawHandMixers after those.
        const GpuBody* DrawHands(const Camera& camera, const Hands& hands, float aspect, std::span<const PointLight> lights);
        void DrawHandMixers(const GpuBody& weapon, const Hands& hands);
        void ReleaseModels();
        void ReleaseMap();

        ComPtr<ID3D11Device> device_;
        ComPtr<ID3D11DeviceContext1> context_;
        ComPtr<ID3DDeviceContextState> state_;
        bool ready_ = false, deviceObjectsTried_ = false, shadersWaiting_ = false;
        // The device is free-threaded and its driver creates on any thread: bodies are made on workers and old objects let go there.
        bool makeAside_ = false;
        std::chrono::steady_clock::time_point lastPresent_;
        std::chrono::steady_clock::duration frameTime_{}; // Smoothed, between presented frames.
        Readied readied_;
        bool readiedAsked_ = false, readiedAllThere_ = false;
        std::size_t rehearsed_ = 0;
        bool rehearsalInTarget_ = false;
        std::uint64_t lastDrawn_ = 0;
        ComPtr<ID3D11VertexShader> mapVs_, actorVs_, skinVs_, skinMarkVs_, ringVs_, sightVs_, propVs_;
        ComPtr<ID3D11PixelShader> mapPs_, cutoutPs_, greyPs_, actorPs_, propImagePs_, propFlatPs_, pieceTintPs_;
        std::map<const ChampionAssets::PieceMesh*, GpuPiece> pieceMeshes_;
        GpuPiece sphere_, marker_;
        std::vector<PropInstance> pieceScratch_;
        std::vector<PlacedPiece> solidPieces_, seeThrough_;
        ComPtr<ID3D11Buffer> pieceInstances_;
        UINT pieceCapacity_ = 0;
        std::vector<Piece> lastPieces_;
        std::vector<Bubble> lastBubbles_;
        ComPtr<ID3D11InputLayout> mapLayout_, actorLayout_, skinLayout_, ringLayout_, sightLayout_, propLayout_;
        ComPtr<ID3D11Buffer> constants_, mapVertices_, mapIndices_, actorVertices_, ringVertices_, palettes_, instances_, handRows_, handInstances_, sightPlaces_, propInstances_;
        std::map<const ChampionAssets::ProjectileMesh*, GpuProp> props_;
        // A chain draws only its leading triangles.
        struct PlacedProp {
            const GpuProp* prop = nullptr;
            PropInstance instance;
            UINT indexCount = 0;
            std::optional<Outline> outline;
        };

        std::vector<PlacedProp> propScratch_;
        UINT propCapacity_ = 0;
        std::unique_ptr<EffectsGpu::Renderer> effects_;
        Decals::Layer decals_;
        std::span<const Decals::Mark> decalMarks_; // Of the picture being drawn.
        // What an effect of this picture shows: batches in the share of the hand that worked it out, none when out of view.
        struct SimulatedEffect {
            const Effects::Placement* placement = nullptr;
            std::shared_ptr<const Effects::System> system;
            EffectPass pass = EffectPass::World;
            const EffectsGpu::Share* share = nullptr;
            std::uint32_t firstBatch = 0, endBatch = 0;
        };

        std::vector<SimulatedEffect> simulated_;
        std::vector<std::uint32_t> simulationOrder_;
        Effects::KeptParticles keptParticles_;
        std::array<EffectsGpu::Share, Crew::MostHands> effectShares_;
        std::vector<EffectsGpu::BatchAt> effectBatches_; // Of the pass being drawn.
        std::vector<std::shared_ptr<const Effects::System>> effectSystems_;
        std::vector<Effects::Placement> lastEffects_;
        EffectsGpu::View simulatedView_{};
        bool simulatedHands_ = false;
        // Works out what an undrawn picture's effects show. After all it writes to, which it is done with first.
        std::unique_ptr<Crew::Job> simulation_;
        // How many effects had no system yet at the last redraw.
        std::size_t effectsLoading_ = 0;
#ifndef _WIN32
        // The browser's count of left-out draws that can be made, at the last redraw (D3D11Web::DrawsOwed).
        std::uint64_t drawsOwed_ = 0;
#endif
        // A shot names a projectile whose model may still arrive, which a paused view has to look for.
        bool projectilesPending_ = false;
        struct SightAsked {
            int player = 0;
            ComPtr<ID3D11Query> query;
        };

        // Answers normally take a frame or few. Past this many redraws behind, one goes unasked rather than piling up.
        static constexpr std::size_t MostSightRounds = 4;
        std::deque<std::vector<SightAsked>> sightRounds_;
        std::vector<ComPtr<ID3D11Query>> spareSightQueries_;
        std::optional<std::vector<int>> seenPlayers_; // None until an answer comes.
        std::vector<Sight> lastSights_;
        bool sightsOwed_ = false;
        UINT sightCapacity_ = 0;
        ComPtr<ID3D11ShaderResourceView> paletteView_, handRowsView_;
        ComPtr<ID3D11RasterizerState> raster_, handsRaster_;
        ComPtr<ID3D11SamplerState> sampler_;
        ComPtr<ID3D11DepthStencilState> depthWrite_, depthInFront_, depthWriteMarked_, tintOnce_, markOutlined_, besideOutlined_;
        ComPtr<ID3D11VertexShader> shadowCastVs_, shadowBoxVs_, screenVs_;
        ComPtr<ID3D11PixelShader> litPs_, litCutoutPs_, shadowPs_, shadowMsPs_, outlineGlowPs_, outlineGlowMsPs_, outlinePs_, stealthPs_, overlayPs_, tonePs_;
        ComPtr<ID3D11Buffer> outlineConstants_, stealthConstants_;
        ComPtr<ID3D11BlendState> addBlend_, modulateBlend_; // Overlays': light added, and the picture multiplied.
        // Overlays' game objects, each in a holder of one section, by their looks, kept alive beside them.
        std::map<const ChampionLook::Look*, std::pair<std::shared_ptr<const ChampionLook::Look>, GpuBody>> overlays_;
        ComPtr<ID3D11SamplerState> clampSampler_;
        // The bloom at a quarter of the picture's width and height, and where a pass of its blur goes. Made at their first use.
        std::array<Surface, 2> bloom_;
        ComPtr<ID3D11PixelShader> bloomGatherPs_, bloomAcrossPs_, bloomDownPs_, toneBloomPs_;
        ComPtr<ID3D11Buffer> bloomConstants_;
        // A single-sample copy of the picture, for what reads it and for the pass that finishes it.
        ComPtr<ID3D11Texture2D> behind_;
        ComPtr<ID3D11ShaderResourceView> behindView_, behindLinearView_;
        // What the effects blend in and read, at the picture's size (MakeCopies).
        ComPtr<ID3D11RenderTargetView> floatCopyTarget_, frameDepthTarget_;
        ComPtr<ID3D11ShaderResourceView> floatCopyView_, frameDepthView_;
        std::shared_ptr<MadeTargets> madeTargets_; // While a worker makes a new size.
        // The desaturated copy of the picture, shown in its place while the camera asks for it. Made at its first use.
        ComPtr<ID3D11Texture2D> greyed_;
        ComPtr<ID3D11ShaderResourceView> greyedView_;
        ComPtr<ID3D11RenderTargetView> greyedTarget_;
        ComPtr<ID3D11BlendState> factorBlend_;
        ComPtr<ID3D11PixelShader> desaturatePs_;
        bool greyedShown_ = false;
        // The copy with the camera's focus, shown in the picture's place while it asks for one, and the half-size picture
        // and its far and near layers it is made from. Made at their first use.
        Surface focused_;
        std::array<Surface, 3> focusHalves_;
        ComPtr<ID3D11PixelShader> focusHalvePs_, focusHalveMsPs_, focusBokehPs_, focusCombinePs_, focusCombineMsPs_;
        ComPtr<ID3D11Buffer> focusConstants_;
        ComPtr<ID3D11PixelShader> copyPs_;
        bool focusedShown_ = false;
        // The copy with the camera's grade, shown in the picture's place while it has one. Made at its first use.
        Surface graded_;
        ComPtr<ID3D11PixelShader> gradePs_;
        ComPtr<ID3D11Buffer> gradeConstants_;
        bool gradedShown_ = false;
        ComPtr<ID3D11PixelShader> darknessPs_, darknessMsPs_;
        ComPtr<ID3D11Buffer> darknessConstants_;
        // The models alone, for a camera that asks for them apart. Made at its first use.
        ComPtr<ID3D11Texture2D> models_;
        ComPtr<ID3D11ShaderResourceView> modelsView_;
        ComPtr<ID3D11RenderTargetView> modelsTarget_;
        ComPtr<ID3D11PixelShader> modelsPs_, modelsMsPs_;
        bool modelsShown_ = false;
        std::vector<OutlinedThing> outlined_; // The faintest first.
        std::vector<D3D11_RECT> glowRects_;
        // The outlines' light, smaller than the picture and spread. Made at its first use.
        Surface outlineGlow_;
        float glowTexel_ = 1; // The picture's pixels to each of the glow's.
        ComPtr<ID3D11RasterizerState> scissorRaster_;
        Matrix worldToClip_; // The picture's, as of this redraw.
        // What the game's shaders for champions bind beside their own.
        std::array<ComPtr<ID3D11SamplerState>, 9> gameSamplers_; // By the address modes across and down.
        ComPtr<ID3D11Buffer> gameGlobals_;                       // Null where the GPU can't run those shaders.
        std::vector<std::array<float, 4>> gameScratch_;
        std::vector<ChampionLook::Setting> agingScratch_;
        GameSection wornScratch_; // WornSection's.
        // By the look's cube, which the bodies holding it keep alive until ReleaseModels.
        std::map<const void*, ComPtr<ID3D11ShaderResourceView>> sharedCubes_;
        ComPtr<ID3D11Buffer> modelConstants_, casterConstants_;
        ComPtr<ID3D11ShaderResourceView> greyView_, flatView_, nothingView_, shadowView_;
        // The far plane's depth, for a model's see-through material that reads the frame's depth: nothing stands in front.
        ComPtr<ID3D11ShaderResourceView> farDepthView_;
        ComPtr<ID3D11DepthStencilView> shadowTarget_, depthReadOnlyView_;
        ComPtr<ID3D11ShaderResourceView> stencilReadView_;
        ComPtr<ID3D11SamplerState> shadowSampler_;
        ComPtr<ID3D11BlendState> shadowBlend_;
        ComPtr<ID3D11DepthStencilState> shadowOnOthers_;
        ComPtr<ID3D11RasterizerState> shadowRaster_;
        std::shared_ptr<const MapLight::Field> light_;
        // By cell, for lightWorld_.
        std::unordered_map<std::uint64_t, std::optional<MapLight::Field::SunsSeen>> sunsSeen_;
        std::unordered_map<LitPlace, MapLight::Light, LitPlaceHash> litPlaces_; // Of light_.
        std::shared_ptr<const ShotFlight::Collision> lightWorld_;               // Set once light_ has its shadows.
        std::vector<MapLight::Light> actorLights_;                              // One for each actor of this redraw that draws as a model.
        std::vector<Caster> casters_;
        std::vector<PointLight> lastLights_;
        std::vector<PointState> lastPoints_;
        std::vector<MapLookGpu::CaptureState> captureStates_;
        std::vector<MoverState> lastMovers_;
        std::vector<MapLookGpu::MoverState> moverStates_;
        std::optional<SolidMap> solidAhead_; // In the targets already (DrawMapAhead).
        D3D11_VIEWPORT viewport_{};
        ComPtr<ID3D11BlendState> blend_;
        // Everything draws its light into multisampled_ as the game does before its last pass, linear light through linearTarget_
        // and colours already encoded through drawTarget_; Tone finishes it into shown_. With the bloom it holds the light itself,
        // past white too: one view is then both of these and the effects' float copy, and the shaders decode encoded colours.
        ComPtr<ID3D11Texture2D> shown_, multisampled_;
        ComPtr<ID3D11ShaderResourceView> shownView_, depthReadView_, pictureView_;
        ComPtr<ID3D11RenderTargetView> shownTarget_, drawTarget_, linearTarget_;
        ComPtr<ID3D11DepthStencilView> depthView_;
        std::unique_ptr<MapLookGpu::Renderer> look_;
        // The look while a worker makes it.
        struct MadeLook {
            std::atomic<bool> done{false};
            std::unique_ptr<MapLookGpu::Renderer> look;
        };

        std::shared_ptr<MadeLook> madeLook_;
        std::string lookProblem_;
        std::vector<ComPtr<IUnknown>> retiring_;
        // A piece of each map may be on the GPU, whichever one shows.
        bool plainStarted_ = false, lookStarted_ = false, lookReady_ = false, showingLook_ = false;
        bool lookLit_ = false; // look_'s meshes without baked light have what light_ says.
        // The look's load isn't following the plain map's, so it has the tool to start.
        bool plainFailed_ = false, barRunning_ = false, barWantsLook_ = false;
        float plainSecondsDone_ = 0, lookSecondsDone_ = 0, barAt_ = 0;
        std::uint64_t barStartedAt_ = 0;
        std::uint64_t barFullAt_ = 0;
        std::uint64_t barFullForMs_ = 0;
        const char *plainStage_ = Starting, *lookStage_ = Starting, *barStage_ = Starting;
        // Champions read before the bar started, as at the last frame, and since when that many.
        std::size_t barChampionsBefore_ = 0, barChampionsDone_ = 0;
        std::chrono::steady_clock::time_point barChampionDoneAt_;
        // The tool's jobs finished before the bar started, as at the last frame, and when they last changed.
        std::uint64_t barJobsBefore_ = 0;
        GameFiles::Backlog barBacklog_;
        std::uint64_t barBacklogMovedAt_ = 0, barStageSince_ = 0;
        std::vector<ComPtr<ID3D11ShaderResourceView>> views_;
        std::vector<bool> cutouts_;
        std::vector<MapScene::Batch> batches_;
        std::vector<ActorVertex> actorScratch_;
        std::vector<Actor> lastActors_;
        std::vector<ShotShape> lastShots_;
        std::optional<Hands> lastHands_;
        std::vector<ChampionModel::JointRows> handPalette_;
        std::map<const ChampionModel::Body*, GpuBody> bodies_;
        std::vector<PosedActor> posed_;
        bool palettesChanged_ = false;  // Since they were last written.
        std::uint32_t paletteRows_ = 0; // Of all of them.
        std::vector<ModelInstance> modelInstances_, weaponInstances_;
        Camera lastCamera_;
        bool outlines_ = true;   // Camera::outlines of the picture being drawn.
        float screenHeight_ = 0; // Of the whole overlay in pixels, as of the last picture asked for.
        double clock_ = 0;       // Seconds on the replay's clock of the picture drawn last, which moving materials show.
        std::string requestedMap_, uploadedMap_;
        ImU32 lastBackground_ = 0;
        std::size_t mapVerticesDone_ = 0, mapIndicesDone_ = 0;
        UINT actorCapacity_ = 0, paletteCapacity_ = 0, instanceCapacity_ = 0, handRowsCapacity_ = 0, handInstanceCapacity_ = 0, ringVertexCount_ = 0, samples_ = 1, targetsSamples_ = 0, shadowAtlasSize_ = 0;
        bool pastWhite_ = false; // As the targets were made.
        bool supportsMsaa2_ = false, supportsMsaa4_ = false, qualityInitialized_ = false;
        Quality::Settings appliedQuality_;
        std::size_t modelDraws_ = 0, modelTriangles_ = 0;
        int width_ = 0, height_ = 0;
        bool dirty_ = true, modelsPending_ = false;
        std::uint64_t lastUsed_ = 0;
        FightProbe::GpuTimer fightProbeGpu_;
        std::vector<MapScene::Batch> fightProbeLookBatch_{MapScene::Batch{}};
    };

} // namespace MatchLedger::FightView::Detail
