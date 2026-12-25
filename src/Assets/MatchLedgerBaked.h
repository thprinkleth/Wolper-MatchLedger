#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>
#include "Assets/MatchLedgerGameFiles.h"
#include "Support/MatchLedgerBlob.h"

// What a load makes of the game's files, kept on disk (GameFiles::KeepBaked) so that the next load of the same thing
// reads it back in place of asking the tool and working it out again. Only what depends on nothing but the game's
// files and its key is kept: no number or pointer that means something only in this run.
namespace MatchLedger::Baked {
    // Raised whenever a load would make something else of the same game files than it did, or a kept struct's fields
    // change places: what was kept until then is left behind. A field added, taken out or made another type needs no
    // raise, as each type is kept under its shape (Blob::Shape).
    inline constexpr std::uint32_t Edition = 11;

    namespace Detail {
        template<typename T>
        concept Listed = requires(const T& list) {
            list.data();
            list.size();
        };

        template<typename T>
        inline constexpr bool IsOptional = false;

        template<typename T>
        inline constexpr bool IsOptional<std::optional<T>> = true;

        // Field by field, never a struct's own bytes: the gaps between its fields hold anything.
        template<typename T>
        void AddPart(std::string& key, const T& part) {
            if constexpr (std::is_arithmetic_v<T> || std::is_enum_v<T>) {
                key.append(reinterpret_cast<const char*>(&part), sizeof(part));
            } else if constexpr (IsOptional<T>) {
                AddPart(key, part.has_value());
                if (part) AddPart(key, *part);
            } else if constexpr (Listed<T>) {
                AddPart(key, part.size());
                for (std::size_t i = 0; i < part.size(); ++i)
                    AddPart(key, part.data()[i]);
            } else {
                static_assert(std::is_aggregate_v<T>, "A key part is a number, a string, a list or a plain struct of them.");
                Blob::Detail::WithFields(part, [&key](const auto&... fields) { (AddPart(key, fields), ...); });
            }
        }

        // The key a T is kept under: no build finds what another kept of a T it would lay out differently.
        template<typename T>
        std::string KeyOf(std::string key) {
            AddPart(key, Edition);
            AddPart(key, Blob::Shape<T>());
            return key;
        }
    } // namespace Detail

    // The key of one thing kept: its kind, and everything that decides what it comes out as.
    template<typename... Parts>
    std::string Key(std::string_view kind, const Parts&... parts) {
        std::string key;
        Detail::AddPart(key, kind);
        (Detail::AddPart(key, parts), ...);
        return key;
    }

    // Made as a load starts. False once the tool has since refused anything for a reason that passes (GameFiles::
    // PassingRefusals): what the load made may then be less than the game's files hold, and isn't kept. What a load
    // makes of a refusal that stays, as of a missing file, is the same every time and is kept.
    class Steady {
    public:
        explicit operator bool() const {
            return refusals_ == GameFiles::PassingRefusals();
        }

    private:
        unsigned refusals_ = GameFiles::PassingRefusals();
    };

    // Null when it isn't kept, or was kept cut short. The caller's own, to take apart as it likes.
    template<typename T>
    std::shared_ptr<T> Find(const std::string& key) {
        auto value = std::make_shared<T>();
        const bool found = GameFiles::FindBaked(Detail::KeyOf<T>(key), [&value](std::span<const std::uint8_t> bytes) {
            Blob::Reader in(bytes);
            return Blob::Read(in, *value) && in.Left() == 0;
        });
        return found ? value : nullptr;
    }

    template<typename T>
    void Keep(std::string key, std::shared_ptr<const T> value) {
        if (value) GameFiles::KeepBaked(Detail::KeyOf<T>(std::move(key)), [value = std::move(value)](std::size_t ahead) { return Blob::Bytes(*value, ahead); });
    }

    // A value from where it is kept, else as `fill` makes it, which is then kept while the load stayed steady. What
    // `fill` leaves of a read that failed is kept like any other.
    template<typename T, typename Fill>
    std::shared_ptr<const T> Kept(const std::string& key, const Fill& fill) {
        if (auto known = Find<T>(key)) return known;
        const Steady steady;
        auto value = std::make_shared<T>();
        fill(*value);
        if (steady) Keep<T>(key, value);
        return value;
    }

    // What a load came to when that may be nothing, which is kept too, so that nothing isn't looked for again.
    template<typename T>
    struct Maybe {
        std::shared_ptr<const T> value;
    };

    template<typename T>
    void KeepMaybe(std::string key, std::shared_ptr<const T> value) {
        Keep(std::move(key), std::make_shared<const Maybe<T>>(Maybe<T>{std::move(value)}));
    }
} // namespace MatchLedger::Baked
