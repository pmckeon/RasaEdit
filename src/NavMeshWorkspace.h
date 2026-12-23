#pragma once

#include "Gpu.h"
#include "NavMeshBuild.h"
#include "Panels.h"
#include "Workspace.h"

#include <memory>
#include <map>
#include <set>
#include <string>
#include <vector>

// Navmesh (client group): builds the open map's navmesh (<map>.nav) and cover (<map>.cover) from the client's own collision with
// recastnavigation (NavMeshBuild.h), shows it over the map with a path test, and writes both files to a folder of the user's choice
// (setting navMeshOutputFolder; default <Documents>/RasaEdit/NavMesh). In the SERVER group (user, 2026-10-29: the navmesh is a server
// file), but it reads no World database content: the only server data it shows is Rasa.NET's own <map>.nav, drawn for comparison
// in other colours, with the path test run on it too (compareServer).
// Map entities picked in the viewport can be excluded: their collision goes in as obstacles creatures path around, not over
// (NavInput::obstacle); the exclusions are saved with the navmesh as <map>.navexclude.json and read back when the map opens.
// The Brush panel paints or erases the navmesh in the viewport (NavBrushStroke): each finished stroke rebuilds only the tiles it
// touches (a NavMeshBuild patch); strokes undo / redo, and are saved with the navmesh as <map>.navpaint.json.
class NavMeshWorkspace : public Workspace {
public:
    explicit NavMeshWorkspace(EditorContext& ctx);
    ~NavMeshWorkspace() override;
    const char* name() const override { return "Navmesh"; }
    const char* dockspaceName() const override { return "NavMeshDockSpace"; }
    void buildDefaultLayout(ImGuiID dockspace) override;
    void drawPanels() override;
    void renderViewport(gpu::CommandBuffer* commands) override;
    void drawEditMenu() override;
    void handleShortcuts() override;
    void onGameOpened() override;
    void onMapLoaded() override;

    // Public for the smoke test.
    void startBuild();
    rasanet::NavMapFixes mapFixes;                     // Rasa.NavMesh's corrections for the open map, read from the Rasa.NET source
    bool building() const { return build_ != nullptr; }
    void pollBuild();                                  // takes a finished build's result
    bool hasResult() const { return result_ != nullptr && result_->ok; }
    const NavMeshBuild::Result* result() const { return result_.get(); }
    bool save(const std::string& folder, std::string& message);
    void runPaths();                                   // the path test on the built mesh
    NavBuildSettings settings;
    float pathStart[3] = {}, pathEnd[3] = {};
    struct PathResult {
        bool found = false, complete = false;
        int polygons = 0;
        float length = 0;
        std::vector<tr::Vec3> corners;
        std::string text;
    };
    PathResult builtPath;
    bool compareServer = false;                        // show Rasa.NET's navmesh for this map and run the path test on it
    PathResult serverPath;
    // Exclusions, by entity id (public for the smoke test).
    std::set<uint64_t> excluded;
    void setExcluded(size_t entityIndex, bool on);
    bool isExcluded(size_t entityIndex) const;
    std::string exclusionsFile(const std::string& folder) const;     // <folder>/<map>.navexclude.json
    std::string exclusionsJson(const std::set<uint64_t>& ids) const;
    bool loadExclusions(const std::string& path, std::string& message);
    void exclusionsChanged();                          // after excluded changed: the viewport's marks
    // Brush strokes (public for the tests). tool: 0 select objects, 1 paint, 2 erase.
    std::vector<NavBrushStroke> strokes;
    int tool = 0;
    float brushRadius = 2.0f, brushHeight = 2.0f;
    void addStroke(NavBrushStroke stroke);             // appends it and rebuilds the tiles it touches
    void undoStroke();
    void redoStroke();
    void clearStrokes();
    bool patchPending() const { return !pendingTiles_.empty(); }
    std::string strokesFile(const std::string& folder) const;        // <folder>/<map>.navpaint.json
    std::string strokesJson(const std::vector<NavBrushStroke>& list) const;
    bool loadStrokes(const std::string& path, std::string& message);

private:
    void drawBuildPanel();
    void drawResultPanel();
    void drawPathPanel();
    void drawExclusionsPanel();
    void drawBrushPanel();
    void patchTiles(const std::set<int>& tiles);       // queue tiles to build again with the current strokes
    void startPendingPatch();
    std::set<int> tilesOf(const NavBrushStroke& stroke) const;
    void saveSettings();
    std::string outputFolder() const;
    void clearPaths();

    std::unique_ptr<NavMeshBuild> build_;
    std::shared_ptr<const NavInput> input_;           // the input of the build running / last built
    NavBuildSettings builtSettings_;                   // ... and its settings (the cover file uses them)
    std::set<uint64_t> builtExcluded_;                 // ... and its exclusions (saved with it)
    std::set<size_t> excludedIndices_;                 // excluded, as entity indices (SceneView::navExcludedEntities)
    std::map<std::string, bool> solidMeshes_;          // hasSolidPieces per model, for the Exclusions panel's note
    std::string exclusionsStatus_;
    bool showExclusionMarks_ = true;
    char exclusionFilter_[64] = "";
    std::unique_ptr<NavMeshBuild::Result> result_;
    std::vector<NavBrushStroke> builtStrokes_;         // the strokes the result (or the build running) was made with
    std::vector<NavBrushStroke> redoStrokes_;
    std::set<int> pendingTiles_;
    bool patching_ = false;                            // build_ is a patch
    NavBrushStroke current_;                           // the stroke being drawn
    std::string strokesStatus_;
    struct BrushHook : ViewportBrush {
        explicit BrushHook(NavMeshWorkspace& w) : w(w) {}
        NavMeshWorkspace& w;
        bool active() const override { return w.tool != 0 && w.ctx_.map != nullptr; }
        float radius() const override { return w.brushRadius; }
        void setRadius(float r) override { w.brushRadius = r; }
        ImU32 colour() const override { return w.tool == 2 ? IM_COL32(255, 80, 70, 255) : IM_COL32(90, 255, 120, 255); }
        void dab(const tr::Vec3& point) override;
        void endStroke() override;
        const std::vector<tr::Vec3>* strokeDabs() const override { return w.current_.dabs.empty() ? nullptr : &w.current_.dabs; }
    };
    BrushHook brushHook_{*this};
    std::unique_ptr<NavQuery> builtQuery_;
    std::unique_ptr<NavQuery> serverQuery_;            // Rasa.NET's <map>.nav, read when the comparison first needs it
    std::string serverQueryPath_, serverQueryError_;
    const NavQuery* serverQuery();
    std::string saveMessage_;
    bool saveError_ = false;
    bool showBuilt_ = true;
    char folder_[512] = "";
    int preset_ = 0;                                   // 0 Rasa.NavMesh defaults, 1 its wilderness profile, 2 its fine grid, 3 custom
    MapsPanel maps_;
    OverviewPanel overview_;
    ViewportPanel viewport_{false};
    Selection selection_;
};
