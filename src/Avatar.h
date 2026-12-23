#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "gamedata.h"
class WorldDatabase;
struct Creature;

// How the client assembles a swap-set creature (NPCs wearing clothing items), from the client's
// generated.client.equipmentdata tables (see CLAUDE.md, "Avatar swap sets"):
//   the base suit is the creature class's mesh (e.g. avatar_hum_m_nude_caucasian_v01.geo);
//   each creature_appearance item replaces the base pieces of its swap set with the same swap set's pieces
//   of another suit (equipableClassMeshSwapset[(itemClass, baseMesh)] = [(suit, swapset)]).
struct AvatarPart {
    std::string mesh;              // suit .geo
    uint32_t swapsetId = 0;        // 1 Torso, 2 Legs, 3 Boots, 4 Skin/Face, 5 Hair/Helm, 6 Gloves, 7 Face Hi, 8 Face Lo
    uint32_t colour = 0;           // hue, ABGR (red in the low byte); 0 = none
    int32_t slotId = 0;            // creature_appearance slot that supplied it
};

// An accessory (weapon, holster, headset ...) attached to a connection point of the body; the client adds one per
// appearance item (actor.py _ProcessAppearanceData -> _AddAccessory). Idle NPCs are taken as not weapon-ready, so the
// stowed (1) weapon override applies (UNVERIFIED for NPCs the server marks as weapon-ready).
struct AvatarAccessory {
    std::string mesh;
    int32_t connectionPoint = 0;
    uint32_t colour = 0;           // the item's hue, ABGR; 0 = none
    // The weapon's idle: actor.py UpdateAppearance -> objectanimationmgr.PlayWeaponAnimation(WEAPON_IDLE) plays, on each of the weapon
    // class's accessories, the pick of animationFamilyObject[(family, mesh)] for spec 1 (Weapon Idle: looping, family 155) through
    // body.PlayAccessoryAnimation. "" = none (most weapons have no idle animation).
    std::string animation;
};

struct AvatarLook {
    std::string baseMesh;          // "" if the creature class has no mesh
    // Idle: family 1 "Idle - Non Combat" of the base mesh's skeleton (animationdata.animationFamilyData[(1, skeleton)]); the
    // client plays an ambient family chained, picking the next animation by weighted random (frequency) each time one ends
    // (characteranimationmgr.py UpdateAnimations / PlayAnimationFamily / _SelectAnimation). poseAnimation = the first: the
    // pose the models are built in (and drawn in when not animating); "" = bind pose.
    std::string poseAnimation;
    std::vector<tr::GameData::FamilyAnimation> idles;
    uint32_t skinColour = 0;       // ABGR hue for "flesh" pieces: the Face slot (17) colour; 0 = none (UNVERIFIED rule)
    std::vector<AvatarPart> parts;
    std::vector<AvatarAccessory> accessories;
};

AvatarLook resolveAvatar(tr::GameData& data, const WorldDatabase& database, const Creature& creature);
