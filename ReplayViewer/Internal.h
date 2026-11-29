#pragma once

#include "Viewer.h"

#include "Tracks.h"

#include "MapRenderer.h"

#include <array>
#include <chrono>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <vector>

// What the replay viewer's own sources share: the map browser's files see Viewer.h alone.
namespace ReplayViewer {
    // The one time everything of the replay is drawn from: wall time moves it through Advance alone, and both ends of the recording hold it.
    struct Clock {
        double time_ms = 0.;
        double duration_ms = 0.;
        double speed = 1.;
        bool playing = false;

        void Seek(const double to_ms) { time_ms = std::clamp(to_ms, 0., duration_ms); }

        void Advance(const double wall_seconds)
        {
            if (playing) {
                Seek(time_ms + wall_seconds * 1000. * speed);
            }
        }
    };

    struct Look {
        DirectX::XMFLOAT3 size;
        DirectX::XMFLOAT4 colour;
    };

    struct Placed {
        const ReplayTracks::AgentState* agent = nullptr;
        DirectX::XMFLOAT3 centre{};
    };

    struct Body {
        std::string result;
        bool other_format = false;
        std::vector<Mesh> meshes;
        std::vector<PerObjectCB> looks;
        std::vector<std::vector<int>> textures;
        PixelShaderType shader = PixelShaderType::OldModel;
        DirectX::XMFLOAT3 least{};
        DirectX::XMFLOAT3 most{};
        size_t vertices = 0;
        size_t triangles = 0;
        size_t textures_named = 0;
        size_t textures_loaded = 0;
        double seconds = 0.;
        std::vector<std::vector<int>> instances;
        size_t used = 0;
    };

    struct RowBody {
        std::span<const uint32_t> files;
        float scale = 1.f;
    };

    struct Standing {
        const ReplayTracks::AgentState* agent = nullptr;
        uint32_t file = 0;
        const Body* body = nullptr;
        const std::vector<int>* meshes = nullptr;
        DirectX::XMFLOAT4X4 stood{};
        float ground = 0.f;
        float scale = 1.f;
    };

    struct Cost {
        std::chrono::steady_clock::duration total{};
        std::chrono::steady_clock::duration most{};

        void Add(const std::chrono::steady_clock::duration spent)
        {
            total += spent;
            most = std::max(most, spent);
        }
    };

    // Indexed by ReplayTracks::AgentKind: an NPC, a player, a gadget, an item, anything else.
    inline const std::array<Look, 5> looks = {{
        {{36.f, 80.f, 36.f}, {1.f, 128.f / 255.f, 0.f, 1.f}},
        {{36.f, 80.f, 36.f}, {0.f, 128.f / 255.f, 1.f, 1.f}},
        {{48.f, 48.f, 48.f}, {0.f, 1.f, 128.f / 255.f, 1.f}},
        {{20.f, 20.f, 20.f}, {1.f, 1.f, 0.f, 1.f}},
        {{28.f, 28.f, 28.f}, {1.f, 0.f, 1.f, 1.f}},
    }};
    // Bodies are added through the map's own call for its props, under keys no prop's index reaches.
    inline constexpr uint32_t body_prop_key = 0x80000000;

    inline std::filesystem::path recording_path;
    inline ReplayTracks::Recording recording;
    inline ReplayTracks::State state;
    inline Clock replay_clock;
    inline std::optional<uint32_t> shown_map_file;
    inline bool recorder_camera = false;
    inline bool show_markers = true;
    inline std::vector<Placed> placed;
    inline bool show_bodies = true;
    inline bool mirror_bodies = true;
    inline std::vector<Standing> standing;
    inline uint32_t only_agent = 0;
    inline DATManager* archive = nullptr;
    inline MapRenderer* renderer = nullptr;
    inline DX::DeviceResources* device = nullptr;
    inline std::chrono::steady_clock::time_point frame_started;
    inline bool frame_counted = false;
    inline Cost our_part;

    DirectX::XMVECTOR World(const std::array<float, 3>& point);
    float GroundAt(const Terrain* terrain, float x, float y);
    void Settle(Camera* camera);

    RowBody BodyOf(const ReplayTracks::NpcRow* npc, const ReplayTracks::GadgetRow* gadget, const ReplayTracks::ItemRow* item);
    Body LoadBody(FileIndex& file_index, uint32_t file_id);
    bool LoadChapterBodies(FileIndex& file_index, bool map_loaded);
    bool Stand(const ReplayTracks::AgentState& agent, float ground, DirectX::FXMMATRIX stood);
    void ShowBodies(bool shown);

    size_t ReadCommands(const std::filesystem::path& command_file, const std::filesystem::path& folder);
    void Log(const std::string& line);
    std::optional<double> RunCommands(FileIndex& file_index);
    void SceneDrawn();
} // namespace ReplayViewer
