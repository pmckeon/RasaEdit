#pragma once

#include "Gpu.h"
#include "Collision.h"
#include "Panels.h"
#include "PvsBuilder.h"
#include "SoundPlayer.h"
#include "TerrainPaint.h"
#include "TerrainPalette.h"
#include "Workspace.h"

#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <vector>

// Client-side content: the static map (entities from the .map file), models, textures and other assets.
// Map entities can be edited (move, rotate, scale, class, hue, flags, cull layer; duplicate, delete, add) with undo, and saved
// back to the map folder's .map (tr::writeMap; the first save keeps the original as <name>.map.rasaedit-original). Maps are loose
// files the client reads directly (tabula_rasa.cfg Maps = "data/maps/|.map"), so no patch archive is needed.
class ClientWorkspace : public Workspace, public ViewportEditHooks {
public:
    // The Collision panel's check of every map entity (public: ui_smoke_test calls it).
    void checkCollision();
    // Writes a file in place, keeping the first original as <file>.rasaedit-original (also used by the UI workspace).
    static bool writeFileWithBackup(const std::string& path, const tr::Bytes& data, std::string& error);
    explicit ClientWorkspace(EditorContext& ctx) : Workspace(ctx) {}
    void handleShortcuts() override;
    void drawEditMenu() override;
    bool hasUnsavedChanges() const override { return !cleanReachable_ || undoStack_.size() != cleanUndoDepth_ || pvsChanged_; }
    bool saveChanges() override { return !hasUnsavedChanges() || saveMap(); }
    bool saveMap();
    void revertMap();
    void undo();
    void redo();
    void duplicateSelected();
    void addEmitter();                               // a sound emitter at the view centre's first surface, as Add places things
    // PVS rows after edits (ClientPvs.cpp; public for the smoke test).
    void pvsStep();                                  // this frame's share of a rebuild (between frames' draw lists)
    std::vector<uint32_t> pvsAffectedRows() const;
    void pvsStartRebuild(const std::vector<uint32_t>& rows);
    void pvsClearRows(const std::vector<uint32_t>& rows);
    // ViewportEditHooks (map entities)
    bool editable() const override { return ctx_.map != nullptr; }
    tr::Vec3* selectedPosition() override;
    float* selectedRotation() override;
    void beginEdit() override;
    void contentChanged() override;
    void deleteSelected() override;
    bool& snapToGround() override { return snapToGround_; }
    const char* name() const override { return "Map"; }
    const char* dockspaceName() const override { return "ClientDockSpace"; }
    void buildDefaultLayout(ImGuiID dockspace) override;
    void drawPanels() override;
    void renderViewport(gpu::CommandBuffer* commands) override {
        viewport_.render(ctx_, commands, selection_);
    }
    void onGameOpened() override;
    void onMapLoaded() override;
    void releaseGpuResources();                      // the terrain layer thumbnails (game closed / shutdown)

    // Terrain texture layers (ClientTerrainLayers.cpp, TerrainPalette.h): the map's texlayers.tab and clutter sets, edited with undo and
    // saved into the map's terrain archive with the map. Public for the smoke test. Each returns false (status set) when refused.
    bool addTerrainLayer(const tr::TextureLayer& layer);                 // at the end of the list (drawn over the others)
    bool copyTerrainLayer(const std::string& fromMap, size_t layer);     // another map's layer, with its clutter sets
    bool moveTerrainLayer(size_t index, int direction);                  // -1 down / +1 up the list: the samples are renumbered
    bool deleteTerrainLayer(size_t index);                               // only a layer no sample paints
    void terrainLayersLoaded();                      // from the opened map
    void terrainLayersReset();                       // layers read again from the map; they count as saved (ui_smoke_test)
    bool setTerrainLayer(size_t index, const tr::TextureLayer& layer, bool undoStep = true);   // name, texture, maps, scale, clutter sets
    // A new or replacement texture into RasaEdit's patch archive (DXT1 with mip levels; a replacement in the original's own format and
    // size). The archive is a file outside the map: written at once, not undone.
    bool writeTerrainTexture(const std::string& file, const tr::RgbaImage& image, uint32_t size, bool replace);
    const TerrainPalette& terrainPalette();
    // Painting the terrain's layers (the Terrain layers panel's brush, TerrainPaint.h): one undo step per stroke. Public for the smoke
    // test: paintTool 0 off, 1 paint, 2 erase, 3 pick (the next click loads the sample under it into the brush, then back to paint).
    // paintBrush's slots hold layer numbers as of brushLayerIds_ (syncBrushLayers renumbers them after layer moves / deletes / undo).
    int paintTool = 0;
    TerrainBrush paintBrush;
    bool paintDab(const tr::Vec3& point);            // one dab of the current stroke (the first starts it); false: refused
    void paintEndStroke();
    bool fillTerrainLayer(size_t index);             // every existing sample covered by this layer alone (one undo step)
    bool fillTerrainBrush();                         // every existing sample = the brush's sample (one undo step)
    bool pickBrushSample(const tr::Vec3& point);     // the brush takes the four slots of the sample nearest the point
    void setBrushToLayer(size_t index);              // the brush = this layer alone at full opacity
    void syncBrushLayers();                          // paintBrush's numbers renumbered after layer moves / deletes / undo
    // The map's clutter sets (tribbleset.tab), each one undo step: replaced (written as format 5), added, renamed (the layers naming it
    // follow), deleted (the layers' references go too).
    bool setClutterSet(size_t index, const tr::TribbleSet& set, bool undoStep = true);
    bool addClutterSet(const tr::TribbleSet& set);
    bool renameClutterSet(size_t index, const std::string& name);
    bool deleteClutterSet(size_t index);

private:
    void drawEntitiesPanel();
    void drawLightsPanel();
    void drawEntityPanel();
    void drawLightInspector(size_t index);
    void drawLightModifiers(size_t index, const tr::PlacedLight& light);   // its <Mod> tracks, edited (lights.xml)
    void rebuildEntityFilter();
    int selectedEntity() const { return selection_.kind == SelectionKind::MapEntity ? int(selection_.index) : -1; }
    // A terrain patch as painted (or as loaded, before its first stroke), with the layer numbering its samples use (layer ids by
    // position): undo puts it back and renumbers it to the restored list's order.
    struct PaintedPatch {
        tr::Terrain::Patch patch;
        std::vector<int> layerIds;
    };
    using PaintState = std::vector<std::shared_ptr<const PaintedPatch>>;   // per patch; null = as loaded; empty = nothing painted
    static bool samePaint(const PaintState& a, const PaintState& b);
    // Map editing: whole snapshots of the entities and the generated collision volumes (keyed by entity id) for undo.
    struct MapEdit {
        std::vector<tr::MapEntity> entities;
        std::vector<tr::MapGeneratedAbv> abvs;
        tr::Bytes lights;                            // the map's lights.xml text
        tr::Bytes emitters;                          // the map's audioemitters.xml text
        std::vector<tr::TextureLayer> layers;        // the terrain's texlayers.tab
        std::vector<int> layerIds;                   // which layer each is (stable across reorders: undo renumbers the samples by them)
        std::vector<tr::TribbleSetBlock> tribbleSets;
        PaintState paint;                            // the painted patches (shared between snapshots: a stroke copies only its patches)
    };
    MapEdit snapshot() const;
    // Sound emitters (audioemitters.xml), edited as text like the lights (tr::audioEmittersDocument).
    int selectedEmitter() const { return selection_.kind == SelectionKind::AudioEmitter ? int(selection_.index) : -1; }
    void setEmitterProperty(size_t emitter, const std::string& name, const std::string& value, const std::string& type);
    void emittersChanged();                          // after the audioemitters.xml text changed
    void drawSoundsPanel();
    void drawEmitterInspector(size_t index);
    tr::Vec3 emitterPosition_;
    SoundPlayer soundPlayer_;
    int selectedLight() const { return selection_.kind == SelectionKind::MapLight ? int(selection_.index) : -1; }
    void setLightProperty(size_t light, const std::string& name, const std::string& value, const std::string& type);
    void lightsChanged();                            // after the lights.xml text changed
    tr::Vec3 lightPosition_;                         // selectedPosition() for a light: synced from its Position, written back
    void restore(const MapEdit& edit);
    void noteEdit();                                 // one undo step per edited inspector field
    void addEntity(int32_t classId);
    void entityChanged(size_t index);                // after one entity changed: its placement
    void entitiesChanged();                          // after entities were added or removed
    uint64_t newEntityId() const;
    std::vector<MapEdit> undoStack_, redoStack_;
    size_t cleanUndoDepth_ = 0;
    bool cleanReachable_ = true;
    MapEdit saved_;                                  // as loaded / last saved (Revert)
    float yawHandle_ = 0;                            // selectedRotation: the viewport adds to it; contentChanged turns it into a rotation
    bool snapToGround_ = false;
    unsigned editItem_ = 0;
    int32_t newClass_ = 0;
    std::vector<size_t> fitBounds_;                  // entities whose class changed: take the new model's bounds once it is loaded

    // PVS (.vis) rows after map edits (ClientPvs.cpp). The rows were made for the entities in pvsBaseline_ (as loaded, then as of
    // the last rebuild / clear); an entity that moved, changed or went away can uncover what it hid, so every row that sees a leaf
    // its old box overlaps is affected (and, optionally, rows seeing its new box, which could only get tighter).
    void drawPvsPanel();

    // Collision checks (ClientCollision.cpp, Collision.h): the entity panel's verdict and the Collision panel's problem list.
    void drawCollisionPanel();
    void drawEntityCollision(size_t index);
    void drawEntityAttachedLights(size_t index);       // ClientAttachedLights.cpp
    const ModelCollision& collisionOf(const std::string& mesh);
    std::map<std::string, ModelCollision> collisionCache_;       // per model, read once (cleared by "Check again")
    struct CollisionProblem {
        size_t entity = 0;
        std::string mesh;
        std::string problem;
    };
    std::vector<CollisionProblem> collisionProblems_;
    size_t collisionEntitiesWith_ = 0;
    bool collisionChecked_ = false;
    std::vector<tr::MapEntity> pvsBaseline_;
    std::unique_ptr<PvsBuilder> pvsBuilder_;
    std::vector<uint32_t> pvsQueue_;                 // rows still to rebuild
    size_t pvsQueueTotal_ = 0;
    bool pvsRowStarted_ = false;
    std::vector<tr::MapEntity> pvsRebuildBaseline_;  // the entities the running rebuild started from
    bool pvsChanged_ = false;                        // rows changed since the .vis was loaded / saved
    bool pvsIncludeNewBoxes_ = true;
    bool pvsMerge_ = true;                           // OR rebuilt rows into the existing ones (never lose visibility)
    size_t pvsViewsPerFrame_ = 60;
    std::string pvsResult_;
    tr::VisFile pvsSavedVis_;                        // as loaded / last saved (Revert)

    // Terrain layers (ClientTerrainLayers.cpp).
    void drawTerrainLayersPanel();
    void drawTerrainLayerEditor(size_t index);
    void drawTexturePicker();
    void drawLayerPicker();
    void drawNewTexturePopup();
    void terrainLayersChanged();                     // after the layer list / clutter sets changed: the scene redraws them
    void restoreTerrainLayers(const MapEdit& edit);  // undo / redo / revert: renumbers the samples when the order differs
    bool terrainLayersDiffer(const MapEdit& a, const MapEdit& b) const;
    bool terrainSamplesMoved() const;                // a saved layer's position changed: the patches must be written again
    gpu::Texture* thumbnail(const std::string& file);
    void openImageDialog();
    std::vector<int> layerIds_;
    int nextLayerId_ = 1;
    void drawPaintSection();
    void drawClutterSetsSection();
    int clutterSet_ = -1;                            // the set shown in the Clutter sets section (index into tribbleBlocks_)
    int clutterModel_ = -1;                          // its selected model
    char clutterMeshFilter_[64] = {};
    std::vector<std::string> geoNames_;              // every .geo in the game, for the model picker (filled on first use)
    void notePatchBeforePaint(size_t patch);         // the patch's loaded content kept, the first time it is painted
    void notePatchPainted(size_t patch);             // its new content into paint_ (after a stroke / fill)
    void refreshPatches(const std::set<size_t>& patches);
    PaintState paint_, originalPatches_;
    bool strokeOpen_ = false;
    std::set<size_t> strokePatches_;
    std::vector<tr::Vec3> strokeDabs_;
    TerrainSampleRect strokeRect_;
    struct PaintHook : ViewportBrush {
        explicit PaintHook(ClientWorkspace& w) : w(w) {}
        ClientWorkspace& w;
        bool active() const override { return w.paintTool != 0 && w.ctx_.map && w.ctx_.map->terrainArchive; }
        float radius() const override { return w.paintBrush.radius; }
        void setRadius(float r) override { w.paintBrush.radius = r; }
        ImU32 colour() const override {
            return w.paintTool == 2 ? IM_COL32(255, 110, 80, 255) : w.paintTool == 3 ? IM_COL32(235, 235, 235, 255) : IM_COL32(120, 220, 255, 255);
        }
        bool terrainOnly() const override { return true; }
        void dab(const tr::Vec3& point) override { w.paintDab(point); }
        void endStroke() override { w.paintEndStroke(); }
        // No trail of the stroke's dabs: the painting shows on the terrain as it is made, and the rings would cover it.
        const std::vector<tr::Vec3>* strokeDabs() const override { return nullptr; }
    };
    PaintHook paintHook_{*this};
    std::vector<tr::TribbleSetBlock> tribbleBlocks_;
    uint32_t tribbleVersion_ = 1;
    uint32_t texLayersVersion_ = 4;
    std::vector<uint64_t> layerUse_;                 // samples painting each layer (a slot naming it with an opacity)
    bool layerUseDirty_ = true;
    int selectedLayer_ = -1;
    std::vector<int> brushLayerIds_;                 // layerIds_ when paintBrush's layer numbers were last set
    bool pickPress_ = false;                         // a pick took this press: the rest of the drag paints nothing
    bool fillTerrainSample(const std::vector<LayerRelativeOpacity>& target);
    std::unique_ptr<TerrainPalette> palette_;
    std::map<std::string, gpu::Texture*> thumbnails_;   // lower-case file -> 64 x 64 thumbnail (null: not readable)
    int thumbnailBudget_ = 0;                        // thumbnails made this frame
    enum class TexturePick { None, LayerTexture, NormalMap, ExtraMap, NewLayer };
    TexturePick texturePick_ = TexturePick::None;
    bool texturePickAll_ = false;                    // every .dds in the game, not just the terrain textures
    std::string texturePickChoice_;
    std::vector<std::string> allTextures_;           // every .dds the game has (the picker's second list; read once)
    char pickFilter_[128] = "";
    bool layerPickOpen_ = false;
    bool layerPickClutterOnly_ = false;              // copy the chosen layer's clutter sets into the selected layer
    int layerPickMap_ = -1;
    int layerPickLayer_ = -1;
    std::mutex imageDialogMutex_;
    std::string imageDialogPath_;
    enum class ImageUse { NewLayer, SelectedLayer, Replace };
    ImageUse imageUse_ = ImageUse::NewLayer;
    bool newImageOpen_ = false;
    tr::RgbaImage newImage_;
    std::string newImagePath_;
    gpu::Texture* newImageThumb_ = nullptr;
    char newTextureName_[128] = "";
    int newTextureSize_ = 512;
    std::string replaceFile_;                        // ImageUse::Replace: the texture file replaced for every map
    std::vector<std::string> layerNotes_;

    Selection selection_;
    std::vector<size_t> visibleEntities_;            // indices into the map's entities passing the filter
    char entityFilter_[128] = "";
    MapsPanel maps_;
    OverviewPanel overview_;
    ViewportPanel viewport_{false};
};
