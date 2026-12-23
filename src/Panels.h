#pragma once

// Panels shared by the workspaces. Each workspace owns its own instances (their state, such as
// filters or the overview's zoom, is per workspace) and draws them under workspace-specific window
// IDs, so each workspace keeps its own docking layout.

#include "Gpu.h"
#include "EditorContext.h"
#include "WorldDatabase.h"

#include "imgui.h"

#include <functional>
#include <string>
#include <vector>

bool containsIgnoreCase(const std::string& text, const std::string& needleLower);
float yawDegrees(const tr::Quat& q);                 // yaw of an upright orientation (rotation about +y)
ImU32 hueColour(const tr::HueColour& c);

void drawGamePanel(EditorContext& ctx, const char* title);
void drawMapInfoPanel(EditorContext& ctx, const char* title);

class MapsPanel {
public:
    void draw(EditorContext& ctx, const char* title);
private:
    char filter_[128] = "";
};

// What the overview shows and may select, supplied by the workspace each frame.
struct OverviewLayers {
    Selection* selection = nullptr;
    bool selectEntities = true;                      // map entities can be clicked
    bool dimEntities = false;                        // draw map entities faintly (context only)
    const WorldContent* server = nullptr;            // server objects (nullptr: none)
    const WorldDatabase* database = nullptr;
    bool selectServer = false;
    bool showServer = false;
    bool showMissionAreas = false;
    bool showRegions = false;
    std::function<std::string(const Selection&)> label;            // tooltip text for server objects
    std::function<bool(const Selection&, tr::Vec3&)> position;     // world position of a selection
    std::function<void(const Selection&)> showInViewport;          // double-click on a marker: select it and focus the 3D view
    const std::vector<tr::MapScreenMarker>* clientMarkers = nullptr;   // the client's map-screen markers (drawn with the Server layer)
};

class OverviewPanel {
public:
    void onMapLoaded(const EditorContext& ctx);      // fit the view, prefer the radar map
    void requestFocus() { focusPending_ = true; }    // centre on the selection next frame
    void draw(EditorContext& ctx, const char* title, const OverviewLayers& layers);
private:
    int backgroundMode_ = 0;                         // 0 = game radar map, 1 = terrain relief
    int32_t radarChoice_ = -1;                       // the radar region shown: -1 = follow the camera (the client's rule)
    bool fitPending_ = true;
    bool focusPending_ = false;
    float centreX_ = 0, centreZ_ = 0, zoom_ = 0.25f;
};

// Hooks for a workspace whose selection can be moved, rotated and deleted in the viewport.
class ViewportEditHooks {
public:
    virtual ~ViewportEditHooks() = default;
    virtual bool editable() const = 0;
    virtual tr::Vec3* selectedPosition() = 0;        // nullptr: the selection cannot move
    virtual float* selectedRotation() = 0;           // nullptr: the selection cannot rotate
    virtual void beginEdit() = 0;                    // snapshot for undo
    virtual void contentChanged() = 0;
    virtual void deleteSelected() = 0;
    virtual bool& snapToGround() = 0;
};

// A brush tool in the viewport (the Navmesh workspace's paint / erase). While active() the left button paints instead of picking:
// dab() for each surface point under the cursor while it is held, endStroke() on release; Ctrl+wheel changes the radius. The panel
// draws the brush's ring on the surface under the cursor, and the current stroke's dabs.
class ViewportBrush {
public:
    virtual ~ViewportBrush() = default;
    virtual bool active() const = 0;
    virtual float radius() const = 0;
    virtual void setRadius(float r) = 0;
    virtual ImU32 colour() const = 0;
    virtual void dab(const tr::Vec3& point) = 0;
    virtual void endStroke() = 0;
    virtual const std::vector<tr::Vec3>* strokeDabs() const = 0;    // the stroke being drawn (nullptr: none)
    virtual bool terrainOnly() const { return false; }               // dab on the terrain under the cursor (not on objects over it)
};

// Per-workspace viewport layers; everything else about the view is shared (EditorContext::view).
struct ViewportOptions {
    bool showServer = false;
    bool showMissionAreas = false;
    bool showRegions = false;
};

class ViewportPanel {
public:
    // serverControls: show the server layer toggles and the snap option in the toolbar.
    explicit ViewportPanel(bool serverControls) : serverControls_(serverControls) {}
    ViewportOptions options;
    ViewportBrush* brush = nullptr;                  // a brush tool (nullptr: none)
    bool showServerNavMesh = false;                  // draw Rasa.NET's navmesh whatever the Layers toggle (the Navmesh workspace's comparison)
    // Draws the panel. pickEntities / pickServer choose what a click selects; hooks may be nullptr.
    void draw(EditorContext& ctx, const char* title, Selection& selection, bool pickEntities, bool pickServer, ViewportEditHooks* hooks);
    // Records the scene into the frame's command buffer if the panel was drawn this frame.
    void render(EditorContext& ctx, gpu::CommandBuffer* commands, const Selection& selection);
    // Flies the camera to the selection and brings the panel to the front.
    void focusOn(EditorContext& ctx, const Selection& selection);
    // Go to (toolbar, Ctrl+G): flies the camera to a point - looking at it from `distance` metres (focusOnPoint), or placed at it
    // when distance is 0 - and marks it (SceneView::gotoMarker).
    void goTo(EditorContext& ctx, const tr::Vec3& point, float distance);
private:
    void applyOptions(const ViewSettings& view, SceneView& scene) const;
    void drawGoTo(EditorContext& ctx, SceneView& scene);
    bool serverControls_;
    bool openGoTo_ = false;
    float goToPoint_[3] = {};
    float goToDistance_ = 10.0f;
    bool visible_ = false;
    bool raiseWindow_ = false;
    bool dragCandidate_ = false;
    bool dragging_ = false;
    bool brushing_ = false;
    tr::Vec3 dragOffset_;
    float dragY_ = 0;
};
