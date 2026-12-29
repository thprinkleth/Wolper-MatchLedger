#include "FightView/MatchLedgerKillcamLayer.h"

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <future>
#include <iterator>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include "Capture/MatchLedgerGameReads.h"
#include "Hud/MatchLedgerHudArt.h"
#include "src/Game/GameContext.h"
#include "src/Hooks/DetourTransaction.h"
#include "src/Runtime/ProductExtension.h"

namespace MatchLedger::KillcamLayer {
    namespace {
        using Microsoft::WRL::ComPtr;

        // FDrawSceneCommand's Execute (command): renders the scene renderer at command + 8h through 0x9d5c90, which
        // finishes the world and its post-processing and then frees the renderer. The game's canvas HUD and Scaleform
        // interface are later commands of the same frame, so drawing when it returns lands between the two. Reverse
        // detours 0x9d5c90 itself and fingerprints it exactly, so this wraps its caller instead.
        using SceneCommandFn = unsigned (*)(void* command);
        // BeginRenderingViewFamily (canvas, view family, ...): without a rendering thread it calls 0x9d5c90 itself
        // (0x9c05f4) instead of enqueueing the command above.
        using ViewFamilyFn = std::uintptr_t (*)(void* canvas, void* family, void* third, std::uintptr_t fourth);
        // ATgPlayerController::ShouldHideUIWorldOverlay. UIWorldOverlay's tick (0x1689490) asks it every frame and
        // fades the game's nameplates, health bars and damage numbers out while it says so, and back in after.
        using HideWorldOverlayFn = int (*)(void* controller);
        // FSceneRenderer::Render (renderer), which 0x9d5c90 calls before it frees the renderer: every pass of the world
        // and its post-processing into the renderer's target. Of its callers (0x731969 on, too), only a renderer whose
        // target is the game window's viewport is ever skipped.
        using RenderFn = void (*)(void* renderer);
        SceneCommandFn originalSceneCommand = nullptr;
        RenderFn originalRender = nullptr;
        ViewFamilyFn originalViewFamily = nullptr;
        HideWorldOverlayFn originalHideWorldOverlay = nullptr;
        // GIsThreadedRendering, which StartRenderingThread (0x3972c0) sets.
        const int* threadedRendering = nullptr;
        std::atomic<bool> hideWorldOverlay{false};
        // The game window's FViewport. A scene renderer's view family (renderer + 8h) keeps its render target at
        // + 10h, so renderer + 18h; scenes drawn into textures have other targets.
        std::atomic<const void*> gameViewport{nullptr};
        constexpr std::size_t CommandRenderer = 0x8, RendererTarget = 0x18, FamilyTarget = 0x10;

        // Patchable is how many leading bytes another module's detour may have replaced with its jump.
        struct Entry {
            std::size_t rva;
            std::array<unsigned char, 16> bytes;
            std::size_t patchable;
        };

        // Paladins.exe SHA-256 0c51d381dfe9ecbc1f571ab36603478626375704f4e4e40482524a1adafd6f75. Any other build leaves the
        // killcam in the overlay.
        constexpr Entry SceneCommandEntry{0x9c7e90, {0x48, 0x83, 0xec, 0x28, 0x48, 0x8b, 0x49, 0x08, 0xe8, 0xf3, 0xdd, 0x00, 0x00, 0xb8, 0x10, 0x00}, 8};
        constexpr Entry ViewFamilyEntry{0x9bf900, {0x48, 0x8b, 0xc4, 0x44, 0x89, 0x48, 0x20, 0x4c, 0x89, 0x40, 0x18, 0x48, 0x89, 0x50, 0x10, 0x48}, 7};
        constexpr Entry HideWorldOverlayEntry{0x119ea20, {0x40, 0x53, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xd9, 0x48, 0x8b, 0x89, 0x88, 0x02, 0x00, 0x00}, 6};
        constexpr Entry RenderEntry{0x9d3040, {0x48, 0x8b, 0xc4, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xec, 0x40}, 6};
        // The interface pass's test of GIsThreadedRendering: cmp dword ptr [rip + 2d64c15h], 0.
        constexpr std::size_t ThreadedRenderingTest = 0xc2ccc0, ThreadedRenderingFlag = 0x39918dc;
        constexpr std::array<unsigned char, 7> ThreadedRenderingTestBytes{0x83, 0x3d, 0x15, 0x4c, 0xd6, 0x02, 0x00};
        // FDrawSceneCommand's vtable holds its Execute here.
        constexpr std::size_t SceneCommandVtableExecute = 0x2732aa0;
        // TgHUD::MapOutroFinished, the one implementation in every HUD class's vtable at 910h. The player controller's
        // RoundEnded state calls it about 7.25 s after the match ends; it sets UIHudResult's m_bMapOutroFinished, and that
        // scene's tick (0x1519df0) then brings in the post-match screen ("going home!"). It doesn't use its this pointer.
        using MapOutroFinishedFn = void (*)(AHUD* hud);
        MapOutroFinishedFn originalMapOutroFinished = nullptr;
        constexpr Entry MapOutroFinishedEntry{0x1163e20, {0x40, 0x53, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0x1d, 0xdf, 0x76, 0xbf, 0x02, 0x48, 0x85, 0xdb}, 6};
        constexpr std::size_t GameHudVtable = 0x2ee9090, MapOutroFinishedSlot = 0x910;

        enum class Hooks : std::uint8_t {
            NotTried,
            Installed,
            OtherBuild,
            EntryChanged,
            VtableChanged,
            Failed
        };

        bool EntryIntact(const unsigned char* base, const Entry& entry) {
            const unsigned char* at = base + entry.rva;
            if (std::memcmp(at, entry.bytes.data(), entry.bytes.size()) == 0) return true;
            // Another module's detour jumps over the first instructions and leaves the rest as the game has them.
            const bool jumps = at[0] == 0xe9 || at[0] == 0xeb || (at[0] == 0xff && at[1] == 0x25);
            return jumps && std::memcmp(at + entry.patchable, entry.bytes.data() + entry.patchable, entry.bytes.size() - entry.patchable) == 0;
        }

        bool ThisBuild(const unsigned char* base) {
            if (!base) return false;
            const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
            if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
            const auto* pe = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
            return pe->Signature == IMAGE_NT_SIGNATURE && pe->FileHeader.Machine == IMAGE_FILE_MACHINE_AMD64 && pe->FileHeader.TimeDateStamp == 0x679bfe80 && pe->OptionalHeader.SizeOfImage == 0x4c0f000;
        }

        bool SlotHolds(const unsigned char* base, std::size_t slot, std::size_t rva) {
            std::uintptr_t function = 0;
            std::memcpy(&function, base + slot, sizeof(function));
            return function == reinterpret_cast<std::uintptr_t>(base + rva);
        }

        Hooks Matches(const unsigned char* base) {
            if (!ThisBuild(base)) return Hooks::OtherBuild;
            if (std::memcmp(base + ThreadedRenderingTest, ThreadedRenderingTestBytes.data(), ThreadedRenderingTestBytes.size()) != 0) return Hooks::EntryChanged;
            for (const Entry& entry : {SceneCommandEntry, ViewFamilyEntry, HideWorldOverlayEntry})
                if (!EntryIntact(base, entry)) return Hooks::EntryChanged;
            return SlotHolds(base, SceneCommandVtableExecute, SceneCommandEntry.rva) ? Hooks::Installed : Hooks::VtableChanged;
        }

        Hooks MatchesWorldSkip(const unsigned char* base) {
            if (!ThisBuild(base)) return Hooks::OtherBuild;
            return EntryIntact(base, RenderEntry) ? Hooks::Installed : Hooks::EntryChanged;
        }

        Hooks MatchesOutro(const unsigned char* base) {
            if (!ThisBuild(base)) return Hooks::OtherBuild;
            if (!EntryIntact(base, MapOutroFinishedEntry)) return Hooks::EntryChanged;
            return SlotHolds(base, GameHudVtable + MapOutroFinishedSlot, MapOutroFinishedEntry.rva) ? Hooks::Installed : Hooks::VtableChanged;
        }

        constexpr char ShaderSource[] = R"(
cbuffer Layer : register(b0) {
    float2 displaySize;
    float presence;
    float unused;
};
Texture2D image : register(t0);
SamplerState linearClamp : register(s0);
struct PictureOut {
    float4 position : SV_Position;
    float2 uv : TEXCOORD;
};
PictureOut PictureVS(uint id : SV_VertexID) {
    PictureOut o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.position = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float4 PicturePS(PictureOut i) : SV_Target {
    return float4(image.Sample(linearClamp, i.uv).rgb, presence);
}
struct ListIn {
    float2 position : POSITION;
    float2 uv : TEXCOORD;
    float4 color : COLOR;
};
struct ListOut {
    float4 position : SV_Position;
    float2 uv : TEXCOORD;
    float4 color : COLOR;
};
ListOut ListVS(ListIn i) {
    ListOut o;
    o.position = float4(i.position / displaySize * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = i.uv;
    o.color = i.color;
    return o;
}
float4 ListPS(ListOut i) : SV_Target {
    float4 color = i.color * image.Sample(linearClamp, i.uv);
    color.a *= presence;
    return color;
}
)";
        struct CompiledShaders {
            ComPtr<ID3DBlob> pictureVs, picturePs, listVs, listPs;
            bool whole = false;
        };

        // On a thread of its own from the game's first Direct3D 11 present, long before a killcam wants them: compiling
        // would stall a frame. Never destroyed.
        const std::shared_future<CompiledShaders>& ShadersCompiledAway() {
            static const auto* compiled = new std::shared_future<CompiledShaders>(std::async(std::launch::async, [] {
                                                                                      const auto compile = [](const char* entry, const char* target, ComPtr<ID3DBlob>& code) { return SUCCEEDED(D3DCompile(ShaderSource, sizeof(ShaderSource) - 1, nullptr, nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, nullptr)); };
                                                                                      CompiledShaders shaders;
                                                                                      shaders.whole = compile("PictureVS", "vs_4_0", shaders.pictureVs) && compile("PicturePS", "ps_4_0", shaders.picturePs) && compile("ListVS", "vs_4_0", shaders.listVs) && compile("ListPS", "ps_4_0", shaders.listPs);
                                                                                      return shaders;
                                                                                  }).share());
            return *compiled;
        }

        Hooks Install();
        Hooks InstallOutroHold();
        Hooks InstallWorldSkip();
        std::atomic<Hooks> outroHook{Hooks::NotTried};
        // Only once the setting has asked for it: off, the game's render goes untouched.
        Hooks worldSkipHook = Hooks::NotTried;
        bool WorthRetrying(Hooks hooks) {
            return hooks != Hooks::Installed && hooks != Hooks::OtherBuild;
        }

        std::atomic<DWORD> presentThread{0};
        constexpr unsigned long long FramesWithoutWorld = 3;

        // What the scene hook draws, copied out of the overlay's frame.
        struct Shown {
            struct Command {
                ImVec4 clip;
                ComPtr<ID3D11ShaderResourceView> texture;
                unsigned count = 0, indexOffset = 0, vertexOffset = 0;
                bool adds = false; // Under HudArt::AddBlend.
            };

            ComPtr<ID3D11ShaderResourceView> picture;
            float presence = 0;
            bool coversWorld = false;
            ImVec2 display{};
            std::vector<ImDrawVert> vertices;
            std::vector<ImDrawIdx> indices;
            std::vector<Command> commands;
        };

        class Layer {
        public:
            void BeginFrame(const ProductPresentFrame& frame, bool wanted, bool worldSkipWanted) {
                presentThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
                presents_.store(presents_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
                drawnLastFrame_.store(drawnThisPresent_, std::memory_order_release);
                drawnThisPresent_ = false;
                // A Hide with no Show after it in the last overlay frame. Showing again in the same frame never blinks.
                if (hidePending_) {
                    hidePending_ = false;
                    if (hasShown_.load(std::memory_order_relaxed)) {
                        const std::scoped_lock lock(frameMutex_);
                        shown_ = {};
                        hasShown_.store(false, std::memory_order_release);
                        hideWorldOverlay.store(false, std::memory_order_relaxed);
                    }
                }
                direct3D11_ = frame.graphics.renderer == ProductRenderer::D3D11 && frame.graphics.device;
                if (direct3D11_) ShadersCompiledAway();
                if (!direct3D11_ || !wanted) return;
                const ULONGLONG now = GetTickCount64();
                // Tried again now and then: a thread that ends while the hooks go in fails the whole attempt.
                constexpr ULONGLONG RetryMs = 2000;
                const bool worldSkipDue = worldSkipWanted && WorthRetrying(worldSkipHook);
                if (now >= retryAt_ && (WorthRetrying(hooks_) || WorthRetrying(outroHook.load(std::memory_order_relaxed)) || worldSkipDue)) {
                    if (WorthRetrying(hooks_)) hooks_ = Install();
                    if (WorthRetrying(outroHook.load(std::memory_order_relaxed))) outroHook.store(InstallOutroHold(), std::memory_order_relaxed);
                    if (worldSkipDue) worldSkipHook = InstallWorldSkip();
                    retryAt_ = now + RetryMs;
                }
                if (hooks_ != Hooks::Installed) return;
                if (!gameViewport.load(std::memory_order_relaxed) || now - viewportAt_ >= 250) {
                    viewportAt_ = now;
                    gameViewport.store(GameReads::ReadGameViewport(GameContext::LocalPlayer), std::memory_order_release);
                }
                // A module owning the Present hook may not say when the game presents through a new swap chain; a picture
                // drawn into the old one's buffer would never be seen while its sound played.
                if (frame.swapChain != targetChain_ && hasTarget_.load(std::memory_order_relaxed)) {
                    const std::scoped_lock lock(frameMutex_);
                    ReleaseTarget();
                }
                if (frame.graphics.device == rawDevice_ && hasTarget_.load(std::memory_order_relaxed) && pipelineTried_) return;
                ComPtr<ID3D11Device> device;
                if (FAILED(frame.graphics.device->QueryInterface(IID_PPV_ARGS(&device)))) return;
                const std::scoped_lock lock(frameMutex_);
                if (device != device_) {
                    ReleaseLocked();
                    ReleaseDevice();
                    device_ = device;
                    rawDevice_ = frame.graphics.device;
                }
                const auto& compiled = ShadersCompiledAway();
                if (!pipelineTried_ && compiled.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
                    pipelineTried_ = true;
                    pipelineReady_ = CreatePipeline(compiled.get());
                }
                if (!target_ && frame.swapChain) CreateTarget(frame.swapChain);
            }

            void Release() {
                const std::scoped_lock lock(frameMutex_);
                ReleaseLocked();
            }

            bool Available() const {
                return hooks_ == Hooks::Installed && pipelineReady_ && hasTarget_.load(std::memory_order_relaxed) && Recent(worldSeen_.load(std::memory_order_relaxed));
            }

            ImVec2 TargetSize() const {
                return {static_cast<float>(width_), static_cast<float>(height_)};
            }

            void Show(ImTextureID picture, float presence, const ImDrawList* over, ImVec2 display, bool coversWorld) {
                Shown next;
                next.picture = reinterpret_cast<ID3D11ShaderResourceView*>(picture);
                next.presence = presence;
                next.coversWorld = coversWorld;
                next.display = display;
                if (over) {
                    next.vertices.assign(over->VtxBuffer.begin(), over->VtxBuffer.end());
                    next.indices.assign(over->IdxBuffer.begin(), over->IdxBuffer.end());
                    bool adds = false;
                    for (const ImDrawCmd& command : over->CmdBuffer) {
                        if (command.UserCallback) {
                            adds = command.UserCallback == HudArt::AddBlend;
                            continue;
                        }
                        // An atlas page made this frame has no texture until the overlay's renderer uploads it, and
                        // ImDrawCmd::GetTexID asserts on that.
                        auto* texture = reinterpret_cast<ID3D11ShaderResourceView*>(command.TexRef.GetTexID());
                        if (command.ElemCount == 0 || !texture) continue;
                        next.commands.push_back({command.ClipRect, texture, command.ElemCount, command.IdxOffset, command.VtxOffset, adds});
                    }
                }
                hidePending_ = false;
                const bool visible = next.picture && presence > 0;
                const std::scoped_lock lock(frameMutex_);
                shown_ = std::move(next);
                hasShown_.store(visible, std::memory_order_release);
                hideWorldOverlay.store(visible, std::memory_order_relaxed);
            }

            void Hide() {
                hidePending_ = true;
            }

            bool Showing() const {
                return drawnLastFrame_.load(std::memory_order_acquire) || hasShown_.load(std::memory_order_acquire);
            }

            // As a scene starts rendering: whether DrawAfterWorld will cover all of it, opaque, when it finishes, so the
            // world needn't be drawn under it. Its thread, target and checks; Show and BeginFrame run on that thread too.
            bool CoversWorld(const void* target) {
                if (GetCurrentThreadId() != presentThread.load(std::memory_order_relaxed) || !target || target != gameViewport.load(std::memory_order_acquire)) return false;
                if (drawnThisPresent_ || !hasShown_.load(std::memory_order_acquire)) return false;
                const std::scoped_lock lock(frameMutex_);
                return CanDrawLocked() && shown_.coversWorld && shown_.presence >= 1;
            }

            // When the game has finished a scene, with its canvas HUD and Scaleform interface still to come. Only the
            // game window's scene on the thread that presents it, so into the immediate context, once a present.
            void DrawAfterWorld(const void* target) {
                const auto currentPresent = presents_.load(std::memory_order_relaxed);
                if (GetCurrentThreadId() != presentThread.load(std::memory_order_relaxed)) {
                    otherThreadSeen_.store(currentPresent, std::memory_order_relaxed);
                    return;
                }
                if (!target || target != gameViewport.load(std::memory_order_acquire)) {
                    offscreenSeen_.store(currentPresent, std::memory_order_relaxed);
                    return;
                }
                worldSeen_.store(currentPresent, std::memory_order_relaxed);
                if (drawnThisPresent_ || !hasShown_.load(std::memory_order_acquire)) return;
                const std::scoped_lock lock(frameMutex_);
                if (!CanDrawLocked() || drawnThisPresent_) return;
                drawnThisPresent_ = true;
                ComPtr<ID3DDeviceContextState> saved;
                context_->SwapDeviceContextState(state_.Get(), &saved);
                Draw(context_.Get());
                context_->SwapDeviceContextState(saved.Get(), nullptr);
            }

        private:
            bool CanDrawLocked() const {
                return device_ && pipelineReady_ && shown_.picture && target_ && shown_.presence > 0;
            }

            bool Recent(unsigned long long seen) const {
                return seen > 0 && presents_.load(std::memory_order_relaxed) - seen <= FramesWithoutWorld;
            }

            void ReleaseDevice() {
                rawDevice_ = nullptr;
                pipelineReady_ = pipelineTried_ = false;
                context_.Reset();
                state_.Reset();
                pictureVs_.Reset();
                listVs_.Reset();
                picturePs_.Reset();
                listPs_.Reset();
                listLayout_.Reset();
                constants_.Reset();
                vertices_.Reset();
                indices_.Reset();
                vertexCapacity_ = indexCapacity_ = 0;
                sampler_.Reset();
                blend_.Reset();
                addBlend_.Reset();
                raster_.Reset();
                depth_.Reset();
            }

            bool CreatePipeline(const CompiledShaders& shaders) {
                if (!shaders.whole) return false;
                ComPtr<ID3D11Device1> device1;
                ComPtr<ID3D11DeviceContext> immediate;
                if (FAILED(device_.As(&device1))) return false;
                device_->GetImmediateContext(&immediate);
                if (FAILED(immediate.As(&context_))) return false;
                const auto feature = device_->GetFeatureLevel();
                const UINT flags = (device_->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED) ? D3D11_1_CREATE_DEVICE_CONTEXT_STATE_SINGLETHREADED : 0;
                if (FAILED(device1->CreateDeviceContextState(flags, &feature, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), nullptr, &state_))) return false;

                ID3DBlob* const pictureVs = shaders.pictureVs.Get();
                ID3DBlob* const picturePs = shaders.picturePs.Get();
                ID3DBlob* const listVs = shaders.listVs.Get();
                ID3DBlob* const listPs = shaders.listPs.Get();
                if (FAILED(device_->CreateVertexShader(pictureVs->GetBufferPointer(), pictureVs->GetBufferSize(), nullptr, &pictureVs_)) || FAILED(device_->CreatePixelShader(picturePs->GetBufferPointer(), picturePs->GetBufferSize(), nullptr, &picturePs_)) || FAILED(device_->CreateVertexShader(listVs->GetBufferPointer(), listVs->GetBufferSize(), nullptr, &listVs_)) ||
                    FAILED(device_->CreatePixelShader(listPs->GetBufferPointer(), listPs->GetBufferSize(), nullptr, &listPs_)))
                    return false;
                const D3D11_INPUT_ELEMENT_DESC elements[] = {
                    {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, offsetof(ImDrawVert, pos), D3D11_INPUT_PER_VERTEX_DATA, 0},
                    {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, offsetof(ImDrawVert, uv), D3D11_INPUT_PER_VERTEX_DATA, 0},
                    {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, offsetof(ImDrawVert, col), D3D11_INPUT_PER_VERTEX_DATA, 0},
                };
                if (FAILED(device_->CreateInputLayout(elements, static_cast<UINT>(std::size(elements)), listVs->GetBufferPointer(), listVs->GetBufferSize(), &listLayout_))) return false;

                D3D11_BUFFER_DESC constants{};
                constants.ByteWidth = 16;
                constants.Usage = D3D11_USAGE_DYNAMIC;
                constants.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
                constants.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                if (FAILED(device_->CreateBuffer(&constants, nullptr, &constants_))) return false;
                D3D11_SAMPLER_DESC sampler{};
                sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
                sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
                sampler.MaxLOD = D3D11_FLOAT32_MAX;
                if (FAILED(device_->CreateSamplerState(&sampler, &sampler_))) return false;
                // Colour only: the game's interface may read the back buffer's alpha.
                D3D11_BLEND_DESC blend{};
                auto& over = blend.RenderTarget[0];
                over.BlendEnable = TRUE;
                over.SrcBlend = D3D11_BLEND_SRC_ALPHA;
                over.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
                over.BlendOp = over.BlendOpAlpha = D3D11_BLEND_OP_ADD;
                over.SrcBlendAlpha = D3D11_BLEND_ZERO;
                over.DestBlendAlpha = D3D11_BLEND_ONE;
                over.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
                if (FAILED(device_->CreateBlendState(&blend, &blend_))) return false;
                over.DestBlend = D3D11_BLEND_ONE;
                if (FAILED(device_->CreateBlendState(&blend, &addBlend_))) return false;
                D3D11_RASTERIZER_DESC raster{};
                raster.FillMode = D3D11_FILL_SOLID;
                raster.CullMode = D3D11_CULL_NONE;
                raster.ScissorEnable = TRUE;
                raster.DepthClipEnable = TRUE;
                if (FAILED(device_->CreateRasterizerState(&raster, &raster_))) return false;
                D3D11_DEPTH_STENCIL_DESC depth{};
                depth.DepthEnable = FALSE;
                depth.StencilEnable = FALSE;
                return SUCCEEDED(device_->CreateDepthStencilState(&depth, &depth_));
            }

            void CreateTarget(IDXGISwapChain* swapChain) {
                ComPtr<ID3D11Texture2D> buffer;
                if (FAILED(swapChain->GetBuffer(0, IID_PPV_ARGS(&buffer))) || FAILED(device_->CreateRenderTargetView(buffer.Get(), nullptr, &target_))) return;
                D3D11_TEXTURE2D_DESC description{};
                buffer->GetDesc(&description);
                width_ = static_cast<int>(description.Width);
                height_ = static_cast<int>(description.Height);
                targetChain_ = swapChain;
                hasTarget_.store(true, std::memory_order_relaxed);
            }

            void ReleaseTarget() {
                hasTarget_.store(false, std::memory_order_relaxed);
                target_.Reset();
                targetChain_ = nullptr;
                width_ = height_ = 0;
            }

            void ReleaseLocked() {
                shown_ = {};
                hidePending_ = false;
                hasShown_.store(false, std::memory_order_release);
                drawnLastFrame_.store(false, std::memory_order_release);
                hideWorldOverlay.store(false, std::memory_order_relaxed);
                ReleaseTarget();
            }

            bool UploadList(ID3D11DeviceContext* context) {
                const int vertexCount = static_cast<int>(shown_.vertices.size()), indexCount = static_cast<int>(shown_.indices.size());
                if (vertexCount == 0 || indexCount == 0 || shown_.commands.empty()) return false;
                const auto ensure = [this](ComPtr<ID3D11Buffer>& buffer, int& capacity, int needed, UINT stride, UINT bind) {
                    if (buffer && capacity >= needed) return true;
                    buffer.Reset();
                    capacity = needed + needed / 2;
                    D3D11_BUFFER_DESC description{};
                    description.ByteWidth = static_cast<UINT>(capacity) * stride;
                    description.Usage = D3D11_USAGE_DYNAMIC;
                    description.BindFlags = bind;
                    description.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                    return SUCCEEDED(device_->CreateBuffer(&description, nullptr, &buffer));
                };
                if (!ensure(vertices_, vertexCapacity_, vertexCount, sizeof(ImDrawVert), D3D11_BIND_VERTEX_BUFFER) || !ensure(indices_, indexCapacity_, indexCount, sizeof(ImDrawIdx), D3D11_BIND_INDEX_BUFFER)) return false;
                const auto copy = [context](ID3D11Buffer* buffer, const void* data, std::size_t bytes) {
                    D3D11_MAPPED_SUBRESOURCE mapped{};
                    if (FAILED(context->Map(buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return false;
                    std::memcpy(mapped.pData, data, bytes);
                    context->Unmap(buffer, 0);
                    return true;
                };
                return copy(vertices_.Get(), shown_.vertices.data(), shown_.vertices.size() * sizeof(ImDrawVert)) && copy(indices_.Get(), shown_.indices.data(), shown_.indices.size() * sizeof(ImDrawIdx));
            }

            void Draw(ID3D11DeviceContext* context) {
                const ImVec2 display = shown_.display;
                D3D11_MAPPED_SUBRESOURCE mapped{};
                if (FAILED(context->Map(constants_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return;
                const float values[4] = {display.x > 0 ? display.x : static_cast<float>(width_), display.y > 0 ? display.y : static_cast<float>(height_), shown_.presence, 0};
                std::memcpy(mapped.pData, values, sizeof(values));
                context->Unmap(constants_.Get(), 0);

                const D3D11_VIEWPORT viewport{0, 0, static_cast<float>(width_), static_cast<float>(height_), 0, 1};
                const D3D11_RECT whole{0, 0, width_, height_};
                context->OMSetRenderTargets(1, target_.GetAddressOf(), nullptr);
                context->OMSetBlendState(blend_.Get(), nullptr, 0xffffffff);
                context->OMSetDepthStencilState(depth_.Get(), 0);
                context->RSSetState(raster_.Get());
                context->RSSetViewports(1, &viewport);
                context->RSSetScissorRects(1, &whole);
                context->VSSetConstantBuffers(0, 1, constants_.GetAddressOf());
                context->PSSetConstantBuffers(0, 1, constants_.GetAddressOf());
                context->PSSetSamplers(0, 1, sampler_.GetAddressOf());

                context->IASetInputLayout(nullptr);
                context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                context->VSSetShader(pictureVs_.Get(), nullptr, 0);
                context->GSSetShader(nullptr, nullptr, 0);
                context->PSSetShader(picturePs_.Get(), nullptr, 0);
                context->PSSetShaderResources(0, 1, shown_.picture.GetAddressOf());
                context->Draw(3, 0);

                if (UploadList(context)) DrawList(context);
                ID3D11ShaderResourceView* none = nullptr;
                context->PSSetShaderResources(0, 1, &none);
                context->OMSetRenderTargets(0, nullptr, nullptr);
            }

            void DrawList(ID3D11DeviceContext* context) {
                const UINT stride = sizeof(ImDrawVert), offset = 0;
                context->IASetInputLayout(listLayout_.Get());
                context->IASetVertexBuffers(0, 1, vertices_.GetAddressOf(), &stride, &offset);
                context->IASetIndexBuffer(indices_.Get(), sizeof(ImDrawIdx) == 2 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT, 0);
                context->VSSetShader(listVs_.Get(), nullptr, 0);
                context->PSSetShader(listPs_.Get(), nullptr, 0);
                const ImVec2 display = shown_.display;
                const float scaleX = display.x > 0 ? static_cast<float>(width_) / display.x : 1, scaleY = display.y > 0 ? static_cast<float>(height_) / display.y : 1;
                bool adding = false;
                for (const Shown::Command& command : shown_.commands) {
                    if (command.adds != adding) {
                        adding = command.adds;
                        context->OMSetBlendState(adding ? addBlend_.Get() : blend_.Get(), nullptr, 0xffffffff);
                    }
                    const D3D11_RECT clip{static_cast<LONG>((std::max)(0.0f, command.clip.x * scaleX)), static_cast<LONG>((std::max)(0.0f, command.clip.y * scaleY)), static_cast<LONG>((std::min)(static_cast<float>(width_), command.clip.z * scaleX)), static_cast<LONG>((std::min)(static_cast<float>(height_), command.clip.w * scaleY))};
                    if (clip.right <= clip.left || clip.bottom <= clip.top) continue;
                    context->RSSetScissorRects(1, &clip);
                    context->PSSetShaderResources(0, 1, command.texture.GetAddressOf());
                    context->DrawIndexed(command.count, command.indexOffset, static_cast<INT>(command.vertexOffset));
                }
            }

            // Written from the scene hook's thread as well, where a torn read only misreports the status line.
            std::atomic<unsigned long long> presents_ = 0, worldSeen_ = 0, otherThreadSeen_ = 0, offscreenSeen_ = 0;
            std::atomic<bool> hasShown_{false}, drawnLastFrame_{false}, hasTarget_{false};
            IUnknown* rawDevice_ = nullptr;
            Hooks hooks_ = Hooks::NotTried;
            ULONGLONG retryAt_ = 0, viewportAt_ = 0;
            bool direct3D11_ = false, pipelineReady_ = false, pipelineTried_ = false, hidePending_ = false, drawnThisPresent_ = false;
            // Guards shown_ and the objects below against a resize or Show while a scene finishes.
            std::mutex frameMutex_;
            Shown shown_;
            ComPtr<ID3D11Device> device_;
            ComPtr<ID3D11DeviceContext1> context_;
            ComPtr<ID3DDeviceContextState> state_;
            ComPtr<ID3D11RenderTargetView> target_;
            // Compared only: the buffer target_ holds keeps its swap chain alive.
            IDXGISwapChain* targetChain_ = nullptr;
            int width_ = 0, height_ = 0;
            ComPtr<ID3D11VertexShader> pictureVs_, listVs_;
            ComPtr<ID3D11PixelShader> picturePs_, listPs_;
            ComPtr<ID3D11InputLayout> listLayout_;
            ComPtr<ID3D11Buffer> constants_, vertices_, indices_;
            int vertexCapacity_ = 0, indexCapacity_ = 0;
            ComPtr<ID3D11SamplerState> sampler_;
            ComPtr<ID3D11BlendState> blend_;
            ComPtr<ID3D11BlendState> addBlend_;
            ComPtr<ID3D11RasterizerState> raster_;
            ComPtr<ID3D11DepthStencilState> depth_;
        };

        // Never destroyed: releasing graphics objects during process exit can reach an unloaded driver.
        Layer& Instance() {
            static Layer* layer = new Layer;
            return *layer;
        }

        template<class T>
        T Field(const void* object, std::size_t offset) {
            T value{};
            if (object) std::memcpy(&value, static_cast<const unsigned char*>(object) + offset, sizeof(value));
            return value;
        }

        unsigned SceneCommandHook(void* command) {
            // Read first: the scene frees its renderer.
            const void* target = Field<const void*>(Field<const void*>(command, CommandRenderer), RendererTarget);
            const unsigned result = originalSceneCommand(command);
            Instance().DrawAfterWorld(target);
            return result;
        }

        std::uintptr_t ViewFamilyHook(void* canvas, void* family, void* third, std::uintptr_t fourth) {
            const void* target = Field<const void*>(family, FamilyTarget);
            const std::uintptr_t result = originalViewFamily(canvas, family, third, fourth);
            if (*threadedRendering == 0) Instance().DrawAfterWorld(target);
            return result;
        }

        void RenderHook(void* renderer) {
            if (Instance().CoversWorld(Field<const void*>(renderer, RendererTarget))) return;
            originalRender(renderer);
        }

        int HideWorldOverlayHook(void* controller) {
            if (hideWorldOverlay.load(std::memory_order_relaxed)) return 1;
            return originalHideWorldOverlay(controller);
        }

        // The game's interface pieces that show the player it watches while dead: health, abilities, cards, buffs, ammo and
        // the champion meters, such as Io's. Widget names as UIGameMoviePlayer binds them.
        // The player panel stays: while dead it carries the game's death screen, its stripes and "Respawning in".
        constexpr std::string_view WatchedPlayerScenes[] = {"UIHudSkills", "UIHudSkills3P", "UIHudCards", "UIHudDebuff", "UIHudSniper", "UIHudBinoculars", "UIHudStrix", "UIHudImani", "UIHudIo", "UIHudTiberius", "UIHudKoga", "UIHudAtlas", "UIHudChomp", "UIHudVora", "UIHudYagorath", "UIHudVatu", "UIHudSaati", "UIHudRei", "UIHudNyx", "UIHudSeven", "UIHudVampire", "UIHudCaspian", "UIHudMoji"};
        // UIHud's own subscenes of the same pieces: UIHUD_SCENE_CARDS, _BUFFS, _SKILLS and _SKILLS3P.
        constexpr int WatchedPlayerSubscenes[] = {3, 7, 9, 10};
        // A play draws its own player and team bars, so the local player's panel and the team bars at the top go too. So does
        // the middle of the HUD, whose crosshair and rounds the game hides itself only while dead or after the match.
        constexpr std::string_view PlayScenes[] = {"UIHudPlayer", "UIHudTeam", "UIHudCenter"};
        constexpr int PlaySubscenes[] = {2};
        // The game's post-match screen (its result, accolades and tabs), the header over it and the chat, and before it
        // the match's victory or defeat banner.
        constexpr std::string_view PostMatchScreen[] = {"UIEndOfMatchLobby"};
        constexpr std::string_view PostMatchScenes[] = {"UIEndOfMatchLobby", "UIHeader", "UIChatScene", "UILobbyChat", "UIHudResult"};
        constexpr int MostScenes = 64, MostMapEntries = 512;
        std::atomic<bool> watchPostMatch{false}, hidePostMatch{false}, hidePlayHud{false}, gameCursorShown{false};
        // When the game thread first saw the post-match screen up while watching for it, 0 while it hasn't.
        std::atomic<ULONGLONG> postMatchSeenAt{0};

        // Game thread only. GFxObject.SetForceHidden keeps what the game asks of a piece's visibility and applies it again
        // when lifted, so the pieces come back exactly as the game wants them.
        struct HiddenScene {
            UGFxObject* scene = nullptr;
            int objectIndex = -1;
            bool hidden = false;
        };

        bool Alive(const UObject* object, int objectIndex) {
            auto& objects = UObject::GetGlobalObjects();
            const auto index = static_cast<std::size_t>(objectIndex);
            return object && objectIndex >= 0 && index < objects.Num() && objects.IsValidIndex(index) && objects.GetByIndex(index) == object;
        }

        std::string_view SceneName(const FName& key) {
            auto& names = FName::GetGlobalNames();
            if (key.Number != 0 || key.Index < 0 || static_cast<std::size_t>(key.Index) >= names.Num() || !names[key.Index]) return {};
            return names[key.Index]->GetAnsiName();
        }

        // The movie's bound scenes by widget name, and those of UIHud's subscenes by index. Fills at most capacity, none
        // when the map doesn't add up.
        int FindScenes(const UUIGameMoviePlayer* movie, std::span<const std::string_view> names, std::span<const int> hudSubscenes, UGFxObject** found, int capacity) {
            int count = 0;
            __try {
                const auto& scenes = movie->m_Scenes;
                const int entries = scenes.GetMaxIndex();
                const auto* elements = scenes.GetElements();
                const std::uint32_t* allocated = scenes.GetAllocationData();
                if (entries < 0 || entries > MostMapEntries || !elements || !allocated) return 0;
                for (int entry = 0; entry < entries && count < capacity; ++entry) {
                    if (!(allocated[entry >> 5] & (1u << (entry & 31)))) continue;
                    const auto& pair = elements[entry].Pair;
                    if (!pair.Value) continue;
                    const std::string_view name = SceneName(pair.Key);
                    if (std::find(names.begin(), names.end(), name) != names.end()) found[count++] = pair.Value;
                    if (hudSubscenes.empty() || name != "UIHud") continue;
                    const auto* root = static_cast<const UUIHud*>(pair.Value);
                    for (const int subscene : hudSubscenes)
                        if (root->m_mcSubscenes[subscene] && count < capacity) found[count++] = root->m_mcSubscenes[subscene];
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return 0;
            }
            return count;
        }

        // Scenes held hidden while Hold is called each frame, and shown again by Release.
        struct HeldScenes {
            std::vector<HiddenScene> scenes;
            const void* movie = nullptr;
            void Release() {
                for (const HiddenScene& each : scenes)
                    if (each.hidden && Alive(each.scene, each.objectIndex) && each.scene->m_bForceHidden) each.scene->SetForceHidden(false);
                scenes.clear();
                movie = nullptr;
            }

            void Hold(UUIGameMoviePlayer* from, std::span<const std::string_view> names, std::span<const int> hudSubscenes) {
                if (from != movie) {
                    Release();
                    movie = from;
                    std::array<UGFxObject*, MostScenes> found{};
                    const int count = FindScenes(from, names, hudSubscenes, found.data(), MostScenes);
                    for (int i = 0; i < count; ++i)
                        if (std::none_of(scenes.begin(), scenes.end(), [&](const HiddenScene& each) { return each.scene == found[i]; })) scenes.push_back({found[i], found[i]->ObjectInternalInteger});
                }
                for (HiddenScene& each : scenes) {
                    if (!Alive(each.scene, each.objectIndex) || each.scene->m_bForceHidden) continue;
                    // A piece shown by its movie alone hasn't asked to be visible, and lifting the hold would hide it.
                    if (!each.scene->m_bWantsVisible && each.scene->GetDisplayInfo().Visible) each.scene->SetVisible(true);
                    each.scene->SetForceHidden(true);
                    each.hidden = true;
                }
            }
        };

        HeldScenes watchedPlayerScenes, playScenes, postMatchScenes;
        bool PostMatchUp(const UUIGameMoviePlayer* movie) {
            UGFxObject* screen = nullptr;
            if (FindScenes(movie, PostMatchScreen, {}, &screen, 1) == 0 || !Alive(screen, screen->ObjectInternalInteger)) return false;
            return screen->m_bWantsVisible || screen->GetDisplayInfo().Visible;
        }

        // The outro's end held back, on the game thread: only the client's own move to the post-match screen waits, as
        // nothing in it reaches the server. Asked for each frame; the ask lapses when the asker stops.
        constexpr ULONGLONG HoldAskLapseMs = 500, HoldLongestMs = 30000;
        std::atomic<ULONGLONG> holdPostMatchAskedAt{0};
        AHUD* heldOutroHud = nullptr;
        int heldOutroHudIndex = -1;
        ULONGLONG outroHeldAt = 0;
        bool HoldAsked() {
            const ULONGLONG asked = holdPostMatchAskedAt.load(std::memory_order_relaxed);
            return asked && GetTickCount64() - asked < HoldAskLapseMs;
        }

        void MapOutroFinishedHook(AHUD* hud) {
            if (heldOutroHud) return;
            if (!hud || !HoldAsked()) {
                originalMapOutroFinished(hud);
                return;
            }
            heldOutroHud = hud;
            heldOutroHudIndex = hud->ObjectInternalInteger;
            outroHeldAt = GetTickCount64();
        }

        void LetOutroGoWhenDone() {
            if (!heldOutroHud) return;
            AHUD* const hud = heldOutroHud;
            // Another HUD is another map: that match's outro has nothing left to finish.
            const bool sameMatch = hud == GameContext::LocalHud && Alive(hud, heldOutroHudIndex);
            if (sameMatch && HoldAsked() && GetTickCount64() - outroHeldAt < HoldLongestMs) return;
            heldOutroHud = nullptr;
            if (sameMatch) originalMapOutroFinished(hud);
        }

        Hooks Install() {
            auto* base = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"Paladins.exe"));
            if (const Hooks matched = Matches(base); matched != Hooks::Installed) return matched;
            // The hooks stay for the process, so the module does too.
            HMODULE pinned = nullptr;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(&SceneCommandHook), &pinned)) return Hooks::Failed;
            originalSceneCommand = reinterpret_cast<SceneCommandFn>(base + SceneCommandEntry.rva);
            originalViewFamily = reinterpret_cast<ViewFamilyFn>(base + ViewFamilyEntry.rva);
            originalHideWorldOverlay = reinterpret_cast<HideWorldOverlayFn>(base + HideWorldOverlayEntry.rva);
            threadedRendering = reinterpret_cast<const int*>(base + ThreadedRenderingFlag);
            // Every thread: the rendering thread runs the scene command and the game thread asks about the world overlay.
            DetourTransaction transaction("match ledger killcam layer", DetourTransaction::Threads::All);
            transaction.Attach(&originalSceneCommand, &SceneCommandHook, "FDrawSceneCommand");
            transaction.Attach(&originalViewFamily, &ViewFamilyHook, "BeginRenderingViewFamily");
            transaction.Attach(&originalHideWorldOverlay, &HideWorldOverlayHook, "ShouldHideUIWorldOverlay");
            return transaction.Commit() ? Hooks::Installed : Hooks::Failed;
        }

        Hooks InstallOutroHold() {
            auto* base = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"Paladins.exe"));
            if (const Hooks matched = MatchesOutro(base); matched != Hooks::Installed) return matched;
            HMODULE pinned = nullptr;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(&MapOutroFinishedHook), &pinned)) return Hooks::Failed;
            originalMapOutroFinished = reinterpret_cast<MapOutroFinishedFn>(base + MapOutroFinishedEntry.rva);
            DetourTransaction transaction("match ledger post-match hold", DetourTransaction::Threads::All);
            transaction.Attach(&originalMapOutroFinished, &MapOutroFinishedHook, "MapOutroFinished");
            return transaction.Commit() ? Hooks::Installed : Hooks::Failed;
        }

        Hooks InstallWorldSkip() {
            auto* base = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"Paladins.exe"));
            if (const Hooks matched = MatchesWorldSkip(base); matched != Hooks::Installed) return matched;
            HMODULE pinned = nullptr;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(&RenderHook), &pinned)) return Hooks::Failed;
            originalRender = reinterpret_cast<RenderFn>(base + RenderEntry.rva);
            DetourTransaction transaction("match ledger killcam world skip", DetourTransaction::Threads::All);
            transaction.Attach(&originalRender, &RenderHook, "FSceneRenderer::Render");
            return transaction.Commit() ? Hooks::Installed : Hooks::Failed;
        }
    } // namespace

    void OnPresent(const ProductPresentFrame& frame, bool wanted, bool worldSkipWanted) {
        Instance().BeginFrame(frame, wanted, worldSkipWanted);
    }

    void OnResize() {
        Instance().Release();
    }

    bool SystemCursorVisible() {
        CURSORINFO info{sizeof(info)};
        return GetCursorInfo(&info) && (info.flags & CURSOR_SHOWING) && info.hCursor;
    }

    void OnGameFrame() {
        // In a match the HUD is a TgGameHUD.
        auto* const hud = GameContext::isInGame.load(std::memory_order_acquire) ? static_cast<ATgClientHUD*>(GameContext::LocalHud) : nullptr;
        UUIGameMoviePlayer* const movie = hud ? hud->m_pMovie : nullptr;
        auto* const controller = GameContext::LocalController && GameContext::LocalController->IsA(ATgPlayerController::StaticClass()) ? static_cast<ATgPlayerController*>(GameContext::LocalController) : nullptr;
        auto* const viewport = GameContext::LocalPlayer ? GameContext::LocalPlayer->ViewportClient : nullptr;
        const bool cursorShown = !hud || hud->m_bShowCursor || (movie && movie->bCaptureInput) || (controller && controller->bEnableMouseCursor) || (viewport && viewport->bShowSystemMouseCursor) || SystemCursorVisible();
        gameCursorShown.store(cursorShown, std::memory_order_relaxed);
        LetOutroGoWhenDone();
        const bool pictureShown = movie && hideWorldOverlay.load(std::memory_order_relaxed);
        if (pictureShown) {
            watchedPlayerScenes.Hold(movie, WatchedPlayerScenes, WatchedPlayerSubscenes);
        } else {
            watchedPlayerScenes.Release();
        }
        if (pictureShown && hidePlayHud.load(std::memory_order_relaxed)) {
            playScenes.Hold(movie, PlayScenes, PlaySubscenes);
        } else {
            playScenes.Release();
        }
        if (!movie || !watchPostMatch.load(std::memory_order_relaxed)) {
            postMatchSeenAt.store(0, std::memory_order_relaxed);
        } else if (!postMatchSeenAt.load(std::memory_order_relaxed) && PostMatchUp(movie)) {
            postMatchSeenAt.store(GetTickCount64(), std::memory_order_relaxed);
        }
        if (movie && hidePostMatch.load(std::memory_order_relaxed)) {
            postMatchScenes.Hold(movie, PostMatchScenes, {});
        } else {
            postMatchScenes.Release();
        }
    }

    bool GameCursorShown() {
        return gameCursorShown.load(std::memory_order_relaxed);
    }

    void WatchPostMatch(bool watch) {
        watchPostMatch.store(watch, std::memory_order_relaxed);
    }

    bool PostMatchUpFor(double seconds) {
        const ULONGLONG seenAt = postMatchSeenAt.load(std::memory_order_relaxed);
        return seenAt && static_cast<double>(GetTickCount64() - seenAt) >= seconds * 1000;
    }

    void HidePostMatch(bool hide) {
        hidePostMatch.store(hide, std::memory_order_relaxed);
    }

    void HidePlayHud(bool hide) {
        hidePlayHud.store(hide, std::memory_order_relaxed);
    }

    bool CanHoldPostMatch() {
        return outroHook.load(std::memory_order_relaxed) == Hooks::Installed;
    }

    void HoldPostMatch(bool hold) {
        holdPostMatchAskedAt.store(hold ? GetTickCount64() : 0, std::memory_order_relaxed);
    }

    bool Available() {
        return Instance().Available();
    }

    ImVec2 TargetSize() {
        return Instance().TargetSize();
    }

    void Show(ImTextureID picture, float presence, const ImDrawList* over, ImVec2 display, bool coversWorld) {
        Instance().Show(picture, presence, over, display, coversWorld);
    }

    void Hide() {
        Instance().Hide();
    }

    bool Showing() {
        return Instance().Showing();
    }
} // namespace MatchLedger::KillcamLayer
