#pragma once

#include <unordered_map>
#include <vector>

class DATManager;
class MapRenderer;
struct DatTexture;
namespace DX {
    class DeviceResources;
}

// What Guild Wars Map Browser's own files call: started with --replay <archive> <recording>, the program is the replay viewer.
namespace ReplayViewer {
    using FileIndex = std::unordered_map<int, std::vector<int>>;

    inline bool active = false;
    inline bool windowless = false;

    void Start();
    bool KeysAct();
    void Update(double wall_seconds, DATManager* dat_manager, FileIndex& file_index, MapRenderer* map_renderer, DX::DeviceResources* device_resources);
    void BeforeMirror();
    void BeforeScene();
    void AfterScene();
    void DrawTimeBar();
    void KeepTerrainTextureSlots(std::vector<DatTexture>& textures);

    // A load's lookups of the files it names: an id the archive lacks is counted, and a file's type is read when no scan of the archive gave it.
    class NamedFiles {
    public:
        NamedFiles(DATManager* dat_manager, FileIndex& index) : dat_manager(dat_manager), index(index) {}

        [[nodiscard]] FileIndex::iterator find(int file_id) const;
        [[nodiscard]] FileIndex::iterator end() const { return index.end(); }

    private:
        DATManager* dat_manager;
        FileIndex& index;
    };
} // namespace ReplayViewer
