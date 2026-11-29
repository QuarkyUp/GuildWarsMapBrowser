#include "pch.h"

#include "Internal.h"

#include "GuiGlobalConstants.h"

#include <DirectXTex.h>
#include <Psapi.h>
#include <wincodec.h>

#include <fstream>
#include <map>
#include <ranges>
#include <sstream>

extern void ExitMapBrowser() noexcept;

namespace {
    using namespace DirectX;
    using std::chrono::steady_clock;

    struct WindowSettings {
        int width = 0;
        int height = 0;
        int x = 0;
        int y = 0;
        bool maximized = false;
    };

    std::vector<std::string> commands;
    size_t next_command = 0;
    bool commands_ended = false;
    std::filesystem::path output_folder;
    std::ofstream log_file;
    int steps_left = 0;
    double step_seconds = 0.;
    std::filesystem::path pending_shot;
    std::filesystem::path pending_places;
    std::filesystem::path pending_standing;
    WindowSettings saved_window;
    ReplayViewer::Cost whole_frame;
    int frames_counted = 0;
    int hidden_water = -1;
} // namespace

void ReplayViewer::Log(const std::string& line)
{
    FILETIME created, exited, kernel, user, now;
    GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
    GetSystemTimeAsFileTime(&now);
    const auto ticks = [](const FILETIME& time) {
        return (static_cast<uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
    };
    log_file << std::format("{:9.3f} s  {}", static_cast<double>(ticks(now) - ticks(created)) / 1e7, line) << std::endl;
}

size_t ReplayViewer::ReadCommands(const std::filesystem::path& command_file, const std::filesystem::path& folder)
{
    windowless = true;
    output_folder = folder;
    log_file.open(output_folder / command_file.filename().replace_extension(".log"));
    std::ifstream file(command_file);
    for (std::string line; std::getline(file, line);) {
        if (!line.empty() && line[0] != '#') {
            commands.push_back(line);
        }
    }
    // The pictures are 1280 x 720 whatever the window was last time, and the settings saved on leaving stay the watcher's own.
    saved_window = {GuiGlobalConstants::window_width, GuiGlobalConstants::window_height, GuiGlobalConstants::window_pos_x, GuiGlobalConstants::window_pos_y, GuiGlobalConstants::window_maximized};
    RECT frame = {0, 0, 1280, 720};
    AdjustWindowRect(&frame, WS_OVERLAPPEDWINDOW, FALSE);
    GuiGlobalConstants::window_width = frame.right - frame.left;
    GuiGlobalConstants::window_height = frame.bottom - frame.top;
    GuiGlobalConstants::window_pos_x = GuiGlobalConstants::window_pos_y = 0;
    GuiGlobalConstants::window_maximized = false;
    return commands.size();
}

// Runs the command file up to the next command that needs a frame drawn and gives that frame's wall step, or nothing once the file has ended.
std::optional<double> ReplayViewer::RunCommands(FileIndex& file_index)
{
    if (steps_left > 0) {
        steps_left--;
        return step_seconds;
    }
    while (next_command < commands.size()) {
        std::istringstream in(commands[next_command++]);
        std::string verb, word;
        in >> verb;
        if (verb == "time") {
            auto to_ms = 0.;
            in >> to_ms;
            replay_clock.Seek(to_ms);
        }
        else if (verb == "play") {
            in >> replay_clock.speed;
            replay_clock.playing = true;
        }
        else if (verb == "pause") {
            replay_clock.playing = false;
        }
        else if (verb == "steps") {
            in >> steps_left >> step_seconds;
            steps_left--;
            return step_seconds;
        }
        else if (verb == "clock") {
            Log(std::format("clock: {} ms, {}, speed {}", replay_clock.time_ms, replay_clock.playing ? "playing" : "paused", replay_clock.speed));
        }
        else if (verb == "key") {
            in >> word;
            const auto key = word == "space" ? ImGuiKey_Space : word == "left" ? ImGuiKey_LeftArrow : word == "right" ? ImGuiKey_RightArrow : word == "up" ? ImGuiKey_UpArrow : ImGuiKey_DownArrow;
            ImGui::GetIO().AddKeyEvent(key, true);
            ImGui::GetIO().AddKeyEvent(key, false);
        }
        else if (verb == "mouse") {
            auto x = 0.f, y = 0.f;
            in >> x >> y >> word;
            ImGui::GetIO().AddMousePosEvent(x, y);
            ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, word == "down");
        }
        else if (verb == "camera") {
            in >> word;
            recorder_camera = word == "recorder";
            if (!recorder_camera) {
                auto x = 0.f, y = 0.f, z = 0.f, yaw = 0.f, pitch = 0.f;
                in >> x >> y >> z >> yaw >> pitch;
                renderer->GetCamera()->SetPosition(x, y, z);
                renderer->GetCamera()->SetOrientation(XMConvertToRadians(pitch), XMConvertToRadians(yaw));
                Settle(renderer->GetCamera());
            }
        }
        else if (verb == "markers") {
            in >> word;
            show_markers = word == "on";
        }
        else if (verb == "bodies") {
            in >> word;
            show_bodies = word == "on";
        }
        else if (verb == "mirror") {
            in >> word;
            mirror_bodies = word == "on";
        }
        else if (verb == "water") {
            // The base draws its water by its mesh's number, whatever that mesh's own switch says: without the number neither the water nor its mirror pass is drawn.
            in >> word;
            if ((word == "on") == (renderer->GetWaterMeshId() < 0)) {
                renderer->SetWaterMeshId(std::exchange(hidden_water, renderer->GetWaterMeshId()));
            }
        }
        else if (verb == "only") {
            in >> only_agent;
        }
        else if (verb == "props") {
            in >> word;
            for (const auto& [model, meshes] : renderer->GetPropsMeshIds()) {
                for (const auto mesh : meshes) {
                    if (!(model & body_prop_key)) {
                        renderer->SetMeshShouldRender(mesh, word == "on");
                    }
                }
            }
        }
        else if (verb == "hide") {
            auto file_id = 0;
            in >> file_id;
            Log(std::format("hide {}: {} file ids taken out of the index", file_id, file_index.erase(file_id)));
        }
        else if (verb == "hidemod") {
            auto modulus = 1, remainder = 0;
            in >> modulus >> remainder;
            Log(std::format("hidemod {} {}: {} file ids taken out of the index", modulus, remainder, std::erase_if(file_index, [&](const auto& entry) {
                                return entry.first % modulus == remainder;
                            })));
        }
        else if (verb == "keeponly") {
            auto file_id = 0;
            in >> file_id;
            Log(std::format("keeponly {}: {} file ids taken out of the index", file_id, std::erase_if(file_index, [&](const auto& entry) {
                                return entry.first != file_id;
                            })));
        }
        else if (verb == "shot") {
            in >> word;
            pending_shot = output_folder / word;
            return 0.;
        }
        else if (verb == "places") {
            in >> word;
            pending_places = output_folder / word;
            return 0.;
        }
        else if (verb == "standing") {
            in >> word;
            pending_standing = output_folder / word;
            return 0.;
        }
        else if (verb == "rows") {
            in >> word;
            std::ofstream out(output_folder / word);
            std::map<uint32_t, Body> read;
            const auto in_archive = [&file_index](const uint32_t file) {
                return file_index.contains(static_cast<int>(file)) ? "found" : "absent";
            };
            for (size_t c = 0; c < recording.Chapters().size(); c++) {
                for (const auto& use : recording.RowUses(c)) {
                    if (use.npc) {
                        const auto& row = *use.npc;
                        out << std::format(
                            "row {} npc {} model {} {} texture {} {} adjustment {:#010x} appearance {:#x} flags {:#x} profession {} level {} most {} files {}", c + 1, row.npc, row.model_file, in_archive(row.model_file), row.texture_file,
                            row.texture_file ? in_archive(row.texture_file) : "none", row.scale, row.appearance, row.flags, row.profession, row.level, use.most_at_once, row.files.size()
                        );
                        for (const auto file : row.files) {
                            out << std::format(" {}", file);
                        }
                    }
                    else if (use.gadget) {
                        out << std::format("row {} gadget {} model {} {} flags {:#x} scale {} most {}", c + 1, use.gadget->gadget_class, use.gadget->model_file, in_archive(use.gadget->model_file), use.gadget->flags, use.gadget->scale, use.most_at_once);
                    }
                    else {
                        out << std::format("row {} item {} model {} {} type {} most {}", c + 1, use.item->item, use.item->model_file, in_archive(use.item->model_file), use.item->type, use.most_at_once);
                    }
                    out << "\n";
                    for (const auto file : BodyOf(use.npc, use.gadget, use.item).files) {
                        const auto& body = read.contains(file) ? read[file] : read[file] = LoadBody(file_index, file);
                        out << std::format(
                            "body {} {} {} {} meshes {} vertices {} triangles {} textures {} {} box {} {} {} {} {} {} seconds {:.4f}\n", c + 1, file, body.result, body.other_format ? "BB8" : "FA0", body.meshes.size(), body.vertices, body.triangles,
                            body.textures_loaded, body.textures_named, body.least.x, body.least.y, body.least.z, body.most.x, body.most.y, body.most.z, body.seconds
                        );
                    }
                }
            }
            Log(std::format("rows {}: {} body files read", word, read.size()));
        }
        else if (verb == "memory") {
            PROCESS_MEMORY_COUNTERS_EX counters{};
            GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters));
            Log(std::format("memory: {:.1f} MB private, {:.1f} MB working set", static_cast<double>(counters.PrivateUsage) / 1e6, static_cast<double>(counters.WorkingSetSize) / 1e6));
        }
        else if (verb == "heights") {
            in >> word;
            ReplayFile::Contents contents;
            std::string error;
            ReplayFile::Read(recording_path, contents, error);
            std::ofstream out(output_folder / word);
            auto written = 0;
            for (const auto& sample : contents.heights) {
                const auto then = recording.At(sample.time_ms);
                if (recording.Chapters()[then.chapter].map_file != shown_map_file) {
                    continue;
                }
                for (const auto& height : sample.agents) {
                    const auto agent = std::ranges::find(then.agents, height.agent, [](const ReplayTracks::AgentState& held) {
                        return held.identity->agent;
                    });
                    if (agent != then.agents.end()) {
                        out << std::format("{} {} {} {} {} {} {}\n", sample.time_ms, height.agent, agent->x, agent->y, agent->plane, height.z, GroundAt(renderer->GetTerrain(), agent->x, agent->y));
                        written++;
                    }
                }
            }
            Log(std::format("heights: {} recorded heights on map file {} written with the ground's height under each, {}", written, shown_map_file.value_or(0), word));
        }
        else if (verb == "cost") {
            const auto mean_us = [](const Cost& cost) {
                return frames_counted ? std::chrono::duration<double, std::micro>(cost.total).count() / frames_counted : 0.;
            };
            Log(std::format(
                "cost over {} frames with no load: the state, the markers and the bodies {:.1f} us a frame (most {:.1f}); from the frame's update to its scene drawn {:.1f} us (most {:.1f})", frames_counted, mean_us(our_part),
                std::chrono::duration<double, std::micro>(our_part.most).count(), mean_us(whole_frame), std::chrono::duration<double, std::micro>(whole_frame.most).count()
            ));
            our_part = whole_frame = {};
            frames_counted = 0;
        }
    }
    if (!commands_ended) {
        commands_ended = true;
        GuiGlobalConstants::window_width = saved_window.width;
        GuiGlobalConstants::window_height = saved_window.height;
        GuiGlobalConstants::window_pos_x = saved_window.x;
        GuiGlobalConstants::window_pos_y = saved_window.y;
        GuiGlobalConstants::window_maximized = saved_window.maximized;
        Log("done");
        ExitMapBrowser();
    }
    return std::nullopt;
}

void ReplayViewer::SceneDrawn()
{
    if (frame_counted) {
        whole_frame.Add(steady_clock::now() - frame_started);
        frames_counted++;
    }
    if (!pending_shot.empty()) {
        ScratchImage image;
        auto result = CaptureTexture(device->GetD3DDevice(), device->GetD3DDeviceContext(), device->GetRenderTarget(), image);
        if (SUCCEEDED(result)) {
            result = SaveToWICFile(*image.GetImage(0, 0, 0), WIC_FLAGS_FORCE_SRGB, GetWICCodec(WIC_CODEC_PNG), pending_shot.c_str(), &GUID_WICPixelFormat24bppBGR);
        }
        Log(std::format(
            "shot {}: result {:#x}, clock {} ms, {} markers and {} bodies of {} agents", pending_shot.filename().string(), static_cast<uint32_t>(result), replay_clock.time_ms, show_markers ? placed.size() : 0, standing.size(), state.agents.size()
        ));
        pending_shot.clear();
    }
    if (!pending_standing.empty()) {
        const auto camera = renderer->GetCamera();
        const auto size = device->GetOutputSize();
        const auto width = static_cast<float>(size.right - size.left);
        const auto height = static_cast<float>(size.bottom - size.top);
        const auto view_projection = camera->GetView() * camera->GetProj();
        const auto eye = camera->GetPosition3f();
        ScratchImage picked;
        const auto result = CaptureTexture(device->GetD3DDevice(), device->GetD3DDeviceContext(), device->GetPickingRenderTarget(), picked);
        std::ofstream out(pending_standing);
        const auto present = [](const ReplayTracks::AgentKind kind) {
            return std::ranges::count_if(state.agents, [kind](const ReplayTracks::AgentState& agent) {
                return agent.identity->kind == kind && !(agent.drawn && !*agent.drawn);
            });
        };
        out << std::format(
            "clock {} picture {} {} camera {} {} {} picking {:#x} npcs {} gadgets {} items {}\n", replay_clock.time_ms, width, height, eye.x, eye.y, eye.z, static_cast<uint32_t>(result), present(ReplayTracks::AgentKind::Npc),
            present(ReplayTracks::AgentKind::Gadget), present(ReplayTracks::AgentKind::Item)
        );
        if (SUCCEEDED(result)) {
            const auto& image = *picked.GetImage(0, 0, 0);
            const auto id_at = [&image](const size_t x, const size_t y) {
                const auto pixel = image.pixels + y * image.rowPitch + x * 4;
                return static_cast<int>(pixel[0] << 16 | pixel[1] << 8 | pixel[2]);
            };
            std::unordered_map<int, size_t> owners;
            for (size_t s = 0; s < standing.size(); s++) {
                for (const auto mesh : *standing[s].meshes) {
                    owners[mesh] = s;
                }
            }
            std::unordered_set<int> props;
            for (const auto& [model, meshes] : renderer->GetPropsMeshIds()) {
                if (!(model & body_prop_key)) {
                    props.insert(meshes.begin(), meshes.end());
                }
            }
            std::vector<size_t> anywhere(standing.size());
            for (size_t y = 0; y < image.height; y++) {
                for (size_t x = 0; x < image.width; x++) {
                    if (const auto owner = owners.find(id_at(x, y)); owner != owners.end()) {
                        anywhere[owner->second]++;
                    }
                }
            }
            for (size_t s = 0; s < standing.size(); s++) {
                const auto& stands = standing[s];
                const auto& box = looks[static_cast<size_t>(stands.agent->identity->kind)].size;
                const auto& least = stands.body->least;
                const auto& most = stands.body->most;
                auto left = FLT_MAX, top = FLT_MAX, right = -FLT_MAX, bottom = -FLT_MAX, nearest = FLT_MAX;
                auto body_left = FLT_MAX, body_top = FLT_MAX, body_right = -FLT_MAX, body_bottom = -FLT_MAX, body_nearest = FLT_MAX;
                for (auto corner = 0; corner < 8; corner++) {
                    const auto clip = XMVector3Transform(XMVectorSet(corner & 1 ? box.x / 2.f : -box.x / 2.f, corner & 2 ? box.y : 0.f, corner & 4 ? box.z / 2.f : -box.z / 2.f, 0.f), XMLoadFloat4x4(&stands.stood) * view_projection);
                    const auto depth = XMVectorGetW(clip);
                    nearest = std::min(nearest, depth);
                    left = std::min(left, (XMVectorGetX(clip) / depth + 1.f) / 2.f * width);
                    right = std::max(right, (XMVectorGetX(clip) / depth + 1.f) / 2.f * width);
                    top = std::min(top, (1.f - XMVectorGetY(clip) / depth) / 2.f * height);
                    bottom = std::max(bottom, (1.f - XMVectorGetY(clip) / depth) / 2.f * height);
                    const auto body_clip = XMVector3Transform(
                        XMVectorSet(corner & 1 ? most.x : least.x, corner & 2 ? most.y : least.y, corner & 4 ? most.z : least.z, 0.f), XMMatrixScaling(stands.scale, stands.scale, stands.scale) * XMLoadFloat4x4(&stands.stood) * view_projection
                    );
                    const auto body_depth = XMVectorGetW(body_clip);
                    body_nearest = std::min(body_nearest, body_depth);
                    body_left = std::min(body_left, (XMVectorGetX(body_clip) / body_depth + 1.f) / 2.f * width);
                    body_right = std::max(body_right, (XMVectorGetX(body_clip) / body_depth + 1.f) / 2.f * width);
                    body_top = std::min(body_top, (1.f - XMVectorGetY(body_clip) / body_depth) / 2.f * height);
                    body_bottom = std::max(body_bottom, (1.f - XMVectorGetY(body_clip) / body_depth) / 2.f * height);
                }
                size_t own = 0, of_bodies = 0, of_props = 0, of_terrain = 0, of_rest = 0, in_box = 0;
                if (nearest > 0.f && right >= 0.f && left < width && bottom >= 0.f && top < height) {
                    for (auto y = static_cast<size_t>(std::max(top, 0.f)); y <= static_cast<size_t>(std::min(bottom, height - 1.f)); y++) {
                        for (auto x = static_cast<size_t>(std::max(left, 0.f)); x <= static_cast<size_t>(std::min(right, width - 1.f)); x++) {
                            const auto id = id_at(x, y);
                            const auto owner = owners.find(id);
                            in_box++;
                            own += owner != owners.end() && owner->second == s;
                            of_bodies += owner != owners.end() && standing[owner->second].agent != stands.agent;
                            of_props += props.contains(id);
                            of_terrain += id == renderer->GetTerrainMeshId();
                        }
                    }
                    of_rest = in_box - own - of_bodies - of_props - of_terrain;
                }
                size_t own_in_stored_box = 0;
                if (body_nearest > 0.f && body_right >= 0.f && body_left < width && body_bottom >= 0.f && body_top < height) {
                    for (auto y = static_cast<size_t>(std::max(body_top, 0.f)); y <= static_cast<size_t>(std::min(body_bottom, height - 1.f)); y++) {
                        for (auto x = static_cast<size_t>(std::max(body_left, 0.f)); x <= static_cast<size_t>(std::min(body_right, width - 1.f)); x++) {
                            const auto owner = owners.find(id_at(x, y));
                            own_in_stored_box += owner != owners.end() && owner->second == s;
                        }
                    }
                }
                const XMFLOAT3 centre = {stands.stood._41, stands.ground + box.y / 2.f, stands.stood._43};
                auto ground_between = false;
                for (auto i = 1; i < 256 && !ground_between; i++) {
                    const auto point = XMVectorLerp(XMLoadFloat3(&eye), XMLoadFloat3(&centre), static_cast<float>(i) / 256.f);
                    ground_between = XMVectorGetY(point) < GroundAt(renderer->GetTerrain(), XMVectorGetX(point), XMVectorGetZ(point));
                }
                out << std::format(
                    "{} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {}\n", stands.agent->identity->agent, static_cast<int>(stands.agent->identity->kind),
                    stands.agent->gadget ? stands.agent->gadget->gadget_class
                    : stands.agent->item ? stands.agent->item->item
                                         : stands.agent->npc->npc,
                    stands.file, stands.agent->x, stands.agent->y, stands.ground, stands.agent->z.has_value(), stands.agent->rotation ? std::format("{}", *stands.agent->rotation) : "none", stands.scale, stands.ground + stands.scale * stands.body->least.y,
                    stands.ground + stands.scale * stands.body->most.y, nearest, left, top, right, bottom, in_box, own, of_bodies, of_props, of_terrain, of_rest, anywhere[s], ground_between, body_nearest, body_left, body_top, body_right, body_bottom,
                    own_in_stored_box
                );
            }
        }
        Log(std::format("standing {}: {} bodies", pending_standing.filename().string(), standing.size()));
        pending_standing.clear();
    }
    if (!pending_places.empty()) {
        const auto camera = renderer->GetCamera();
        const auto size = device->GetOutputSize();
        const auto view_projection = camera->GetView() * camera->GetProj();
        const auto eye = camera->GetPosition3f();
        std::ofstream out(pending_places);
        out << std::format("clock {} picture {} {} camera {} {} {}", replay_clock.time_ms, size.right - size.left, size.bottom - size.top, eye.x, eye.y, eye.z);
        if (state.camera) {
            XMFLOAT3 look_at;
            XMStoreFloat3(&look_at, World(state.camera->look_at));
            out << std::format(" look_at {} {} {} field_of_view {}", look_at.x, look_at.y, look_at.z, state.camera->field_of_view);
        }
        out << "\n";
        for (const auto& [agent, centre] : placed) {
            const auto clip = XMVector3Transform(XMLoadFloat3(&centre), view_projection);
            const auto depth = XMVectorGetW(clip);
            auto ground_between = false;
            for (auto i = 1; i < 256 && !ground_between; i++) {
                const auto point = XMVectorLerp(XMLoadFloat3(&eye), XMLoadFloat3(&centre), static_cast<float>(i) / 256.f);
                ground_between = XMVectorGetY(point) < GroundAt(renderer->GetTerrain(), XMVectorGetX(point), XMVectorGetZ(point));
            }
            out << std::format(
                "{} {} {} {} {} {} {} {} {} {} {} {}\n", agent->identity->agent, static_cast<int>(agent->identity->kind), agent->x, agent->y, centre.y, (XMVectorGetX(clip) / depth + 1.f) / 2.f * static_cast<float>(size.right - size.left),
                (1.f - XMVectorGetY(clip) / depth) / 2.f * static_cast<float>(size.bottom - size.top), depth, agent->z.has_value(), agent->rotation ? std::format("{}", *agent->rotation) : "none", agent->walking, ground_between
            );
        }
        Log(std::format("places {}: {} markers", pending_places.filename().string(), placed.size()));
        pending_places.clear();
    }
}
