#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

// Values to bytes and back, for what is kept on disk between sessions (Baked). A struct needs nothing written for
// it: an aggregate goes field by field, in order, found through structured bindings, so a field added later goes too.
// Strings, containers, optionals, variants and shared pointers go as what they hold, and two shared pointers to one
// object come back as two to one object. A pointer, a view or a callable doesn't compile here. A type that is not an
// aggregate, or holds something that must not be kept, gives its fields itself, in its own namespace:
//     template<typename Archive, typename Self> requires std::same_as<std::remove_const_t<Self>, Mine>
//     void BlobFields(Archive& archive, Self& value) { archive(value.a, value.b); }
// The bytes follow the types as they are built (field order, sizes, padding), so whoever keeps them keeps them under
// Shape<T>(), which another build shares only while it would lay a T out the same way.
namespace MatchLedger::Blob {
    class Writer {
    public:
        // With that many bytes left free ahead of what is written: a multiple of 16, so that runs stay on their boundaries.
        explicit Writer(std::size_t ahead = 0) : bytes_(ahead) {}

        void Bytes(const void* data, std::size_t size) {
            const auto* bytes = static_cast<const std::uint8_t*>(data);
            bytes_.insert(bytes_.end(), bytes, bytes + size);
        }

        // So that a run of values can be read where it lies.
        void Align(std::size_t alignment) {
            bytes_.resize((bytes_.size() + alignment - 1) / alignment * alignment);
        }

        std::vector<std::uint8_t> Take() {
            return std::move(bytes_);
        }

        // The shared objects written so far, by address and type, each with its number.
        std::map<std::pair<const void*, const void*>, std::uint64_t> shared;

    private:
        std::vector<std::uint8_t> bytes_;
    };

    // Reading past the end, or a count the bytes left can't hold, fails every read after it.
    class Reader {
    public:
        explicit Reader(std::span<const std::uint8_t> bytes) : bytes_(bytes) {}

        bool Bytes(void* out, std::size_t size) {
            const std::uint8_t* from = Take(size);
            if (from) std::memcpy(out, from, size);
            return from != nullptr;
        }

        // The next bytes where they lie, null when there are fewer.
        const std::uint8_t* Take(std::size_t size) {
            if (failed_ || size > bytes_.size() - at_) {
                failed_ = true;
                return nullptr;
            }
            const std::uint8_t* from = bytes_.data() + at_;
            at_ += size;
            return from;
        }

        void Align(std::size_t alignment) {
            const std::size_t aligned = (at_ + alignment - 1) / alignment * alignment;
            if (aligned > bytes_.size()) failed_ = true;
            if (!failed_) at_ = aligned;
        }

        std::size_t Left() const {
            return failed_ ? 0 : bytes_.size() - at_;
        }

        void Fail() {
            failed_ = true;
        }

        bool Failed() const {
            return failed_;
        }

        std::vector<std::shared_ptr<void>> shared; // By number.

    private:
        std::span<const std::uint8_t> bytes_;
        std::size_t at_ = 0;
        bool failed_ = false;
    };

    // A struct whose bytes are its whole value though it can't be taken apart here, as one with a C array, says so
    // beside itself, in its own namespace:
    //     void KeptAsBytes(Self*);
    template<typename T>
    concept DeclaredPlain = requires(std::remove_cv_t<T>* value) { KeptAsBytes(value); };

    namespace Detail {
        struct AnyField {
            template<typename T>
            operator T() const;
        };

        template<typename T, typename... Fields>
        constexpr std::size_t FieldCount() {
            if constexpr (requires { T{Fields{}..., AnyField{}}; }) {
                return FieldCount<T, Fields..., AnyField>();
            } else {
                return sizeof...(Fields);
            }
        }

// Ten names with one prefix, and the fields of a struct of `count` handed to visit.
#define MATCH_LEDGER_BLOB_TEN(p) p##0, p##1, p##2, p##3, p##4, p##5, p##6, p##7, p##8, p##9
#define MATCH_LEDGER_BLOB_FIELDS(count, ...) \
    if constexpr (Count == count) {          \
        auto& [__VA_ARGS__] = value;         \
        return visit(__VA_ARGS__);           \
    }
#define MATCH_LEDGER_BLOB_DECADE(tens, ...)                                        \
    MATCH_LEDGER_BLOB_FIELDS(tens##0, __VA_ARGS__)                                 \
    MATCH_LEDGER_BLOB_FIELDS(tens##1, __VA_ARGS__, x0)                             \
    MATCH_LEDGER_BLOB_FIELDS(tens##2, __VA_ARGS__, x0, x1)                         \
    MATCH_LEDGER_BLOB_FIELDS(tens##3, __VA_ARGS__, x0, x1, x2)                     \
    MATCH_LEDGER_BLOB_FIELDS(tens##4, __VA_ARGS__, x0, x1, x2, x3)                 \
    MATCH_LEDGER_BLOB_FIELDS(tens##5, __VA_ARGS__, x0, x1, x2, x3, x4)             \
    MATCH_LEDGER_BLOB_FIELDS(tens##6, __VA_ARGS__, x0, x1, x2, x3, x4, x5)         \
    MATCH_LEDGER_BLOB_FIELDS(tens##7, __VA_ARGS__, x0, x1, x2, x3, x4, x5, x6)     \
    MATCH_LEDGER_BLOB_FIELDS(tens##8, __VA_ARGS__, x0, x1, x2, x3, x4, x5, x6, x7) \
    MATCH_LEDGER_BLOB_FIELDS(tens##9, __VA_ARGS__, x0, x1, x2, x3, x4, x5, x6, x7, x8)

        inline constexpr std::size_t MostFields = 129;

        template<typename T, typename Visit>
        constexpr decltype(auto) WithFields(T& value, Visit&& visit) {
            constexpr std::size_t Count = FieldCount<std::remove_const_t<T>>();
            static_assert(Count < MostFields + 1, "A struct with more fields than WithFields takes apart.");
            if constexpr (Count == 0) return visit();
            MATCH_LEDGER_BLOB_FIELDS(1, x0)
            MATCH_LEDGER_BLOB_FIELDS(2, x0, x1)
            MATCH_LEDGER_BLOB_FIELDS(3, x0, x1, x2)
            MATCH_LEDGER_BLOB_FIELDS(4, x0, x1, x2, x3)
            MATCH_LEDGER_BLOB_FIELDS(5, x0, x1, x2, x3, x4)
            MATCH_LEDGER_BLOB_FIELDS(6, x0, x1, x2, x3, x4, x5)
            MATCH_LEDGER_BLOB_FIELDS(7, x0, x1, x2, x3, x4, x5, x6)
            MATCH_LEDGER_BLOB_FIELDS(8, x0, x1, x2, x3, x4, x5, x6, x7)
            MATCH_LEDGER_BLOB_FIELDS(9, x0, x1, x2, x3, x4, x5, x6, x7, x8)
            MATCH_LEDGER_BLOB_DECADE(1, MATCH_LEDGER_BLOB_TEN(a))
            MATCH_LEDGER_BLOB_DECADE(2, MATCH_LEDGER_BLOB_TEN(a), MATCH_LEDGER_BLOB_TEN(b))
            MATCH_LEDGER_BLOB_DECADE(3, MATCH_LEDGER_BLOB_TEN(a), MATCH_LEDGER_BLOB_TEN(b), MATCH_LEDGER_BLOB_TEN(c))
            MATCH_LEDGER_BLOB_DECADE(4, MATCH_LEDGER_BLOB_TEN(a), MATCH_LEDGER_BLOB_TEN(b), MATCH_LEDGER_BLOB_TEN(c), MATCH_LEDGER_BLOB_TEN(d))
            MATCH_LEDGER_BLOB_DECADE(5, MATCH_LEDGER_BLOB_TEN(a), MATCH_LEDGER_BLOB_TEN(b), MATCH_LEDGER_BLOB_TEN(c), MATCH_LEDGER_BLOB_TEN(d), MATCH_LEDGER_BLOB_TEN(e))
            MATCH_LEDGER_BLOB_DECADE(6, MATCH_LEDGER_BLOB_TEN(a), MATCH_LEDGER_BLOB_TEN(b), MATCH_LEDGER_BLOB_TEN(c), MATCH_LEDGER_BLOB_TEN(d), MATCH_LEDGER_BLOB_TEN(e), MATCH_LEDGER_BLOB_TEN(f))
            MATCH_LEDGER_BLOB_DECADE(7, MATCH_LEDGER_BLOB_TEN(a), MATCH_LEDGER_BLOB_TEN(b), MATCH_LEDGER_BLOB_TEN(c), MATCH_LEDGER_BLOB_TEN(d), MATCH_LEDGER_BLOB_TEN(e), MATCH_LEDGER_BLOB_TEN(f), MATCH_LEDGER_BLOB_TEN(g))
            MATCH_LEDGER_BLOB_DECADE(8, MATCH_LEDGER_BLOB_TEN(a), MATCH_LEDGER_BLOB_TEN(b), MATCH_LEDGER_BLOB_TEN(c), MATCH_LEDGER_BLOB_TEN(d), MATCH_LEDGER_BLOB_TEN(e), MATCH_LEDGER_BLOB_TEN(f), MATCH_LEDGER_BLOB_TEN(g), MATCH_LEDGER_BLOB_TEN(h))
            MATCH_LEDGER_BLOB_DECADE(9, MATCH_LEDGER_BLOB_TEN(a), MATCH_LEDGER_BLOB_TEN(b), MATCH_LEDGER_BLOB_TEN(c), MATCH_LEDGER_BLOB_TEN(d), MATCH_LEDGER_BLOB_TEN(e), MATCH_LEDGER_BLOB_TEN(f), MATCH_LEDGER_BLOB_TEN(g), MATCH_LEDGER_BLOB_TEN(h), MATCH_LEDGER_BLOB_TEN(i))
            MATCH_LEDGER_BLOB_DECADE(10, MATCH_LEDGER_BLOB_TEN(a), MATCH_LEDGER_BLOB_TEN(b), MATCH_LEDGER_BLOB_TEN(c), MATCH_LEDGER_BLOB_TEN(d), MATCH_LEDGER_BLOB_TEN(e), MATCH_LEDGER_BLOB_TEN(f), MATCH_LEDGER_BLOB_TEN(g), MATCH_LEDGER_BLOB_TEN(h), MATCH_LEDGER_BLOB_TEN(i), MATCH_LEDGER_BLOB_TEN(j))
            MATCH_LEDGER_BLOB_DECADE(11, MATCH_LEDGER_BLOB_TEN(a), MATCH_LEDGER_BLOB_TEN(b), MATCH_LEDGER_BLOB_TEN(c), MATCH_LEDGER_BLOB_TEN(d), MATCH_LEDGER_BLOB_TEN(e), MATCH_LEDGER_BLOB_TEN(f), MATCH_LEDGER_BLOB_TEN(g), MATCH_LEDGER_BLOB_TEN(h), MATCH_LEDGER_BLOB_TEN(i), MATCH_LEDGER_BLOB_TEN(j), MATCH_LEDGER_BLOB_TEN(k))
            MATCH_LEDGER_BLOB_DECADE(12, MATCH_LEDGER_BLOB_TEN(a), MATCH_LEDGER_BLOB_TEN(b), MATCH_LEDGER_BLOB_TEN(c), MATCH_LEDGER_BLOB_TEN(d), MATCH_LEDGER_BLOB_TEN(e), MATCH_LEDGER_BLOB_TEN(f), MATCH_LEDGER_BLOB_TEN(g), MATCH_LEDGER_BLOB_TEN(h), MATCH_LEDGER_BLOB_TEN(i), MATCH_LEDGER_BLOB_TEN(j), MATCH_LEDGER_BLOB_TEN(k), MATCH_LEDGER_BLOB_TEN(l))
        }

#undef MATCH_LEDGER_BLOB_DECADE
#undef MATCH_LEDGER_BLOB_FIELDS
#undef MATCH_LEDGER_BLOB_TEN

        template<typename T>
        using FieldsOf = decltype(WithFields(std::declval<T&>(), [](auto&... fields) { return std::tuple<std::remove_cvref_t<decltype(fields)>...>(); }));

        template<typename T>
        constexpr bool Plain();

        template<typename T>
        inline constexpr bool PlainFields = false;

        template<typename... Fields>
        inline constexpr bool PlainFields<std::tuple<Fields...>> = (Plain<Fields>() && ...);

        template<typename T>
        inline constexpr bool IsArray = false;

        template<typename T, std::size_t Size>
        inline constexpr bool IsArray<std::array<T, Size>> = true;

        template<typename T, typename Archive>
        concept GivesFields = requires(Archive& archive, T& value) { BlobFields(archive, value); };

        struct NoArchive {
            template<typename... Fields>
            void operator()(Fields&...) {}
        };

        // Its bytes are its whole value: numbers, and arrays and structs of nothing else.
        template<typename T>
        constexpr bool Plain() {
            if constexpr (std::is_arithmetic_v<T> || std::is_enum_v<T>) {
                return true;
            } else if constexpr (DeclaredPlain<T>) {
                static_assert(std::is_trivially_copyable_v<T>);
                return true;
            } else if constexpr (IsArray<T>) {
                return Plain<typename T::value_type>();
            } else if constexpr (std::is_aggregate_v<T> && std::is_trivially_copyable_v<T> && !GivesFields<T, NoArchive>) {
                return PlainFields<FieldsOf<T>>;
            } else {
                return false;
            }
        }

        // Its address tells a type. Not const: the linker may fold constants that are alike into one.
        template<typename T>
        inline char TypeTag = 0;
    } // namespace Detail

    template<typename T>
    void Write(Writer& out, const T& value);
    template<typename T>
    bool Read(Reader& in, T& value);

    namespace Detail {
        struct Writing {
            Writer& out;
            template<typename... Fields>
            void operator()(const Fields&... fields) {
                (Write(out, fields), ...);
            }
        };

        struct Reading {
            Reader& in;
            template<typename... Fields>
            void operator()(Fields&... fields) {
                (Read(in, fields), ...);
            }
        };

        inline void WriteCount(Writer& out, std::size_t count) {
            const std::uint64_t wide = count;
            out.Bytes(&wide, sizeof(wide));
        }

        inline std::uint64_t ReadNumber(Reader& in) {
            std::uint64_t number = 0;
            in.Bytes(&number, sizeof(number));
            return number;
        }

        // A count of things that each take at least `smallest` bytes.
        inline std::size_t ReadCount(Reader& in, std::size_t smallest) {
            const std::uint64_t count = ReadNumber(in);
            if (count > in.Left() / smallest) {
                in.Fail();
                return 0;
            }
            return static_cast<std::size_t>(count);
        }

        template<typename T>
        void WriteRun(Writer& out, const T* values, std::size_t count) {
            if constexpr (Plain<T>()) {
                out.Align(alignof(T));
                out.Bytes(values, count * sizeof(T));
            } else {
                for (std::size_t i = 0; i < count; ++i)
                    Write(out, values[i]);
            }
        }

        template<typename T>
        void ReadRun(Reader& in, T* values, std::size_t count) {
            if constexpr (Plain<T>()) {
                in.Align(alignof(T));
                in.Bytes(values, count * sizeof(T));
            } else {
                for (std::size_t i = 0; i < count && !in.Failed(); ++i)
                    Read(in, values[i]);
            }
        }

        template<typename T>
        void WriteValue(Writer& out, const T& value) {
            if constexpr (Plain<T>()) {
                out.Bytes(&value, sizeof(T));
            } else if constexpr (GivesFields<const T, Writing>) {
                Writing archive{out};
                BlobFields(archive, value);
            } else {
                static_assert(std::is_aggregate_v<T> && !std::is_polymorphic_v<T>, "Blob can't take this type apart: give it a BlobFields.");
                WithFields(value, Writing{out});
            }
        }

        template<typename T>
        void ReadValue(Reader& in, T& value) {
            if constexpr (Plain<T>()) {
                in.Bytes(&value, sizeof(T));
            } else if constexpr (GivesFields<T, Reading>) {
                Reading archive{in};
                BlobFields(archive, value);
            } else {
                static_assert(std::is_aggregate_v<T> && !std::is_polymorphic_v<T>, "Blob can't take this type apart: give it a BlobFields.");
                WithFields(value, Reading{in});
            }
        }

        inline void WriteValue(Writer& out, const std::string& value) {
            WriteCount(out, value.size());
            out.Bytes(value.data(), value.size());
        }

        inline void ReadValue(Reader& in, std::string& value) {
            const std::size_t size = ReadCount(in, 1);
            const std::uint8_t* from = in.Take(size);
            if (from) value.assign(reinterpret_cast<const char*>(from), size);
        }

        template<typename T>
        void WriteValue(Writer& out, const std::vector<T>& value) {
            WriteCount(out, value.size());
            WriteRun(out, value.data(), value.size());
        }

        template<typename T>
        void ReadValue(Reader& in, std::vector<T>& value) {
            if constexpr (Plain<T>()) {
                const std::size_t count = ReadCount(in, sizeof(T));
                in.Align(alignof(T));
                const std::uint8_t* from = in.Take(count * sizeof(T));
                if (!from) return;
                // Copied straight from where they lie when they lie on T's boundary, which they do in a buffer that starts on one.
                if (reinterpret_cast<std::uintptr_t>(from) % alignof(T) == 0) {
                    value.assign(reinterpret_cast<const T*>(from), reinterpret_cast<const T*>(from) + count);
                } else {
                    value.resize(count);
                    std::memcpy(value.data(), from, count * sizeof(T));
                }
            } else {
                value.resize(ReadCount(in, 1));
                ReadRun(in, value.data(), value.size());
            }
        }

        inline void WriteValue(Writer& out, const std::vector<bool>& value) {
            WriteCount(out, value.size());
            for (const bool each : value) {
                const std::uint8_t byte = each;
                out.Bytes(&byte, 1);
            }
        }

        inline void ReadValue(Reader& in, std::vector<bool>& value) {
            const std::size_t count = ReadCount(in, 1);
            const std::uint8_t* from = in.Take(count);
            if (from) value.assign(from, from + count);
        }

        template<typename T, std::size_t Size>
        void WriteValue(Writer& out, const std::array<T, Size>& value)
            requires(!Plain<T>())
        {
            WriteRun(out, value.data(), Size);
        }

        template<typename T, std::size_t Size>
        void ReadValue(Reader& in, std::array<T, Size>& value)
            requires(!Plain<T>())
        {
            ReadRun(in, value.data(), Size);
        }

        template<typename T>
        void WriteValue(Writer& out, const std::optional<T>& value) {
            Write(out, value.has_value());
            if (value) Write(out, *value);
        }

        template<typename T>
        void ReadValue(Reader& in, std::optional<T>& value) {
            bool has = false;
            Read(in, has);
            value.reset();
            if (has && !in.Failed()) Read(in, value.emplace());
        }

        template<typename First, typename Second>
        void WriteValue(Writer& out, const std::pair<First, Second>& value)
            requires(!Plain<std::pair<First, Second>>())
        {
            Write(out, value.first);
            Write(out, value.second);
        }

        template<typename First, typename Second>
        void ReadValue(Reader& in, std::pair<First, Second>& value)
            requires(!Plain<std::pair<First, Second>>())
        {
            Read(in, value.first);
            Read(in, value.second);
        }

        template<typename... Each>
        void WriteValue(Writer& out, const std::tuple<Each...>& value) {
            std::apply([&out](const Each&... each) { (Write(out, each), ...); }, value);
        }

        template<typename... Each>
        void ReadValue(Reader& in, std::tuple<Each...>& value) {
            std::apply([&in](Each&... each) { (Read(in, each), ...); }, value);
        }

        template<typename... Each>
        void WriteValue(Writer& out, const std::variant<Each...>& value) {
            WriteCount(out, value.index());
            std::visit([&out](const auto& held) { Write(out, held); }, value);
        }

        template<typename... Each>
        void ReadValue(Reader& in, std::variant<Each...>& value) {
            const std::uint64_t index = ReadNumber(in);
            if (in.Failed() || index >= sizeof...(Each)) return in.Fail();
            std::size_t at = 0;
            const auto take = [&]<typename Held>() {
                if (at++ == index) Read(in, value.template emplace<Held>());
            };
            (take.template operator()<Each>(), ...);
        }

        inline void WriteValue(Writer&, const std::monostate&) {}
        inline void ReadValue(Reader&, std::monostate&) {}

        template<typename Map>
        void WriteMap(Writer& out, const Map& value) {
            WriteCount(out, value.size());
            for (const auto& [key, held] : value) {
                Write(out, key);
                Write(out, held);
            }
        }

        template<typename Map>
        void ReadMap(Reader& in, Map& value) {
            value.clear();
            const std::size_t count = ReadCount(in, 1);
            for (std::size_t i = 0; i < count && !in.Failed(); ++i) {
                typename Map::key_type key{};
                typename Map::mapped_type held{};
                Read(in, key);
                Read(in, held);
                value.emplace(std::move(key), std::move(held));
            }
        }

        template<typename Key, typename Held, typename Less>
        void WriteValue(Writer& out, const std::map<Key, Held, Less>& value) {
            WriteMap(out, value);
        }

        template<typename Key, typename Held, typename Less>
        void ReadValue(Reader& in, std::map<Key, Held, Less>& value) {
            ReadMap(in, value);
        }

        template<typename Key, typename Held, typename Hash, typename Equal>
        void WriteValue(Writer& out, const std::unordered_map<Key, Held, Hash, Equal>& value) {
            WriteMap(out, value);
        }

        template<typename Key, typename Held, typename Hash, typename Equal>
        void ReadValue(Reader& in, std::unordered_map<Key, Held, Hash, Equal>& value) {
            ReadMap(in, value);
        }

        template<typename Key, typename Less>
        void WriteValue(Writer& out, const std::set<Key, Less>& value) {
            WriteCount(out, value.size());
            for (const auto& key : value)
                Write(out, key);
        }

        template<typename Key, typename Less>
        void ReadValue(Reader& in, std::set<Key, Less>& value) {
            value.clear();
            const std::size_t count = ReadCount(in, 1);
            for (std::size_t i = 0; i < count && !in.Failed(); ++i) {
                Key key{};
                Read(in, key);
                value.insert(std::move(key));
            }
        }

        // 0 is null; a number one past those given so far is a new object, which follows.
        template<typename T>
        void WriteValue(Writer& out, const std::shared_ptr<T>& value) {
            static_assert(!std::is_polymorphic_v<T> && !std::is_void_v<T>, "Blob keeps a shared object as the type its pointer names.");
            if (!value) return WriteCount(out, 0);
            const auto [known, added] = out.shared.try_emplace({value.get(), &TypeTag<std::remove_const_t<T>>}, out.shared.size() + 1);
            WriteCount(out, known->second);
            if (added) Write(out, *value);
        }

        template<typename T>
        void ReadValue(Reader& in, std::shared_ptr<T>& value) {
            value.reset();
            const std::uint64_t number = ReadNumber(in);
            if (in.Failed() || number == 0) return;
            if (number <= in.shared.size()) {
                value = std::static_pointer_cast<T>(in.shared[number - 1]);
                return;
            }
            if (number != in.shared.size() + 1) return in.Fail();
            auto made = std::make_shared<std::remove_const_t<T>>();
            in.shared.push_back(made);
            Read(in, *made);
            value = std::move(made);
        }

        template<typename T>
        void WriteValue(Writer& out, const std::unique_ptr<T>& value) {
            static_assert(!std::is_polymorphic_v<T>);
            Write(out, value != nullptr);
            if (value) Write(out, *value);
        }

        template<typename T>
        void ReadValue(Reader& in, std::unique_ptr<T>& value) {
            bool has = false;
            Read(in, has);
            value.reset();
            if (!has || in.Failed()) return;
            value = std::make_unique<std::remove_const_t<T>>();
            Read(in, const_cast<std::remove_const_t<T>&>(*value));
        }

        template<typename T>
        void WriteValue(Writer&, T* const&) = delete;
        template<typename T>
        void WriteValue(Writer&, const std::span<T>&) = delete;
        void WriteValue(Writer&, const std::string_view&) = delete;

        class Shaper {
        public:
            void Mix(std::uint64_t part) {
                shape_ = (shape_ ^ part) * 0x100000001B3ull;
            }

            std::uint64_t Shape() const {
                return shape_;
            }

            // The types being described, by tag: one met again inside itself is not described again.
            std::vector<const void*> open;

        private:
            std::uint64_t shape_ = 0xCBF29CE484222325ull;
        };

        template<typename T>
        void Describe(Shaper& shape);

        struct Shaping {
            Shaper& shape;
            template<typename... Fields>
            void operator()(const Fields&...) {
                (Describe<Fields>(shape), ...);
            }
        };

        template<typename... Fields>
        void DescribeFields(Shaper& shape, std::type_identity<std::tuple<Fields...>>) {
            (Describe<Fields>(shape), ...);
        }

        // Each as WriteValue writes it.
        template<typename T>
        void DescribeValue(Shaper& shape, std::type_identity<T>) {
            if constexpr (Plain<T>()) {
                shape.Mix('p');
                shape.Mix(sizeof(T));
                shape.Mix(alignof(T));
                if constexpr (std::is_arithmetic_v<T>) {
                    shape.Mix(std::is_floating_point_v<T>);
                } else if constexpr (IsArray<T>) {
                    Describe<typename T::value_type>(shape);
                } else if constexpr (!std::is_enum_v<T> && !DeclaredPlain<T>) {
                    DescribeFields(shape, std::type_identity<FieldsOf<T>>{});
                }
            } else if constexpr (GivesFields<const T, Shaping>) {
                const T value{};
                Shaping archive{shape};
                BlobFields(archive, value);
            } else {
                shape.Mix('f');
                DescribeFields(shape, std::type_identity<FieldsOf<T>>{});
            }
        }

        inline void DescribeValue(Shaper& shape, std::type_identity<std::string>) {
            shape.Mix('s');
        }

        template<typename T>
        void DescribeValue(Shaper& shape, std::type_identity<std::vector<T>>) {
            shape.Mix('v');
            Describe<T>(shape);
        }

        template<typename T, std::size_t Size>
        void DescribeValue(Shaper& shape, std::type_identity<std::array<T, Size>>)
            requires(!Plain<T>())
        {
            shape.Mix('a');
            shape.Mix(Size);
            Describe<T>(shape);
        }

        template<typename T>
        void DescribeValue(Shaper& shape, std::type_identity<std::optional<T>>) {
            shape.Mix('o');
            Describe<T>(shape);
        }

        template<typename First, typename Second>
        void DescribeValue(Shaper& shape, std::type_identity<std::pair<First, Second>>) {
            shape.Mix('2');
            Describe<First>(shape);
            Describe<Second>(shape);
        }

        template<typename... Each>
        void DescribeValue(Shaper& shape, std::type_identity<std::tuple<Each...>>) {
            shape.Mix('t');
            (Describe<Each>(shape), ...);
        }

        template<typename... Each>
        void DescribeValue(Shaper& shape, std::type_identity<std::variant<Each...>>) {
            shape.Mix('x');
            (Describe<Each>(shape), ...);
        }

        inline void DescribeValue(Shaper& shape, std::type_identity<std::monostate>) {
            shape.Mix('0');
        }

        template<typename Key, typename Held, typename Less>
        void DescribeValue(Shaper& shape, std::type_identity<std::map<Key, Held, Less>>) {
            shape.Mix('m');
            Describe<Key>(shape);
            Describe<Held>(shape);
        }

        template<typename Key, typename Held, typename Hash, typename Equal>
        void DescribeValue(Shaper& shape, std::type_identity<std::unordered_map<Key, Held, Hash, Equal>>) {
            shape.Mix('m');
            Describe<Key>(shape);
            Describe<Held>(shape);
        }

        template<typename Key, typename Less>
        void DescribeValue(Shaper& shape, std::type_identity<std::set<Key, Less>>) {
            shape.Mix('e');
            Describe<Key>(shape);
        }

        template<typename T>
        void DescribeValue(Shaper& shape, std::type_identity<std::shared_ptr<T>>) {
            shape.Mix('h');
            Describe<T>(shape);
        }

        template<typename T>
        void DescribeValue(Shaper& shape, std::type_identity<std::unique_ptr<T>>) {
            shape.Mix('u');
            Describe<T>(shape);
        }

        template<typename T>
        void Describe(Shaper& shape) {
            using Value = std::remove_const_t<T>;
            const void* tag = &TypeTag<Value>;
            if (std::find(shape.open.begin(), shape.open.end(), tag) != shape.open.end()) return shape.Mix('r');
            shape.open.push_back(tag);
            DescribeValue(shape, std::type_identity<Value>{});
            shape.open.pop_back();
        }
    } // namespace Detail

    // A number for how a T's bytes lie: what each of its parts is and how large, in the order they are written. It
    // changes when a part is added, taken out or made another type, not when two parts of one type change places.
    template<typename T>
    std::uint64_t Shape() {
        static const std::uint64_t shape = [] {
            Detail::Shaper shaper;
            Detail::Describe<T>(shaper);
            return shaper.Shape();
        }();
        return shape;
    }

    template<typename T>
    void Write(Writer& out, const T& value) {
        Detail::WriteValue(out, value);
    }

    template<typename T>
    bool Read(Reader& in, T& value) {
        if (!in.Failed()) Detail::ReadValue(in, const_cast<std::remove_const_t<T>&>(value));
        return !in.Failed();
    }

    template<typename T>
    std::vector<std::uint8_t> Bytes(const T& value, std::size_t ahead = 0) {
        Writer out(ahead);
        Write(out, value);
        return out.Take();
    }

    // The whole of the bytes as one value, or nothing when they are not one.
    template<typename T>
    std::optional<T> Value(std::span<const std::uint8_t> bytes) {
        Reader in(bytes);
        std::optional<T> value(std::in_place);
        if (!Read(in, *value) || in.Left() != 0) value.reset();
        return value;
    }
} // namespace MatchLedger::Blob
