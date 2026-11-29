#include "Tracks.h"

#include <Utils/Replay/ReplayMessages.h>
#include <Utils/Replay/ReplayState.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <ranges>
#include <utility>

namespace ReplayTracks {
    namespace {
        using namespace ReplayMessages;
        using ReplayState::Message;

        enum CreateField : size_t {
            CreateAgent = 0,
            CreateClass = 1,
            CreateDef = 2,
            CreatePosition = 4,
            CreatePlane = 5,
            CreateSpeed = 8,
            CreateMoveSpeed = 9,
            CreateTeam = 11,
            CreateStopTime = 13,
            CreatePointTime = 15,
            CreateVelocity = 17,
            CreateTarget = 18,
            CreateTargetPlane = 19,
            CreateTargetAgent = 20,
            CreateSegment = 21,
            CreateSegmentPlane = 22,
        };

        enum CastNotice : uint32_t {
            AttackSkillFinished = 46,
            AttackSkillStopped = 49,
            SkillFinished = 58,
            SkillStopped = 59,
            SkillActivated = 60,
        };

        constexpr uint16_t gadget_team = 276;
        constexpr uint32_t gadget_def = 2;
        constexpr uint32_t item_def = 4;
        constexpr uint32_t class_kind_mask = 0xF0000000;
        constexpr uint32_t npc_class = 0x20000000;
        constexpr size_t no_life = static_cast<size_t>(-1);
        constexpr uint32_t open_ended = ReplayFile::unknown_time;

        template <typename T>
        struct Sample {
            uint32_t time_ms = 0;
            T value{};
        };

        template <typename T>
        const Sample<T>* Latest(const std::vector<Sample<T>>& track, const uint32_t time_ms)
        {
            const auto after = std::ranges::upper_bound(track, time_ms, {}, &Sample<T>::time_ms);
            return after == track.begin() ? nullptr : &*std::prev(after);
        }

        // A file's entries are not strictly in time order (a sample can be stamped a millisecond before the entry written ahead of it): what is folded keeps the file's order.
        template <typename T>
        void Push(std::vector<Sample<T>>& track, const uint32_t time_ms, T value)
        {
            track.push_back({track.empty() ? time_ms : std::max(time_ms, track.back().time_ms), std::move(value)});
        }

        struct Clock {
            uint32_t ticks = 0;
            uint32_t clock = 0;
        };

        struct Segment {
            uint32_t ticks = 0;
            float x = 0.f;
            float y = 0.f;
            uint32_t plane = 0;
            bool walking = false;
            bool detour = false;
            float leg_x = 0.f;
            float leg_y = 0.f;
            uint32_t leg_plane = 0;
            float to_x = 0.f;
            float to_y = 0.f;
            uint32_t to_plane = 0;
            uint32_t to_agent = 0;
            float pace = 0.f;
        };

        // The client walks a leg in a straight line, then from a detour's end on to its order's point: the toolbox's World::Walk, summed over the ticks.
        Segment Advanced(Segment segment, const uint32_t ticks)
        {
            auto left = segment.pace * static_cast<float>(ticks - segment.ticks) / 1000.f;
            segment.ticks = ticks;
            while (segment.walking && left > 0.f) {
                const auto to_x = segment.detour ? segment.leg_x : segment.to_x;
                const auto to_y = segment.detour ? segment.leg_y : segment.to_y;
                const auto distance = std::hypot(to_x - segment.x, to_y - segment.y);
                if (left < distance) {
                    segment.x += (to_x - segment.x) / distance * left;
                    segment.y += (to_y - segment.y) / distance * left;
                    break;
                }
                left -= distance;
                segment.x = to_x;
                segment.y = to_y;
                segment.plane = segment.detour ? segment.leg_plane : segment.to_plane;
                segment.walking = segment.detour;
                segment.detour = false;
            }
            return segment;
        }

        struct Vital {
            uint32_t ticks = 0;
            float value = 1.f;
            float regen = 0.f;
            bool regenerates = false;
        };

        float Now(const Vital& vital, const uint32_t ticks)
        {
            return vital.regenerates && ticks > vital.ticks ? std::clamp(std::clamp(vital.value, 0.f, 1.f) + vital.regen * static_cast<float>(ticks - vital.ticks) / 1000.f, 0.f, 1.f) : vital.value;
        }

        struct Start {
            ReplayFile::Clip clip;
            bool known = true;
            bool from_body = false;
        };

        struct Cast {
            uint32_t skill = 0;
            uint32_t target = 0;
        };

        struct Shown {
            size_t first = 0;
            size_t count = 0;
        };

        struct EffectSpan {
            uint32_t effect = 0;
            uint32_t skill = 0;
            uint32_t rank = 0;
            float duration = 0.f;
            uint32_t expiry = 0;
            uint32_t from_ms = 0;
            uint32_t to_ms = open_ended;
        };

        struct AuraSpan {
            uint32_t aura = 0;
            uint32_t from_ms = 0;
            uint32_t to_ms = open_ended;
        };

        struct Life {
            Identity identity;
            std::vector<Sample<Segment>> walk;
            std::vector<Sample<Vital>> health;
            std::vector<Sample<Vital>> energy;
            std::vector<Sample<float>> heights;
            std::vector<Sample<float>> facing;
            std::vector<Sample<uint32_t>> model_states;
            std::vector<Sample<bool>> drawn;
            std::vector<Sample<Start>> clips;
            std::vector<Sample<Cast>> casts;
            std::vector<Sample<uint32_t>> models;
            std::vector<Sample<Shown>> shown;
            std::vector<EffectSpan> effects;
            std::vector<AuraSpan> auras;
        };

        using PropKey = std::array<uint32_t, 3>;
        using PropValues = std::optional<std::array<uint32_t, 2>>;

        struct Hold {
            uint32_t time_ms = 0;
            int change = 0;
            const void* row = nullptr;
        };

        struct ChapterTracks {
            std::vector<Life> lives;
            std::vector<Sample<Clock>> clock;
            std::map<uint32_t, std::vector<Sample<NpcRow>>> npcs;
            std::map<uint32_t, std::vector<Sample<GadgetRow>>> gadgets;
            std::map<uint32_t, std::vector<Sample<ItemRow>>> items;
            std::map<PropKey, std::vector<Sample<PropValues>>> props;
            std::vector<Sample<ReplayFile::Camera>> cameras;
            std::vector<RowUse> uses;
        };

        // What the toolbox's world model holds of an agent while the stream is folded: its walk and its values, kept before its 32 as that model keeps them.
        struct Walker {
            size_t life = no_life;
            Segment segment;
            float speed = 0.f;
            float move_speed = 0.f;
            std::optional<float> max_speed;
            std::optional<float> move_type;
            Vital health;
            Vital energy;
        };

        struct Fold {
            ChapterTracks& out;
            Chapter& chapter;
            std::vector<Event>& events;
            std::map<uint32_t, Walker> agents;
            std::map<uint32_t, uint32_t> players;
            std::map<uint32_t, std::vector<Sample<Start>>> early_clips;
            Clock clock;
            bool connected = false;
            bool from_stream = true;

            Life* LifeOf(const uint32_t agent_id)
            {
                const auto found = agents.find(agent_id);
                return found == agents.end() || found->second.life == no_life ? nullptr : &out.lives[found->second.life];
            }

            void SetProp(const PropKey& key, const PropValues& values, const uint32_t time_ms) { Push(out.props[key], time_ms, values); }

            void End(const uint32_t agent_id, const uint32_t time_ms)
            {
                if (const auto life = LifeOf(agent_id)) {
                    life->identity.gone_ms = time_ms;
                    for (auto& span : life->effects) {
                        span.to_ms = std::min(span.to_ms, time_ms);
                    }
                    for (auto& span : life->auras) {
                        span.to_ms = std::min(span.to_ms, time_ms);
                    }
                    for (const auto message_id : {static_cast<uint32_t>(GadgetColor), static_cast<uint32_t>(gadget_team), static_cast<uint32_t>(GadgetState)}) {
                        if (const auto found = out.props.find({message_id, agent_id, 0}); found != out.props.end() && found->second.back().value) {
                            Push(found->second, time_ms, PropValues{});
                        }
                    }
                }
                agents.erase(agent_id);
            }

            void Tick(const uint32_t time_ms)
            {
                if (!out.clock.empty() && out.clock.back().time_ms == time_ms) {
                    out.clock.back().value = clock;
                }
                else {
                    out.clock.push_back({time_ms, clock});
                }
            }

            void Turn(Walker& agent, const Segment& segment, const uint32_t time_ms)
            {
                agent.segment = segment;
                Push(out.lives[agent.life].walk, time_ms, segment);
            }

            void Apply(const ReplayFile::Motion& motion, const uint32_t time_ms)
            {
                const auto found = agents.find(motion.agent);
                if (found == agents.end() || found->second.life == no_life) {
                    return;
                }
                auto& agent = found->second;
                agent.speed = motion.max_speed;
                agent.move_speed = motion.move_speed;
                agent.max_speed.reset();
                agent.move_type.reset();
                Segment segment{.ticks = clock.ticks, .x = motion.x, .y = motion.y, .plane = motion.plane, .walking = motion.walking, .pace = agent.segment.pace};
                if (motion.walking) {
                    segment.detour = motion.leg_x != motion.target_x || motion.leg_y != motion.target_y;
                    segment.leg_x = motion.leg_x;
                    segment.leg_y = motion.leg_y;
                    segment.leg_plane = motion.leg_plane;
                    segment.to_x = motion.target_x;
                    segment.to_y = motion.target_y;
                    segment.to_plane = motion.target_plane;
                    segment.to_agent = motion.target_agent;
                    segment.pace = motion.max_speed * motion.move_speed;
                }
                Turn(agent, segment, time_ms);
                auto& life = out.lives[agent.life];
                if (motion.drawn) {
                    life.heights.push_back({time_ms, motion.z});
                    life.facing.push_back({time_ms, motion.rotation});
                }
                life.drawn.push_back({time_ms, motion.drawn});
            }

            void Apply(const Message& message, const uint32_t time_ms)
            {
                if ((message.id == MissionInstanceLoadHead || message.id == MissionInstanceInfo) && connected) {
                    for (const auto agent_id : agents | std::views::keys | std::ranges::to<std::vector>()) {
                        End(agent_id, time_ms);
                    }
                    players.clear();
                    clock.clock = 0;
                    connected = false;
                }
                switch (message.id) {
                    case AgentAdvance:
                        clock.ticks += message.U(0);
                        clock.clock += message.U(0);
                        Tick(time_ms);
                        return;
                    case AgentConnect:
                        clock.clock = message.U(0);
                        connected = true;
                        chapter.connected_ms = std::min(chapter.connected_ms, time_ms);
                        Tick(time_ms);
                        return;
                    case MissionLoadMap:
                        if (!chapter.map_file) {
                            chapter.map_file = message.U(0);
                        }
                        return;
                    case AgentCreate: {
                        const auto agent_id = message.U(CreateAgent);
                        if (LifeOf(agent_id)) {
                            End(agent_id, time_ms);
                        }
                        auto& agent = agents[agent_id];
                        agent.life = out.lives.size();
                        auto& life = out.lives.emplace_back();
                        const auto agent_class = message.U(CreateClass);
                        const auto def = message.U(CreateDef);
                        const auto player = players.find(agent_id);
                        life.identity = {agent_id, AgentKind::Other, agent_class, def, agent_class, message.U(CreateTeam), time_ms, open_ended};
                        if (def == gadget_def) {
                            life.identity.kind = AgentKind::Gadget;
                        }
                        else if (def == item_def) {
                            life.identity.kind = AgentKind::Item;
                        }
                        else if (player != players.end()) {
                            life.identity.kind = AgentKind::Player;
                            life.identity.number = player->second;
                        }
                        else if ((agent_class & class_kind_mask) == npc_class) {
                            life.identity.kind = AgentKind::Npc;
                            life.identity.number = agent_class & ~class_kind_mask;
                        }
                        agent.speed = message.F(CreateSpeed);
                        agent.move_speed = message.F(CreateMoveSpeed);
                        Segment segment{.ticks = clock.ticks, .x = message.F(CreatePosition, 0), .y = message.F(CreatePosition, 1), .plane = message.U(CreatePlane)};
                        if (message.U(CreateStopTime) && std::isfinite(message.F(CreateTarget, 0))) {
                            segment.walking = true;
                            segment.detour = message.U(CreateSegment, 0) != message.U(CreateTarget, 0) || message.U(CreateSegment, 1) != message.U(CreateTarget, 1);
                            segment.leg_x = message.F(CreateSegment, 0);
                            segment.leg_y = message.F(CreateSegment, 1);
                            segment.leg_plane = message.U(CreateSegmentPlane);
                            segment.to_x = message.F(CreateTarget, 0);
                            segment.to_y = message.F(CreateTarget, 1);
                            segment.to_plane = message.U(CreateTargetPlane);
                            segment.to_agent = message.U(CreateTargetAgent);
                            segment.pace = std::hypot(message.F(CreateVelocity, 0), message.F(CreateVelocity, 1));
                            if (const auto point_time = message.U(CreatePointTime); clock.clock > point_time) {
                                segment.ticks = 0;
                                segment = Advanced(segment, clock.clock - point_time);
                                segment.ticks = clock.ticks;
                            }
                        }
                        Turn(agent, segment, time_ms);
                        agent.health.ticks = clock.ticks;
                        agent.energy.ticks = clock.ticks;
                        Push(life.health, time_ms, agent.health);
                        Push(life.energy, time_ms, agent.energy);
                        if (auto early = early_clips.extract(agent_id)) {
                            life.clips = std::move(early.mapped());
                        }
                        return;
                    }
                    case AgentDestroy:
                        End(message.U(0), time_ms);
                        return;
                    case CharPlayerCreate:
                        players[message.U(1)] = message.U(0);
                        if (const auto life = LifeOf(message.U(1))) {
                            life->identity.kind = AgentKind::Player;
                            life->identity.number = message.U(0);
                        }
                        return;
                    case CharAgentDestroyPlayer:
                        std::erase_if(players, [&message](const auto& player) {
                            return player.second == message.U(0);
                        });
                        return;
                    case CharNpcProperties:
                    case CharNpcModel: {
                        auto& versions = out.npcs[message.U(0)];
                        auto row = versions.empty() ? NpcRow{.npc = message.U(0)} : versions.back().value;
                        if (message.id == CharNpcModel) {
                            row.files = message.fields.size() > 1 ? message.fields[1].numbers : std::vector<uint32_t>{};
                        }
                        else {
                            row.model_file = message.U(1);
                            row.texture_file = message.U(2);
                            row.scale = message.U(3);
                            row.appearance = message.U(4);
                            row.flags = message.U(5);
                            row.profession = message.U(6);
                            row.level = message.U(7);
                        }
                        Push(versions, time_ms, std::move(row));
                        return;
                    }
                    case GadgetClassDefine:
                        Push(out.gadgets[message.U(0)], time_ms, GadgetRow{message.U(0), message.U(1), message.U(2), message.U(3)});
                        return;
                    case ItemReportDetailLow:
                    case ItemReportDetailAll:
                    case ItemReportDetailAllReset:
                        Push(out.items[message.U(0)], time_ms, ItemRow{message.U(0), message.U(1), message.U(2)});
                        return;
                    case PropAnimate:
                        SetProp({message.id, message.U(0), 0}, std::array{message.U(1), message.U(2)}, time_ms);
                        return;
                    case PropLayers:
                        SetProp({message.id, message.U(0), message.U(2)}, std::array{message.U(1), message.U(2)}, time_ms);
                        return;
                    case PropColor:
                    case PropTeam:
                    case GadgetColor:
                    case gadget_team:
                    case GadgetState:
                        SetProp({message.id, message.U(0), 0}, std::array{message.U(1), uint32_t{0}}, time_ms);
                        return;
                    case CharAgentAttrPlayEffect:
                        if (!from_stream) {
                            return;
                        }
                        events.push_back({.time_ms = time_ms, .message = message.id, .agent = message.U(2), .value = message.U(3), .x = message.F(0, 0), .y = message.F(0, 1)});
                        return;
                    case CharAgentProjectileLaunched:
                        if (!from_stream) {
                            return;
                        }
                        events.push_back({.time_ms = time_ms, .message = message.id, .agent = message.U(0), .value = message.U(4), .x = message.F(1, 0), .y = message.F(1, 1), .flight_ms = message.U(3)});
                        return;
                    case CharAgentAttrUpdateFloat: {
                        const auto kind = message.U(0);
                        const auto of_energy = kind == Energy || kind == EnergyRegen || kind == EnergySpent;
                        if (!of_energy && kind != Health && kind != HealthRegen) {
                            return;
                        }
                        auto& agent = agents[message.U(1)];
                        auto& vital = of_energy ? agent.energy : agent.health;
                        vital.value = agent.life == no_life ? vital.value : Now(vital, clock.ticks);
                        vital.ticks = clock.ticks;
                        if (kind == EnergyRegen || kind == HealthRegen) {
                            vital.regen = message.F(2);
                            vital.regenerates = true;
                        }
                        else {
                            vital.value = kind == EnergySpent ? std::clamp(vital.value + message.F(2), 0.f, 1.f) : message.F(2);
                        }
                        if (agent.life != no_life) {
                            Push(of_energy ? out.lives[agent.life].energy : out.lives[agent.life].health, time_ms, vital);
                        }
                        return;
                    }
                    default:
                        break;
                }
                if (from_stream && (message.id == CharNotifyDword || message.id == CharAgentAttrUpdateIntTarget || message.id == CharAgentAttrUpdateFloatTarget)) {
                    const auto targeted = message.id != CharNotifyDword;
                    events.push_back({.time_ms = time_ms, .message = message.id, .kind = message.U(0), .agent = message.U(1), .target = targeted ? message.U(2) : 0, .value = message.U(targeted ? 3 : 2)});
                }
                const auto agent_id = message.U(message.id >= CharNotifyDword && message.id <= CharAgentAttrUpdateFloatTarget ? 1 : 0);
                const auto found = agents.find(agent_id);
                if (found == agents.end() || found->second.life == no_life) {
                    return;
                }
                auto& agent = found->second;
                auto& life = out.lives[agent.life];
                const auto pace = [&agent] {
                    return agent.max_speed.value_or(agent.speed) * agent.move_type.value_or(agent.move_speed);
                };
                switch (message.id) {
                    case AgentUpdateMoveAbort: {
                        auto segment = Advanced(agent.segment, clock.ticks);
                        segment.walking = false;
                        segment.detour = false;
                        Turn(agent, segment, time_ms);
                        return;
                    }
                    case AgentUpdateMovePath:
                    case AgentUpdateMoveTarget: {
                        auto segment = Advanced(agent.segment, clock.ticks);
                        segment.walking = true;
                        segment.detour = false;
                        segment.to_x = message.F(1, 0);
                        segment.to_y = message.F(1, 1);
                        segment.to_plane = message.U(2);
                        segment.to_agent = message.id == AgentUpdateMoveTarget ? message.U(4) : 0;
                        segment.pace = pace();
                        Turn(agent, segment, time_ms);
                        return;
                    }
                    case AgentUpdateMaxSpeed: {
                        agent.max_speed = message.F(1);
                        auto segment = Advanced(agent.segment, clock.ticks);
                        segment.detour = false;
                        segment.pace = pace();
                        Turn(agent, segment, time_ms);
                        return;
                    }
                    case AgentUpdateMoveType:
                        agent.move_type = message.F(1);
                        return;
                    case AgentUpdatePoint:
                        Turn(agent, {.ticks = clock.ticks, .x = message.F(1, 0), .y = message.F(1, 1), .plane = message.U(2), .pace = agent.segment.pace}, time_ms);
                        return;
                    case CharUpdateAgentModel:
                        Push(life.models, time_ms, message.U(1));
                        return;
                    case CharEffectApplied:
                    case CharEffectRemoved: {
                        const auto effect = message.U(message.id == CharEffectApplied ? 3 : 1);
                        for (auto& span : life.effects) {
                            if (span.effect == effect) {
                                span.to_ms = std::min(span.to_ms, time_ms);
                            }
                        }
                        if (message.id == CharEffectApplied) {
                            const auto duration = message.F(4);
                            life.effects.push_back({effect, message.U(1), message.U(2), duration, duration > 0.f ? clock.clock + static_cast<uint32_t>(std::lround(duration * 1000.0)) : 0, time_ms});
                        }
                        return;
                    }
                    case CharAgentAttrUpdateFloatTarget:
                        if (const auto kind = message.U(0); kind == Hit || kind == CriticalHit || kind == Damage || kind == IgnoringArmour) {
                            agent.health.value = std::clamp(Now(agent.health, clock.ticks) + message.F(3), 0.f, 1.f);
                            agent.health.ticks = clock.ticks;
                            Push(life.health, time_ms, agent.health);
                        }
                        return;
                    case CharNotifyDword:
                    case CharAgentAttrUpdateIntTarget: {
                        const auto kind = message.U(0);
                        const auto value = message.U(message.id == CharNotifyDword ? 2 : 3);
                        if (kind == SkillActivated || kind == AttackSkillActivated) {
                            Push(life.casts, time_ms, Cast{value, message.id == CharNotifyDword ? 0 : message.U(2)});
                        }
                        else if (kind == SkillFinished || kind == SkillStopped || kind == AttackSkillFinished || kind == AttackSkillStopped) {
                            Push(life.casts, time_ms, Cast{});
                        }
                        else if (message.id == CharNotifyDword && (kind == AuraAdded || kind == AuraRemoved)) {
                            const auto open = std::ranges::find_if(life.auras, [value](const AuraSpan& span) {
                                return span.aura == value && span.to_ms == open_ended;
                            });
                            if (kind == AuraAdded && open == life.auras.end()) {
                                life.auras.push_back({value, time_ms});
                            }
                            else if (kind == AuraRemoved && open != life.auras.end()) {
                                open->to_ms = time_ms;
                            }
                        }
                        return;
                    }
                    default:
                        return;
                }
            }
        };

        constexpr uint16_t folded_ids[] = {
            AgentAdvance,
            AgentConnect,
            AgentCreate,
            AgentDestroy,
            AgentUpdateMaxSpeed,
            AgentUpdateMoveAbort,
            AgentUpdateMovePath,
            AgentUpdateMoveTarget,
            AgentUpdateMoveType,
            AgentUpdatePoint,
            CharEffectApplied,
            CharEffectRemoved,
            CharNpcProperties,
            CharNpcModel,
            CharPlayerCreate,
            CharAgentDestroyPlayer,
            CharNotifyDword,
            CharAgentAttrUpdateIntTarget,
            CharAgentAttrPlayEffect,
            CharAgentAttrUpdateFloat,
            CharAgentAttrUpdateFloatTarget,
            CharAgentProjectileLaunched,
            CharUpdateAgentModel,
            GadgetClassDefine,
            PropAnimate,
            PropColor,
            PropTeam,
            PropLayers,
            GadgetColor,
            gadget_team,
            GadgetState,
            ItemReportDetailLow,
            ItemReportDetailAll,
            ItemReportDetailAllReset,
            MissionInstanceLoadHead,
            MissionLoadMap,
            MissionInstanceInfo,
        };
    } // namespace

    struct Recording::Tracks {
        std::vector<Chapter> chapters;
        std::vector<ChapterTracks> folded;
        std::vector<Event> events;
        std::vector<ReplayFile::VisibleEffect> shown;
        std::vector<ReplayFile::SkillRow> skills;
        uint32_t duration_ms = 0;
    };

    bool Recording::Open(const std::filesystem::path& path, Recording& out, std::string& error)
    {
        ReplayFile::Contents contents;
        if (!ReplayFile::Read(path, contents, error)) {
            return false;
        }
        const auto built = std::make_shared<Tracks>();
        built->duration_ms = std::max(contents.header.duration_ms, contents.records.empty() ? 0 : contents.records.back().time_ms);
        built->skills = contents.skills;
        std::ranges::sort(built->skills, {}, &ReplayFile::SkillRow::skill);
        built->folded.resize(contents.chapters.size());
        Message message;
        auto keyframe = contents.keyframes.begin();
        auto motions = contents.motions.begin();
        auto clips = contents.clips.begin();
        auto heights = contents.heights.begin();
        auto cameras = contents.cameras.begin();
        for (size_t c = 0; c < contents.chapters.size(); c++) {
            const auto& opened = contents.chapters[c];
            const auto first = opened.first_record;
            const auto end = contents.ChapterEnd(c);
            auto& chapter = built->chapters.emplace_back();
            chapter.time_ms = opened.time_ms;
            chapter.end_ms = c + 1 < contents.chapters.size() ? contents.chapters[c + 1].time_ms : built->duration_ms + 1;
            chapter.map_id = opened.map_id;
            chapter.explorable = opened.is_explorable != 0;
            chapter.region_type = opened.map_region_type;
            if (const auto row = std::ranges::find(contents.maps, opened.map_id, &ReplayFile::MapRow::map); row != contents.maps.end()) {
                chapter.row = *row;
            }
            auto& folded = built->folded[c];
            Fold fold{folded, chapter, built->events};
            // The reader numbers an entry by the message that follows it: one written after a chapter's last message is told from the next chapter's by its time.
            const auto ours = [end, next_ms = c + 1 < contents.chapters.size() ? contents.chapters[c + 1].time_ms : open_ended](const auto& entry) {
                return entry.record_index < end || (entry.record_index == end && entry.time_ms < next_ms);
            };
            // A chapter the stream holds from its load is folded from there; one recorded from its middle starts at its first keyframe's messages, as the toolbox's checker does.
            const auto load = std::ranges::find(contents.records.begin() + static_cast<std::ptrdiff_t>(first), contents.records.begin() + static_cast<std::ptrdiff_t>(end), MissionLoadMap, &ReplayFile::Record::MessageId);
            const auto loaded = std::ranges::find(load, contents.records.begin() + static_cast<std::ptrdiff_t>(end), AgentConnect, &ReplayFile::Record::MessageId) != contents.records.begin() + static_cast<std::ptrdiff_t>(end);
            auto from_keyframe = !loaded && keyframe != contents.keyframes.end() && keyframe->record_index < end;
            const auto start = from_keyframe ? keyframe->record_index : first;
            for (auto i = first; i <= end; i++) {
                for (; keyframe != contents.keyframes.end() && keyframe->record_index <= i && ours(*keyframe); ++keyframe) {
                    if (std::exchange(from_keyframe, false)) {
                        fold.from_stream = false;
                        for (const auto* records : {&keyframe->records, &keyframe->props}) {
                            for (const auto& record : *records) {
                                if (ReplayState::Decode(contents.table, record.body, message)) {
                                    fold.Apply(message, keyframe->time_ms);
                                }
                            }
                        }
                        fold.from_stream = true;
                    }
                    for (const auto& body : keyframe->bodies) {
                        const auto life = fold.LifeOf(body.clip.agent);
                        if (!life) {
                            continue;
                        }
                        life->heights.push_back({keyframe->time_ms, body.z});
                        life->facing.push_back({keyframe->time_ms, body.clip.rotation});
                        life->model_states.push_back({keyframe->time_ms, body.clip.model_state});
                        life->shown.push_back({keyframe->time_ms, {built->shown.size(), body.effects.size()}});
                        built->shown.insert(built->shown.end(), body.effects.begin(), body.effects.end());
                        const auto known = body.started_ms != ReplayFile::unknown_time;
                        const Sample<Start> started{known ? body.started_ms : keyframe->time_ms, {body.clip, known, true}};
                        // A body's clip is the hook's start seen again, with the facing and the model state of the keyframe's moment in place of the start's.
                        if (std::ranges::none_of(life->clips, [&started](Sample<Start> held) {
                                held.value.clip.rotation = started.value.clip.rotation;
                                held.value.clip.model_state = started.value.clip.model_state;
                                return held.time_ms == started.time_ms && held.value.known == started.value.known && held.value.clip == started.value.clip;
                            })) {
                            life->clips.push_back(started);
                        }
                    }
                }
                for (; motions != contents.motions.end() && motions->record_index <= i && ours(*motions); ++motions) {
                    for (const auto& motion : motions->agents) {
                        fold.Apply(motion, motions->time_ms);
                    }
                }
                for (; clips != contents.clips.end() && clips->record_index <= i && ours(*clips); ++clips) {
                    const auto life = fold.LifeOf(clips->clip.agent);
                    (life ? life->clips : fold.early_clips[clips->clip.agent]).push_back({clips->time_ms, {clips->clip}});
                }
                for (; heights != contents.heights.end() && heights->record_index <= i && ours(*heights); ++heights) {
                    for (const auto& height : heights->agents) {
                        if (const auto life = fold.LifeOf(height.agent)) {
                            life->heights.push_back({heights->time_ms, height.z});
                        }
                    }
                }
                for (; cameras != contents.cameras.end() && cameras->record_index <= i && ours(*cameras); ++cameras) {
                    folded.cameras.push_back({cameras->time_ms, cameras->camera});
                }
                if (i >= start && i < end && std::ranges::contains(folded_ids, contents.records[i].MessageId()) && ReplayState::Decode(contents.table, contents.records[i].body, message)) {
                    fold.Apply(message, contents.records[i].time_ms);
                }
            }
            for (auto& life : folded.lives) {
                life.identity.gone_ms = std::min(life.identity.gone_ms, chapter.end_ms);
                std::ranges::stable_sort(life.clips, {}, [](const Sample<Start>& started) {
                    return std::pair(started.time_ms, !started.value.from_body);
                });
                std::ranges::stable_sort(life.heights, {}, &Sample<float>::time_ms);
                std::ranges::stable_sort(life.facing, {}, &Sample<float>::time_ms);
                std::ranges::stable_sort(life.model_states, {}, &Sample<uint32_t>::time_ms);
                std::ranges::stable_sort(life.drawn, {}, &Sample<bool>::time_ms);
                std::ranges::stable_sort(life.shown, {}, &Sample<Shown>::time_ms);
            }
            std::ranges::stable_sort(folded.cameras, {}, &Sample<ReplayFile::Camera>::time_ms);
            // An agent holds the version of the row At gives it, from that version's sample to the next one's: an NPC row by its changed model (174) or else its class, a gadget's class, an item's row.
            std::vector<Hold> holds;
            const auto add_holds = [&holds](const auto& rows, const uint32_t number, const uint32_t from_ms, const uint32_t until_ms) {
                const auto versions = rows.find(number);
                for (size_t v = 0; versions != rows.end() && v < versions->second.size(); v++) {
                    const auto from = std::max(from_ms, versions->second[v].time_ms);
                    const auto to = std::min(until_ms, v + 1 < versions->second.size() ? versions->second[v + 1].time_ms : open_ended);
                    if (from < to) {
                        holds.push_back({from, 1, &versions->second[v].value});
                        holds.push_back({to, -1, &versions->second[v].value});
                    }
                }
            };
            for (const auto& life : folded.lives) {
                auto numbers = life.models;
                if (life.identity.kind == AgentKind::Npc) {
                    numbers.insert(numbers.begin(), Sample<uint32_t>{life.identity.born_ms, life.identity.number});
                }
                for (size_t i = 0; i < numbers.size(); i++) {
                    add_holds(folded.npcs, numbers[i].value, numbers[i].time_ms, i + 1 < numbers.size() ? numbers[i + 1].time_ms : life.identity.gone_ms);
                }
                if (life.identity.kind == AgentKind::Gadget) {
                    add_holds(folded.gadgets, life.identity.number, life.identity.born_ms, life.identity.gone_ms);
                }
                else if (life.identity.kind == AgentKind::Item) {
                    add_holds(folded.items, life.identity.number, life.identity.born_ms, life.identity.gone_ms);
                }
            }
            std::ranges::sort(holds, {}, [](const Hold& hold) {
                return std::pair(hold.time_ms, hold.change);
            });
            std::map<const void*, std::pair<int, int>> held;
            for (const auto& hold : holds) {
                auto& [now, most] = held[hold.row];
                now += hold.change;
                most = std::max(most, now);
            }
            const auto add_uses = [&folded, &held](const auto& rows, const auto kind) {
                for (const auto& versions : rows | std::views::values) {
                    for (size_t v = 0; v < versions.size(); v++) {
                        if (v + 1 == versions.size() || versions[v].time_ms < versions[v + 1].time_ms) {
                            folded.uses.push_back({.most_at_once = static_cast<uint32_t>(held[&versions[v].value].second)});
                            folded.uses.back().*kind = &versions[v].value;
                        }
                    }
                }
            };
            add_uses(folded.npcs, &RowUse::npc);
            add_uses(folded.gadgets, &RowUse::gadget);
            add_uses(folded.items, &RowUse::item);
        }
        out.tracks = built;
        return true;
    }

    const std::vector<Chapter>& Recording::Chapters() const
    {
        return tracks->chapters;
    }

    uint32_t Recording::DurationMs() const
    {
        return tracks->duration_ms;
    }

    std::span<const RowUse> Recording::RowUses(const size_t chapter) const
    {
        return tracks->folded[chapter].uses;
    }

    std::span<const Event> Recording::Events(const uint32_t from_ms, const uint32_t to_ms) const
    {
        const auto first = std::ranges::lower_bound(tracks->events, from_ms, {}, &Event::time_ms);
        return {first, std::ranges::upper_bound(first, tracks->events.end(), to_ms, {}, &Event::time_ms)};
    }

    State Recording::At(const uint32_t time_ms) const
    {
        State state{.time_ms = time_ms};
        if (tracks->chapters.empty()) {
            return state;
        }
        const auto next = std::ranges::upper_bound(tracks->chapters, time_ms, {}, &Chapter::time_ms);
        state.chapter = next == tracks->chapters.begin() ? 0 : static_cast<size_t>(next - tracks->chapters.begin()) - 1;
        const auto& folded = tracks->folded[state.chapter];
        state.loading = time_ms < tracks->chapters[state.chapter].connected_ms;
        // Between two ticks the agents' clock runs at the recording's rate and is held at what the next tick brings: a stopgap, the client's own rule is unread.
        Clock clock;
        if (const auto after = std::ranges::upper_bound(folded.clock, time_ms, {}, &Sample<Clock>::time_ms); after != folded.clock.begin()) {
            const auto& before = *std::prev(after);
            const auto run = after == folded.clock.end() ? uint32_t{0} : std::min(time_ms - before.time_ms, after->value.ticks - before.value.ticks);
            clock = {before.value.ticks + run, before.value.clock + run};
        }
        state.clock = clock.clock;
        for (const auto& life : folded.lives) {
            if (life.identity.born_ms > time_ms) {
                break;
            }
            if (life.identity.gone_ms <= time_ms) {
                continue;
            }
            auto& agent = state.agents.emplace_back();
            agent.identity = &life.identity;
            const auto row_at = [time_ms](const auto& rows, const uint32_t number) {
                const auto found = rows.find(number);
                const auto row = found == rows.end() ? nullptr : Latest(found->second, time_ms);
                return row ? &row->value : nullptr;
            };
            if (life.identity.kind == AgentKind::Gadget) {
                agent.gadget = row_at(folded.gadgets, life.identity.number);
            }
            else if (life.identity.kind == AgentKind::Item) {
                agent.item = row_at(folded.items, life.identity.number);
            }
            const auto model = Latest(life.models, time_ms);
            if (model || life.identity.kind == AgentKind::Npc) {
                agent.npc = row_at(folded.npcs, model ? model->value : life.identity.number);
            }
            const auto walked = Advanced(Latest(life.walk, time_ms)->value, clock.ticks);
            agent.x = walked.x;
            agent.y = walked.y;
            agent.plane = walked.plane;
            agent.walking = walked.walking;
            if (walked.walking) {
                agent.order_x = walked.to_x;
                agent.order_y = walked.to_y;
                agent.order_plane = walked.to_plane;
                agent.order_agent = walked.to_agent;
            }
            // Between two height samples the height is their straight line in time: a stopgap, the client reads the ground under the place each frame.
            if (const auto after = std::ranges::upper_bound(life.heights, time_ms, {}, &Sample<float>::time_ms); after != life.heights.begin()) {
                const auto& before = *std::prev(after);
                agent.z = after == life.heights.end() || after->time_ms == before.time_ms ? before.value : before.value + (after->value - before.value) * static_cast<float>(time_ms - before.time_ms) / static_cast<float>(after->time_ms - before.time_ms);
            }
            const auto facing = Latest(life.facing, time_ms);
            if (facing) {
                agent.rotation = facing->value;
            }
            const auto model_state = Latest(life.model_states, time_ms);
            if (model_state) {
                agent.model_state = model_state->value;
            }
            if (const auto drawn = Latest(life.drawn, time_ms)) {
                agent.drawn = drawn->value;
            }
            if (const auto started = Latest(life.clips, time_ms)) {
                agent.clip = ClipState{started->value.clip};
                if (started->value.known) {
                    agent.clip->started_ms = started->time_ms;
                    agent.clip->phase = static_cast<float>(time_ms - started->time_ms) / 1000.f * started->value.clip.scale;
                }
                if (!facing || started->time_ms >= facing->time_ms) {
                    agent.rotation = started->value.clip.rotation;
                }
                if (!model_state || started->time_ms >= model_state->time_ms) {
                    agent.model_state = started->value.clip.model_state;
                }
            }
            agent.health = Now(Latest(life.health, time_ms)->value, clock.ticks);
            agent.energy = Now(Latest(life.energy, time_ms)->value, clock.ticks);
            if (const auto cast = Latest(life.casts, time_ms); cast && cast->value.skill) {
                const auto row = std::ranges::lower_bound(tracks->skills, cast->value.skill, {}, &ReplayFile::SkillRow::skill);
                agent.cast = CastState{cast->value.skill, cast->value.target, cast->time_ms, row != tracks->skills.end() && row->skill == cast->value.skill ? &*row : nullptr};
            }
            for (const auto& span : life.effects) {
                if (span.from_ms <= time_ms && time_ms < span.to_ms && (!span.expiry || clock.clock < span.expiry)) {
                    agent.effects.push_back({span.effect, span.skill, span.rank, span.expiry ? static_cast<float>(span.expiry - clock.clock) / 1000.f : span.duration});
                }
            }
            for (const auto& span : life.auras) {
                if (span.from_ms <= time_ms && time_ms < span.to_ms) {
                    agent.auras.push_back(span.aura);
                }
            }
            if (const auto shown = Latest(life.shown, time_ms)) {
                agent.visible_effects = std::span(tracks->shown).subspan(shown->value.first, shown->value.count);
                agent.visible_effects_ms = shown->time_ms;
            }
        }
        for (const auto& [key, samples] : folded.props) {
            if (const auto latest = Latest(samples, time_ms); latest && latest->value) {
                state.props.push_back({static_cast<uint16_t>(key[0]), key[1], *latest->value});
            }
        }
        // Before a chapter's first camera sample the camera is that sample's: the recorder writes none while its map loads.
        if (const auto camera = Latest(folded.cameras, time_ms); camera || !folded.cameras.empty()) {
            state.camera = camera ? &camera->value : &folded.cameras.front().value;
        }
        return state;
    }
} // namespace ReplayTracks
