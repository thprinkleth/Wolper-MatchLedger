#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <utility>
#include <vector>
#include "FightView/MatchLedgerD3D11Util.h"
#include "FightView/MatchLedgerEffects.h"

namespace MatchLedger::Decals {
    struct Mark;
}

// Draws a moment of the game's particle effects into the fight view's target. A material whose compiled shader was read
// (EffectLook) draws with the game's own pixel shader into the linear view, blended as the game blends it. Any other is
// drawn the plain way: its image taken as a mask (see Effects' loader) coloured by the particle's and the material's
// colours, into the encoded view. Presentation thread.
namespace MatchLedger::EffectsGpu {
    // In the map's axes and metres, as the fight view draws.
    struct View {
        float eye[3], right[3], up[3];
        float worldToClip[4][4];
        float nearPlane = 0, farPlane = 0;
        float seconds = 0; // The game's clock, which its materials take as their time.
        bool operator==(const View&) const = default;
    };

    struct Targets {
        ID3D11RenderTargetView* encoded = nullptr; // Takes values as they are.
        ID3D11RenderTargetView* linear = nullptr;  // Encodes on the way in; null leaves every material the plain way.
        ID3D11DepthStencilView* depth = nullptr;
        ID3D11ShaderResourceView* depthView = nullptr; // Of the same depth, for soft particles; null treats the scene as far away.
        // The picture under `linear`, read decoded. With it the effects blend in a float copy of it, as the game's go past white.
        ID3D11ShaderResourceView* picture = nullptr;
        UINT width = 0, height = 0;
        // Made with the picture's targets: the float copy, R16G16B16A16_FLOAT with the picture's samples, and the depth in one
        // sample for soft particles, R32_FLOAT. Without them the effects blend in the picture itself and treat the scene as far away.
        // A picture that holds light past white itself is its own float copy: `linear` once more.
        ID3D11RenderTargetView* floatCopy = nullptr;
        ID3D11ShaderResourceView* floatCopyView = nullptr;
        ID3D11RenderTargetView* frameDepthTarget = nullptr;
        ID3D11ShaderResourceView* frameDepth = nullptr;
        // The picture as it was before, in one sample and read decoded, for the materials that read it; null leaves it grey.
        ID3D11ShaderResourceView* sceneColor = nullptr;
        bool overScene = false; // Drawn over the whole scene, whose depth KeepDepth kept.
    };

    // One thread's share of a picture's effects: what they show and, as far as that takes no device, what draws them.
    struct Share {
        struct PlainVertex {
            float position[3];
            float uv[2];
            std::uint16_t color[4]; // Half floats.
            std::uint32_t look;     // Image slice, and how it blends in the top bits.
            float corner[2];        // A sprite's place from its middle, -1 to 1 each way; zero along a strip.
        };

        // Of each of the frame's batches.
        struct Drawn {
            bool game = false; // With the game's shaders.
            // Which of a mesh's parts there are: those that write depth, and those that blend.
            bool solid = false, blended = false;
            bool readsDepth = false;
            int shading = -1;                            // Of the game's quads.
            std::uint32_t firstVertex = 0, vertices = 0; // In game or plain.
            std::uint32_t firstConstants = 0;            // Its shading's, or its sections' one after another.
            // What it can cover of the view, -1 to 1; `wraps` with a point behind the eye.
            float low[2] = {1, 1}, high[2] = {-1, -1};
            bool wraps = false;
        };

        void Clear();

        Effects::Frame frame;
        std::vector<Drawn> drawn;
        std::vector<EffectLook::ParticleVertex> game;
        std::vector<PlainVertex> plain;
        std::vector<std::array<float, 4>> constants;
        // Where its vertices, the frame's meshes and its constants are in the picture's buffers, once uploaded.
        std::uint32_t gameStart = 0, plainStart = 0, instancesStart = 0, constantsStart = 0;
        // Room to work in.
        GameShaders::ParameterValues parameters;
        std::vector<std::array<float, 4>> block;
    };

    struct BatchAt {
        const Share* share = nullptr;
        std::uint32_t index = 0;
    };

    // Works out what draws the batches added to the share's frame since the last call. Any thread, one at a time to a share.
    // `game` with a linear target.
    void Prepare(Share& share, const View& view, bool game);

    class Renderer {
    public:
        // Aside when the device creates on any thread: each system's images, meshes and shaders are then made on a worker.
        // Textures filtered as the game's MaxAnisotropy.
        Renderer(ID3D11Device* device, ID3D11DeviceContext* context, bool aside, unsigned maxAnisotropy);
        void FilterAs(unsigned maxAnisotropy);
        // Puts the picture's prepared shares on the GPU, for the draws of their batches that follow.
        void Upload(std::span<Share> shares);
        // Tested against the bound depth: solid meshes write it, everything else only reads it. Uses the caller's world-to-clip
        // matrix in vertex constant buffer 0 for the plain drawing. The batches' systems must be among `systems`, which are kept
        // for as long as their images, meshes and shaders stay on the GPU. A system's are made the first time a draw has it,
        // and until they are whole the draw leaves it out, as one still being read. Leaves the encoded target and depth bound.
        void Draw(std::span<const BatchAt> batches, std::span<const std::shared_ptr<const Effects::System>> systems, const View& view, const Targets& targets);
        // Keeps the depth as it is for a later draw over the scene. Leaves none of the targets bound.
        void KeepDepth(const Targets& targets);
        // Draws the decals of a picture onto the map in the linear target. One whose system isn't whole yet is left out, as
        // Draw does. Leaves the linear target and depth bound.
        void DrawDecals(std::span<const Decals::Mark> marks, const View& view, const Targets& targets);
        // What is drawn into the float copy between the two blends past white, as the effects do. False when there is no copy yet.
        bool CopyIntoFloat(const Targets& targets, const D3D11_RECT& within);
        void CopyBack(const Targets& targets, const D3D11_RECT& within);
        // Before each draw. Without a worker, makes what the draws wait for here, a few objects at a time within the budget.
        // True when a system left out of a draw is whole now, or the shaders a draw waited for are ready.
        bool MakeWaiting(std::chrono::steady_clock::duration budget);
        // Lets go of every image, mesh and shader.
        void Forget();
        std::size_t QuadsLastTime() const {
            return quads_;
        }

        std::size_t DrawsLastTime() const {
            return draws_;
        }

    private:
        using GlobalConstants = std::array<std::array<float, 4>, 10>;

        struct MeshInstance {
            float rows[3][4];
            float color[4];
        };

        struct GpuMesh {
            Microsoft::WRL::ComPtr<ID3D11Buffer> vertices, indices;
            UINT indexCount = 0;
        };

        // Everything of a system's on the GPU, made in one go before its first draw. Null where the GPU wouldn't take one.
        struct MadeSystem {
            explicit MadeSystem(std::shared_ptr<const Effects::System> made);
            // One object a call, in a fixed order. True once there are none left.
            bool MakeNext(ID3D11Device* device);
            std::shared_ptr<const Effects::System> system;
            // Those the plain drawing takes, each copied into the array as its slice and then let go. Null for the rest.
            std::vector<Microsoft::WRL::ComPtr<ID3D11Texture2D>> images;
            std::vector<bool> plainImages;
            std::vector<GpuMesh> meshes;
            std::vector<Microsoft::WRL::ComPtr<ID3D11PixelShader>> pixel;
            std::vector<Microsoft::WRL::ComPtr<ID3D11VertexShader>> vertex;
            std::vector<Microsoft::WRL::ComPtr<ID3D11InputLayout>> layouts;
            std::vector<Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>> textures;
            std::vector<Microsoft::WRL::ComPtr<ID3D11Buffer>> constants; // By shading, for those whose constants never change.
            std::size_t next = 0;
            std::atomic<bool> done{false};
        };

        // A decal in view, and where its triangles start in decalVertices_.
        struct SeenDecal {
            const Decals::Mark* mark = nullptr;
            std::uint32_t firstVertex = 0;
        };

        // A batch of a draw whose system is whole.
        struct Seen {
            float distance = 0; // Squared, from the eye.
            std::uint32_t order = 0;
            const Share* share = nullptr;
            const Effects::Batch* batch = nullptr;
            const Share::Drawn* drawn = nullptr;
            MadeSystem* made = nullptr;

            const Effects::Emitter& Emitter() const {
                return made->system->emitters[static_cast<std::size_t>(batch->emitter)];
            }

            std::span<const Effects::MeshParticle> Meshes() const {
                return std::span(share->frame.meshes).subspan(batch->first, batch->count);
            }
        };

        bool Ready();
        // The system's objects once they are whole, starting to make them the first time it is asked about.
        MadeSystem* Made(const std::shared_ptr<const Effects::System>& system);
        MadeSystem* MadeOf(const Effects::System& system) const;
        // Where an image of a system is in the array, copying it in first. -1 when it can't be.
        int SliceOf(MadeSystem& made, int image);
        const GpuMesh* MeshOf(const MadeSystem& made, int mesh) const;
        bool EnsureQuadIndices(std::size_t quads);
        void DrawPlainQuads(std::uint32_t firstVertex, std::uint32_t vertices);
        void DrawMeshes(const Seen& seen, bool solid);
        // Everything of a shading but its constants (buffer 0).
        bool BindShading(const MadeSystem& made, const EffectLook::Material& lookMaterial, int shading);
        // A shading's constants, which are the share's from `first` unless they never change.
        bool BindConstantsOf(const MadeSystem& made, int shading, const Share& share, std::size_t first);
        bool BindConstants(std::span<const std::array<float, 4>> constants);
        // What the game's shaders read of the view, with everything `nearer` toward the eye in depth.
        void SetCamera(const View& view, float nearer);
        void DrawGameQuads(const Seen& seen);
        void DrawGameMeshes(const Seen& seen, bool solid);
        // The pixels these batches can cover; empty when there are none.
        static D3D11_RECT Reach(std::span<const Seen> batches, const Targets& targets);
        // Full-screen passes, each kept to `within`.
        bool ResolveFrameDepth(const Targets& targets, const D3D11_RECT& within);
        void CopyPicture(ID3D11ShaderResourceView* from, ID3D11RenderTargetView* to, const D3D11_RECT& within);
        // Puts the triangles of the decals seen that aren't in decalVertices_ yet behind those of the pictures before.
        bool UploadDecals();
        // The same where the decals seen lie and nowhere else: marks strewn over the screen would otherwise cost all of it.
        void CopyUnderDecals(ID3D11ShaderResourceView* from, ID3D11RenderTargetView* to, ID3D11DepthStencilView* depth);
        void UseTarget(bool linear);
        ID3D11SamplerState* SamplerFor(const StoredImage* image) const;

        Microsoft::WRL::ComPtr<ID3D11Device> device_;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
        Microsoft::WRL::ComPtr<ID3D11VertexShader> quadVs_, meshVs_, screenVs_;
        Microsoft::WRL::ComPtr<ID3D11PixelShader> quadPs_, meshPs_, depthPs_, depthMsPs_, copyPs_, copyMsPs_, quadLinearPs_, meshLinearPs_;
        Microsoft::WRL::ComPtr<ID3D11InputLayout> quadLayout_, meshLayout_;
        Microsoft::WRL::ComPtr<ID3D11Buffer> quadVertices_, gameVertices_, quadIndices_, meshInstances_, gameInstances_, look_, camera_, globals_, constants_, shareConstants_;
        Microsoft::WRL::ComPtr<ID3D11BlendState> premultiplied_, translucent_, additive_, modulate_, solid_;
        Microsoft::WRL::ComPtr<ID3D11DepthStencilState> testOnly_, testAndWrite_, depthOff_;
        Microsoft::WRL::ComPtr<ID3D11RasterizerState> bothSides_, frontOnly_, scissored_;
        Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_, pointClamp_;
        std::array<Microsoft::WRL::ComPtr<ID3D11SamplerState>, 9> samplers_; // By the address modes across and down.
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> grey_, farDepth_;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> array_;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> arrayView_;
        bool floatCopy_ = false; // This draw blends in the float copy.
        UINT slices_ = 0, sliceCapacity_ = 0, quadCapacity_ = 0, gameCapacity_ = 0, indexCapacity_ = 0, instanceCapacity_ = 0, gameInstanceCapacity_ = 0, constantsCapacity_ = 0, shareConstantsCapacity_ = 0;
        bool tried_ = false, ready_ = false;
        bool drawOwed_ = false; // A draw had batches before the shaders were ready.
        // Those of the picture being drawn. Without its constants in one buffer, each draw writes its own.
        bool quadsUploaded_ = false, meshesUploaded_ = false, constantsUploaded_ = false;
#ifdef _WIN32
        Microsoft::WRL::ComPtr<ID3D11DeviceContext1> offsetting_; // Null where the device can't bind a part of a buffer as constants.
#endif
        const bool aside_;
        unsigned maxAnisotropy_;
        std::map<std::pair<const Effects::System*, int>, int> sliceOf_;
        std::map<const Effects::System*, std::shared_ptr<MadeSystem>> made_;
        std::vector<std::shared_ptr<MadeSystem>> waiting_; // Still being made.
        std::vector<MadeSystem*> whole_;                   // This draw's systems that are made.
        std::vector<Seen> seen_;                           // This draw's batches, farthest first.
        std::vector<std::array<float, 4>> constantScratch_;
        Microsoft::WRL::ComPtr<ID3D11VertexShader> decalVs_;
        Microsoft::WRL::ComPtr<ID3D11InputLayout> decalLayout_;
        Microsoft::WRL::ComPtr<ID3D11Buffer> decalVertices_;
        std::uint32_t decalCapacity_ = 0, decalsHeld_ = 0;   // In vertices.
        std::map<std::uint64_t, std::uint32_t> decalStarts_; // Where each cut (Mark::cut) it holds starts.
        std::vector<EffectLook::ParticleVertex> newDecalVertices_;
        std::vector<SeenDecal> decalsSeen_;
        std::vector<std::array<float, 4>> decalConstants_;
        GameShaders::ParameterValues decalParameters_;
        const Targets* targets_ = nullptr;
        ID3D11ShaderResourceView* depthForFrame_ = nullptr;
        int boundTarget_ = -1;
        D3D11Util::DrawBinder binder_;
        Microsoft::WRL::ComPtr<ID3D11Buffer> callerCamera_;
        Microsoft::WRL::ComPtr<ID3D11SamplerState> callerSampler_;
        Microsoft::WRL::ComPtr<ID3D11RasterizerState> callerRaster_;
        std::size_t quads_ = 0;
        std::size_t draws_ = 0;
    };
} // namespace MatchLedger::EffectsGpu
