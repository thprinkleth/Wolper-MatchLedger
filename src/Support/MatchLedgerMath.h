#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace MatchLedger::Math {

    struct Vec3 {
        float x = 0.0f;
        float y = 0.0f;
        float z = 0.0f;
    };

    inline constexpr Vec3 operator+(Vec3 a, Vec3 b) {
        return {a.x + b.x, a.y + b.y, a.z + b.z};
    }
    inline constexpr Vec3 operator-(Vec3 a, Vec3 b) {
        return {a.x - b.x, a.y - b.y, a.z - b.z};
    }
    inline constexpr Vec3 operator*(Vec3 v, float s) {
        return {v.x * s, v.y * s, v.z * s};
    }
    inline constexpr Vec3 operator*(float s, Vec3 v) {
        return {v.x * s, v.y * s, v.z * s};
    }

    inline constexpr float Dot(Vec3 a, Vec3 b) {
        return a.x * b.x + a.y * b.y + a.z * b.z;
    }

    inline constexpr Vec3 Cross(Vec3 a, Vec3 b) {
        return {
            a.y * b.z - a.z * b.y,
            a.z * b.x - a.x * b.z,
            a.x * b.y - a.y * b.x,
        };
    }

    inline float Length(Vec3 v) {
        return std::sqrt(Dot(v, v));
    }

    inline float Distance(Vec3 a, Vec3 b) {
        return Length(a - b);
    }

    inline Vec3 Normalized(Vec3 v, Vec3 fallback = {0.0f, 0.0f, 1.0f}) {
        const float len = Length(v);
        return len > 1e-6f ? v * (1.0f / len) : fallback;
    }

    inline constexpr Vec3 Lerp(Vec3 a, Vec3 b, float t) {
        return a + (b - a) * t;
    }

    inline double Smoothstep(double t) {
        t = std::clamp(t, 0.0, 1.0);
        return t * t * (3.0 - 2.0 * t);
    }

    inline float Smoothstep(float t) {
        t = std::clamp(t, 0.0f, 1.0f);
        return t * t * (3.0f - 2.0f * t);
    }

    inline float RotationDegrees(int raw) {
        return static_cast<float>(raw & 0xFFFF) * (360.0f / 65536.0f);
    }

    // Engine coordinates (cm, Z-up) <-> map/GLB coordinates (m, Y-up).
    inline constexpr float EngineToMapScale = 0.01f;
    inline constexpr float MapToEngineScale = 100.0f;

    inline constexpr Vec3 ToMap(Vec3 engine) {
        return {engine.x * EngineToMapScale, engine.z * EngineToMapScale, engine.y * EngineToMapScale};
    }

    inline constexpr Vec3 ToEngine(Vec3 map) {
        return {map.x * MapToEngineScale, map.z * MapToEngineScale, map.y * MapToEngineScale};
    }

    inline constexpr Vec3 DirectionToMap(Vec3 engine) {
        return {engine.x, engine.z, engine.y};
    }
    inline constexpr Vec3 DirectionToEngine(Vec3 map) {
        return {map.x, map.z, map.y};
    }

    inline std::uint16_t FloatToHalf(float value) {
        std::uint32_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));

        const std::uint32_t sign = (bits >> 16) & 0x8000u;
        const int exponent = static_cast<int>((bits >> 23) & 0xFFu) - 127 + 15;
        const std::uint32_t mantissa = bits & 0x007FFFFFu;

        if (exponent <= 0) return static_cast<std::uint16_t>(sign);
        if (exponent >= 31) return static_cast<std::uint16_t>(sign | 0x7BFFu);
        return static_cast<std::uint16_t>(sign | (static_cast<std::uint32_t>(exponent) << 10) | (mantissa >> 13));
    }

    inline float HalfToFloat(std::uint16_t half) {
        const std::uint32_t sign = static_cast<std::uint32_t>(half & 0x8000u) << 16;
        const std::uint32_t exponent = (half >> 10) & 0x1Fu;
        const std::uint32_t mantissa = half & 0x03FFu;

        std::uint32_t bits = sign;
        if (exponent == 0) {
            if (mantissa != 0) {
                float value = std::ldexp(static_cast<float>(mantissa), -24);
                return sign ? -value : value;
            }
        } else if (exponent == 31) {
            bits |= 0x7F800000u | (mantissa << 13);
        } else {
            bits |= ((exponent + 112u) << 23) | (mantissa << 13);
        }

        float out = 0.0f;
        std::memcpy(&out, &bits, sizeof(out));
        return out;
    }

} // namespace MatchLedger::Math
