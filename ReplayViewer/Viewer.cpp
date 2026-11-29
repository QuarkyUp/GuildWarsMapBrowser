#include "pch.h"

#include "Internal.h"

#include "draw_dat_browser.h"

#include <shellapi.h>

#include <ranges>

extern int selected_map_file_index;

namespace {
    using namespace DirectX;
    using std::chrono::steady_clock;

    struct Marker {
        int body = -1;
        int nose = -1;
    };

    struct View {
        XMFLOAT3 position{};
        float pitch = 0.f;
        float yaw = 0.f;
    };

    constexpr XMFLOAT3 nose_size = {8.f, 8.f, 30.f};
    constexpr std::array speeds = {-4., -2., -1., -0.5, -0.25, 0.25, 0.5, 1., 2., 4.};

    std::wstring archive_path;
    bool clock_held = false;
    std::optional<size_t> shown_chapter;
    std::vector<int> absent_files;
    size_t absent_terrain_textures = 0;
    bool camera_pending = false;
    std::optional<View> held_view;
    std::vector<Marker> markers;
    size_t markers_shown = 0;

    // The base's shadow and reflection passes put the camera back from its pitch and yaw, a round that can move it each time: a view the viewer set is set again before each pass that draws from it.
    void Aim()
    {
        if (held_view) {
            ReplayViewer::renderer->GetCamera()->SetPosition(held_view->position.x, held_view->position.y, held_view->position.z);
            ReplayViewer::renderer->GetCamera()->SetOrientation(held_view->pitch, held_view->yaw);
            ReplayViewer::renderer->Update(0.);
        }
    }
} // namespace

// The recording's x and y lie on the map's ground plane and its z grows downward: the map's own space is (x, -z, y), y up.
XMVECTOR ReplayViewer::World(const std::array<float, 3>& point)
{
    return XMVectorSet(point[0], -point[2], point[1], 0.f);
}

float ReplayViewer::GroundAt(const Terrain* terrain, const float x, const float y)
{
    if (!terrain) {
        return 0.f;
    }
    const auto& bounds = terrain->m_bounds;
    return terrain->get_height_at(std::clamp(x, bounds.map_min_x, bounds.map_max_x), std::clamp(y, bounds.map_min_z, bounds.map_max_z));
}

// The base's shadow and reflection passes put the camera back from its pitch and yaw, which moves a direction they did not make: it is given one they keep, where 8 rounds reach one.
// A search to the end would wander off by pixels at some places (thousands of rounds), so the view is held as it is then.
void ReplayViewer::Settle(Camera* camera)
{
    auto pitch = 0.f, yaw = 0.f;
    auto tries = 8;
    do {
        pitch = camera->GetPitch();
        yaw = camera->GetYaw();
        camera->SetOrientation(pitch, yaw);
    } while ((camera->GetPitch() != pitch || camera->GetYaw() != yaw) && --tries);
    held_view = View{camera->GetPosition3f(), camera->GetPitch(), camera->GetYaw()};
}

void ReplayViewer::Start()
{
    auto count = 0;
    const auto arguments = CommandLineToArgvW(GetCommandLineW(), &count);
    if (arguments && count >= 4 && arguments[1] == std::wstring_view(L"--replay")) {
        active = true;
        archive_path = arguments[2];
        recording_path = arguments[3];
        size_t commands_read = 0;
        if (count >= 7 && arguments[4] == std::wstring_view(L"--frames")) {
            commands_read = ReadCommands(arguments[5], arguments[6]);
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
            Log(std::format("started: {} commands, a recording of {} ms in {} chapters", commands_read, recording.DurationMs(), recording.Chapters().size()));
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
    if (LoadChapterBodies(file_index, loading)) {
        clock_held = true;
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
        if (Stand(agent, ground, stood)) {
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
    if (!windowless && !recorder_camera) {
        held_view.reset();
    }
    if (!loading) {
        our_part.Add(steady_clock::now() - frame_started);
        frame_counted = true;
    }
}

void ReplayViewer::BeforeMirror()
{
    if (!active) {
        return;
    }
    Aim();
    // The water's mirror pass draws every mesh that is shown: a body is shown from here, as the map's props are; a marker is not.
    if (mirror_bodies) {
        ShowBodies(true);
    }
}

void ReplayViewer::BeforeScene()
{
    if (!active) {
        return;
    }
    Aim();
    ShowBodies(true);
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
    // A marker or a body is hidden again before the next frame's shadow pass: in the shadow map it would stay where it stood when the shadows were last drawn.
    for (size_t i = 0; i < markers_shown; i++) {
        renderer->GetMeshManager()->SetMeshShouldRender(markers[i].body, false);
        renderer->GetMeshManager()->SetMeshShouldRender(markers[i].nose, false);
    }
    markers_shown = 0;
    ShowBodies(false);
    SceneDrawn();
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
