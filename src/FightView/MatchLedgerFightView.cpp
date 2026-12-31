#include "FightView/MatchLedgerFightViewInternal.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numeric>

#include "FightView/MatchLedgerFrustum.h"
#include "Product/MatchLedgerRuntime.h"
#include "Support/MatchLedgerStageProbe.h"
#include "src/Platform/Ticks.h"
#include "src/Runtime/ProductExtension.h"
#ifndef _WIN32
#include "src/Web/D3D11/D3D11Web.h"
#endif

namespace MatchLedger::FightView {
    namespace Detail {
        namespace {
            MapLook::Limits MapLimits(const Quality::Settings& quality) {
                return {quality.Textures(quality.mapLayerTextureSize), quality.Textures(quality.mapLightMapSize), quality.Textures(quality.mapCubeFaceSize), quality.detailMode, quality.detailLevels, quality.fog, quality.materialQuality, quality.dynamicDecals};
            }

            ChampionAssets::Limits ChampionLimits(const Quality::Settings& quality) {
                return {quality.characterLod, quality.Textures(quality.characterTextureSize), quality.Textures(quality.handsTextureSize), quality.Textures(quality.overlayTextureSize), quality.materialQuality, !quality.shSecondaryLighting};
            }

            Effects::Limits EffectLimits(const Quality::Settings& quality) {
                return {quality.Textures(quality.effectTextureSize), quality.particleLodBias, quality.dynamicDecals || quality.dropShadows, quality.materialQuality};
            }

            struct StageCost {
                float seconds, byClock;
            };

            constexpr float TotalSeconds(std::span<const StageCost> stages) {
                float total = 0;
                for (const StageCost& stage : stages)
                    total += stage.seconds;
                return total;
            }

            constexpr StageCost PlainStages[MapScene::StageCount] = {{0.20f, 1}, {1.63f, 0.85f}, {0.215f, 0.45f}};
            constexpr float PlainUploadSeconds = 0.055f;
            constexpr float PlainSeconds = TotalSeconds(PlainStages) + PlainUploadSeconds;
            // The look starts at once beside the tool. The tool's first answer includes starting it and a second of
            // its own first reading, whichever call comes first.
            constexpr StageCost LookStages[MapLook::StageCount] = {{0.02f, 1}, {1.2f, 1}, {0.018f, 1}, {0.001f, 1}, {0.014f, 1}, {0.162f, 0}, {0.017f, 1}, {0.028f, 1}, {0.079f, 0}, {0.055f, 0}, {0.002f, 1}};
            constexpr float LookUploadSeconds = 0.16f, LookWarmSeconds = 0.095f;
            constexpr float LookSeconds = TotalSeconds(LookStages) + LookUploadSeconds + LookWarmSeconds;
            // Each champion asked for, one after another with the tool's other reads between them: the mean over ten in a real match.
            constexpr float ChampionSeconds = 0.4f;
            // What is read for the champions after their models, as first-person models, weapons, effects, HUD icons, mounts and
            // emotes: about three times the map and champions in a ten-player match read from the tool's kept answers.
            constexpr float RestSeconds = 18;

            constexpr const char* ReadingTheMap = "Reading the map";
            constexpr const char* BuildingTheMap = "Building the map";
            constexpr const char* PreparingThePicture = "Preparing the picture";
            constexpr const char* LoadingChampions = "Loading champions";
            const char* PlainStageName(int stage) {
                return stage == MapScene::Exporting ? ReadingTheMap : stage == MapScene::Baking ? BuildingTheMap : Starting;
            }

            // Stage 1 is the tool's answer, and the rest is read from the packages here.
            const char* LookStageName(int stage) {
                return stage <= 0 ? Starting : stage == 1 ? ReadingTheMap : BuildingTheMap;
            }

            // Steady for as long as this usually takes and then ever slower, so it never quite gets there.
            float ShareByClock(float seconds, float usualSeconds) {
                constexpr float Steady = 0.8f, Limit = 0.95f;
                const float usuals = seconds / usualSeconds;
                return usuals < 1 ? Steady * usuals : Limit - (Limit - Steady) * std::exp(1 - usuals);
            }

            float SecondsDone(const GameFiles::LoadProgress& progress, std::span<const StageCost> stages) {
                const auto stage = static_cast<std::size_t>(progress.stage.load());
                const float done = TotalSeconds(stages.first((std::min)(stage, stages.size())));
                if (stage >= stages.size() || stages[stage].seconds <= 0) return done;
                const StageCost& cost = stages[stage];
                float share = progress.within.load();
                if (cost.byClock > 0) {
                    using Clock = GameFiles::LoadProgress::Clock;
                    const float seconds = std::chrono::duration<float>(Clock::now() - Clock::time_point(Clock::duration(progress.stageStart.load()))).count();
                    share = (std::max)(share, cost.byClock * ShareByClock(seconds, cost.seconds * cost.byClock));
                }
                return done + cost.seconds * share;
            }

            D3D11_TEXTURE2D_DESC TargetDescription(const Targets& made, DXGI_FORMAT format, UINT samples, UINT bindFlags) {
                D3D11_TEXTURE2D_DESC description{};
                description.Width = static_cast<UINT>(made.width);
                description.Height = static_cast<UINT>(made.height);
                description.MipLevels = 1;
                description.ArraySize = 1;
                description.Format = format;
                description.SampleDesc.Count = samples;
                description.BindFlags = bindFlags;
                return description;
            }

            // The picture read back as light, which the effects copy to blend in a range past white, and the finish reads.
            bool MakePictureView(ID3D11Device* device, UINT samples, ID3D11Texture2D* color, Targets& made) {
                D3D11_SHADER_RESOURCE_VIEW_DESC view{};
                view.Format = LightFormat(made.pastWhite);
                view.ViewDimension = samples > 1 ? D3D11_SRV_DIMENSION_TEXTURE2DMS : D3D11_SRV_DIMENSION_TEXTURE2D;
                view.Texture2D.MipLevels = 1;
                return SUCCEEDED(device->CreateShaderResourceView(color, &view, &made.pictureView));
            }

            // The same depth for the shadows' pass, which reads it as an image while the stencil still decides, and the stencil
            // as an image for the outlines. Null where that can't be done, and then no shadows or outlines are drawn.
            void MakeReadOnlyDepth(ID3D11Device* device, UINT samples, ID3D11Texture2D* depth, Targets& made) {
                if (device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) return;
                D3D11_DEPTH_STENCIL_VIEW_DESC view{};
                view.Format = DepthFormat;
                view.ViewDimension = samples > 1 ? D3D11_DSV_DIMENSION_TEXTURE2DMS : D3D11_DSV_DIMENSION_TEXTURE2D;
                view.Flags = D3D11_DSV_READ_ONLY_DEPTH | D3D11_DSV_READ_ONLY_STENCIL;
                device->CreateDepthStencilView(depth, &view, &made.depthReadOnlyView);
                D3D11_SHADER_RESOURCE_VIEW_DESC stencil{};
                stencil.Format = DXGI_FORMAT_X24_TYPELESS_G8_UINT;
                stencil.ViewDimension = samples > 1 ? D3D11_SRV_DIMENSION_TEXTURE2DMS : D3D11_SRV_DIMENSION_TEXTURE2D;
                stencil.Texture2D.MipLevels = 1;
                device->CreateShaderResourceView(depth, &stencil, &made.stencilReadView);
            }

            // The picture that shows, and the one everything draws into, with one view that encodes on the way in and one that
            // doesn't, or one for all where it holds light past white, and a depth that can be read back.
            bool MakePictures(ID3D11Device* device, UINT samples, Targets& made) {
                auto description = TargetDescription(made, DXGI_FORMAT_R8G8B8A8_UNORM, 1, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
                if (FAILED(device->CreateTexture2D(&description, nullptr, &made.shown)) || FAILED(device->CreateShaderResourceView(made.shown.Get(), nullptr, &made.shownView)) || FAILED(device->CreateRenderTargetView(made.shown.Get(), nullptr, &made.shownTarget))) return false;
                description.Format = made.pastWhite ? LightFormat(true) : DXGI_FORMAT_R8G8B8A8_TYPELESS;
                description.SampleDesc.Count = samples;
                if (FAILED(device->CreateTexture2D(&description, nullptr, &made.multisampled))) return false;
                const auto makeTarget = [&](DXGI_FORMAT format, ComPtr<ID3D11RenderTargetView>& target) {
                    D3D11_RENDER_TARGET_VIEW_DESC view{};
                    view.Format = format;
                    view.ViewDimension = samples > 1 ? D3D11_RTV_DIMENSION_TEXTURE2DMS : D3D11_RTV_DIMENSION_TEXTURE2D;
                    return SUCCEEDED(device->CreateRenderTargetView(made.multisampled.Get(), &view, &target));
                };

                if (!makeTarget(LightFormat(made.pastWhite), made.linearTarget) || !MakePictureView(device, samples, made.multisampled.Get(), made)) return false;
                if (made.pastWhite)
                    made.drawTarget = made.floatCopyTarget = made.linearTarget;
                else if (!makeTarget(DXGI_FORMAT_R8G8B8A8_UNORM, made.drawTarget))
                    return false;
                description.Format = DXGI_FORMAT_R24G8_TYPELESS;
                description.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
                ComPtr<ID3D11Texture2D> depth;
                if (FAILED(device->CreateTexture2D(&description, nullptr, &depth))) return false;
                D3D11_DEPTH_STENCIL_VIEW_DESC depthTarget{};
                depthTarget.Format = DepthFormat;
                depthTarget.ViewDimension = samples > 1 ? D3D11_DSV_DIMENSION_TEXTURE2DMS : D3D11_DSV_DIMENSION_TEXTURE2D;
                D3D11_SHADER_RESOURCE_VIEW_DESC depthRead{};
                depthRead.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
                depthRead.ViewDimension = samples > 1 ? D3D11_SRV_DIMENSION_TEXTURE2DMS : D3D11_SRV_DIMENSION_TEXTURE2D;
                depthRead.Texture2D.MipLevels = 1;
                if (FAILED(device->CreateDepthStencilView(depth.Get(), &depthTarget, &made.depthView)) || FAILED(device->CreateShaderResourceView(depth.Get(), &depthRead, &made.depthReadView))) return false;
                MakeReadOnlyDepth(device, samples, depth.Get(), made);
                return true;
            }

            // The single-sample copy of the picture that is finished and seen through, and what the effects blend in and read: a
            // float copy of the picture with its samples, as the game's go past white, and its depth in one sample for soft
            // particles. Those two are left out where the GPU won't take them, and so is what draws with them.
            bool MakeCopies(ID3D11Device* device, UINT samples, Targets& made) {
                const auto description = TargetDescription(made, made.pastWhite ? LightFormat(true) : DXGI_FORMAT_R8G8B8A8_TYPELESS, 1, D3D11_BIND_SHADER_RESOURCE);
                D3D11_SHADER_RESOURCE_VIEW_DESC view{};
                view.Format = made.pastWhite ? LightFormat(true) : DXGI_FORMAT_R8G8B8A8_UNORM;
                view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                view.Texture2D.MipLevels = 1;
                D3D11_SHADER_RESOURCE_VIEW_DESC linearView = view;
                linearView.Format = LightFormat(made.pastWhite);
                if (FAILED(device->CreateTexture2D(&description, nullptr, &made.behind)) || FAILED(device->CreateShaderResourceView(made.behind.Get(), &view, &made.behindView)) || FAILED(device->CreateShaderResourceView(made.behind.Get(), &linearView, &made.behindLinearView))) return false;
                const auto targetAndView = [device](const D3D11_TEXTURE2D_DESC& texture, ComPtr<ID3D11RenderTargetView>& target, ComPtr<ID3D11ShaderResourceView>& read) {
                    ComPtr<ID3D11Texture2D> made;
                    if (SUCCEEDED(device->CreateTexture2D(&texture, nullptr, &made)) && SUCCEEDED(device->CreateRenderTargetView(made.Get(), nullptr, &target)) && SUCCEEDED(device->CreateShaderResourceView(made.Get(), nullptr, &read))) return;
                    target.Reset();
                    read.Reset();
                };

                if (!made.pastWhite) targetAndView(TargetDescription(made, DXGI_FORMAT_R16G16B16A16_FLOAT, samples, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE), made.floatCopyTarget, made.floatCopyView);
                targetAndView(TargetDescription(made, DXGI_FORMAT_R32_FLOAT, 1, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE), made.frameDepthTarget, made.frameDepthView);
                return true;
            }

            // Any thread, where the device allows it.
            Targets MakeTargets(ID3D11Device* device, int width, int height, UINT samples, bool pastWhite) {
                Targets made;
                made.width = width;
                made.height = height;
                made.samples = samples;
                made.pastWhite = pastWhite;
                if (!MakePictures(device, samples, made) || !MakeCopies(device, samples, made)) return {};
                made.whole = true;
                return made;
            }

            EffectsGpu::View EffectsView(const EyeFrame& eye, float aspect, double clock) {
                EffectsGpu::View view{{eye.eye.x, eye.eye.y, eye.eye.z}, {eye.right.x, eye.right.y, eye.right.z}, {eye.up.x, eye.up.y, eye.up.z}};
                std::memcpy(view.worldToClip, WorldToClip(eye, aspect).m, sizeof(view.worldToClip));
                view.nearPlane = eye.nearPlane;
                view.farPlane = eye.farPlane;
                view.seconds = static_cast<float>(clock);
                return view;
            }

            MapLookGpu::View LookView(const Camera& camera, float aspect) {
                const EyeFrame frame = FrameOf(camera, LookFarPlane);
                const auto toArray = [](Float3 v) { return std::array<float, 3>{v.x, v.y, v.z}; };
                MapLookGpu::View view;
                std::memcpy(view.worldToClip, WorldToClip(frame, aspect).m, sizeof(view.worldToClip));
                view.eye = toArray(frame.eye);
                view.rayForward = toArray(frame.back * -1);
                view.rayRight = toArray(frame.right * (1 / frame.scale));
                view.rayUp = toArray(frame.up * (1 / (frame.scale * aspect)));
                view.nearPlane = frame.nearPlane;
                view.farPlane = frame.farPlane;
                return view;
            }

            // Targets a worker makes, for the size and map asked for.

        } // namespace

        Frame Renderer::Draw(const std::string& map, double clock, const Camera& camera, std::span<const Actor> actors, std::span<const ShotShape> shots, std::span<const Piece> pieces, std::span<const Bubble> bubbles, std::span<const Effects::Placement> effects, ImVec2 size, ImU32 background, const Hands* hands, std::span<const Sight> sights, std::span<const PointLight> lights,
                             std::span<const PointState> points, std::span<const MoverState> movers) {
            Frame frame;
            lastUsed_ = lastDrawn_ = Platform::TickMs();
            screenHeight_ = ImGui::GetIO().DisplaySize.y;
            FightProbe::viewLoading = true;
            ReadSights();
            if (!EnsureDevice()) {
                if (shadersWaiting_) return frame;
                frame.status = Status::Failed;
                frame.error = "This view could not start.";
                return frame;
            }

            ApplyQuality();
            const StageProbe::Scope stages(context_.Get(), "prepare-map");
            const bool hasPicture = PrepareMap(map, frame);
            UpdateLoadingBar(frame);
            if (!hasPicture) return frame;
            StageProbe::Mark(context_.Get(), "light-targets");
            ReadLight();
            const int width = ScaledSize(static_cast<int>(size.x)), height = ScaledSize(static_cast<int>(size.y));
            if (width <= 0 || height <= 0) return frame;
            // While a new size is made, the last picture stays up, unless all there is is a rehearsal.
            const bool sized = EnsureTargets(width, height);
            if (!sized && (!shownView_ || rehearsalInTarget_)) return frame;
            StageProbe::Mark(context_.Get(), "compare");
            const bool effectsKept = std::ranges::equal(effects, lastEffects_);
            // Those of a simulation started ahead are kept already, and no picture shows them yet.
            const bool effectsChanged = !effectsKept || simulation_ || EffectsArrived(effects);
            const bool shotsChanged = effectsChanged || !std::equal(shots.begin(), shots.end(), lastShots_.begin(), lastShots_.end());
            const bool handsChanged = hands ? !lastHands_ || !(*lastHands_ == *hands) : lastHands_.has_value();
            const bool sightsChanged = !std::equal(sights.begin(), sights.end(), lastSights_.begin(), lastSights_.end());
            const bool piecesChanged = !std::equal(pieces.begin(), pieces.end(), lastPieces_.begin(), lastPieces_.end()) || !std::equal(bubbles.begin(), bubbles.end(), lastBubbles_.begin(), lastBubbles_.end());
            const bool lightsChanged = !std::equal(lights.begin(), lights.end(), lastLights_.begin(), lastLights_.end());
            const bool pointsChanged = !std::equal(points.begin(), points.end(), lastPoints_.begin(), lastPoints_.end()) || !std::equal(movers.begin(), movers.end(), lastMovers_.begin(), lastMovers_.end());
            const bool inputsChanged = clock != clock_ || !(camera == lastCamera_) || background != lastBackground_ || shotsChanged || handsChanged || sightsChanged || piecesChanged || lightsChanged || pointsChanged || !std::equal(actors.begin(), actors.end(), lastActors_.begin(), lastActors_.end());
            StageProbe::Mark(context_.Get(), "uploads");
            if (inputsChanged || modelsPending_) UploadModels(actors, hands);
            if (inputsChanged || projectilesPending_) UploadProjectiles(shots);
            if (piecesChanged) UploadPieces(pieces);
            // An effect left out for want of its objects comes in once they are made.
            if (effects_ && effects_->MakeWaiting(UploadBudget(EffectUploadBudget))) dirty_ = true;
            if (decals_.Arrived()) dirty_ = true;
#ifndef _WIN32
            // In the browser a draw is left out until its pipeline is made; a still picture is drawn again once it can be.
            if (const std::uint64_t owed = D3D11Web::DrawsOwed(context_.Get()); owed != drawsOwed_) {
                drawsOwed_ = owed;
                dirty_ = true;
            }
#endif
            const bool changed = dirty_ || rehearsalInTarget_ || inputsChanged || (sightsOwed_ && sightRounds_.size() < MostSightRounds);
            if (changed) ++FightProbe::Current().counts.wanted;
            if (changed && sized) {
                StageProbe::Mark(context_.Get(), "keep-inputs");
                clock_ = clock;
                lastCamera_ = camera;
                lastBackground_ = background;
                lastActors_.assign(actors.begin(), actors.end());
                lastShots_.assign(shots.begin(), shots.end());
                if (!effectsKept) KeepEffects(effects);
                lastHands_ = hands ? std::optional<Hands>(*hands) : std::nullopt;
                lastSights_.assign(sights.begin(), sights.end());
                lastPieces_.assign(pieces.begin(), pieces.end());
                lastBubbles_.assign(bubbles.begin(), bubbles.end());
                lastLights_.assign(lights.begin(), lights.end());
                lastPoints_.assign(points.begin(), points.end());
                lastMovers_.assign(movers.begin(), movers.end());
                Render(camera, actors, shots, pieces, bubbles, lastEffects_, hands, width, height, background, sights, lights, points, movers);
                dirty_ = rehearsalInTarget_ = false;
            }

            FightProbe::viewLoading = false;
            FightProbe::viewReady = true;
            frame.status = Status::Ready;
            frame.texture = D3D11Util::TextureIdOf(FinishedView());
            if (modelsShown_ && lastCamera_.modelsApart) frame.models = D3D11Util::TextureIdOf(modelsView_.Get());
            readiedAllThere_ = false;
            return frame;
        }

        void Renderer::KeepReady(Readied wanted) {
            if (wanted == readied_) return;
            readied_ = std::move(wanted);
            readiedAsked_ = readiedAllThere_ = false;
            lastUsed_ = Platform::TickMs();
        }

        std::optional<bool> Renderer::CanBeSeen(int player) const {
            if (!seenPlayers_) return std::nullopt;
            return std::find(seenPlayers_->begin(), seenPlayers_->end(), player) != seenPlayers_->end();
        }

        void Renderer::ForgetSights() {
            for (auto& round : sightRounds_)
                for (auto& asked : round)
                    spareSightQueries_.push_back(std::move(asked.query));
            sightRounds_.clear();
            seenPlayers_.reset();
        }

        void Renderer::OnPresent() {
            const auto now = std::chrono::steady_clock::now();
            const auto frame = now - lastPresent_;
            // A frame after a pause, or the first, says nothing about the frame rate.
            if (lastPresent_.time_since_epoch().count() && frame < std::chrono::milliseconds(100)) frameTime_ = frameTime_.count() ? (frameTime_ * 7 + frame) / 8 : frame;
            lastPresent_ = now;
            if (context_) fightProbeGpu_.Poll(context_.Get());
            ReadSights();
            ReleaseSomeObjects();
            if (ready_) ApplyQuality();
            MakeReadiedReady();
            if (requestedMap_.empty() || !readied_.map.empty() || Platform::TickMs() - lastUsed_ < IdleReleaseMs) return;
            ReleaseMap();
            ReleaseMatch();
            MapScene::Release();
            MapLight::Release();
            ShotFlight::Release();
            MapEffects::Release();
        }

        void Renderer::ReleaseMatch() {
            ReleaseModels();
            ChampionAssets::Release();
            Effects::Release();
            readiedAllThere_ = false;
            ForgetOwnBindings();
        }

        const std::string& Renderer::LookProblem() const {
            return lookProblem_;
        }

        void Renderer::MakeReadiedReady() {
            if (readied_.map.empty() || readiedAllThere_) return;
            // The view holds one map and one size of targets, and a view that is drawn loads what it shows itself. Readying
            // beside it would cancel both loads every frame where the maps differ, and where the sizes do, as the Replay
            // page's panel and a match loaded ahead, each would drop the targets the other is having made for good.
            if (Platform::TickMs() - lastDrawn_ < DrawnLatelyMs || !EnsureDevice()) return;
            ApplyQuality();
            const StageProbe::Scope stages(context_.Get(), "readied");
            Frame frame;
            const bool hasPicture = PrepareMap(readied_.map, frame);
            if (frame.status == Status::Failed) {
                readiedAllThere_ = true;
                return;
            }

            // Behind the map, while the tool is still open: it takes longest to start.
            if (!readiedAsked_) {
                readiedAsked_ = true;
                ChampionAssets::Request(readied_.models);
                for (const auto& look : readied_.hands)
                    ChampionAssets::RequestHands(look, GameFiles::Priority::FirstPerson);
            }

            StageProbe::Mark(context_.Get(), "readied-targets");
            if (hasPicture) ReadLight();
            const int width = ScaledSize(readied_.width), height = ScaledSize(readied_.height);
            if (!hasPicture || width <= 0 || height <= 0 || !EnsureTargets(width, height)) return;
            StageProbe::Mark(context_.Get(), "readied-models");
            if (!UploadReadied() || !RehearseReadied()) return;
            readiedAllThere_ = true;
        }

        bool Renderer::UploadReadied() {
            const auto started = std::chrono::steady_clock::now();
            bool allRead = true, allUp = true;
            // Every one, so that the workers have all of them at once.
            const auto upload = [&](const std::shared_ptr<const ChampionModel::Body>& body) { allUp = (!body || UploadBody(body, started)) && allUp; };
            for (const auto& look : readied_.models) {
                const auto loaded = ChampionAssets::Read(look);
                allRead = allRead && loaded.status != ChampionAssets::Status::Loading;
                if (!loaded.model) continue;
                upload(loaded.model->body);
                upload(loaded.model->weapon);
                if (loaded.model->ultimateForm) upload(loaded.model->ultimateForm->body);
            }
            for (const auto& look : readied_.hands) {
                const auto loaded = ChampionAssets::ReadHands(look);
                allRead = allRead && loaded.status != ChampionAssets::Status::Loading;
                if (!loaded.hands) continue;
                upload(loaded.hands->arms);
                upload(loaded.hands->weapon);
            }
            return allRead && allUp;
        }

        bool Renderer::RehearseReadied() {
            if (dirty_) rehearsed_ = 0;
            if (rehearsed_ >= (std::max)(readied_.hands.size(), std::size_t{1})) return true;
            constexpr double Apart = 200;
            ChampionModel::Pose firstClip;
            firstClip.Add({0, 0.0f});
            std::vector<Actor> actors(readied_.models.size() + 1);
            for (std::size_t i = 0; i < readied_.models.size(); ++i) {
                actors[i].look = readied_.models[i];
                actors[i].pose = firstClip;
                actors[i].outline = Outline{1, 1, 1};
                actors[i].where.x = Apart * static_cast<double>(i + 1);
            }

            std::optional<Hands> hands;
            if (rehearsed_ < readied_.hands.size()) hands = Hands{readied_.hands[rehearsed_], firstClip};
            const Piece piece{nullptr, nullptr, {Apart, 0, 0}};
            const Bubble bubble{{Apart, 0, 0}, Apart, IM_COL32_WHITE};
            Render(ThroughEyes({}, 0, 0), actors, {}, {&piece, 1}, {&bubble, 1}, {}, hands ? &*hands : nullptr, width_, height_, 0);
            ++rehearsed_;
            dirty_ = false;
            rehearsalInTarget_ = true;
            return false;
        }

        bool Renderer::PrepareMap(const std::string& map, Frame& frame) {
            if (requestedMap_ != map) {
                ReleaseMap();
                requestedMap_ = map;
            }

            MapLight::Request(map);
            if (lookProblem_.empty() && !lookReady_) PrepareLook(map);
            const bool wantLook = lookProblem_.empty();
            std::string plainError;
            if (!wantLook && uploadedMap_ != map) {
                MapScene::Request(map);
                auto loaded = MapScene::Read();
                plainError = std::move(loaded.error);
                plainFailed_ = !plainError.empty();
                if (loaded.scene && Upload(*loaded.scene)) {
                    uploadedMap_ = map;
                    ShotFlight::UseMap(map, loaded.scene);
                    MapScene::Release();
                    GameFiles::FreeInBackground(std::move(loaded.scene));
                } else if (loaded.scene) {
                    plainSecondsDone_ = TotalSeconds(PlainStages) + PlainUploadSeconds * PlainUploadShare(*loaded.scene);
                    plainStage_ = PreparingThePicture;
                } else if (loaded.progress) {
                    plainSecondsDone_ = SecondsDone(*loaded.progress, PlainStages);
                    plainStage_ = PlainStageName(loaded.progress->stage.load());
                }
            }
            if (wantLook && lookReady_) {
                if (plainStarted_) ForgetPlain();
                showingLook_ = true;
                return true;
            }
            if (uploadedMap_ == map) {
                if (!wantLook && lookStarted_) ForgetLook();
                showingLook_ = false;
                return true;
            }
            if (lookReady_) {
                showingLook_ = true;
                return true;
            }
            if (!plainError.empty() && !wantLook) {
                frame.status = Status::Failed;
                frame.error = std::move(plainError);
            }
            return false;
        }

        void Renderer::ReadLight() {
            const bool surfacesKnown = lookReady_ || uploadedMap_ == requestedMap_;
            auto world = surfacesKnown ? ShotFlight::WorldCollision() : nullptr;
            auto read = MapLight::Read(world);
            if (read.field == light_) return;
            // The field without its shadows, and what was looked up in it, are tens of megabytes to let go of.
            GameFiles::FreeInBackground(std::move(light_));
            GameFiles::FreeInBackground(std::make_shared<decltype(sunsSeen_)>(std::move(sunsSeen_)));
            GameFiles::FreeInBackground(std::make_shared<decltype(litPlaces_)>(std::move(litPlaces_)));
            light_ = std::move(read.field);
            lightWorld_ = light_ && !light_->WantsShadows() ? std::move(world) : nullptr;
            sunsSeen_.clear();
            litPlaces_.clear();
            lookLit_ = false;
            solidAhead_.reset();
            simulation_.reset();
            dirty_ = true;
        }

        void Renderer::PrepareLook(const std::string& map) {
            if (device_->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) {
                lookProblem_ = "This graphics card can't show it.";
                return;
            }

            lookStarted_ = true;
            MapLook::Request(map, MapLimits(appliedQuality_));
            auto read = MapLook::Read();
            if (!read.error.empty()) {
                lookProblem_ = std::move(read.error);
                ForgetLook();
                return;
            }
            if (!read.scene) {
                if (read.progress) {
                    lookSecondsDone_ = SecondsDone(*read.progress, LookStages);
                    lookStage_ = LookStageName(read.progress->stage.load());
                }
                return;
            }

            lookStage_ = PreparingThePicture;
            FightProbe::Timed fightProbeUpload(FightProbe::Current().modelUpload);
            // Made whole on a worker where the device allows it: nothing here touches it until it is. Ahead of the bakes
            // waiting, as the picture waits on it.
            if (makeAside_ && !look_) {
                if (!madeLook_) {
                    madeLook_ = std::make_shared<MadeLook>();
                    GameFiles::RunAsideFirst([made = madeLook_, device = device_, context = context_, scene = read.scene, anisotropy = appliedQuality_.maxAnisotropy] {
                        auto look = std::make_unique<MapLookGpu::Renderer>(device.Get(), context.Get(), anisotropy);
                        look->UploadWhole(*scene);
                        made->look = std::move(look);
                        made->done.store(true, std::memory_order_release);
                    });
                }
                if (!madeLook_->done.load(std::memory_order_acquire)) return;
                look_ = std::move(madeLook_->look);
                madeLook_.reset();
                if (look_->Failed()) {
                    lookProblem_ = "This graphics card can't show it.";
                    ForgetLook();
                    return;
                }
            }
            if (!look_) look_ = std::make_unique<MapLookGpu::Renderer>(device_.Get(), context_.Get(), appliedQuality_.maxAnisotropy);
            StageProbe::Mark(context_.Get(), "look-upload");
            if (look_->Upload(*read.scene, UploadBudget(LookUploadBudget))) {
                StageProbe::Mark(context_.Get(), "look-warm");
                ComPtr<ID3DDeviceContextState> saved;
                context_->SwapDeviceContextState(state_.Get(), &saved);
                const bool warmed = look_->WarmSomeShaders(UploadBudget(LookUploadBudget), LightFormat(WantsBloom()));
                context_->SwapDeviceContextState(saved.Get(), nullptr);
                lookSecondsDone_ = TotalSeconds(LookStages) + LookUploadSeconds + LookWarmSeconds * look_->WarmShare();
                if (!warmed) return;
                lookReady_ = true;
                lookLit_ = false;
                ShotFlight::UseMap(map, read.scene);
                MapEffects::UseMap(map, read.scene->emitters);
                if (appliedQuality_.dynamicDecals) decals_.UseMap(read.scene);
                MapLook::Release();
                GameFiles::FreeInBackground(std::move(read.scene));
            } else if (look_->Failed()) {
                lookProblem_ = "This graphics card can't show it.";
                ForgetLook();
            } else {
                lookSecondsDone_ = TotalSeconds(LookStages) + LookUploadSeconds * look_->UploadShare(*read.scene);
            }
        }

        float Renderer::PlainUploadShare(const MapScene::Scene& scene) const {
            constexpr float ImageShare = 0.7f;
            const std::size_t bytes = (scene.vertices.size() * sizeof(MapScene::Vertex)) + (scene.indices.size() * sizeof(std::uint32_t));
            const float images = scene.images.empty() ? 1 : static_cast<float>(views_.size()) / static_cast<float>(scene.images.size());
            const float buffers = bytes ? static_cast<float>(mapVerticesDone_ + mapIndicesDone_) / static_cast<float>(bytes) : 1;
            return ImageShare * images + (1 - ImageShare) * buffers;
        }

        void Renderer::UpdateLoadingBar(Frame& frame) {
            // Quiet for some frames, so what the last read revealed is asked for first: the preload asks again at once when
            // the tool has read all it was asked. Full for a share of the time the bar ran, so that one up for a moment
            // is gone as quickly.
            constexpr std::uint64_t LongestFullForMs = 250, FadeForMs = 150, QuietForMs = 100, FullShare = 8;
            const bool wantLook = lookProblem_.empty();
            const bool plainUp = uploadedMap_ == requestedMap_;
            frame.loading = barStage_;
            if (frame.status == Status::Failed || (plainFailed_ && !wantLook)) {
                barRunning_ = false;
                barFullAt_ = 0;
                return;
            }

            const bool mapUp = wantLook ? lookReady_ : plainUp;
            const auto champions = ChampionAssets::Count();
            const auto backlog = GameFiles::ToolBacklog();
            if (backlog.posted != barBacklog_.posted || backlog.finished != barBacklog_.finished) barBacklogMovedAt_ = lastUsed_;
            barBacklog_ = backlog;
            const bool toolDone = backlog.finished == backlog.posted && lastUsed_ - barBacklogMovedAt_ >= QuietForMs;
            if (mapUp && (!barRunning_ || (champions.done == champions.asked && !modelsPending_ && toolDone))) {
                if (barRunning_) {
                    barRunning_ = false;
                    barFullAt_ = wantLook == barWantsLook_ ? lastUsed_ : 0;
                    barFullForMs_ = (std::min)(LongestFullForMs, (lastUsed_ - barStartedAt_) / FullShare);
                }
                if (!barFullAt_) return;
                const std::uint64_t since = lastUsed_ - barFullAt_;
                if (since >= barFullForMs_ + FadeForMs) {
                    barFullAt_ = 0;
                    return;
                }
                frame.loaded = 1;
                frame.loadedOpacity = since <= barFullForMs_ ? 1 : 1 - static_cast<float>(since - barFullForMs_) / FadeForMs;
                return;
            }
            if (!barRunning_) {
                barRunning_ = true;
                barStartedAt_ = lastUsed_;
                barAt_ = 0;
                barFullAt_ = 0;
                barChampionsBefore_ = barChampionsDone_ = champions.done;
                barChampionDoneAt_ = std::chrono::steady_clock::now();
                barJobsBefore_ = backlog.finished;
            }

            barWantsLook_ = wantLook;
            const float plain = plainUp || plainFailed_ ? PlainSeconds : plainSecondsDone_;
            const float mapSeconds = wantLook ? LookSeconds : PlainSeconds;
            const float mapDone = mapUp ? mapSeconds : wantLook ? lookSecondsDone_ : plain;
            // A Release starts the counts over.
            barChampionsBefore_ = (std::min)(barChampionsBefore_, champions.done);
            const auto now = std::chrono::steady_clock::now();
            if (champions.done != barChampionsDone_) {
                barChampionsDone_ = champions.done;
                barChampionDoneAt_ = now;
            }

            const auto toRead = static_cast<float>(champions.asked - barChampionsBefore_), read = static_cast<float>(champions.done - barChampionsBefore_);
            float championsDone = read * ChampionSeconds;
            if (read < toRead) championsDone += ChampionSeconds * ShareByClock(std::chrono::duration<float>(now - barChampionDoneAt_).count(), ChampionSeconds);
            // Of every read asked for since the run started, the map's and champions' among them.
            const std::uint64_t jobs = backlog.posted - (std::min)(barJobsBefore_, backlog.posted);
            const float restDone = jobs ? RestSeconds * static_cast<float>(backlog.finished - (std::min)(barJobsBefore_, backlog.finished)) / static_cast<float>(jobs) : 0;
            const float share = (mapDone + championsDone + restDone) / (mapSeconds + toRead * ChampionSeconds + RestSeconds);
            constexpr float ShortOfFull = 0.99f;
            barAt_ = (std::max)(barAt_, (std::min)(share, ShortOfFull));
            // Between two of the tool's reads it says what it said last, and what it reads, whose kinds take turns
            // quickly, shows long enough to be read.
            constexpr std::uint64_t HoldReadingForMs = 700;
            const char* stage = barStage_;
            if (!mapUp)
                stage = wantLook ? lookStage_ : plainStage_;
            else if (champions.done != champions.asked || modelsPending_)
                stage = LoadingChampions;
            else if (backlog.reading && lastUsed_ - barStageSince_ >= HoldReadingForMs)
                stage = backlog.reading;
            if (stage != barStage_) {
                barStage_ = stage;
                barStageSince_ = lastUsed_;
            }

            frame.loaded = barAt_;
            frame.loadedOpacity = 1;
            frame.loading = barStage_;
        }

        void Renderer::ForgetPlain() {
            plainStarted_ = false;
            plainStage_ = Starting;
            uploadedMap_.clear();
            for (auto& view : views_)
                retiring_.emplace_back(std::move(view));
            views_.clear();
            cutouts_.clear();
            batches_.clear();
            retiring_.emplace_back(std::move(mapVertices_));
            retiring_.emplace_back(std::move(mapIndices_));
            mapVerticesDone_ = mapIndicesDone_ = 0;
            MapScene::Release();
            ForgetOwnBindings();
            dirty_ = true;
        }

        void Renderer::ForgetLook() {
            madeLook_.reset();
            lookStarted_ = lookReady_ = showingLook_ = false;
            lookStage_ = Starting;
            if (look_) look_->HandOverObjects(retiring_);
            look_.reset();
            solidAhead_.reset();
            decals_.Forget();
            MapLook::Release();
            ForgetOwnBindings();
            dirty_ = true;
        }

        void Renderer::ReleaseSomeObjects() {
            if (makeAside_ && !retiring_.empty()) {
                GameFiles::FreeInBackground(std::make_shared<std::vector<ComPtr<IUnknown>>>(std::move(retiring_)));
                retiring_.clear();
                return;
            }

            const auto until = std::chrono::steady_clock::now() + UploadBudget(RetireBudget);
            while (!retiring_.empty() && std::chrono::steady_clock::now() < until)
                retiring_.pop_back();
        }

        std::chrono::steady_clock::duration Renderer::UploadBudget(std::chrono::steady_clock::duration most) const {
            constexpr auto Least = std::chrono::microseconds(250);
            constexpr int FramesShare = 8;
            if (!frameTime_.count()) return most;
            return std::clamp<std::chrono::steady_clock::duration>(frameTime_ / FramesShare, Least, (std::max<std::chrono::steady_clock::duration>)(most, Least));
        }

        void Renderer::ForgetOwnBindings() {
            if (!context_) return;
            ComPtr<ID3DDeviceContextState> saved;
            context_->SwapDeviceContextState(state_.Get(), &saved);
            context_->ClearState();
            context_->SwapDeviceContextState(saved.Get(), nullptr);
        }

        bool Renderer::EnsureDevice() {
            shadersWaiting_ = false;
            const auto graphics = ProductExtension::GraphicsDevice();
            if (graphics.renderer != ProductRenderer::D3D11 || !graphics.device) return false;
            if (device_.Get() != graphics.device) {
                ReleaseMap();
                MapScene::Release();
                ChampionAssets::Release();
                Readied readied = std::move(readied_);
                *this = Renderer();
                readied_ = std::move(readied);
                lastUsed_ = Platform::TickMs();
                device_ = static_cast<ID3D11Device*>(graphics.device);
            }
            if (deviceObjectsTried_) return ready_;
            const auto& compiled = ShadersCompiledAway();
            shadersWaiting_ = compiled.wait_for(std::chrono::seconds(0)) != std::future_status::ready;
            if (shadersWaiting_) {
                // Loads don't wait for the shaders.
                LimitLoads(Quality::Effective());
                return false;
            }
            deviceObjectsTried_ = true;
            ready_ = SUCCEEDED(CreateDeviceObjects(compiled.get()));
            return ready_;
        }

        HRESULT Renderer::CreateDeviceObjects(const CompiledShaders& compiled) {
            if (FAILED(compiled.result)) return compiled.result;
            ComPtr<ID3D11Device1> device1;
            ComPtr<ID3D11DeviceContext> immediate;
            HRESULT hr = device_.As(&device1);
            if (FAILED(hr)) return hr;
            device_->GetImmediateContext(&immediate);
            if (FAILED(hr = immediate.As(&context_))) return hr;
            const auto feature = device_->GetFeatureLevel();
            const UINT flags = (device_->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED) ? D3D11_1_CREATE_DEVICE_CONTEXT_STATE_SINGLETHREADED : 0;
            if (FAILED(hr = device1->CreateDeviceContextState(flags, &feature, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), nullptr, &state_))) return hr;
            // Without both, the runtime would hold the game's rendering while a worker creates.
            D3D11_FEATURE_DATA_THREADING threading{};
            makeAside_ = !flags && SUCCEEDED(device_->CheckFeatureSupport(D3D11_FEATURE_THREADING, &threading, sizeof(threading))) && threading.DriverConcurrentCreates;

            const auto code = [&compiled](ShaderId id) { return compiled.code[static_cast<std::size_t>(id)].Get(); };
            const auto createVertexShader = [&](ShaderId id, ComPtr<ID3D11VertexShader>& shader) { return device_->CreateVertexShader(code(id)->GetBufferPointer(), code(id)->GetBufferSize(), nullptr, &shader); };
            const auto createPixelShader = [&](ShaderId id, ComPtr<ID3D11PixelShader>& shader) { return device_->CreatePixelShader(code(id)->GetBufferPointer(), code(id)->GetBufferSize(), nullptr, &shader); };
            if (FAILED(hr = createVertexShader(MapVs, mapVs_)) || FAILED(hr = createVertexShader(ActorVs, actorVs_)) || FAILED(hr = createVertexShader(SkinVs, skinVs_)) || FAILED(hr = createVertexShader(SkinMarkVs, skinMarkVs_)) || FAILED(hr = createVertexShader(RingVs, ringVs_)) || FAILED(hr = createVertexShader(SightVs, sightVs_)) || FAILED(hr = createVertexShader(PropVs, propVs_)) ||
                FAILED(hr = createVertexShader(ShadowCastVs, shadowCastVs_)) || FAILED(hr = createVertexShader(ShadowBoxVs, shadowBoxVs_)) || FAILED(hr = createVertexShader(ScreenVs, screenVs_)))
                return hr;
            if (FAILED(hr = createPixelShader(LitPs, litPs_)) || FAILED(hr = createPixelShader(LitCutoutPs, litCutoutPs_)) || FAILED(hr = createPixelShader(ShadowPs, shadowPs_)) || FAILED(hr = createPixelShader(OutlinePs, outlinePs_)) || FAILED(hr = createPixelShader(StealthPs, stealthPs_)) || FAILED(hr = createPixelShader(OverlayPs, overlayPs_)) || FAILED(hr = createPixelShader(TonePs, tonePs_)))
                return hr;
            if (feature >= D3D_FEATURE_LEVEL_11_0) {
                (void)createPixelShader(ShadowMsPs, shadowMsPs_);
                (void)createPixelShader(OutlineGlowPs, outlineGlowPs_);
                (void)createPixelShader(OutlineGlowMsPs, outlineGlowMsPs_);
                (void)createPixelShader(FocusHalvePs, focusHalvePs_);
                (void)createPixelShader(FocusHalveMsPs, focusHalveMsPs_);
                (void)createPixelShader(FocusBokehPs, focusBokehPs_);
                (void)createPixelShader(FocusCombinePs, focusCombinePs_);
                (void)createPixelShader(FocusCombineMsPs, focusCombineMsPs_);
                (void)createPixelShader(ModelsPs, modelsPs_);
                (void)createPixelShader(ModelsMsPs, modelsMsPs_);
                (void)createPixelShader(DarknessMsPs, darknessMsPs_);
                (void)createPixelShader(BloomGatherPs, bloomGatherPs_);
                (void)createPixelShader(BloomAcrossPs, bloomAcrossPs_);
                (void)createPixelShader(BloomDownPs, bloomDownPs_);
                (void)createPixelShader(ToneBloomPs, toneBloomPs_);
            }
            (void)createPixelShader(CopyPs, copyPs_);
            (void)createPixelShader(GradePs, gradePs_);
            (void)createPixelShader(DarknessPs, darknessPs_);

            // Without them every model draws with the view's own shaders.
            if (FAILED(CreateGameShadingObjects())) gameGlobals_.Reset();
            if (FAILED(hr = createPixelShader(MapPs, mapPs_)) || FAILED(hr = createPixelShader(CutoutPs, cutoutPs_)) || FAILED(hr = createPixelShader(GreyPs, greyPs_)) || FAILED(hr = createPixelShader(ActorPs, actorPs_)) || FAILED(hr = createPixelShader(PropImagePs, propImagePs_)) || FAILED(hr = createPixelShader(PropFlatPs, propFlatPs_)) ||
                FAILED(hr = createPixelShader(PieceTintPs, pieceTintPs_)) || FAILED(hr = createPixelShader(DesaturatePs, desaturatePs_)))
                return hr;
            ID3DBlob* const mapCode = code(MapVs);
            ID3DBlob* const actorCode = code(ActorVs);
            ID3DBlob* const skinCode = code(SkinVs);
            ID3DBlob* const ringCode = code(RingVs);
            const D3D11_INPUT_ELEMENT_DESC mapElements[] = {{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0}, {"NORMAL", 0, DXGI_FORMAT_R8G8B8A8_SNORM, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0}, {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0}};
            static_assert(sizeof(MapScene::Vertex) == 24 && sizeof(ActorVertex) == 28 && sizeof(ChampionModel::Vertex) == 40 && sizeof(ModelInstance) == 56);
            if (FAILED(hr = device_->CreateInputLayout(mapElements, 3, mapCode->GetBufferPointer(), mapCode->GetBufferSize(), &mapLayout_))) return hr;
            const D3D11_INPUT_ELEMENT_DESC actorElements[] = {{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0}, {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0}, {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0}};
            if (FAILED(hr = device_->CreateInputLayout(actorElements, 3, actorCode->GetBufferPointer(), actorCode->GetBufferSize(), &actorLayout_))) return hr;
            if (FAILED(hr = device_->CreateInputLayout(SkinElements, static_cast<UINT>(std::size(SkinElements)), skinCode->GetBufferPointer(), skinCode->GetBufferSize(), &skinLayout_))) return hr;
            const D3D11_INPUT_ELEMENT_DESC ringElements[] = {{"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
                                                             {"ROOT", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1},
                                                             {"ROOT", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 16, D3D11_INPUT_PER_INSTANCE_DATA, 1},
                                                             {"ROOT", 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 32, D3D11_INPUT_PER_INSTANCE_DATA, 1},
                                                             {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 52, D3D11_INPUT_PER_INSTANCE_DATA, 1}};
            if (FAILED(hr = device_->CreateInputLayout(ringElements, 5, ringCode->GetBufferPointer(), ringCode->GetBufferSize(), &ringLayout_))) return hr;
            const D3D11_INPUT_ELEMENT_DESC sightElements[] = {{"WHERE", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1}};
            if (FAILED(hr = device_->CreateInputLayout(sightElements, 1, code(SightVs)->GetBufferPointer(), code(SightVs)->GetBufferSize(), &sightLayout_))) return hr;
            static_assert(sizeof(PropInstance) == 56);
            const D3D11_INPUT_ELEMENT_DESC propElements[] = {{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},   {"NORMAL", 0, DXGI_FORMAT_R8G8B8A8_SNORM, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},     {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0}, {"ROOT", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1},
                                                             {"ROOT", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 16, D3D11_INPUT_PER_INSTANCE_DATA, 1}, {"ROOT", 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 32, D3D11_INPUT_PER_INSTANCE_DATA, 1}, {"RADIUS", 0, DXGI_FORMAT_R32_FLOAT, 1, 48, D3D11_INPUT_PER_INSTANCE_DATA, 1},    {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 52, D3D11_INPUT_PER_INSTANCE_DATA, 1}};
            if (FAILED(hr = device_->CreateInputLayout(propElements, 8, code(PropVs)->GetBufferPointer(), code(PropVs)->GetBufferSize(), &propLayout_))) return hr;
            const auto ring = RingVertices();
            ringVertexCount_ = static_cast<UINT>(ring.size());
            if (!(ringVertices_ = D3D11Util::CreateImmutableBuffer(device_.Get(), ring.data(), ringVertexCount_ * sizeof(RingVertex), D3D11_BIND_VERTEX_BUFFER))) return E_FAIL;
            sphere_ = UploadPieceMesh(SphereMesh());
            marker_ = UploadPieceMesh(MarkerMesh());
            if (!sphere_.indices || !marker_.indices) return E_FAIL;

            D3D11_BUFFER_DESC constants{};
            constants.ByteWidth = sizeof(SceneConstants);
            constants.Usage = D3D11_USAGE_DEFAULT;
            constants.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            if (FAILED(hr = device_->CreateBuffer(&constants, nullptr, &constants_))) return hr;
            constants.ByteWidth = sizeof(ModelConstants);
            if (FAILED(hr = device_->CreateBuffer(&constants, nullptr, &modelConstants_))) return hr;
            constants.ByteWidth = sizeof(CasterConstants);
            if (FAILED(hr = device_->CreateBuffer(&constants, nullptr, &casterConstants_))) return hr;
            constants.ByteWidth = sizeof(OutlineConstants);
            if (FAILED(hr = device_->CreateBuffer(&constants, nullptr, &outlineConstants_))) return hr;
            constants.ByteWidth = sizeof(StealthConstants);
            if (FAILED(hr = device_->CreateBuffer(&constants, nullptr, &stealthConstants_))) return hr;
            constants.ByteWidth = sizeof(BloomConstants);
            if (FAILED(hr = device_->CreateBuffer(&constants, nullptr, &bloomConstants_))) return hr;
            constants.ByteWidth = 8 * sizeof(float);
            if (FAILED(hr = device_->CreateBuffer(&constants, nullptr, &focusConstants_))) return hr;
            if (FAILED(hr = device_->CreateBuffer(&constants, nullptr, &gradeConstants_))) return hr;
            constants.ByteWidth = 4 * sizeof(float);
            if (FAILED(hr = device_->CreateBuffer(&constants, nullptr, &darknessConstants_))) return hr;
            // What a material without one of its images reads instead: mid grey, a flat surface, and nothing.
            constexpr std::uint8_t Grey[4] = {107, 107, 107, 255}, Flat[4] = {128, 128, 255, 255}, Nothing[4] = {}, Far[4] = {255, 255, 255, 255};
            if (!(greyView_ = CreateImageView(device_.Get(), Image{{Mip{1, 1, {Grey, Grey + 4}}}}, true)) || !(flatView_ = CreateImageView(device_.Get(), Image{{Mip{1, 1, {Flat, Flat + 4}}}}, false)) || !(nothingView_ = CreateImageView(device_.Get(), Image{{Mip{1, 1, {Nothing, Nothing + 4}}}}, false))) return E_FAIL;
            if (!(farDepthView_ = CreateImageView(device_.Get(), Image{{Mip{1, 1, {Far, Far + 4}}}}, false))) return E_FAIL;
            if (FAILED(hr = CreateShadowObjects())) return hr;
            D3D11_RASTERIZER_DESC raster{};
            raster.FillMode = D3D11_FILL_SOLID;
            raster.CullMode = D3D11_CULL_NONE;
            raster.DepthClipEnable = TRUE;
            raster.MultisampleEnable = TRUE;
            if (FAILED(hr = device_->CreateRasterizerState(&raster, &raster_))) return hr;
            raster.ScissorEnable = TRUE;
            if (FAILED(hr = device_->CreateRasterizerState(&raster, &scissorRaster_))) return hr;
            raster.ScissorEnable = FALSE;
            // Skye's bomb rests around the eye until it is used, and from inside it can't be seen.
            raster.CullMode = D3D11_CULL_BACK;
            if (FAILED(hr = device_->CreateRasterizerState(&raster, &handsRaster_))) return hr;
            D3D11_SAMPLER_DESC sampler{};
            sampler.Filter = D3D11_FILTER_ANISOTROPIC;
            sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
            sampler.MaxAnisotropy = 4;
            sampler.MaxLOD = D3D11_FLOAT32_MAX;
            if (FAILED(hr = device_->CreateSamplerState(&sampler, &sampler_))) return hr;
            sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
            sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
            if (FAILED(hr = device_->CreateSamplerState(&sampler, &clampSampler_))) return hr;
            D3D11_DEPTH_STENCIL_DESC depth{};
            depth.DepthEnable = TRUE;
            depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
            depth.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
            if (FAILED(hr = device_->CreateDepthStencilState(&depth, &depthWrite_))) return hr;
            depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
            if (FAILED(hr = device_->CreateDepthStencilState(&depth, &depthInFront_))) return hr;
            // See-through barriers and shields: a pixel is tinted once however many of their layers cover it.
            depth.StencilEnable = TRUE;
            depth.StencilReadMask = depth.StencilWriteMask = 0xff;
            depth.FrontFace = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_REPLACE, D3D11_COMPARISON_NOT_EQUAL};
            depth.BackFace = depth.FrontFace;
            if (FAILED(hr = device_->CreateDepthStencilState(&depth, &tintOnce_))) return hr;
            // Models mark where they are, for their shadows.
            depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
            depth.FrontFace = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_REPLACE, D3D11_COMPARISON_ALWAYS};
            depth.BackFace = depth.FrontFace;
            if (FAILED(hr = device_->CreateDepthStencilState(&depth, &depthWriteMarked_))) return hr;
            // Outlined things mark their whole shape, whatever stands before it, and the glow falls beside every such mark.
            depth.DepthEnable = FALSE;
            depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
            if (FAILED(hr = device_->CreateDepthStencilState(&depth, &markOutlined_))) return hr;
            depth.StencilReadMask = StencilFirstOutline;
            depth.StencilWriteMask = 0;
            depth.FrontFace = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_NOT_EQUAL};
            depth.BackFace = depth.FrontFace;
            if (FAILED(hr = device_->CreateDepthStencilState(&depth, &besideOutlined_))) return hr;
            if (!D3D11Util::CreateColorBlendState(device_.Get(), D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, blend_) || !D3D11Util::CreateColorBlendState(device_.Get(), D3D11_BLEND_ONE, D3D11_BLEND_ONE, addBlend_) || !D3D11Util::CreateColorBlendState(device_.Get(), D3D11_BLEND_DEST_COLOR, D3D11_BLEND_ZERO, modulateBlend_)) return E_FAIL;
            const auto supportsSamples = [this](UINT count) {
                UINT quality = 0, depthQuality = 0;
                return SUCCEEDED(device_->CheckMultisampleQualityLevels(DXGI_FORMAT_R8G8B8A8_UNORM, count, &quality)) && quality && SUCCEEDED(device_->CheckMultisampleQualityLevels(DepthFormat, count, &depthQuality)) && depthQuality;
            };

            supportsMsaa4_ = supportsSamples(4);
            supportsMsaa2_ = supportsSamples(2);
            samples_ = ResolvedSamples(Quality::Effective().msaaSamples);
            return S_OK;
        }

        void Renderer::BindLitInputs() {
            ID3D11Buffer* const blocks[4] = {constants_.Get(), modelConstants_.Get(), nullptr, casterConstants_.Get()};
            context_->VSSetConstantBuffers(0, 4, blocks);
            context_->PSSetConstantBuffers(0, 4, blocks);
            ID3D11SamplerState* const samplers[3] = {sampler_.Get(), nullptr, shadowSampler_.Get()};
            context_->PSSetSamplers(0, 3, samplers);
        }

        void Renderer::UnbindLitInputs() {
            ID3D11Buffer* const noBlocks[3] = {};
            context_->VSSetConstantBuffers(1, 3, noBlocks);
            context_->PSSetConstantBuffers(1, 3, noBlocks);
            ID3D11SamplerState* const noSamplers[2] = {};
            context_->PSSetSamplers(1, 2, noSamplers);
            ID3D11ShaderResourceView* const noViews[6] = {};
            context_->PSSetShaderResources(2, 6, noViews);
        }

        void Renderer::WriteScene(const EyeFrame& eye, float aspect) {
            SceneConstants scene;
            scene.worldToClip = WorldToClip(eye, aspect);
            scene.eye = eye.eye;
            scene.look = showingLook_ ? 1.0f : 0.0f;
            const float across = 1 / eye.scale, upward = 1 / (eye.scale * aspect), depth = eye.farPlane / (eye.nearPlane - eye.farPlane);
            const float rays[3][4] = {{-eye.back.x, -eye.back.y, -eye.back.z, pastWhite_ ? 1.0f : 0.0f}, {eye.right.x * across, eye.right.y * across, eye.right.z * across, 0}, {eye.up.x * upward, eye.up.y * upward, eye.up.z * upward, 0}};
            std::memcpy(scene.rayForward, rays[0], sizeof(rays[0]));
            std::memcpy(scene.rayRight, rays[1], sizeof(rays[1]));
            std::memcpy(scene.rayUp, rays[2], sizeof(rays[2]));
            const float toView[4] = {eye.nearPlane * depth, depth, 1.0f / static_cast<float>(width_), 1.0f / static_cast<float>(height_)};
            std::memcpy(scene.depthToView, toView, sizeof(toView));
            context_->UpdateSubresource(constants_.Get(), 0, nullptr, &scene, 0, 0);
            if (!gameGlobals_) return;
            // As the map's look sets them: the screen's scale and bias, depth to distance in engine units, no colour override, the time.
            MapLook::GlobalConstants globals{};
            globals[0] = {0.5f, -0.5f, 0.5f, 0.5f};
            globals[1] = {0, 0, -(eye.farPlane - eye.nearPlane) / (100 * eye.nearPlane * eye.farPlane), -1 / (100 * eye.nearPlane)};
            globals[3] = {0, 0, 0, 1};
            globals[4] = {0, 0, 0, 1};
            const auto seconds = static_cast<float>(clock_);
            globals[9] = {seconds, seconds, seconds, seconds};
            context_->UpdateSubresource(gameGlobals_.Get(), 0, nullptr, globals.data(), 0, 0);
        }

        MapLight::Light Renderer::LightAt(const Position& where, MapLight::Receiver receiver, bool ownSunlight) {
            if (!light_) return MapLight::Plain();
            const std::array<float, 3> at{static_cast<float>(where.x), static_cast<float>(where.y), static_cast<float>(where.z)};
            constexpr std::size_t MostKept = 8192;
            ownSunlight = ownSunlight && lightWorld_;
            // What stands still between redraws, as effects, pieces and a paused fight, is lit the same each time.
            LitPlace place{{}, receiver, ownSunlight};
            std::memcpy(place.at.data(), at.data(), sizeof(at));
            if (const auto lit = litPlaces_.find(place); lit != litPlaces_.end()) return lit->second;
            if (litPlaces_.size() >= MostKept) litPlaces_.clear();
            if (!ownSunlight) return litPlaces_.emplace(place, light_->At(at, receiver)).first->second;
            constexpr float CellSize = 16;
            const auto cell = [&](float value) { return static_cast<std::uint64_t>(static_cast<std::int64_t>(std::floor(value / CellSize)) & 0x1FFFFF); };
            const std::uint64_t key = cell(at[0]) << 42 | cell(at[1]) << 21 | cell(at[2]);
            auto known = sunsSeen_.find(key);
            if (known == sunsSeen_.end()) {
                if (sunsSeen_.size() >= MostKept) sunsSeen_.clear();
                known = sunsSeen_.emplace(key, light_->SunsSeenFrom(*lightWorld_, at)).first;
            }
            return litPlaces_.emplace(place, light_->At(at, receiver, known->second ? &*known->second : nullptr)).first->second;
        }

        // A projectile has no light environment, so its light is the same everywhere, and it casts no shadow.
        MapLight::Light Renderer::ThrownLight() {
            MapLight::Light light = LightAt({}, appliedQuality_.dynamicLights ? MapLight::Receiver::Thrown : MapLight::Receiver::ThrownUnderSky, false);
            light.shadow = {1, 1, 1};
            return light;
        }

        MapLight::Light Renderer::PawnLight(const std::optional<LightFade>& lit, const Position& otherwise) {
            if (!lit) return LightAt(otherwise, MapLight::Receiver::Character);
            return MapLight::Between(LightAt(lit->from, MapLight::Receiver::Character), LightAt(lit->to, MapLight::Receiver::Character), lit->share);
        }

        void Renderer::WriteModelLight(const MapLight::Light& light, const Glow& glow, Float3 at, std::span<const PointLight> lights, Float3 origin) {
            ModelConstants constants = LitBy(light, glow, at, lights);
            for (int i = 0; i < MostPointLights; ++i) {
                constants.pointWhere[i][0] -= origin.x;
                constants.pointWhere[i][1] -= origin.y;
                constants.pointWhere[i][2] -= origin.z;
            }

            context_->UpdateSubresource(modelConstants_.Get(), 0, nullptr, &constants, 0, 0);
        }

        HRESULT Renderer::CreateGameShadingObjects() {
            if (device_->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) return S_OK;
            if (!D3D11Util::CreateAnisoSamplerGrid(device_.Get(), gameSamplers_, appliedQuality_.maxAnisotropy)) return E_FAIL;
            D3D11_BUFFER_DESC globals{};
            globals.ByteWidth = sizeof(MapLook::GlobalConstants);
            globals.Usage = D3D11_USAGE_DEFAULT;
            globals.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            return device_->CreateBuffer(&globals, nullptr, &gameGlobals_);
        }

        bool Renderer::GameShading() const {
            return gameGlobals_ != nullptr;
        }

        UINT Renderer::ResolvedSamples(unsigned wanted) const {
            if (wanted >= 4 && supportsMsaa4_) return 4;
            if (wanted >= 2 && supportsMsaa2_) return 2;
            return 1;
        }

        int Renderer::ScaledSize(int pixels) const {
            if (pixels <= 0) return 0;
            if (appliedQuality_.renderScalePercent >= 100) return pixels;
            const int scaled = static_cast<int>(std::lround(static_cast<double>(pixels) * appliedQuality_.renderScalePercent / 100.0));
            return std::clamp(scaled, (std::min)(pixels, 64), pixels);
        }

        void Renderer::EnsureShadowAtlas(UINT atlasSize) {
            if (device_->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) atlasSize = 0;
            if (atlasSize == shadowAtlasSize_ && (atlasSize == 0 || (shadowTarget_ && shadowView_))) return;
            if (shadowTarget_) retiring_.emplace_back(std::move(shadowTarget_));
            if (shadowView_) retiring_.emplace_back(std::move(shadowView_));
            shadowAtlasSize_ = 0;
            if (atlasSize == 0) return;
            D3D11_TEXTURE2D_DESC description{};
            description.Width = description.Height = atlasSize;
            description.MipLevels = description.ArraySize = 1;
            description.Format = DXGI_FORMAT_R16_TYPELESS;
            description.SampleDesc.Count = 1;
            description.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
            ComPtr<ID3D11Texture2D> atlas;
            D3D11_DEPTH_STENCIL_VIEW_DESC target{};
            target.Format = DXGI_FORMAT_D16_UNORM;
            target.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
            D3D11_SHADER_RESOURCE_VIEW_DESC read{};
            read.Format = DXGI_FORMAT_R16_UNORM;
            read.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            read.Texture2D.MipLevels = 1;
            if (SUCCEEDED(device_->CreateTexture2D(&description, nullptr, &atlas)) && SUCCEEDED(device_->CreateDepthStencilView(atlas.Get(), &target, &shadowTarget_)) && SUCCEEDED(device_->CreateShaderResourceView(atlas.Get(), &read, &shadowView_))) {
                shadowAtlasSize_ = atlasSize;
            } else {
                shadowTarget_.Reset();
                shadowView_.Reset();
            }
        }

        void Renderer::LimitLoads(const Quality::Settings& wanted) {
            const bool championsChanged = ChampionAssets::SetLimits(ChampionLimits(wanted));
            const bool effectsChanged = Effects::SetLimits(EffectLimits(wanted));
            if (championsChanged || effectsChanged) ReleaseMatch();
        }

        void Renderer::ApplyQuality() {
            const Quality::Settings wanted = Quality::Effective();
            const UINT nextSamples = ResolvedSamples(wanted.msaaSamples);
            if (!qualityInitialized_) {
                qualityInitialized_ = true;
                appliedQuality_ = wanted;
                samples_ = nextSamples;
                LimitLoads(wanted);
                FilterTextures();
                EnsureShadowAtlas(wanted.shadowAtlasSize);
                return;
            }
            if (wanted == appliedQuality_ && nextSamples == samples_) return;
            // The map's and models' draws keep their samplers: those are made again with what they draw.
            const bool filteringChanged = wanted.maxAnisotropy != appliedQuality_.maxAnisotropy;
            const bool mapChanged = MapLimits(wanted) != MapLimits(appliedQuality_) || filteringChanged;
            const bool modelsChanged = ChampionLimits(wanted) != ChampionLimits(appliedQuality_) || filteringChanged;
            const bool effectsChanged = EffectLimits(wanted) != EffectLimits(appliedQuality_);
            const bool shadowsChanged = wanted.shadowAtlasSize != appliedQuality_.shadowAtlasSize;
            const bool targetsChanged = wanted.renderScalePercent != appliedQuality_.renderScalePercent || nextSamples != samples_ || wanted.bloom != appliedQuality_.bloom;
            appliedQuality_ = wanted;
            samples_ = nextSamples;
            if (filteringChanged) FilterTextures();
            if (shadowsChanged) EnsureShadowAtlas(wanted.shadowAtlasSize);
            if (mapChanged) {
                if (lookStarted_ || lookReady_) ForgetLook();
                MapLook::Release();
                lookProblem_.clear();
            }
            LimitLoads(wanted);
            if (filteringChanged) ReleaseMatch();
            if (targetsChanged || shadowsChanged || mapChanged || modelsChanged || effectsChanged) {
                dirty_ = true;
                readiedAllThere_ = false;
            }
        }

        void Renderer::FilterTextures() {
            if (gameSamplers_[0]) D3D11Util::CreateAnisoSamplerGrid(device_.Get(), gameSamplers_, appliedQuality_.maxAnisotropy);
            if (effects_) effects_->FilterAs(appliedQuality_.maxAnisotropy);
        }

        HRESULT Renderer::CreateShadowObjects() {
            if (device_->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) return S_OK;
            HRESULT hr = S_OK;
            D3D11_SAMPLER_DESC sampler{};
            sampler.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
            sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
            sampler.ComparisonFunc = D3D11_COMPARISON_GREATER;
            if (FAILED(hr = device_->CreateSamplerState(&sampler, &shadowSampler_))) return hr;
            D3D11_BLEND_DESC blend{};
            blend.RenderTarget[0].BlendEnable = TRUE;
            blend.RenderTarget[0].SrcBlend = D3D11_BLEND_ZERO;
            blend.RenderTarget[0].DestBlend = D3D11_BLEND_SRC_COLOR;
            blend.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
            blend.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
            blend.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
            blend.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
            blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
            if (FAILED(hr = device_->CreateBlendState(&blend, &shadowBlend_))) return hr;
            // Everywhere but on the caster itself, which the stencil names.
            D3D11_DEPTH_STENCIL_DESC depth{};
            depth.StencilEnable = TRUE;
            depth.StencilReadMask = 0xff;
            depth.FrontFace = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_NOT_EQUAL};
            depth.BackFace = depth.FrontFace;
            if (FAILED(hr = device_->CreateDepthStencilState(&depth, &shadowOnOthers_))) return hr;
            D3D11_RASTERIZER_DESC raster{};
            raster.FillMode = D3D11_FILL_SOLID;
            raster.CullMode = D3D11_CULL_FRONT;
            raster.DepthClipEnable = FALSE;
            raster.MultisampleEnable = TRUE;
            return device_->CreateRasterizerState(&raster, &shadowRaster_);
        }

        bool Renderer::Upload(const MapScene::Scene& scene) {
            plainStarted_ = true;
            const auto until = std::chrono::steady_clock::now() + UploadBudget(MapUploadBudget);
            const auto timeLeft = [until] { return std::chrono::steady_clock::now() < until; };
            while (views_.size() < scene.images.size()) {
                views_.push_back(CreateImageView(device_.Get(), scene.images[views_.size()], false));
                if (!timeLeft()) return false;
            }

            const std::size_t vertexBytes = scene.vertices.size() * sizeof(MapScene::Vertex), indexBytes = scene.indices.size() * sizeof(std::uint32_t);
            while (mapVerticesDone_ < vertexBytes) {
                if (!MapLookGpu::FillBuffer(device_.Get(), context_.Get(), scene.vertices.data(), vertexBytes, D3D11_BIND_VERTEX_BUFFER, mapVertices_, mapVerticesDone_) || !timeLeft()) return false;
            }
            while (mapIndicesDone_ < indexBytes) {
                if (!MapLookGpu::FillBuffer(device_.Get(), context_.Get(), scene.indices.data(), indexBytes, D3D11_BIND_INDEX_BUFFER, mapIndices_, mapIndicesDone_) || !timeLeft()) return false;
            }
            if (!mapVertices_ || !mapIndices_) return false;
            batches_ = scene.batches;
            cutouts_.clear();
            for (const auto& image : scene.images)
                cutouts_.push_back(image.cutout);
            dirty_ = true;
            return true;
        }

        bool Renderer::EnsureTargets(int width, int height) {
            const bool pastWhite = WantsBloom();
            if (shownView_ && width == width_ && height == height_ && samples_ == targetsSamples_ && pastWhite == pastWhite_) return true;
            if (!makeAside_) {
                FightProbe::Timed fightProbeTarget(FightProbe::Current().target);
                AdoptTargets(MakeTargets(device_.Get(), width, height, samples_, pastWhite));
                return shownView_ != nullptr;
            }
            if (!madeTargets_ || madeTargets_->width != width || madeTargets_->height != height || madeTargets_->samples != samples_ || madeTargets_->pastWhite != pastWhite) {
                madeTargets_ = std::make_shared<MadeTargets>(width, height, samples_, pastWhite);
                GameFiles::RunAsideFirst([made = madeTargets_, device = device_] {
                    made->targets = MakeTargets(device.Get(), made->width, made->height, made->samples, made->pastWhite);
                    made->done.store(true, std::memory_order_release);
                });
            }
            if (!madeTargets_->done.load(std::memory_order_acquire)) return false;
            AdoptTargets(std::move(madeTargets_->targets));
            madeTargets_.reset();
            return shownView_ != nullptr;
        }

        void Renderer::AdoptTargets(Targets made) {
            RetireTargets();
            if (!made.whole) return;
            shown_ = std::move(made.shown);
            multisampled_ = std::move(made.multisampled);
            behind_ = std::move(made.behind);
            shownView_ = std::move(made.shownView);
            pictureView_ = std::move(made.pictureView);
            depthReadView_ = std::move(made.depthReadView);
            stencilReadView_ = std::move(made.stencilReadView);
            behindView_ = std::move(made.behindView);
            behindLinearView_ = std::move(made.behindLinearView);
            floatCopyView_ = std::move(made.floatCopyView);
            frameDepthView_ = std::move(made.frameDepthView);
            shownTarget_ = std::move(made.shownTarget);
            drawTarget_ = std::move(made.drawTarget);
            linearTarget_ = std::move(made.linearTarget);
            floatCopyTarget_ = std::move(made.floatCopyTarget);
            frameDepthTarget_ = std::move(made.frameDepthTarget);
            depthView_ = std::move(made.depthView);
            depthReadOnlyView_ = std::move(made.depthReadOnlyView);
            width_ = made.width;
            height_ = made.height;
            targetsSamples_ = made.samples;
            pastWhite_ = made.pastWhite;
            dirty_ = true;
        }

        void Renderer::RetireTargets() {
            solidAhead_.reset();
            const auto retire = [this](auto&... objects) { (retiring_.emplace_back(std::move(objects)), ...); };
            retire(shown_, multisampled_, behind_, shownView_, pictureView_, depthReadView_, stencilReadView_, behindView_, behindLinearView_, floatCopyView_, frameDepthView_);
            retire(shownTarget_, drawTarget_, linearTarget_, floatCopyTarget_, frameDepthTarget_, depthView_, depthReadOnlyView_);
            retire(greyed_, greyedView_, greyedTarget_, models_, modelsView_, modelsTarget_);
            for (Surface* surface : {&focused_, &focusHalves_[0], &focusHalves_[1], &focusHalves_[2], &graded_, &outlineGlow_, &bloom_[0], &bloom_[1]})
                retire(surface->texture, surface->view, surface->target);
            greyedShown_ = focusedShown_ = gradedShown_ = modelsShown_ = false;
            width_ = height_ = 0;
        }

        void Renderer::Render(const Camera& camera, std::span<const Actor> actors, std::span<const ShotShape> shots, std::span<const Piece> pieces, std::span<const Bubble> bubbles, std::span<const Effects::Placement> effects, const Hands* hands, int width, int height, ImU32 background, std::span<const Sight> sights, std::span<const PointLight> lights, std::span<const PointState> points,
                              std::span<const MoverState> movers) {
            FightProbe::Timed fightProbeCpu(FightProbe::Current().renderCpu);
            FightProbe::NoteRedraw();
            outlines_ = camera.outlines;
            ComPtr<ID3DDeviceContextState> saved;
            context_->SwapDeviceContextState(state_.Get(), &saved);
            if constexpr (FightProbe::Enabled) fightProbeGpu_.Begin(device_.Get(), context_.Get());
            const EyeFrame eye = FrameOf(camera, showingLook_ ? LookFarPlane : FarPlane);
            const float aspect = static_cast<float>(width) / static_cast<float>(height);
            const bool drawsHands = hands && camera.firstPerson;
            PlaceActors(actors);
            SimulateEffects(eye, effects, aspect, clock_, drawsHands);
            decalMarks_ = {};
            const std::size_t lays = showingLook_ && (appliedQuality_.dynamicDecals || appliedQuality_.dropShadows) ? 1 : 0;
            Crew::Job posing(lays + posed_.size(), [&](std::size_t index, std::size_t) {
                if (index < lays) {
                    decalMarks_ = decals_.Lay(effects);
                } else {
                    PoseActor(posed_[index - lays]);
                }
            });
            PrepareActors(actors, posing);
            StageProbe::Mark(context_.Get(), "map");
            if (showingLook_) {
                const SolidMap solid{LookView(camera, aspect), clock_, camera.viewersTeam, background};
                if (dirty_ || solidAhead_ != solid) DrawSolidMap(solid, points, movers);
                DrawLookOver(solid.view, eye, aspect);
            } else {
                Clear(background);
            }
            solidAhead_.reset();

            context_->OMSetRenderTargets(1, drawTarget_.GetAddressOf(), depthView_.Get());
            viewport_ = {0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1};
            context_->RSSetViewports(1, &viewport_);
            context_->RSSetState(raster_.Get());
            worldToClip_ = WorldToClip(eye, aspect);
            WriteScene(eye, aspect);
            BindLitInputs();
            context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

            if (!showingLook_) {
                const UINT mapStride = sizeof(MapScene::Vertex), offset = 0;
                context_->IASetInputLayout(mapLayout_.Get());
                context_->IASetVertexBuffers(0, 1, mapVertices_.GetAddressOf(), &mapStride, &offset);
                context_->IASetIndexBuffer(mapIndices_.Get(), DXGI_FORMAT_R32_UINT, 0);
                context_->VSSetShader(mapVs_.Get(), nullptr, 0);
                context_->OMSetDepthStencilState(depthWrite_.Get(), 0);
                for (const auto& batch : batches_) {
                    ID3D11ShaderResourceView* view = batch.image >= 0 ? views_[batch.image].Get() : nullptr;
                    context_->PSSetShader(!view ? greyPs_.Get() : cutouts_[batch.image] ? cutoutPs_.Get() : mapPs_.Get(), nullptr, 0);
                    context_->PSSetShaderResources(0, 1, &view);
                    context_->DrawIndexed(batch.indexCount, batch.firstIndex, 0);
                }
            }

            fightProbeGpu_.AfterMap(context_.Get());
            StageProbe::Mark(context_.Get(), "sights");
            // Only the map is in the depth buffer yet, so that another player standing in front hides nobody.
            AskSights(sights);
            DrawActors(actors, lights);
            StageProbe::Mark(context_.Get(), "pieces");
            DrawPieces(pieces, bubbles);
            StageProbe::Mark(context_.Get(), "shadows");
            // Shadows fall on the map, the models and the pieces, and on none of what marks them out.
            DrawShadows();
            StageProbe::Mark(context_.Get(), "rings");
            if (camera.rings) DrawRings();
            StageProbe::Mark(context_.Get(), "shots");
            DrawShots(shots);
            StageProbe::Mark(context_.Get(), "see-through");
            DrawOverlays(actors, lights, false);
            DrawSeeThrough();
            DrawSheens(actors);
            if (camera.darkness.density > 0) DrawDarkness(camera.darkness);
            UnbindLitInputs();
            simulation_->Finish();
            simulation_.reset();
            if (!simulated_.empty()) EffectsRenderer().Upload(effectShares_);
            DrawEffects(eye, width, height, EffectPass::World);
            StageProbe::Mark(context_.Get(), "outlines");
            DrawOutlines();
            const bool foreground = std::any_of(effects.begin(), effects.end(), [](const Effects::Placement& placement) { return placement.foreground; });
            const bool focuses = camera.focus > 0 && camera.aperture > 0;
            const bool depthReused = foreground || drawsHands;
            if (focuses && depthReused) FocusBehind(camera, width, height);
            if (foreground) KeepSceneDepth(effects, width, height);

            StageProbe::Mark(context_.Get(), "hands");
            if (depthReused) context_->ClearDepthStencilView(depthView_.Get(), D3D11_CLEAR_DEPTH | (drawsHands ? D3D11_CLEAR_STENCIL : 0), 1, 0);
            const GpuBody* mixing = nullptr;
            if (drawsHands) {
                mixing = DrawHands(camera, *hands, aspect, lights);
                UnbindLitInputs();
                context_->RSSetState(raster_.Get());
            }
            // Hands and what lies over the view share the engine's foreground group, which draws what is solid first.
            if (foreground) DrawEffects(eye, width, height, EffectPass::Lens);
            if (drawsHands) DrawEffects(eye, width, height, EffectPass::Hands);
            if (mixing) DrawHandMixers(*mixing, *hands);
            StageProbe::Mark(context_.Get(), "resolve");
            Tone();
            gradedShown_ = false;
            focusedShown_ = focuses && !depthReused && Focus(shownView_.Get(), camera, width, height);
            greyedShown_ = camera.desaturation > 0 && Desaturate(camera.desaturation, width, height);
            gradedShown_ = !(camera.grade == Grade{}) && Regrade(camera.grade, width, height);
            modelsShown_ = camera.modelsApart && SetModelsApart(width, height);
            StageProbe::Mark(context_.Get(), "after");
            fightProbeGpu_.End(context_.Get());
            fightProbeLookBatch_[0].indexCount = showingLook_ ? static_cast<std::uint32_t>(look_->IndexCount()) : 0;
            FightProbe::NoteDrawn(showingLook_ ? fightProbeLookBatch_ : batches_, actorScratch_.size(), modelDraws_ + (showingLook_ ? look_->DrawnLastTime() - 1 : 0), modelTriangles_, width, height, static_cast<int>(samples_));
            context_->SwapDeviceContextState(saved.Get(), nullptr);
        }

        bool Renderer::MakeSurface(Surface& surface, int width, int height, DXGI_FORMAT format) {
            D3D11_TEXTURE2D_DESC description{};
            description.Width = static_cast<UINT>(width);
            description.Height = static_cast<UINT>(height);
            description.MipLevels = description.ArraySize = 1;
            description.Format = format;
            description.SampleDesc.Count = 1;
            description.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            if (SUCCEEDED(device_->CreateTexture2D(&description, nullptr, &surface.texture)) && SUCCEEDED(device_->CreateShaderResourceView(surface.texture.Get(), nullptr, &surface.view)) && SUCCEEDED(device_->CreateRenderTargetView(surface.texture.Get(), nullptr, &surface.target))) return true;
            surface = {};
            return false;
        }

        bool Renderer::WantsBloom() const {
            return appliedQuality_.bloom && bloomGatherPs_ && bloomAcrossPs_ && bloomDownPs_ && toneBloomPs_;
        }

        bool Renderer::DrawBloom(ID3D11ShaderResourceView* picture) {
            const MapLook::Bloom& bloom = look_->Bloom();
            if (*std::max_element(bloom.light.begin(), bloom.light.end()) <= 0) return false;
            // A quarter of the picture, and a texel of black around it: past its edges the game's blur finds no light.
            const int width = (width_ + 3) / 4, height = (height_ + 3) / 4;
            if (!bloom_[0].texture) {
                if (!std::all_of(bloom_.begin(), bloom_.end(), [&](Surface& surface) { return MakeSurface(surface, width + 2, height + 2, DXGI_FORMAT_R16G16B16A16_FLOAT); })) {
                    bloom_ = {};
                    return false;
                }
                constexpr float Black[4]{};
                for (const Surface& surface : bloom_)
                    context_->ClearRenderTargetView(surface.target.Get(), Black);
            }

            // The game's bell curve over a whole number of texels either way, two of them to a tap.
            constexpr float KernelWidth = 1280, LeastRadius = 0.1f, MostRadius = MostBloomTaps - 1;
            const float radius = std::clamp(static_cast<float>(width_) / KernelWidth * std::trunc(bloom.kernel / 4), LeastRadius, MostRadius);
            const int reach = static_cast<int>(std::ceil(radius));
            const auto shareAt = [&](int texel) { return texel > reach ? 0 : std::exp(static_cast<float>(-texel * texel) / (2 * radius)); };
            float whole = 0;
            for (int texel = -reach; texel <= reach; ++texel)
                whole += shareAt(texel);
            BloomConstants constants{bloom.light, bloom.threshold, 1 / static_cast<float>(width + 2), 1 / static_cast<float>(height + 2), bloom.blendThreshold, static_cast<float>(reach + 1)};
            for (int tap = 0; tap <= reach; ++tap) {
                const int texel = 2 * tap - reach;
                const float next = shareAt(texel + 1), both = shareAt(texel) + next;
                constants.tap[static_cast<std::size_t>(tap)] = {static_cast<float>(texel) + next / both, both / whole};
            }
            context_->UpdateSubresource(bloomConstants_.Get(), 0, nullptr, &constants, 0, 0);

            const D3D11_VIEWPORT quarter{1, 1, static_cast<float>(width), static_cast<float>(height), 0, 1};
            context_->RSSetViewports(1, &quarter);
            context_->PSSetConstantBuffers(6, 1, bloomConstants_.GetAddressOf());
            context_->PSSetSamplers(3, 1, clampSampler_.GetAddressOf());
            const auto pass = [this](const ComPtr<ID3D11PixelShader>& shader, ID3D11ShaderResourceView* from, const Surface& to) {
                ID3D11ShaderResourceView* const noView = nullptr;
                context_->PSSetShaderResources(0, 1, &noView);
                context_->OMSetRenderTargets(1, to.target.GetAddressOf(), nullptr);
                context_->PSSetShaderResources(0, 1, &from);
                context_->PSSetShader(shader.Get(), nullptr, 0);
                context_->Draw(3, 0);
            };

            pass(bloomGatherPs_, picture, bloom_[0]);
            pass(bloomAcrossPs_, bloom_[0].view.Get(), bloom_[1]);
            pass(bloomDownPs_, bloom_[1].view.Get(), bloom_[0]);
            return true;
        }

        void Renderer::Tone() {
            const bool resolves = samples_ > 1;
            if (resolves) CopyPicture();
            ID3D11ShaderResourceView* const picture = resolves ? behindLinearView_.Get() : pictureView_.Get();
            context_->RSSetState(raster_.Get());
            context_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
            context_->OMSetDepthStencilState(nullptr, 0);
            context_->IASetInputLayout(nullptr);
            context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            context_->VSSetShader(screenVs_.Get(), nullptr, 0);
            context_->PSSetConstantBuffers(0, 1, constants_.GetAddressOf());
            const bool blooms = pastWhite_ && showingLook_ && DrawBloom(picture);
            context_->DiscardView(shownTarget_.Get());
            context_->OMSetRenderTargets(1, shownTarget_.GetAddressOf(), nullptr);
            context_->RSSetViewports(1, &viewport_);
            context_->PSSetShader(blooms ? toneBloomPs_.Get() : tonePs_.Get(), nullptr, 0);
            ID3D11ShaderResourceView* const table = showingLook_ ? look_->Lookup() : nullptr;
            ID3D11SamplerState* const tableFilter = showingLook_ ? look_->LookupFilter() : nullptr;
            ID3D11ShaderResourceView* const sources[2] = {picture, blooms ? bloom_[0].view.Get() : nullptr};
            context_->PSSetShaderResources(0, 2, sources);
            context_->PSSetShaderResources(5, 1, &table);
            context_->PSSetSamplers(1, 1, &tableFilter);
            context_->Draw(3, 0);
            ID3D11ShaderResourceView* const noViews[2] = {};
            context_->PSSetShaderResources(0, 2, noViews);
            context_->PSSetShaderResources(5, 1, noViews);
        }

        ID3D11ShaderResourceView* Renderer::FinishedView() const {
            return gradedShown_ ? graded_.view.Get() : greyedShown_ ? greyedView_.Get() : focusedShown_ ? focused_.view.Get() : shownView_.Get();
        }

        // The hands, and whatever else is drawn right before the eyes, clear the depth for themselves. So the rest is
        // blurred before them and put back for them to be drawn over, sharp.
        void Renderer::FocusBehind(const Camera& camera, int width, int height) {
            if (!copyPs_) return;
            CopyPicture();
            if (!Focus(behindView_.Get(), camera, width, height)) return;
            context_->OMSetRenderTargets(1, drawTarget_.GetAddressOf(), nullptr);
            context_->PSSetShader(copyPs_.Get(), nullptr, 0);
            context_->PSSetShaderResources(0, 1, focused_.view.GetAddressOf());
            context_->Draw(3, 0);
            ID3D11ShaderResourceView* const noView = nullptr;
            context_->PSSetShaderResources(0, 1, &noView);
            context_->OMSetRenderTargets(1, drawTarget_.GetAddressOf(), depthView_.Get());
        }

        bool Renderer::Focus(ID3D11ShaderResourceView* picture, const Camera& camera, int width, int height) {
            const bool multisampled = samples_ > 1;
            ID3D11PixelShader* const halve = multisampled ? focusHalveMsPs_.Get() : focusHalvePs_.Get();
            ID3D11PixelShader* const combine = multisampled ? focusCombineMsPs_.Get() : focusCombinePs_.Get();
            if (!halve || !combine || !focusBokehPs_ || !depthReadView_) return false;
            const int halfWidth = (width + 1) / 2, halfHeight = (height + 1) / 2;
            if (!focused_.texture) {
                const bool made = MakeSurface(focused_, width, height, DXGI_FORMAT_R8G8B8A8_UNORM) && std::all_of(focusHalves_.begin(), focusHalves_.end(), [&](Surface& half) { return MakeSurface(half, halfWidth, halfHeight, DXGI_FORMAT_R16G16B16A16_FLOAT); });
                if (!made) {
                    focused_ = {};
                    focusHalves_ = {};
                    return false;
                }
            }

            // Sharp over the champion and what they hold out however close the lens is, blurring more and more past that.
            constexpr float SharpMetres = 0.6f;
            constexpr float UsualRings = 4;
            constexpr float MostRings = 8;
            const float most = camera.blurRadius * static_cast<float>(height) * camera.aperture;
            // A wider disc takes more rings, or they would show.
            const float rings = std::clamp(std::ceil(UsualRings * camera.blurRadius / UsualBlurRadius), UsualRings, MostRings);
            const float isLight = pastWhite_ && picture == behindView_.Get() ? 1.0f : 0.0f;
            const float constants[8] = {camera.focus * MetresPerUnit, SharpMetres, most * camera.blurRise, most, 1.0f / static_cast<float>(halfWidth), 1.0f / static_cast<float>(halfHeight), rings, isLight};
            context_->UpdateSubresource(focusConstants_.Get(), 0, nullptr, constants, 0, 0);
            context_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
            context_->OMSetDepthStencilState(nullptr, 0);
            context_->IASetInputLayout(nullptr);
            context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            context_->VSSetShader(screenVs_.Get(), nullptr, 0);
            context_->PSSetSamplers(3, 1, clampSampler_.GetAddressOf());
            context_->PSSetConstantBuffers(0, 1, constants_.GetAddressOf());
            context_->PSSetConstantBuffers(7, 1, focusConstants_.GetAddressOf());
            ID3D11ShaderResourceView* const sources[3] = {picture, multisampled ? nullptr : depthReadView_.Get(), multisampled ? depthReadView_.Get() : nullptr};
            ID3D11ShaderResourceView* const noViews[3] = {};
            const D3D11_VIEWPORT half{0, 0, static_cast<float>(halfWidth), static_cast<float>(halfHeight), 0, 1};
            context_->RSSetViewports(1, &half);
            auto& [halved, behind, inFront] = focusHalves_;
            context_->OMSetRenderTargets(1, halved.target.GetAddressOf(), nullptr);
            context_->PSSetShaderResources(0, 3, sources);
            context_->PSSetShader(halve, nullptr, 0);
            context_->Draw(3, 0);
            ID3D11RenderTargetView* const layers[2] = {behind.target.Get(), inFront.target.Get()};
            context_->OMSetRenderTargets(2, layers, nullptr);
            context_->PSSetShaderResources(10, 1, halved.view.GetAddressOf());
            context_->PSSetShader(focusBokehPs_.Get(), nullptr, 0);
            context_->Draw(3, 0);
            const D3D11_VIEWPORT whole{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1};
            context_->RSSetViewports(1, &whole);
            context_->OMSetRenderTargets(1, focused_.target.GetAddressOf(), nullptr);
            ID3D11ShaderResourceView* const blurred[2] = {behind.view.Get(), inFront.view.Get()};
            context_->PSSetShaderResources(10, 2, blurred);
            context_->PSSetShader(combine, nullptr, 0);
            context_->Draw(3, 0);
            context_->PSSetShaderResources(0, 3, noViews);
            context_->PSSetShaderResources(10, 2, noViews);
            ID3D11SamplerState* const noSampler = nullptr;
            context_->PSSetSamplers(3, 1, &noSampler);
            ID3D11Buffer* const noBlock = nullptr;
            context_->PSSetConstantBuffers(7, 1, &noBlock);
            return true;
        }

        bool Renderer::Regrade(const Grade& grade, int width, int height) {
            if (!gradePs_ || (!graded_.texture && !MakeSurface(graded_, width, height, DXGI_FORMAT_R8G8B8A8_UNORM))) return false;
            const float easedHighlights = std::clamp(grade.exposure, 0.0f, 1.0f);
            const float constants[8] = {std::exp2(grade.exposure), grade.contrast, grade.saturation, grade.warmth, grade.vignette, 1.0f / static_cast<float>(width), 1.0f / static_cast<float>(height), easedHighlights};
            context_->UpdateSubresource(gradeConstants_.Get(), 0, nullptr, constants, 0, 0);
            context_->OMSetRenderTargets(1, graded_.target.GetAddressOf(), nullptr);
            const D3D11_VIEWPORT whole{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1};
            context_->RSSetViewports(1, &whole);
            // The hands leave one that draws front faces only.
            context_->RSSetState(raster_.Get());
            context_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
            context_->OMSetDepthStencilState(nullptr, 0);
            context_->IASetInputLayout(nullptr);
            context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            context_->VSSetShader(screenVs_.Get(), nullptr, 0);
            context_->PSSetShader(gradePs_.Get(), nullptr, 0);
            context_->PSSetConstantBuffers(8, 1, gradeConstants_.GetAddressOf());
            ID3D11ShaderResourceView* const source = FinishedView();
            context_->PSSetShaderResources(0, 1, &source);
            context_->Draw(3, 0);
            ID3D11ShaderResourceView* const noView = nullptr;
            context_->PSSetShaderResources(0, 1, &noView);
            ID3D11Buffer* const noBlock = nullptr;
            context_->PSSetConstantBuffers(8, 1, &noBlock);
            return true;
        }

        bool Renderer::SetModelsApart(int width, int height) {
            const bool multisampled = samples_ > 1;
            ID3D11PixelShader* const shader = multisampled ? modelsMsPs_.Get() : modelsPs_.Get();
            if (!shader || !stencilReadView_) return false;
            if (!models_) {
                D3D11_TEXTURE2D_DESC description{};
                shown_->GetDesc(&description);
                description.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
                D3D11_SHADER_RESOURCE_VIEW_DESC view{};
                view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                view.Texture2D.MipLevels = 1;
                D3D11_RENDER_TARGET_VIEW_DESC target{};
                target.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                target.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
                if (FAILED(device_->CreateTexture2D(&description, nullptr, &models_)) || FAILED(device_->CreateShaderResourceView(models_.Get(), &view, &modelsView_)) || FAILED(device_->CreateRenderTargetView(models_.Get(), &target, &modelsTarget_))) {
                    models_.Reset();
                    modelsView_.Reset();
                    modelsTarget_.Reset();
                    return false;
                }
            }

            context_->OMSetRenderTargets(1, modelsTarget_.GetAddressOf(), nullptr);
            const D3D11_VIEWPORT whole{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1};
            context_->RSSetViewports(1, &whole);
            context_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
            context_->OMSetDepthStencilState(nullptr, 0);
            context_->IASetInputLayout(nullptr);
            context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            context_->VSSetShader(screenVs_.Get(), nullptr, 0);
            context_->PSSetShader(shader, nullptr, 0);
            ID3D11ShaderResourceView* const inputs[5] = {FinishedView(), nullptr, nullptr, multisampled ? nullptr : stencilReadView_.Get(), multisampled ? stencilReadView_.Get() : nullptr};
            context_->PSSetShaderResources(0, 5, inputs);
            context_->Draw(3, 0);
            ID3D11ShaderResourceView* const noViews[5] = {};
            context_->PSSetShaderResources(0, 5, noViews);
            return true;
        }

        bool Renderer::Desaturate(float amount, int width, int height) {
            if (!greyed_) {
                D3D11_TEXTURE2D_DESC description{};
                shown_->GetDesc(&description);
                description.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
                D3D11_SHADER_RESOURCE_VIEW_DESC view{};
                view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                view.Texture2D.MipLevels = 1;
                D3D11_RENDER_TARGET_VIEW_DESC target{};
                target.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                target.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
                D3D11_BLEND_DESC blend{};
                blend.RenderTarget[0] = {TRUE, D3D11_BLEND_BLEND_FACTOR, D3D11_BLEND_INV_BLEND_FACTOR, D3D11_BLEND_OP_ADD, D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL};
                if (FAILED(device_->CreateTexture2D(&description, nullptr, &greyed_)) || FAILED(device_->CreateShaderResourceView(greyed_.Get(), &view, &greyedView_)) || FAILED(device_->CreateRenderTargetView(greyed_.Get(), &target, &greyedTarget_)) || (!factorBlend_ && FAILED(device_->CreateBlendState(&blend, &factorBlend_)))) {
                    greyed_.Reset();
                    greyedView_.Reset();
                    greyedTarget_.Reset();
                    return false;
                }
            }

            context_->CopyResource(greyed_.Get(), focusedShown_ ? focused_.texture.Get() : shown_.Get());
            context_->OMSetRenderTargets(1, greyedTarget_.GetAddressOf(), nullptr);
            const D3D11_VIEWPORT whole{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1};
            context_->RSSetViewports(1, &whole);
            const float factor[4] = {amount, amount, amount, 1};
            context_->OMSetBlendState(factorBlend_.Get(), factor, 0xffffffff);
            context_->OMSetDepthStencilState(nullptr, 0);
            context_->IASetInputLayout(nullptr);
            context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            context_->VSSetShader(screenVs_.Get(), nullptr, 0);
            context_->PSSetShader(desaturatePs_.Get(), nullptr, 0);
            context_->PSSetShaderResources(0, 1, focusedShown_ ? focused_.view.GetAddressOf() : shownView_.GetAddressOf());
            context_->Draw(3, 0);
            ID3D11ShaderResourceView* none = nullptr;
            context_->PSSetShaderResources(0, 1, &none);
            context_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
            return true;
        }

        void Renderer::Clear(ImU32 background) {
            const auto channel = [&](int shift) {
                const float encoded = static_cast<float>((background >> shift) & 0xff) / 255;
                return pastWhite_ ? std::pow((encoded + 0.055f) / 1.055f, 2.4f) : encoded;
            };
            const float clear[4] = {channel(0), channel(8), channel(16), 1};
            context_->ClearRenderTargetView(drawTarget_.Get(), clear);
            context_->ClearDepthStencilView(depthView_.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1, 0);
        }

        MapLookGpu::Targets Renderer::LookTargets() const {
            return {linearTarget_.Get(), depthView_.Get(), depthReadView_.Get(), static_cast<UINT>(width_), static_cast<UINT>(height_)};
        }

        void Renderer::DrawMapAhead(const std::string& map, double clock, const Camera& camera, ImU32 background, std::span<const PointState> points, std::span<const MoverState> movers) {
            if (!showingLook_ || map != requestedMap_ || !shownView_) return;
            const float aspect = static_cast<float>(width_) / static_cast<float>(height_);
            const SolidMap solid{LookView(camera, aspect), clock, camera.viewersTeam, background};
            // Draw may well keep the picture it has.
            if (clock == clock_ && solid.view == LookView(lastCamera_, aspect)) return;
            ComPtr<ID3DDeviceContextState> saved;
            context_->SwapDeviceContextState(state_.Get(), &saved);
            DrawSolidMap(solid, points, movers);
            context_->SwapDeviceContextState(saved.Get(), nullptr);
            solidAhead_ = solid;
        }

        void Renderer::SimulateAhead(const std::string& map, double clock, const Camera& camera, std::span<const Effects::Placement> effects, bool hands) {
            // Draw may well keep the picture it has.
            if (map != requestedMap_ || !shownView_ || (clock == clock_ && camera == lastCamera_)) return;
            KeepEffects(effects);
            SimulateEffects(FrameOf(camera, showingLook_ ? LookFarPlane : FarPlane), lastEffects_, static_cast<float>(width_) / static_cast<float>(height_), clock, hands && camera.firstPerson);
        }

        void Renderer::KeepEffects(std::span<const Effects::Placement> effects) {
            simulation_.reset();
            lastEffects_.assign(effects.begin(), effects.end());
        }

        void Renderer::DrawSolidMap(const SolidMap& solid, std::span<const PointState> points, std::span<const MoverState> movers) {
            if (!lookLit_) {
                lookLit_ = true;
                look_->LightPlaces([this](const std::array<float, 3>& at) { return LightAt({at[0], at[1], at[2]}, MapLight::Receiver::Placed); });
            }

            captureStates_.clear();
            for (const PointState& point : points)
                captureStates_.push_back({{static_cast<float>(point.where.x), static_cast<float>(point.where.y), static_cast<float>(point.where.z)}, point.status, point.percent});
            look_->ShowCaptures(captureStates_);
            look_->ShowTo(solid.viewersTeam);
            moverStates_.clear();
            for (const MoverState& mover : movers)
                moverStates_.push_back({mover.level, mover.exportIndex, mover.hidden, mover.moved});
            look_->ShowMovers(moverStates_);
            Clear(solid.background);
            look_->DrawSolid(solid.view, LookTargets(), static_cast<float>(solid.clock));
        }

        void Renderer::DrawLookOver(const MapLookGpu::View& view, const EyeFrame& eye, float aspect) {
            std::function<void()> drawDecals;
            if (!decalMarks_.empty()) drawDecals = [&] { EffectsRenderer().DrawDecals(decalMarks_, EffectsView(eye, aspect, clock_), EffectsTargets(width_, height_)); };
            look_->DrawRest(view, LookTargets(), drawDecals);
        }

        void Renderer::AskSights(std::span<const Sight> sights) {
            sightsOwed_ = !sights.empty() && sightRounds_.size() == MostSightRounds;
            if (sights.empty() || sightsOwed_) return;
            constexpr UINT PlacesPerPlayer = 2;
            const UINT bytes = static_cast<UINT>(sights.size() * PlacesPerPlayer * sizeof(Float3));
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (!EnsureDynamicBuffer(sightPlaces_, sightCapacity_, bytes, D3D11_BIND_VERTEX_BUFFER) || FAILED(context_->Map(sightPlaces_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return;
            auto* place = static_cast<Float3*>(mapped.pData);
            for (const auto& sight : sights) {
                *place++ = ToMap(sight.head);
                *place++ = ToMap(sight.chest);
            }

            context_->Unmap(sightPlaces_.Get(), 0);
            const UINT stride = sizeof(Float3), offset = 0;
            context_->OMSetRenderTargets(0, nullptr, depthView_.Get());
            context_->OMSetDepthStencilState(depthInFront_.Get(), 0);
            context_->IASetInputLayout(sightLayout_.Get());
            context_->IASetVertexBuffers(0, 1, sightPlaces_.GetAddressOf(), &stride, &offset);
            context_->VSSetShader(sightVs_.Get(), nullptr, 0);
            context_->PSSetShader(nullptr, nullptr, 0);
            std::vector<SightAsked> round;
            round.reserve(sights.size());
            for (UINT index = 0; index < sights.size(); ++index) {
                constexpr UINT VerticesPerPlace = 6;
                auto query = TakeSightQuery();
                if (!query) continue;
                context_->Begin(query.Get());
                context_->DrawInstanced(VerticesPerPlace, PlacesPerPlayer, 0, index * PlacesPerPlayer);
                context_->End(query.Get());
                round.push_back({sights[index].player, std::move(query)});
            }

            sightRounds_.push_back(std::move(round));
            context_->OMSetRenderTargets(1, drawTarget_.GetAddressOf(), depthView_.Get());
        }

        ComPtr<ID3D11Query> Renderer::TakeSightQuery() {
            ComPtr<ID3D11Query> query;
            if (!spareSightQueries_.empty()) {
                query = std::move(spareSightQueries_.back());
                spareSightQueries_.pop_back();
                return query;
            }

            const D3D11_QUERY_DESC description{D3D11_QUERY_OCCLUSION, 0};
            return SUCCEEDED(device_->CreateQuery(&description, &query)) ? query : nullptr;
        }

        void Renderer::ReadSights() {
            while (context_ && !sightRounds_.empty()) {
                const auto& round = sightRounds_.front();
                std::vector<int> seen;
                for (const auto& asked : round) {
                    UINT64 samples = 0;
                    if (context_->GetData(asked.query.Get(), &samples, sizeof(samples), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) return;
                    if (samples) seen.push_back(asked.player);
                }
                seenPlayers_ = std::move(seen);
                for (auto& asked : sightRounds_.front())
                    spareSightQueries_.push_back(std::move(asked.query));
                sightRounds_.pop_front();
            }
        }

        void Renderer::UploadProjectiles(std::span<const ShotShape> shots) {
            projectilesPending_ = false;
            for (const auto& shot : shots) {
                if (!shot.projectile && !shot.chain) continue;
                const auto mesh = shot.chain ? ChampionAssets::ReadChain(shot.chain) : ChampionAssets::ReadProjectile(shot.projectile, shot.projectileAssembly);
                if (!mesh) {
                    projectilesPending_ = true;
                    continue;
                }
                GpuProp& gpu = props_[mesh.get()];
                if (gpu.mesh) continue;
                gpu.mesh = mesh;
                gpu.vertices = D3D11Util::CreateImmutableBuffer(device_.Get(), mesh->vertices.data(), mesh->vertices.size() * sizeof(MapScene::Vertex), D3D11_BIND_VERTEX_BUFFER);
                gpu.indices = D3D11Util::CreateImmutableBuffer(device_.Get(), mesh->indices.data(), mesh->indices.size() * sizeof(std::uint32_t), D3D11_BIND_INDEX_BUFFER);
                if (!mesh->images.empty()) gpu.view = CreateImageView(device_.Get(), mesh->images.front(), true);
                dirty_ = true;
            }
        }

        Renderer::GpuPiece Renderer::UploadPieceMesh(const ChampionAssets::PieceMesh& mesh) {
            GpuPiece gpu;
            gpu.vertices = D3D11Util::CreateImmutableBuffer(device_.Get(), mesh.vertices.data(), mesh.vertices.size() * sizeof(MapScene::Vertex), D3D11_BIND_VERTEX_BUFFER);
            gpu.indices = D3D11Util::CreateImmutableBuffer(device_.Get(), mesh.indices.data(), mesh.indices.size() * sizeof(std::uint32_t), D3D11_BIND_INDEX_BUFFER);
            for (const auto& image : mesh.images)
                gpu.views.push_back(CreateImageView(device_.Get(), image, true));
            gpu.sections = mesh.sections;
            gpu.indexCount = static_cast<UINT>(mesh.indices.size());
            for (const auto& vertex : mesh.vertices)
                gpu.reach = (std::max)(gpu.reach, std::sqrt(vertex.position[0] * vertex.position[0] + vertex.position[1] * vertex.position[1] + vertex.position[2] * vertex.position[2]));
            return gpu;
        }

        void Renderer::UploadPieces(std::span<const Piece> pieces) {
            for (const auto& piece : pieces)
                for (const auto& mesh : {piece.body, piece.barrier}) {
                    if (!mesh) continue;
                    GpuPiece& gpu = pieceMeshes_[mesh.get()];
                    if (gpu.mesh) continue;
                    gpu = UploadPieceMesh(*mesh);
                    gpu.mesh = mesh;
                    dirty_ = true;
                }
        }

        const Renderer::GpuPiece* Renderer::GpuOf(const std::shared_ptr<const ChampionAssets::PieceMesh>& mesh) const {
            const auto gpu = mesh ? pieceMeshes_.find(mesh.get()) : pieceMeshes_.end();
            return gpu != pieceMeshes_.end() && gpu->second.vertices && gpu->second.indices ? &gpu->second : nullptr;
        }

        void Renderer::DrawPieceSections(const GpuPiece& gpu, UINT instance, bool images) {
            const UINT strides[2] = {sizeof(MapScene::Vertex), sizeof(PropInstance)}, offsets[2] = {0, 0};
            ID3D11Buffer* const buffers[2] = {gpu.vertices.Get(), pieceInstances_.Get()};
            context_->IASetVertexBuffers(0, 2, buffers, strides, offsets);
            context_->IASetIndexBuffer(gpu.indices.Get(), DXGI_FORMAT_R32_UINT, 0);
            for (const auto& section : gpu.sections) {
                ID3D11ShaderResourceView* view = images && section.image >= 0 && static_cast<std::size_t>(section.image) < gpu.views.size() ? gpu.views[section.image].Get() : nullptr;
                if (images) {
                    context_->PSSetShader(view ? propImagePs_.Get() : propFlatPs_.Get(), nullptr, 0);
                    context_->PSSetShaderResources(0, 1, &view);
                }
                context_->DrawIndexedInstanced(section.indexCount, 1, section.firstIndex, 0, instance);
                modelDraws_ += 1;
                modelTriangles_ += section.indexCount / 3;
            }
        }

        void Renderer::DrawPieces(std::span<const Piece> pieces, std::span<const Bubble> bubbles) {
            constexpr float SeeThroughLeast = 0.14f, SeeThroughMost = 0.5f, BubbleLeast = 0.1f, BubbleMost = 0.4f, MarkerAlpha = 0.35f;
            const auto withAlpha = [](ImU32 color, float alpha) { return (color & 0x00ffffffu) | (static_cast<ImU32>(std::lround(std::clamp(alpha, 0.0f, 1.0f) * 255)) << 24); };
            solidPieces_.clear();
            seeThrough_.clear();
            pieceScratch_.clear();
            for (const auto& piece : pieces) {
                const GpuPiece* body = GpuOf(piece.body);
                const GpuPiece* barrier = GpuOf(piece.barrier);
                if (body) {
                    solidPieces_.push_back({body, static_cast<UINT>(pieceScratch_.size()), piece.where, piece.outline});
                    pieceScratch_.push_back(PieceInstance(piece.where, piece.yaw, piece.pitch, piece.roll, piece.scale, piece.color, piece.tall));
                } else if (outlines_ && !piece.body && !piece.barrier) {
                    // A faint marker keeps to its size, whatever the deployable's scale.
                    seeThrough_.push_back({&marker_, static_cast<UINT>(pieceScratch_.size())});
                    pieceScratch_.push_back(PieceInstance(piece.where, piece.yaw, 0, 0, 1, withAlpha(piece.color, MarkerAlpha)));
                }
                if (barrier) {
                    seeThrough_.push_back({barrier, static_cast<UINT>(pieceScratch_.size())});
                    pieceScratch_.push_back(PieceInstance(piece.where, piece.yaw, piece.pitch, piece.roll, piece.scale, withAlpha(piece.color, SeeThroughLeast + (SeeThroughMost - SeeThroughLeast) * piece.strength)));
                }
            }
            for (const auto& bubble : bubbles) {
                seeThrough_.push_back({&sphere_, static_cast<UINT>(pieceScratch_.size())});
                pieceScratch_.push_back(PieceInstance(bubble.center, 0, 0, 0, bubble.radius * MetresPerUnit, withAlpha(bubble.color, BubbleLeast + (BubbleMost - BubbleLeast) * bubble.strength)));
            }
            if (pieceScratch_.empty()) return;
            const UINT bytes = static_cast<UINT>(pieceScratch_.size() * sizeof(PropInstance));
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (!EnsureDynamicBuffer(pieceInstances_, pieceCapacity_, bytes, D3D11_BIND_VERTEX_BUFFER) || FAILED(context_->Map(pieceInstances_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
                solidPieces_.clear();
                seeThrough_.clear();
                return;
            }

            std::memcpy(mapped.pData, pieceScratch_.data(), bytes);
            context_->Unmap(pieceInstances_.Get(), 0);
            if (solidPieces_.empty()) return;
            context_->IASetInputLayout(propLayout_.Get());
            context_->VSSetShader(propVs_.Get(), nullptr, 0);
            context_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
            for (const auto& placed : solidPieces_) {
                context_->OMSetDepthStencilState(depthWriteMarked_.Get(), PieceStencilOf(placed.instance));
                WriteModelLight(LightAt(placed.where, MapLight::Receiver::Placed), {}, {}, {});
                DrawPieceSections(*placed.gpu, placed.instance, true);
            }
        }

        void Renderer::DrawSeeThrough() {
            if (seeThrough_.empty()) return;
            context_->IASetInputLayout(propLayout_.Get());
            context_->VSSetShader(propVs_.Get(), nullptr, 0);
            context_->OMSetBlendState(blend_.Get(), nullptr, 0xffffffff);
            context_->PSSetShader(pieceTintPs_.Get(), nullptr, 0);
            for (const auto& placed : seeThrough_) {
                context_->OMSetDepthStencilState(tintOnce_.Get(), PieceStencilOf(placed.instance));
                DrawPieceSections(*placed.gpu, placed.instance, false);
            }

            context_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        }

        const Renderer::GpuProp* Renderer::PropOf(const ShotShape& shot) const {
            if (!shot.projectile && !shot.chain) return nullptr;
            const auto mesh = shot.chain ? ChampionAssets::ReadChain(shot.chain) : ChampionAssets::ReadProjectile(shot.projectile, shot.projectileAssembly);
            const auto gpu = mesh ? props_.find(mesh.get()) : props_.end();
            return gpu != props_.end() && gpu->second.vertices && gpu->second.indices ? &gpu->second : nullptr;
        }

        void Renderer::DrawShots(std::span<const ShotShape> shots) {
            propScratch_.clear();
            for (const auto& shot : shots) {
                const GpuProp* prop = PropOf(shot);
                if (!prop) continue;
                const Float3 from = ToMap(shot.from), to = ToMap(shot.to);
                if (shot.chain) {
                    const auto& reach = prop->mesh->reach;
                    const auto triangles = std::upper_bound(reach.begin(), reach.end(), std::sqrt(Dot(from - to, from - to))) - reach.begin();
                    if (triangles) propScratch_.push_back({prop, PropFacing(to, from - to, PieceRadius, shot.color), static_cast<UINT>(triangles * 3)});
                } else {
                    constexpr float FullTurn = 6.2831853f;
                    const auto& mesh = *prop->mesh;
                    const float turn = mesh.turnSeconds > 0 ? -FullTurn * std::fmod(shot.age / mesh.turnSeconds, 1.0f) : 0;
                    propScratch_.push_back({prop, PropFacing(to, to - from, mesh.radius, shot.color, turn, mesh.turnsFlat), static_cast<UINT>(mesh.indices.size()), shot.outline});
                }
            }
            if (!propScratch_.empty()) DrawProps();
        }

        void Renderer::DrawProps() {
            std::stable_sort(propScratch_.begin(), propScratch_.end(), [](const PlacedProp& a, const PlacedProp& b) { return std::less<>()(a.prop, b.prop) || (a.prop == b.prop && a.indexCount < b.indexCount); });
            const UINT bytes = static_cast<UINT>(propScratch_.size() * sizeof(PropInstance));
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (!EnsureDynamicBuffer(propInstances_, propCapacity_, bytes, D3D11_BIND_VERTEX_BUFFER) || FAILED(context_->Map(propInstances_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return;
            auto* instance = static_cast<PropInstance*>(mapped.pData);
            for (const auto& placed : propScratch_)
                *instance++ = placed.instance;
            context_->Unmap(propInstances_.Get(), 0);
            context_->IASetInputLayout(propLayout_.Get());
            context_->VSSetShader(propVs_.Get(), nullptr, 0);
            context_->OMSetDepthStencilState(depthWrite_.Get(), 0);
            context_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
            WriteModelLight(ThrownLight(), {}, {}, {});
            for (std::size_t first = 0; first < propScratch_.size();) {
                const GpuProp& prop = *propScratch_[first].prop;
                const UINT indexCount = propScratch_[first].indexCount;
                std::size_t last = first;
                while (last < propScratch_.size() && propScratch_[last].prop == &prop && propScratch_[last].indexCount == indexCount)
                    ++last;
                ID3D11ShaderResourceView* view = prop.view.Get();
                context_->PSSetShader(view ? propImagePs_.Get() : propFlatPs_.Get(), nullptr, 0);
                context_->PSSetShaderResources(0, 1, &view);
                DrawPropMesh(prop, indexCount, first, last - first);
                first = last;
            }
        }

        void Renderer::DrawPropMesh(const GpuProp& prop, UINT indexCount, std::size_t first, std::size_t count) {
            const UINT strides[2] = {sizeof(MapScene::Vertex), sizeof(PropInstance)}, offsets[2] = {0, 0};
            ID3D11Buffer* const buffers[2] = {prop.vertices.Get(), propInstances_.Get()};
            context_->IASetVertexBuffers(0, 2, buffers, strides, offsets);
            context_->IASetIndexBuffer(prop.indices.Get(), DXGI_FORMAT_R32_UINT, 0);
            context_->DrawIndexedInstanced(indexCount, static_cast<UINT>(count), 0, 0, static_cast<UINT>(first));
            modelDraws_ += 1;
            modelTriangles_ += indexCount / 3 * count;
        }

        bool Renderer::EffectsArrived(std::span<const Effects::Placement> effects) const {
            if (!effectsLoading_) return false;
            const auto loading = std::count_if(effects.begin(), effects.end(), [](const Effects::Placement& placement) { return Effects::Read(placement.system).status == Effects::Status::Loading; });
            return static_cast<std::size_t>(loading) != effectsLoading_;
        }

        EffectsGpu::Renderer& Renderer::EffectsRenderer() {
            if (!effects_) effects_ = std::make_unique<EffectsGpu::Renderer>(device_.Get(), context_.Get(), makeAside_, appliedQuality_.maxAnisotropy);
            return *effects_;
        }

        EffectsGpu::Targets Renderer::EffectsTargets(int width, int height) const {
            return {drawTarget_.Get(), linearTarget_.Get(), depthView_.Get(), depthReadView_.Get(), pictureView_.Get(), static_cast<UINT>(width), static_cast<UINT>(height), floatCopyTarget_.Get(), floatCopyView_.Get(), frameDepthTarget_.Get(), frameDepthView_.Get()};
        }

        void Renderer::KeepSceneDepth(std::span<const Effects::Placement> effects, int width, int height) {
            const bool read = std::any_of(effects.begin(), effects.end(), [](const Effects::Placement& placement) {
                if (!placement.foreground) return false;
                const auto system = Effects::Read(placement.system).system;
                return system && system->look && std::any_of(system->look->shadings.begin(), system->look->shadings.end(), [](const EffectLook::Shading& shading) { return shading.readsFrameDepth; });
            });
            if (!read) return;
            EffectsRenderer().KeepDepth(EffectsTargets(width, height));
            context_->RSSetState(raster_.Get());
        }

        void Renderer::SimulateEffects(const EyeFrame& eye, std::span<const Effects::Placement> effects, float aspect, double clock, bool drawsHands) {
            const EffectsGpu::View view = EffectsView(eye, aspect, clock);
            if (simulation_ && effects.data() == lastEffects_.data() && view == simulatedView_ && drawsHands == simulatedHands_) return;
            simulation_.reset();
            simulatedView_ = view;
            simulatedHands_ = drawsHands;
            effectsLoading_ = 0;
            simulated_.clear();
            for (EffectsGpu::Share& share : effectShares_)
                share.Clear();
            for (const auto& placement : effects) {
                const EffectPass pass = placement.foreground ? EffectPass::Lens : placement.onHands ? EffectPass::Hands : EffectPass::World;
                if (pass == EffectPass::Hands && !drawsHands) continue;
                auto loaded = Effects::Read(placement.system);
                if (loaded.status == Effects::Status::Loading) ++effectsLoading_;
                // Decals went onto the map with it (DrawLookOver).
                if (loaded.system && !loaded.system->decal) simulated_.push_back({&placement, std::move(loaded.system), pass});
            }

            // Bursts just begun take the longest, and one begun last would be waited for.
            constexpr float JustBegun = 2;
            simulationOrder_.resize(simulated_.size());
            std::iota(simulationOrder_.begin(), simulationOrder_.end(), 0u);
            std::ranges::partition(simulationOrder_, [this](std::uint32_t index) { return simulated_[index].placement->age < JustBegun; });

            // The frame's eye is in the map's metres.
            const Effects::Eye seenFrom{{eye.eye.x / MetresPerUnit, eye.eye.z / MetresPerUnit, eye.eye.y / MetresPerUnit}, {-eye.back.x, -eye.back.z, -eye.back.y}};
            // The game's test has no near plane (FSceneView::Initialize).
            const Frustum frustum(view.worldToClip, false);
            simulation_ = std::make_unique<Crew::Job>(simulated_.size(), [this, seenFrom, view, frustum, light = light_, linear = linearTarget_ != nullptr](std::size_t index, std::size_t hand) {
                SimulatedEffect& effect = simulated_[simulationOrder_[index]];
                if (effect.pass == EffectPass::World) {
                    const auto bounds = Effects::BoundsOf(*effect.system, *effect.placement);
                    if (bounds && !frustum.Sees(Math::ToMap({bounds->center.x, bounds->center.y, bounds->center.z}), Math::ToMap({bounds->half.x, bounds->half.y, bounds->half.z}))) return;
                }
                EffectsGpu::Share& share = effectShares_[hand];
                auto& batches = share.frame.batches;
                effect.share = &share;
                effect.firstBatch = static_cast<std::uint32_t>(batches.size());
                Effects::Simulate(*effect.system, *effect.placement, &seenFrom, share.frame, &keptParticles_);
                effect.endBatch = static_cast<std::uint32_t>(batches.size());
                const auto& look = effect.system->look;
                if (look && std::ranges::any_of(look->shadings, [](const EffectLook::Shading& shading) { return shading.ambientRegister >= 0; })) {
                    const auto ambient = AmbientAt(light.get(), effect.placement->at);
                    for (Effects::Batch& batch : std::span(batches).subspan(effect.firstBatch))
                        batch.ambient = ambient;
                }
                // The passes differ in their near and far planes alone, which nothing prepared goes by.
                EffectsGpu::Prepare(share, view, linear);
            });
        }

        std::array<float, 3> Renderer::AmbientAt(const MapLight::Field* field, const Effects::Vec3& at) {
            // A lit material takes one colour for all the light around it: the sky's average and half the main light, as a
            // surface facing it at an angle gets.
            constexpr float SkyAverage = 0.886228f, MainShare = 0.5f;
            const MapLight::Light light = field ? field->At({at.x, at.y, at.z}, MapLight::Receiver::Placed) : MapLight::Plain();
            std::array<float, 3> ambient{};
            for (std::size_t c = 0; c < 3; ++c)
                ambient[c] = light.harmonics[0][c] * SkyAverage + light.color[c] * MainShare;
            return ambient;
        }

        void Renderer::DrawEffects(const EyeFrame& scene, int width, int height, EffectPass pass) {
            StageProbe::Mark(context_.Get(), "effects-simulate");
            effectBatches_.clear();
            if (pass == EffectPass::World) effectSystems_.clear();

            EyeFrame eye = scene;
            if (pass != EffectPass::World) {
                eye.nearPlane = HandsNearPlane;
                eye.farPlane = HandsFarPlane;
            }

            EffectsGpu::View view = EffectsView(eye, static_cast<float>(width) / static_cast<float>(height), clock_);
            if (pass == EffectPass::Lens) {
                // Those of the depth they read, which was kept before the hands.
                view.nearPlane = scene.nearPlane;
                view.farPlane = scene.farPlane;
            }

            bool readsPicture = false;
            for (SimulatedEffect& effect : simulated_) {
                if (effect.pass != pass) continue;
                for (std::uint32_t batch = effect.firstBatch; batch < effect.endBatch; ++batch)
                    effectBatches_.push_back({effect.share, batch});
                if (const auto& look = effect.system->look; look && effect.firstBatch < effect.endBatch) readsPicture = readsPicture || std::any_of(look->shadings.begin(), look->shadings.end(), [](const EffectLook::Shading& shading) { return shading.sceneColorSlot != 0; });
                if (std::find(effectSystems_.begin(), effectSystems_.end(), effect.system) == effectSystems_.end()) effectSystems_.push_back(std::move(effect.system));
            }
            if (effectBatches_.empty()) return;
            StageProbe::Mark(context_.Get(), "effects-draw");
            EffectsGpu::Targets targets = EffectsTargets(width, height);
            targets.overScene = pass == EffectPass::Lens;
            if (readsPicture) {
                CopyPicture();
                targets.sceneColor = behindLinearView_.Get();
            }
            EffectsGpu::Renderer& renderer = EffectsRenderer();
            renderer.Draw(effectBatches_, effectSystems_, view, targets);
            modelDraws_ += renderer.DrawsLastTime();
            modelTriangles_ += renderer.QuadsLastTime() * 2;
        }

        const Renderer::GpuBody* Renderer::WholeOnGpu(const std::shared_ptr<const ChampionModel::Body>& mesh) const {
            const auto gpu = bodies_.find(mesh.get());
            return gpu != bodies_.end() && gpu->second.ready ? &gpu->second : nullptr;
        }

        void Renderer::ReleaseMap() {
            requestedMap_.clear();
            simulation_.reset();
            keptParticles_.Clear();
            if (plainStarted_) ForgetPlain();
            if (lookStarted_) ForgetLook();
            RetireTargets();
            madeTargets_.reset();
            GameFiles::FreeInBackground(std::move(light_));
            GameFiles::FreeInBackground(std::move(lightWorld_));
            sunsSeen_.clear();
            litPlaces_.clear();
            lookProblem_.clear();
            plainFailed_ = barRunning_ = false;
            barFullAt_ = 0;
            dirty_ = true;
        }

    } // namespace Detail

    namespace {
        using namespace Detail;
        // Never destroyed: releasing graphics objects during process exit can reach an unloaded driver.
        Renderer& Instance() {
            static Renderer* renderer = new Renderer;
            return *renderer;
        }

    } // namespace

    bool Supported() {
        return ProductExtension::GraphicsDevice().renderer == ProductRenderer::D3D11;
    }

    const std::string& GameLookProblem() {
        return Instance().LookProblem();
    }

    bool NewPictureDue() {
#ifndef _WIN32
        // The browser asks for a frame once per refresh of the screen the page is on. Timing them here as well held
        // the old picture whenever a frame came late and the next one on time.
        return true;
#else
        static LONGLONG lastPicture = 0;
        LARGE_INTEGER now, frequency;
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&frequency);
        // A tenth under the refresh, so timer noise can't skip a frame that arrives right on it.
        const double shortestGap = Runtime::MonitorRefreshSeconds() * 0.9 * static_cast<double>(frequency.QuadPart);
        if (static_cast<double>(now.QuadPart - lastPicture) < shortestGap) return false;
        lastPicture = now.QuadPart;
        return true;
#endif
    }

    Frame Draw(const std::string& map, double clock, const Camera& camera, std::span<const Actor> actors, std::span<const ShotShape> shots, std::span<const Piece> pieces, std::span<const Bubble> bubbles, std::span<const Effects::Placement> effects, ImVec2 size, ImU32 background, const Hands* hands, std::span<const Sight> sights, std::span<const PointLight> lights,
               std::span<const PointState> points, std::span<const MoverState> movers) {
        return Instance().Draw(map, clock, camera, actors, shots, pieces, bubbles, effects, size, background, hands, sights, lights, points, movers);
    }

    void DrawMapAhead(const std::string& map, double clock, const Camera& camera, ImU32 background, std::span<const PointState> points, std::span<const MoverState> movers) {
#ifdef _WIN32
        Instance().DrawMapAhead(map, clock, camera, background, points, movers);
#endif
    }

    void SimulateAhead(const std::string& map, double clock, const Camera& camera, std::span<const Effects::Placement> effects, bool hands) {
        Instance().SimulateAhead(map, clock, camera, effects, hands);
    }

    std::optional<bool> CanBeSeen(int player) {
        return Instance().CanBeSeen(player);
    }

    void ForgetSights() {
        Instance().ForgetSights();
    }

    void KeepReady(Readied wanted) {
        Instance().KeepReady(std::move(wanted));
    }

    void UploadAhead(std::span<const std::shared_ptr<const ChampionModel::Body>> bodies) {
        Instance().UploadAhead(bodies);
    }

    void ReleaseMatch() {
        Instance().ReleaseMatch();
    }

    void OnPresent() {
        // Compiled from the game's first frame on, as the first picture would wait half a second for them.
        if (ProductExtension::GraphicsDevice().renderer == ProductRenderer::D3D11) ShadersCompiledAway();
        Instance().OnPresent();
    }
} // namespace MatchLedger::FightView
