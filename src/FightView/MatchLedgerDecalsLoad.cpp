#include "FightView/MatchLedgerEffectsInternal.h"

#include <algorithm>
#include <cstdlib>
#include <set>
#include "Support/MatchLedgerUpkQuery.h"

namespace MatchLedger::Effects::Detail {
    namespace {
        // The file a material lies in, empty for none.
        std::string PackageOf(const Call& call, const std::string& material) {
            if (material.empty()) return {};
            for (const char* objectClass : {"MaterialInstanceConstant", "MaterialInstanceTimeVarying", "DecalMaterial", "Material"})
                if (auto found = UpkQuery::FindObjectSoft(call, material, objectClass)) return std::move(found->package);
            return {};
        }

        std::optional<Decal> DecalNamed(const std::string& name) {
            std::vector<std::string> parts(1);
            for (const char c : name.substr(DecalPrefix.size())) {
                if (c == '|') {
                    parts.emplace_back();
                } else {
                    parts.back().push_back(c);
                }
            }
            if (parts.size() != 11 && parts.size() != 12) return std::nullopt;
            const auto number = [&parts](std::size_t part) { return std::strtof(parts[part].c_str(), nullptr); };
            Decal decal;
            decal.width = number(0);
            decal.height = number(1);
            decal.thickness = number(2);
            decal.lifetime = number(3);
            decal.fadeOut = number(4);
            decal.attached = number(5) != 0;
            decal.surfaceColor = number(6) != 0;
            decal.material = parts[7];
            decal.owner = parts[8];
            decal.friendly = parts[9];
            decal.enemy = parts[10];
            decal.flat = parts.size() == 12;
            return decal;
        }
    } // namespace

    std::string DecalName(const Decal& decal) {
        std::string name(DecalPrefix);
        for (const float number : {decal.width, decal.height, decal.thickness, decal.lifetime, decal.fadeOut, decal.attached ? 1.0f : 0.0f, decal.surfaceColor ? 1.0f : 0.0f})
            name += std::to_string(number) + '|';
        name += decal.material + '|' + decal.owner + '|' + decal.friendly + '|' + decal.enemy;
        // Kept loads hold the names of the others, which must stay as they are.
        return decal.flat ? name + "|flat" : name;
    }

    std::optional<DecalFiles> ReadDecal(const Call& call, const std::string& name, int materialQuality) {
        auto decal = DecalNamed(name);
        if (!decal || decal->width <= 0 || decal->height <= 0) return std::nullopt;
        DecalFiles files;
        std::map<std::string, std::string> packageOf; // By material.
        for (const std::string* material : {&decal->material, &decal->owner, &decal->friendly, &decal->enemy})
            if (!packageOf.contains(*material)) packageOf[*material] = PackageOf(call, *material);

        // For each Relation, whom the game shows their friends' version where they have none of their own.
        for (const std::string* version : {&decal->owner, &decal->friendly, &decal->enemy}) {
            EffectLook::Wanted wanted;
            wanted.material = version->empty() ? decal->friendly : *version;
            wanted.package = packageOf[wanted.material];
            wanted.rowMaterial = decal->material;
            wanted.rowPackage = packageOf[decal->material];
            wanted.reach = decal->thickness / 2;
            wanted.ofMesh = decal->flat;
            wanted.factories = EffectLook::Bit(EffectLook::Factory::Decal);
            files.wanted.push_back(std::move(wanted));
        }

        std::map<std::string, std::vector<std::string>> inPackage;
        for (const auto& [material, package] : packageOf)
            if (!package.empty()) inPackage[package].push_back(material);
        if (inPackage.empty()) return std::nullopt;
        files.package = inPackage.begin()->first;
        for (const auto& [package, materials] : inPackage) {
            files.startup = EffectLook::Prefetch(call, package, materials, materialQuality, files.startup);
            call("package.close", {{"path", package}});
        }
        files.decal = std::move(*decal);
        return files;
    }

    std::shared_ptr<const System> BuildDecal(const DecalFiles& files, const Limits& limits) {
        auto system = std::make_shared<System>();
        system->look = EffectLook::Read(files.package, files.wanted, files.startup, limits.textures, limits.materialQuality);
        const auto drawn = [](const EffectLook::Material& material) { return material.shadings[static_cast<std::size_t>(EffectLook::Factory::Decal)] >= 0; };
        if (!system->look || std::none_of(system->look->materials.begin(), system->look->materials.end(), drawn)) return nullptr;
        system->decal = files.decal;
        return system;
    }
} // namespace MatchLedger::Effects::Detail
