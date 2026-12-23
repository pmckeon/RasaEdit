#include "ServerWorkspace.h"

#include "Migrations.h"
#include "MarkerColours.h"

#include "imgui_internal.h"   // DockBuilder

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <cstdlib>
#include <cstring>
#include <set>
#include <cstdio>

ServerWorkspace::ServerWorkspace(EditorContext& ctx) : Workspace(ctx) {
    viewport_.options.showServer = true;             // the server layers are what this workspace is about
    viewport_.options.showMissionAreas = true;
}

void ServerWorkspace::buildDefaultLayout(ImGuiID dockspace) {
    ImGui::DockBuilderRemoveNode(dockspace);
    ImGui::DockBuilderAddNode(dockspace, ImGuiDockNodeFlags_DockSpace);
    ImGui::DockBuilderSetNodeSize(dockspace, ImGui::GetMainViewport()->WorkSize);
    ImGuiID left = 0, centre = 0, right = 0, rightBottom = 0;
    ImGui::DockBuilderSplitNode(dockspace, ImGuiDir_Left, 0.22f, &left, &centre);
    ImGui::DockBuilderSplitNode(centre, ImGuiDir_Right, 0.30f, &right, &centre);
    ImGui::DockBuilderSplitNode(right, ImGuiDir_Down, 0.25f, &rightBottom, &right);
    ImGui::DockBuilderDockWindow("Maps###Server.Maps", left);
    ImGui::DockBuilderDockWindow("Server objects###Server.Objects", left);
    ImGui::DockBuilderDockWindow("Viewport###Server.Viewport", centre);      // first docked = the visible tab
    ImGui::DockBuilderDockWindow("Overview###Server.Overview", centre);
    ImGui::DockBuilderDockWindow("Inspector###Server.Inspector", right);
    ImGui::DockBuilderDockWindow("Creatures###Server.Creatures", right);
    ImGui::DockBuilderDockWindow("Missions###Server.Missions", right);
    ImGui::DockBuilderDockWindow("Loot###Server.Loot", right);
    ImGui::DockBuilderDockWindow("Crafting###Server.Crafting", right);
    ImGui::DockBuilderDockWindow("Migrations###Server.Migrations", right);
    ImGui::DockBuilderDockWindow("Map###Server.Map", rightBottom);
    ImGui::DockBuilderFinish(dockspace);
}

void ServerWorkspace::beginFrame() {
    if (!ImGui::IsAnyItemActive() && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) editItem_ = 0;     // interaction finished
    // RASAEDIT_SERVER_SELECT=<pool|teleporter|object|creature|module|recipe|mission>:<database id>: start with that server object (or creature, in the
    // Creatures panel) selected (previews), once the
    // map's content is loaded.
    static bool preselected = false;
    if (!preselected && serverContent_.mapContextId >= 0) {
        preselected = true;
        if (const char* spec = std::getenv("RASAEDIT_SERVER_SELECT"); spec && *spec) {
            const std::string s = spec;
            const size_t colon = s.find(':');
            const std::string kind = s.substr(0, colon);
            const int64_t id = colon == std::string::npos ? 0 : std::strtoll(s.c_str() + colon + 1, nullptr, 10);
            if (kind == "pool")
                for (size_t k = 0; k < serverContent_.spawnPools.size(); ++k)
                    if (serverContent_.spawnPools[k].id == id) selection_ = Selection{SelectionKind::SpawnPool, k};
            if (kind == "teleporter")
                for (size_t k = 0; k < serverContent_.teleporters.size(); ++k)
                    if (serverContent_.teleporters[k].id == id) selection_ = Selection{SelectionKind::Teleporter, k};
            if (kind == "module") {
                modules_.selected_ = id;
                craftingTab_ = 0;
                focusModules_ = 10;
            }
            if (kind == "recipe") {
                recipes_.selected_ = id;
                craftingTab_ = 2;
                focusModules_ = 10;
            }
            if (kind == "mission") {
                missions_.selectMission(id);
                focusMissions_ = 10;
            }
            if (kind == "creature") {
                creatureSelected_ = int32_t(id);
                focusCreatures_ = 10;                 // a few frames: the docked window may not exist on the first
            }
            if (kind == "object")
                for (size_t k = 0; k < serverContent_.objects.size(); ++k)
                    if (serverContent_.objects[k].id == id && serverContent_.objects[k].kind == ObjectKind::ControlPoint) selection_ = Selection{SelectionKind::Object, k};
            // A placed object is also shown in the viewport ("Show in viewport").
            if (selection_.kind == SelectionKind::SpawnPool || selection_.kind == SelectionKind::Teleporter || selection_.kind == SelectionKind::Object)
                viewport_.focusOn(ctx_, selection_);
            // Options after the id, ";key=value": zoom=<factor> frames it from that many times the usual distance, placeholders=0
            // turns the viewport's placeholder boxes off.
            for (size_t p = s.find(';'); p != std::string::npos; p = s.find(';', p + 1)) {
                const std::string option = s.substr(p + 1, s.find(';', p + 1) - p - 1);
                const size_t eq = option.find('=');
                const std::string key = option.substr(0, eq), value = eq == std::string::npos ? "" : option.substr(eq + 1);
                if (key == "placeholders") ctx_.view.showPlaceholders = value != "0";
                tr::Vec3 target;
                float distance = 0;
                if (key == "zoom" && ctx_.scene && ctx_.scene->focusTarget(selection_, target, distance))
                    ctx_.scene->focusOnPoint(target, distance * std::max(0.1f, float(std::atof(value.c_str()))));
            }
        }
    }
}

void ServerWorkspace::onMapLoaded() {
    loadServerContent();
    overview_.onMapLoaded(ctx_);
}

void ServerWorkspace::showMySqlDialog(const std::string& spec) {
    MySqlSpec m;
    const std::string current = spec.empty() ? ctx_.setting("database") : spec;
    if (parseMySqlSpec(current.find('@') != std::string::npos ? current : std::string(), m)) {
        std::snprintf(mySqlHost_, sizeof mySqlHost_, "%s", m.host.c_str());
        mySqlPort_ = m.port;
        std::snprintf(mySqlUser_, sizeof mySqlUser_, "%s", m.user.c_str());
        std::snprintf(mySqlDatabase_, sizeof mySqlDatabase_, "%s", m.database.c_str());
        std::snprintf(mySqlPassword_, sizeof mySqlPassword_, "%s", m.password.c_str());
    }
    mySqlRemember_ = !ctx_.setting("databasePassword").empty();
    mySqlDialogOpen_ = true;
}

void ServerWorkspace::drawMySqlDialog() {
    if (mySqlDialogOpen_) {
        ImGui::OpenPopup("Connect to a MySQL World database");
        mySqlDialogOpen_ = false;
    }
    ImGui::SetNextWindowSize(ImVec2(460, 0), ImGuiCond_Appearing);
    if (!ImGui::BeginPopupModal("Connect to a MySQL World database", nullptr, ImGuiWindowFlags_NoResize)) return;
    ImGui::TextWrapped("The Rasa.NET World database on a MySQL 8 or MariaDB server (Provider \"MySql\" in Rasa.DBL's databasesettings). "
                       "Apply the server's pending migrations first - the editor reads the schema as it is.");
    ImGui::Separator();
    ImGui::InputText("Host", mySqlHost_, sizeof mySqlHost_);
    ImGui::InputInt("Port", &mySqlPort_, 0);
    mySqlPort_ = std::clamp(mySqlPort_, 1, 65535);
    ImGui::InputText("User", mySqlUser_, sizeof mySqlUser_);
    ImGui::InputText("Password", mySqlPassword_, sizeof mySqlPassword_, ImGuiInputTextFlags_Password);
    ImGui::InputText("Database", mySqlDatabase_, sizeof mySqlDatabase_);
    ImGui::Checkbox("Remember the password", &mySqlRemember_);
    ImGui::SetItemTooltip("Stored in the editor's settings file in plain text. Off: asked for each time the editor reconnects.");
    const bool ready = mySqlHost_[0] && mySqlUser_[0] && mySqlDatabase_[0];
    ImGui::BeginDisabled(!ready);
    if (ImGui::Button("Connect", ImVec2(120, 0))) {
        // The spec keeps the password in memory only until the database is open (openDatabase stores it without).
        const std::string spec = "mysql://" + std::string(mySqlUser_) + (mySqlPassword_[0] ? ":" + std::string(mySqlPassword_) : std::string()) + "@" +
                                 mySqlHost_ + ":" + std::to_string(mySqlPort_) + "/" + mySqlDatabase_;
        rememberPasswordOnOpen_ = mySqlRemember_;
        if (!mySqlRemember_) ctx_.setSetting("databasePassword", "");
        ctx_.queueDatabase(spec);
        std::memset(mySqlPassword_, 0, sizeof mySqlPassword_);
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Cancel", ImVec2(120, 0))) {
        std::memset(mySqlPassword_, 0, sizeof mySqlPassword_);
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

void ServerWorkspace::showDatabaseDialog() {
    static const SDL_DialogFileFilter filters[] = {{"SQLite database", "db;sqlite;sqlite3"}, {"All files", "*"}};
    const std::string current = ctx_.setting("database");
    SDL_ShowOpenFileDialog(databaseDialogCallback, this, ctx_.window, filters, 2, current.empty() ? nullptr : current.c_str(), false);
}

void ServerWorkspace::drawPanels() {
    maps_.draw(ctx_, "Maps###Server.Maps");
    drawMySqlDialog();
    drawServerPanel();
    drawInspectorPanel();
    drawCreaturePanel();
    drawMissionPanel();
    drawLootPanel();
    drawCraftingPanel();
    drawMigrationsPanel();
    drawMapInfoPanel(ctx_, "Map###Server.Map");
    OverviewLayers layers;
    layers.selection = &selection_;
    layers.selectEntities = false;
    layers.dimEntities = true;
    layers.server = database_ ? &serverContent_ : nullptr;
    layers.database = database_.get();
    layers.selectServer = true;
    layers.showServer = viewport_.options.showServer;
    layers.showMissionAreas = viewport_.options.showMissionAreas;
    layers.showRegions = viewport_.options.showRegions;
    layers.clientMarkers = &clientMarkers_;
    layers.label = [this](const Selection& s) { return serverObjectLabel(s); };
    layers.position = [this](const Selection& s, tr::Vec3& p) { return selectionPosition(s, p); };
    layers.showInViewport = [this](const Selection& s) { viewport_.focusOn(ctx_, s); };
    overview_.draw(ctx_, "Overview###Server.Overview", layers);
    // Drawn last: on first creation the newest window becomes the selected tab of a shared dock node.
    viewport_.draw(ctx_, "Viewport###Server.Viewport", selection_, false, true, this);
}

void ServerWorkspace::drawInspectorPanel() {
    if (!ImGui::Begin("Inspector###Server.Inspector")) { ImGui::End(); return; }
    if (!ctx_.map || !isSelected(selection_)) ImGui::TextDisabled("Nothing selected.");
    else drawInspectorContent();
    ImGui::End();
}

void ServerWorkspace::drawEditMenu() {
    if (ImGui::MenuItem("Undo", "Ctrl+Z", false, !undoStack_.empty())) undo();
    if (ImGui::MenuItem("Redo", "Ctrl+Y", false, !redoStack_.empty())) redo();
    ImGui::Separator();
    const bool selected = canEditServer() && isSelected(selection_);
    if (ImGui::MenuItem("Duplicate", "Ctrl+D", false, selected)) duplicateSelected();
    if (ImGui::MenuItem("Delete", "Del", false, selected)) deleteSelected();
    ImGui::Separator();
    if (ImGui::MenuItem("Save Server Changes", "Ctrl+S", false, canEditServer() && hasUnsavedChanges())) saveServer();
    if (ImGui::MenuItem("Revert Server Changes", nullptr, false, hasUnsavedChanges())) revertServer();
}

void SDLCALL ServerWorkspace::databaseDialogCallback(void* userdata, const char* const* filelist, int) {
    auto* workspace = static_cast<ServerWorkspace*>(userdata);
    if (filelist == nullptr || filelist[0] == nullptr) return;
    workspace->ctx_.queueDatabase(filelist[0]);
}

void ServerWorkspace::openDatabase(const std::string& path) {
    try {
        const char* base = SDL_GetBasePath();
        auto database = std::make_unique<WorldDatabase>(path, defaultMySqlPluginDir(base ? base : ""));
        if (ctx_.scene) ctx_.scene->setServerContent(nullptr, nullptr, nullptr);
        serverContent_ = WorldContent{};
        if (selection_.kind != SelectionKind::MapEntity) selection_ = Selection{};
        database_ = std::move(database);
        database_->setMigrationFolder(migrationFolderFor(*database_));
        reloadCreatureDefinitions();
        try {
            missions_.load(*database_);
        } catch (const std::exception& e) {
            missions_.clear();
            ctx_.setStatus(std::string("Mission tables not loaded: ") + e.what(), true);
        }
        try {
            loot_.load(*database_);
        } catch (const std::exception& e) {
            loot_.clear();
            ctx_.setStatus(std::string("Loot tables not loaded: ") + e.what(), true);
        }
        try {
            modules_.load(*database_);
        } catch (const std::exception& e) {
            modules_.clear();
            ctx_.setStatus(std::string("Item module tables not loaded: ") + e.what(), true);
        }
        try {
            recipes_.load(*database_);
        } catch (const std::exception& e) {
            recipes_.clear();
            ctx_.setStatus(std::string("Recipe tables not loaded: ") + e.what(), true);
        }
        // Remembered without the password (WorldDatabase::path); a MySQL password only when the user asked for it.
        ctx_.setSetting("database", database_->path());
        if (database_->isMySql() && rememberPasswordOnOpen_) {
            MySqlSpec m;
            if (parseMySqlSpec(path, m)) ctx_.setSetting("databasePassword", m.password);
        }
        rememberPasswordOnOpen_ = false;
        loadServerContent();
        ctx_.setStatus("Opened server database " + database_->path() + (database_->warnings().empty() ? "" : "  (with schema warnings, see the Server panel)"),
                       !database_->warnings().empty());
    } catch (const std::exception& e) {
        ctx_.setStatus(std::string("Could not open server database: ") + e.what(), true);
        rememberPasswordOnOpen_ = false;
        if (isMySqlSpec(path)) showMySqlDialog(path);  // let the user correct the connection (the password field starts empty)
    }
}

// ------------------------------------------------------------------------------------------
// Migrations (Migrations.h): every save's changes as Up / Down SQL and an EF Core migration, a folder each in the migration folder;
// which a database has is its __EFMigrationsHistory.
// ------------------------------------------------------------------------------------------
std::string ServerWorkspace::migrationFolderFor(const WorldDatabase& database) const {
    const std::string chosen = ctx_.setting("migrationFolder");
    if (!chosen.empty()) return chosen;
    // <Documents>/RasaEdit/Migrations/<the database: its file name, or the MySQL database's name>
    std::string name = database.path();
    if (database.isMySql()) {
        MySqlSpec m;
        if (parseMySqlSpec(name, m)) name = m.host + "_" + m.database;
    } else {
        const auto stem = std::filesystem::u8path(name).stem().u8string();
        name = stem.empty() ? std::string("world") : std::string(stem.begin(), stem.end());
    }
    for (char& c : name)
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '.')) c = '_';
    const char* documents = SDL_GetUserFolder(SDL_FOLDER_DOCUMENTS);
    const std::filesystem::path base = documents ? std::filesystem::u8path(documents) : std::filesystem::current_path();
    const auto text = (base / "RasaEdit" / "Migrations" / std::filesystem::u8path(name)).u8string();
    return std::string(text.begin(), text.end());
}

void ServerWorkspace::reloadFromDatabase() {
    if (!database_) return;
    database_->reload();
    reloadCreatureDefinitions();
    try { missions_.load(*database_); } catch (const std::exception& e) { missions_.clear(); ctx_.setStatus(std::string("Mission tables not loaded: ") + e.what(), true); }
    try { loot_.load(*database_); } catch (const std::exception& e) { loot_.clear(); ctx_.setStatus(std::string("Loot tables not loaded: ") + e.what(), true); }
    try { modules_.load(*database_); } catch (const std::exception& e) { modules_.clear(); ctx_.setStatus(std::string("Item module tables not loaded: ") + e.what(), true); }
    try { recipes_.load(*database_); } catch (const std::exception& e) { recipes_.clear(); ctx_.setStatus(std::string("Recipe tables not loaded: ") + e.what(), true); }
    loadServerContent();
}

void SDLCALL ServerWorkspace::migrationFileCallback(void* userdata, const char* const* files, int) {
    if (!files || !files[0]) return;
    auto* self = static_cast<ServerWorkspace*>(userdata);
    std::lock_guard<std::mutex> lock(self->migrationFileMutex_);
    self->migrationFilePicked_ = files[0];
}

void ServerWorkspace::drawMigrationsPanel() {
    if (!ImGui::Begin("Migrations###Server.Migrations")) { ImGui::End(); return; }
    if (!database_) {
        ImGui::TextDisabled("Open a server database first.");
        ImGui::End();
        return;
    }
    ImGui::TextWrapped("Every save writes its changes as a migration, a folder of its own in the folder below: Up (the changes) and Down "
                       "(their rollback) as SQL - portable .up.sql / .down.sql (SQLite; MySQL with ANSI_QUOTES and NO_BACKSLASH_ESCAPES) and "
                       ".mysql.up.sql / .mysql.down.sql (MySQL / MariaDB as they are) - and as an EF Core migration for Rasa.NET (its "
                       "Rasa.DBL folder: copy it into Rasa.NET's src/). The database records it in __EFMigrationsHistory, as Rasa.NET's "
                       "own migrations, so the same EF migration is never applied twice. Applying one checks every row it touches: if the "
                       "data has changed since, nothing is applied. Send a migration's folder to share it.");
    // Folder.
    {
        static char folder[1024];
        static std::string shownFor;
        if (shownFor != database_->migrationFolder()) {
            std::snprintf(folder, sizeof folder, "%s", database_->migrationFolder().c_str());
            shownFor = database_->migrationFolder();
        }
        ImGui::SetNextItemWidth(-ImGui::GetFontSize() * 9);
        if (ImGui::InputText("##migrationfolder", folder, sizeof folder, ImGuiInputTextFlags_EnterReturnsTrue) ||
            (ImGui::IsItemDeactivatedAfterEdit())) {
            ctx_.setSetting("migrationFolder", folder);
            database_->setMigrationFolder(migrationFolderFor(*database_));
        }
        ImGui::SetItemTooltip("Where the migration files go (empty: <Documents>/RasaEdit/Migrations/<database>).");
        ImGui::SameLine();
        if (ImGui::Button("Open folder")) {
            std::error_code ec;
            std::filesystem::create_directories(std::filesystem::u8path(database_->migrationFolder()), ec);
            const auto generic = std::filesystem::u8path(database_->migrationFolder()).generic_u8string();
            SDL_OpenURL(("file:///" + std::string(generic.begin(), generic.end())).c_str());
        }
    }
    const bool unsaved = hasUnsavedChanges();
    if (unsaved) ImGui::TextColored(ImVec4(1, 0.6f, 0.3f, 1), "Save or revert the unsaved changes before applying or rolling back a migration.");
    const std::vector<WorldDatabase::MigrationRecord> list = database_->migrations();
    if (list.empty()) ImGui::TextDisabled("No migrations yet: the first save makes one.");
    auto run = [&](const WorldDatabase::MigrationRecord& m, bool apply) {
        std::string error;
        if (database_->setMigrationApplied(m.name, apply, error)) {
            reloadFromDatabase();
            ctx_.setStatus(std::string(apply ? "Applied migration " : "Rolled back migration ") + m.name + ". Restart the server to use it.", false);
        } else {
            ctx_.setStatus(std::string(apply ? "Could not apply " : "Could not roll back ") + m.name + ": " + error, true);
        }
    };
    if (!list.empty() &&
        ImGui::BeginTable("migrations", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_Borders | ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable,
                          ImVec2(0, ImGui::GetTextLineHeightWithSpacing() * std::min<size_t>(14, list.size() + 1.5f)))) {
        ImGui::TableSetupColumn("Migration", ImGuiTableColumnFlags_WidthStretch, 3.0f);
        ImGui::TableSetupColumn("Created (UTC)", ImGuiTableColumnFlags_WidthStretch, 1.4f);
        ImGui::TableSetupColumn("Changes", ImGuiTableColumnFlags_WidthStretch, 2.5f);
        ImGui::TableSetupColumn("State", ImGuiTableColumnFlags_WidthStretch, 0.9f);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthStretch, 1.6f);
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();
        for (const auto& m : list) {
            ImGui::PushID(m.name.c_str());
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            if (ImGui::Selectable(m.name.c_str(), migrationViewed_ == m.name)) migrationViewed_ = migrationViewed_ == m.name ? std::string() : m.name;
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(m.createdUtc.c_str());
            ImGui::TableNextColumn();
            ImGui::TextWrapped("%s", m.summary.c_str());
            ImGui::TableNextColumn();
            if (m.filesMissing) {
                ImGui::TextColored(ImVec4(1, 0.6f, 0.3f, 1), "applied, no files");
                ImGui::SetItemTooltip("__EFMigrationsHistory has it, but its folder is not in the migration folder: it cannot be rolled back here.");
            } else if (m.applied) {
                ImGui::TextUnformatted("applied");
            } else {
                ImGui::TextDisabled("rolled back");
            }
            ImGui::TableNextColumn();
            if (unsaved || m.filesMissing) ImGui::BeginDisabled();
            if (migrationConfirm_ == m.name) {
                if (ImGui::SmallButton(m.applied ? "Confirm roll back" : "Confirm apply")) {
                    migrationConfirm_.clear();
                    run(m, !m.applied);
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("Cancel")) migrationConfirm_.clear();
            } else if (ImGui::SmallButton(m.applied ? "Roll back" : "Apply again")) {
                migrationConfirm_ = m.name;
            }
            if (unsaved || m.filesMissing) ImGui::EndDisabled();
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    // The SQL of the migration picked in the list.
    for (const auto& m : list) {
        if (m.name != migrationViewed_ || m.filesMissing) continue;
        ImGui::SeparatorText(m.name.c_str());
        if (ImGui::SmallButton("Open its folder")) {
            const auto generic = std::filesystem::u8path(m.folder).generic_u8string();
            SDL_OpenURL(("file:///" + std::string(generic.begin(), generic.end())).c_str());
        }
        ImGui::SameLine();
        ImGui::TextDisabled("SQL files and Rasa.DBL/ (the EF migration) - send the folder to share the migration");
        const char* tabs[] = {"Up", "Down", "Up (MySQL dialect)", "Down (MySQL dialect)"};
        for (int k = 0; k < 4; ++k) {
            if (k) ImGui::SameLine();
            if (ImGui::RadioButton(tabs[k], migrationViewTab_ == k)) migrationViewTab_ = k;
        }
        std::string text = migrationViewTab_ % 2 == 0 ? m.upSql : m.downSql;
        if (migrationViewTab_ >= 2) text = mySqlDialect(text);
        ImGui::InputTextMultiline("##migrationsql", text.data(), text.size() + 1, ImVec2(-FLT_MIN, ImGui::GetTextLineHeight() * 16),
                                  ImGuiInputTextFlags_ReadOnly);
    }
    // Import: a migration from another database's folder (applied here, with its rollback).
    ImGui::SeparatorText("Apply a migration from files");
    {
        std::lock_guard<std::mutex> lock(migrationFileMutex_);
        if (!migrationFilePicked_.empty()) {
            migrationImportPath_ = migrationFilePicked_;
            migrationFilePicked_.clear();
        }
    }
    static char importPath[1024];
    if (migrationImportPath_ != importPath) std::snprintf(importPath, sizeof importPath, "%s", migrationImportPath_.c_str());
    ImGui::SetNextItemWidth(-ImGui::GetFontSize() * 14);
    if (ImGui::InputText("##migrationimport", importPath, sizeof importPath)) migrationImportPath_ = importPath;
    ImGui::SameLine();
    if (ImGui::Button("Browse...")) {
        static const SDL_DialogFileFilter filters[] = {{"Migration (.up.sql)", "sql"}};
        SDL_ShowOpenFileDialog(&ServerWorkspace::migrationFileCallback, this, nullptr, filters, 1, database_->migrationFolder().c_str(), false);
    }
    ImGui::SameLine();
    if (unsaved || migrationImportPath_.empty()) ImGui::BeginDisabled();
    if (ImGui::Button("Apply")) {
        std::string error;
        if (database_->importMigration(migrationImportPath_, error)) {
            reloadFromDatabase();
            ctx_.setStatus("Applied the migration " + migrationImportPath_ + " (copied into the migration folder; it can be rolled back from the "
                           "list).", false);
            migrationImportPath_.clear();
        } else {
            ctx_.setStatus("Could not apply " + migrationImportPath_ + ": " + error, true);
        }
    }
    if (unsaved || migrationImportPath_.empty()) ImGui::EndDisabled();
    ImGui::TextDisabled("Pick a migration's .up.sql (or its .mysql copy) in its folder; its .down.sql must sit beside it.");
    ImGui::End();
}

void ServerWorkspace::loadServerContent() {
    if (ctx_.scene) ctx_.scene->setServerContent(nullptr, nullptr, nullptr);
    serverContent_ = WorldContent{};
    savedContent_ = WorldContent{};
    undoStack_.clear();
    redoStack_.clear();
    cleanUndoDepth_ = 0;
    cleanReachable_ = true;
    if (selection_.kind != SelectionKind::MapEntity && selection_.kind != SelectionKind::None) selection_ = Selection{};
    if (!database_ || !ctx_.map) return;
    int32_t context = database_->contextIdForMap(ctx_.map->name);
    if (context < 0 && ctx_.gameData && ctx_.mapTemplateId >= 0) {
        const std::vector<int32_t> contexts = ctx_.gameData->contextIdsForMapTemplate(ctx_.mapTemplateId);
        if (!contexts.empty()) context = contexts.front();
    }
    if (context < 0) return;
    clientMarkers_.clear();
    allTeleporters_.clear();                          // re-read with the content (teleporters may have been saved)
    if (ctx_.gameData && ctx_.mapTemplateId >= 0) {
        try { clientMarkers_ = ctx_.gameData->factionedMapMarkers(ctx_.mapTemplateId); } catch (const std::exception&) {}
    }
    if (ctx_.scene) {
        std::vector<SceneView::ClientMapMarker> drawn;
        for (const tr::MapScreenMarker& m : clientMarkers_) drawn.push_back(SceneView::ClientMapMarker{m.entityId, m.type, tr::Vec3{m.x, m.y, m.z}});
        ctx_.scene->setClientMapMarkers(std::move(drawn));
    }
    try {
        serverContent_ = database_->loadMap(context);
        savedContent_ = serverContent_;
    } catch (const std::exception& e) {
        ctx_.setStatus(std::string("Could not read server content: ") + e.what(), true);
        return;
    }
    if (ctx_.scene)
        ctx_.scene->setServerContent(&serverContent_, database_.get(), [this](int32_t id) { return ctx_.classInfo(id).mesh; },
                                     [this](const Creature& creature) {
                                         if (!ctx_.gameData || !database_) return AvatarLook{};
                                         try {
                                             return resolveAvatar(*ctx_.gameData, *database_, creature);
                                         } catch (const std::exception&) {
                                             return AvatarLook{};     // incomplete game data: draw the bare class mesh
                                         }
                                     });
}

bool ServerWorkspace::selectionPosition(const Selection& s, tr::Vec3& position) const {
    const size_t i = s.index;
    switch (s.kind) {
        case SelectionKind::MapEntity: if (ctx_.map && i < ctx_.map->map.entities.size()) { position = ctx_.map->map.entities[i].location; return true; } break;
        case SelectionKind::SpawnPool: if (i < serverContent_.spawnPools.size()) { position = serverContent_.spawnPools[i].position; return true; } break;
        case SelectionKind::Teleporter: if (i < serverContent_.teleporters.size()) { position = serverContent_.teleporters[i].position; return true; } break;
        case SelectionKind::MapLink: if (i < serverContent_.mapLinks.size()) { position = serverContent_.mapLinks[i].position; return true; } break;
        case SelectionKind::Region: if (i < serverContent_.regions.size()) { position = serverContent_.regions[i].area.position; return true; } break;
        case SelectionKind::MissionArea: if (i < serverContent_.missionAreas.size()) { position = serverContent_.missionAreas[i].area.position; return true; } break;
        case SelectionKind::Object: if (i < serverContent_.objects.size()) { position = serverContent_.objects[i].position; return true; } break;
        case SelectionKind::Arrival: if (i < serverContent_.arrivals.size()) { position = serverContent_.arrivals[i].position; return true; } break;
        case SelectionKind::PatrolStep: if (i < serverContent_.patrolSteps.size()) { position = serverContent_.patrolSteps[i].position; return true; } break;
        case SelectionKind::SquadSpawn: if (i < serverContent_.squadSpawns.size()) { position = serverContent_.squadSpawns[i].position; return true; } break;
        case SelectionKind::SquadPoint: if (i < serverContent_.squadPoints.size()) { position = serverContent_.squadPoints[i].position; return true; } break;
        case SelectionKind::SquadPath:                 // its first point
            if (i < serverContent_.squadPaths.size())
                for (const SquadPathPoint& p : serverContent_.squadPoints)
                    if (p.pathId == serverContent_.squadPaths[i].id) { position = p.position; return true; }
            break;
        case SelectionKind::WormholeLock:
            if (i < serverContent_.wormholeLocks.size())
                for (const Teleporter& t : serverContent_.teleporters)
                    if (t.id == serverContent_.wormholeLocks[i].fromTeleporterId) { position = t.position; return true; }
            break;
        default: break;
    }
    return false;
}

std::string ServerWorkspace::serverObjectLabel(const Selection& s) const {
    char text[256];
    const size_t i = s.index;
    switch (s.kind) {
        case SelectionKind::SpawnPool: {
            if (i >= serverContent_.spawnPools.size()) break;
            const SpawnPool& p = serverContent_.spawnPools[i];
            const Creature* c = database_ ? database_->creature(p.slot1.creatureId) : nullptr;
            int slots = 0;
            for (int k = 0; k < 6; ++k) if (spawnSlot(p, k).creatureId > 0) ++slots;
            const bool npc = c && database_->classIsNpc(c->classId), vendor = c && database_->classIsVendor(c->classId);
            std::snprintf(text, sizeof text, "Spawn %lld: %s%s%s", static_cast<long long>(p.id), c ? c->comment.c_str() : "(no creature)",
                          vendor ? " [vendor]" : npc ? " [NPC]" : "", slots > 1 ? (" +" + std::to_string(slots - 1) + " more").c_str() : "");
            return text;
        }
        case SelectionKind::Teleporter:
            if (i >= serverContent_.teleporters.size()) break;
            std::snprintf(text, sizeof text, "Teleporter %lld (type %d): %s", static_cast<long long>(serverContent_.teleporters[i].id),
                          serverContent_.teleporters[i].type, serverContent_.teleporters[i].description.c_str());
            return text;
        case SelectionKind::MapLink: {
            if (i >= serverContent_.mapLinks.size()) break;
            const MapLink& l = serverContent_.mapLinks[i];
            std::string destination = std::to_string(l.destinationMapContextId);
            if (database_) for (const MapInfo& m : database_->maps()) if (m.mapContextId == l.destinationMapContextId) destination = m.name;
            std::snprintf(text, sizeof text, "Map link %lld -> %s%s", static_cast<long long>(l.id), destination.c_str(), l.enabled ? "" : " (disabled)");
            return text;
        }
        case SelectionKind::Region:
            if (i >= serverContent_.regions.size()) break;
            std::snprintf(text, sizeof text, "Region %d: %s", serverContent_.regions[i].regionId, serverContent_.regions[i].comment.c_str());
            return text;
        case SelectionKind::MissionArea:
            if (i >= serverContent_.missionAreas.size()) break;
            std::snprintf(text, sizeof text, "Mission %d area %d: %s", serverContent_.missionAreas[i].missionId, serverContent_.missionAreas[i].areaId,
                          serverContent_.missionAreas[i].comment.c_str());
            return text;
        case SelectionKind::Object:
            if (i >= serverContent_.objects.size()) break;
            std::snprintf(text, sizeof text, "%s %lld: %s", objectKindName(serverContent_.objects[i].kind), static_cast<long long>(serverContent_.objects[i].id),
                          serverContent_.objects[i].name.c_str());
            return text;
        case SelectionKind::Arrival: {
            if (i >= serverContent_.arrivals.size()) break;
            const SpawnArrival& a = serverContent_.arrivals[i];
            std::snprintf(text, sizeof text, "Arrival %lld (%s) for spawn %lld: %s", static_cast<long long>(a.id), arrivalKindName(a.kind),
                          static_cast<long long>(a.poolId), a.comment.c_str());
            return text;
        }
        case SelectionKind::PatrolStep: {
            if (i >= serverContent_.patrolSteps.size()) break;
            const PatrolStep& p = serverContent_.patrolSteps[i];
            std::snprintf(text, sizeof text, "Patrol of spawn %lld, step %d%s%s", static_cast<long long>(p.poolId), p.step,
                          p.hasFacing ? ", turns" : "", p.pauseMs > 0 ? ", pauses" : "");
            return text;
        }
        case SelectionKind::SquadType: {
            if (i >= serverContent_.squadTypes.size()) break;
            const SquadType& t = serverContent_.squadTypes[i];
            int members = 0;
            for (const SquadMember& m : t.members) members += std::max(m.minCount, m.maxCount);
            std::snprintf(text, sizeof text, "Squad type %lld: %s (%s, up to %d)", static_cast<long long>(t.id), t.name.c_str(),
                          squadFormationName(t.formation), std::min(members, 12));
            return text;
        }
        case SelectionKind::SquadPath: {
            if (i >= serverContent_.squadPaths.size()) break;
            const SquadPath& p = serverContent_.squadPaths[i];
            int points = 0;
            for (const SquadPathPoint& q : serverContent_.squadPoints) if (q.pathId == p.id) ++points;
            std::snprintf(text, sizeof text, "Squad path %lld: %s (%s, %d points)", static_cast<long long>(p.id), p.name.c_str(), squadPathModeName(p.mode),
                          points);
            return text;
        }
        case SelectionKind::SquadPoint: {
            if (i >= serverContent_.squadPoints.size()) break;
            const SquadPathPoint& p = serverContent_.squadPoints[i];
            std::snprintf(text, sizeof text, "Squad path %lld, point %d%s%s", static_cast<long long>(p.pathId), p.step, p.pauseMs > 0 ? ", pauses" : "",
                          p.run ? ", runs" : "");
            return text;
        }
        case SelectionKind::SquadSpawn: {
            if (i >= serverContent_.squadSpawns.size()) break;
            const SquadSpawn& p = serverContent_.squadSpawns[i];
            std::string type = "type " + std::to_string(p.typeId);
            for (const SquadType& t : serverContent_.squadTypes)
                if (t.id == p.typeId) type = t.name;
            std::snprintf(text, sizeof text, "Squad spawn %lld: %s%s%s%s", static_cast<long long>(p.id), type.c_str(), p.pathId ? "" : ", holds",
                          p.enabled ? "" : " (disabled)", p.comment.empty() ? "" : (" - " + p.comment).c_str());
            return text;
        }
        case SelectionKind::WormholeLock: {
            if (i >= serverContent_.wormholeLocks.size()) break;
            const WormholeLock& w = serverContent_.wormholeLocks[i];
            auto end = [](int64_t id) { return id == 0 ? std::string("any") : std::to_string(id); };
            std::snprintf(text, sizeof text, "Wormhole lock %lld: %s -> %s, %s %lld%s%s", static_cast<long long>(w.id), end(w.fromTeleporterId).c_str(),
                          end(w.toTeleporterId).c_str(), w.kind == 1 ? "mission" : w.kind == 2 ? "level" : "kind?", static_cast<long long>(w.value),
                          w.hasComment && !w.comment.empty() ? ": " : "", w.hasComment ? w.comment.c_str() : "");
            return text;
        }
        default: break;
    }
    return "";
}

void ServerWorkspace::drawServerPanel() {
    if (!ImGui::Begin("Server objects###Server.Objects")) { ImGui::End(); return; }
    if (!database_) {
        ImGui::TextWrapped("No server database open. Use File > Open Server Database... and choose the Rasa.NET World database "
                           "(rasaworld.db with the SQLite provider), or File > Connect to MySQL Database... for the MySQL provider.");
        if (ImGui::Button("Connect to MySQL...")) showMySqlDialog();
        ImGui::End();
        return;
    }
    ImGui::TextWrapped("%s", database_->path().c_str());
    ImGui::Text("%zu maps, %zu creatures (read-only)", database_->maps().size(), database_->creatureCount());
    if (!database_->warnings().empty() && ImGui::CollapsingHeader("Schema warnings"))
        for (const std::string& w : database_->warnings()) ImGui::TextWrapped("%s", w.c_str());
    if (!ctx_.map) { ImGui::TextDisabled("Select a map."); ImGui::End(); return; }
    if (serverContent_.mapContextId < 0) {
        ImGui::TextDisabled("This map has no entry in map_info.");
        ImGui::End();
        return;
    }
    ImGui::Text("Map context %d", serverContent_.mapContextId);
    if (database_->readOnly()) {
        ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.4f, 1.0f), "Read-only: the database file is not writable.");
    } else {
        if (ImGui::Button("Add...")) ImGui::OpenPopup("addserverobject");
        if (ImGui::BeginPopup("addserverobject")) {
            ImGui::TextDisabled("Placed on the ground at the centre of the viewport");
            if (ImGui::MenuItem("Spawn pool")) addServerObject(SelectionKind::SpawnPool, ObjectKind::Footlocker);
            if (ImGui::MenuItem("Teleporter")) addServerObject(SelectionKind::Teleporter, ObjectKind::Footlocker);
            if (ImGui::MenuItem("Map link")) addServerObject(SelectionKind::MapLink, ObjectKind::Footlocker);
            {
                const bool poolSaved = selection_.kind == SelectionKind::SpawnPool && selection_.index < serverContent_.spawnPools.size() &&
                                       serverContent_.spawnPools[selection_.index].id > 0;
                if (ImGui::MenuItem("Spawn arrival (for the selected spawn pool)", nullptr, false, poolSaved))
                    addServerObject(SelectionKind::Arrival, ObjectKind::Footlocker);
                const bool patrolStep = selection_.kind == SelectionKind::PatrolStep && selection_.index < serverContent_.patrolSteps.size();
                if (database_ && database_->hasTable("spawnpool_patrol") &&
                    ImGui::MenuItem("Patrol step (for the selected spawn pool or after the selected step)", nullptr, false, poolSaved || patrolStep))
                    addServerObject(SelectionKind::PatrolStep, ObjectKind::Footlocker);
            }
            if (ImGui::MenuItem("Footlocker")) addServerObject(SelectionKind::Object, ObjectKind::Footlocker);
            if (database_ && database_->hasTable("ambient_npc") && ImGui::MenuItem("Ambient NPC"))
                addServerObject(SelectionKind::Object, ObjectKind::AmbientNpc);
            if (database_ && database_->hasTable("world_usable") && ImGui::MenuItem("World usable"))
                addServerObject(SelectionKind::Object, ObjectKind::WorldUsable);
            if (database_ && database_->hasTable("world_destructible") && ImGui::MenuItem("World destructible"))
                addServerObject(SelectionKind::Object, ObjectKind::WorldDestructible);
            if (database_ && database_->hasTable("map_emitter") && ImGui::MenuItem("FX emitter"))
                addServerObject(SelectionKind::Object, ObjectKind::Emitter);
            if (database_ && database_->hasTable("world_container") && ImGui::MenuItem("World container"))
                addServerObject(SelectionKind::Object, ObjectKind::WorldContainer);
            if (database_ && database_->hasTable("wormhole_lock") && ImGui::MenuItem("Wormhole lock"))
                addServerObject(SelectionKind::WormholeLock, ObjectKind::Footlocker);
            if (database_ && database_->hasTable("npc_squad_type")) {
                if (ImGui::MenuItem("NPC squad type")) addServerObject(SelectionKind::SquadType, ObjectKind::Footlocker);
                if (ImGui::MenuItem("NPC squad spawn", nullptr, false, !serverContent_.squadTypes.empty()))
                    addServerObject(SelectionKind::SquadSpawn, ObjectKind::Footlocker);
                if (ImGui::MenuItem("NPC squad path (its first point here)")) addServerObject(SelectionKind::SquadPath, ObjectKind::Footlocker);
                const bool onPath = (selection_.kind == SelectionKind::SquadPoint && selection_.index < serverContent_.squadPoints.size()) ||
                                    (selection_.kind == SelectionKind::SquadPath && selection_.index < serverContent_.squadPaths.size());
                if (ImGui::MenuItem("NPC squad path point (after the selected point / for the selected path)", nullptr, false, onPath))
                    addServerObject(SelectionKind::SquadPoint, ObjectKind::Footlocker);
            }
            if (ImGui::MenuItem("Kraftwerk")) addServerObject(SelectionKind::Object, ObjectKind::Kraftwerk);
            if (ImGui::MenuItem("Logos stone")) addServerObject(SelectionKind::Object, ObjectKind::Logos);
            if (controlPointsEditable() && ImGui::MenuItem("Control point")) addServerObject(SelectionKind::Object, ObjectKind::ControlPoint);
            ImGui::EndPopup();
        }
        const bool serverSelected = isSelected(selection_) && selection_.kind != SelectionKind::MapEntity;
        ImGui::SameLine();
        if (!serverSelected) ImGui::BeginDisabled();
        if (ImGui::Button("Duplicate")) duplicateSelected();
        ImGui::SameLine();
        if (ImGui::Button("Delete")) deleteSelected();
        if (!serverSelected) ImGui::EndDisabled();
        ImGui::SameLine();
        if (!hasUnsavedChanges()) ImGui::BeginDisabled();
        if (ImGui::Button("Save")) saveServer();
        ImGui::SameLine();
        if (ImGui::Button("Revert")) revertServer();
        if (!hasUnsavedChanges()) ImGui::EndDisabled();
    }
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputTextWithHint("##serverfilter", "filter", serverFilter_, sizeof serverFilter_);
    const std::string needle = tr::toLowerAscii(serverFilter_);

    auto list = [&](const char* title, SelectionKind kind, size_t count) {
        char header[96];
        std::snprintf(header, sizeof header, "%s (%zu)###%s", title, count, title);
        if (!ImGui::TreeNodeEx(header, count ? 0 : ImGuiTreeNodeFlags_Leaf)) return;
        for (size_t k = 0; k < count; ++k) {
            const Selection s{kind, k};
            const std::string label = serverObjectLabel(s);
            if (!needle.empty() && tr::toLowerAscii(label).find(needle) == std::string::npos) continue;
            ImGui::PushID(int(k));
            if (ImGui::Selectable(label.c_str(), sameSelection(selection_, s), ImGuiSelectableFlags_AllowDoubleClick)) {
                selection_ = s;
                if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) viewport_.focusOn(ctx_, s);
            }
            ImGui::PopID();
        }
        ImGui::TreePop();
    };
    if (ImGui::BeginChild("serverlist")) {
        list("Spawn pools", SelectionKind::SpawnPool, serverContent_.spawnPools.size());
        list("Spawn arrivals", SelectionKind::Arrival, serverContent_.arrivals.size());
        list("Patrol steps", SelectionKind::PatrolStep, serverContent_.patrolSteps.size());
        list("Wormhole locks (all maps)", SelectionKind::WormholeLock, serverContent_.wormholeLocks.size());
        if (database_->hasTable("npc_squad_type")) {
            list("NPC squad spawns", SelectionKind::SquadSpawn, serverContent_.squadSpawns.size());
            list("NPC squad paths", SelectionKind::SquadPath, serverContent_.squadPaths.size());
            list("NPC squad path points", SelectionKind::SquadPoint, serverContent_.squadPoints.size());
            list("NPC squad types (all maps)", SelectionKind::SquadType, serverContent_.squadTypes.size());
        }
        list("Teleporters", SelectionKind::Teleporter, serverContent_.teleporters.size());
        list("Objects", SelectionKind::Object, serverContent_.objects.size());
        list("Map links", SelectionKind::MapLink, serverContent_.mapLinks.size());
        list("Mission areas", SelectionKind::MissionArea, serverContent_.missionAreas.size());
        list("Regions", SelectionKind::Region, serverContent_.regions.size());
        drawMarkerList();
    }
    ImGui::EndChild();
    ImGui::End();
}

void ServerWorkspace::drawInspectorContent() {
    if (canEditServer()) {
        drawServerObjectEditor();
        return;
    }
    const size_t i = selection_.index;
    auto placement = [](const tr::Vec3& p, float rotation) {
        ImGui::Text("Position  %.2f, %.2f, %.2f", p.x, p.y, p.z);
        ImGui::Text("Facing    %.1f deg (%.3f rad)", rotation * 57.29578f, rotation);
    };
    auto creatureLine = [&](const char* label, const SpawnSlot& slot) {
        if (slot.creatureId <= 0) return;
        const Creature* c = database_ ? database_->creature(slot.creatureId) : nullptr;
        if (!c) { ImGui::Text("%s creature %d (not in the creature table)  x%d-%d", label, slot.creatureId, slot.minCount, slot.maxCount); return; }
        const ClassInfo& info = ctx_.classInfo(c->classId);
        ImGui::Text("%s creature %d  %s  x%d-%d", label, c->id, c->comment.c_str(), slot.minCount, slot.maxCount);
        ImGui::TextDisabled("      class %d %s, level %d, faction %d, hp %d%s%s", c->classId, info.name.c_str(), c->level, c->faction, c->maxHp,
                            database_->classIsNpc(c->classId) ? ", NPC" : "", database_->classIsVendor(c->classId) ? ", vendor" : "");
    };
    ImGui::TextWrapped("%s", serverObjectLabel(selection_).c_str());
    ImGui::Separator();
    switch (selection_.kind) {
        case SelectionKind::SpawnPool: {
            if (i >= serverContent_.spawnPools.size()) break;
            const SpawnPool& p = serverContent_.spawnPools[i];
            placement(p.position, p.rotation);
            ImGui::Text("Radius %.1f m, respawn %.1f s", p.radius, p.respawnTime / 10.0);
            ImGui::Text("Mode %s, arrival %s", spawnModeName(p.mode), spawnAnimationName(p.animType));
            ImGui::SeparatorText("Creatures");
            const char* labels[6] = {"1", "2", "3", "4", "5", "6"};
            for (int k = 0; k < 6; ++k) creatureLine(labels[k], spawnSlot(p, k));
            int arrivals = 0;
            for (const SpawnArrival& a : serverContent_.arrivals) if (a.poolId == p.id) ++arrivals;
            if (arrivals) ImGui::Text("%d arrival point(s)", arrivals);
            int steps = 0;
            for (const PatrolStep& s : serverContent_.patrolSteps) if (s.poolId == p.id) ++steps;
            if (steps) ImGui::Text("Patrol of %d step(s)", steps);
            for (const PoolPose& pose : serverContent_.poses)
                if (pose.poolId == p.id) ImGui::Text("Pose %d (%s)", pose.pose, npcPoseName(pose.pose));
            break;
        }
        case SelectionKind::PatrolStep: {
            if (i >= serverContent_.patrolSteps.size()) break;
            const PatrolStep& s = serverContent_.patrolSteps[i];
            placement(s.position, s.hasFacing ? s.facing : 0.0f);
            ImGui::Text("Spawn pool %lld, step %d", static_cast<long long>(s.poolId), s.step);
            ImGui::Text("%s, pause %d ms", s.hasFacing ? "turns to the facing above" : "keeps facing the way it came", s.pauseMs);
            break;
        }
        case SelectionKind::Arrival: {
            if (i >= serverContent_.arrivals.size()) break;
            const SpawnArrival& a = serverContent_.arrivals[i];
            placement(a.position, a.rotation);
            ImGui::Text("Kind %d (%s), spawn pool %lld", a.kind, arrivalKindName(a.kind), static_cast<long long>(a.poolId));
            if (a.kind == 2) ImGui::Text("Teleporter entity %lld", static_cast<long long>(a.entityId));
            break;
        }
        case SelectionKind::Teleporter: {
            if (i >= serverContent_.teleporters.size()) break;
            const Teleporter& t = serverContent_.teleporters[i];
            placement(t.position, t.rotation);
            ImGui::Text("Class %d %s", t.classId, ctx_.classInfo(t.classId).name.c_str());
            break;
        }
        case SelectionKind::Object: {
            if (i >= serverContent_.objects.size()) break;
            const PlacedObject& o = serverContent_.objects[i];
            placement(o.position, o.rotation);
            ImGui::Text("Class %d %s", o.classId, ctx_.classInfo(o.classId).name.c_str());
            break;
        }
        case SelectionKind::WormholeLock:
            break;                                     // the label says it all
        case SelectionKind::MapLink: {
            if (i >= serverContent_.mapLinks.size()) break;
            const MapLink& l = serverContent_.mapLinks[i];
            ImGui::Text("Position  %.2f, %.2f, %.2f   radius %.1f", l.position.x, l.position.y, l.position.z, l.radius);
            ImGui::Text("Kind %d, %s", l.kind, l.enabled ? "enabled" : "disabled");
            ImGui::Text("Destination context %d at %.1f, %.1f, %.1f facing %.1f deg", l.destinationMapContextId, l.destinationPosition.x,
                        l.destinationPosition.y, l.destinationPosition.z, l.destinationRotation * 57.29578f);
            break;
        }
        case SelectionKind::Region:
        case SelectionKind::MissionArea: {
            const AreaShape* a = nullptr;
            if (selection_.kind == SelectionKind::Region && i < serverContent_.regions.size()) a = &serverContent_.regions[i].area;
            if (selection_.kind == SelectionKind::MissionArea && i < serverContent_.missionAreas.size()) a = &serverContent_.missionAreas[i].area;
            if (!a) break;
            ImGui::Text("Centre %.1f, %.1f, %.1f", a->position.x, a->position.y, a->position.z);
            if (a->shape == 2) ImGui::Text("Box %.1f x %.1f m", a->halfX * 2, a->halfZ * 2);
            else ImGui::Text("Circle, radius %.1f m", a->radius);
            ImGui::Text("Height %.0f .. %.0f", a->minY, a->maxY);
            if (selection_.kind == SelectionKind::Region)
                ImGui::Text("%s, %s", serverContent_.regions[i].underground == 1 ? "underground only" : serverContent_.regions[i].underground == 2 ? "surface only" : "anywhere",
                            serverContent_.regions[i].enabled ? "enabled" : "disabled");
            break;
        }
        default: break;
    }
    ImGui::Spacing();
    if (ImGui::Button("Show in overview")) overview_.requestFocus();
    ImGui::SameLine();
    if (ImGui::Button("Show in viewport")) viewport_.focusOn(ctx_, selection_);
}

void ServerWorkspace::beginEdit() {
    if (undoStack_.size() < cleanUndoDepth_) cleanReachable_ = false;       // the saved state is no longer reachable by redo
    undoStack_.push_back(serverContent_);
    redoStack_.clear();
    if (undoStack_.size() > 200) {                                           // keep memory bounded
        undoStack_.erase(undoStack_.begin());
        if (cleanUndoDepth_ > 0) --cleanUndoDepth_;
        else cleanReachable_ = false;
    }
}

void ServerWorkspace::noteEdit() {
    const ImGuiID id = ImGui::GetItemID();
    if (id != editItem_) {
        beginEdit();
        editItem_ = id;
    }
}

void ServerWorkspace::contentChanged() {
    validateSelection();
    if (ctx_.scene) ctx_.scene->refreshServerContent();
}

void ServerWorkspace::validateSelection() {
    size_t count = 0;
    switch (selection_.kind) {
        case SelectionKind::SpawnPool: count = serverContent_.spawnPools.size(); break;
        case SelectionKind::Teleporter: count = serverContent_.teleporters.size(); break;
        case SelectionKind::MapLink: count = serverContent_.mapLinks.size(); break;
        case SelectionKind::Region: count = serverContent_.regions.size(); break;
        case SelectionKind::MissionArea: count = serverContent_.missionAreas.size(); break;
        case SelectionKind::Object: count = serverContent_.objects.size(); break;
        case SelectionKind::Arrival: count = serverContent_.arrivals.size(); break;
        case SelectionKind::PatrolStep: count = serverContent_.patrolSteps.size(); break;
        case SelectionKind::WormholeLock: count = serverContent_.wormholeLocks.size(); break;
        case SelectionKind::SquadSpawn: count = serverContent_.squadSpawns.size(); break;
        case SelectionKind::SquadPoint: count = serverContent_.squadPoints.size(); break;
        case SelectionKind::SquadPath: count = serverContent_.squadPaths.size(); break;
        case SelectionKind::SquadType: count = serverContent_.squadTypes.size(); break;
        default: return;
    }
    if (selection_.index >= count) selection_ = Selection{};
}

void ServerWorkspace::undo() {
    if (undoStack_.empty()) return;
    redoStack_.push_back(serverContent_);
    serverContent_ = undoStack_.back();
    undoStack_.pop_back();
    contentChanged();
}

void ServerWorkspace::redo() {
    if (redoStack_.empty()) return;
    undoStack_.push_back(serverContent_);
    serverContent_ = redoStack_.back();
    redoStack_.pop_back();
    contentChanged();
}

bool ServerWorkspace::saveServer() {
    if (!canEditServer()) return false;
    WorldDatabase::SaveSummary summary;
    std::string error;
    if (!database_->save(savedContent_, serverContent_, summary, error)) {
        ctx_.setStatus("Save failed, nothing was written: " + error, true);
        return false;
    }
    const Selection keep = selection_;
    try {
        serverContent_ = database_->loadMap(serverContent_.mapContextId);     // new rows get their database ids
    } catch (const std::exception& e) {
        ctx_.setStatus(std::string("Saved, but reloading failed: ") + e.what(), true);
    }
    savedContent_ = serverContent_;
    undoStack_.clear();
    redoStack_.clear();
    cleanUndoDepth_ = 0;
    cleanReachable_ = true;
    selection_ = keep;                                                       // rows stay in id order; new rows come last
    contentChanged();
    ctx_.setStatus("Saved: " + std::to_string(summary.inserted) + " added, " + std::to_string(summary.updated) + " changed, " +
                  std::to_string(summary.deleted) + " deleted" + (summary.migration.empty() ? "" : ", migration " + summary.migration) +
                  ". Restart the server to apply.", false);
    return true;
}

void ServerWorkspace::revertServer() {
    if (!hasUnsavedChanges()) return;
    beginEdit();                                                             // revert itself can be undone
    serverContent_ = savedContent_;
    contentChanged();
    ctx_.setStatus("Reverted to the saved server content (Ctrl+Z undoes the revert).", false);
}

tr::Vec3* ServerWorkspace::selectedPosition() {
    const size_t i = selection_.index;
    switch (selection_.kind) {
        case SelectionKind::SpawnPool: return i < serverContent_.spawnPools.size() ? &serverContent_.spawnPools[i].position : nullptr;
        case SelectionKind::Teleporter: return i < serverContent_.teleporters.size() ? &serverContent_.teleporters[i].position : nullptr;
        case SelectionKind::MapLink: return i < serverContent_.mapLinks.size() ? &serverContent_.mapLinks[i].position : nullptr;
        case SelectionKind::Region: return i < serverContent_.regions.size() ? &serverContent_.regions[i].area.position : nullptr;
        case SelectionKind::MissionArea: return i < serverContent_.missionAreas.size() ? &serverContent_.missionAreas[i].area.position : nullptr;
        case SelectionKind::Object: return i < serverContent_.objects.size() ? &serverContent_.objects[i].position : nullptr;
        case SelectionKind::Arrival: return i < serverContent_.arrivals.size() ? &serverContent_.arrivals[i].position : nullptr;
        case SelectionKind::PatrolStep: return i < serverContent_.patrolSteps.size() ? &serverContent_.patrolSteps[i].position : nullptr;
        case SelectionKind::SquadSpawn: return i < serverContent_.squadSpawns.size() ? &serverContent_.squadSpawns[i].position : nullptr;
        case SelectionKind::SquadPoint: return i < serverContent_.squadPoints.size() ? &serverContent_.squadPoints[i].position : nullptr;
        default: return nullptr;
    }
}

float* ServerWorkspace::selectedRotation() {
    const size_t i = selection_.index;
    switch (selection_.kind) {
        case SelectionKind::SpawnPool: return i < serverContent_.spawnPools.size() ? &serverContent_.spawnPools[i].rotation : nullptr;
        case SelectionKind::Teleporter: return i < serverContent_.teleporters.size() ? &serverContent_.teleporters[i].rotation : nullptr;
        case SelectionKind::Object:
            return i < serverContent_.objects.size() && serverContent_.objects[i].kind != ObjectKind::Logos ? &serverContent_.objects[i].rotation : nullptr;
        case SelectionKind::Arrival: return i < serverContent_.arrivals.size() ? &serverContent_.arrivals[i].rotation : nullptr;
        case SelectionKind::PatrolStep:            // only a step that turns the creature has a facing
            return i < serverContent_.patrolSteps.size() && serverContent_.patrolSteps[i].hasFacing ? &serverContent_.patrolSteps[i].facing : nullptr;
        case SelectionKind::SquadSpawn: return i < serverContent_.squadSpawns.size() ? &serverContent_.squadSpawns[i].rotation : nullptr;
        default: return nullptr;
    }
}

void ServerWorkspace::deleteSelected() {
    if (!canEditServer()) return;
    const size_t i = selection_.index;
    std::string what;
    switch (selection_.kind) {
        case SelectionKind::SpawnPool: {
            if (i >= serverContent_.spawnPools.size()) return;
            int arrivals = 0;
            for (const SpawnArrival& a : serverContent_.arrivals) if (a.poolId == serverContent_.spawnPools[i].id) ++arrivals;
            beginEdit();
            const int64_t poolId = serverContent_.spawnPools[i].id;
            serverContent_.spawnPools.erase(serverContent_.spawnPools.begin() + std::ptrdiff_t(i));
            if (poolId > 0) {                                        // the database deletes them with the pool
                serverContent_.arrivals.erase(std::remove_if(serverContent_.arrivals.begin(), serverContent_.arrivals.end(),
                                                             [&](const SpawnArrival& a) { return a.poolId == poolId; }),
                                              serverContent_.arrivals.end());
                serverContent_.patrolSteps.erase(std::remove_if(serverContent_.patrolSteps.begin(), serverContent_.patrolSteps.end(),
                                                                [&](const PatrolStep& s) { return s.poolId == poolId; }),
                                                 serverContent_.patrolSteps.end());
                serverContent_.poses.erase(std::remove_if(serverContent_.poses.begin(), serverContent_.poses.end(),
                                                          [&](const PoolPose& p) { return p.poolId == poolId; }),
                                           serverContent_.poses.end());
                serverContent_.draws.erase(std::remove_if(serverContent_.draws.begin(), serverContent_.draws.end(),
                                                          [&](const PoolDraw& d) { return d.poolId == poolId; }),
                                           serverContent_.draws.end());
                removeControlPointLinks({1, 2}, poolId);
            }
            what = "spawn pool" + (arrivals ? " and its " + std::to_string(arrivals) + " arrival point(s)" : std::string());
            break;
        }
        case SelectionKind::Arrival:
            if (i >= serverContent_.arrivals.size()) return;
            beginEdit();
            serverContent_.arrivals.erase(serverContent_.arrivals.begin() + std::ptrdiff_t(i));
            what = "arrival point";
            break;
        case SelectionKind::PatrolStep:
            if (i >= serverContent_.patrolSteps.size()) return;
            beginEdit();
            serverContent_.patrolSteps.erase(serverContent_.patrolSteps.begin() + std::ptrdiff_t(i));
            what = "patrol step";
            break;
        case SelectionKind::WormholeLock:
            if (i >= serverContent_.wormholeLocks.size()) return;
            beginEdit();
            serverContent_.wormholeLocks.erase(serverContent_.wormholeLocks.begin() + std::ptrdiff_t(i));
            what = "wormhole lock";
            break;
        case SelectionKind::SquadSpawn:
            if (i >= serverContent_.squadSpawns.size()) return;
            beginEdit();
            serverContent_.squadSpawns.erase(serverContent_.squadSpawns.begin() + std::ptrdiff_t(i));
            what = "squad spawn";
            break;
        case SelectionKind::SquadPoint:
            if (i >= serverContent_.squadPoints.size()) return;
            beginEdit();
            serverContent_.squadPoints.erase(serverContent_.squadPoints.begin() + std::ptrdiff_t(i));
            what = "squad path point";
            break;
        case SelectionKind::SquadPath: {
            // Not while a spawn walks it (the server would leave that spawn's squad without its route).
            if (i >= serverContent_.squadPaths.size()) return;
            const int64_t id = serverContent_.squadPaths[i].id;
            for (const SquadSpawn& p : serverContent_.squadSpawns)
                if (p.pathId == id) {
                    ctx_.setStatus("Squad spawn " + std::to_string(p.id) + " walks this path: give it another path (or none) first.", true);
                    return;
                }
            beginEdit();
            auto& points = serverContent_.squadPoints;          // its points go with it (the save deletes them too)
            points.erase(std::remove_if(points.begin(), points.end(), [&](const SquadPathPoint& q) { return q.pathId == id; }), points.end());
            serverContent_.squadPaths.erase(serverContent_.squadPaths.begin() + std::ptrdiff_t(i));
            what = "squad path and its points";
            break;
        }
        case SelectionKind::SquadType: {
            // Types are database-wide: not while a spawn here or on another map sends it.
            if (i >= serverContent_.squadTypes.size()) return;
            const int64_t id = serverContent_.squadTypes[i].id;
            for (const SquadSpawn& p : serverContent_.squadSpawns)
                if (p.typeId == id) {
                    ctx_.setStatus("Squad spawn " + std::to_string(p.id) + " sends this type: give it another type first.", true);
                    return;
                }
            if (const int64_t elsewhere = database_ ? database_->squadSpawnsElsewhere(id, serverContent_.mapContextId) : 0) {
                ctx_.setStatus(std::to_string(elsewhere) + " squad spawn(s) on other maps send this type: it cannot be deleted.", true);
                return;
            }
            beginEdit();
            serverContent_.squadTypes.erase(serverContent_.squadTypes.begin() + std::ptrdiff_t(i));
            what = "squad type and its members";
            break;
        }
        case SelectionKind::Teleporter:
            if (i >= serverContent_.teleporters.size()) return;
            beginEdit();
            if (serverContent_.teleporters[i].id > 0) {
                removeControlPointLinks({3, 4}, serverContent_.teleporters[i].id);
                removeMarkerBindings(1, serverContent_.teleporters[i].id);
                const int64_t id = serverContent_.teleporters[i].id;   // its local links, from it or to it (the save deletes them too)
                auto& links = serverContent_.localTeleporterLinks;
                links.erase(std::remove_if(links.begin(), links.end(),
                                           [&](const LocalTeleporterLink& l) { return l.fromTeleporterId == id || l.toTeleporterId == id; }),
                            links.end());
            }
            serverContent_.teleporters.erase(serverContent_.teleporters.begin() + std::ptrdiff_t(i));
            what = "teleporter";
            break;
        case SelectionKind::MapLink:
            if (i >= serverContent_.mapLinks.size()) return;
            beginEdit();
            serverContent_.mapLinks.erase(serverContent_.mapLinks.begin() + std::ptrdiff_t(i));
            what = "map link";
            break;
        case SelectionKind::Object:
            if (i >= serverContent_.objects.size()) return;
            if (serverContent_.objects[i].kind == ObjectKind::ControlPoint && !controlPointsEditable()) {
                ctx_.setStatus("Control points can be edited but not deleted (this world's control_point table has no marker / owner columns).", true);
                return;
            }
            beginEdit();
            what = objectKindName(serverContent_.objects[i].kind);
            if (serverContent_.objects[i].kind == ObjectKind::ControlPoint) {
                // Its links go with it (the save deletes them too).
                const int64_t id = serverContent_.objects[i].id;
                auto& links = serverContent_.controlPointLinks;
                links.erase(std::remove_if(links.begin(), links.end(), [&](const ControlPointLink& l) { return l.controlPointId == id; }), links.end());
            }
            if (serverContent_.objects[i].kind == ObjectKind::Footlocker && serverContent_.objects[i].id > 0)
                removeControlPointLinks({6}, serverContent_.objects[i].id);
            if (serverContent_.objects[i].kind == ObjectKind::WorldDestructible && serverContent_.objects[i].id > 0)
                removeControlPointLinks({8}, serverContent_.objects[i].id);
            if (serverContent_.objects[i].kind == ObjectKind::Kraftwerk && serverContent_.objects[i].id > 0) removeMarkerBindings(2, serverContent_.objects[i].id);
            serverContent_.objects.erase(serverContent_.objects.begin() + std::ptrdiff_t(i));
            break;
        default:
            ctx_.setStatus("Regions and mission areas can be edited but not deleted.", true);
            return;
    }
    selection_ = Selection{};
    contentChanged();
    ctx_.setStatus("Deleted " + what + " (Ctrl+Z to undo; not saved yet).", false);
}

void ServerWorkspace::duplicateSelected() {
    if (!canEditServer() || !ctx_.scene) return;
    const size_t i = selection_.index;
    const tr::Vec3 offset = scaled(ctx_.scene->camera().right(), 2.0f);
    auto shifted = [&](tr::Vec3 p) {
        p = add(p, tr::Vec3{offset.x, 0, offset.z});
        if (snapToGround_) p.y = ctx_.scene->surfaceHeightBelow(p.x, p.z, p.y + 2.0f, p.y);
        return p;
    };
    switch (selection_.kind) {
        case SelectionKind::SpawnPool: {
            if (i >= serverContent_.spawnPools.size()) return;
            SpawnPool copy = serverContent_.spawnPools[i];
            copy.id = 0;
            copy.position = shifted(copy.position);
            beginEdit();
            serverContent_.spawnPools.push_back(copy);
            selection_ = Selection{SelectionKind::SpawnPool, serverContent_.spawnPools.size() - 1};
            break;
        }
        case SelectionKind::Arrival: {
            if (i >= serverContent_.arrivals.size()) return;
            SpawnArrival copy = serverContent_.arrivals[i];
            copy.id = 0;
            copy.position = shifted(copy.position);
            beginEdit();
            serverContent_.arrivals.push_back(copy);
            selection_ = Selection{SelectionKind::Arrival, serverContent_.arrivals.size() - 1};
            break;
        }
        case SelectionKind::WormholeLock: {
            if (i >= serverContent_.wormholeLocks.size()) return;
            WormholeLock copy = serverContent_.wormholeLocks[i];
            copy.id = 0;
            beginEdit();
            serverContent_.wormholeLocks.push_back(copy);
            selection_ = Selection{SelectionKind::WormholeLock, serverContent_.wormholeLocks.size() - 1};
            break;
        }
        case SelectionKind::PatrolStep: {
            if (i >= serverContent_.patrolSteps.size()) return;
            const PatrolStep source = serverContent_.patrolSteps[i];
            beginEdit();
            insertPatrolStep(source.poolId, source.step, shifted(source.position));
            break;
        }
        case SelectionKind::SquadSpawn: {
            if (i >= serverContent_.squadSpawns.size()) return;
            SquadSpawn copy = serverContent_.squadSpawns[i];
            copy.id = nextSquadId("npc_squad_spawn", serverContent_.squadSpawns);
            copy.position = shifted(copy.position);
            beginEdit();
            serverContent_.squadSpawns.push_back(copy);
            selection_ = Selection{SelectionKind::SquadSpawn, serverContent_.squadSpawns.size() - 1};
            break;
        }
        case SelectionKind::SquadPoint: {
            if (i >= serverContent_.squadPoints.size()) return;
            const SquadPathPoint source = serverContent_.squadPoints[i];
            beginEdit();
            insertSquadPoint(source.pathId, source.step, shifted(source.position));
            break;
        }
        case SelectionKind::SquadPath: {
            if (i >= serverContent_.squadPaths.size()) return;
            SquadPath copy = serverContent_.squadPaths[i];
            const int64_t source = copy.id;
            copy.id = nextSquadId("npc_squad_path", serverContent_.squadPaths);
            copy.name = copy.name.substr(0, 59) + " copy";
            beginEdit();
            std::vector<SquadPathPoint> points;
            for (const SquadPathPoint& q : serverContent_.squadPoints)
                if (q.pathId == source) {
                    SquadPathPoint moved = q;
                    moved.pathId = copy.id;
                    moved.position = shifted(q.position);
                    points.push_back(moved);
                }
            serverContent_.squadPaths.push_back(copy);
            serverContent_.squadPoints.insert(serverContent_.squadPoints.end(), points.begin(), points.end());
            selection_ = Selection{SelectionKind::SquadPath, serverContent_.squadPaths.size() - 1};
            break;
        }
        case SelectionKind::SquadType: {
            if (i >= serverContent_.squadTypes.size()) return;
            SquadType copy = serverContent_.squadTypes[i];
            copy.id = nextSquadId("npc_squad_type", serverContent_.squadTypes);
            copy.name = copy.name.substr(0, 59) + " copy";
            beginEdit();
            serverContent_.squadTypes.push_back(copy);
            selection_ = Selection{SelectionKind::SquadType, serverContent_.squadTypes.size() - 1};
            break;
        }
        case SelectionKind::Teleporter: {
            if (i >= serverContent_.teleporters.size()) return;
            Teleporter copy = serverContent_.teleporters[i];
            copy.id = 0;
            copy.position = shifted(copy.position);
            beginEdit();
            serverContent_.teleporters.push_back(copy);
            selection_ = Selection{SelectionKind::Teleporter, serverContent_.teleporters.size() - 1};
            break;
        }
        case SelectionKind::MapLink: {
            if (i >= serverContent_.mapLinks.size()) return;
            MapLink copy = serverContent_.mapLinks[i];
            copy.id = 0;
            copy.position = shifted(copy.position);
            beginEdit();
            serverContent_.mapLinks.push_back(copy);
            selection_ = Selection{SelectionKind::MapLink, serverContent_.mapLinks.size() - 1};
            break;
        }
        case SelectionKind::Object: {
            if (i >= serverContent_.objects.size() || (serverContent_.objects[i].kind == ObjectKind::ControlPoint && !controlPointsEditable())) {
                ctx_.setStatus("Control points cannot be duplicated (this world's control_point table has no marker / owner columns).", true);
                return;
            }
            PlacedObject copy = serverContent_.objects[i];
            copy.id = 0;
            copy.controlPoint.markerEntityId = 0;               // a marker belongs to one point
            copy.position = shifted(copy.position);
            beginEdit();
            serverContent_.objects.push_back(copy);
            selection_ = Selection{SelectionKind::Object, serverContent_.objects.size() - 1};
            break;
        }
        default:
            ctx_.setStatus("Regions and mission areas cannot be duplicated.", true);
            return;
    }
    contentChanged();
    ctx_.setStatus("Duplicated (not saved yet).", false);
}

void ServerWorkspace::insertPatrolStep(int64_t poolId, int32_t afterStep, const tr::Vec3& position) {
    int32_t last = 0;
    for (const PatrolStep& s : serverContent_.patrolSteps)
        if (s.poolId == poolId) last = std::max(last, s.step);
    PatrolStep step;
    step.poolId = poolId;
    step.position = position;
    if (afterStep < 0) {
        step.step = last + 1;
    } else {
        for (PatrolStep& s : serverContent_.patrolSteps)
            if (s.poolId == poolId && s.step > afterStep) ++s.step;
        step.step = afterStep + 1;
    }
    serverContent_.patrolSteps.push_back(step);
    sortPatrolSteps(poolId, step.step);
}

void ServerWorkspace::sortPatrolSteps(int64_t selectPool, int32_t selectStep) {
    auto& steps = serverContent_.patrolSteps;
    std::stable_sort(steps.begin(), steps.end(),
                     [](const PatrolStep& a, const PatrolStep& b) { return a.poolId != b.poolId ? a.poolId < b.poolId : a.step < b.step; });
    for (size_t k = 0; k < steps.size(); ++k)
        if (steps[k].poolId == selectPool && steps[k].step == selectStep) selection_ = Selection{SelectionKind::PatrolStep, k};
}

void ServerWorkspace::insertSquadPoint(int64_t pathId, int32_t afterStep, const tr::Vec3& position) {
    // After afterStep (later points renumbered up), or at the end of the path for afterStep < 0.
    int32_t last = 0;
    for (const SquadPathPoint& q : serverContent_.squadPoints)
        if (q.pathId == pathId) last = std::max(last, q.step);
    SquadPathPoint point;
    point.pathId = pathId;
    point.position = position;
    if (afterStep < 0) {
        point.step = last + 1;
    } else {
        for (SquadPathPoint& q : serverContent_.squadPoints)
            if (q.pathId == pathId && q.step > afterStep) ++q.step;
        point.step = afterStep + 1;
    }
    serverContent_.squadPoints.push_back(point);
    sortSquadPoints(pathId, point.step);
}

void ServerWorkspace::sortSquadPoints(int64_t selectPath, int32_t selectStep) {
    auto& points = serverContent_.squadPoints;
    std::stable_sort(points.begin(), points.end(),
                     [](const SquadPathPoint& a, const SquadPathPoint& b) { return a.pathId != b.pathId ? a.pathId < b.pathId : a.step < b.step; });
    for (size_t k = 0; k < points.size(); ++k)
        if (points[k].pathId == selectPath && points[k].step == selectStep) selection_ = Selection{SelectionKind::SquadPoint, k};
}

template <class Rows>
int64_t ServerWorkspace::nextSquadId(const char* table, const Rows& rows) const {
    // Squad ids are given by whoever makes the row (Rasa.NET's .squad command takes the next free one): past the table's largest
    // and past any row added here and not saved yet.
    int64_t largest = database_ ? database_->largestId(table) : 0;
    for (const auto& r : rows) largest = std::max(largest, r.id);
    return largest + 1;
}

const PlacedObject* ServerWorkspace::selectedControlPoint() const {
    int64_t pointId = 0;
    if (selection_.kind == SelectionKind::Object && selection_.index < serverContent_.objects.size()) {
        const PlacedObject& o = serverContent_.objects[selection_.index];
        if (o.kind == ObjectKind::ControlPoint) return &o;
        if (o.kind == ObjectKind::Footlocker)
            for (const ControlPointLink& l : serverContent_.controlPointLinks)
                if (l.kind == 6 && l.objectId == o.id && o.id > 0) pointId = l.controlPointId;
        if (o.kind == ObjectKind::WorldDestructible)
            for (const ControlPointLink& l : serverContent_.controlPointLinks)
                if (l.kind == 8 && l.objectId == o.id && o.id > 0) pointId = l.controlPointId;
    }
    if (selection_.kind == SelectionKind::SpawnPool && selection_.index < serverContent_.spawnPools.size()) {
        const int64_t id = serverContent_.spawnPools[selection_.index].id;
        for (const ControlPointLink& l : serverContent_.controlPointLinks)
            if ((l.kind == 1 || l.kind == 2 || l.kind == 7) && l.objectId == id && id > 0) pointId = l.controlPointId;
    }
    if (selection_.kind == SelectionKind::Teleporter && selection_.index < serverContent_.teleporters.size()) {
        const int64_t id = serverContent_.teleporters[selection_.index].id;
        for (const ControlPointLink& l : serverContent_.controlPointLinks)
            if ((l.kind == 3 || l.kind == 4) && l.objectId == id && id > 0) pointId = l.controlPointId;
    }
    if (pointId == 0) return nullptr;
    for (const PlacedObject& o : serverContent_.objects)
        if (o.kind == ObjectKind::ControlPoint && o.id == pointId) return &o;
    return nullptr;
}

void ServerWorkspace::addServerObject(SelectionKind kind, ObjectKind objectKind) {
    if (!canEditServer() || !ctx_.scene) return;
    tr::Vec3 rayOrigin, rayDirection, point;
    ctx_.scene->viewRay(0.0f, 0.0f, rayOrigin, rayDirection);
    if (!ctx_.scene->surfacePoint(rayOrigin, rayDirection, rayOrigin.y - 10.0f, point)) point = add(rayOrigin, scaled(rayDirection, 20.0f));
    // With a control point (or an object linked to one) selected: beside the point, 4 m towards the camera, at the point's own height.
    // Patrol steps and arrival points belong to their pool and stay at the view centre.
    const PlacedObject* nearPoint =
        kind == SelectionKind::WormholeLock || kind == SelectionKind::PatrolStep || kind == SelectionKind::Arrival || kind == SelectionKind::SquadSpawn ||
                kind == SelectionKind::SquadPath || kind == SelectionKind::SquadPoint || kind == SelectionKind::SquadType
            ? nullptr
            : selectedControlPoint();
    if (nearPoint) {
        float dx = rayOrigin.x - nearPoint->position.x, dz = rayOrigin.z - nearPoint->position.z;
        const float d = std::sqrt(dx * dx + dz * dz);
        if (d > 1e-3f) { dx /= d; dz /= d; } else { dx = 1; dz = 0; }
        point = tr::Vec3{nearPoint->position.x + dx * 4.0f, nearPoint->position.y, nearPoint->position.z + dz * 4.0f};
    }
    const char* placedAt = nearPoint ? "beside control point" : "at the centre of the view";
    if (kind == SelectionKind::WormholeLock) {
        // From the selected teleporter when it is one, else from any wormhole; to any; mission kind.
        WormholeLock w;
        if (selection_.kind == SelectionKind::Teleporter && selection_.index < serverContent_.teleporters.size())
            w.fromTeleporterId = serverContent_.teleporters[selection_.index].id;
        w.hasComment = true;
        w.comment = "New wormhole lock";
        beginEdit();
        serverContent_.wormholeLocks.push_back(w);
        selection_ = Selection{SelectionKind::WormholeLock, serverContent_.wormholeLocks.size() - 1};
        contentChanged();
        ctx_.setStatus("Added a wormhole lock (not saved yet).", false);
        return;
    }
    if (kind == SelectionKind::SquadType) {
        // One line of the selected spawn pool's first creature, else the first creature; a wedge at the server's default spacing.
        SquadType t;
        t.id = nextSquadId("npc_squad_type", serverContent_.squadTypes);
        t.name = "New squad";
        int32_t creature = database_->creatureList().empty() ? 0 : database_->creatureList().front().id;
        if (selection_.kind == SelectionKind::SpawnPool && selection_.index < serverContent_.spawnPools.size() &&
            serverContent_.spawnPools[selection_.index].slot1.creatureId > 0)
            creature = serverContent_.spawnPools[selection_.index].slot1.creatureId;
        t.members.push_back(SquadMember{1, creature, 1, 1});
        beginEdit();
        serverContent_.squadTypes.push_back(t);
        selection_ = Selection{SelectionKind::SquadType, serverContent_.squadTypes.size() - 1};
        contentChanged();
        ctx_.setStatus("Added a squad type (not saved yet). Types are shared by every map.", false);
        return;
    }
    if (kind == SelectionKind::SquadSpawn || kind == SelectionKind::SquadPath || kind == SelectionKind::SquadPoint) {
        if (snapToGround_) point.y = ctx_.scene->surfaceHeightBelow(point.x, point.z, point.y + 2.0f, point.y);
        if (kind == SelectionKind::SquadSpawn) {
            // The selected type (or the type of the selected spawn), else the first; facing away from the camera.
            int64_t typeId = serverContent_.squadTypes.empty() ? 0 : serverContent_.squadTypes.front().id;
            if (selection_.kind == SelectionKind::SquadType && selection_.index < serverContent_.squadTypes.size())
                typeId = serverContent_.squadTypes[selection_.index].id;
            if (selection_.kind == SelectionKind::SquadSpawn && selection_.index < serverContent_.squadSpawns.size())
                typeId = serverContent_.squadSpawns[selection_.index].typeId;
            if (typeId == 0) {
                ctx_.setStatus("Add a squad type first: a squad spawn sends a type.", true);
                return;
            }
            SquadSpawn p;
            p.id = nextSquadId("npc_squad_spawn", serverContent_.squadSpawns);
            p.typeId = typeId;
            p.position = point;
            p.rotation = std::atan2(-rayDirection.x, -rayDirection.z);  // forward (-sin r, -cos r) = the view direction
            p.comment = "New squad";
            beginEdit();
            serverContent_.squadSpawns.push_back(p);
            selection_ = Selection{SelectionKind::SquadSpawn, serverContent_.squadSpawns.size() - 1};
        } else if (kind == SelectionKind::SquadPath) {
            SquadPath path;
            path.id = nextSquadId("npc_squad_path", serverContent_.squadPaths);
            path.name = "New path";
            beginEdit();
            serverContent_.squadPaths.push_back(path);
            insertSquadPoint(path.id, -1, point);
        } else {
            int64_t pathId = 0;
            int32_t after = -1;
            if (selection_.kind == SelectionKind::SquadPoint && selection_.index < serverContent_.squadPoints.size()) {
                pathId = serverContent_.squadPoints[selection_.index].pathId;
                after = serverContent_.squadPoints[selection_.index].step;
            } else if (selection_.kind == SelectionKind::SquadPath && selection_.index < serverContent_.squadPaths.size()) {
                pathId = serverContent_.squadPaths[selection_.index].id;
            }
            if (pathId == 0) {
                ctx_.setStatus("Select a squad path or one of its points first.", true);
                return;
            }
            beginEdit();
            insertSquadPoint(pathId, after, point);
        }
        contentChanged();
        ctx_.setStatus("Added at the centre of the view (not saved yet).", false);
        return;
    }
    if (kind == SelectionKind::PatrolStep) {
        // After the selected step, or at the end of the selected (saved) pool's patrol.
        int64_t poolId = 0;
        int32_t after = -1;
        if (selection_.kind == SelectionKind::PatrolStep && selection_.index < serverContent_.patrolSteps.size()) {
            poolId = serverContent_.patrolSteps[selection_.index].poolId;
            after = serverContent_.patrolSteps[selection_.index].step;
        } else if (selection_.kind == SelectionKind::SpawnPool && selection_.index < serverContent_.spawnPools.size()) {
            poolId = serverContent_.spawnPools[selection_.index].id;
        }
        if (poolId <= 0) {
            ctx_.setStatus("Select a saved spawn pool or one of its patrol steps first: a patrol step needs its pool's database id.", true);
            return;
        }
        if (snapToGround_) point.y = ctx_.scene->surfaceHeightBelow(point.x, point.z, point.y + 2.0f, point.y);
        beginEdit();
        insertPatrolStep(poolId, after, point);
        contentChanged();
        ctx_.setStatus("Added a patrol step at the centre of the view (not saved yet).", false);
        return;
    }
    if (kind == SelectionKind::Arrival) {
        // For the selected spawn pool, which must already be saved (the row needs its id).
        if (selection_.kind != SelectionKind::SpawnPool || selection_.index >= serverContent_.spawnPools.size() ||
            serverContent_.spawnPools[selection_.index].id <= 0) {
            ctx_.setStatus("Select a saved spawn pool first: an arrival point needs its pool's database id.", true);
            return;
        }
        const SpawnPool& pool = serverContent_.spawnPools[selection_.index];
        beginEdit();
        SpawnArrival a;
        a.poolId = pool.id;
        a.kind = 1;
        a.position = point;
        a.comment = "New arrival point";
        serverContent_.arrivals.push_back(a);
        selection_ = Selection{SelectionKind::Arrival, serverContent_.arrivals.size() - 1};
        contentChanged();
        ctx_.setStatus("Added an arrival point at the centre of the view (not saved yet).", false);
        return;
    }
    beginEdit();
    switch (kind) {
        case SelectionKind::SpawnPool: {
            SpawnPool p;
            if (selection_.kind == SelectionKind::SpawnPool && selection_.index < serverContent_.spawnPools.size())
                p = serverContent_.spawnPools[selection_.index];                    // start from the selected pool's settings
            else {
                p.respawnTime = 900;                                                // tenths of a second: 90 s, the commonest Wilderness squad time
                p.slot1 = SpawnSlot{database_->creatureList().empty() ? 0 : database_->creatureList().front().id, 1, 1};
            }
            p.id = 0;
            p.position = point;
            p.mapContextId = serverContent_.mapContextId;
            serverContent_.spawnPools.push_back(p);
            selection_ = Selection{SelectionKind::SpawnPool, serverContent_.spawnPools.size() - 1};
            break;
        }
        case SelectionKind::Teleporter: {
            Teleporter t;
            if (!serverContent_.teleporters.empty()) {
                t.classId = serverContent_.teleporters.front().classId;
                t.type = serverContent_.teleporters.front().type;
            }
            t.description = "New teleporter";
            t.position = point;
            t.mapContextId = serverContent_.mapContextId;
            serverContent_.teleporters.push_back(t);
            selection_ = Selection{SelectionKind::Teleporter, serverContent_.teleporters.size() - 1};
            break;
        }
        case SelectionKind::MapLink: {
            MapLink l;
            l.mapContextId = serverContent_.mapContextId;
            l.position = point;
            l.radius = 5.0f;
            l.destinationMapContextId = serverContent_.mapContextId;
            l.destinationPosition = point;
            l.comment = "New map link";
            serverContent_.mapLinks.push_back(l);
            selection_ = Selection{SelectionKind::MapLink, serverContent_.mapLinks.size() - 1};
            break;
        }
        default: {
            PlacedObject o;
            o.kind = objectKind;
            for (const PlacedObject& existing : serverContent_.objects)
                if (existing.kind == objectKind) { o.classId = existing.classId; break; }       // a sensible default class
            o.mapContextId = serverContent_.mapContextId;
            o.position = point;
            o.name = std::string("New ") + objectKindName(objectKind);
            if (objectKind == ObjectKind::ControlPoint) {
                // The Eloh control point unless the map's points use another class; the first client control point marker no point
                // has yet, else none.
                if (o.classId == 0) o.classId = 3814;
                for (const tr::MapScreenMarker& m : clientMarkers_) {
                    if (m.type != 1) continue;
                    bool used = false;
                    for (const PlacedObject& existing : serverContent_.objects)
                        if (existing.kind == ObjectKind::ControlPoint && existing.controlPoint.markerEntityId == m.entityId) used = true;
                    if (!used) {
                        o.controlPoint.markerEntityId = m.entityId;
                        if (!m.name.empty()) o.name = m.name;
                        break;
                    }
                }
            }
            if (objectKind == ObjectKind::WorldContainer) {
                // The class of the map's containers, else the first treasure dispenser class not marked DELETE; no comment.
                if (o.classId == 0 && database_)
                    for (int32_t c : database_->treasureDispenserClasses())
                        if (ctx_.classInfo(c).name.find("DELETE") == std::string::npos) {
                            o.classId = c;
                            break;
                        }
                o.name.clear();
            }
            if (objectKind == ObjectKind::Emitter) {
                o.classId = kEmitterClassId;
                // The package of the emitter last chosen on this map, else none yet (the inspector asks for one).
                for (const PlacedObject& existing : serverContent_.objects)
                    if (existing.kind == ObjectKind::Emitter) o.emitter.packageId = existing.emitter.packageId;
            }
            serverContent_.objects.push_back(o);
            selection_ = Selection{SelectionKind::Object, serverContent_.objects.size() - 1};
            break;
        }
    }
    contentChanged();
    ctx_.setStatus(std::string("Added ") + placedAt + (nearPoint ? " " + nearPoint->name : std::string()) +
                       "; set its fields in the Inspector (not saved yet; link it to the point once saved).", false);
}

// ------------------------------------------------------------------------------------------
// Map-screen markers (map_marker)
// ------------------------------------------------------------------------------------------
void ServerWorkspace::removeMarkerBindings(int32_t objectKind, int64_t objectId) {
    auto& b = serverContent_.mapMarkers;
    b.erase(std::remove_if(b.begin(), b.end(), [&](const MapMarkerBinding& m) { return m.objectKind == objectKind && m.objectId == objectId; }), b.end());
}

const tr::MapScreenMarker* ServerWorkspace::clientMarker(int64_t entityId) const {
    for (const tr::MapScreenMarker& m : clientMarkers_)
        if (m.entityId == entityId) return &m;
    return nullptr;
}

void ServerWorkspace::drawMarkerBinding(int32_t objectKind, int64_t objectId, const tr::Vec3& position, std::initializer_list<int32_t> types) {
    if (!database_ || !database_->hasTable("map_marker")) return;
    ImGui::SeparatorText("Map screen marker (map_marker)");
    if (objectId <= 0) {
        ImGui::TextDisabled("Save the object first.");
        return;
    }
    auto& bindings = serverContent_.mapMarkers;
    const auto describe = [&](int64_t entityId) {
        const tr::MapScreenMarker* m = clientMarker(entityId);
        if (!m) return "marker " + std::to_string(entityId) + " (not one of this map's client markers)";
        return (m->name.empty() ? std::string("(no name)") : m->name) + "  [" + tr::mapScreenMarkerTypeName(m->type) + "]";
    };
    size_t bound = 0;
    for (size_t k = 0; k < bindings.size(); ++k) {
        const MapMarkerBinding& b = bindings[k];
        if (b.objectKind != objectKind || b.objectId != objectId) continue;
        ++bound;
        ImGui::PushID(int(k));
        if (ImGui::SmallButton("x")) {
            beginEdit();
            bindings.erase(bindings.begin() + std::ptrdiff_t(k));
            contentChanged();
            ImGui::PopID();
            break;
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Unbind: the marker is then sent no state");
        ImGui::SameLine();
        ImGui::Text("%s, %.1f m", describe(b.markerEntityId).c_str(), b.matchDistance);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("client entity id %lld", static_cast<long long>(b.markerEntityId));
        ImGui::PopID();
    }
    if (bound == 0) ImGui::TextDisabled("No map-screen marker shows this object's state.");
    // Bind: this map's client markers of a type such an object shows, nearest first.
    std::vector<std::pair<float, const tr::MapScreenMarker*>> candidates;
    for (const tr::MapScreenMarker& m : clientMarkers_) {
        if (std::find(types.begin(), types.end(), m.type) == types.end() || m.nameId < 0) continue;
        const float dx = m.x - position.x, dy = m.y - position.y, dz = m.z - position.z;
        candidates.push_back({std::sqrt(dx * dx + dy * dy + dz * dz), &m});
    }
    std::sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    ImGui::SetNextItemWidth(320);
    if (ImGui::BeginCombo("##bindmarker", "bind a marker...", ImGuiComboFlags_HeightLarge)) {
        for (const auto& [distance, m] : candidates) {
            const MapMarkerBinding* existing = nullptr;
            for (const MapMarkerBinding& b : bindings)
                if (b.markerEntityId == m->entityId) existing = &b;
            if (existing && existing->objectKind == objectKind && existing->objectId == objectId) continue;
            char label[256];
            std::snprintf(label, sizeof label, "%s  [%s] - %.1f m%s", m->name.c_str(), tr::mapScreenMarkerTypeName(m->type), distance,
                          existing ? "  (bound elsewhere: moves here)" : "");
            ImGui::PushID(&m->entityId);
            if (ImGui::Selectable(label)) {
                beginEdit();
                bindings.erase(std::remove_if(bindings.begin(), bindings.end(), [&](const MapMarkerBinding& b) { return b.markerEntityId == m->entityId; }),
                               bindings.end());
                MapMarkerBinding b;
                b.markerEntityId = m->entityId;
                b.markerType = m->type;
                b.objectKind = objectKind;
                b.objectId = objectId;
                b.matchDistance = std::round(double(distance) * 100.0) / 100.0;
                b.hasComment = true;
                b.comment = m->name.substr(0, 64);           // as the seeded rows: the client's marker name (varchar(64))
                bindings.push_back(b);
                contentChanged();
            }
            ImGui::PopID();
        }
        if (candidates.empty()) ImGui::TextDisabled("(no client marker of a matching type on this map)");
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("The client draws its own markers (uimapmarker); binding one to this object makes the server send it this object's state.\n"
                          "The shipped bindings were matched by position (within 25 m).");
}

void ServerWorkspace::drawMarkerList() {
    if (!database_ || !database_->hasTable("map_marker")) return;
    char header[96];
    std::snprintf(header, sizeof header, "Map screen markers (client, %zu)###markers", clientMarkers_.size());
    if (!ImGui::TreeNodeEx(header, clientMarkers_.empty() ? ImGuiTreeNodeFlags_Leaf : 0)) return;
    const std::string needle = tr::toLowerAscii(serverFilter_);
    for (size_t k = 0; k < clientMarkers_.size(); ++k) {
        const tr::MapScreenMarker& m = clientMarkers_[k];
        std::string label = (m.name.empty() ? std::string("(no name: the client skips it)") : m.name) + "  [" + tr::mapScreenMarkerTypeName(m.type) + "]";
        Selection target{};
        std::string boundTo = "unbound";
        for (const MapMarkerBinding& b : serverContent_.mapMarkers) {
            if (b.markerEntityId != m.entityId) continue;
            boundTo = (b.objectKind == 1 ? "teleporter " : "kraftwerks ") + std::to_string(b.objectId);
            if (b.objectKind == 1) {
                for (size_t t = 0; t < serverContent_.teleporters.size(); ++t)
                    if (serverContent_.teleporters[t].id == b.objectId) target = Selection{SelectionKind::Teleporter, t};
            } else {
                for (size_t o = 0; o < serverContent_.objects.size(); ++o)
                    if (serverContent_.objects[o].kind == ObjectKind::Kraftwerk && serverContent_.objects[o].id == b.objectId)
                        target = Selection{SelectionKind::Object, o};
            }
            if (target.kind == SelectionKind::None) boundTo += " (not on this map)";
        }
        if (m.type == 1) boundTo = "control point: control_point.marker_entity_id";
        label += "  -> " + boundTo;
        if (!needle.empty() && tr::toLowerAscii(label).find(needle) == std::string::npos) continue;
        ImGui::PushID(int(k));
        if (ImGui::Selectable(label.c_str(), target.kind != SelectionKind::None && sameSelection(selection_, target), ImGuiSelectableFlags_AllowDoubleClick) &&
            target.kind != SelectionKind::None) {
            selection_ = target;
            if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) viewport_.focusOn(ctx_, target);
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("client entity id %lld at (%.1f, %.1f, %.1f)%s", static_cast<long long>(m.entityId), m.x, m.y, m.z,
                              target.kind == SelectionKind::None && m.type != 1 ? "\nBind it from a teleporter's or Kraftwerk's inspector." : "");
        ImGui::PopID();
    }
    ImGui::TreePop();
}

// ------------------------------------------------------------------------------------------
// Control point links (control_point_link)
// ------------------------------------------------------------------------------------------
std::string ServerWorkspace::linkedObjectLabel(int32_t kind, int64_t objectId) const {
    const std::string id = std::to_string(objectId);
    switch (kind) {
        case 1:
        case 2:
        case 7:
            for (size_t k = 0; k < serverContent_.spawnPools.size(); ++k)
                if (serverContent_.spawnPools[k].id == objectId) return serverObjectLabel(Selection{SelectionKind::SpawnPool, k});
            return "spawn pool " + id + " (not on this map)";
        case 3:
        case 4:
            for (size_t k = 0; k < serverContent_.teleporters.size(); ++k)
                if (serverContent_.teleporters[k].id == objectId) return serverObjectLabel(Selection{SelectionKind::Teleporter, k});
            return "teleporter " + id + " (not on this map)";
        case 5: {
            const Creature* c = database_ ? database_->creature(int32_t(objectId)) : nullptr;
            return "creature " + id + (c ? "  " + c->comment : std::string(" (not in the creature table)"));
        }
        case 6:
            for (size_t k = 0; k < serverContent_.objects.size(); ++k)
                if (serverContent_.objects[k].kind == ObjectKind::Footlocker && serverContent_.objects[k].id == objectId)
                    return serverObjectLabel(Selection{SelectionKind::Object, k});
            return "footlocker " + id + " (not on this map: the server ignores the link)";
        case 8:
            for (size_t k = 0; k < serverContent_.objects.size(); ++k)
                if (serverContent_.objects[k].kind == ObjectKind::WorldDestructible && serverContent_.objects[k].id == objectId)
                    return serverObjectLabel(Selection{SelectionKind::Object, k});
            return "world destructible " + id + " (not on this map)";
        default: return id;
    }
}

Selection ServerWorkspace::linkSelection(int32_t kind, int64_t objectId) const {
    if (kind == 1 || kind == 2 || kind == 7)
        for (size_t k = 0; k < serverContent_.spawnPools.size(); ++k)
            if (serverContent_.spawnPools[k].id == objectId) return Selection{SelectionKind::SpawnPool, k};
    if (kind == 3 || kind == 4)
        for (size_t k = 0; k < serverContent_.teleporters.size(); ++k)
            if (serverContent_.teleporters[k].id == objectId) return Selection{SelectionKind::Teleporter, k};
    if (kind == 6)
        for (size_t k = 0; k < serverContent_.objects.size(); ++k)
            if (serverContent_.objects[k].kind == ObjectKind::Footlocker && serverContent_.objects[k].id == objectId)
                return Selection{SelectionKind::Object, k};
    if (kind == 8)
        for (size_t k = 0; k < serverContent_.objects.size(); ++k)
            if (serverContent_.objects[k].kind == ObjectKind::WorldDestructible && serverContent_.objects[k].id == objectId)
                return Selection{SelectionKind::Object, k};
    return Selection{};
}

void ServerWorkspace::drawGarrisonSelector(const PlacedObject& point) {
    if (!ctx_.scene || point.id <= 0) return;
    int view = ctx_.scene->garrisonViewOf(point.id);
    const char* holder = point.controlPoint.defaultOwner == 1 ? "As held at start (AFS)" : "As held at start (Bane)";
    const char* items[] = {holder, "Bane garrison", "AFS garrison"};
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14);
    if (ImGui::Combo("Garrison shown", &view, items, 3)) ctx_.scene->garrisonViews[point.id] = view;
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Rasa.NET spawns only the garrison of the side holding the point; the other side's pools are suspended.\n"
                          "The viewport draws the chosen side's pools and leaves the other side's out (a selected pool is drawn).\n"
                          "A view setting only: nothing is saved.");
}

void ServerWorkspace::drawPointSection() {
    const size_t k = pointSection_;
    pointSection_ = SIZE_MAX;
    if (k >= serverContent_.objects.size() || serverContent_.objects[k].kind != ObjectKind::ControlPoint) return;
    const PlacedObject& point = serverContent_.objects[k];
    // A shaded, bordered block after the selected object's own fields, so the two do not run together. Drawn with draw list
    // channels rather than a child window: the selected row's scroll-into-view must scroll the inspector itself.
    ImGui::Spacing();
    ImGui::Spacing();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->ChannelsSplit(2);
    draw->ChannelsSetCurrent(1);
    const ImGuiStyle& style = ImGui::GetStyle();
    const float left = ImGui::GetCursorScreenPos().x, right = left + ImGui::GetContentRegionAvail().x;
    const float top = ImGui::GetCursorScreenPos().y;
    ImGui::Dummy(ImVec2(0, style.FramePadding.y));
    ImGui::Indent(style.FramePadding.x);
    ImGui::TextColored(ImVec4(0.6f, 0.85f, 1.0f, 1.0f), "Control point %s", point.name.empty() ? std::to_string(point.id).c_str() : point.name.c_str());
    ImGui::SameLine();
    ImGui::PushID("pointSection");
    if (ImGui::SmallButton("select")) selection_ = Selection{SelectionKind::Object, k};
    drawGarrisonSelector(point);
    drawControlPointLinks(point);
    ImGui::PopID();
    ImGui::Unindent(style.FramePadding.x);
    ImGui::Dummy(ImVec2(0, style.FramePadding.y));
    const float bottom = ImGui::GetItemRectMax().y;
    draw->ChannelsSetCurrent(0);
    draw->AddRectFilled(ImVec2(left - 2, top), ImVec2(right + 2, bottom), ImGui::GetColorU32(ImGuiCol_FrameBg, 0.6f), style.FrameRounding);
    draw->AddRect(ImVec2(left - 2, top), ImVec2(right + 2, bottom), ImGui::GetColorU32(ImVec4(0.6f, 0.85f, 1.0f, 0.5f)), style.FrameRounding);
    draw->ChannelsMerge();
}

void ServerWorkspace::removeControlPointLinks(std::initializer_list<int32_t> kinds, int64_t objectId) {
    auto& links = serverContent_.controlPointLinks;
    links.erase(std::remove_if(links.begin(), links.end(),
                               [&](const ControlPointLink& l) {
                                   return l.objectId == objectId && std::find(kinds.begin(), kinds.end(), l.kind) != kinds.end();
                               }),
                links.end());
}

void ServerWorkspace::drawControlPointMembership(std::initializer_list<int32_t> kinds, int64_t objectId) {
    if (objectId <= 0) return;
    for (const ControlPointLink& l : serverContent_.controlPointLinks) {
        if (l.objectId != objectId || std::find(kinds.begin(), kinds.end(), l.kind) == kinds.end()) continue;
        std::string point = "control point " + std::to_string(l.controlPointId);
        for (size_t k = 0; k < serverContent_.objects.size(); ++k) {
            const PlacedObject& o = serverContent_.objects[k];
            if (o.kind != ObjectKind::ControlPoint || o.id != l.controlPointId) continue;
            point = o.name.empty() ? point : o.name;
            ImGui::TextColored(ImVec4(0.6f, 0.85f, 1.0f, 1.0f), "%s of control point %s", controlPointLinkKindName(l.kind), point.c_str());
            ImGui::SameLine();
            ImGui::PushID(int(k));
            if (ImGui::SmallButton("select")) selection_ = Selection{SelectionKind::Object, k};
            ImGui::PopID();
            pointSection_ = k;                          // its whole list, this object highlighted, at the end (drawPointSection)
            return;                                     // the server keeps one point per object (the last link)
        }
    }
}

bool ServerWorkspace::controlPointsEditable() const {
    return database_ && database_->hasColumn("control_point", "marker_entity_id") && database_->hasColumn("control_point", "default_owner");
}

void ServerWorkspace::drawControlPointFields(PlacedObject& point) {
    // Rasa.NET ControlPointEntry: the client's map marker the point's owner is sent under (MapMarkerManager: UpdateMapMarker with
    // the marker's entity id; 0 = none sent), and the side that holds it until it first changes hands.
    ImGui::SeparatorText("Control point");
    const ImVec4 warn(1.0f, 0.8f, 0.3f, 1.0f);
    const float fieldWidth = ImGui::GetFontSize() * 14;
    ControlPointSettings& c = point.controlPoint;
    const tr::MapScreenMarker* marker = c.markerEntityId ? clientMarker(c.markerEntityId) : nullptr;
    const auto markerLabel = [&](const tr::MapScreenMarker& m) {
        const float dx = m.x - point.position.x, dy = m.y - point.position.y, dz = m.z - point.position.z;
        char buf[256];
        std::snprintf(buf, sizeof buf, "%s  (%lld, %.0f m)", m.name.empty() ? tr::mapScreenMarkerTypeName(m.type) : m.name.c_str(),
                      static_cast<long long>(m.entityId), std::sqrt(dx * dx + dy * dy + dz * dz));
        return std::string(buf);
    };
    const std::string current = c.markerEntityId == 0 ? std::string("(none)")
                                : marker              ? markerLabel(*marker)
                                                      : std::to_string(c.markerEntityId) + "  (not a marker of this map)";
    ImGui::SetNextItemWidth(fieldWidth);
    if (ImGui::BeginCombo("Map marker", current.c_str())) {
        if (ImGui::Selectable("(none)", c.markerEntityId == 0)) {
            noteEdit();
            c.markerEntityId = 0;
            contentChanged();
        }
        // The client's control point markers of this map (uimapmarker type 1, CONTROL_POINT).
        for (const tr::MapScreenMarker& m : clientMarkers_) {
            if (m.type != 1) continue;
            ImGui::PushID(static_cast<int>(m.entityId & 0x7FFFFFFF));
            if (ImGui::Selectable(markerLabel(m).c_str(), m.entityId == c.markerEntityId)) {
                noteEdit();
                c.markerEntityId = m.entityId;
                contentChanged();
            }
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("The client's control point marker on the map screen (uimapmarker); the server sends the point's owner under it.");
    if (marker) {
        ImGui::SameLine();
        if (ImGui::SmallButton("Move here")) {
            // The seeds put a point at its marker (Rasa.NET ControlPointSeed); the server sets it on the ground beneath.
            noteEdit();
            point.position = tr::Vec3{marker->x, marker->y, marker->z};
            contentChanged();
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Put the point at its marker's position (the server sets it on the ground beneath).");
    }
    if (c.markerEntityId != 0 && !marker) ImGui::TextColored(warn, "The client has no marker with this id on this map: no owner is shown on the map screen.");
    if (marker && marker->type != 1) ImGui::TextColored(warn, "This marker is a %s, not a control point.", tr::mapScreenMarkerTypeName(marker->type));
    for (const PlacedObject& other : serverContent_.objects)
        if (&other != &point && other.kind == ObjectKind::ControlPoint && c.markerEntityId != 0 && other.controlPoint.markerEntityId == c.markerEntityId)
            ImGui::TextColored(warn, "Control point %lld (%s) uses this marker too.", static_cast<long long>(other.id), other.name.c_str());
    int owner = c.defaultOwner == 1 ? 1 : 0;
    ImGui::SetNextItemWidth(fieldWidth);
    if (ImGui::Combo("Starts held by", &owner, "Bane\0AFS\0")) {
        noteEdit();
        c.defaultOwner = owner;
        contentChanged();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("default_owner: who holds the point until it first changes hands. The server keeps the current owner apart\n"
                          "(control_point_state), so a change applies to a point that has never changed hands.");
    if (c.defaultOwner != 0 && c.defaultOwner != 1)
        ImGui::TextColored(warn, "default_owner %lld: the server reads it as Bane.", static_cast<long long>(c.defaultOwner));
    if (point.id <= 0) ImGui::TextDisabled("New: saved with the table's largest id + 1.");
}

void ServerWorkspace::drawControlPointLinks(const PlacedObject& point) {
    ImGui::SeparatorText("Garrison and holdings (control_point_link)");
    if (point.id <= 0) {
        ImGui::TextDisabled("Save the control point first.");
        return;
    }
    auto& links = serverContent_.controlPointLinks;
    const ImVec4 warn(1.0f, 0.8f, 0.3f, 1.0f);
    for (int32_t kind = 1; kind <= 8; ++kind) {
        ImGui::PushID(kind);
        ImGui::TextUnformatted(controlPointLinkKindName(kind));
        static const char* help[] = {"", "spawn pools that stand here while the Bane hold the point", "spawn pools that stand here while the AFS hold it",
                                     "the teleporter of its hospital (AFS-held only)", "the teleporter of its waypoint (AFS-held only)",
                                     "creature rows that count as bosses of its garrison", "the footlocker of its clan lockbox (one a point; clan-held only)",
                                     "AFS service NPC pools (vendors, trainers, medics) that stand only while the AFS hold it; overrides the nearest-point rule",
                                     "force fields (world_destructible rows) that are the holder's: AFS blue (players pass) while the AFS hold it, Bane red (players shoot it down) while the Bane do"};
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", help[kind]);
        size_t count = 0;
        for (size_t k = 0; k < links.size(); ++k) {
            const ControlPointLink l = links[k];
            if (l.controlPointId != point.id || l.kind != kind) continue;
            ++count;
            ImGui::PushID(int(k));
            // Remove first, so it stays in view whatever the label's length.
            if (ImGui::SmallButton("x")) {
                beginEdit();
                links.erase(links.begin() + std::ptrdiff_t(k));
                contentChanged();
                ImGui::PopID();
                break;
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Remove this link");
            ImGui::SameLine();
            // Click selects the object (the viewport highlights it and draws its line), double-click also flies there. The
            // selected object's row is highlighted.
            const Selection target = linkSelection(kind, l.objectId);
            const bool isSelected = target.kind != SelectionKind::None && sameSelection(target, selection_);
            const std::string label = linkedObjectLabel(kind, l.objectId);
            // The garrison the viewport leaves out at this point: greyed.
            const int view = ctx_.scene ? ctx_.scene->garrisonViewOf(point.id) : 0;
            const int shownKind = view == 1 ? 1 : view == 2 ? 2 : point.controlPoint.defaultOwner == 1 ? 2 : 1;
            const bool hidden = (kind == 1 || kind == 2 || kind == 7) && (kind == 7 ? 2 : kind) != shownKind;
            if (hidden) ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
            if (target.kind == SelectionKind::None) {
                ImGui::TextUnformatted(label.c_str());
            } else {
                if (ImGui::Selectable(label.c_str(), isSelected, ImGuiSelectableFlags_AllowDoubleClick)) {
                    selection_ = target;
                    if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) viewport_.focusOn(ctx_, target);
                }
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("%s\nClick: select, double-click: select and fly there.%s", label.c_str(),
                                      hidden ? "\nNot drawn: the garrison shown at this point is the other side's." : "");
            }
            if (hidden) ImGui::PopStyleColor();
            // Checks the server's loader makes or the shipped data follows.
            if (kind == 3 || kind == 4)
                for (const Teleporter& t : serverContent_.teleporters)
                    if (t.id == l.objectId && t.type != (kind == 3 ? 5 : 2)) {
                        ImGui::SameLine();
                        ImGui::TextColored(warn, "(type %d; shipped %s are type %d)", t.type, kind == 3 ? "hospitals" : "waypoints", kind == 3 ? 5 : 2);
                    }
            int owners = 0;
            for (const ControlPointLink& o : links)
                if (o.objectId == l.objectId && kind <= 4 && o.kind <= 4 && ((kind <= 2) == (o.kind <= 2))) ++owners;
            // ControlPoints.ApplyFields puts the field on the holder's side (PlacedDestructibles.SetSide): only a force field has sides.
            if (kind == 8)
                for (const PlacedObject& o : serverContent_.objects)
                    if (o.kind == ObjectKind::WorldDestructible && o.id == l.objectId && !isMissionForceFieldClass(o.classId)) {
                        ImGui::SameLine();
                        ImGui::TextColored(warn, "(class %d is no force field: the server has no side to give it)", o.classId);
                    }
            if (owners > 1) {
                ImGui::SameLine();
                ImGui::TextColored(warn, "(linked %d times: the server keeps the last)", owners);
            }
            ImGui::PopID();
        }
        // Add: saved objects of the right kind on this map (a link names a row id).
        const auto add = [&](int64_t objectId) {
            beginEdit();
            links.push_back(ControlPointLink{point.id, kind, objectId});
            contentChanged();
        };
        if (kind == 5) {
            int32_t creature = 0;
            ImGui::SetNextItemWidth(320);
            if (creatureCombo("##boss", creature, false) && creature > 0) add(creature);
        } else if (kind == 6 && count > 0) {
            ImGui::TextDisabled("  (one lockbox a point)");
        } else {
            ImGui::SetNextItemWidth(320);
            if (ImGui::BeginCombo("##add", "add...", ImGuiComboFlags_HeightLarge)) {
                const auto linked = [&](int64_t id) {
                    for (const ControlPointLink& l : links)
                        if (l.controlPointId == point.id && l.kind == kind && l.objectId == id) return true;
                    return false;
                };
                if (kind <= 2 || kind == 7)
                    for (size_t k = 0; k < serverContent_.spawnPools.size(); ++k) {
                        const int64_t id = serverContent_.spawnPools[k].id;
                        if (id <= 0 || linked(id)) continue;
                        ImGui::PushID(int(k));
                        if (ImGui::Selectable(serverObjectLabel(Selection{SelectionKind::SpawnPool, k}).c_str())) add(id);
                        ImGui::PopID();
                    }
                if (kind == 3 || kind == 4)
                    for (size_t k = 0; k < serverContent_.teleporters.size(); ++k) {
                        const Teleporter& t = serverContent_.teleporters[k];
                        if (t.id <= 0 || linked(t.id)) continue;
                        ImGui::PushID(int(k));
                        if (ImGui::Selectable((serverObjectLabel(Selection{SelectionKind::Teleporter, k}) + "  (type " + std::to_string(t.type) + ")").c_str()))
                            add(t.id);
                        ImGui::PopID();
                    }
                if (kind == 6)
                    for (size_t k = 0; k < serverContent_.objects.size(); ++k) {
                        const PlacedObject& o = serverContent_.objects[k];
                        if (o.kind != ObjectKind::Footlocker || o.id <= 0) continue;
                        ImGui::PushID(int(k));
                        if (ImGui::Selectable(serverObjectLabel(Selection{SelectionKind::Object, k}).c_str())) add(o.id);
                        ImGui::PopID();
                    }
                if (kind == 8)
                    for (size_t k = 0; k < serverContent_.objects.size(); ++k) {
                        const PlacedObject& o = serverContent_.objects[k];
                        if (o.kind != ObjectKind::WorldDestructible || o.id <= 0 || linked(o.id)) continue;
                        ImGui::PushID(int(k));
                        std::string label = serverObjectLabel(Selection{SelectionKind::Object, k});
                        if (!isMissionForceFieldClass(o.classId)) label += "  (not a force field class)";
                        if (ImGui::Selectable(label.c_str())) add(o.id);
                        ImGui::PopID();
                    }
                ImGui::TextDisabled("(saved objects of this map only)");
                ImGui::EndCombo();
            }
        }
        ImGui::PopID();
    }
}

bool ServerWorkspace::fxPackageCombo(const char* id, int64_t& packageId) {
    if (!fxPackagesRead_ && ctx_.gameData) {
        fxPackagesRead_ = true;
        try { fxPackages_ = ctx_.gameData->stringsWithExtension(".pkg"); } catch (const std::exception&) {}
    }
    std::string current = "(none)";
    for (const auto& [pid, name] : fxPackages_)
        if (pid == packageId) current = name;
    if (packageId != 0 && current == "(none)") current = "#" + std::to_string(packageId) + " (not a package)";
    bool changed = false;
    if (ImGui::BeginCombo(id, current.c_str(), ImGuiComboFlags_HeightLarge)) {
        if (ImGui::IsWindowAppearing()) {
            fxPackageFilter_[0] = 0;
            ImGui::SetKeyboardFocusHere();
        }
        ImGui::InputTextWithHint("##filter", "filter (words)", fxPackageFilter_, sizeof fxPackageFilter_);
        // Every word must appear (as Rasa.NET's .emitter search does).
        std::vector<std::string> words;
        {
            std::string w;
            for (const char* c = fxPackageFilter_;; ++c) {
                if (*c == 0 || *c == ' ') {
                    if (!w.empty()) words.push_back(w);
                    w.clear();
                    if (*c == 0) break;
                } else w += char(std::tolower(static_cast<unsigned char>(*c)));
            }
        }
        size_t shown = 0;
        for (const auto& [pid, name] : fxPackages_) {
            std::string lower = name;
            for (char& c : lower) c = char(std::tolower(static_cast<unsigned char>(c)));
            bool match = true;
            for (const std::string& w : words) match = match && lower.find(w) != std::string::npos;
            if (!match) continue;
            if (++shown > 500) {
                ImGui::TextDisabled("(more: filter)");
                break;
            }
            ImGui::PushID(pid);
            if (ImGui::Selectable(name.c_str(), pid == packageId)) {
                noteEdit();
                packageId = pid;
                changed = true;
            }
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    return changed;
}

const LookupList& ServerWorkspace::allTeleporters() {
    if (allTeleporters_.empty() && database_ && database_->hasTable("teleporter")) {
        try {
            const DbTable t = database_->loadTable("teleporter");
            const int id = t.column("id"), description = t.column("description"), map = t.column("map_context_id"), type = t.column("type");
            for (const auto& r : t.rows) {
                std::string where = std::to_string(r[size_t(map)].asInt());
                for (const MapInfo& m : database_->maps())
                    if (m.mapContextId == r[size_t(map)].asInt()) where = m.name;
                std::string kind = "type " + std::to_string(r[size_t(type)].asInt());
                for (const auto& v : lookup::kWaypointTypes)
                    if (v.first == r[size_t(type)].asInt()) kind = v.second;
                allTeleporters_.push_back(LookupChoice{r[size_t(id)].asInt(), r[size_t(description)].t + " - " + where + " (" + kind + ")"});
            }
        } catch (const std::exception&) {}
    }
    return allTeleporters_;
}

bool ServerWorkspace::creatureCombo(const char* id, int32_t& creatureId, bool allowNone) {
    const Creature* current = database_->creature(creatureId);
    char preview[160];
    if (creatureId <= 0) std::snprintf(preview, sizeof preview, "(none)");
    else std::snprintf(preview, sizeof preview, "%d  %s", creatureId, current ? current->comment.c_str() : "(not in the creature table)");
    bool changed = false;
    if (ImGui::BeginCombo(id, preview, ImGuiComboFlags_HeightLarge)) {
        if (ImGui::IsWindowAppearing()) {
            creatureFilter_[0] = 0;
            ImGui::SetKeyboardFocusHere();
        }
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputTextWithHint("##creaturefilter", "search by name, class or id", creatureFilter_, sizeof creatureFilter_);
        const std::string needle = tr::toLowerAscii(creatureFilter_);
        if (allowNone && ImGui::Selectable("(none)", creatureId <= 0)) {
            creatureId = 0;
            changed = true;
        }
        for (const Creature& c : database_->creatureList()) {
            const ClassInfo& info = ctx_.classInfo(c.classId);
            char label[256];
            std::snprintf(label, sizeof label, "%d  %s  (lvl %d, %s)%s", c.id, c.comment.c_str(), c.level, info.name.c_str(),
                          database_->classIsVendor(c.classId) ? " vendor" : database_->classIsNpc(c.classId) ? " NPC" : "");
            if (!needle.empty() && tr::toLowerAscii(label).find(needle) == std::string::npos) continue;
            if (ImGui::Selectable(label, c.id == creatureId)) {
                creatureId = c.id;
                changed = true;
            }
        }
        ImGui::EndCombo();
    }
    return changed;
}

void ServerWorkspace::drawServerObjectEditor() {
    const size_t i = selection_.index;
    pointSection_ = SIZE_MAX;
    // The selected object's name in the viewport's selection colour.
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(markerColour::selected.x, markerColour::selected.y, markerColour::selected.z, 1.0f));
    ImGui::TextWrapped("%s", serverObjectLabel(selection_).c_str());
    ImGui::PopStyleColor();
    ImGui::TextDisabled("Drag in the viewport to move, Ctrl+wheel to rotate, Del to delete, Ctrl+D to duplicate.");
    ImGui::Separator();
    const float fieldWidth = ImGui::GetFontSize() * 14;
    // Each widget edits a copy; the first change of an interaction takes the undo snapshot.
    auto position = [&](const char* label, tr::Vec3& target) {
        float v[3] = {target.x, target.y, target.z};
        ImGui::SetNextItemWidth(fieldWidth);
        if (ImGui::DragFloat3(label, v, 0.1f, 0, 0, "%.2f")) {
            noteEdit();
            target = tr::Vec3{v[0], v[1], v[2]};
            contentChanged();
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Snap to ground") && ctx_.scene) {
            beginEdit();
            target.y = ctx_.scene->surfaceHeightBelow(target.x, target.z, target.y + 2.0f, target.y);   // first surface below
            contentChanged();
        }
    };
    auto angle = [&](const char* label, float& radians) {
        float degrees = radians * 57.29578f;
        ImGui::SetNextItemWidth(fieldWidth);
        if (ImGui::DragFloat(label, &degrees, 1.0f, -360.0f, 360.0f, "%.1f deg")) {
            noteEdit();
            radians = degrees / 57.29578f;
            contentChanged();
        }
    };
    auto number = [&](const char* label, float& value, float speed, float lo, float hi) {
        float v = value;
        ImGui::SetNextItemWidth(fieldWidth);
        if (ImGui::DragFloat(label, &v, speed, lo, hi, "%.2f")) {
            noteEdit();
            value = v;
            contentChanged();
        }
    };
    auto integer = [&](const char* label, int32_t& value) {
        int v = value;
        ImGui::SetNextItemWidth(fieldWidth);
        if (ImGui::InputInt(label, &v)) {
            noteEdit();
            value = v;
            contentChanged();
        }
    };
    auto text = [&](const char* label, std::string& value) {
        char buffer[256];
        std::snprintf(buffer, sizeof buffer, "%s", value.c_str());
        ImGui::SetNextItemWidth(fieldWidth);
        if (ImGui::InputText(label, buffer, sizeof buffer)) {
            noteEdit();
            value = buffer;
            contentChanged();
        }
    };
    auto flag = [&](const char* label, bool& value) {
        bool v = value;
        if (ImGui::Checkbox(label, &v)) {
            noteEdit();
            value = v;
            contentChanged();
        }
    };
    auto choice = [&](const char* label, int32_t& value, std::initializer_list<const char*> names) {
        int v = value;
        std::string items;
        for (const char* n : names) items += std::string(n) + '\0';
        ImGui::SetNextItemWidth(fieldWidth);
        if (ImGui::Combo(label, &v, items.c_str())) {
            noteEdit();
            value = v;
            contentChanged();
        }
    };
    // Values that name something are picked by name (Lookups.h).
    auto pick = [&](const char* label, auto& value, const LookupSource& source) {
        ImGui::SetNextItemWidth(fieldWidth);
        if (lookupCombo(label, value, source)) {
            noteEdit();
            contentChanged();
        }
    };
    auto classField = [&](const char* label, int32_t& classId) { pick(label, classId, lookup::entityClass(ctx_)); };
    auto realField = [&](const char* label, double& value, float speed, float hi) {    // the npc_squad_* tables hold doubles
        float v = float(value);
        ImGui::SetNextItemWidth(fieldWidth);
        if (ImGui::DragFloat(label, &v, speed, 0.0f, hi, "%.2f")) {
            noteEdit();
            value = v;
            contentChanged();
        }
    };
    auto area = [&](AreaShape& a, bool heightRange) {
        position("Centre", a.position);
        int32_t shape = a.shape == 2 ? 1 : 0;
        choice("Shape", shape, {"circle", "box"});
        a.shape = shape == 1 ? 2 : 1;
        if (a.shape == 2) {
            number("Half width (x)", a.halfX, 0.1f, 0.0f, 5000.0f);
            number("Half depth (z)", a.halfZ, 0.1f, 0.0f, 5000.0f);
        } else {
            number("Radius", a.radius, 0.1f, 0.0f, 5000.0f);
        }
        if (heightRange) {
            number("Lowest y", a.minY, 1.0f, -5000.0f, 5000.0f);
            number("Highest y", a.maxY, 1.0f, -5000.0f, 5000.0f);
        }
    };

    switch (selection_.kind) {
        case SelectionKind::SpawnPool: {
            if (i >= serverContent_.spawnPools.size()) break;
            SpawnPool& p = serverContent_.spawnPools[i];
            ImGui::TextDisabled("id %lld", static_cast<long long>(p.id));
            drawControlPointMembership({1, 2, 7}, p.id);
            position("Position", p.position);
            angle("Facing", p.rotation);
            number("Radius (m)", p.radius, 0.1f, 0.0f, 500.0f);
            {
                // spawnpool.respown_time is in TENTHS of a second (SpawnPoolManager: RespawnTime * 100 ms; 900 = 1.5 min).
                float seconds = p.respawnTime / 10.0f;
                ImGui::SetNextItemWidth(fieldWidth);
                if (ImGui::InputFloat("Respawn (s)", &seconds, 1.0f, 10.0f, "%.1f")) {
                    noteEdit();
                    p.respawnTime = int32_t(std::lround(std::max(0.0f, seconds) * 10.0f));
                    contentChanged();
                }
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Stored in tenths of a second: %d", p.respawnTime);
            }
            choice("Mode", p.mode, {"automatic", "control point", "scripted"});
            choice("Arrival", p.animType, {"none", "hostile dropship", "friendly dropship", "from orbit"});
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("From orbit: each creature is set down in the pool and plays its class's birth there (a Stalker falls in and unfolds).\n"
                                  "A class without a birth just appears. Needs a Rasa.NET of December 2026 or later.");
            ImGui::SeparatorText("Creatures (min / max count)");
            for (int k = 0; k < 6; ++k) {
                SpawnSlot& slot = spawnSlot(p, k);
                ImGui::PushID(k);
                int32_t creature = slot.creatureId;
                ImGui::SetNextItemWidth(fieldWidth * 1.4f);
                char label[16];
                std::snprintf(label, sizeof label, "##slot%d", k + 1);
                if (creatureCombo(label, creature, k > 0)) {
                    noteEdit();
                    slot.creatureId = creature;
                    contentChanged();
                }
                ImGui::SameLine();
                int counts[2] = {slot.minCount, slot.maxCount};
                ImGui::SetNextItemWidth(ImGui::GetFontSize() * 6);
                if (ImGui::InputInt2("##counts", counts)) {
                    noteEdit();
                    slot.minCount = counts[0];
                    slot.maxCount = counts[1];
                    contentChanged();
                }
                ImGui::PopID();
            }
            ImGui::SeparatorText("Arrival points");
            int arrivals = 0;
            for (size_t k = 0; k < serverContent_.arrivals.size(); ++k) {
                if (serverContent_.arrivals[k].poolId != p.id || p.id <= 0) continue;
                ++arrivals;
                ImGui::PushID(int(1000 + k));
                const std::string label = serverObjectLabel(Selection{SelectionKind::Arrival, k});
                if (ImGui::Selectable(label.c_str(), false)) selection_ = Selection{SelectionKind::Arrival, k};
                ImGui::PopID();
            }
            if (!arrivals) ImGui::TextDisabled("none: the creatures appear in the pool (or by its dropship setting)");
            if (p.id <= 0) ImGui::TextDisabled("Save the pool before adding arrival points.");
            else if (ImGui::SmallButton("Add arrival point")) addServerObject(SelectionKind::Arrival, ObjectKind::Footlocker);
            // Patrol and pose (Rasa.NET upstream spawnpool_patrol / spawnpool_pose; absent on older worlds).
            const bool patrolTable = database_ && database_->hasTable("spawnpool_patrol");
            const bool poseTable = database_ && database_->hasTable("spawnpool_pose");
            int steps = 0;
            if (patrolTable) {
                ImGui::SeparatorText("Patrol");
                for (size_t k = 0; k < serverContent_.patrolSteps.size(); ++k) {
                    if (serverContent_.patrolSteps[k].poolId != p.id || p.id <= 0) continue;
                    ++steps;
                    ImGui::PushID(int(2000 + k));
                    const std::string label = serverObjectLabel(Selection{SelectionKind::PatrolStep, k});
                    if (ImGui::Selectable(label.c_str(), false)) selection_ = Selection{SelectionKind::PatrolStep, k};
                    ImGui::PopID();
                }
                if (!steps) ImGui::TextDisabled("none: the creatures keep to the pool");
                else ImGui::TextDisabled("Walked in step order, then back to the first; one creature to a beat, and it needs a walk speed.");
                if (p.id <= 0) ImGui::TextDisabled("Save the pool before adding patrol steps.");
                else if (ImGui::SmallButton("Add patrol step")) addServerObject(SelectionKind::PatrolStep, ObjectKind::Footlocker);
            }
            if (poseTable) {
                ImGui::SeparatorText("Pose");
                PoolPose* pose = nullptr;
                for (PoolPose& candidate : serverContent_.poses)
                    if (candidate.poolId == p.id) pose = &candidate;
                if (p.id <= 0) {
                    ImGui::TextDisabled("Save the pool before giving it a pose.");
                } else {
                    // Index 0 = no row; 1..10 = pose 0..9 (0 "none" is a valid stored value, kept if present).
                    int current = pose ? pose->pose + 1 : 0;
                    std::string items = "(no row)";
                    items += '\0';
                    for (int v = 0; v <= 9; ++v) items += std::to_string(v) + " " + npcPoseName(v) + '\0';
                    ImGui::SetNextItemWidth(fieldWidth);
                    if (ImGui::Combo("Pose", &current, items.c_str())) {
                        noteEdit();
                        if (current == 0) {
                            serverContent_.poses.erase(std::remove_if(serverContent_.poses.begin(), serverContent_.poses.end(),
                                                                      [&](const PoolPose& c) { return c.poolId == p.id; }),
                                                       serverContent_.poses.end());
                        } else if (pose) {
                            pose->pose = current - 1;
                        } else {
                            serverContent_.poses.push_back(PoolPose{p.id, current - 1});
                        }
                        contentChanged();
                    }
                    ImGui::TextDisabled("5-9 are the client's ambient animations, humans only (8 and 9: female skeleton only).");
                    if (steps && current > 0) ImGui::TextColored(ImVec4(1, 0.6f, 0.3f, 1), "A pool with a patrol has no pose (Rasa.NET NpcPoses).");
                }
            }
            if (database_ && database_->hasTable("spawnpool_draw")) {
                // spawnpool_draw (Rasa.NET SpawnPoolManager.DrawCreatures): a set number at a time, each drawn from the slots.
                ImGui::SeparatorText("Draw (spawnpool_draw)");
                PoolDraw* draw = nullptr;
                for (PoolDraw& candidate : serverContent_.draws)
                    if (candidate.poolId == p.id) draw = &candidate;
                if (p.id <= 0) {
                    ImGui::TextDisabled("Save the pool before giving it a draw.");
                } else {
                    bool on = draw != nullptr;
                    if (ImGui::Checkbox("Sends a set number, drawn from the slots", &on)) {
                        noteEdit();
                        if (on) serverContent_.draws.push_back(PoolDraw{p.id, 3});
                        else
                            serverContent_.draws.erase(std::remove_if(serverContent_.draws.begin(), serverContent_.draws.end(),
                                                                      [&](const PoolDraw& c) { return c.poolId == p.id; }),
                                                       serverContent_.draws.end());
                        contentChanged();
                        draw = nullptr;
                        for (PoolDraw& candidate : serverContent_.draws)
                            if (candidate.poolId == p.id) draw = &candidate;
                    }
                    if (!draw) {
                        ImGui::TextDisabled("No row: each slot sends its own min..max count.");
                    } else {
                        int count = draw->count;
                        ImGui::SetNextItemWidth(fieldWidth);
                        if (ImGui::InputInt("Creatures at a time", &count)) {
                            noteEdit();
                            draw->count = std::clamp(count, 1, 255);   // a byte; 0 would mean no draw
                            contentChanged();
                        }
                        if (draw->count > 64) ImGui::TextColored(ImVec4(1, 0.6f, 0.3f, 1), "The server makes at most 64 at a time.");
                        // Each slot's chance: its max count over all slots' (slots without a creature, a max count or a creature row are not drawn).
                        int64_t total = 0;
                        for (int sIndex = 0; sIndex < 6; ++sIndex) {
                            const SpawnSlot& slot = spawnSlot(p, sIndex);
                            if (slot.creatureId != 0 && slot.maxCount > 0 && database_->creature(slot.creatureId)) total += slot.maxCount;
                        }
                        if (total == 0) ImGui::TextColored(ImVec4(1, 0.6f, 0.3f, 1), "No slot can be drawn: the pool sends nothing.");
                        for (int sIndex = 0; sIndex < 6 && total > 0; ++sIndex) {
                            const SpawnSlot& slot = spawnSlot(p, sIndex);
                            if (slot.creatureId == 0) continue;
                            const bool drawn = slot.maxCount > 0 && database_->creature(slot.creatureId);
                            if (drawn)
                                ImGui::BulletText("Slot %d: %s - %.0f %%", sIndex + 1, (database_->creature(slot.creatureId) ? database_->creature(slot.creatureId)->comment : std::to_string(slot.creatureId)).c_str(),
                                                  100.0 * slot.maxCount / double(total));
                            else
                                ImGui::BulletText("Slot %d: %s - not drawn (%s)", sIndex + 1, (database_->creature(slot.creatureId) ? database_->creature(slot.creatureId)->comment : std::to_string(slot.creatureId)).c_str(),
                                                  slot.maxCount > 0 ? "no creature row" : "max count 0");
                        }
                        ImGui::TextDisabled("Min counts are not used; the viewport shows the expected mix.");
                    }
                }
            }
            break;
        }
        case SelectionKind::SquadType: {
            // npc_squad_type + npc_squad_member (Rasa.NET NpcSquads): database-wide, shared by every map's spawns.
            if (i >= serverContent_.squadTypes.size()) break;
            SquadType& t = serverContent_.squadTypes[i];
            ImGui::TextDisabled("id %lld - shared by every map", static_cast<long long>(t.id));
            text("Name", t.name);
            if (t.name.size() > 64) ImGui::TextColored(ImVec4(1, 0.6f, 0.3f, 1), "Longer than the column's 64 characters.");
            choice("Formation", t.formation, {"wedge", "column", "line abreast"});
            realField("Spacing (m)", t.spacing, 0.1f, 50.0f);
            if (t.spacing <= 0) ImGui::TextDisabled("0: the server's default, 3 m.");
            realField("Engage range (m)", t.engageRange, 0.5f, 500.0f);
            if (t.engageRange <= 0) ImGui::TextDisabled("0: each creature's own aggro range.");
            // tether / leader_bystander: development ac4ad95f (NpcSquadTypeEntry); not saved on an older World.
            if (database_ && database_->hasColumn("npc_squad_type", "tether")) {
                realField("Tether (m)", t.tether, 0.5f, 500.0f);
                ImGui::TextDisabled(t.tether <= 0 ? "0: no tether - each member is leashed from its own place, as any creature."
                                                  : "In a fight a member goes no further than this from its leader.");
            }
            if (database_ && database_->hasColumn("npc_squad_type", "leader_bystander")) {
                flag("Leader is a bystander", t.leaderBystander);
                ImGui::SetItemTooltip("The leader takes up no fight - not the squad's, not one a hit would start - and stands while the members\n"
                                      "fight by him (an escort's VIP). When he falls the next leader fights as any.");
            }
            ImGui::SeparatorText("Members (min / max count)");
            ImGui::TextDisabled("Taken in slot order; the first line's first creature leads. Each line's count is drawn from min..max.");
            int total = 0;
            size_t removeAt = SIZE_MAX;
            for (size_t k = 0; k < t.members.size(); ++k) {
                SquadMember& m = t.members[k];
                ImGui::PushID(int(k));
                ImGui::Text("%d", m.slot);
                ImGui::SameLine();
                int32_t creature = m.creatureId;
                ImGui::SetNextItemWidth(fieldWidth * 1.4f);
                if (creatureCombo("##creature", creature, false)) {
                    noteEdit();
                    m.creatureId = creature;
                    contentChanged();
                }
                ImGui::SameLine();
                int counts[2] = {m.minCount, m.maxCount};
                ImGui::SetNextItemWidth(ImGui::GetFontSize() * 6);
                if (ImGui::InputInt2("##counts", counts)) {
                    noteEdit();
                    m.minCount = std::clamp(counts[0], 0, 255);     // bytes
                    m.maxCount = std::clamp(counts[1], 0, 255);
                    contentChanged();
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("x")) removeAt = k;
                if (m.maxCount < m.minCount) ImGui::TextDisabled("    max below min: the server sends min");
                if (!database_->creature(m.creatureId)) ImGui::TextColored(ImVec4(1, 0.6f, 0.3f, 1), "    no such creature: left out by the server");
                total += std::max(m.minCount, m.maxCount);
                ImGui::PopID();
            }
            if (removeAt != SIZE_MAX) {
                beginEdit();
                t.members.erase(t.members.begin() + std::ptrdiff_t(removeAt));
                contentChanged();
            }
            if (t.members.size() < 255 && ImGui::SmallButton("Add a member line")) {
                beginEdit();
                int32_t slot = 0;
                for (const SquadMember& m : t.members) slot = std::max(slot, m.slot);
                const int32_t creature = t.members.empty() ? (database_->creatureList().empty() ? 0 : database_->creatureList().front().id)
                                                           : t.members.back().creatureId;
                t.members.push_back(SquadMember{slot + 1, creature, 1, 1});
                contentChanged();
            }
            if (t.members.empty()) ImGui::TextColored(ImVec4(1, 0.6f, 0.3f, 1), "No members: its spawns send nothing.");
            if (total > 12) ImGui::TextColored(ImVec4(1, 0.6f, 0.3f, 1), "Up to %d members: the server sends at most 12, in slot order.", total);
            int here = 0;
            for (const SquadSpawn& p : serverContent_.squadSpawns) if (p.typeId == t.id) ++here;
            ImGui::TextDisabled("Sent by %d spawn(s) on this map%s.", here,
                                database_->squadSpawnsElsewhere(t.id, serverContent_.mapContextId) ? " and spawns on other maps" : "");
            break;
        }
        case SelectionKind::SquadPath: {
            if (i >= serverContent_.squadPaths.size()) break;
            SquadPath& path = serverContent_.squadPaths[i];
            ImGui::TextDisabled("id %lld", static_cast<long long>(path.id));
            text("Name", path.name);
            if (path.name.size() > 64) ImGui::TextColored(ImVec4(1, 0.6f, 0.3f, 1), "Longer than the column's 64 characters.");
            choice("At the end", path.mode, {"back to the first point, round again", "back the way it came", "stop there and hold"});
            ImGui::SeparatorText("Points");
            int points = 0;
            for (size_t k = 0; k < serverContent_.squadPoints.size(); ++k) {
                if (serverContent_.squadPoints[k].pathId != path.id) continue;
                ++points;
                ImGui::PushID(int(k));
                if (ImGui::Selectable(serverObjectLabel(Selection{SelectionKind::SquadPoint, k}).c_str(), false))
                    selection_ = Selection{SelectionKind::SquadPoint, k};
                ImGui::PopID();
            }
            if (!points) ImGui::TextColored(ImVec4(1, 0.6f, 0.3f, 1), "No points: a squad on it holds its spawn.");
            ImGui::TextDisabled("The leader walks the navmesh from point to point, the others in formation about him.");
            if (ImGui::SmallButton("Add a point (centre of the view)")) addServerObject(SelectionKind::SquadPoint, ObjectKind::Footlocker);
            for (size_t k = 0; k < serverContent_.squadSpawns.size(); ++k)
                if (serverContent_.squadSpawns[k].pathId == path.id) {
                    ImGui::PushID(int(10000 + k));
                    if (ImGui::Selectable(("Walked by " + serverObjectLabel(Selection{SelectionKind::SquadSpawn, k})).c_str(), false))
                        selection_ = Selection{SelectionKind::SquadSpawn, k};
                    ImGui::PopID();
                }
            break;
        }
        case SelectionKind::SquadPoint: {
            if (i >= serverContent_.squadPoints.size()) break;
            SquadPathPoint& q = serverContent_.squadPoints[i];
            ImGui::TextDisabled("squad path %lld, point %d", static_cast<long long>(q.pathId), q.step);
            position("Position", q.position);
            integer("Pause (ms)", q.pauseMs);
            if (q.pauseMs < 0) q.pauseMs = 0;
            if (database_->hasColumn("npc_squad_path_point", "run")) flag("Runs the leg to it", q.run);
            if (database_->hasColumn("npc_squad_path_point", "engage_range")) {
                realField("Engage range (m)", q.engageRange, 0.5f, 500.0f);
                if (q.engageRange <= 0) ImGui::TextDisabled("0: the squad type's range.");
            }
            const int64_t path = q.pathId;
            const int32_t number_ = q.step;
            const bool hasEarlier = i > 0 && serverContent_.squadPoints[i - 1].pathId == path;
            const bool hasLater = i + 1 < serverContent_.squadPoints.size() && serverContent_.squadPoints[i + 1].pathId == path;
            ImGui::BeginDisabled(!hasEarlier);
            const bool earlier = ImGui::SmallButton("Earlier");
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::BeginDisabled(!hasLater);
            const bool later = ImGui::SmallButton("Later");
            ImGui::EndDisabled();
            if (earlier || later) {
                beginEdit();
                SquadPathPoint& other = serverContent_.squadPoints[earlier ? i - 1 : i + 1];
                const int32_t otherNumber = other.step;
                other.step = number_;
                serverContent_.squadPoints[i].step = otherNumber;
                sortSquadPoints(path, otherNumber);
                contentChanged();
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("Add point after")) addServerObject(SelectionKind::SquadPoint, ObjectKind::Footlocker);
            ImGui::SameLine();
            if (ImGui::SmallButton("Path")) {
                for (size_t k = 0; k < serverContent_.squadPaths.size(); ++k)
                    if (serverContent_.squadPaths[k].id == path) selection_ = Selection{SelectionKind::SquadPath, k};
            }
            break;
        }
        case SelectionKind::SquadSpawn: {
            if (i >= serverContent_.squadSpawns.size()) break;
            SquadSpawn& p = serverContent_.squadSpawns[i];
            ImGui::TextDisabled("id %lld", static_cast<long long>(p.id));
            position("Position", p.position);
            angle("Facing", p.rotation);
            {
                std::string preview = "type " + std::to_string(p.typeId) + " (none such)";
                for (const SquadType& t : serverContent_.squadTypes)
                    if (t.id == p.typeId) preview = t.name + " (" + std::to_string(t.id) + ")";
                ImGui::SetNextItemWidth(fieldWidth);
                if (ImGui::BeginCombo("Squad type", preview.c_str(), ImGuiComboFlags_HeightLarge)) {
                    for (size_t k = 0; k < serverContent_.squadTypes.size(); ++k) {
                        const SquadType& t = serverContent_.squadTypes[k];
                        if (ImGui::Selectable(serverObjectLabel(Selection{SelectionKind::SquadType, k}).c_str(), t.id == p.typeId)) {
                            noteEdit();
                            p.typeId = t.id;
                            contentChanged();
                        }
                    }
                    ImGui::EndCombo();
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("Edit type"))
                    for (size_t k = 0; k < serverContent_.squadTypes.size(); ++k)
                        if (serverContent_.squadTypes[k].id == p.typeId) selection_ = Selection{SelectionKind::SquadType, k};
            }
            {
                std::string preview = p.pathId == 0 ? "(none: holds the spot)" : "path " + std::to_string(p.pathId) + " (not on this map)";
                for (const SquadPath& path : serverContent_.squadPaths)
                    if (path.id == p.pathId && p.pathId != 0) preview = path.name + " (" + std::to_string(path.id) + ")";
                ImGui::SetNextItemWidth(fieldWidth);
                if (ImGui::BeginCombo("Path", preview.c_str(), ImGuiComboFlags_HeightLarge)) {
                    if (ImGui::Selectable("(none: holds the spot)", p.pathId == 0)) {
                        noteEdit();
                        p.pathId = 0;
                        contentChanged();
                    }
                    for (size_t k = 0; k < serverContent_.squadPaths.size(); ++k) {
                        const SquadPath& path = serverContent_.squadPaths[k];
                        if (ImGui::Selectable(serverObjectLabel(Selection{SelectionKind::SquadPath, k}).c_str(), path.id == p.pathId)) {
                            noteEdit();
                            p.pathId = path.id;
                            contentChanged();
                        }
                    }
                    ImGui::EndCombo();
                }
            }
            integer("Respawn (s)", p.respawnSeconds);
            if (p.respawnSeconds < 0) p.respawnSeconds = 0;
            if (p.respawnSeconds < 10) ImGui::TextDisabled("The server waits at least 10 s after the last of the squad falls.");
            if (database_->hasColumn("npc_squad_spawn", "arrival")) choice("Arrival", p.arrival, {"there at once", "teleports in, one after another"});
            flag("Enabled", p.enabled);
            text("Comment", p.comment);
            if (p.comment.size() > 64) ImGui::TextColored(ImVec4(1, 0.6f, 0.3f, 1), "Longer than the column's 64 characters.");
            ImGui::TextDisabled("The viewport shows each member line's max count in formation (12 at most); the server draws the counts "
                                "and stands them on the navmesh.");
            break;
        }
        case SelectionKind::PatrolStep: {
            if (i >= serverContent_.patrolSteps.size()) break;
            PatrolStep& s = serverContent_.patrolSteps[i];
            ImGui::TextDisabled("spawn pool %lld, step %d", static_cast<long long>(s.poolId), s.step);
            position("Position", s.position);
            ImGui::TextDisabled("A floor height: the creature walks straight between steps, heights and all (not on the navmesh).");
            flag("Turns to a facing", s.hasFacing);
            if (s.hasFacing) angle("Facing", s.facing);
            integer("Pause (ms)", s.pauseMs);
            if (s.pauseMs < 0) s.pauseMs = 0;
            // Order: swap step numbers with the neighbour in the same pool.
            const int64_t pool = s.poolId;
            const int32_t number = s.step;
            const bool hasEarlier = i > 0 && serverContent_.patrolSteps[i - 1].poolId == pool;
            const bool hasLater = i + 1 < serverContent_.patrolSteps.size() && serverContent_.patrolSteps[i + 1].poolId == pool;
            ImGui::BeginDisabled(!hasEarlier);
            const bool earlier = ImGui::SmallButton("Earlier");
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::BeginDisabled(!hasLater);
            const bool later = ImGui::SmallButton("Later");
            ImGui::EndDisabled();
            if (earlier || later) {
                beginEdit();
                PatrolStep& other = serverContent_.patrolSteps[earlier ? i - 1 : i + 1];
                const int32_t otherNumber = other.step;
                other.step = number;
                serverContent_.patrolSteps[i].step = otherNumber;
                sortPatrolSteps(pool, otherNumber);
                contentChanged();
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("Add step after")) addServerObject(SelectionKind::PatrolStep, ObjectKind::Footlocker);
            ImGui::SameLine();
            if (ImGui::SmallButton("Spawn pool")) {
                for (size_t k = 0; k < serverContent_.spawnPools.size(); ++k)
                    if (serverContent_.spawnPools[k].id == pool) selection_ = Selection{SelectionKind::SpawnPool, k};
            }
            break;
        }
        case SelectionKind::Arrival: {
            if (i >= serverContent_.arrivals.size()) break;
            SpawnArrival& a = serverContent_.arrivals[i];
            ImGui::TextDisabled("id %lld", static_cast<long long>(a.id));
            position("Position", a.position);
            angle("Facing", a.rotation);
            int32_t kindIndex = a.kind == 2 ? 1 : 0;
            choice("Kind", kindIndex, {"dropship pad (1)", "Bane teleporter (2)"});
            a.kind = kindIndex == 1 ? 2 : 1;
            // The pool: any saved pool on this map.
            char poolPreview[64];
            std::snprintf(poolPreview, sizeof poolPreview, "spawn %lld", static_cast<long long>(a.poolId));
            ImGui::SetNextItemWidth(fieldWidth);
            if (ImGui::BeginCombo("Spawn pool", poolPreview, ImGuiComboFlags_HeightLarge)) {
                for (size_t k = 0; k < serverContent_.spawnPools.size(); ++k) {
                    const SpawnPool& pool = serverContent_.spawnPools[k];
                    if (pool.id <= 0) continue;
                    const std::string label = serverObjectLabel(Selection{SelectionKind::SpawnPool, k});
                    if (ImGui::Selectable(label.c_str(), pool.id == a.poolId)) {
                        noteEdit();
                        a.poolId = pool.id;
                        contentChanged();
                    }
                }
                ImGui::EndCombo();
            }
            if (a.kind == 2) {
                // The map's own entities (the Bane teleporter is one of them), by class name.
                LookupSource entities;
                entities.name = [this](int64_t id) -> std::string {
                    if (!ctx_.map) return "";
                    for (const tr::MapEntity& e : ctx_.map->map.entities)
                        if (int64_t(e.entityId) == id) return ctx_.classInfo(int32_t(e.classId)).name;
                    return "";
                };
                entities.fill = [this](LookupList& out) {
                    if (!ctx_.map) return;
                    for (const tr::MapEntity& e : ctx_.map->map.entities)
                        out.push_back(LookupChoice{int64_t(e.entityId), ctx_.classInfo(int32_t(e.classId)).name});
                };
                pick("Teleporter entity", a.entityId, entities);
                ImGui::TextDisabled("The map's own entity id of the Bane teleporter switched on for the arrival.");
            }
            text("Comment", a.comment);
            break;
        }
        case SelectionKind::Teleporter: {
            if (i >= serverContent_.teleporters.size()) break;
            Teleporter& t = serverContent_.teleporters[i];
            ImGui::TextDisabled("id %lld", static_cast<long long>(t.id));
            drawControlPointMembership({3, 4}, t.id);
            position("Position", t.position);
            angle("Facing", t.rotation);
            classField("Class", t.classId);
            pick("Type", t.type, lookup::values(lookup::kWaypointTypes));
            text("Description", t.description);
            drawMarkerBinding(1, t.id, t.position, {2, 3, 19});
            if (database_ && database_->hasTable("local_teleporter_link")) drawLocalTeleporterLink(t);
            break;
        }
        case SelectionKind::Object: {
            if (i >= serverContent_.objects.size()) break;
            PlacedObject& o = serverContent_.objects[i];
            ImGui::TextDisabled("%s, id %lld", objectKindName(o.kind), static_cast<long long>(o.id));
            if (o.kind == ObjectKind::Footlocker) drawControlPointMembership({6}, o.id);
            if (o.kind == ObjectKind::WorldDestructible) drawControlPointMembership({8}, o.id);
            if (o.kind == ObjectKind::Kraftwerk) drawMarkerBinding(2, o.id, o.position, {4});
            position("Position", o.position);
            if (o.kind != ObjectKind::Logos) angle("Facing", o.rotation);
            if (o.kind == ObjectKind::Emitter) ImGui::TextDisabled("Class %d FXPackageEmitter (fixed: an invisible proxy that plays the package)", kEmitterClassId);
            else if (o.kind == ObjectKind::WorldContainer) drawContainerClass(o);
            else classField("Class", o.classId);
            text(o.kind == ObjectKind::Logos || o.kind == ObjectKind::ControlPoint ? "Name" : "Comment", o.name);
            // Number columns of the Rasa.NET upstream tables (0 = the kind's / class's default).
            auto whole = [&](const char* label, int64_t& value) {
                long long v = value;
                ImGui::SetNextItemWidth(fieldWidth);
                if (ImGui::InputScalar(label, ImGuiDataType_S64, &v)) {
                    noteEdit();
                    value = std::max<long long>(v, 0);
                    contentChanged();
                }
            };
            if (o.kind == ObjectKind::AmbientNpc)
                ImGui::TextDisabled("A class with the STATELESSSWITCH augmentation (UsableStatelessNPC*): its own looping animations, nothing to use.");
            if (o.kind == ObjectKind::ControlPoint && controlPointsEditable()) drawControlPointFields(o);
            if (o.kind == ObjectKind::ControlPoint && database_ && database_->hasTable("control_point_link")) {
                drawGarrisonSelector(o);
                drawControlPointLinks(o);
            }
            if (o.kind == ObjectKind::Emitter) {
                // Rasa.NET EmitterManager: the client attaches the package while the emitter is on (fxpackageemitter.py TurnOn:
                // body.AttachFXPackage); a package the client's string table lacks is left out at start-up.
                ImGui::SeparatorText("FX emitter");
                if (fxPackageCombo("Package", o.emitter.packageId)) contentChanged();
                bool on = o.emitter.isOn;
                if (ImGui::Checkbox("Plays from map load", &on)) {
                    noteEdit();
                    o.emitter.isOn = on;
                    contentChanged();
                }
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Off: placed but silent until something turns it on (.emitter commands, scripts).");
                if (o.name.size() > 96) ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "The comment is longer than its column (varchar 96).");
                // What the package holds (special-FX events the editor draws: accessories, particle systems, lights).
                std::string package;
                if (ctx_.gameData) {
                    try { package = ctx_.gameData->stringById(int32_t(o.emitter.packageId)); } catch (const std::exception&) {}
                }
                if (o.emitter.packageId == 0) ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.4f, 1.0f), "Choose a package (the server leaves out an emitter without one).");
                else if (package.empty() || package.size() < 4 || package.compare(package.size() - 4, 4, ".pkg") != 0)
                    ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.4f, 1.0f), "String %lld is not an FX package: the server leaves this emitter out.",
                                       static_cast<long long>(o.emitter.packageId));
                else if (ctx_.assets) {
                    try {
                        const tr::SfxPackage p = tr::readSfxPackage(ctx_.assets->read(package));
                        ImGui::TextDisabled("%s: %zu accessories, %zu particle systems, %zu lights", package.c_str(), p.accessories.size(), p.particles.size(),
                                            p.lights.size());
                    } catch (const std::exception& e) {
                        ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "%s: %s", package.c_str(), e.what());
                    }
                }
            }
            if (o.kind == ObjectKind::WorldUsable) {
                ImGui::SeparatorText("Usable (0 = the kind's default)");
                UsableSettings& u = o.usable;
                pick("Start state", u.state, lookup::constants(ctx_, "generated.client.usabledata", "(the kind's default)"));
                bool usable = u.usable != 0;
                if (ImGui::Checkbox("Usable by players", &usable)) {
                    noteEdit();
                    u.usable = usable ? 1 : 0;
                    contentChanged();
                }
                pick("Dispensed item", u.itemTemplateId, lookup::itemTemplate(ctx_, *database_, "(none)"));
                pick("Accepted / bomb item class", u.itemClassId, lookup::entityClass(ctx_, "(none)"));
                whole("Item count", u.itemCount);
                whole("Reset (s)", u.resetSeconds);
                whole("Interval min (s) / bomb fuse", u.intervalMinSeconds);
                whole("Interval max (s)", u.intervalMaxSeconds);
                whole("Damage min", u.damageMin);
                whole("Damage max", u.damageMax);
                number("Blast radius (m)", u.radius, 0.1f, 0.0f, 500.0f);
                int arg = int(u.actionArg);
                ImGui::SetNextItemWidth(fieldWidth);
                if (ImGui::Combo("Blast (OBJ_DAMAGE arg)", &arg, "0 default\0" "1 small explosion\0" "2 large explosion\0" "3 lightning\0" "4 mine\0"
                                                                   "5 bomb\0" "6 geyser\0" "7 hornito\0")) {
                    noteEdit();
                    u.actionArg = arg;
                    contentChanged();
                }
            }
            if (o.kind == ObjectKind::WorldContainer) drawContainer(o);
            if (o.kind == ObjectKind::WorldDestructible) {
                ImGui::SeparatorText("Destructible (0 = the class's default)");
                DestructibleSettings& d = o.destructible;
                whole("Hit points", d.hitPoints);
                pick("Spawned creature", d.creatureId, lookup::creature(ctx_, *database_, "(the class's default)"));
                whole("Creatures at a time", d.creatureCount);
                int side = int(d.side);
                ImGui::SetNextItemWidth(fieldWidth);
                if (ImGui::Combo("Force field side", &side, "0 class default (Bane's)\0" "1 AFS: lets players through\0" "2 Bane: stops players\0")) {
                    noteEdit();
                    d.side = side;
                    contentChanged();
                }
                // sealed: development ac4ad95f (WorldDestructibleEntry.Sealed); not saved on an older World.
                if (database_ && database_->hasColumn("world_destructible", "sealed")) {
                    flag("Sealed (players cannot shoot it down)", d.sealed);
                    ImGui::SetItemTooltip("A force field players cannot shoot down, in every copy of the map. A mission's TakeDownField action\n"
                                          "takes it down for good in one copy - only a squad's instance of the map; elsewhere it stands for good.\n"
                                          "Nothing for a row that is no force field.");
                }
            }
            break;
        }
        case SelectionKind::WormholeLock: {
            if (i >= serverContent_.wormholeLocks.size()) break;
            WormholeLock& w = serverContent_.wormholeLocks[i];
            ImGui::TextDisabled("id %lld - every lock that matches a trip must be met (Rasa.NET Wormholes)", static_cast<long long>(w.id));
            // Teleporters of every map (wormholes are type 3), by description and map.
            LookupSource wormholes;
            wormholes.none = "(any wormhole)";
            wormholes.name = [this](int64_t id) {
                for (const LookupChoice& c : allTeleporters())
                    if (c.id == id) return c.label;
                return std::string();
            };
            wormholes.fill = [this](LookupList& out) { out = allTeleporters(); };
            pick("From teleporter", w.fromTeleporterId, wormholes);
            pick("To teleporter", w.toTeleporterId, wormholes);
            int kindIndex = w.kind == 2 ? 1 : 0;
            ImGui::SetNextItemWidth(fieldWidth);
            if (ImGui::Combo("Kind", &kindIndex, "1 mission accepted\0" "2 required level (not enforced yet)\0")) {
                noteEdit();
                w.kind = kindIndex == 1 ? 2 : 1;
                contentChanged();
            }
            if (w.kind == 1 && missions_.loaded()) {
                pick("Mission", w.value, missions_.missionSource(ctx_));
            } else {
                long long v = w.value;
                ImGui::SetNextItemWidth(fieldWidth);
                if (ImGui::InputScalar(w.kind == 2 ? "Level" : "Mission id", ImGuiDataType_S64, &v)) {
                    noteEdit();
                    w.value = std::max<long long>(v, 0);
                    contentChanged();
                }
            }
            flag("Has a comment", w.hasComment);
            if (w.hasComment) text("Comment", w.comment);
            break;
        }
        case SelectionKind::MapLink: {
            if (i >= serverContent_.mapLinks.size()) break;
            MapLink& l = serverContent_.mapLinks[i];
            ImGui::TextDisabled("id %lld", static_cast<long long>(l.id));
            position("Position", l.position);
            number("Radius (m)", l.radius, 0.1f, 0.0f, 500.0f);
            flag("Enabled", l.enabled);
            {
                static const lookup::EnumValues kinds = {{0, "border (zones / hub maps)"}, {1, "instance (either end an instance map)"}};
                pick("Kind", l.kind, lookup::values(kinds));      // Rasa.NET MapLinkEntry.KindBorder / KindInstance
            }
            ImGui::SeparatorText("Destination");
            std::string destination = std::to_string(l.destinationMapContextId);
            for (const MapInfo& m : database_->maps()) if (m.mapContextId == l.destinationMapContextId) destination = m.name;
            ImGui::SetNextItemWidth(fieldWidth);
            if (ImGui::BeginCombo("Map", destination.c_str(), ImGuiComboFlags_HeightLarge)) {
                for (const MapInfo& m : database_->maps()) {
                    if (ImGui::Selectable(m.name.c_str(), m.mapContextId == l.destinationMapContextId)) {
                        noteEdit();
                        l.destinationMapContextId = m.mapContextId;
                        contentChanged();
                    }
                }
                ImGui::EndCombo();
            }
            {
                float v[3] = {l.destinationPosition.x, l.destinationPosition.y, l.destinationPosition.z};
                ImGui::SetNextItemWidth(fieldWidth);
                if (ImGui::DragFloat3("Arrival position", v, 0.1f, 0, 0, "%.2f")) {
                    noteEdit();
                    l.destinationPosition = tr::Vec3{v[0], v[1], v[2]};
                    contentChanged();
                }
            }
            angle("Arrival facing", l.destinationRotation);
            text("Comment", l.comment);
            break;
        }
        case SelectionKind::Region: {
            if (i >= serverContent_.regions.size()) break;
            MapRegion& r = serverContent_.regions[i];
            ImGui::TextDisabled("id %lld", static_cast<long long>(r.id));
            integer("Region id", r.regionId);
            area(r.area, true);
            choice("Where", r.underground, {"anywhere", "underground only", "surface only"});
            ImGui::SetItemTooltip("map_region.underground: Rasa.NET counts the volume only for a player underground (on navmesh more than 2 m\n"
                                  "below the terrain - a cave or tunnel) or only on the surface. The editor tests the camera against the terrain.");
            flag("Enabled", r.enabled);
            text("Comment", r.comment);
            break;
        }
        case SelectionKind::MissionArea: {
            if (i >= serverContent_.missionAreas.size()) break;
            MissionArea& a = serverContent_.missionAreas[i];
            ImGui::TextDisabled("mission %d, revision %s, area %d", a.missionId, a.contentRevision.c_str(), a.areaId);
            area(a.area, false);
            text("Comment", a.comment);
            break;
        }
        default: break;
    }
    ImGui::Spacing();
    if (ImGui::Button("Show in overview")) overview_.requestFocus();
    ImGui::SameLine();
    if (ImGui::Button("Show in viewport")) viewport_.focusOn(ctx_, selection_);
    drawPointSection();                                // a linked object's control point, set apart below its own fields
}

// ------------------------------------------------------------------------------------------
// Missions
// ------------------------------------------------------------------------------------------
void ServerWorkspace::drawMissionPanel() {
    if (focusMissions_ > 0) {
        ImGui::SetNextWindowFocus();
        --focusMissions_;
    }
    if (!ImGui::Begin("Missions###Server.Missions")) { ImGui::End(); return; }
    if (!database_) ImGui::TextDisabled("Open a server database first.");
    else if (!missions_.loaded()) ImGui::TextDisabled("This database has no mission tables.");
    else {
        std::vector<int32_t> creatures;
        for (const SpawnPool& p : serverContent_.spawnPools)
            for (int k = 0; k < 6; ++k)
                if (spawnSlot(p, k).creatureId > 0) creatures.push_back(spawnSlot(p, k).creatureId);
        missions_.draw(ctx_, *database_, serverContent_.mapContextId, creatures, !database_->readOnly());
    }
    ImGui::End();
}

// ------------------------------------------------------------------------------------------
// Loot
// ------------------------------------------------------------------------------------------
// Crafting: item modules (module_class / module_effect / module_item), the classes that take them (modifiable_class) and the
// fabrication recipes (recipe / recipe_input). Database-wide, each with its own Save / Revert.
void ServerWorkspace::drawCraftingPanel() {
    // Docked with the Loot panel on its first appearance (layouts saved before this panel existed).
    if (const ImGuiWindow* loot = ImGui::FindWindowByName("Loot###Server.Loot"); loot && loot->DockId)
        ImGui::SetNextWindowDockID(loot->DockId, ImGuiCond_FirstUseEver);
    const bool focus = focusModules_ > 0;
    if (focus) {
        ImGui::SetNextWindowFocus();
        --focusModules_;
    }
    if (!ImGui::Begin("Crafting###Server.Crafting")) { ImGui::End(); return; }
    if (!database_) ImGui::TextDisabled("Open a server database first.");
    else if (ImGui::BeginTabBar("crafting")) {
        static const char* tabs[] = {"Modules", "Modifiable classes", "Recipes"};
        for (int k = 0; k < 3; ++k) {
            if (!ImGui::BeginTabItem(tabs[k], nullptr, focus && k == craftingTab_ ? ImGuiTabItemFlags_SetSelected : 0)) continue;
            if (k == 2) recipes_.draw(ctx_, *database_, !database_->readOnly());
            else modules_.draw(ctx_, *database_, !database_->readOnly(), k);
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    ImGui::End();
}

void ServerWorkspace::drawLootPanel() {
    if (!ImGui::Begin("Loot###Server.Loot")) { ImGui::End(); return; }
    if (!database_) ImGui::TextDisabled("Open a server database first.");
    else {
        std::set<int32_t> creatures;
        for (const SpawnPool& p : serverContent_.spawnPools)
            for (int k = 0; k < 6; ++k)
                if (spawnSlot(p, k).creatureId > 0 && spawnSlot(p, k).maxCount > 0) creatures.insert(spawnSlot(p, k).creatureId);
        loot_.draw(ctx_, *database_, serverContent_.mapContextId, std::vector<int32_t>(creatures.begin(), creatures.end()), !database_->readOnly(),
                   [this](const char* id, int32_t& creature) { return creatureCombo(id, creature, false); });
    }
    ImGui::End();
}

// ------------------------------------------------------------------------------------------
// Creatures
// ------------------------------------------------------------------------------------------
void ServerWorkspace::reloadCreatureDefinitions() {
    creatureDefs_ = database_ ? database_->creatureDefinitions() : std::vector<CreatureDefinition>{};
    creatureDefsSaved_ = creatureDefs_;
    classCries_ = database_ ? database_->classBattlecries() : std::map<int32_t, int32_t>{};
    classCriesSaved_ = classCries_;
    classFlags_ = database_ ? database_->classFlags() : std::map<int32_t, std::set<int32_t>>{};
    classFlagsSaved_ = classFlags_;
}

// creature_tint (Rasa.NET upstream CreatureTintEntry / Creature.TintAtSpawn, development f9130175): the creature row's own body tints,
// sent as BodyAttributes hue / hue2. The client (physicalentity.py Recv_BodyAttributes) puts them on the body with SetHue2 unless the
// class is in equipmentdata.equipableClass or its mesh is default.geo; SetHue2 gives every piece of the body HueColor = the hue (the
// second hue is set but no technique draws it - see CLAUDE.md "Body hues").
void ServerWorkspace::drawTint(CreatureDefinition& d) {
    ImGui::SeparatorText("Body tint (creature_tint)");
    const Creature& c = d.creature;
    int mode = !d.hasTint ? 0 : d.tintHasHue ? 2 : 1;
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 16);
    if (ImGui::Combo("##tintmode", &mode, "no row (server's choice)\0row: no tint (stock colours)\0row: its own colours\0")) {
        d.hasTint = mode != 0;
        d.tintHasHue = mode == 2;
        if (mode == 2 && d.tintHue == 0) d.tintHue = 0xFF808080u;
        if (mode != 2) d.tintHasHue2 = false;
    }
    // ABGR, red in the low byte (Rasa.NET Color.Hue, as creature_appearance.color).
    auto colourEdit = [](const char* label, uint32_t& value) {
        float colour[4] = {float(value & 0xFF) / 255.0f, float((value >> 8) & 0xFF) / 255.0f, float((value >> 16) & 0xFF) / 255.0f,
                           float((value >> 24) & 0xFF) / 255.0f};
        if (ImGui::ColorEdit4(label, colour, ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_AlphaBar)) {
            auto byte = [](float v) { return uint32_t(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); };
            value = byte(colour[0]) | (byte(colour[1]) << 8) | (byte(colour[2]) << 16) | (byte(colour[3]) << 24);
        }
        ImGui::SameLine();
        ImGui::TextDisabled("%08x", value);
    };
    if (mode == 0) {
        ImGui::TextDisabled(c.faction == 1 ? "Friendly: the server sends no tint (the model's stock colours)."
                                           : "Not friendly: the server picks two random colours each time it spawns.");
    } else if (mode == 1) {
        ImGui::TextDisabled("Sent as None: the model's stock colours.");
    } else {
        colourEdit("Hue##tint1", d.tintHue);
        ImGui::Checkbox("Own second hue##tint2on", &d.tintHasHue2);
        if (d.tintHasHue2) {
            ImGui::SameLine();
            colourEdit("##tint2", d.tintHue2);
        } else {
            ImGui::SameLine();
            ImGui::TextDisabled("hue2 = the hue again");
        }
        ImGui::TextDisabled("The client draws only the first hue (hue2 reaches no shader).");
    }
    // Where the client ignores the tint.
    if (d.hasTint && d.tintHasHue) {
        const ClassInfo& info = ctx_.classInfo(c.classId);
        bool equipable = false;
        if (ctx_.gameData) {
            try {
                if (const tr::py::Object* classes = ctx_.gameData->global("generated.client.equipmentdata", "equipableClass"))
                    equipable = tr::py::dictGet(classes, int64_t(c.classId)) != nullptr;
            } catch (const std::exception&) {}
        }
        const ImVec4 warning(1.0f, 0.6f, 0.4f, 1.0f);
        if (d.tintHue == 0xFF000000u) ImGui::TextColored(warning, "Opaque black (0, 0, 0, 255): the engine's SetHue2 ignores exactly this colour.");
        if (equipable) ImGui::TextColored(warning, "The class is an equipable item class: the client ignores the tint.");
        else if (info.known && tr::toLowerAscii(info.mesh) == "default.geo") ImGui::TextColored(warning, "The class's mesh is default.geo: the client ignores the tint.");
        else if (!d.appearance.empty())
            ImGui::TextColored(warning, "An avatar with appearance slots: the tint goes on every piece of the body, and whether it\n"
                                        "or the swap-set hues win is not traced. The viewport does not draw it on avatars.");
    }
}

// creature_class_flag: the selected creature's class flags (shared by every creature of the class).
void ServerWorkspace::drawClassFlags(const CreatureDefinition& d) {
    ImGui::SeparatorText("Class flags (creature_class_flag)");
    if (creatureFlagNames_.empty() && ctx_.gameData) {
        try { creatureFlagNames_ = ctx_.gameData->moduleConstants("generated.client.constant.creatureflag"); } catch (const std::exception&) {}
    }
    const auto nameOf = [&](int32_t flag) {
        for (const auto& [value, name] : creatureFlagNames_)
            if (value == flag) return name;
        return std::string("flag ") + std::to_string(flag) + " (not in the client's creatureflag)";
    };
    const int32_t classId = d.creature.classId;
    int sharing = 0;
    for (const CreatureDefinition& other : creatureDefs_) sharing += other.creature.classId == classId ? 1 : 0;
    ImGui::TextDisabled("Class %d %s - shared by %d creature(s); sent to the client in CreatureInfo.", classId, ctx_.classInfo(classId).name.c_str(), sharing);
    std::set<int32_t>& flags = classFlags_[classId];
    int32_t removed = -1;
    for (int32_t flag : flags) {
        ImGui::PushID(flag);
        if (ImGui::SmallButton("x")) removed = flag;
        ImGui::SameLine();
        ImGui::Text("%d %s", flag, nameOf(flag).c_str());
        ImGui::PopID();
    }
    if (removed >= 0) flags.erase(removed);
    if (flags.empty()) ImGui::TextDisabled("No flags.");
    // What the client reads (Rasa.NET Data/CreatureFlag.cs: harvest.py, healdisc.py).
    if (flags.count(5) && flags.count(11)) ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "BIOLOGICAL and MECHANICAL: neither Salvage nor Tissue Extraction works on it.");
    ImGui::SetNextItemWidth(320);
    if (ImGui::BeginCombo("##addflag", "add a flag...", ImGuiComboFlags_HeightLarge)) {
        for (const auto& [value, name] : creatureFlagNames_) {
            if (flags.count(value)) continue;
            const std::string label = std::to_string(value) + " " + name;
            if (ImGui::Selectable(label.c_str())) flags.insert(value);
        }
        ImGui::EndCombo();
    }
    ImGui::SetItemTooltip("BIOLOGICAL refuses Salvage, MECHANICAL refuses Tissue Extraction (harvest.py); healing tools need BIOLOGICAL or\n"
                          "MACHINA (healdisc.py); SPECIES_* decide the harvest yields. The other flags are the client's own, not read by the server yet.");
    if (flags.empty()) classFlags_.erase(classId);
}

// Battle cries (creature_battlecry; Rasa.NET Battlecries): the creature's own package (scope 2) comes before its class's (scope
// 1, shared by every creature of the class). Packages and their cries are the client's (battlecrypackages -> audio sets).
void ServerWorkspace::drawBattlecry(CreatureDefinition& d) {
    ImGui::SeparatorText("Battle cry (creature_battlecry)");
    std::vector<int32_t> packages;
    if (ctx_.gameData) {
        try { packages = ctx_.gameData->battlecryPackages(); } catch (const std::exception&) {}
    }
    // A package's name: the words its audio sets' names share (e.g. "Battlecry English Male Rugd"), else the first set's name.
    auto packageName = [&](int32_t package) -> std::string {
        if (!ctx_.gameData) return "";
        std::vector<tr::GameData::BattlecryCry> cries;
        try { cries = ctx_.gameData->battlecryCries(package); } catch (const std::exception&) {}
        if (cries.empty()) return "(not in the client's battlecrypackages)";
        std::string common = cries[0].audioSetName;
        for (const auto& cry : cries) {
            size_t n = 0;
            while (n < common.size() && n < cry.audioSetName.size() && common[n] == cry.audioSetName[n]) ++n;
            common.resize(n);
        }
        while (!common.empty() && common.back() != ' ' && common.size() != cries[0].audioSetName.size()) common.pop_back();   // whole words
        while (!common.empty() && common.back() == ' ') common.pop_back();
        return common.empty() || cries.size() == 1 ? cries[0].audioSetName : common;
    };
    auto packageCombo = [&](const char* label, int32_t& package) {
        const std::string preview = std::to_string(package) + "  " + packageName(package);
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 18);
        if (ImGui::BeginCombo(label, preview.c_str())) {
            for (int32_t p : packages) {
                const std::string text = std::to_string(p) + "  " + packageName(p);
                if (ImGui::Selectable(text.c_str(), p == package)) package = p;
            }
            ImGui::EndCombo();
        }
    };
    ImGui::Checkbox("Own package (scope 2, this creature)", &d.hasBattlecry);
    if (d.hasBattlecry) {
        if (d.battlecryPackage == 0 && !packages.empty()) d.battlecryPackage = packages.front();
        packageCombo("##ownpackage", d.battlecryPackage);
    }
    const int32_t classId = d.creature.classId;
    int sharing = 0;
    for (const CreatureDefinition& other : creatureDefs_) sharing += other.creature.classId == classId ? 1 : 0;
    const auto classRow = classCries_.find(classId);
    bool hasClass = classRow != classCries_.end();
    char classLabel[160];
    std::snprintf(classLabel, sizeof classLabel, "Class package (scope 1, class %d %s - %d creature(s))", classId,
                  ctx_.classInfo(classId).name.c_str(), sharing);
    if (ImGui::Checkbox(classLabel, &hasClass)) {
        if (hasClass) classCries_[classId] = packages.empty() ? 1 : packages.front();
        else classCries_.erase(classId);
    }
    ImGui::SetItemTooltip("Shared by every creature of this class that has no package of its own.");
    if (hasClass) packageCombo("##classpackage", classCries_[classId]);
    const auto now = classCries_.find(classId);
    const int32_t effective = d.hasBattlecry ? d.battlecryPackage : now != classCries_.end() ? now->second : 0;
    if (effective == 0) {
        ImGui::TextWrapped("No package: silent. (Rasa.NET gives an armed human or a mission escort with no package one of its sex's three "
                           "English human voices at random - Battlecries.HumanVoice; an escort's is then kept as its own row.)");
        return;
    }
    ImGui::Text("Cries with package %d (%s):", effective, d.hasBattlecry ? "its own" : "its class's");
    static const char* typeNames[] = {"", "Aggro", "Killed target", "Received damage", "Received critical damage", "Help", "Close to death",
                                      "Enter combat", "Exit combat", "Start patrol", "Stop patrol", "Resume patrol"};
    std::vector<tr::GameData::BattlecryCry> cries;
    if (ctx_.gameData) {
        try { cries = ctx_.gameData->battlecryCries(effective); } catch (const std::exception&) {}
    }
    // Each cry with its audio set's sounds; Play previews one (the game picks among them in the engine, seeded by the server).
    static const char* selectionNames[] = {"", "random", "sequential", "simultaneous"};
    for (const auto& cry : cries) {
        ImGui::PushID(cry.type);
        std::vector<tr::GameData::AudioSetSound> sounds;
        int32_t selection = 0;
        try {
            sounds = ctx_.gameData->audioSetSounds(cry.audioSet);
            selection = ctx_.gameData->audioSetSelectionType(cry.audioSet);
        } catch (const std::exception&) {}
        const std::string header = std::string(cry.type >= 1 && cry.type <= 11 ? typeNames[cry.type] : "?") + ": " + cry.audioSetName + "  (" +
                                   std::to_string(sounds.size()) + " sound" + (sounds.size() == 1 ? "" : "s") +
                                   (selection >= 1 && selection <= 3 ? std::string(", ") + selectionNames[selection] : "") + ")";
        if (ImGui::TreeNode(header.c_str())) {
            for (size_t k = 0; k < sounds.size(); ++k) {
                const tr::GameData::AudioSetSound& s = sounds[k];
                ImGui::PushID(int(k));
                const bool exists = ctx_.assets && ctx_.assets->exists(s.file);
                if (!exists) ImGui::BeginDisabled();
                if (cryPlayer_.playing(s.file)) {
                    if (ImGui::SmallButton("Stop")) cryPlayer_.stop();
                } else if (ImGui::SmallButton("Play")) {
                    try {
                        if (!cryPlayer_.play(s.file, ctx_.assets->read(s.file))) ctx_.setStatus("Cannot play " + cryPlayer_.error(), true);
                    } catch (const std::exception& e) {
                        ctx_.setStatus("Cannot play " + s.file + ": " + e.what(), true);
                    }
                }
                if (!exists) ImGui::EndDisabled();
                ImGui::SameLine();
                if (exists) ImGui::TextUnformatted(s.file.c_str());
                else ImGui::TextDisabled("%s (not in the archives)", s.file.c_str());
                ImGui::PopID();
            }
            ImGui::TreePop();
        }
        ImGui::PopID();
    }
    if (cries.empty()) ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.4f, 1.0f), "The client has no cries for this package: it plays nothing.");
}

// Barks (npc_bark; Rasa.NET NpcBarks, development b22b4a4d): lines of the client's barklanguage the creature says now and then - one
// of them at a time, all alike, within 10 minutes half the time and always within 30 - shown over it for the bark's duration with
// the bark's sound, if it has one (client/augmentations/creature.py Recv_Bark: generated.client.bark lookup[id] = (audio, ms)).
void ServerWorkspace::drawBarks(CreatureDefinition& d) {
    ImGui::SeparatorText("Barks (npc_bark)");
    if (d.barks.empty()) ImGui::TextDisabled("None: it never barks.");
    int remove = -1;
    for (size_t k = 0; k < d.barks.size(); ++k) {
        ImGui::PushID(int(30000 + k));
        const int32_t bark = d.barks[k];
        std::string text, sound;
        int32_t durationMs = -1;
        if (ctx_.gameData) {
            try {
                text = ctx_.gameData->barkText(bark);
                sound = ctx_.gameData->barkSound(bark, &durationMs);
            } catch (const std::exception&) {}
        }
        if (ImGui::SmallButton("x")) remove = int(k);
        ImGui::SetItemTooltip("Remove this bark");
        ImGui::SameLine();
        if (!sound.empty()) {
            const bool exists = ctx_.assets && ctx_.assets->exists(sound);
            if (!exists) ImGui::BeginDisabled();
            if (cryPlayer_.playing(sound)) {
                if (ImGui::SmallButton("Stop")) cryPlayer_.stop();
            } else if (ImGui::SmallButton("Play")) {
                try {
                    if (!cryPlayer_.play(sound, ctx_.assets->read(sound))) ctx_.setStatus("Cannot play " + cryPlayer_.error(), true);
                } catch (const std::exception& e) {
                    ctx_.setStatus("Cannot play " + sound + ": " + e.what(), true);
                }
            }
            if (!exists) ImGui::EndDisabled();
            ImGui::SetItemTooltip("%s%s", sound.c_str(), exists ? "" : " (not in the archives)");
            ImGui::SameLine();
        }
        if (durationMs < 0) ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.4f, 1.0f), "%d  (not in the client's bark table: shows nothing)", bark);
        else ImGui::TextWrapped("%d  %s  (%.1f s%s)", bark, text.empty() ? "(no text)" : text.c_str(), durationMs / 1000.0, sound.empty() ? ", silent" : "");
        ImGui::PopID();
    }
    if (remove >= 0) d.barks.erase(d.barks.begin() + remove);
    int64_t added = 0;
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 24);
    if (lookupCombo("Add bark", added, lookup::bark(ctx_, "(pick a bark to add)")) && added != 0 &&
        std::find(d.barks.begin(), d.barks.end(), int32_t(added)) == d.barks.end()) {
        d.barks.push_back(int32_t(added));
        std::sort(d.barks.begin(), d.barks.end());
    }
}

// local_teleporter_link (Rasa.NET DynamicObjectManager.LoadLocalTeleporterLinks / LocalTeleporterWorker, development b22b4a4d): a local
// teleporter (type 1) sends whoever comes within 2 m of it to the local teleporter its row names, on the same map (1 m above it, with
// its rotation). One row a way. The server drops a row that is not from one local teleporter to a different one on its map.
void ServerWorkspace::drawLocalTeleporterLink(const Teleporter& t) {
    ImGui::SeparatorText("Local teleporter link (local_teleporter_link)");
    const auto& teleporters = serverContent_.teleporters;
    const auto findTeleporter = [&](int64_t id) -> const Teleporter* {
        for (const Teleporter& other : teleporters)
            if (other.id == id) return &other;
        return nullptr;
    };
    auto& links = serverContent_.localTeleporterLinks;
    const auto linkFrom = [&](int64_t from) -> LocalTeleporterLink* {
        for (LocalTeleporterLink& l : links)
            if (l.fromTeleporterId == from) return &l;
        return nullptr;
    };
    if (t.id <= 0) {
        ImGui::TextDisabled("Save the teleporter before linking it.");
        return;
    }
    LocalTeleporterLink* out = linkFrom(t.id);
    if (t.type != 1 && !out) {
        ImGui::TextDisabled("Only local teleporters (type 1) send players by a link.");
    } else {
        if (t.type != 1)
            ImGui::TextColored(ImVec4(1, 0.6f, 0.3f, 1), "Not a local teleporter (type 1): the server drops this link.");
        // The choices: this map's other saved teleporters, local ones first (a link to any other is dropped by the server).
        auto choices = std::make_shared<std::vector<std::pair<int64_t, std::string>>>();
        for (int pass = 0; pass < 2; ++pass)
            for (const Teleporter& other : teleporters) {
                if (other.id <= 0 || other.id == t.id || (other.type == 1) != (pass == 0)) continue;
                const double d = std::sqrt(double(other.position.x - t.position.x) * (other.position.x - t.position.x) +
                                           double(other.position.y - t.position.y) * (other.position.y - t.position.y) +
                                           double(other.position.z - t.position.z) * (other.position.z - t.position.z));
                char label[256];
                std::snprintf(label, sizeof label, "%s  (%.0f m%s)", other.description.empty() ? "(no description)" : other.description.c_str(), d,
                              other.type == 1 ? "" : ", not a local teleporter");
                choices->emplace_back(other.id, label);
            }
        LookupSource source = lookup::pairs(choices);
        source.none = "(none: takes nobody anywhere)";
        int64_t to = out ? out->toTeleporterId : 0;
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 22);
        if (lookupCombo("Sends players to", to, source)) {
            noteEdit();
            if (to == 0)
                links.erase(std::remove_if(links.begin(), links.end(), [&](const LocalTeleporterLink& l) { return l.fromTeleporterId == t.id; }),
                            links.end());
            else if (out)
                out->toTeleporterId = to;
            else
                links.push_back(LocalTeleporterLink{t.id, to});
            contentChanged();
            out = linkFrom(t.id);
        }
        if (out) {
            const Teleporter* target = findTeleporter(out->toTeleporterId);
            if (!target)
                ImGui::TextColored(ImVec4(1, 0.6f, 0.3f, 1), "Teleporter %lld is not on this map: the server drops this link.",
                                   static_cast<long long>(out->toTeleporterId));
            else if (target->type != 1)
                ImGui::TextColored(ImVec4(1, 0.6f, 0.3f, 1), "The destination is not a local teleporter (type 1): the server drops this link.");
            if (target) {
                if (ImGui::SmallButton("Select the destination")) {
                    for (size_t k = 0; k < teleporters.size(); ++k)
                        if (teleporters[k].id == target->id) selection_ = Selection{SelectionKind::Teleporter, k};
                    viewport_.focusOn(ctx_, selection_);
                    return;
                }
                const LocalTeleporterLink* back = linkFrom(target->id);
                if (!back || back->toTeleporterId != t.id) {
                    ImGui::SameLine();
                    if (ImGui::SmallButton(back ? "Send it back here instead" : "Make it two-way")) {
                        noteEdit();
                        if (LocalTeleporterLink* b = linkFrom(target->id)) b->toTeleporterId = t.id;
                        else links.push_back(LocalTeleporterLink{target->id, t.id});
                        contentChanged();
                    }
                    if (back) ImGui::SetItemTooltip("The destination sends players elsewhere now.");
                }
            }
        }
    }
    // Teleporters that send players here.
    bool any = false;
    for (const LocalTeleporterLink& l : links) {
        if (l.toTeleporterId != t.id) continue;
        if (!any) ImGui::TextUnformatted("Reached from:");
        any = true;
        for (size_t k = 0; k < teleporters.size(); ++k) {
            if (teleporters[k].id != l.fromTeleporterId) continue;
            ImGui::PushID(int(40000 + k));
            if (ImGui::Selectable(serverObjectLabel(Selection{SelectionKind::Teleporter, k}).c_str())) {
                selection_ = Selection{SelectionKind::Teleporter, k};
                viewport_.focusOn(ctx_, selection_);
            }
            ImGui::PopID();
        }
    }
}

// World containers (world_container / world_container_item; Rasa.NET WorldContainers, development b22b4a4d).
void ServerWorkspace::drawContainerClass(PlacedObject& o) {
    // Only treasure dispensers (the TREASUREDISPENSER augmentation, 64) can be containers: WorldContainers.WhyNot.
    auto choices = std::make_shared<std::vector<std::pair<int64_t, std::string>>>();
    if (database_)
        for (int32_t c : database_->treasureDispenserClasses()) choices->emplace_back(c, ctx_.classInfo(c).name);
    LookupSource source = lookup::pairs(choices);
    source.name = [this](int64_t id) { return ctx_.classInfo(int32_t(id)).name; };
    int64_t classId = o.classId;
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 22);
    if (lookupCombo("Class", classId, source)) {
        noteEdit();
        o.classId = int32_t(classId);
        contentChanged();
    }
    if (database_ && !database_->classIsTreasureDispenser(o.classId))
        ImGui::TextColored(ImVec4(1, 0.6f, 0.3f, 1), "Not a treasure dispenser (augmentation 64): the server leaves this container out.");
}

void ServerWorkspace::drawContainer(PlacedObject& o) {
    ContainerSettings& c = o.container;
    const float width = ImGui::GetFontSize() * 11;
    ImGui::SeparatorText("Container");
    // Loot profile: a loot_profile key (the ordinary loot tables, as creature loot), rolled on top of the fixed items.
    std::vector<std::string> profiles;
    if (database_ && database_->hasTable("loot_profile")) {
        try {
            const DbTable t = database_->loadTable("loot_profile");
            const int key = t.column("profile_key");
            for (const auto& r : t.rows)
                if (key >= 0) profiles.push_back(r[size_t(key)].t);
        } catch (const std::exception&) {}
    }
    std::sort(profiles.begin(), profiles.end());
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 22);
    if (ImGui::BeginCombo("Loot profile", c.lootProfileKey.empty() ? "(none: the fixed items alone)" : c.lootProfileKey.c_str())) {
        if (ImGui::Selectable("(none: the fixed items alone)", c.lootProfileKey.empty())) {
            noteEdit();
            c.lootProfileKey.clear();
            contentChanged();
        }
        for (const std::string& p : profiles)
            if (ImGui::Selectable(p.c_str(), p == c.lootProfileKey)) {
                noteEdit();
                c.lootProfileKey = p;
                contentChanged();
            }
        ImGui::EndCombo();
    }
    ImGui::SetItemTooltip("Rolled each time it is opened, on top of the fixed items (the Loot panel edits profiles).");
    if (!c.lootProfileKey.empty() && std::find(profiles.begin(), profiles.end(), c.lootProfileKey) == profiles.end())
        ImGui::TextColored(ImVec4(1, 0.6f, 0.3f, 1), "Profile %s is not in loot_profile: the server leaves this container out.", c.lootProfileKey.c_str());
    int cipher = int(c.cipherLevel);
    ImGui::SetNextItemWidth(width);
    if (ImGui::SliderInt("Cipher level", &cipher, 0, 50, cipher == 0 ? "0 (not locked)" : "%d")) {
        noteEdit();
        c.cipherLevel = cipher;
        contentChanged();
    }
    ImGui::SetItemTooltip("The Specialist Tools level a cipher tool needs to open it; 0 = not locked. Over 50 the server leaves it out.");
    if (c.cipherLevel > 50) ImGui::TextColored(ImVec4(1, 0.6f, 0.3f, 1), "Over 50, the highest Specialist Tools goes: the server leaves it out.");
    long long reset = c.resetSeconds;
    ImGui::SetNextItemWidth(width);
    if (ImGui::InputScalar("Reset (s)", ImGuiDataType_S64, &reset)) {
        noteEdit();
        c.resetSeconds = std::clamp<long long>(reset, 0, 0xffffffffLL);
        contentChanged();
    }
    ImGui::SameLine();
    ImGui::TextDisabled(c.resetSeconds == 0 ? "(0 = the default, 30 min)" : "(%.1f min)", c.resetSeconds / 60.0);
    ImGui::SetItemTooltip("How long it stays opened (and empty) to the player or squad that opened it; each has their own copy.");
    // Fixed items (world_container_item): always given, as many stacks as the quantity takes.
    ImGui::Text("Fixed items: %zu", c.items.size());
    int remove = -1;
    for (size_t k = 0; k < c.items.size(); ++k) {
        ImGui::PushID(int(50000 + k));
        ContainerItem& item = c.items[k];
        if (ImGui::SmallButton("x")) remove = int(k);
        ImGui::SameLine();
        int64_t templateId = item.itemTemplateId;
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 18);
        if (lookupCombo("##template", templateId, lookup::itemTemplate(ctx_, *database_))) {
            const bool taken = std::any_of(c.items.begin(), c.items.end(), [&](const ContainerItem& x) { return x.itemTemplateId == templateId; });
            if (taken) ctx_.setStatus("That item is in the container already (one row per template).", true);
            else {
                noteEdit();
                item.itemTemplateId = templateId;
                contentChanged();
            }
        }
        ImGui::SameLine();
        long long quantity = item.quantity;
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 5);
        if (ImGui::InputScalar("x##quantity", ImGuiDataType_S64, &quantity)) {
            noteEdit();
            item.quantity = std::clamp<long long>(quantity, 0, 0xffffffffLL);
            contentChanged();
        }
        if (item.quantity == 0) ImGui::TextColored(ImVec4(1, 0.6f, 0.3f, 1), "Quantity 0: the server leaves this container out.");
        else if (database_ && !database_->itemTemplate(int32_t(item.itemTemplateId)))
            ImGui::TextColored(ImVec4(1, 0.6f, 0.3f, 1), "Not an item template: the server leaves this container out.");
        ImGui::PopID();
    }
    if (remove >= 0) {
        noteEdit();
        c.items.erase(c.items.begin() + remove);
        contentChanged();
    }
    int64_t added = 0;
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 18);
    if (lookupCombo("Add item", added, lookup::itemTemplate(ctx_, *database_, "(pick an item template to add)")) && added != 0) {
        if (std::any_of(c.items.begin(), c.items.end(), [&](const ContainerItem& x) { return x.itemTemplateId == added; }))
            ctx_.setStatus("That item is in the container already (one row per template).", true);
        else {
            noteEdit();
            c.items.push_back(ContainerItem{added, 1});
            std::sort(c.items.begin(), c.items.end(), [](const ContainerItem& a, const ContainerItem& b) { return a.itemTemplateId < b.itemTemplateId; });
            contentChanged();
        }
    }
    if (c.items.empty() && c.lootProfileKey.empty()) ImGui::TextDisabled("Neither items nor a loot profile: it opens empty.");
}

bool ServerWorkspace::creaturesChanged() const {
    if (classCries_ != classCriesSaved_ || classFlags_ != classFlagsSaved_) return true;
    if (creatureDefs_.size() != creatureDefsSaved_.size()) return true;
    for (size_t k = 0; k < creatureDefs_.size(); ++k)
        if (!sameCreatureDefinition(creatureDefs_[k], creatureDefsSaved_[k])) return true;
    return false;
}

bool ServerWorkspace::saveCreatures() {
    if (!database_ || database_->readOnly()) return false;
    WorldDatabase::SaveSummary summary;
    std::string error;
    if (!database_->saveCreatures(creatureDefsSaved_, creatureDefs_, summary, error, &classCriesSaved_, &classCries_, &classFlagsSaved_, &classFlags_)) {
        ctx_.setStatus("Saving creatures failed, nothing was written: " + error, true);
        return false;
    }
    reloadCreatureDefinitions();
    if (ctx_.scene) ctx_.scene->refreshServerContent();               // avatars follow the new appearance
    ctx_.setStatus("Creatures saved: " + std::to_string(summary.inserted) + " added, " + std::to_string(summary.updated) + " changed, " +
                       std::to_string(summary.deleted) + " deleted. Restart the server to apply.",
                   false);
    return true;
}

// The name the client shows (creature.py Creature.GetName): with a name id, the creaturenamelanguage text, with the actor name
// (else the entity class name) substituted when the text has exactly one "%s"; without one (the server sends none for 0),
// the actor name (creature_actor_name), else the entity class name.
std::string ServerWorkspace::creatureDisplayName(const CreatureDefinition& d) const {
    const Creature& c = d.creature;
    std::string fallback = d.hasActorName ? d.actorName : "";
    if (fallback.empty()) fallback = ctx_.classInfo(c.classId).name;
    if (c.nameId <= 0 || !ctx_.gameData) return fallback;
    std::string name;
    try { name = ctx_.gameData->creatureName(c.nameId); } catch (const std::exception&) {}
    const size_t at = name.find("%s");
    if (at != std::string::npos && name.find("%s", at + 2) == std::string::npos && !fallback.empty()) name.replace(at, 2, fallback);
    return name;
}

std::string ServerWorkspace::creatureLabel(const CreatureDefinition& d) const {
    const Creature& c = d.creature;
    const std::string name = creatureDisplayName(d);
    char text[256];
    std::snprintf(text, sizeof text, "%d  %s%s%s  (lvl %d, %s)", c.id, c.comment.c_str(), name.empty() || name == c.comment ? "" : "  \"",
                  name.empty() || name == c.comment ? "" : (name + "\"").c_str(), c.level, creatureFactionName(c.faction));
    return text;
}

void ServerWorkspace::drawCreaturePanel() {
    if (focusCreatures_ > 0) {
        ImGui::SetNextWindowFocus();
        --focusCreatures_;
    }
    if (!ImGui::Begin("Creatures###Server.Creatures")) { ImGui::End(); return; }
    if (!database_) {
        ImGui::TextDisabled("Open a server database first.");
        ImGui::End();
        return;
    }
    const bool writable = !database_->readOnly();
    const bool changed = creaturesChanged();
    if (writable) {
        if (ImGui::Button("New")) {
            CreatureDefinition d;
            for (const CreatureDefinition& existing : creatureDefs_)
                if (existing.creature.id == creatureSelected_) d = existing;          // start from the selected creature
            int32_t next = 1;
            for (const CreatureDefinition& existing : creatureDefs_) next = std::max(next, existing.creature.id + 1);
            d.creature.id = next;
            d.creature.comment = d.creature.comment.empty() ? "New creature" : d.creature.comment + " (copy)";
            creatureDefs_.push_back(d);
            creatureSelected_ = next;
        }
        ImGui::SetItemTooltip("Adds a creature (a copy of the selected one) with the next free id; set its id before saving if needed.");
        ImGui::SameLine();
        if (!changed) ImGui::BeginDisabled();
        if (ImGui::Button("Save creatures")) saveCreatures();
        ImGui::SameLine();
        if (ImGui::Button("Revert")) {
            creatureDefs_ = creatureDefsSaved_;
            classCries_ = classCriesSaved_;
            classFlags_ = classFlagsSaved_;
            ctx_.setStatus("Creature edits reverted.", false);
        }
        if (!changed) ImGui::EndDisabled();
    } else {
        ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.4f, 1.0f), "Read-only database.");
    }
    ImGui::SameLine();
    ImGui::Checkbox("On this map", &creatureMapOnly_);
    ImGui::SetItemTooltip("Only creatures used by this map's spawn pools.");
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputTextWithHint("##creaturelistfilter", "filter by id, comment or name", creatureListFilter_, sizeof creatureListFilter_);
    const std::string needle = tr::toLowerAscii(creatureListFilter_);
    std::set<int32_t> onMap;
    for (const SpawnPool& p : serverContent_.spawnPools)
        for (int k = 0; k < 6; ++k)
            if (spawnSlot(p, k).creatureId > 0) onMap.insert(spawnSlot(p, k).creatureId);
    if (ImGui::BeginChild("creaturelist", ImVec2(0, ImGui::GetContentRegionAvail().y * 0.35f), ImGuiChildFlags_Borders)) {
        ImGuiListClipper clipper;
        std::vector<size_t> shown;
        for (size_t k = 0; k < creatureDefs_.size(); ++k) {
            if (creatureMapOnly_ && !onMap.count(creatureDefs_[k].creature.id)) continue;
            if (!needle.empty() && tr::toLowerAscii(creatureLabel(creatureDefs_[k])).find(needle) == std::string::npos) continue;
            shown.push_back(k);
        }
        clipper.Begin(int(shown.size()));
        while (clipper.Step())
            for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
                const CreatureDefinition& d = creatureDefs_[shown[size_t(row)]];
                ImGui::PushID(row);
                bool modified = true;
                for (const CreatureDefinition& s : creatureDefsSaved_)
                    if (s.creature.id == d.creature.id) modified = !sameCreatureDefinition(s, d);
                const std::string label = (modified ? "* " : "") + creatureLabel(d);
                if (ImGui::Selectable(label.c_str(), d.creature.id == creatureSelected_)) creatureSelected_ = d.creature.id;
                ImGui::PopID();
            }
    }
    ImGui::EndChild();
    CreatureDefinition* selected = nullptr;
    for (CreatureDefinition& d : creatureDefs_)
        if (d.creature.id == creatureSelected_) selected = &d;
    if (!selected) {
        ImGui::TextDisabled("Select a creature.");
    } else {
        bool isNew = true;
        for (const CreatureDefinition& s : creatureDefsSaved_)
            if (s.creature.id == selected->creature.id) isNew = false;
        if (ImGui::BeginChild("creatureeditor")) {
            if (!writable) ImGui::BeginDisabled();
            drawCreatureEditor(*selected, isNew);
            if (!writable) ImGui::EndDisabled();
        }
        ImGui::EndChild();
    }
    ImGui::End();
}

void ServerWorkspace::drawCreatureEditor(CreatureDefinition& d, bool isNew) {
    Creature& c = d.creature;
    const float fieldWidth = ImGui::GetFontSize() * 12;
    auto integer = [&](const char* label, int32_t& value) {
        int v = value;
        ImGui::SetNextItemWidth(fieldWidth);
        if (ImGui::InputInt(label, &v)) value = v;
    };
    if (isNew) {
        int32_t id = c.id;
        integer("Id (new)", id);
        if (id != c.id && id > 0) {
            bool taken = false;
            for (const CreatureDefinition& other : creatureDefs_) taken = taken || (&other != &d && other.creature.id == id);
            if (!taken) {
                c.id = id;
                creatureSelected_ = id;
            }
        }
    } else {
        ImGui::TextDisabled("id %d", c.id);
    }
    {
        char buffer[64];
        std::snprintf(buffer, sizeof buffer, "%s", c.comment.c_str());
        ImGui::SetNextItemWidth(fieldWidth * 1.5f);
        if (ImGui::InputText("Comment", buffer, 51)) c.comment = buffer;          // varchar(50)
    }
    auto pick = [&](const char* label, auto& value, const LookupSource& source, float width = 0) {
        ImGui::SetNextItemWidth(width > 0 ? width : fieldWidth * 1.6f);
        return lookupCombo(label, value, source);
    };
    pick("Name", c.nameId, lookup::creatureName(ctx_, "(none)"));
    {
        std::string text;
        if (ctx_.gameData && c.nameId > 0) {
            try { text = ctx_.gameData->creatureName(c.nameId); } catch (const std::exception&) {}
        }
        if (c.nameId > 0 && text.empty()) ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.4f, 1.0f), "(not in creaturenamelanguage)");
        else ImGui::TextDisabled("in game: \"%s\"%s", creatureDisplayName(d).c_str(),
                                 c.nameId > 0 ? "" : d.hasActorName ? " (actor name)" : " (class name: no name id or actor name)");
    }
    pick("Class", c.classId, lookup::entityClass(ctx_));
    {
        const ClassInfo& info = ctx_.classInfo(c.classId);
        if (info.known && !info.mesh.empty()) ImGui::SetItemTooltip("%s", info.mesh.c_str());
    }
    {
        int faction = std::clamp(c.faction, 0, 6);
        ImGui::SetNextItemWidth(fieldWidth);
        if (ImGui::Combo("Faction", &faction, "hostile\0friendly\0object\0neutral\0decoration\0decoration proxy\0ignore\0")) c.faction = faction;
    }
    integer("Level", c.level);
    integer("Max HP", c.maxHp);
    integer("Run speed", c.runSpeed);
    integer("Walk speed", c.walkSpeed);
    if (database_->hasTable("creature_scale")) {
        // creature_scale (Rasa.NET CreatureScaleEntry): the body's size as a factor of the model's - the client sizes the model with it
        // and plays its walk at 1 / scale of its speed. For a boss sharing its rank and file's mesh (Goliath vs the Kael).
        ImGui::Checkbox("Own size (creature_scale)", &d.hasScale);
        if (d.hasScale) {
            float scale = float(d.scale);
            ImGui::SameLine();
            ImGui::SetNextItemWidth(fieldWidth * 0.7f);
            if (ImGui::DragFloat("##scale", &scale, 0.01f, 0.05f, 20.0f, "x %.2f")) d.scale = std::max(0.05f, scale);
            ImGui::SetItemTooltip("The model drawn at this size; its walk played at 1 / %.2f of its speed. Must be above 0.", d.scale);
        } else {
            ImGui::SameLine();
            ImGui::TextDisabled("the model's own size");
        }
    }
    if (database_->hasTable("creature_tint")) drawTint(d);
    if (database_->hasTable("creature_class_flag")) drawClassFlags(d);
    if (database_->hasTable("creature_battlecry")) drawBattlecry(d);
    if (database_->hasTable("npc_bark")) drawBarks(d);
    ImGui::SeparatorText("Actions (creature_action)");
    const std::vector<CreatureAction>& actions = database_->creatureActions();
    for (int k = 0; k < 8; ++k) {
        int32_t& action = creatureAction(c, k);
        char preview[160] = "(none)";
        for (const CreatureAction& a : actions)
            if (a.id == action) std::snprintf(preview, sizeof preview, "%d  %s", a.id, a.description.c_str());
        if (action != 0 && std::strcmp(preview, "(none)") == 0) std::snprintf(preview, sizeof preview, "%d (not in creature_action)", action);
        char label[16];
        std::snprintf(label, sizeof label, "Action %d", k + 1);
        ImGui::SetNextItemWidth(fieldWidth * 1.6f);
        if (ImGui::BeginCombo(label, preview, ImGuiComboFlags_HeightLarge)) {
            if (ImGui::Selectable("(none)", action == 0)) action = 0;
            for (const CreatureAction& a : actions) {
                char item[200];
                std::snprintf(item, sizeof item, "%d  %s  (damage %d-%d, range %.1f-%.1f m, cooldown %d ms)", a.id, a.description.c_str(), a.minDamage,
                              a.maxDamage, a.rangeMin, a.rangeMax, a.cooldown);
                if (ImGui::Selectable(item, a.id == action)) action = a.id;
            }
            ImGui::EndCombo();
        }
    }
    ImGui::SeparatorText("Attributes (creature_stat)");
    ImGui::Checkbox("Has a creature_stat row", &d.hasStat);
    if (d.hasStat) {
        integer("Body", d.stat.body);
        integer("Mind", d.stat.mind);
        integer("Spirit", d.stat.spirit);
        integer("Health", d.stat.health);
        integer("Armor", d.stat.armor);
    } else {
        ImGui::TextDisabled("The server uses its defaults.");
    }
    ImGui::SeparatorText("Appearance (creature_appearance)");
    int remove = -1;
    for (size_t k = 0; k < d.appearance.size(); ++k) {
        AppearanceSlot& slot = d.appearance[k];
        ImGui::PushID(int(k));
        pick("##slot", slot.slotId, lookup::values(lookup::kEquipmentSlots), ImGui::GetFontSize() * 7);
        ImGui::SameLine();
        pick("##class", slot.classId, lookup::entityClass(ctx_), ImGui::GetFontSize() * 14);
        ImGui::SameLine();
        // ABGR, red in the low byte.
        float colour[4] = {float(slot.colour & 0xFF) / 255.0f, float((slot.colour >> 8) & 0xFF) / 255.0f, float((slot.colour >> 16) & 0xFF) / 255.0f,
                           float((slot.colour >> 24) & 0xFF) / 255.0f};
        if (ImGui::ColorEdit4("##colour", colour, ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_AlphaBar)) {
            auto byte = [](float v) { return uint32_t(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); };
            slot.colour = byte(colour[0]) | (byte(colour[1]) << 8) | (byte(colour[2]) << 16) | (byte(colour[3]) << 24);
        }
        ImGui::SameLine();
        ImGui::TextDisabled("%08x", slot.colour);
        ImGui::SameLine();
        if (ImGui::SmallButton("Remove")) remove = int(k);
        ImGui::PopID();
    }
    if (remove >= 0) d.appearance.erase(d.appearance.begin() + remove);
    if (ImGui::SmallButton("Add slot")) d.appearance.push_back(AppearanceSlot{15, 0, 0});
    std::sort(d.appearance.begin(), d.appearance.end(), [](const AppearanceSlot& a, const AppearanceSlot& b) { return a.slotId < b.slotId; });
    ImGui::TextDisabled("The viewport shows saved appearances (avatars are built from the database).");
    // NPC and vendor rows (see CreatureDefinition).
    const bool npcClass = database_->classIsNpc(c.classId), vendorClass = database_->classIsVendor(c.classId);
    if (npcClass || d.hasNpcPackage || d.hasGreeting || d.hasActorName) {
        ImGui::SeparatorText("NPC");
        if (!npcClass) ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.4f, 1.0f), "Its class has no NPC augmentation: the server ignores these.");
        ImGui::Checkbox("Conversation package (npc_package)", &d.hasNpcPackage);
        if (d.hasNpcPackage) {
            LookupSource packages = lookup::npcPackage(*database_);
            packages.allowOther = true;                     // a new conversation package is a new id
            pick("Package", d.npcPackageId, packages);
            char buffer[64];
            std::snprintf(buffer, sizeof buffer, "%s", d.npcPackageComment.c_str());
            ImGui::SetNextItemWidth(fieldWidth * 1.5f);
            if (ImGui::InputText("Package comment", buffer, 51)) d.npcPackageComment = buffer;
        }
        ImGui::Checkbox("Greeting (npc_greeting)", &d.hasGreeting);
        if (d.hasGreeting) {
            pick("Greeting", d.greetingId, lookup::npcGreeting(ctx_));
            if (database_ && database_->hasColumn("npc_greeting", "important")) {
                ImGui::Checkbox("Important", &d.greetingImportant);
                ImGui::SetItemTooltip("npc_greeting.important: a speech bubble over the NPC until the character has read this line\n"
                                      "(Rasa.NET NpcGreetings.IsUnread).");
            }
        } else {
            ImGui::TextDisabled("Says the server's default, \"Greetings.\"");
        }
        ImGui::Checkbox("Server-given name (creature_actor_name)", &d.hasActorName);
        if (d.hasActorName) {
            char buffer[128];
            std::snprintf(buffer, sizeof buffer, "%s", d.actorName.c_str());
            ImGui::SetNextItemWidth(fieldWidth * 1.5f);
            if (ImGui::InputText("Actor name", buffer, sizeof buffer)) d.actorName = buffer;
        }
    }
    if (vendorClass || d.hasVendor || !d.vendorItems.empty()) {
        ImGui::SeparatorText("Vendor");
        if (!vendorClass) ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.4f, 1.0f), "Its class has no vendor augmentation: the server ignores these.");
        ImGui::Checkbox("Vendor row (vendor)", &d.hasVendor);
        if (d.hasVendor) pick("Vendor package", d.vendorPackageId, lookup::vendorPackage(ctx_));
        ImGui::Checkbox("One price for everything (vendor_price)", &d.hasVendorPrice);
        if (d.hasVendorPrice) integer("Price (credits)", d.vendorPrice);
        ImGui::Text("Stock: %zu item template(s)", d.vendorItems.size());
        int removeItem = -1;
        if (ImGui::BeginTable("vendorstock", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_Borders | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp,
                              ImVec2(0, ImGui::GetTextLineHeightWithSpacing() * std::min<size_t>(10, d.vendorItems.size() + 1)))) {
            ImGui::TableSetupColumn("Template");
            ImGui::TableSetupColumn("Item class");
            ImGui::TableSetupColumn("Buy price");
            ImGui::TableSetupColumn("");
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableHeadersRow();
            for (size_t k = 0; k < d.vendorItems.size(); ++k) {
                ImGui::PushID(int(20000 + k));
                const ItemTemplateInfo* info = database_->itemTemplate(d.vendorItems[k]);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("%d", d.vendorItems[k]);
                ImGui::TableNextColumn();
                if (info) ImGui::TextUnformatted(ctx_.classInfo(info->classId).name.c_str());
                else ImGui::TextDisabled("(not in itemtemplate)");
                ImGui::TableNextColumn();
                if (info) ImGui::Text("%d", d.hasVendorPrice ? d.vendorPrice : info->buyPrice);
                ImGui::TableNextColumn();
                if (ImGui::SmallButton("Remove")) removeItem = int(k);
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
        if (removeItem >= 0) d.vendorItems.erase(d.vendorItems.begin() + removeItem);
        int32_t newItem = 0;
        if (pick("Add item", newItem, lookup::itemTemplate(ctx_, *database_, "(pick an item template to add)")) && newItem != 0)
            d.vendorItems.push_back(newItem);
    }
    ImGui::SeparatorText("Used on this map");
    int uses = 0;
    for (size_t k = 0; k < serverContent_.spawnPools.size(); ++k) {
        const SpawnPool& p = serverContent_.spawnPools[k];
        bool uses_ = false;
        for (int s = 0; s < 6; ++s) uses_ = uses_ || spawnSlot(p, s).creatureId == c.id;
        if (!uses_) continue;
        ++uses;
        ImGui::PushID(int(10000 + k));
        if (ImGui::Selectable(serverObjectLabel(Selection{SelectionKind::SpawnPool, k}).c_str())) {
            selection_ = Selection{SelectionKind::SpawnPool, k};
            viewport_.focusOn(ctx_, selection_);
        }
        ImGui::PopID();
    }
    if (!uses) ImGui::TextDisabled("No spawn pool on this map uses it.");
}

void ServerWorkspace::handleShortcuts() {
    if (ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_Z, ImGuiInputFlags_RouteGlobal)) undo();
    if (ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_Y, ImGuiInputFlags_RouteGlobal) ||
        ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_Z, ImGuiInputFlags_RouteGlobal))
        redo();
    if (ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_S, ImGuiInputFlags_RouteGlobal) && canEditServer() && hasUnsavedChanges()) saveServer();
    if (ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_D, ImGuiInputFlags_RouteGlobal) && canEditServer() && isSelected(selection_) &&
        selection_.kind != SelectionKind::MapEntity)
        duplicateSelected();
}

std::vector<int32_t> ServerWorkspace::mapInfoContextIds() const {
    std::vector<int32_t> ids;
    if (database_)
        for (const MapInfo& m : database_->maps()) ids.push_back(m.mapContextId);
    return ids;
}

bool ServerWorkspace::addMapInfo(int32_t contextId, const std::string& mapName, int32_t mapVersion, int32_t baseRegion, std::string& error) {
    if (!hasWritableDatabase()) {
        error = "no writable World database is open";
        return false;
    }
    try {
        const DbTable saved = database_->loadTable("map_info");
        DbTable edited = saved;
        std::vector<DbValue> row(edited.columns.size());
        for (size_t k = 0; k < edited.columns.size(); ++k) {
            const std::string& c = edited.columns[k];
            if (c == "map_context_id") row[k] = DbValue::integer(contextId);
            else if (c == "map_name") row[k] = DbValue::text(mapName);
            else if (c == "map_version") row[k] = DbValue::integer(mapVersion);
            else if (c == "base_region") row[k] = DbValue::integer(baseRegion);
            else if (!edited.nullable[k]) row[k] = DbValue::integer(0);      // a column a later Rasa.NET adds: its zero
        }
        edited.rows.push_back(row);
        WorldDatabase::SaveSummary summary;
        if (!database_->saveTables({{&saved, &edited}}, summary, error)) return false;
        database_->reload();
        ctx_.setStatus("Added map_info " + std::to_string(contextId) + " (" + mapName + ")" +
                           (summary.migration.empty() ? "" : "; migration " + summary.migration),
                       false);
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}
