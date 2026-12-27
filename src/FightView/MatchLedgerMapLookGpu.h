#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>
#include "FightView/MatchLedgerD3D11Util.h"
#include "FightView/MatchLedgerMapLight.h"
#include "FightView/MatchLedgerMapLook.h"

namespace MatchLedger {
    class Frustum;
}

// Draws a MapLook scene with the game's own shaders, fog and tone, on the presentation thread.
// Everything is created a little at a time, so that showing it never stalls a frame.
namespace MatchLedger::MapLookGpu {
    // Where a redraw looks from, in the view's axes and metres. Rays are per metre of view depth.
    struct View {
        float worldToClip[4][4]{};
        std::array<float, 3> eye{}, rayForward{}, rayRight{}, rayUp{};
        float nearPlane = 0, farPlane = 0;
        bool operator==(const View&) const = default;
    };

    struct Targets {
        ID3D11RenderTargetView* linear = nullptr; // Encodes on the way in.
        ID3D11DepthStencilView* depth = nullptr;
        ID3D11ShaderResourceView* depthView = nullptr;
        UINT width = 0, height = 0;
    };

    // A capture point's state for the meshes it recolours, as MapLook::LiveConstants takes it. Game units.
    struct CaptureState {
        std::array<float, 3> point{};
        int status = 0;
        float percent = 0;
    };

    // Where the map's script has an InterpActor (MapLook::Mover), as MapScript::PosesAt gives it.
    struct MoverState {
        std::string level;
        std::size_t exportIndex = 0;
        bool hidden = false;
        std::array<float, 12> moved{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    };

    // One small piece of a buffer that's too large to create in one go without a visible hitch.
    // Creates it first. False when the GPU won't take it.
    bool FillBuffer(ID3D11Device* device, ID3D11DeviceContext* context, const void* data, std::size_t bytes, UINT bindFlags, Microsoft::WRL::ComPtr<ID3D11Buffer>& buffer, std::size_t& done);

    class Renderer {
    public:
        // Textures filtered as the game's MaxAnisotropy.
        Renderer(ID3D11Device* device, ID3D11DeviceContext* context, unsigned maxAnisotropy);
        // Creates what is missing until the time runs out. True once all of it is on the GPU,
        // and after that the scene isn't needed. Pass the same scene each time.
        bool Upload(const MapLook::Scene& scene, std::chrono::steady_clock::duration budget);
        // All of it at once without the context, for a worker thread on a device that creates on any thread, in place of
        // Upload. True when it is ready to draw.
        bool UploadWhole(const MapLook::Scene& scene);
        // Drivers finish a shader on its first draw, which for all of them at once is a long frame.
        // Draws a few, out of sight, on the caller's own bindings: three, then more while the time lasts, as ones the
        // driver kept from an earlier run take it next to none. True once all have been drawn.
        // Into a target of the format that DrawSolid's will have.
        bool WarmSomeShaders(std::chrono::steady_clock::duration budget, DXGI_FORMAT format);
        // DrawSolid draws the solid map into cleared targets and DrawRest its fog and what of it is see-through, as linear
        // light that the caller finishes with Lookup once all else is drawn. Both bind whatever they need, so the caller's
        // own bindings have to be set again. DrawRest takes the view and targets of the DrawSolid before it.
        // Materials that move with the time show these seconds on the replay's clock.
        void DrawSolid(const View& view, const Targets& targets, float seconds);
        // onSolid draws what lies on the solid map, under its fog, into the targets bound then.
        void DrawRest(const View& view, const Targets& targets, const std::function<void()>& onSolid);
        // How the next DrawSolid recolours the meshes of each point given, and those of any other as nobody's.
        void ShowCaptures(std::span<const CaptureState> states);
        // The team the next DrawSolid's team-coloured meshes are seen by, 0 for the colours the map gives them.
        void ShowTo(int viewersTeam);
        // Where the next DrawSolid puts each mover given; any other stands where its level puts it.
        void ShowMovers(std::span<const MoverState> states);
        // Lights what has nothing baked into it (Light::Place) by the light of its middle, in game units. Black until then.
        void LightPlaces(const std::function<MapLight::Light(const std::array<float, 3>&)>& lightAt);
        // Moves everything sizeable out for the caller to let go of a little at a time. This can't draw after that.
        void HandOverObjects(std::vector<Microsoft::WRL::ComPtr<IUnknown>>& out);

        // The GPU couldn't take what's needed for every draw, so this will never be ready.
        [[nodiscard]] bool Failed() const {
            return failed_;
        }

        // How far Upload has got with this scene, and WarmSomeShaders with its shaders, 0 to 1.
        [[nodiscard]] float UploadShare(const MapLook::Scene& scene) const;
        [[nodiscard]] float WarmShare() const;
        [[nodiscard]] std::size_t DrawnLastTime() const {
            return drawn_;
        }

        [[nodiscard]] std::uint64_t IndexCount() const {
            return indexCount_;
        }

        // The map's colour table and its filter. Null until uploaded.
        [[nodiscard]] ID3D11ShaderResourceView* Lookup() const {
            return lookup_.Get();
        }

        [[nodiscard]] ID3D11SamplerState* LookupFilter() const {
            return lookupFilter_.Get();
        }

        [[nodiscard]] const MapLook::Bloom& Bloom() const {
            return tone_.bloom;
        }

    private:
        using SrvPtr = ID3D11ShaderResourceView*;
        static constexpr std::size_t TextureSlots = 32, SamplerSlots = 16;
        struct Shading {
            ID3D11PixelShader* pixel = nullptr;
            ID3D11VertexShader* vertex = nullptr;
            ID3D11InputLayout* layout = nullptr;
            ID3D11BlendState* blend = nullptr;
            std::array<SrvPtr, TextureSlots> views{};
            std::array<ID3D11SamplerState*, SamplerSlots> samplers{};
            std::uint32_t usedViews = 0, usedSamplers = 0;
            int lightMapSlot = -1, lightMapSampler = -1;
            bool readsFrameDepth = false;
        };

        struct Item {
            UINT firstIndex = 0, indexCount = 0;
            INT baseVertex = 0;
            int shading = 0;
            ID3D11Buffer* constants = nullptr;
            std::array<SrvPtr, 2> lightMaps{};
            std::array<ID3D11SamplerState*, 2> lightSamplers{};
            int rasterizer = 0;
            std::array<float, 3> center{}; // Metres, in the view's axes.
            float radius = 0;
            int live = -1;                              // The constants' live block, written again as it changes.
            int mover = -1;                             // In movers_.
            Microsoft::WRL::ComPtr<ID3D11Buffer> place; // The light of its place, for Light::Place.
        };

        struct Mover {
            MapLook::Mover which;
            Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
            std::array<float, 12> wanted{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0}, written = wanted;
            bool hidden = false;
        };

        // What the draw before left bound.
        struct Bound {
            D3D11Util::DrawBinder binder;
            const Shading* shading = nullptr;
        };

        bool CreateFixedObjects(const MapLook::Scene& scene);
        void TakeLiveBlocks(const MapLook::Scene& scene);
        void WriteLive(const Item& item);
        void UploadTextureStep(const MapLook::Scene& scene);
        void CreateCube(const MapLook::Cube& cube);
        void CreateVertexShader(const MapLook::Scene& scene, std::size_t index);
        void CreateNextPixelShader(const MapLook::Scene& scene);
        void CreateNextBlock(const MapLook::Scene& scene);
        void CreateLookup(const MapLook::Scene& scene);
        void Finish(const MapLook::Scene& scene);
        ID3D11SamplerState* SamplerFor(const MapLook::Scene& scene, int texture) const;
        void BuildLookup();
        bool EnsureFrameDepth(UINT width, UINT height);
        void BindScene(const Targets& targets);
        [[nodiscard]] bool InView(const Item& item, const Frustum& frustum) const;
        void DrawItem(const Item& item, Bound& bound);
        void DrawScreen(ID3D11PixelShader* pixel);
        void WriteMovers();
        // The middle of a draw where it stands now, in the view's axes and metres.
        [[nodiscard]] std::array<float, 3> CenterOf(const Item& item) const;

        Microsoft::WRL::ComPtr<ID3D11Device> device_;
        ID3D11DeviceContext* context_ = nullptr;
        bool fixedReady_ = false, ready_ = false, lookupBuilt_ = false, failed_ = false;

        Microsoft::WRL::ComPtr<ID3D11Buffer> vertices_, indices_, camera_, effect_, globals_, lookupConstants_, still_;
        std::vector<Mover> movers_;
        std::size_t verticesDone_ = 0, indicesDone_ = 0;
        std::vector<Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>> textures_, cubes_;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> textureBeingFilled_;
        std::size_t textureAt_ = 0, levelAt_ = 0, rowAt_ = 0;
        std::vector<Microsoft::WRL::ComPtr<ID3D11VertexShader>> vertexShaders_;
        std::vector<Microsoft::WRL::ComPtr<ID3D11InputLayout>> layouts_;
        std::vector<Microsoft::WRL::ComPtr<ID3D11PixelShader>> pixelShaders_;
        std::vector<Microsoft::WRL::ComPtr<ID3D11Buffer>> blocks_;
        std::vector<MapLook::LiveBlock> liveBlocks_;
        std::vector<int> liveOfBlock_;                               // By block, -1 for one that never changes.
        std::vector<std::pair<int, float>> captureWanted_;           // By live block: its point's status and percent.
        std::vector<std::optional<MapLook::LiveState>> liveWritten_; // By live block: what its buffer holds, once written.
        float seconds_ = 0;
        std::array<float, 3> eye_{}; // In game units.
        int viewersTeam_ = 0;
        GameShaders::ParameterValues liveValues_;
        std::vector<std::array<float, 4>> liveConstants_;

        Microsoft::WRL::ComPtr<ID3D11VertexShader> screenVs_, plainVs_;
        Microsoft::WRL::ComPtr<ID3D11PixelShader> fogPs_, fogMsPs_, depthPs_, depthMsPs_, lookupPs_, plainPs_;
        Microsoft::WRL::ComPtr<ID3D11InputLayout> plainLayout_;
        std::array<Microsoft::WRL::ComPtr<ID3D11RasterizerState>, 4> rasterizers_; // By flipped, then by two sided.
        Microsoft::WRL::ComPtr<ID3D11RasterizerState> screenRaster_;
        Microsoft::WRL::ComPtr<ID3D11DepthStencilState> depthWrite_, depthRead_, depthOff_;
        Microsoft::WRL::ComPtr<ID3D11BlendState> blendTranslucent_, blendAdditive_, blendModulate_, blendFog_;
        std::array<Microsoft::WRL::ComPtr<ID3D11SamplerState>, 9> samplers_; // By the address modes across and down.
        unsigned maxAnisotropy_ = 4;
        Microsoft::WRL::ComPtr<ID3D11SamplerState> lookupFilter_, frameDepthFilter_;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> grey_, blackCube_, lookup_, frameDepth_;
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> lookupTarget_, frameDepthTarget_;
        UINT frameDepthWidth_ = 0, frameDepthHeight_ = 0;
        bool usesFrameDepth_ = false;

        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> warmTarget_;
        Microsoft::WRL::ComPtr<ID3D11DepthStencilView> warmDepth_;
        std::size_t warmedItems_ = 0;
        std::vector<const Item*> toWarm_;

        std::vector<Shading> shadings_;
        std::vector<Item> items_;
        std::size_t firstBlended_ = 0;
        std::vector<std::pair<float, const Item*>> blendedOrder_;
        MapLook::Tone tone_;
        MapLook::Fog fog_;
        std::size_t drawn_ = 0;
        std::uint64_t indexCount_ = 0;
    };
} // namespace MatchLedger::MapLookGpu
