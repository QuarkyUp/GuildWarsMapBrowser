#include "Tracks.h"

#include <Utils/Replay/ReplayMessages.h>
#include <Utils/Replay/ReplayState.h>

#include <Windows.h>

#include <Psapi.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <format>
#include <limits>
#include <map>
#include <numeric>
#include <random>
#include <ranges>
#include <set>

namespace {
    using namespace ReplayMessages;
    using ReplayState::Field;
    using ReplayState::Message;
    using ReplayTracks::AgentKind;
    using ReplayTracks::AgentState;
    using ReplayTracks::PropState;
    using ReplayTracks::Recording;
    using ReplayTracks::State;

    constexpr float place_tolerance = 1.f;
    constexpr float value_tolerance = 0.001f;
    constexpr float seconds_tolerance = 0.002f;
    constexpr uint32_t skill_activated = 60;
    constexpr uint32_t skill_finished = 58;
    constexpr uint16_t gadget_team = 276;

    int failures = 0;

    void Check(const bool condition, const std::string& what)
    {
        if (condition) {
            return;
        }
        if (failures++ < 60) {
            printf("  FAILED: %s\n", what.c_str());
        }
    }

    bool Near(const float a, const float b, const float tolerance = value_tolerance)
    {
        return std::abs(a - b) <= tolerance;
    }

    const AgentState* Find(const State& state, const uint32_t agent_id)
    {
        const auto found = std::ranges::find(state.agents, agent_id, [](const AgentState& agent) {
            return agent.identity->agent;
        });
        return found == state.agents.end() ? nullptr : &*found;
    }

    uint32_t Bits(const float value)
    {
        return std::bit_cast<uint32_t>(value);
    }

    std::string Serialized(const State& state, const std::span<const ReplayTracks::Event> events)
    {
        std::string text;
        const auto add = [&text](const auto... values) {
            ((text += std::format("{:x} ", static_cast<uint64_t>(values))), ...);
        };
        add(state.time_ms, state.chapter, state.loading, state.clock, state.agents.size(), state.props.size(), events.size());
        for (const auto& agent : state.agents) {
            const auto& identity = *agent.identity;
            add(identity.agent, static_cast<uint32_t>(identity.kind), identity.agent_class, identity.def, identity.number, identity.team, identity.born_ms, identity.gone_ms);
            add(agent.npc != nullptr, agent.gadget != nullptr, agent.item != nullptr);
            if (agent.npc) {
                add(agent.npc->npc, agent.npc->model_file, agent.npc->texture_file, agent.npc->scale, agent.npc->appearance, agent.npc->flags, agent.npc->profession, agent.npc->level, agent.npc->files.size());
                for (const auto file : agent.npc->files) {
                    add(file);
                }
            }
            if (agent.gadget) {
                add(agent.gadget->gadget_class, agent.gadget->model_file, agent.gadget->flags, agent.gadget->scale);
            }
            if (agent.item) {
                add(agent.item->item, agent.item->model_file, agent.item->type);
            }
            add(Bits(agent.x), Bits(agent.y), agent.plane, agent.walking, Bits(agent.order_x), Bits(agent.order_y), agent.order_plane, agent.order_agent);
            add(agent.z.has_value(), Bits(agent.z.value_or(0.f)), agent.rotation.has_value(), Bits(agent.rotation.value_or(0.f)), agent.drawn.has_value(), agent.drawn.value_or(false), agent.model_state.has_value(), agent.model_state.value_or(0));
            add(agent.clip.has_value(), agent.cast.has_value(), Bits(agent.health), Bits(agent.energy), agent.effects.size(), agent.auras.size(), agent.visible_effects.size(), agent.visible_effects_ms);
            if (agent.clip) {
                const auto& clip = agent.clip->clip;
                add(clip.agent, clip.animation, clip.sequence, clip.sequence_index, Bits(clip.length), Bits(clip.scale), clip.model_state, Bits(clip.rotation), agent.clip->started_ms, agent.clip->phase.has_value(), Bits(agent.clip->phase.value_or(0.f)));
            }
            if (agent.cast) {
                add(agent.cast->skill, agent.cast->target, agent.cast->started_ms, agent.cast->row != nullptr, Bits(agent.cast->row ? agent.cast->row->activation : 0.f));
            }
            for (const auto& effect : agent.effects) {
                add(effect.effect, effect.skill, effect.rank, Bits(effect.remaining));
            }
            for (const auto aura : agent.auras) {
                add(aura);
            }
            for (const auto& effect : agent.visible_effects) {
                add(effect.kind, effect.effect, effect.ended);
            }
        }
        for (const auto& prop : state.props) {
            add(prop.message, prop.key, prop.values[0], prop.values[1]);
        }
        add(state.camera != nullptr);
        if (state.camera) {
            for (const auto value : state.camera->position) {
                add(Bits(value));
            }
            for (const auto value : state.camera->look_at) {
                add(Bits(value));
            }
            add(Bits(state.camera->yaw), Bits(state.camera->pitch), Bits(state.camera->distance), Bits(state.camera->field_of_view));
        }
        for (const auto& event : events) {
            add(event.time_ms, event.message, event.kind, event.agent, event.target, event.value, Bits(event.x), Bits(event.y), event.flight_ms);
        }
        return text;
    }

    size_t PrivateBytes()
    {
        PROCESS_MEMORY_COUNTERS_EX counters{};
        GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters));
        return counters.PrivateUsage;
    }

    bool CheckFile(const std::filesystem::path& path)
    {
        const auto failed_before = failures;
        ReplayFile::Contents contents;
        std::string error;
        if (!ReplayFile::Read(path, contents, error)) {
            printf("%s\n", error.c_str());
            failures++;
            return false;
        }
        const auto duration_ms = std::max(contents.header.duration_ms, contents.records.empty() ? 0 : contents.records.back().time_ms);
        uint64_t bytes = 0;
        printf("format %u, %u ms, by entry kind:\n", ReplayFile::format_version, duration_ms);
        for (size_t kind = 0; kind < contents.totals.size(); kind++) {
            const auto megabytes_an_hour = duration_ms ? static_cast<double>(contents.totals[kind].bytes) * 3600000. / duration_ms / 1e6 : 0.;
            bytes += contents.totals[kind].bytes;
            printf("  %-18s %8llu entries %10llu bytes %8.3f MB an hour\n", ReplayFile::EntryKindName(static_cast<ReplayFile::EntryKind>(kind)), contents.totals[kind].count, contents.totals[kind].bytes, megabytes_an_hour);
        }
        printf("  %-18s %8s         %10llu bytes %8.3f MB an hour\n", "all entries", "", bytes, duration_ms ? static_cast<double>(bytes) * 3600000. / duration_ms / 1e6 : 0.);

        const auto memory_before = PrivateBytes();
        const auto opening = std::chrono::steady_clock::now();
        Recording recording;
        if (!Recording::Open(path, recording, error)) {
            printf("%s\n", error.c_str());
            failures++;
            return false;
        }
        const auto open_us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - opening).count();
        const auto memory = PrivateBytes() - memory_before;
        const auto& chapters = recording.Chapters();
        Check(chapters.size() == contents.chapters.size() && recording.DurationMs() == duration_ms, "the tracks hold the file's chapters and its length");

        std::map<uint32_t, std::vector<uint32_t>> births;
        std::map<uint32_t, std::vector<std::pair<uint32_t, size_t>>> starts;
        std::map<std::pair<uint32_t, uint32_t>, size_t> heights_at;
        std::vector<size_t> first_keyframes(contents.chapters.size(), contents.keyframes.size());
        std::vector<bool> loaded(contents.chapters.size());
        std::vector<uint32_t> row_times;
        Message message;
        size_t one_offs = 0;
        size_t cast_starts = 0;
        size_t casts_found = 0;
        for (size_t c = 0; c < contents.chapters.size(); c++) {
            const auto first = contents.chapters[c].first_record;
            const auto end = contents.ChapterEnd(c);
            const auto load = std::ranges::find(contents.records.begin() + static_cast<std::ptrdiff_t>(first), contents.records.begin() + static_cast<std::ptrdiff_t>(end), MissionLoadMap, &ReplayFile::Record::MessageId);
            loaded[c] = std::ranges::find(load, contents.records.begin() + static_cast<std::ptrdiff_t>(end), AgentConnect, &ReplayFile::Record::MessageId) != contents.records.begin() + static_cast<std::ptrdiff_t>(end);
            const auto keyframe = std::ranges::find_if(contents.keyframes, [&](const ReplayFile::Keyframe& entry) {
                return entry.record_index >= first && entry.time_ms >= contents.chapters[c].time_ms;
            });
            auto start = first;
            if (keyframe != contents.keyframes.end() && keyframe->record_index < end) {
                first_keyframes[c] = static_cast<size_t>(keyframe - contents.keyframes.begin());
                if (!loaded[c]) {
                    start = keyframe->record_index;
                    row_times.push_back(keyframe->time_ms);
                    for (const auto& record : keyframe->records) {
                        if (record.MessageId() == AgentCreate && ReplayState::Decode(contents.table, record.body, message)) {
                            births[message.U(0)].push_back(keyframe->time_ms);
                        }
                    }
                }
            }
            for (auto i = start; i < end; i++) {
                const auto& record = contents.records[i];
                const auto id = record.MessageId();
                if (id == AgentCreate || id == CharUpdateAgentModel || id == CharNpcProperties || id == CharNpcModel || id == GadgetClassDefine || id == ItemReportDetailLow || id == ItemReportDetailAll || id == ItemReportDetailAllReset) {
                    row_times.push_back(record.time_ms);
                }
                one_offs += id == CharNotifyDword || id == CharAgentAttrUpdateIntTarget || id == CharAgentAttrPlayEffect || id == CharAgentAttrUpdateFloatTarget || id == CharAgentProjectileLaunched;
                if (id == AgentCreate && ReplayState::Decode(contents.table, record.body, message)) {
                    births[message.U(0)].push_back(record.time_ms);
                }
                else if ((id == CharNotifyDword || id == CharAgentAttrUpdateIntTarget) && ReplayState::Decode(contents.table, record.body, message) && message.U(0) == skill_activated) {
                    cast_starts++;
                    const auto state = recording.At(record.time_ms);
                    const auto agent = Find(state, message.U(1));
                    const auto skill = message.U(id == CharNotifyDword ? 2 : 3);
                    casts_found += !agent || (agent->cast && agent->cast->skill == skill && agent->cast->started_ms == record.time_ms) || std::ranges::any_of(recording.Events(record.time_ms, record.time_ms), [&](const ReplayTracks::Event& event) {
                        return event.agent == message.U(1) && (event.message == CharNotifyDword || event.message == CharAgentAttrUpdateIntTarget) && event.kind != skill_activated;
                    });
                }
            }
        }
        for (auto& times : births | std::views::values) {
            std::ranges::sort(times);
        }
        for (size_t i = 0; i < contents.clips.size(); i++) {
            starts[contents.clips[i].clip.agent].emplace_back(contents.clips[i].time_ms, i);
        }
        for (const auto& heights : contents.heights) {
            for (const auto& height : heights.agents) {
                heights_at[{height.agent, heights.time_ms}]++;
            }
        }
        for (const auto& motions : contents.motions) {
            for (const auto& motion : motions.agents) {
                heights_at[{motion.agent, motions.time_ms}] += motion.drawn;
            }
        }
        for (const auto& keyframe : contents.keyframes) {
            for (const auto& body : keyframe.bodies) {
                heights_at[{body.clip.agent, keyframe.time_ms}]++;
            }
        }
        const auto chapter_of_time = [&chapters](const uint32_t time_ms) {
            const auto next = std::ranges::upper_bound(chapters, time_ms, {}, &ReplayTracks::Chapter::time_ms);
            return next == chapters.begin() ? 0 : static_cast<size_t>(next - chapters.begin()) - 1;
        };
        // A start is found at its own time, or at its agent's 32 when the hook saw it first; a later start by then hides it, as does its agent's 33 in that millisecond.
        enum class Found { Yes, Hidden, Gone, Unheld, No };
        const auto found_start = [&](const ReplayFile::Clip& clip, const uint32_t time_ms, const bool known, const size_t entry) {
            const auto shows = [&](const uint32_t at) {
                const auto state = recording.At(at);
                const auto agent = Find(state, clip.agent);
                if (!agent || !agent->clip) {
                    return false;
                }
                auto expected = clip;
                expected.rotation = agent->clip->clip.rotation;
                if (entry == contents.clips.size()) {
                    expected.model_state = agent->clip->clip.model_state;
                }
                return agent->clip->clip == expected && (known ? agent->clip->started_ms == time_ms : !agent->clip->phase);
            };
            if (shows(time_ms)) {
                return Found::Yes;
            }
            const auto& born = births[clip.agent];
            const auto next = std::ranges::upper_bound(born, time_ms);
            const auto at = next != born.end() && chapter_of_time(*next) == chapter_of_time(time_ms) ? *next : time_ms;
            if (at != time_ms && shows(at)) {
                return Found::Yes;
            }
            if (std::ranges::any_of(starts[clip.agent], [&](const std::pair<uint32_t, size_t>& other) {
                    return other.second != entry && other.first >= time_ms && other.first <= at;
                })) {
                return Found::Hidden;
            }
            const auto state = recording.At(time_ms);
            const auto agent = Find(state, clip.agent);
            if (!agent && time_ms && Find(recording.At(time_ms - 1), clip.agent)) {
                return Found::Gone;
            }
            if (!agent && at == time_ms) {
                return Found::Unheld;
            }
            printf(
                "  a start of agent %u at %u ms (sequence %x, %s), asked there and at %u ms: the tracks hold %s\n", clip.agent, time_ms, clip.sequence, known ? "known" : "unknown", at,
                !agent         ? "no such agent"
                : !agent->clip ? "no clip"
                               : std::format("sequence {:x} started at {} ms", agent->clip->clip.sequence, agent->clip->started_ms).c_str()
            );
            return Found::No;
        };

        size_t clips_found = 0;
        size_t clips_hidden = 0;
        size_t clips_unheld = 0;
        size_t clips_gone = 0;
        for (size_t i = 0; i < contents.clips.size(); i++) {
            const auto found = found_start(contents.clips[i].clip, contents.clips[i].time_ms, true, i);
            clips_found += found == Found::Yes;
            clips_hidden += found == Found::Hidden;
            clips_unheld += found == Found::Unheld;
            clips_gone += found == Found::Gone;
            Check(found != Found::No, std::format("the clip entry of agent {} at {} ms is not the tracks' clip at its time", contents.clips[i].clip.agent, contents.clips[i].time_ms));
        }
        size_t heights_found = 0;
        size_t heights_hidden = 0;
        size_t heights_unheld = 0;
        size_t heights_count = 0;
        for (const auto& heights : contents.heights) {
            const auto state = recording.At(heights.time_ms);
            for (const auto& height : heights.agents) {
                heights_count++;
                const auto agent = Find(state, height.agent);
                if (!agent) {
                    heights_unheld++;
                    continue;
                }
                const auto found = agent->z && *agent->z == height.z;
                const auto hidden = heights_at[{height.agent, heights.time_ms}] > 1 || agent->identity->born_ms == heights.time_ms;
                heights_found += found;
                heights_hidden += !found && hidden;
                Check(found || hidden, std::format("the height of agent {} at {} ms is not the tracks' height at its time", height.agent, heights.time_ms));
            }
        }
        size_t motions_count = 0;
        size_t motions_found = 0;
        size_t motions_hidden = 0;
        for (auto motions = contents.motions.begin(); motions != contents.motions.end(); ++motions) {
            const auto state = recording.At(motions->time_ms);
            for (const auto& motion : motions->agents) {
                const auto agent = Find(state, motion.agent);
                if (!agent) {
                    continue;
                }
                motions_count++;
                const auto found = agent->drawn == motion.drawn && (!motion.drawn || (agent->z && *agent->z == motion.z));
                const auto again = std::ranges::any_of(
                                       std::next(motions), contents.motions.end(),
                                       [&](const ReplayFile::Motions& later) {
                                           return later.time_ms == motions->time_ms && std::ranges::contains(later.agents, motion.agent, &ReplayFile::Motion::agent);
                                       }
                                   ) ||
                                   heights_at[{motion.agent, motions->time_ms}] > 1 || agent->identity->born_ms == motions->time_ms;
                motions_found += found;
                motions_hidden += !found && again;
                Check(
                    found || again, std::format(
                                        "the motion sample of agent {} at {} ms (drawn {}, height {}) is not the tracks' at its time (born at {} ms, drawn {}, height {})", motion.agent, motions->time_ms, motion.drawn, motion.z, agent->identity->born_ms,
                                        agent->drawn ? *agent->drawn ? "yes" : "no" : "unknown", agent->z ? std::format("{}", *agent->z) : "unknown"
                                    )
                );
            }
        }
        size_t cameras_found = 0;
        for (size_t i = 0; i < contents.cameras.size(); i++) {
            const auto& sample = contents.cameras[i];
            const auto state = recording.At(sample.time_ms);
            const auto hidden = i + 1 < contents.cameras.size() && contents.cameras[i + 1].time_ms == sample.time_ms && chapter_of_time(sample.time_ms) == state.chapter;
            const auto found = state.camera && *state.camera == sample.camera;
            cameras_found += found;
            Check(found || hidden || contents.ChapterOf(sample.record_index) != state.chapter, std::format("the camera sample at {} ms is not the tracks' camera at its time", sample.time_ms));
        }
        size_t bodies_count = 0;
        size_t bodies_found = 0;
        size_t bodies_hidden = 0;
        size_t bodies_unheld = 0;
        size_t bodies_early = 0;
        size_t props_count = 0;
        size_t props_found = 0;
        for (const auto& keyframe : contents.keyframes) {
            const auto state = recording.At(keyframe.time_ms);
            const auto before = recording.At(keyframe.time_ms ? keyframe.time_ms - 1 : 0);
            for (const auto& body : keyframe.bodies) {
                bodies_count++;
                const auto agent = Find(state, body.clip.agent);
                if (!agent) {
                    bodies_unheld++;
                    continue;
                }
                const auto known = body.started_ms != ReplayFile::unknown_time;
                // A start before its keyframe's own map is a value no recorder writes: hand-made test files hold some, counted apart.
                if (known && chapter_of_time(body.started_ms) != state.chapter) {
                    bodies_early++;
                }
                else {
                    const auto found = found_start(body.clip, known ? body.started_ms : keyframe.time_ms, known, contents.clips.size());
                    bodies_found += found == Found::Yes;
                    bodies_hidden += found == Found::Hidden;
                    Check(found != Found::No && found != Found::Unheld, std::format("the body of agent {} in the keyframe at {} ms: its clip is not the tracks' at its start", body.clip.agent, keyframe.time_ms));
                }
                Check((agent->z && *agent->z == body.z) || heights_at[{body.clip.agent, keyframe.time_ms}] > 1, std::format("the body of agent {} in the keyframe at {} ms: its height is not the tracks'", body.clip.agent, keyframe.time_ms));
                Check(
                    agent->model_state == body.clip.model_state || std::ranges::contains(starts[body.clip.agent], keyframe.time_ms, &std::pair<uint32_t, size_t>::first),
                    std::format("the body of agent {} in the keyframe at {} ms: its model state is not the tracks'", body.clip.agent, keyframe.time_ms)
                );
                Check(
                    agent->visible_effects_ms == keyframe.time_ms && std::ranges::equal(agent->visible_effects, body.effects),
                    std::format("the body of agent {} in the keyframe at {} ms: its visible effects are not the tracks'", body.clip.agent, keyframe.time_ms)
                );
            }
            for (const auto& record : keyframe.props) {
                props_count++;
                if (!ReplayState::Decode(contents.table, record.body, message)) {
                    Check(false, std::format("a prop's state in the keyframe at {} ms does not decode", keyframe.time_ms));
                    continue;
                }
                const PropState expected{message.id, message.U(0), {message.U(1), message.id == PropAnimate || message.id == PropLayers ? message.U(2) : 0}};
                const auto found = std::ranges::contains(state.props, expected) || std::ranges::contains(before.props, expected);
                props_found += found;
                Check(found, std::format("the state of prop or gadget {} (message {}) in the keyframe at {} ms is not the tracks' at its time", expected.key, expected.message, keyframe.time_ms));
            }
        }
        for (size_t c = 0; c < chapters.size(); c++) {
            const auto row = std::ranges::find(contents.maps, contents.chapters[c].map_id, &ReplayFile::MapRow::map);
            Check(
                chapters[c].time_ms == contents.chapters[c].time_ms && chapters[c].map_id == contents.chapters[c].map_id && chapters[c].row.has_value() == (row != contents.maps.end()) && (!chapters[c].row || *chapters[c].row == *row),
                std::format("chapter {} is the file's, with its map's row", c + 1)
            );
        }
        Check(recording.Events(0, std::numeric_limits<uint32_t>::max()).size() == one_offs, std::format("the tracks hold {} one-off events, the stream {}", recording.Events(0, std::numeric_limits<uint32_t>::max()).size(), one_offs));
        Check(casts_found == cast_starts, std::format("{} of the stream's {} cast starts are the tracks' cast at their time", casts_found, cast_starts));
        printf(
            "entries found again at their own time: clips %zu of %zu (%zu more hidden by a later start by then, %zu in their agent's last millisecond, %zu of agents the stream does not hold then); heights %zu of %zu (%zu more hidden by another sample or by their agent's 32 in the same ms, %zu of agents the stream does not hold then); motions' height and drawn flag %zu of %zu (%zu hidden); camera %zu of %zu; keyframes' "
            "bodies %zu of %zu (%zu hidden by a later start, %zu started before their keyframe's own map, %zu of agents the stream does not hold then); keyframes' props %zu of %zu; cast starts %zu of %zu; one-off events %zu of %zu\n",
            clips_found, contents.clips.size(), clips_hidden, clips_gone, clips_unheld, heights_found, heights_count, heights_hidden, heights_unheld, motions_found, motions_count, motions_hidden, cameras_found, contents.cameras.size(), bodies_found,
            bodies_count, bodies_hidden, bodies_early, bodies_unheld, props_found, props_count, casts_found, cast_starts, recording.Events(0, std::numeric_limits<uint32_t>::max()).size(), one_offs
        );

        std::mt19937 random(20261128);
        std::vector<uint32_t> asked;
        size_t compared_times = 0;
        size_t compared_agents = 0;
        size_t compared_effects = 0;
        size_t compared_props = 0;
        size_t apart = 0;
        size_t before_connect = 0;
        auto most_apart = 0.f;
        auto most_health_apart = 0.f;
        for (size_t c = 0; c < contents.chapters.size(); c++) {
            const auto first = contents.chapters[c].first_record;
            const auto end = contents.ChapterEnd(c);
            if (end == first) {
                continue;
            }
            const auto last_ms = c + 1 < contents.chapters.size() ? std::min(contents.records[end - 1].time_ms, contents.chapters[c + 1].time_ms - 1) : contents.records[end - 1].time_ms;
            std::set<uint32_t> times = {contents.chapters[c].time_ms, last_ms};
            for (const auto& keyframe : contents.keyframes) {
                if (contents.ChapterOf(keyframe.record_index) == c && keyframe.time_ms <= last_ms) {
                    times.insert(keyframe.time_ms);
                }
            }
            for (auto i = 0; i < 40 && last_ms > contents.chapters[c].time_ms; i++) {
                times.insert(contents.chapters[c].time_ms + random() % (last_ms - contents.chapters[c].time_ms + 1));
            }
            asked.insert(asked.end(), times.begin(), times.end());
            // The world model moves at each tick and the tracks run between two: both are asked at the last tick at or before each time.
            const auto from_keyframe = !loaded[c] && first_keyframes[c] < contents.keyframes.size();
            auto next_record = from_keyframe ? contents.keyframes[first_keyframes[c]].record_index : first;
            std::set<uint32_t> ticks;
            if (from_keyframe) {
                ticks.insert(contents.keyframes[first_keyframes[c]].time_ms);
            }
            for (auto i = next_record; i < end; i++) {
                if (contents.records[i].MessageId() == AgentAdvance || contents.records[i].MessageId() == AgentConnect) {
                    ticks.insert(contents.records[i].time_ms);
                }
            }
            std::set<uint32_t> snapped;
            for (const auto time_ms : times) {
                const auto next = ticks.upper_bound(time_ms);
                snapped.insert(next == ticks.begin() ? time_ms : *std::prev(next));
            }
            ReplayState::World world(contents.table);
            auto motions = std::ranges::find_if(contents.motions, [&](const ReplayFile::Motions& entry) {
                return entry.record_index >= next_record && entry.time_ms >= contents.chapters[c].time_ms;
            });
            auto keyframe_pending = from_keyframe;
            for (const auto time_ms : snapped) {
                if (from_keyframe && contents.keyframes[first_keyframes[c]].time_ms > time_ms) {
                    continue;
                }
                if (std::exchange(keyframe_pending, false)) {
                    for (const auto& record : contents.keyframes[first_keyframes[c]].records) {
                        world.Apply(record);
                    }
                }
                for (;; next_record++) {
                    for (; motions != contents.motions.end() && motions->record_index <= next_record && motions->record_index <= end && motions->time_ms <= time_ms; ++motions) {
                        for (const auto& motion : motions->agents) {
                            world.Apply(motion);
                        }
                    }
                    if (next_record >= end || contents.records[next_record].time_ms > time_ms) {
                        break;
                    }
                    world.Apply(contents.records[next_record]);
                }
                compared_times++;
                const auto state = recording.At(time_ms);
                const auto what = std::format("chapter {} at {} ms", c + 1, time_ms);
                std::map<uint32_t, std::array<float, 2>> placed;
                std::map<uint32_t, const Message*> orders;
                const auto placement = world.Placement();
                for (const auto& sent : placement) {
                    if (sent.id == AgentUpdatePoint) {
                        placed[sent.U(0)] = {sent.F(1, 0), sent.F(1, 1)};
                    }
                    else {
                        orders[sent.U(0)] = &sent;
                    }
                }
                std::set<uint32_t> held;
                std::map<uint32_t, std::pair<float, float>> vitals;
                std::map<uint32_t, std::vector<const Message*>> effects;
                std::map<uint32_t, std::set<uint32_t>> auras;
                const auto join = world.Join();
                for (const auto& sent : join) {
                    if (sent.id == CharAgentAttrUpdateFloat && sent.fields.size() == 3 && (sent.U(0) == Health || sent.U(0) == Energy)) {
                        auto& vital = vitals.try_emplace(sent.U(1), 1.f, 1.f).first->second;
                        (sent.U(0) == Health ? vital.first : vital.second) = sent.F(2);
                    }
                    else if (sent.id == CharEffectApplied) {
                        effects[sent.U(0)].push_back(&sent);
                    }
                    else if (sent.id == CharNotifyDword && sent.U(0) == AuraAdded) {
                        auras[sent.U(1)].insert(sent.U(2));
                    }
                    else if (sent.id == PropAnimate || sent.id == PropLayers || sent.id == GadgetState) {
                        compared_props++;
                        const PropState expected{sent.id, sent.U(0), {sent.U(1), sent.id == GadgetState ? 0 : sent.U(2)}};
                        Check(std::ranges::contains(state.props, expected), std::format("{}: the world model's state of prop or gadget {} (message {}) is not the tracks'", what, expected.key, expected.message));
                    }
                    if (sent.id != AgentCreate) {
                        continue;
                    }
                    held.insert(sent.U(0));
                    const auto agent = Find(state, sent.U(0));
                    if (!agent) {
                        continue;
                    }
                    const auto distance = std::hypot(agent->x - sent.F(4, 0), agent->y - sent.F(4, 1));
                    most_apart = std::max(most_apart, distance);
                    apart += distance > place_tolerance;
                    Check(distance <= place_tolerance, std::format("{}: agent {} is {:.2f} units from the world model's place", what, sent.U(0), distance));
                    Check(agent->identity->agent_class == sent.U(1) && agent->identity->def == sent.U(2) && agent->plane == sent.U(5), std::format("{}: agent {} has another class, def or plane than the world model's", what, sent.U(0)));
                }
                for (const auto& [agent_id, place] : placed) {
                    held.insert(agent_id);
                    const auto agent = Find(state, agent_id);
                    if (!agent) {
                        continue;
                    }
                    const auto order = orders.find(agent_id);
                    Check(std::hypot(agent->x - place[0], agent->y - place[1]) <= place_tolerance, std::format("{}: agent {} is not at the world model's placement", what, agent_id));
                    Check(
                        agent->walking == (order != orders.end()) &&
                            (!agent->walking || (agent->order_x == order->second->F(1, 0) && agent->order_y == order->second->F(1, 1) && agent->order_plane == order->second->U(2) && (agent->order_agent == order->second->U(4) || !order->second->U(4)))),
                        std::format("{}: agent {} has another order than the world model's", what, agent_id)
                    );
                }
                // Before a map's 31 the world model's join holds no agent yet: only the living ones its placement gives are compared then.
                before_connect += state.loading;
                Check(
                    state.loading || (held.size() == state.agents.size() && std::ranges::all_of(
                                                                                state.agents,
                                                                                [&held](const AgentState& agent) {
                                                                                    return held.contains(agent.identity->agent);
                                                                                }
                                                                            )),
                    std::format("{}: the tracks hold {} agents, the world model {}", what, state.agents.size(), held.size())
                );
                for (const auto& agent : state.agents) {
                    const auto agent_id = agent.identity->agent;
                    compared_agents++;
                    if (!std::ranges::contains(join, agent_id, [](const Message& sent) {
                            return sent.id == AgentCreate ? sent.U(0) : 0;
                        })) {
                        continue;
                    }
                    const auto vital = vitals.contains(agent_id) ? vitals[agent_id] : std::pair{1.f, 1.f};
                    most_health_apart = std::max({most_health_apart, std::abs(agent.health - vital.first), std::abs(agent.energy - vital.second)});
                    Check(
                        Near(agent.health, vital.first) && Near(agent.energy, vital.second),
                        std::format("{}: agent {} has health {:.4f} and energy {:.4f}, the world model {:.4f} and {:.4f}", what, agent_id, agent.health, agent.energy, vital.first, vital.second)
                    );
                    const auto& applied = effects[agent_id];
                    compared_effects += applied.size();
                    Check(
                        applied.size() == agent.effects.size() && std::ranges::all_of(
                                                                      applied,
                                                                      [&agent](const Message* sent) {
                                                                          return std::ranges::any_of(agent.effects, [sent](const ReplayTracks::EffectState& effect) {
                                                                              return effect.effect == sent->U(3) && effect.skill == sent->U(1) && effect.rank == sent->U(2) && Near(effect.remaining, sent->F(4), seconds_tolerance);
                                                                          });
                                                                      }
                                                                  ),
                        std::format("{}: agent {} has {} effects, the world model {} (or their skills, ranks or time left differ)", what, agent_id, agent.effects.size(), applied.size())
                    );
                    Check(std::ranges::equal(std::set<uint32_t>(agent.auras.begin(), agent.auras.end()), auras[agent_id]), std::format("{}: agent {} has other auras than the world model's", what, agent_id));
                }
            }
        }
        printf(
            "against the world model at %zu times (chapter starts and ends, keyframes, 40 random a chapter, each at its last tick; %zu of them before their map's 31): %zu agents compared, %zu more than %.1f unit from its place (the most %.4f), health and energy within %.4f (the most %.6f), %zu effects, "
            "%zu props' states\n",
            compared_times, before_connect, compared_agents, apart, place_tolerance, most_apart, value_tolerance, most_health_apart, compared_effects, compared_props
        );

        // The number of agents holding a row only grows when an agent is made, changes its model or a row is defined: the most is reached at one of those times.
        std::map<const void*, uint32_t> most_holding;
        for (const auto time_ms : row_times) {
            std::map<const void*, uint32_t> holding;
            for (const auto& agent : recording.At(time_ms).agents) {
                for (const auto row : std::initializer_list<const void*>{agent.npc, agent.gadget, agent.item}) {
                    if (row) {
                        most_holding[row] = std::max(most_holding[row], ++holding[row]);
                    }
                }
            }
        }
        std::array<size_t, 3> row_versions{};
        std::array<size_t, 3> rows_held{};
        for (size_t c = 0; c < chapters.size(); c++) {
            for (const auto& use : recording.RowUses(c)) {
                const size_t kind = use.npc ? 0 : use.gadget ? 1 : 2;
                row_versions[kind]++;
                rows_held[kind] += use.most_at_once > 0;
                const auto seen = most_holding.extract(use.npc ? static_cast<const void*>(use.npc) : use.gadget ? static_cast<const void*>(use.gadget) : use.item);
                const auto most = seen ? seen.mapped() : 0;
                Check(
                    most == use.most_at_once, std::format(
                                                  "chapter {}: {} row {} is held by {} agents at most, its use says {}", c + 1,
                                                  use.npc      ? "NPC"
                                                  : use.gadget ? "gadget"
                                                               : "item",
                                                  use.npc      ? use.npc->npc
                                                  : use.gadget ? use.gadget->gadget_class
                                                               : use.item->item,
                                                  most, use.most_at_once
                                              )
                );
            }
        }
        Check(most_holding.empty(), std::format("{} rows held by an agent are in no chapter's uses", most_holding.size()));
        printf(
            "rows in %zu chapters: %zu versions of NPC rows (%zu held by an agent at some time), %zu of gadget classes (%zu held), %zu of item rows (%zu held); each one's most agents at once is the most found at the %zu times an agent is made, "
            "changes its model or a row is defined\n",
            chapters.size(), row_versions[0], rows_held[0], row_versions[1], rows_held[1], row_versions[2], rows_held[2], row_times.size()
        );

        for (auto i = 0; i < 200 && duration_ms; i++) {
            asked.push_back(random() % (duration_ms + 1));
        }
        std::ranges::sort(asked);
        const auto answer = [&recording](const uint32_t time_ms) {
            return Serialized(recording.At(time_ms), recording.Events(time_ms > 500 ? time_ms - 500 : 0, time_ms + 500));
        };
        std::vector<std::string> forward;
        for (const auto time_ms : asked) {
            forward.push_back(answer(time_ms));
        }
        std::vector<size_t> order(asked.size());
        std::iota(order.begin(), order.end(), size_t{0});
        std::ranges::shuffle(order, random);
        size_t differing = 0;
        for (const auto i : order) {
            differing += answer(asked[i]) != forward[i];
        }
        for (auto i = asked.size(); i-- > 0;) {
            differing += answer(asked[i]) != forward[i];
        }
        Check(!differing, std::format("{} answers differ when the same times are asked in another order", differing));
        printf("orders: %zu times asked forward, shuffled and backward: %zu answers differ byte for byte\n", asked.size(), differing);

        const auto timed = [&recording](const uint32_t time_ms) {
            const auto before = std::chrono::steady_clock::now();
            const auto state = recording.At(time_ms);
            return std::pair{std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - before).count(), state.agents.size()};
        };
        std::vector<double> sweep;
        size_t most_agents = 0;
        for (auto frame = static_cast<uint64_t>(duration_ms) * 60 / 1000 + 1; frame-- > 0;) {
            const auto [microseconds, agents] = timed(static_cast<uint32_t>(frame * 1000 / 60));
            sweep.push_back(microseconds);
            most_agents = std::max(most_agents, agents);
        }
        std::vector<double> jumps;
        for (auto i = 0; i < 1000; i++) {
            jumps.push_back(timed(random() % (duration_ms + 1)).first);
        }
        std::ranges::sort(sweep);
        std::ranges::sort(jumps);
        printf(
            "timings: opened (read and tracks) in %.1f ms, %.1f MB more private memory after it (the reader's pass included: an upper bound); a backward sweep at 60 a second, %zu times: mean %.1f us, most %.1f us; 1000 random times: mean %.1f us, "
            "p99 %.1f us, most %.1f us; at most %zu agents at a time; over 1 ms a time: %td\n",
            static_cast<double>(open_us) / 1000., static_cast<double>(memory) / 1e6, sweep.size(), std::accumulate(sweep.begin(), sweep.end(), 0.) / static_cast<double>(sweep.size()), sweep.back(),
            std::accumulate(jumps.begin(), jumps.end(), 0.) / static_cast<double>(jumps.size()), jumps[jumps.size() * 99 / 100], jumps.back(), most_agents, std::ranges::count_if(sweep, [](const double microseconds) {
                                                                                                                                                                return microseconds > 1000.;
                                                                                                                                                            }) + std::ranges::count_if(jumps, [](const double microseconds) {
                                                                                                                                                                return microseconds > 1000.;
                                                                                                                                                            })
        );
        return failures == failed_before;
    }

    int SelfTest(const std::filesystem::path& folder)
    {
        std::error_code error_code;
        std::filesystem::create_directories(folder, error_code);
        constexpr uint32_t id = 0x10;
        constexpr uint32_t real = 1;
        constexpr uint32_t point = 2;
        const auto number = [](const uint32_t size) {
            return 4 | size << 8;
        };
        const auto text = [](const uint32_t capacity) {
            return 7 | capacity << 8;
        };
        ReplayFile::MessageTable table(488);
        for (uint32_t message_id = 0; message_id < table.size(); message_id++) {
            table[message_id] = {message_id};
        }
        const std::map<uint16_t, std::vector<uint32_t>> layouts = {
            {AgentAdvance, {number(4)}},
            {AgentConnect, {number(4)}},
            {AgentCreate, {id, number(4), number(1), number(1), point, number(2), point, number(1), real, real, real, number(4), real, number(4), number(4), number(4), number(4), point, point, number(2), id, point, number(2)}},
            {AgentDestroy, {id}},
            {AgentUpdateMaxSpeed, {id, real}},
            {AgentUpdateMoveAbort, {id}},
            {AgentUpdateMovePath, {id, point, number(2), number(2)}},
            {AgentUpdateMoveTarget, {id, point, number(2), number(2), id}},
            {AgentUpdatePoint, {id, point, number(2)}},
            {CharEffectApplied, {id, number(2), number(4), number(4), real}},
            {CharEffectRemoved, {id, number(4)}},
            {CharNpcProperties, {number(4), number(4), number(4), number(4), number(4), number(4), number(1), number(1), text(8)}},
            {CharNpcModel, {number(4), 11 | 2 << 4 | 8 << 8}},
            {CharPlayerCreate, {number(4), id, number(4), number(1), number(4), number(4), text(32)}},
            {CharNotifyDword, {number(4), id, number(4)}},
            {CharAgentAttrUpdateIntTarget, {number(4), id, id, number(4)}},
            {CharAgentAttrPlayEffect, {point, number(2), id, number(2), number(1), number(1)}},
            {CharAgentAttrUpdateFloat, {number(4), id, real}},
            {CharAgentAttrUpdateFloatTarget, {number(4), id, id, real}},
            {CharAgentProjectileLaunched, {id, point, number(2), number(4), number(4), number(4), number(1)}},
            {CharUpdateAgentModel, {id, number(4)}},
            {GadgetClassDefine, {number(4), number(4), number(4), number(1), text(32)}},
            {PropAnimate, {number(2), number(1), number(4)}},
            {PropColor, {number(2), number(1)}},
            {PropTeam, {number(2), number(4)}},
            {PropLayers, {number(2), number(4), number(4)}},
            {GadgetColor, {id, number(1)}},
            {gadget_team, {id, number(4)}},
            {GadgetState, {id, number(4)}},
            {ItemReportDetailLow, {number(4), number(4), number(1), number(1), number(2), number(2), number(1), number(4), number(4)}},
            {MissionLoadMap, {number(4), point, number(2), number(1), number(1), 5 | 8 << 8}},
        };
        for (const auto& [message_id, layout] : layouts) {
            table[message_id].insert(table[message_id].end(), layout.begin(), layout.end());
        }
        const auto n = [](const uint32_t value) {
            return Field{{value}, {}};
        };
        const auto f = [](const float value) {
            return Field{{Bits(value)}, {}};
        };
        const auto v = [](const float x, const float y) {
            return Field{{Bits(x), Bits(y)}, {}};
        };
        const auto packed = [&table](const uint32_t time_ms, const uint16_t message_id, std::vector<Field> fields) {
            ReplayFile::Record record{time_ms, {}};
            Check(ReplayState::Encode(table, {message_id, std::move(fields)}, record.body), std::format("the self-test's message {} encodes", message_id));
            return record;
        };
        const auto infinity = std::numeric_limits<float>::infinity();
        const auto standing = [&](const uint32_t agent, const uint32_t agent_class, const uint32_t def, const float x, const float y, const float speed) {
            return std::vector<Field>{n(agent), n(agent_class), n(def), n(0), v(x, y), n(0), v(1.f, 0.f), n(0), f(speed), f(1.f), f(0.f), n(7), f(0.f), n(0), n(0), n(0), n(0), v(0.f, 0.f), v(infinity, infinity), n(0), n(0), v(infinity, infinity), n(0)};
        };

        ReplayFile::Header header;
        header.client_build = 1;
        header.table_digest = ReplayFile::TableDigest(table);
        header.map_id = 77;
        header.is_explorable = 1;
        header.duration_ms = 5000;
        header.flags = ReplayFile::Complete;
        strcpy(header.toolbox_version, "tracks-check");
        const auto path = folder / L"self-test-tracks.gwrec";
        ReplayFile::Writer writer;
        auto ok = writer.Open(path, header, table);
        uint32_t now = 0;
        const auto emit = [&](const uint16_t message_id, std::vector<Field> fields) {
            const auto record = packed(now, message_id, std::move(fields));
            ok &= writer.Append(record.time_ms, record.body.data(), record.body.size());
            header.record_count++;
        };
        const auto at = [&](const uint32_t time_ms) {
            for (auto tick = (now / 100 + 1) * 100; tick <= time_ms; tick += 100) {
                now = tick;
                emit(AgentAdvance, {n(100)});
            }
            now = time_ms;
        };
        const ReplayFile::Clip clip_a{11, 3, 0xA1, 1, 2.f, 1.f, 68, 0.25f};
        const ReplayFile::Clip clip_b{10, 4, 0xB1, 2, 1.5f, 0.5f, 68, 0.5f};
        const ReplayFile::Clip clip_c{10, 5, 0xC1, 3, 1.f, 2.f, 96, 0.75f};
        const ReplayFile::Clip clip_c_later{10, 5, 0xC1, 3, 1.f, 2.f, 100, 0.9f};
        const ReplayFile::Clip clip_d{11, 6, 0xD1, 4, 3.f, 1.f, 68, 1.f};
        const ReplayFile::Clip clip_e{20, 7, 0xE1, 5, 1.f, 1.5f, 68, 1.25f};
        const ReplayFile::Camera camera_a{{1.f, 2.f, 3.f}, {4.f, 5.f, 6.f}, 0.1f, 0.2f, 700.f, 1.3f};
        const ReplayFile::Camera camera_b{{2.f, 3.f, 4.f}, {5.f, 6.f, 7.f}, 0.2f, 0.3f, 710.f, 1.3f};

        ok &= writer.AppendChapter({0, 0, 77, 1, 2});
        ok &= writer.AppendMaps(0, {{77, 1, 2, 3, 4, 5, 6, 7}}) && writer.AppendSkills(0, {{5, 1, 0, 2, 3, 4, 5, {6, 7, 8}, {9, 10, 11, 12, 13, 14}, 2.f, 0.75f, 8}});
        at(10);
        emit(MissionLoadMap, {n(0x1234), v(0.f, 0.f), n(0), n(0), n(0), Field{std::vector<uint32_t>(8, 0), {}}});
        at(20);
        emit(CharNpcProperties, {n(7), n(111), n(112), n(100), n(0), n(4), n(1), n(20), Field{}});
        emit(CharNpcModel, {n(7), Field{{113, 114}, {}}});
        emit(CharNpcProperties, {n(8), n(211), n(212), n(150), n(0), n(4), n(1), n(20), Field{}});
        emit(GadgetClassDefine, {n(9), n(120), n(0), n(100), Field{}});
        emit(ItemReportDetailLow, {n(55), n(130), n(3), n(0), n(0), n(0), n(0), n(0), n(0)});
        emit(CharPlayerCreate, {n(1), n(10), n(0), n(0), n(0), n(0), Field{}});
        ok &= writer.AppendClip(30, clip_a);
        at(40);
        emit(AgentConnect, {n(5000)});
        emit(AgentCreate, standing(10, 0x30000001, 1, 0.f, 0.f, 100.f));
        emit(AgentCreate, standing(11, 0x20000007, 1, 1000.f, 0.f, 200.f));
        emit(AgentCreate, standing(12, 9, 2, 50.f, 50.f, 0.f));
        emit(AgentCreate, standing(13, 55, 4, 60.f, 60.f, 0.f));
        emit(AgentCreate, {n(14), n(0x20000007), n(1), n(0), v(0.f, 500.f), n(0), v(1.f, 0.f), n(0), f(50.f), f(1.f), f(0.f), n(7), f(0.f), n(1), n(0), n(4900), n(0), v(50.f, 0.f), v(100.f, 500.f), n(4), n(0), v(10.f, 500.f), n(3)});
        at(95);
        emit(AgentUpdateMovePath, {n(10), v(300.f, 400.f), n(2), n(0)});
        at(150);
        ok &= writer.AppendMotions(150, 5100, {{11, 1000.f, 0.f, 0, 200.f, 1.f, 0, true, 1000.f, 100.f, 5, 1100.f, 100.f, 6, 0, true, -5.f, 1.5f}});
        at(250);
        ok &= writer.AppendHeights(250, {{11, -6.f}});
        at(260);
        ok &= writer.AppendClip(260, clip_b) && writer.AppendClip(260, clip_c);
        at(310);
        emit(CharAgentAttrUpdateFloat, {n(Health), n(10), f(0.5f)});
        emit(CharAgentAttrUpdateFloat, {n(HealthRegen), n(10), f(0.1f)});
        at(410);
        emit(CharAgentAttrUpdateFloatTarget, {n(Damage), n(10), n(11), f(-0.2f)});
        at(450);
        emit(CharAgentAttrUpdateFloat, {n(EnergySpent), n(10), f(-0.25f)});
        at(510);
        emit(CharEffectApplied, {n(10), n(5), n(3), n(900), f(1.f)});
        emit(CharEffectApplied, {n(10), n(6), n(1), n(901), f(0.f)});
        at(610);
        emit(CharNotifyDword, {n(AuraAdded), n(11), n(33)});
        at(710);
        emit(CharAgentAttrUpdateIntTarget, {n(skill_activated), n(10), n(11), n(5)});
        at(750);
        emit(CharAgentProjectileLaunched, {n(10), v(5.f, 5.f), n(0), n(400), n(77), n(1), n(0)});
        emit(CharAgentAttrPlayEffect, {v(1.f, 2.f), n(0), n(11), n(78), n(0), n(0)});
        at(810);
        emit(CharEffectRemoved, {n(10), n(901)});
        at(910);
        emit(CharNotifyDword, {n(AuraRemoved), n(11), n(33)});
        at(1010);
        emit(PropAnimate, {n(3), n(2), n(1)});
        emit(PropLayers, {n(3), n(5), n(1)});
        emit(PropLayers, {n(3), n(6), n(2)});
        emit(PropColor, {n(4), n(9)});
        emit(PropTeam, {n(4), n(2)});
        emit(GadgetColor, {n(12), n(1)});
        emit(gadget_team, {n(12), n(3)});
        emit(GadgetState, {n(12), n(4)});
        at(1095);
        emit(AgentUpdateMaxSpeed, {n(10), f(50.f)});
        at(1200);
        ok &= writer.AppendCamera(1200, camera_a);
        at(1250);
        ok &= writer.AppendCamera(1250, camera_b);
        at(1310);
        emit(CharNotifyDword, {n(skill_finished), n(10), n(5)});
        at(1710);
        emit(CharUpdateAgentModel, {n(11), n(8)});
        at(2000);
        ok &= writer.AppendKeyframe(
            {0, 2000, ReplayFile::KeyframeKind::Periodic, {}, {packed(2000, PropLayers, {n(3), n(6), n(2)}), packed(2000, GadgetState, {n(12), n(4)})}, {{clip_c_later, 260, 1.5f, {{1, 350, 0}}}, {clip_d, ReplayFile::unknown_time, -7.f, {}}}}
        );
        ok &= writer.AppendHeights(1999, {{11, -6.5f}});
        at(2510);
        emit(AgentDestroy, {n(11)});
        at(2610);
        emit(AgentCreate, standing(11, 0x20000007, 1, 0.f, 0.f, 200.f));
        at(3010);
        emit(AgentUpdatePoint, {n(10), v(10.f, 10.f), n(1)});
        at(3095);
        emit(AgentUpdateMoveTarget, {n(10), v(10.f, 110.f), n(1), n(1), n(11)});
        at(3510);
        emit(AgentUpdateMoveAbort, {n(10)});
        at(3610);
        emit(AgentDestroy, {n(12)});
        at(3990);
        ok &= writer.AppendHeights(3995, {{10, 9.f}});
        ok &= writer.AppendChapter({0, 4000, 78, 0, 1});
        at(4010);
        at(4100);
        ok &= writer.AppendKeyframe(
            {0,
             4100,
             ReplayFile::KeyframeKind::Start,
             {packed(4100, MissionLoadMap, {n(0x5678), v(0.f, 0.f), n(0), n(0), n(0), Field{std::vector<uint32_t>(8, 0), {}}}), packed(4100, AgentConnect, {n(100)}), packed(4100, AgentCreate, standing(20, 0x20000007, 1, 0.f, 0.f, 100.f)),
              packed(4100, CharAgentAttrUpdateFloat, {n(Health), n(20), f(0.75f)}), packed(4100, AgentUpdateMovePath, {n(20), v(1000.f, 0.f), n(0), n(0)})},
             {packed(4100, PropAnimate, {n(8), n(1), n(0)})},
             {{clip_e, ReplayFile::unknown_time, 3.f, {}}}}
        );
        at(4510);
        ok &= writer.AppendClip(4510, clip_e);
        at(5000);
        ok &= writer.Close(header);
        Check(ok, "the self-test's recording is written with the toolbox's writer");

        Recording recording;
        std::string error;
        if (!Recording::Open(path, recording, error)) {
            printf("%s\n", error.c_str());
            return 1;
        }
        const auto agent_at = [&recording](const uint32_t agent_id, const uint32_t time_ms) {
            const auto state = recording.At(time_ms);
            const auto agent = Find(state, agent_id);
            return agent ? std::optional(*agent) : std::nullopt;
        };
        const auto is_at = [&agent_at](const uint32_t agent_id, const uint32_t time_ms, const float x, const float y, const uint32_t plane, const bool walking) {
            const auto agent = agent_at(agent_id, time_ms);
            return agent && Near(agent->x, x) && Near(agent->y, y) && agent->plane == plane && agent->walking == walking;
        };
        const auto& chapters = recording.Chapters();
        Check(
            chapters.size() == 2 && chapters[0].map_file == 0x1234 && chapters[0].map_id == 77 && chapters[0].explorable && chapters[0].connected_ms == 40 && chapters[0].end_ms == 4000 && chapters[0].region_type == 2 && chapters[0].row &&
                chapters[0].row->name == 6,
            "chapter 1: its map, its file, its row, its span, its load's end"
        );
        Check(
            chapters.size() == 2 && chapters[1].map_file == 0x5678 && chapters[1].connected_ms == 4100 && !chapters[1].explorable && !chapters[1].row && chapters[1].end_ms == 5001,
            "chapter 2, recorded from its middle: its map's file and its start from its keyframe"
        );
        Check(recording.At(3999).chapter == 0 && recording.At(4000).chapter == 1 && recording.At(20).loading && !recording.At(40).loading && recording.At(4050).loading && !recording.At(4100).loading, "the chapter and the load at a time");
        Check(recording.At(39).agents.empty() && recording.At(50).agents.size() == 5 && recording.At(4050).agents.empty() && recording.At(4100).agents.size() == 1, "the agents present at a time");
        const auto player = agent_at(10, 50);
        const auto npc = agent_at(11, 50);
        const auto gadget = agent_at(12, 50);
        const auto item = agent_at(13, 50);
        Check(player && player->identity->kind == AgentKind::Player && player->identity->number == 1 && player->identity->born_ms == 40 && player->identity->gone_ms == 4000 && player->identity->team == 7 && !player->npc, "a player's identity");
        Check(
            npc && npc->identity->kind == AgentKind::Npc && npc->identity->number == 7 && npc->npc && npc->npc->model_file == 111 && npc->npc->scale == 100 && npc->npc->files == std::vector<uint32_t>{113, 114} && npc->identity->gone_ms == 2510,
            "an NPC's identity: its row's two files and scale"
        );
        Check(
            gadget && gadget->identity->kind == AgentKind::Gadget && gadget->gadget && gadget->gadget->model_file == 120 && item && item->identity->kind == AgentKind::Item && item->item && item->item->model_file == 130 && item->item->type == 3,
            "a gadget's class and an item's row"
        );
        Check(agent_at(11, 1800) && agent_at(11, 1800)->npc && agent_at(11, 1800)->npc->model_file == 211 && agent_at(11, 1700)->npc->model_file == 111, "an agent's model changed by the stream");
        const auto uses = recording.RowUses(0);
        Check(
            uses.size() == 4 && uses[0].npc == npc->npc && uses[0].most_at_once == 2 && uses[1].npc->npc == 8 && uses[1].npc == agent_at(11, 1800)->npc && uses[1].most_at_once == 1 && uses[2].gadget == gadget->gadget && uses[2].most_at_once == 1 &&
                uses[3].item == item->item && uses[3].most_at_once == 1 && recording.RowUses(1).empty(),
            "a chapter's rows: each version that held, of an NPC row, a gadget's class and an item's row, with the most agents holding it at once"
        );
        Check(is_at(10, 90, 0.f, 0.f, 0, false) && is_at(10, 1000, 60.f, 80.f, 0, true) && is_at(10, 1050, 63.f, 84.f, 0, true) && is_at(10, 2000, 90.f, 120.f, 0, true), "a walk by its order, between two ticks, and at a new speed");
        Check(is_at(14, 40, 5.f, 500.f, 0, true) && is_at(14, 100, 10.f, 500.f, 3, true) && is_at(14, 200, 15.f, 500.f, 3, true) && is_at(14, 2000, 100.f, 500.f, 4, false), "an agent made mid-walk: its detour, then its order's point, then standing");
        Check(is_at(11, 1000, 1080.f, 100.f, 5, true) && is_at(11, 1100, 1100.f, 100.f, 6, false), "a walk from a motion sample, by its leg then its order");
        Check(is_at(10, 3010, 10.f, 10.f, 1, false) && is_at(10, 3300, 10.f, 25.f, 1, true) && agent_at(10, 3300)->order_agent == 11 && is_at(10, 3600, 10.f, 35.f, 1, false), "placed at a point, sent after an agent, stopped");
        Check(
            !agent_at(11, 100)->z && Near(*agent_at(11, 200)->z, -5.5f) && Near(*agent_at(11, 250)->z, -6.f) && Near(*agent_at(11, 2000)->z, -7.f) && !agent_at(10, 1999)->z && Near(*agent_at(10, 2000)->z, 1.5f),
            "a height: unknown before its first sample, between two samples, held"
        );
        Check(Near(*agent_at(11, 1999)->z, -6.5f) && Near(*agent_at(10, 3995)->z, 9.f) && Near(*agent_at(10, 3999)->z, 9.f), "a height stamped before the keyframe written ahead of it, and one written after its chapter's last message");
        Check(Near(*agent_at(11, 100)->rotation, 0.25f) && Near(*agent_at(11, 200)->rotation, 1.5f) && Near(*agent_at(11, 2000)->rotation, 1.f) && !agent_at(13, 3000)->rotation, "a facing: its clip's, then its motion sample's, then its keyframe body's");
        Check(agent_at(11, 200)->drawn == true && !agent_at(11, 100)->drawn && !agent_at(10, 3000)->drawn, "whether a body is drawn");
        Check(npc->clip && npc->clip->clip == clip_a && npc->clip->started_ms == 30 && Near(*npc->clip->phase, 0.02f), "a clip started before its agent's 32");
        Check(
            !agent_at(10, 259)->clip && agent_at(10, 260)->clip->clip == clip_c && Near(*agent_at(10, 1260)->clip->phase, 2.f) && agent_at(10, 2000)->clip->started_ms == 260,
            "two starts in one millisecond: the later; its phase by its scale; a keyframe's body is that start"
        );
        Check(
            agent_at(10, 2000)->clip->clip == clip_c && agent_at(10, 1999)->model_state == 96u && agent_at(10, 2000)->model_state == 100u && Near(*agent_at(10, 2000)->rotation, 0.9f) && !agent_at(10, 259)->model_state,
            "a keyframe's body: the hook's start with the model state and the facing of the keyframe's moment"
        );
        Check(agent_at(11, 2000)->clip->clip == clip_d && !agent_at(11, 2000)->clip->phase && agent_at(11, 1999)->clip->clip == clip_a, "a keyframe body's clip of unknown start: its phase unknown");
        Check(
            Near(agent_at(10, 300)->health, 1.f) && Near(agent_at(10, 400)->health, 0.51f) && Near(agent_at(10, 450)->health, 0.315f) && Near(agent_at(10, 1000)->health, 0.37f) && Near(agent_at(10, 449)->energy, 1.f) &&
                Near(agent_at(10, 1000)->energy, 0.75f),
            "health set, regenerating, hit; energy spent"
        );
        Check(
            agent_at(10, 500)->effects.empty() && agent_at(10, 800)->effects.size() == 2 && agent_at(10, 810)->effects.size() == 1 && Near(agent_at(10, 1400)->effects[0].remaining, 0.1f) && agent_at(10, 1400)->effects[0].skill == 5 &&
                agent_at(10, 1500)->effects.empty(),
            "effects applied, removed, expired on the agents' clock"
        );
        Check(agent_at(11, 600)->auras.empty() && agent_at(11, 700)->auras == std::vector<uint32_t>{33} && agent_at(11, 910)->auras.empty(), "an aura added and removed");
        const auto casting = agent_at(10, 1000);
        Check(
            !agent_at(10, 709)->cast && casting->cast && casting->cast->skill == 5 && casting->cast->target == 11 && casting->cast->started_ms == 710 && casting->cast->row && casting->cast->row->activation == 2.f && !agent_at(10, 1310)->cast,
            "a cast from its start to its end, with its skill's row"
        );
        const auto flight = recording.Events(750, 750);
        Check(
            recording.Events(0, 5000).size() == 7 && flight.size() == 2 && flight[0].message == CharAgentProjectileLaunched && flight[0].flight_ms == 400 && flight[0].value == 77 && flight[1].value == 78 && flight[1].agent == 11 &&
                recording.Events(751, 800).empty(),
            "the one-off events in a window"
        );
        const auto props = recording.At(1500).props;
        Check(
            props.size() == 8 && std::ranges::contains(props, PropState{PropAnimate, 3, {2, 1}}) && std::ranges::contains(props, PropState{PropLayers, 3, {5, 1}}) && std::ranges::contains(props, PropState{PropLayers, 3, {6, 2}}) &&
                std::ranges::contains(props, PropState{PropColor, 4, {9, 0}}) && std::ranges::contains(props, PropState{gadget_team, 12, {3, 0}}) && recording.At(1000).props.empty() && recording.At(3700).props.size() == 5 &&
                recording.At(4100).props == std::vector{PropState{PropAnimate, 8, {1, 0}}},
            "props' and gadgets' states: each by its key, a gadget's gone with it, a chapter's from its keyframe"
        );
        Check(*recording.At(1199).camera == camera_a && *recording.At(1200).camera == camera_a && *recording.At(1260).camera == camera_b && !recording.At(4200).camera, "the camera: its latest sample or its chapter's first, a chapter's own");
        Check(
            agent_at(11, 2509) && agent_at(11, 2509)->identity->born_ms == 40 && !agent_at(11, 2510) && agent_at(11, 2610)->identity->born_ms == 2610 && !agent_at(11, 2610)->clip && agent_at(11, 2610)->npc->model_file == 111,
            "an agent destroyed and made again: two lives"
        );
        Check(
            agent_at(10, 2000)->visible_effects.size() == 1 && agent_at(10, 2000)->visible_effects[0].effect == 350 && agent_at(10, 2000)->visible_effects_ms == 2000 && agent_at(10, 1999)->visible_effects.empty(),
            "the effects shown on a body, from a keyframe"
        );
        Check(
            Near(agent_at(20, 4100)->health, 0.75f) && is_at(20, 4500, 40.f, 0.f, 0, true) && !agent_at(20, 4200)->clip->phase && Near(*agent_at(20, 4610)->clip->phase, 0.15f) && Near(*agent_at(20, 4100)->z, 3.f),
            "a chapter from its keyframe: health, walk, clip, height"
        );
        const std::vector<uint32_t> times = {0, 40, 95, 150, 260, 450, 800, 1050, 1500, 2000, 2510, 2610, 3300, 3999, 4000, 4100, 4610, 5000, 6000};
        std::vector<std::string> forward;
        for (const auto time_ms : times) {
            forward.push_back(Serialized(recording.At(time_ms), recording.Events(0, time_ms)));
        }
        for (auto i = times.size(); i-- > 0;) {
            Check(Serialized(recording.At(times[i]), recording.Events(0, times[i])) == forward[i], std::format("the state at {} ms is the same asked backward", times[i]));
        }
        const auto expectations_failed = failures;
        const auto file_passed = CheckFile(path);
        printf("\nself-test on %ls: %s\n", folder.c_str(), failures ? "FAILED" : "passed");
        return expectations_failed || !file_passed ? 1 : 0;
    }
} // namespace

int wmain(const int argc, const wchar_t* argv[])
{
    if (argc == 3 && wcscmp(argv[1], L"--self-test") == 0) {
        return SelfTest(argv[2]);
    }
    if (argc != 2) {
        printf("usage: TracksCheck <recording.gwrec>\n       TracksCheck --self-test <folder>\n");
        return 2;
    }
    const auto passed = CheckFile(argv[1]);
    printf("tracks: %s\n", passed ? "passed" : "FAILED");
    return passed ? 0 : 1;
}
