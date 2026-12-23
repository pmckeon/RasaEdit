// The Client entity panel's "Attached lights": the lights a map entity carries (SceneView::entityAttachedLights) - its model's
// contact-point lights (lsys .ltmp templates) and, for a map usable in a server-sent use state, that state's special-FX lights and its
// accessories' lights. Read only: they live in the model (.geo contact points), the .ltmp templates and the special-FX packages.

#include "ClientWorkspace.h"
#include "MarkerColours.h"

#include "imgui.h"

#include <algorithm>
#include <cstdio>

namespace {

const char* kindName(tr::PlacedLight::Kind kind) {
    switch (kind) {
        case tr::PlacedLight::Kind::Spot: return "spot";
        case tr::PlacedLight::Kind::Plane: return "plane";
        default: return "point";
    }
}

const char* sourceName(SceneView::AttachedLight::Source source) {
    switch (source) {
        case SceneView::AttachedLight::Source::StateAccessory: return "use-state accessory";
        case SceneView::AttachedLight::Source::StatePackage: return "use-state package (SLIT)";
        default: return "model";
    }
}

const char* modifierName(tr::LightModifierTrack::Kind kind) {
    switch (kind) {
        case tr::LightModifierTrack::Kind::Intensity: return "Intensity";
        case tr::LightModifierTrack::Kind::Color: return "Colour";
        case tr::LightModifierTrack::Kind::Rotation: return "Rotation";
        case tr::LightModifierTrack::Kind::Position: return "Position";
        case tr::LightModifierTrack::Kind::Range: return "Range";
        case tr::LightModifierTrack::Kind::ConeAngle: return "Cone angle";
        case tr::LightModifierTrack::Kind::PenumbraAngle: return "Penumbra angle";
        case tr::LightModifierTrack::Kind::BackColor: return "Back colour";
        default: return "other";
    }
}

const char* renderModeName(uint32_t mode) {
    switch (mode) {
        case 0: return "0 legacy (forward only)";
        case 1: return "1 deferred";
        case 2: return "2 all";
        case 3: return "3 none";
        default: return "(other: the engine's default)";
    }
}

}  // namespace

void ClientWorkspace::drawEntityAttachedLights(size_t index) {
    SceneView* scene = ctx_.scene.get();
    if (!scene) return;
    const std::vector<SceneView::AttachedLight> lights = scene->entityAttachedLights(index);
    if (lights.empty()) return;
    if (scene->attachedLightEntity != index) {          // a newly selected entity: show its first light
        scene->attachedLightEntity = index;
        scene->attachedLightFocus = 0;
    }
    if (scene->attachedLightFocus >= int(lights.size())) scene->attachedLightFocus = int(lights.size()) - 1;
    const int focus = scene->attachedLightFocus;

    ImGui::SeparatorText("Attached lights");
    ImGui::TextDisabled("%zu light(s) as lit now - read only (the model's contact points, .ltmp templates, special-FX packages)",
                        lights.size());
    if (!ctx_.view.lightMarkers) ImGui::TextDisabled("Turn on Light markers (viewport Layers) to see and click them in the viewport.");
    const ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersOuter | ImGuiTableFlags_BordersV | ImGuiTableFlags_Resizable;
    if (ImGui::BeginTable("attachedLights", 4, flags)) {
        ImGui::TableSetupColumn("Light", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Colour", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableSetupColumn("Int.", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableSetupColumn("Range", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableHeadersRow();
        for (size_t k = 0; k < lights.size(); ++k) {
            const SceneView::AttachedLight& a = lights[k];
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            char label[192];
            std::snprintf(label, sizeof label, "%-5s %s##attached%zu", kindName(a.light.kind), a.contactPoint.c_str(), k);
            if (ImGui::Selectable(label, focus == int(k), ImGuiSelectableFlags_SpanAllColumns)) scene->attachedLightFocus = int(k);
            ImGui::SetItemTooltip("%s\n%s", sourceName(a.source),
                                  a.source == SceneView::AttachedLight::Source::StatePackage ? "special-FX light event" : a.templateFile.c_str());
            ImGui::TableNextColumn();
            ImGui::ColorButton("##c", ImVec4(std::min(a.light.colour.x, 1.0f), std::min(a.light.colour.y, 1.0f), std::min(a.light.colour.z, 1.0f), 1),
                               ImGuiColorEditFlags_NoTooltip, ImVec2(14, 14));
            ImGui::TableNextColumn(); ImGui::Text("%.2f", a.light.intensity);
            ImGui::TableNextColumn(); ImGui::Text("%.1f", a.light.range);
        }
        ImGui::EndTable();
    }
    if (focus < 0) return;
    const SceneView::AttachedLight& a = lights[size_t(focus)];
    const tr::PlacedLight& l = a.light;
    ImGui::Spacing();
    ImGui::Text("Source     %s", sourceName(a.source));
    if (!a.accessory.empty()) ImGui::Text("Accessory  %s", a.accessory.c_str());
    if (!a.templateFile.empty()) {
        ImGui::Text("Template   %s", a.templateFile.c_str());
        if (ctx_.assets && ctx_.assets->exists(a.templateFile)) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Open in Assets")) ctx_.showAssetRequest = a.templateFile;
        }
    }
    ImGui::Text("Hangs on   %s", a.contactPoint.c_str());
    if (!a.overrides.empty()) {
        ImGui::Text("Set by the contact point (beginlight .. endlight):");
        for (const auto& [key, value] : a.overrides) ImGui::BulletText("%s = %s", key.c_str(), value.c_str());
    }
    if (a.event) {
        const tr::SfxLight& e = *a.event;
        ImGui::Text("SLIT event v%u, marker %u, target %u, duration %s", e.version, e.marker, e.target,
                    e.durationMs ? (std::to_string(e.durationMs) + " ms").c_str() : "none (persistent)");
    }
    if (!l.name.empty()) ImGui::Text("Name       %s", l.name.c_str());
    if (l.id != 0) ImGui::Text("ID         %llu", static_cast<unsigned long long>(l.id));
    if (!l.enabled) ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.3f, 1.0f), "Disabled (Enabled false)");

    ImGui::SeparatorText("Placement (world, now)");
    ImGui::Text("Position   %.2f, %.2f, %.2f", l.position.x, l.position.y, l.position.z);
    const tr::Quat& q = l.worldOrientation;
    ImGui::TextDisabled("Orientation  x %.3f  y %.3f  z %.3f  w %.3f", q.x, q.y, q.z, q.w);
    if (l.kind == tr::PlacedLight::Kind::Spot) {
        const tr::Vec3 d = normalized(l.direction());
        ImGui::Text("Axis       %.3f, %.3f, %.3f", d.x, d.y, d.z);
    }
    if (a.source != SceneView::AttachedLight::Source::StatePackage)
        ImGui::TextDisabled("Offset from the point  %.2f, %.2f, %.2f", l.offset.x, l.offset.y, l.offset.z);

    ImGui::SeparatorText("Light");
    float colour[3] = {l.colour.x, l.colour.y, l.colour.z};
    ImGui::ColorEdit3("Colour", colour, ImGuiColorEditFlags_Float | ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoPicker);
    ImGui::SameLine();
    ImGui::Text("%.3f %.3f %.3f", l.colour.x, l.colour.y, l.colour.z);
    if (l.kind == tr::PlacedLight::Kind::Plane)
        ImGui::Text("Back colour  %.3f %.3f %.3f", l.backColour.x, l.backColour.y, l.backColour.z);
    ImGui::Text("Intensity  %.3f", l.intensity);
    ImGui::Text("Range      %.2f m", l.range);
    ImGui::Text("Falloff    %.3f (full strength to %.2f m)", l.falloffPercent, (1.0f - l.falloffPercent) * l.range);
    if (l.kind == tr::PlacedLight::Kind::Spot) ImGui::Text("Cone %.1f deg, penumbra %.1f deg", l.coneAngle, l.penumbraAngle);
    if (l.kind == tr::PlacedLight::Kind::Plane)
        ImGui::Text("Width %.2f, length %.2f, falloff %.2f %.2f %.2f", l.width, l.length, l.falloffPercentVec.x, l.falloffPercentVec.y,
                    l.falloffPercentVec.z);
    ImGui::Text("Globe map  %s", l.globeMap.empty() ? "(none)" : l.globeMap.c_str());
    ImGui::Text("Render mode %s", renderModeName(l.renderMode));
    ImGui::SetItemTooltip("1 = deferred only: it does not light forward-drawn pieces (TRasa::Light::RenderMode, see CLAUDE.md).");
    ImGui::Text("Priority   %.2f   %s", l.priority, l.isStatic ? "static" : "not static (characters cast into its shadow)");
    if (l.castsShadows)
        ImGui::Text("Casts shadows: quality %u, opacity %.2f, softness %.2f", l.shadowQuality, l.shadowOpacity, l.shadowSoftness);
    else
        ImGui::TextDisabled("Casts no shadow");

    if (!l.modifiers.empty()) {
        ImGui::SeparatorText("Modifiers (the template's <Mods>)");
        for (const tr::LightModifierTrack& t : l.modifiers) {
            const float period = t.keys.empty() ? 0.0f : t.keys.back().first;
            ImGui::BulletText("%s%s: %zu key(s), loops every %.2f s", modifierName(t.kind), t.enabled ? "" : " (disabled)", t.keys.size(), period);
        }
        ImGui::TextDisabled("The values above include them at the current animation time.");
    }
    ImGui::Spacing();
    if (ImGui::Button("Show light in viewport")) scene->focusOnPoint(l.position, std::clamp(l.range * 1.5f, 6.0f, 150.0f));
}
