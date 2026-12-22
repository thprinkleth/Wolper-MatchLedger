#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include "Assets/MatchLedgerGameFiles.h"
#include "Support/MatchLedgerImage.h"

// A map's visible geometry and textures, read from the player's own game files
// by Tempest's tool. Everything is baked into one set of world-space
// buffers with one draw per texture.
namespace MatchLedger::MapScene {
    struct Vertex {
        float position[3];
        std::int8_t normal[4];
        float uv[2];
    };

    void KeptAsBytes(Vertex*);

    struct Batch {
        int image = -1; // -1 draws in plain grey.
        std::uint32_t firstIndex = 0, indexCount = 0;
    };

    struct Scene {
        std::vector<Vertex> vertices;
        std::vector<std::uint32_t> indices;
        std::vector<Batch> batches;
        std::vector<Image> images;
    };

    // What Result::progress goes through. In Exporting the measure is the tool's report, and in
    // Baking the materials done.
    enum Stage {
        WaitingForTool,
        Exporting,
        Baking,
        StageCount
    };

    struct Result {
        std::shared_ptr<const Scene> scene; // Null while loading or after a failure.
        std::string error;
        std::shared_ptr<const GameFiles::LoadProgress> progress; // Of the load wanted now.
    };

    // Starts loading on a background thread, unless this map is already wanted.
    void Request(const std::string& map);
    Result Read();
    // Forgets the loaded map so its memory can go.
    void Release();
    // Reads an exported map file. Exposed for offline tests.
    Result LoadFile(const std::wstring& path, GameFiles::LoadProgress* progress = nullptr);
} // namespace MatchLedger::MapScene
