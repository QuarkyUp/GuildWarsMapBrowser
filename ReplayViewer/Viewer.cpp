#include "pch.h"

#include "Viewer.h"

#include "Tracks.h"

#include "DeviceResources.h"
#include "GuiGlobalConstants.h"
#include "draw_dat_browser.h"

#include <DirectXTex.h>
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
            else if (verb == "props") {
                in >> word;
                for (const auto& [model, meshes] : renderer->GetPropsMeshIds()) {
                    for (const auto mesh : meshes) {
                        renderer->SetMeshShouldRender(mesh, word == "on");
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
                    "cost over {} frames with no load: the state and the markers {:.1f} us a frame (most {:.1f}); from the frame's update to its scene drawn {:.1f} us (most {:.1f})", frames_counted, mean_us(our_part),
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
    placed.clear();
    for (const auto& agent : state.agents) {
        if (agent.drawn && !*agent.drawn) {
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
    if (!active || !show_markers) {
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
    // A marker is in the main pass only: in the shadow map it would stay where it stood when the shadows were last drawn.
    for (size_t i = 0; i < markers_shown; i++) {
        renderer->GetMeshManager()->SetMeshShouldRender(markers[i].body, false);
        renderer->GetMeshManager()->SetMeshShouldRender(markers[i].nose, false);
    }
    markers_shown = 0;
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
        Log(std::format("shot {}: result {:#x}, clock {} ms, {} markers of {} agents", pending_shot.filename().string(), static_cast<uint32_t>(result), replay_clock.time_ms, show_markers ? placed.size() : 0, state.agents.size()));
        pending_shot.clear();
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
    ImGui::TextUnformatted(
        std::format("chapter {} of {}: map {}, file {}, {} agents{}", state.chapter + 1, recording.Chapters().size(), recording.Chapters()[state.chapter].map_id, shown_map_file.value_or(0), state.agents.size(), state.loading ? ", loading" : "").c_str()
    );
    if (!absent_files.empty()) {
        ImGui::SameLine();
        ImGui::TextColored({1.f, 0.8f, 0.2f, 1.f}, "%zu files of this map are not in the archive", absent_files.size());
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
