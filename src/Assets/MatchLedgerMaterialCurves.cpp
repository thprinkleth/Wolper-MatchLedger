#include "Assets/MatchLedgerMaterialCurves.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>
#include "Assets/MatchLedgerGameShaders.h"
#include "Assets/MatchLedgerPackageObjects.h"

namespace MatchLedger::MaterialCurves {
    using GamePackage::Package;
    using GamePackage::Reader;
    using PackageObjects::Property;

    namespace {
        void ReadNumber(const Property& property, float& out) {
            if (property.value.size() == sizeof(out)) std::memcpy(&out, property.value.data(), sizeof(out));
        }

        // A float, a vector or a colour.
        void ReadValue(const Property& property, Value& out) {
            if (property.value.size() == sizeof(float)) {
                float number = 0;
                ReadNumber(property, number);
                out.fill(number);
            } else if (property.value.size() <= sizeof(out)) {
                std::memcpy(out.data(), property.value.data(), property.value.size());
            }
        }

        std::string NameIn(const Package& package, const Property& property) {
            Reader reader(property.value);
            return GameShaders::WithoutTrailingSpaces(package.ReadName(reader));
        }

        std::vector<Key> ReadKeys(const Package& package, const Property& curve) {
            std::vector<Key> keys;
            Key key;
            const auto member = [&](const Property& property) {
                if (property.name == "inval") ReadNumber(property, key.in);
                if (property.name == "outval") ReadValue(property, key.out);
                if (property.name == "arrivetangent") ReadValue(property, key.arrive);
                if (property.name == "leavetangent") ReadValue(property, key.leave);
                if (property.name != "interpmode") return;
                const std::string mode = NameIn(package, property);
                key.mode = mode == "cim_linear" ? Key::Mode::Linear : mode == "cim_constant" ? Key::Mode::Constant : Key::Mode::Curve;
            };

            Reader members(curve.value);
            PackageObjects::ReadProperties(package, members, [&](const Property& list) {
                if (list.name == "points") PackageObjects::ReadList(package, list, member, [&] { keys.push_back(std::exchange(key, {})); });
            });
            return keys;
        }

        std::vector<Parameter> ReadParameters(const Package& package, const Property& list) {
            std::vector<Parameter> parameters;
            Parameter parameter;
            bool fromEnd = false;
            const auto member = [&](const Property& property) {
                if (property.name == "parametername") parameter.name = NameIn(package, property);
                if (property.name == "parametervalue") ReadValue(property, parameter.value);
                if (property.name == "parametervaluecurve") parameter.keys = ReadKeys(package, property);
                if (property.name == "cycletime") ReadNumber(property, parameter.cycle);
                if (property.name == "offsettime") ReadNumber(property, parameter.offset);
                if (property.name == "bautoactivate") parameter.active = property.flag;
                if (property.name == "bloop") parameter.loops = property.flag;
                if (property.name == "bnormalizetime") parameter.shareOfCycle = property.flag;
                if (property.name == "boffsetfromend") fromEnd = property.flag;
            };

            PackageObjects::ReadList(package, list, member, [&] {
                // From the end of an instance made in play, whose own length is zero.
                if (std::exchange(fromEnd, false)) parameter.offset = -parameter.offset;
                parameters.push_back(std::exchange(parameter, {}));
            });
            return parameters;
        }
    } // namespace

    Instance Read(const Package& package, const GamePackage::Export& entry, std::span<const std::uint8_t> data) {
        Instance instance;
        bool allActive = false;
        PackageObjects::ReadObjectProperties(package, entry, data, [&](const Property& property) {
            if (property.name == "scalarparametervalues") instance.scalars = ReadParameters(package, property);
            if (property.name == "vectorparametervalues") instance.vectors = ReadParameters(package, property);
            if (property.name == "linearcolorparametervalues") instance.colors = ReadParameters(package, property);
            if (property.name == "bautoactivateall") allActive = property.flag;
        });
        if (!allActive) return instance;
        for (auto* parameters : {&instance.scalars, &instance.vectors, &instance.colors})
            for (Parameter& parameter : *parameters)
                parameter.active = true;
        return instance;
    }

    Value ValueAt(const Parameter& parameter, float age) {
        const auto& keys = parameter.keys;
        if (keys.empty()) return parameter.value;
        float time = age - parameter.offset;
        if (parameter.cycle > 0) {
            if (parameter.loops) time -= std::floor(time / parameter.cycle) * parameter.cycle;
            if (parameter.shareOfCycle) time /= parameter.cycle;
        }
        if (time <= keys.front().in) return keys.front().out;
        if (time >= keys.back().in) return keys.back().out;

        const auto next = std::upper_bound(keys.begin(), keys.end(), time, [](float at, const Key& key) { return at < key.in; });
        const Key &from = next[-1], &to = *next;
        const float span = to.in - from.in;
        if (span <= 0 || from.mode == Key::Mode::Constant) return from.out;
        const float a = (time - from.in) / span, a2 = a * a, a3 = a2 * a;
        Value value{};
        for (std::size_t i = 0; i < value.size(); ++i) {
            if (from.mode == Key::Mode::Linear) {
                value[i] = from.out[i] + (to.out[i] - from.out[i]) * a;
            } else {
                value[i] = (2 * a3 - 3 * a2 + 1) * from.out[i] + (a3 - 2 * a2 + a) * from.leave[i] * span + (3 * a2 - 2 * a3) * to.out[i] + (a3 - a2) * to.arrive[i] * span;
            }
        }
        return value;
    }
} // namespace MatchLedger::MaterialCurves
