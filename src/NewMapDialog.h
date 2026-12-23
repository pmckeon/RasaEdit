#pragma once

// File > New Map: the wizard over NewMap.h - name and ids, terrain size and heights (flat or a greyscale PNG), the map whose
// texture layers, clutter and sky to copy, and the ground layer; writes the map folder, the client tables (RasaEdit's text patch)
// and, with a World database open, its map_info row (a migration), then opens the new map.

#include "NewMap.h"

#include <SDL3/SDL.h>

#include <mutex>
#include <string>
#include <vector>

class EditorContext;
class ServerWorkspace;

class NewMapDialog {
public:
    NewMapDialog(EditorContext& ctx, ServerWorkspace& server) : ctx_(ctx), server_(server) {}
    void open() { openRequested_ = true; }
    void draw();                                  // every frame; shows the popup while open

private:
    static void SDLCALL heightMapCallback(void* userdata, const char* const* files, int filter);
    void reset();                                 // fields from the game's data (suggested ids, a source map)
    void loadSourceLayers();
    bool create();

    EditorContext& ctx_;
    ServerWorkspace& server_;
    bool openRequested_ = false;
    NewMapSpec spec_;
    char name_[64] = {};
    char description_[128] = {};
    char heightMap_[512] = {};
    bool useHeightMap_ = false;
    bool addMapInfo_ = true;
    int sizeX_ = 1024, sizeZ_ = 1024;
    std::string layersFor_;                       // the source map sourceLayers_ came from
    std::vector<std::string> sourceLayers_;       // its texlayers.tab names
    std::string message_;
    bool messageIsError_ = false;
    std::mutex dialogMutex_;
    std::string dialogHeightMap_;
};
