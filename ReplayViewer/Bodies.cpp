#include "pch.h"

#include "Internal.h"

#include "DATManager.h"

#include <map>
#include <ranges>

namespace {
    using namespace DirectX;
    using std::chrono::steady_clock;

    constexpr uint32_t composite_row = 0x4;

    std::map<uint32_t, ReplayViewer::Body> bodies;
    std::optional<size_t> bodies_chapter;
} // namespace

ReplayViewer::RowBody ReplayViewer::BodyOf(const ReplayTracks::NpcRow* npc, const ReplayTracks::GadgetRow* gadget, const ReplayTracks::ItemRow* item)
{
    // The client makes a composite row's model of the files message 87 lists; such a row's own model file holds its clips and no geometry.
    // The row's adjustment holds the model's scale in percent in its top byte; its colour bytes and the row's texture file are not applied yet.
    if (npc) {
        return {npc->flags & composite_row ? std::span<const uint32_t>(npc->files) : std::span(&npc->model_file, 1), static_cast<float>(npc->scale >> 24) / 100.f};
    }
    // A gadget's class names its model and the model's scale in percent.
    if (gadget) {
        return {std::span(&gadget->model_file, 1), static_cast<float>(gadget->scale) / 100.f};
    }
    // A stopgap: an item on the ground is its row's model as stored, at the stored size; how the client lays it is not read yet.
    if (item) {
        return {std::span(&item->model_file, 1), 1.f};
    }
    return {};
}

// A body file read as the base's model case reads a model (draw_dat_browser.cpp), without its model viewer, its animation state or its search of the archive for clips.
ReplayViewer::Body ReplayViewer::LoadBody(FileIndex& file_index, const uint32_t file_id)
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

bool ReplayViewer::LoadChapterBodies(FileIndex& file_index, const bool map_loaded)
{
    const auto mesh_manager = renderer->GetMeshManager();
    auto loaded = false;
    standing.clear();
    if (bodies_chapter && (map_loaded || bodies_chapter != state.chapter)) {
        for (const auto& [file, body] : bodies) {
            for (const auto mesh : body.instances | std::views::join) {
                mesh_manager->RemoveMesh(mesh);
            }
            renderer->GetPropsMeshIds().erase(body_prop_key | file);
        }
        bodies.clear();
        bodies_chapter.reset();
    }
    if (show_bodies && !bodies_chapter) {
        // A chapter's bodies load with it, as many of each as its agents ever hold at once: no frame then depends on which were met before.
        const auto before = steady_clock::now();
        std::map<uint32_t, uint32_t> needed;
        for (const auto& use : recording.RowUses(state.chapter)) {
            for (const auto file : BodyOf(use.npc, use.gadget, use.item).files) {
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
                body.instances.push_back(renderer->AddProp(body.meshes, instance_looks, body_prop_key | file, body.shader));
                for (size_t i = 0; i < body.meshes.size(); i++) {
                    mesh_manager->SetTexturesForMesh(body.instances.back()[i], renderer->GetTextureManager()->GetTextures(body.textures[i]), 3);
                    mesh_manager->SetMeshShouldRender(body.instances.back()[i], false);
                }
                instances++;
            }
        }
        bodies_chapter = state.chapter;
        loaded = true;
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
    return loaded;
}

bool ReplayViewer::Stand(const ReplayTracks::AgentState& agent, const float ground, FXMMATRIX stood)
{
    const auto mesh_manager = renderer->GetMeshManager();
    // A model changed by message 174 names an NPC row for an agent of any kind: only an NPC's is taken for its body.
    const auto [files, scale] = show_bodies ? BodyOf(agent.identity->kind == ReplayTracks::AgentKind::Npc ? agent.npc : nullptr, agent.gadget, agent.item) : RowBody{};
    if (files.empty() || !std::ranges::all_of(files, [](const uint32_t file) {
            const auto loaded = bodies.find(file);
            return loaded != bodies.end() && !loaded->second.meshes.empty();
        })) {
        return false;
    }
    // Stopgaps: the model's origin stands at the agent's place, its local +z is turned onto the facing as the map turns a prop, and each file of a composite is drawn so.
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
    return true;
}

void ReplayViewer::ShowBodies(const bool shown)
{
    for (const auto& stands : standing) {
        for (const auto mesh : *stands.meshes) {
            renderer->GetMeshManager()->SetMeshShouldRender(mesh, shown);
        }
    }
}
