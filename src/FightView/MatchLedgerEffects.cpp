#include "FightView/MatchLedgerEffectsInternal.h"

#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Assets/MatchLedgerBaked.h"
#include "Support/MatchLedgerReadersMutex.h"
#include "Support/MatchLedgerText.h"

namespace MatchLedger::Effects {
    namespace {
        using Detail::BuildDecal;
        using Detail::DecalFiles;
        using Detail::DecalPrefix;
        using Detail::Files;
        using Detail::MaterialNamesIn;
        using Detail::Parse;
        using Detail::ReadDecal;
        using Detail::ReadFiles;
        using GameFiles::Call;
        using Text::Lower;

        // FNV-1a.
        std::uint32_t NameSeed(std::string_view name) {
            std::uint32_t hash = 2166136261u;
            for (const char each : name)
                hash = (hash ^ static_cast<unsigned char>(each)) * 16777619u;
            return hash;
        }

        class Service {
        public:
            SystemId Intern(const std::string& name) {
                const std::string lowered = Lower(name);
                {
                    std::shared_lock lock(mutex_);
                    if (const auto known = ids_.find(lowered); known != ids_.end()) return known->second;
                }
                std::scoped_lock lock(mutex_);
                const auto [entry, added] = ids_.try_emplace(lowered, static_cast<SystemId>(names_.size() + 1));
                if (added) names_.push_back(entry->first);
                return entry->second;
            }

            std::optional<std::string> NameOf(SystemId id) {
                std::shared_lock lock(mutex_);
                if (id <= 0 || static_cast<std::size_t>(id) > names_.size()) return std::nullopt;
                return names_[id - 1];
            }

            void Request(SystemId id, GameFiles::Priority priority) {
                if (Read(id).status != Status::Loading) return;
                std::scoped_lock lock(mutex_);
                if (id <= 0 || static_cast<std::size_t>(id) > names_.size()) return;
                const std::string key = "effect " + std::to_string(generation_) + " " + std::to_string(id);
                if (!entries_.try_emplace(id).second) {
                    if (const auto waiting = waiting_.find(id); waiting != waiting_.end() && priority < waiting->second) {
                        waiting->second = priority;
                        GameFiles::Promote(key, priority);
                    }
                    return;
                }
                waiting_[id] = priority;
                GameFiles::Run([this, id, name = names_[id - 1], generation = generation_, limits = limits_](const Call& call) { Load(call, id, name, generation, limits); }, priority, "Loading effects", key);
            }

            bool SetLimits(const Limits& limits) {
                std::scoped_lock lock(mutex_);
                return std::exchange(limits_, limits) != limits;
            }

            Loaded Read(SystemId id) {
                std::shared_lock lock(mutex_);
                const auto found = entries_.find(id);
                return found == entries_.end() ? Loaded{} : found->second;
            }

            void Release() {
                struct Retired {
                    decltype(entries_) entries;
                    decltype(waiting_) waiting;
                };
                auto retired = std::make_shared<Retired>();
                {
                    std::scoped_lock lock(mutex_);
                    ++generation_;
                    retired->entries.swap(entries_);
                    retired->waiting.swap(waiting_);
                }
                GameFiles::FreeInBackground(std::move(retired));
            }

        private:
            bool Current(unsigned generation) {
                std::scoped_lock lock(mutex_);
                return generation == generation_;
            }

            // A job that has started can no longer be brought forward. The priority it started at, none once released.
            std::optional<GameFiles::Priority> Start(SystemId id, unsigned generation) {
                std::scoped_lock lock(mutex_);
                if (generation != generation_) return std::nullopt;
                const auto waiting = waiting_.find(id);
                if (waiting == waiting_.end()) return GameFiles::Priority::Effects;
                const GameFiles::Priority priority = waiting->second;
                waiting_.erase(waiting);
                return priority;
            }

            void Publish(SystemId id, unsigned generation, std::shared_ptr<const System> system) {
                std::scoped_lock lock(mutex_);
                if (generation == generation_) entries_[id] = {system ? Status::Ready : Status::Missing, std::move(system), NameSeed(names_[id - 1])};
            }

            void Load(const Call& call, SystemId id, const std::string& name, unsigned generation, const Limits& limits) {
                const auto priority = Start(id, generation);
                if (!priority) return;
                const std::string kept = Baked::Key("effect", name, limits);
                if (const auto known = Baked::Find<Baked::Maybe<System>>(kept)) return Publish(id, generation, known->value);
                const Baked::Steady steady;
                // A system a picture shows now is built ahead of the work waiting aside: tens of milliseconds against a
                // champion's bake of hundreds.
                const auto aside = *priority == GameFiles::Priority::ShownEffects ? &GameFiles::RunAsideFirst : &GameFiles::RunAside;
                if (name.starts_with(DecalPrefix)) {
                    if (!limits.decals) return Publish(id, generation, nullptr);
                    std::optional<DecalFiles> decal;
                    try {
                        decal = ReadDecal(call, name, limits.materialQuality);
                    } catch (const std::exception&) {
                    }
                    if (!decal) return PublishMissing(id, generation, kept, steady);
                    aside([this, id, generation, kept, steady, decal = std::make_shared<DecalFiles>(std::move(*decal)), limits] {
                        if (!Current(generation)) return;
                        std::shared_ptr<const System> system;
                        try {
                            system = BuildDecal(*decal, limits);
                            if (steady) Baked::KeepMaybe(kept, system);
                        } catch (const std::exception&) {
                        }
                        Publish(id, generation, std::move(system));
                    });
                    return;
                }
                std::optional<Files> files;
                try {
                    files = ReadFiles(call, name, limits.particleLodBias);
                } catch (const std::exception&) {
                    // Missing: the shot keeps its plain shape.
                }
                if (!files) return PublishMissing(id, generation, kept, steady);
                std::shared_ptr<const EffectLook::Fetched> startup;
                try {
                    startup = EffectLook::Prefetch(call, files->package, MaterialNamesIn(*files), limits.materialQuality);
                } catch (const std::exception&) {
                }
                aside([this, id, generation, kept, steady, files = std::make_shared<Files>(std::move(*files)), startup, limits] {
                    if (!Current(generation)) return;
                    std::shared_ptr<const System> system;
                    try {
                        system = Parse(*files, startup, limits);
                        if (steady) Baked::KeepMaybe(kept, system);
                    } catch (const std::exception&) {
                    }
                    Publish(id, generation, std::move(system));
                });
            }

            void PublishMissing(SystemId id, unsigned generation, const std::string& kept, const Baked::Steady& steady) {
                if (steady) Baked::KeepMaybe<System>(kept, nullptr);
                Publish(id, generation, nullptr);
            }

            ReadersMutex mutex_;
            std::unordered_map<std::string, SystemId> ids_;
            std::vector<std::string> names_;
            std::map<SystemId, Loaded> entries_;
            std::map<SystemId, GameFiles::Priority> waiting_; // Not started yet, at the priority it waits at.
            unsigned generation_ = 0;
            Limits limits_;
        };

        // Never destroyed: waiting jobs point at it.
        Service& Instance() {
            static Service* service = new Service;
            return *service;
        }

    } // namespace

    SystemId Intern(const std::string& name) {
        return Instance().Intern(name);
    }

    SystemId Intern(const std::string& name, std::span<const Parameter> parameters) {
        std::string asked = name;
        for (const Parameter& parameter : parameters)
            asked += (asked.size() == name.size() ? '?' : '&') + std::string(parameter.name) + '=' + std::to_string(parameter.value);
        return Instance().Intern(asked);
    }

    SystemId WithParameters(SystemId system, std::span<const Parameter> parameters) {
        const auto name = Instance().NameOf(system);
        return name ? Intern(name->substr(0, name->find('?')), parameters) : 0;
    }

    std::string NameOf(SystemId system) {
        return Instance().NameOf(system).value_or(std::string());
    }

    SystemId InternDecal(const Decal& decal) {
        return Instance().Intern(Detail::DecalName(decal));
    }

    bool IsDecal(SystemId system) {
        return NameOf(system).starts_with(Detail::DecalPrefix);
    }

    int ShadingOf(const System& system, int material, EffectLook::Factory factory) {
        if (!system.look || material < 0 || static_cast<std::size_t>(material) >= system.materials.size()) return -1;
        const int look = system.materials[static_cast<std::size_t>(material)].look;
        if (look < 0 || static_cast<std::size_t>(look) >= system.look->materials.size()) return -1;
        return system.look->materials[static_cast<std::size_t>(look)].shadings[static_cast<std::size_t>(factory)];
    }

    void Request(const ShotEffects& effects, GameFiles::Priority priority) {
        for (const auto& role : effects.roles)
            Request(role, priority);
        for (const ShotMark& mark : effects.marks)
            Instance().Request(mark.decal.system, priority);
    }

    void Request(std::span<const Placed> systems, GameFiles::Priority priority) {
        for (const auto& placed : systems)
            Instance().Request(placed.system, priority);
    }

    Loaded Read(SystemId id) {
        return Instance().Read(id);
    }

    bool SetLimits(const Limits& limits) {
        return Instance().SetLimits(limits);
    }

    void Release() {
        Instance().Release();
        EffectLook::Forget();
    }

} // namespace MatchLedger::Effects
