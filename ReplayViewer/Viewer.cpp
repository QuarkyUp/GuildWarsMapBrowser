#include "pch.h"

#include "Viewer.h"

#include "Tracks.h"

#include "DeviceResources.h"
#include "GuiGlobalConstants.h"
#include "draw_dat_browser.h"

#include <DirectXTex.h>
#include <Psapi.h>
#include <shellapi.h>
#include <wincodec.h>

#include <chrono>
#include <fstream>
#include <ranges>
#include <sstream>

extern void ExitMapBrowser() noexcept;
extern int selected_map_file_index;

namespace {
    using namespace DirectX;
    using std::chrono::steady_clock;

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
        XMFLOAT3 size;
        XMFLOAT4 colour;
    };

    struct Marker {
        int body = -1;
        int nose = -1;
    };

    struct Placed {
        const ReplayTracks::AgentState* agent = nullptr;
        XMFLOAT3 centre{};
    };

    struct Body {
        std::string result;
        bool other_format = false;
        std::vector<Mesh> meshes;
        std::vector<PerObjectCB> looks;
        std::vector<std::vector<int>> textures;
        PixelShaderType shader = PixelShaderType::OldModel;
        XMFLOAT3 least{};
        XMFLOAT3 most{};
        size_t vertices = 0;
        size_t triangles = 0;
        size_t textures_named = 0;
        size_t textures_loaded = 0;
        double seconds = 0.;
        std::vector<std::vector<int>> instances;
        size_t used = 0;
    };

    struct Standing {
        const ReplayTracks::AgentState* agent = nullptr;
        uint32_t file = 0;
        const Body* body = nullptr;
        const std::vector<int>* meshes = nullptr;
        XMFLOAT4X4 stood{};
        float ground = 0.f;
        float scale = 1.f;
    };

    struct WindowSettings {
        int width = 0;
        int height = 0;
        int x = 0;
        int y = 0;
        bool maximized = false;
    };

    struct Cost {
        steady_clock::duration total{};
        steady_clock::duration most{};

        void Add(const steady_clock::duration spent)
        {
            total += spent;
            most = std::max(most, spent);
        }
    };

    // Indexed by ReplayTracks::AgentKind: an NPC, a player, a gadget, an item, anything else.
    const std::array<Look, 5> looks = {{
        {{36.f, 80.f, 36.f}, {1.f, 128.f / 255.f, 0.f, 1.f}},
        {{36.f, 80.f, 36.f}, {0.f, 128.f / 255.f, 1.f, 1.f}},
        {{48.f, 48.f, 48.f}, {0.f, 1.f, 128.f / 255.f, 1.f}},
        {{20.f, 20.f, 20.f}, {1.f, 1.f, 0.f, 1.f}},
        {{28.f, 28.f, 28.f}, {1.f, 0.f, 1.f, 1.f}},
    }};
    constexpr XMFLOAT3 nose_size = {8.f, 8.f, 30.f};
    constexpr uint32_t composite_row = 0x4;
    // Bodies are added through the map's own call for its props, under keys no prop's index reaches.
    constexpr uint32_t body_prop_key = 0x80000000;
    constexpr std::array speeds = {-4., -2., -1., -0.5, -0.25, 0.25, 0.5, 1., 2., 4.};

    std::wstring archive_path;
    std::filesystem::path recording_path;
    ReplayTracks::Recording recording;
    ReplayTracks::State state;
    Clock replay_clock;
    bool clock_held = false;
    std::optional<uint32_t> shown_map_file;
    std::optional<size_t> shown_chapter;
    std::vector<int> absent_files;
    size_t absent_terrain_textures = 0;
    bool recorder_camera = false;
    bool camera_pending = false;
    bool show_markers = true;
    std::vector<Marker> markers;
    std::vector<Placed> placed;
    size_t markers_shown = 0;
    bool show_bodies = true;
    std::map<uint32_t, Body> bodies;
    std::optional<size_t> bodies_chapter;
    std::vector<Standing> standing;
    uint32_t only_agent = 0;
    DATManager* archive = nullptr;
    MapRenderer* renderer = nullptr;
    DX::DeviceResources* device = nullptr;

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
    steady_clock::time_point frame_started;
    bool frame_counted = false;
    Cost our_part;
    Cost whole_frame;
    int frames_counted = 0;

    void Log(const std::string& line)
    {
        FILETIME created, exited, kernel, user, now;
        GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
        GetSystemTimeAsFileTime(&now);
        const auto ticks = [](const FILETIME& time) {
            return (static_cast<uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
        };
        log_file << std::format("{:9.3f} s  {}", static_cast<double>(ticks(now) - ticks(created)) / 1e7, line) << std::endl;
    }

    // The recording's x and y lie on the map's ground plane and its z grows downward: the map's own space is (x, -z, y), y up.
    XMVECTOR World(const std::array<float, 3>& point)
    {
        return XMVectorSet(point[0], -point[2], point[1], 0.f);
    }

    float GroundAt(const Terrain* terrain, const float x, const float y)
    {
        if (!terrain) {
            return 0.f;
        }
        const auto& bounds = terrain->m_bounds;
        return terrain->get_height_at(std::clamp(x, bounds.map_min_x, bounds.map_max_x), std::clamp(y, bounds.map_min_z, bounds.map_max_z));
    }

    // The client makes a composite row's model of the files message 87 lists; such a row's own model file holds its clips and no geometry.
    std::span<const uint32_t> BodyFiles(const ReplayTracks::NpcRow& row)
    {
        return row.flags & composite_row ? std::span<const uint32_t>(row.files) : std::span(&row.model_file, 1);
    }

    // A body file read as the base's model case reads a model (draw_dat_browser.cpp), without its model viewer, its animation state or its search of the archive for clips.
    Body LoadBody(ReplayViewer::FileIndex& file_index, const uint32_t file_id)
    {
        Body body;
        const auto started = steady_clock::now();
        const ReplayViewer::NamedFiles named(archive, file_index);
        const auto found = named.find(static_cast<int>(file_id));
        if (found == named.end()) {
            body.result = "absent";
            return body;
        }
        const auto index = found->second.at(0);
        if (archive->get_MFT()[index].type != FFNA_Type2) {
            body.result = "not-a-model-file";
            return body;
        }
        const auto texture_manager = renderer->GetTextureManager();
        const auto build = [&](auto& file, const bool textures_available) {
            if (!file.parsed_correctly) {
                body.result = "refused-by-the-parser";
                return;
            }
            const auto& geometry = file.geometry_chunk;
            std::vector<std::pair<uint32_t, Mesh>> ordered;
            for (size_t i = 0; i < geometry.models.size(); i++) {
                const auto& model = geometry.models[i];
                AMAT_file material;
                if constexpr (requires { file.AMAT_filenames_chunk; }) {
                    if (const auto& materials = file.AMAT_filenames_chunk.texture_filenames; !materials.empty() && !geometry.uts1.empty()) {
                        const auto groups = geometry.tex_and_vertex_shader_struct.uts0.size();
                        const auto group = geometry.uts1[(groups ? model.unknown % groups : model.unknown) % geometry.uts1.size()];
                        const auto& material_name = materials[((group.some_flags0 >> 8) & 0xFF) % materials.size()];
                        if (const auto material_file = named.find(decode_filename(material_name.id0, material_name.id1)); material_file != named.end()) {
                            material = archive->parse_amat_file(material_file->second.at(0));
                        }
                    }
                }
                auto mesh = file.GetMesh(static_cast<int>(i), material);
                mesh.center = {(model.maxX - model.minX) / 2.f, (model.maxY - model.minY) / 2.f, (model.maxZ - model.minZ) / 2.f};
                if (!mesh.indices.empty() && mesh.indices.size() % 3 == 0) {
                    ordered.emplace_back(material.GRMT_chunk.sort_order, std::move(mesh));
                }
            }
            std::ranges::stable_sort(ordered, {}, &std::pair<uint32_t, Mesh>::first);
            if (ordered.empty()) {
                body.result = "no-geometry";
                return;
            }
            // A texture the archive lacks keeps its place in the model's list, so that the others stay the ones each mesh names.
            std::vector<int> texture_ids;
            std::vector<TextureType> texture_types;
            if (textures_available) {
                const auto& names = file.texture_filenames_chunk.texture_filenames;
                texture_ids.assign(names.size(), -1);
                texture_types.resize(names.size());
                body.textures_named = names.size();
                for (size_t j = 0; j < names.size(); j++) {
                    const auto texture_file = decode_filename(names[j].id0, names[j].id1);
                    const auto texture = named.find(texture_file);
                    if (texture == named.end()) {
                        continue;
                    }
                    DatTexture decoded;
                    texture_ids[j] = texture_manager->GetTextureIdByHash(texture_file);
                    if (archive->get_MFT()[texture->second.at(0)].type == DDS) {
                        const auto dds = archive->parse_dds_file(texture->second.at(0));
                        texture_manager->CreateTextureFromDDSInMemory(dds.data(), dds.size(), &texture_ids[j], &decoded.width, &decoded.height, decoded.rgba_data, texture_file);
                        decoded.texture_type = DDSt;
                    }
                    else {
                        decoded = archive->parse_ffna_texture_file(texture->second.at(0));
                        if (texture_ids[j] < 0 && decoded.width > 0 && decoded.height > 0 && !decoded.rgba_data.empty()) {
                            texture_manager->CreateTextureFromRGBA(decoded.width, decoded.height, decoded.rgba_data.data(), &texture_ids[j], texture_file);
                        }
                    }
                    texture_types[j] = decoded.texture_type;
                    body.textures_loaded += texture_ids[j] >= 0;
                }
            }
            body.least = {FLT_MAX, FLT_MAX, FLT_MAX};
            body.most = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
            for (auto& mesh : ordered | std::views::values) {
                PerObjectCB look;
                std::vector<int> mesh_textures;
                std::vector<uint8_t> pairs_uv;
                std::vector<uint8_t> pairs_blend;
                std::vector<TextureType> pairs_type;
                for (size_t j = 0; mesh.uv_coord_indices.size() == mesh.tex_indices.size() && j < mesh.tex_indices.size(); j++) {
                    if (const auto named_texture = mesh.tex_indices[j]; named_texture < texture_ids.size() && texture_ids[named_texture] >= 0) {
                        mesh_textures.push_back(texture_ids[named_texture]);
                        pairs_uv.push_back(mesh.uv_coord_indices[j]);
                        pairs_blend.push_back(j < mesh.blend_flags.size() ? mesh.blend_flags[j] : uint8_t{0});
                        pairs_type.push_back(texture_types[named_texture]);
                    }
                }
                if (mesh_textures.size() < MAX_NUM_TEX_INDICES) {
                    look.num_uv_texture_pairs = static_cast<uint32_t>(mesh_textures.size());
                    for (size_t j = 0; j < mesh_textures.size(); j++) {
                        look.uv_indices[j / 4][j % 4] = pairs_uv[j];
                        look.texture_indices[j / 4][j % 4] = static_cast<uint32_t>(j);
                        look.blend_flags[j / 4][j % 4] = pairs_blend[j];
                        look.texture_types[j / 4][j % 4] = static_cast<uint32_t>(pairs_type[j]);
                    }
                }
                else {
                    mesh_textures.clear();
                }
                for (const auto& vertex : mesh.vertices) {
                    XMStoreFloat3(&body.least, XMVectorMin(XMLoadFloat3(&body.least), XMLoadFloat3(&vertex.position)));
                    XMStoreFloat3(&body.most, XMVectorMax(XMLoadFloat3(&body.most), XMLoadFloat3(&vertex.position)));
                }
                body.vertices += mesh.vertices.size();
                body.triangles += mesh.indices.size() / 3;
                body.looks.push_back(look);
                body.textures.push_back(std::move(mesh_textures));
                body.meshes.push_back(std::move(mesh));
            }
            body.shader = geometry.unknown_tex_stuff1.empty() ? PixelShaderType::OldModel : PixelShaderType::NewModel;
            body.result = "loaded";
        };
        body.other_format = archive->is_other_model_format(index);
        if (body.other_format) {
            auto file = archive->parse_ffna_model_file_other(index);
            build(file, file.has_inline_textures || file.textures_parsed_correctly);
        }
        else {
            auto file = archive->parse_ffna_model_file(index);
            build(file, file.textures_parsed_correctly);
        }
        body.seconds = std::chrono::duration<double>(steady_clock::now() - started).count();
        return body;
    }

    // The base's shadow and reflection passes put the camera back from its pitch and yaw, which moves a direction they did not make: it is given one they keep.
    void Settle(Camera* camera)
    {
        auto pitch = 0.f, yaw = 0.f;
        auto tries = 8;
        do {
            pitch = camera->GetPitch();
            yaw = camera->GetYaw();
            camera->SetOrientation(pitch, yaw);
        } while ((camera->GetPitch() != pitch || camera->GetYaw() != yaw) && --tries);
    }

    // Runs the command file up to the next command that needs a frame drawn and gives that frame's wall step, or nothing once the file has ended.
    std::optional<double> RunCommands(ReplayViewer::FileIndex& file_index)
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
                    for (const auto& use : recording.NpcUses(c)) {
                        const auto& row = *use.row;
                        out << std::format(
                            "row {} {} model {} {} texture {} {} adjustment {:#010x} appearance {:#x} flags {:#x} profession {} level {} most {} files {}", c + 1, row.npc, row.model_file, in_archive(row.model_file), row.texture_file,
                            row.texture_file ? in_archive(row.texture_file) : "none", row.scale, row.appearance, row.flags, row.profession, row.level, use.most_at_once, row.files.size()
                        );
                        for (const auto file : row.files) {
                            out << std::format(" {}", file);
                        }
                        out << "\n";
                        for (const auto file : BodyFiles(row)) {
                            const auto& body = read.contains(file) ? read[file] : read[file] = LoadBody(file_index, file);
                            out << std::format(
                                "body {} {} {} {} {} meshes {} vertices {} triangles {} textures {} {} box {} {} {} {} {} {} seconds {:.4f}\n", c + 1, row.npc, file, body.result, body.other_format ? "BB8" : "FA0", body.meshes.size(), body.vertices,
                                body.triangles, body.textures_loaded, body.textures_named, body.least.x, body.least.y, body.least.z, body.most.x, body.most.y, body.most.z, body.seconds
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
} // namespace

void ReplayViewer::Start()
{
    auto count = 0;
    const auto arguments = CommandLineToArgvW(GetCommandLineW(), &count);
    if (arguments && count >= 4 && arguments[1] == std::wstring_view(L"--replay")) {
        active = true;
        archive_path = arguments[2];
        recording_path = arguments[3];
        if (count >= 7 && arguments[4] == std::wstring_view(L"--frames")) {
            windowless = true;
            output_folder = arguments[6];
            log_file.open(output_folder / std::filesystem::path(arguments[5]).filename().replace_extension(".log"));
            std::ifstream file(arguments[5]);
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
        }
        std::string error;
        if (!std::filesystem::exists(archive_path)) {
            error = "The archive given after --replay is not there.";
        }
        else if (ReplayTracks::Recording::Open(recording_path, recording, error) && recording.Chapters().empty()) {
            error = "The recording holds no chapter.";
        }
        if (!error.empty()) {
            if (windowless) {
                Log(error);
            }
            else {
                MessageBoxA(nullptr, error.c_str(), "Replay viewer", MB_ICONERROR | MB_OK);
            }
            ExitProcess(1);
        }
        replay_clock.duration_ms = recording.DurationMs();
        if (windowless) {
            Log(std::format("started: {} commands, a recording of {} ms in {} chapters", commands.size(), recording.DurationMs(), recording.Chapters().size()));
            for (const auto& chapter : recording.Chapters()) {
                Log(std::format("chapter from {} ms to {} ms: map {}, map file {}", chapter.time_ms, chapter.end_ms, chapter.map_id, chapter.map_file));
            }
        }
    }
    LocalFree(arguments);
}

bool ReplayViewer::KeysAct()
{
    return !active || (!windowless && device && GetForegroundWindow() == device->GetWindow());
}

ReplayViewer::FileIndex::iterator ReplayViewer::NamedFiles::find(const int file_id) const
{
    const auto found = index.find(file_id);
    if (found == index.end()) {
        if (std::ranges::find(absent_files, file_id) == absent_files.end()) {
            absent_files.push_back(file_id);
        }
    }
    else if (dat_manager->get_MFT()[found->second.at(0)].type == NOTREAD) {
        delete[] dat_manager->read_file(found->second.at(0));
    }
    return found;
}

void ReplayViewer::KeepTerrainTextureSlots(std::vector<DatTexture>& textures)
{
    if (textures.empty()) {
        textures.emplace_back();
    }
    const auto sized = std::ranges::find_if(textures, [](const DatTexture& texture) {
        return texture.width > 0;
    });
    const auto width = sized == textures.end() ? 4 : sized->width;
    const auto height = sized == textures.end() ? 4 : sized->height;
    absent_terrain_textures = 0;
    for (auto& texture : textures) {
        if (texture.width == 0) {
            texture = {width, height, std::vector<RGBA>(static_cast<size_t>(width) * height), {}};
            absent_terrain_textures++;
        }
    }
}

void ReplayViewer::Update(const double wall_seconds, DATManager* dat_manager, FileIndex& file_index, MapRenderer* map_renderer, DX::DeviceResources* device_resources)
{
    if (!active) {
        return;
    }
    archive = dat_manager;
    renderer = map_renderer;
    device = device_resources;
    frame_counted = false;
    if (dat_manager->m_initialization_state == InitializationState::NotStarted) {
        // The archive's own table maps file ids to entries: the scan that reads every file once for its type is left out.
        const auto before = steady_clock::now();
        if (!dat_manager->Init(archive_path, false)) {
            ExitProcess(1);
        }
        if (windowless) {
            Log(std::format("the archive's table read in {:.2f} s", std::chrono::duration<double>(steady_clock::now() - before).count()));
        }
        return;
    }
    if (file_index.empty()) {
        return;
    }
    const auto step = windowless ? RunCommands(file_index) : wall_seconds;
    if (!step) {
        return;
    }
    if (clock_held) {
        clock_held = false;
    }
    else {
        replay_clock.Advance(*step);
    }

    frame_started = steady_clock::now();
    state = recording.At(static_cast<uint32_t>(replay_clock.time_ms));
    const auto map_file = recording.Chapters()[state.chapter].map_file;
    const auto loading = shown_map_file != map_file;
    if (windowless && shown_chapter != state.chapter) {
        Log(std::format("chapter {} entered at {} ms: map {}, map file {}{}", state.chapter + 1, state.time_ms, recording.Chapters()[state.chapter].map_id, map_file, loading ? "" : ", the file shown already: nothing to load"));
    }
    shown_chapter = state.chapter;
    if (loading) {
        shown_map_file = map_file;
        absent_files.clear();
        absent_terrain_textures = 0;
        const auto found = file_index.find(static_cast<int>(map_file));
        if (found == file_index.end()) {
            absent_files.push_back(static_cast<int>(map_file));
            map_renderer->ClearSceneForModeSwitch();
            selected_map_file_index = -1;
        }
        else {
            // parse_file takes the file's type from a copy of the table made before it reads the file: with no scan, a read here gives it.
            delete[] dat_manager->read_file(found->second.at(0));
            parse_file(dat_manager, found->second.at(0), map_renderer, file_index);
        }
        // Wall time spent loading is not replay time; in the window a new map is first seen from where the recorder's camera was.
        clock_held = true;
        camera_pending = !windowless;
        if (windowless) {
            std::string first_absent;
            for (const auto file_id : absent_files | std::views::take(40)) {
                first_absent += std::format(" {}", file_id);
            }
            Log(std::format(
                "map file {} at {} ms: {:.2f} s, terrain {}, {} files absent of which {} terrain textures; the first absent, in the order asked:{}", map_file, state.time_ms, std::chrono::duration<double>(steady_clock::now() - frame_started).count(),
                map_renderer->GetTerrain() ? "built" : "none", absent_files.size(), absent_terrain_textures, first_absent
            ));
        }
    }
    map_renderer->SetTimeGiven(replay_clock.time_ms / 1000.);

    const auto mesh_manager = map_renderer->GetMeshManager();
    standing.clear();
    if (bodies_chapter && (loading || bodies_chapter != state.chapter)) {
        for (const auto& [file, body] : bodies) {
            for (const auto mesh : body.instances | std::views::join) {
                mesh_manager->RemoveMesh(mesh);
            }
            map_renderer->GetPropsMeshIds().erase(body_prop_key | file);
        }
        bodies.clear();
        bodies_chapter.reset();
    }
    if (show_bodies && !bodies_chapter) {
        // A chapter's bodies load with it, as many of each as its agents ever hold at once: no frame then depends on which were met before.
        const auto before = steady_clock::now();
        std::map<uint32_t, uint32_t> needed;
        for (const auto& use : recording.NpcUses(state.chapter)) {
            for (const auto file : BodyFiles(*use.row)) {
                needed[file] += use.most_at_once;
            }
        }
        size_t instances = 0;
        std::map<std::string, size_t> results;
        for (const auto& [file, count] : needed) {
            if (!count) {
                continue;
            }
            auto& body = bodies[file] = LoadBody(file_index, file);
            results[body.result]++;
            for (uint32_t n = 0; n < count && !body.meshes.empty(); n++) {
                auto instance_looks = body.looks;
                body.instances.push_back(map_renderer->AddProp(body.meshes, instance_looks, body_prop_key | file, body.shader));
                for (size_t i = 0; i < body.meshes.size(); i++) {
                    mesh_manager->SetTexturesForMesh(body.instances.back()[i], map_renderer->GetTextureManager()->GetTextures(body.textures[i]), 3);
                    mesh_manager->SetMeshShouldRender(body.instances.back()[i], false);
                }
                instances++;
            }
        }
        bodies_chapter = state.chapter;
        clock_held = true;
        if (windowless) {
            std::string by_result;
            for (const auto& [result, count] : results) {
                by_result += std::format(" {} {}", count, result);
            }
            Log(std::format(
                "bodies of chapter {} at {} ms: {:.2f} s, {} files named by rows an agent holds:{}; {} instances", state.chapter + 1, state.time_ms, std::chrono::duration<double>(steady_clock::now() - before).count(), bodies.size(), by_result, instances
            ));
        }
    }
    for (auto& body : bodies | std::views::values) {
        body.used = 0;
    }
    placed.clear();
    for (const auto& agent : state.agents) {
        if ((agent.drawn && !*agent.drawn) || (only_agent && agent.identity->agent != only_agent)) {
            continue;
        }
        if (placed.size() == markers.size()) {
            markers.push_back({mesh_manager->AddBox({1.f, 1.f, 1.f}), mesh_manager->AddBox({1.f, 1.f, 1.f})});
            mesh_manager->SetMeshShouldRender(markers.back().body, false);
            mesh_manager->SetMeshShouldRender(markers.back().nose, false);
        }
        const auto& look = looks[static_cast<size_t>(agent.identity->kind)];
        const auto ground = agent.z ? -*agent.z : GroundAt(map_renderer->GetTerrain(), agent.x, agent.y);
        // A facing r looks along (cos r, sin r) on the ground plane, and a turn about the map's up axis carries the marker's front (0, 0, 1) to (sin, 0, cos).
        const auto stood = XMMatrixRotationY(XM_PIDIV2 - agent.rotation.value_or(0.f)) * XMMatrixTranslation(agent.x, ground, agent.y);
        const auto files = show_bodies && agent.identity->kind == ReplayTracks::AgentKind::Npc && agent.npc ? BodyFiles(*agent.npc) : std::span<const uint32_t>{};
        if (!files.empty() && std::ranges::all_of(files, [](const uint32_t file) {
                const auto loaded = bodies.find(file);
                return loaded != bodies.end() && !loaded->second.meshes.empty();
            })) {
            // The row's adjustment holds the model's scale in percent in its top byte; its colour bytes and the row's texture file are not applied yet.
            // Stopgaps: the model's origin stands at the agent's place, its local +z is turned onto the facing as the map turns a prop, and each file of a composite is drawn so.
            const auto scale = static_cast<float>(agent.npc->scale >> 24) / 100.f;
            for (const auto file : files) {
                auto& loaded = bodies[file];
                const auto& meshes = loaded.instances[loaded.used++];
                for (size_t i = 0; i < meshes.size(); i++) {
                    auto look_placed = loaded.looks[i];
                    look_placed.object_id = static_cast<uint32_t>(meshes[i]);
                    XMStoreFloat4x4(&look_placed.world, XMMatrixScaling(scale, scale, scale) * stood);
                    mesh_manager->UpdateMeshPerObjectData(meshes[i], look_placed);
                }
                standing.push_back({&agent, file, &loaded, &meshes, {}, ground, scale});
                XMStoreFloat4x4(&standing.back().stood, stood);
            }
            continue;
        }
        PerObjectCB body;
        body.object_color = look.colour;
        XMStoreFloat4x4(&body.world, XMMatrixScaling(look.size.x, look.size.y, look.size.z) * XMMatrixTranslation(0.f, look.size.y / 2.f, 0.f) * stood);
        mesh_manager->UpdateMeshPerObjectData(markers[placed.size()].body, body);
        PerObjectCB nose;
        XMStoreFloat4x4(&nose.world, XMMatrixScaling(nose_size.x, nose_size.y, nose_size.z) * XMMatrixTranslation(0.f, look.size.y * 0.75f, (look.size.z + nose_size.z) / 2.f) * stood);
        mesh_manager->UpdateMeshPerObjectData(markers[placed.size()].nose, nose);
        placed.push_back({&agent, {agent.x, ground + look.size.y / 2.f, agent.y}});
    }

    if ((recorder_camera || camera_pending) && state.camera && state.camera->position != state.camera->look_at) {
        // A stopgap: the recorded field of view is not applied, what the client derives from it is not read yet.
        map_renderer->GetCamera()->LookAt(World(state.camera->position), World(state.camera->look_at), XMVectorSet(0.f, 1.f, 0.f, 0.f));
        Settle(map_renderer->GetCamera());
        camera_pending = false;
    }
    if (!loading) {
        our_part.Add(steady_clock::now() - frame_started);
        frame_counted = true;
    }
}

void ReplayViewer::BeforeScene()
{
    if (!active) {
        return;
    }
    for (const auto& stands : standing) {
        for (const auto mesh : *stands.meshes) {
            renderer->GetMeshManager()->SetMeshShouldRender(mesh, true);
        }
    }
    if (!show_markers) {
        return;
    }
    markers_shown = placed.size();
    for (size_t i = 0; i < markers_shown; i++) {
        renderer->GetMeshManager()->SetMeshShouldRender(markers[i].body, true);
        renderer->GetMeshManager()->SetMeshShouldRender(markers[i].nose, placed[i].agent->rotation.has_value());
    }
}

void ReplayViewer::AfterScene()
{
    if (!active) {
        return;
    }
    // A marker or a body is in the main pass only: in the shadow map it would stay where it stood when the shadows were last drawn.
    for (size_t i = 0; i < markers_shown; i++) {
        renderer->GetMeshManager()->SetMeshShouldRender(markers[i].body, false);
        renderer->GetMeshManager()->SetMeshShouldRender(markers[i].nose, false);
    }
    markers_shown = 0;
    for (const auto& stands : standing) {
        for (const auto mesh : *stands.meshes) {
            renderer->GetMeshManager()->SetMeshShouldRender(mesh, false);
        }
    }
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
        out << std::format(
            "clock {} picture {} {} camera {} {} {} picking {:#x} npcs {}\n", replay_clock.time_ms, width, height, eye.x, eye.y, eye.z, static_cast<uint32_t>(result), std::ranges::count_if(state.agents, [](const ReplayTracks::AgentState& agent) {
                return agent.identity->kind == ReplayTracks::AgentKind::Npc && !(agent.drawn && !*agent.drawn);
            })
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
                const auto& box = looks[static_cast<size_t>(ReplayTracks::AgentKind::Npc)].size;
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
                const XMFLOAT3 centre = {stands.stood._41, stands.ground + box.y / 2.f, stands.stood._43};
                auto ground_between = false;
                for (auto i = 1; i < 256 && !ground_between; i++) {
                    const auto point = XMVectorLerp(XMLoadFloat3(&eye), XMLoadFloat3(&centre), static_cast<float>(i) / 256.f);
                    ground_between = XMVectorGetY(point) < GroundAt(renderer->GetTerrain(), XMVectorGetX(point), XMVectorGetZ(point));
                }
                out << std::format(
                    "{} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {}\n", stands.agent->identity->agent, stands.agent->npc->npc, stands.file, stands.agent->x, stands.agent->y, stands.ground,
                    stands.agent->z.has_value(), stands.agent->rotation ? std::format("{}", *stands.agent->rotation) : "none", stands.scale, stands.ground + stands.scale * stands.body->least.y, stands.ground + stands.scale * stands.body->most.y, nearest,
                    left, top, right, bottom, in_box, own, of_bodies, of_props, of_terrain, of_rest, anywhere[s], ground_between, body_nearest, body_left, body_top, body_right, body_bottom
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

void ReplayViewer::DrawTimeBar()
{
    const auto& io = ImGui::GetIO();
    ImGui::SetNextWindowPos({0.f, io.DisplaySize.y}, ImGuiCond_Always, {0.f, 1.f});
    ImGui::SetNextWindowSize({io.DisplaySize.x, 0.f});
    ImGui::Begin("Replay", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav);
    if (ImGui::Button(replay_clock.playing ? "Pause" : "Play", {60.f, 0.f}) || ImGui::IsKeyPressed(ImGuiKey_Space, false)) {
        replay_clock.playing = !replay_clock.playing;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) {
        replay_clock.Seek(replay_clock.time_ms - 5000.);
    }
    if (ImGui::IsKeyPressed(ImGuiKey_RightArrow)) {
        replay_clock.Seek(replay_clock.time_ms + 5000.);
    }
    if (const auto faster = ImGui::IsKeyPressed(ImGuiKey_UpArrow); faster || ImGui::IsKeyPressed(ImGuiKey_DownArrow)) {
        const auto current = std::ranges::find(speeds, replay_clock.speed) - speeds.begin();
        replay_clock.speed = speeds[std::clamp<ptrdiff_t>(current + (faster ? 1 : -1), 0, std::ssize(speeds) - 1)];
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(80.f);
    if (ImGui::BeginCombo("##speed", std::format("x {}", replay_clock.speed).c_str())) {
        for (const auto speed : speeds) {
            if (ImGui::Selectable(std::format("x {}", speed).c_str(), speed == replay_clock.speed)) {
                replay_clock.speed = speed;
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    const auto shown = [](const double time_ms) {
        return std::format("{}:{:06.3f}", static_cast<int>(time_ms / 60000.), std::fmod(time_ms, 60000.) / 1000.);
    };
    ImGui::TextUnformatted(std::format("{} / {}", shown(replay_clock.time_ms), shown(replay_clock.duration_ms)).c_str());
    ImGui::SameLine();
    ImGui::Checkbox("Recorder's camera", &recorder_camera);
    ImGui::SameLine();
    ImGui::Checkbox("Markers", &show_markers);
    ImGui::SameLine();
    ImGui::Checkbox("Bodies", &show_bodies);
    ImGui::SameLine();
    ImGui::TextUnformatted(
        std::format("chapter {} of {}: map {}, file {}, {} agents{}", state.chapter + 1, recording.Chapters().size(), recording.Chapters()[state.chapter].map_id, shown_map_file.value_or(0), state.agents.size(), state.loading ? ", loading" : "").c_str()
    );
    if (!absent_files.empty()) {
        ImGui::SameLine();
        ImGui::TextColored({1.f, 0.8f, 0.2f, 1.f}, "%zu files of this chapter are not in the archive", absent_files.size());
    }
    ImGui::SetNextItemWidth(-1.f);
    const auto start_ms = 0.;
    ImGui::SliderScalar("##time", ImGuiDataType_Double, &replay_clock.time_ms, &start_ms, &replay_clock.duration_ms, "");
    const auto left = ImGui::GetItemRectMin();
    const auto right = ImGui::GetItemRectMax();
    const auto along = [&](const uint32_t time_ms) {
        return left.x + (right.x - left.x) * static_cast<float>(time_ms / std::max(replay_clock.duration_ms, 1.));
    };
    for (const auto& chapter : recording.Chapters()) {
        if (chapter.connected_ms != ReplayFile::unknown_time) {
            ImGui::GetWindowDrawList()->AddRectFilled({along(chapter.time_ms), left.y}, {along(chapter.connected_ms), right.y}, IM_COL32(255, 200, 50, 90));
        }
        ImGui::GetWindowDrawList()->AddLine({along(chapter.time_ms), left.y}, {along(chapter.time_ms), right.y}, IM_COL32(255, 255, 255, 200), 2.f);
    }
    ImGui::End();
}
