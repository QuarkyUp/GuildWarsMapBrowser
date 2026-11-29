#pragma once

#include "Toolbox/Utils/Replay/ReplayFile.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace ReplayTracks {
    enum class AgentKind : uint8_t {
        Npc,
        Player,
        Gadget,
        Item,
        Other,
    };

    struct NpcRow {
        uint32_t npc = 0;
        uint32_t model_file = 0;
        uint32_t texture_file = 0;
        uint32_t scale = 0;
        uint32_t appearance = 0;
        uint32_t flags = 0;
        uint32_t profession = 0;
        uint32_t level = 0;
        std::vector<uint32_t> files;
    };

    struct GadgetRow {
        uint32_t gadget_class = 0;
        uint32_t model_file = 0;
        uint32_t flags = 0;
        uint32_t scale = 0;
    };

    struct ItemRow {
        uint32_t item = 0;
        uint32_t model_file = 0;
        uint32_t type = 0;
    };

    struct RowUse {
        const NpcRow* npc = nullptr;
        const GadgetRow* gadget = nullptr;
        const ItemRow* item = nullptr;
        uint32_t most_at_once = 0;
    };

    struct Identity {
        uint32_t agent = 0;
        AgentKind kind = AgentKind::Other;
        uint32_t agent_class = 0;
        uint32_t def = 0;
        uint32_t number = 0;
        uint32_t team = 0;
        uint32_t born_ms = 0;
        uint32_t gone_ms = 0;
    };

    struct ClipState {
        ReplayFile::Clip clip;
        uint32_t started_ms = ReplayFile::unknown_time;
        std::optional<float> phase;
    };

    struct CastState {
        uint32_t skill = 0;
        uint32_t target = 0;
        uint32_t started_ms = 0;
        const ReplayFile::SkillRow* row = nullptr;
    };

    struct EffectState {
        uint32_t effect = 0;
        uint32_t skill = 0;
        uint32_t rank = 0;
        float remaining = 0.f;
    };

    struct PropState {
        uint16_t message = 0;
        uint32_t key = 0;
        std::array<uint32_t, 2> values{};

        bool operator==(const PropState&) const = default;
    };

    struct AgentState {
        const Identity* identity = nullptr;
        const NpcRow* npc = nullptr;
        const GadgetRow* gadget = nullptr;
        const ItemRow* item = nullptr;
        float x = 0.f;
        float y = 0.f;
        uint32_t plane = 0;
        bool walking = false;
        float order_x = 0.f;
        float order_y = 0.f;
        uint32_t order_plane = 0;
        uint32_t order_agent = 0;
        std::optional<float> z;
        std::optional<float> rotation;
        std::optional<uint32_t> model_state;
        std::optional<bool> drawn;
        std::optional<ClipState> clip;
        float health = 1.f;
        float energy = 1.f;
        std::optional<CastState> cast;
        std::vector<EffectState> effects;
        std::vector<uint32_t> auras;
        std::span<const ReplayFile::VisibleEffect> visible_effects;
        uint32_t visible_effects_ms = ReplayFile::unknown_time;
    };

    struct Chapter {
        uint32_t time_ms = 0;
        uint32_t end_ms = 0;
        uint32_t connected_ms = ReplayFile::unknown_time;
        uint32_t map_id = 0;
        uint32_t map_file = 0;
        bool explorable = false;
        uint32_t region_type = 0;
        std::optional<ReplayFile::MapRow> row;
    };

    struct State {
        uint32_t time_ms = 0;
        size_t chapter = 0;
        bool loading = false;
        uint32_t clock = 0;
        std::vector<AgentState> agents;
        std::vector<PropState> props;
        const ReplayFile::Camera* camera = nullptr;
    };

    // A moment of the stream that leaves no state: a notice (159, 160), an effect played at a point (161), a number (163), a projectile (164).
    struct Event {
        uint32_t time_ms = 0;
        uint16_t message = 0;
        uint32_t kind = 0;
        uint32_t agent = 0;
        uint32_t target = 0;
        uint32_t value = 0;
        float x = 0.f;
        float y = 0.f;
        uint32_t flight_ms = 0;
    };

    class Recording {
    public:
        static bool Open(const std::filesystem::path& path, Recording& out, std::string& error);

        [[nodiscard]] const std::vector<Chapter>& Chapters() const;
        [[nodiscard]] uint32_t DurationMs() const;
        [[nodiscard]] State At(uint32_t time_ms) const;
        [[nodiscard]] std::span<const RowUse> RowUses(size_t chapter) const;
        [[nodiscard]] std::span<const Event> Events(uint32_t from_ms, uint32_t to_ms) const;

    private:
        struct Tracks;
        std::shared_ptr<const Tracks> tracks;
    };
} // namespace ReplayTracks
