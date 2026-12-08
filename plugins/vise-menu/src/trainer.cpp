#include "trainer.hpp"

#include "carry_spawner_logic.hpp"
#include "leonida_landmarks.hpp"
#include "vehicle_catalog.hpp"
#include "wardrobe_logic.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <sstream>
#include <string_view>
#include <unordered_map>

namespace vise_menu {

namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kDegToRad = kPi / 180.0f;

constexpr uint32_t kProofBullet    = 0x01u;
constexpr uint32_t kProofFire      = 0x02u;
constexpr uint32_t kProofExplosion = 0x04u;
constexpr uint32_t kProofMelee     = 0x10u;

constexpr int      kMaxWantedStars       = 6;      // Binary-verified 1.0.2.1 eWantedLevel (WANTED_CLEAN..WANTED_LEVEL6)
constexpr int32_t  kArmourZoneCount      = 6;      // 6 body-part armour zones on CPedECS_C4B
constexpr int32_t  kDamageTypeCount      = 19;     // Binary-verified 1.0.2.1 CPedDamageModifier+0xE0[0..18]
constexpr float    kOneHitKillDamageMult = 100.0f; // Outgoing damage multiplier for One-Hit Kill
constexpr float    kMinDamageMult        = 0.1f;
constexpr float    kMaxDamageMult        = 100.0f;
constexpr int      kMinLongarmCarryLimit = 2;      // Default protagonist longarm limit (CWeaponInv+0x23C)
constexpr int      kMaxLongarmCarryLimit = 50;     // Engine hard clamp (0x32, CWeaponInv+0x24C)
constexpr int      kMinBeaufortScale     = -1;     // WATER::_OVERRIDE_OCEAN_BEAUFORT_SCALE: -1 = Auto
constexpr int      kMaxBeaufortScale     = 12;     // WATER::_OVERRIDE_OCEAN_BEAUFORT_SCALE: 0..12
constexpr float    kMinWaterHeightOffset = -10.0f; // WATER::_SET_GLOBAL_WATER_HEIGHT_OFFSET lower slider bound (m)
constexpr float    kMaxWaterHeightOffset = 100.0f; // WATER::_SET_GLOBAL_WATER_HEIGHT_OFFSET Flood Leonida upper bound (m)
constexpr float    kMinCalmedWaveScaler  = 0.1f;   // WATER::SET_CALMED_WAVE_HEIGHT_SCALER strictly > 0.0f
constexpr float    kMaxCalmedWaveScaler  = 5.0f;
constexpr float    kMaxWindSpeed         = 50.0f;
constexpr float    kMinDensityMult       = 0.0f;   // Ghost Town (0.0x) lower bound
constexpr float    kMaxDensityMult       = 3.0f;   // Rush Hour Chaos (3.0x) upper bound
// Binary-verified 1.0.2.1 MISC::CLEAR_AREA 64-bit clearFlagsMask
// (active AVX mask bits 0,1,2,4,5,8,10,11,12,14..22,24..34 @ .rdata:0x061613C0..0x0616143F).
constexpr uint64_t kClearAreaAllFlagsMask = 0x00000007FF7FDD37ULL;

[[nodiscard]] float sanitize_unit_float(float value, float fallback) noexcept {
    if (!std::isfinite(value)) {
        return fallback;
    }
    return std::clamp(value, 0.0f, 1.0f);
}

[[nodiscard]] float sanitize_water_height_offset(float value) noexcept {
    if (!std::isfinite(value)) {
        return 0.0f;
    }
    return std::clamp(value, kMinWaterHeightOffset, kMaxWaterHeightOffset);
}

[[nodiscard]] float sanitize_calmed_wave_scaler(float value) noexcept {
    if (!std::isfinite(value)) {
        return 1.0f;
    }
    return std::clamp(value, kMinCalmedWaveScaler, kMaxCalmedWaveScaler);
}

[[nodiscard]] float sanitize_wind_speed(float value) noexcept {
    if (!std::isfinite(value)) {
        return 0.0f;
    }
    return std::clamp(value, 0.0f, kMaxWindSpeed);
}

[[nodiscard]] float sanitize_damage_mult(float value) noexcept {
    if (!std::isfinite(value)) {
        return 1.0f;
    }
    return std::clamp(value, kMinDamageMult, kMaxDamageMult);
}

[[nodiscard]] float sanitize_density_mult(float value) noexcept {
    if (!std::isfinite(value)) {
        return 1.0f;
    }
    return std::clamp(value, kMinDensityMult, kMaxDensityMult);
}

// Binary-verified 1.0.2.1 outgoing damage modifier across all 19 damage types (0..18).
// NEVER call PED::_SET_TOTAL_PED_DAMAGE_MODIFIER (0xF14EF1058EFF53D6) for outgoing damage —
// it writes CPedDamageModifier+0x20 which scales INCOMING damage taken by the ped!
void apply_outgoing_damage_modifier(const natives::Invoker& inv,
                                    vise::NativeHandle ped,
                                    float mult) noexcept {
    const float safe_mult = sanitize_damage_mult(mult);
    for (int32_t dmg_type = 0; dmg_type < kDamageTypeCount; ++dmg_type) {
        inv.call<void>(natives::hash::SET_DAMAGE_MODIFIER_FOR_DAMAGE_TYPE, ped, dmg_type, safe_mult);
    }
}

[[nodiscard]] scarlett::CashBucket clamp_cash_bucket(int index) noexcept {
    const int clamped = std::clamp(index, 0, static_cast<int>(scarlett::CashBucket::Count) - 1);
    return static_cast<scarlett::CashBucket>(clamped);
}

[[nodiscard]] bool apply_longarm_carry_limit_for_ped(const natives::Invoker& inv,
                                                     vise::NativeHandle ped,
                                                     int limit,
                                                     int32_t& out_inv_id) noexcept {
    out_inv_id = -1;
    if (!inv.ready() || !ped.valid()) {
        return false;
    }
    const int32_t inv_id = inv.call<int32_t>(natives::hash::INVENTORY_GET_INVENTORY_ID_FROM_PED, ped);
    if (inv_id == -1 || inv_id == 0) {
        return false;
    }
    out_inv_id = inv_id;
    const int clamped = std::clamp(limit, kMinLongarmCarryLimit, kMaxLongarmCarryLimit);
    (void)inv.call<bool>(natives::hash::SET_LONGARM_CARRY_LIMIT, inv_id, static_cast<uint32_t>(clamped));
    return true;
}

// Binary-verified 1.0.2.1 full vehicle repair:
// SET_VEHICLE_ENGINE_HEALTH / BODY_HEALTH / PETROL_TANK_HEALTH compute damage = 1.0f - health
// on GlobalECS_G15 (normalized [0.0f..1.0f], NEVER GTA V's 1000.0f!).
void repair_vehicle_full(const natives::Invoker& inv, vise::NativeHandle veh) noexcept {
    inv.call<void>(natives::hash::SET_VEHICLE_FIXED, veh);
    for (int32_t tyre = 0; tyre < 6; ++tyre) {
        inv.call<void>(natives::hash::SET_VEHICLE_TYRE_FIXED, veh, tyre);
    }
    inv.call<void>(natives::hash::SET_VEHICLE_ENGINE_HEALTH, veh, 1.0f);
    inv.call<void>(natives::hash::SET_VEHICLE_BODY_HEALTH, veh, 1.0f);
    inv.call<void>(natives::hash::SET_VEHICLE_PETROL_TANK_HEALTH, veh, 1.0f);
}

// Binary-verified 1.0.2.1 vehicle god-mode flag set:
// _SHIELD_VEHICLE_PROOFS uses an inverted BOOL (false sets GlobalECS_G17+0x10 bit 13).
void apply_vehicle_godmode_flags(const natives::Invoker& inv, vise::NativeHandle veh, bool enabled) noexcept {
    inv.call<void>(natives::hash::SET_ENTITY_INVINCIBLE, veh, enabled);
    inv.call<void>(natives::hash::SET_VEHICLE_STRONG, veh, enabled);
    inv.call<void>(natives::hash::SET_VEHICLE_CAN_BE_VISIBLY_DAMAGED, veh, !enabled);
    inv.call<void>(natives::hash::SET_VEHICLE_DEFORMATION_DISABLED, veh, enabled);
    inv.call<void>(natives::hash::SHIELD_VEHICLE_PROOFS, veh, !enabled);
}

// Binary-verified 1.0.2.1 SET_VEHICLE_LIGHTS only accepts 1 (Off) or 2 (On);
// rejects mode >= 3 and ignores mode == 0.
void apply_vehicle_headlights_mode(const natives::Invoker& inv, vise::NativeHandle veh, int mode) noexcept {
    if (mode == 1) {
        inv.call<void>(natives::hash::SET_VEHICLE_LIGHTS, veh, static_cast<int32_t>(1));
    } else if (mode == 2) {
        inv.call<void>(natives::hash::SET_VEHICLE_LIGHTS, veh, static_cast<int32_t>(2));
    } else if (mode == 3) {
        inv.call<void>(natives::hash::SET_VEHICLE_LIGHTS, veh, static_cast<int32_t>(2));
        inv.call<void>(natives::hash::SET_VEHICLE_FULLBEAM, veh, true);
    }
}

// Binary-verified 1.0.2.1 MODIFY_VEHICLE_TOP_SPEED clamps percentage delta to [-99.0f, +100.0f];
// pair with SET_VEHICLE_CHEAT_POWER_INCREASE for multipliers above 2.0x.
void apply_vehicle_top_speed_mult(const natives::Invoker& inv, vise::NativeHandle veh, float mult) noexcept {
    const float safe_mult = std::isfinite(mult) ? std::clamp(mult, 1.0f, 5.0f) : 1.0f;
    const float pct_delta = std::clamp((safe_mult - 1.0f) * 100.0f, -99.0f, 100.0f);
    inv.call<void>(natives::hash::MODIFY_VEHICLE_TOP_SPEED, veh, pct_delta);
    inv.call<void>(natives::hash::SET_VEHICLE_CHEAT_POWER_INCREASE, veh, safe_mult);
}

// Binary-verified 1.0.2.1 CVehicleECS_C12 powertrain nitrous + multi-tank fuel refill.
void refill_vehicle_nitrous_and_fuel(const natives::Invoker& inv, vise::NativeHandle veh) noexcept {
    if (!inv.call<bool>(natives::hash::HAS_NITROUS, veh)) {
        inv.call<void>(natives::hash::OVERRIDE_NITROUS_CAPACITY, veh, 100.0f);
    }
    inv.call<void>(natives::hash::SET_NITROUS_LEVEL, veh, 1.0f);
    inv.call<void>(natives::hash::SET_PETROL_LEVEL_FRACTION, veh, 1.0f);
    inv.call<void>(natives::hash::SET_VEHICLE_PETROL_TANK_HEALTH, veh, 1.0f);
}

// Binary-verified 1.0.2.1 ENTITY::GET_ENTITY_VELOCITY takes 3 cells:
//   +0x00 Entity (16B scrGuid), +0x10 int32_t boneIdx (-1 for root entity velocity).
[[nodiscard]] vise::Vec3 get_entity_root_velocity(const natives::Invoker& inv, vise::NativeHandle ent) noexcept {
    return inv.call<vise::Vec3>(natives::hash::GET_ENTITY_VELOCITY, ent, static_cast<int32_t>(-1));
}

// Binary-verified 1.0.2.1 6-zone body armour refill on CPedECS_C4B.
// NOTE: PED::SET_PED_ARMOUR (0x344739AAF8F29535) is a misnamed timer on CPedECS_C3E, NOT armour.
[[nodiscard]] float refill_ped_armour_6zone(const natives::Invoker& inv, vise::NativeHandle ped) noexcept {
    bool any_zone_had_max = false;
    for (int32_t zone = 0; zone < kArmourZoneCount; ++zone) {
        const float max_a = inv.call<float>(natives::hash::GET_PED_MAX_ARMOUR_BODY_PART, ped, zone);
        if (std::isfinite(max_a) && max_a > 0.0f) {
            inv.call<void>(natives::hash::FORCE_SET_PED_ARMOUR_ON_BODY_PART, ped, max_a, zone, false);
            any_zone_had_max = true;
        }
    }
    if (!any_zone_had_max) {
        for (int32_t zone = 0; zone < kArmourZoneCount; ++zone) {
            inv.call<void>(natives::hash::FORCE_SET_PED_ARMOUR_ON_BODY_PART, ped, 100.0f, zone, false);
        }
    }
    const float total = inv.call<float>(natives::hash::GET_PED_TOTAL_ARMOUR, ped);
    return (std::isfinite(total) && total > 0.0f) ? total : 0.0f;
}

struct WeaponKeyEntry {
    uint32_t key;
    const char* display;
    const char* category;
    uint32_t default_ammo;
};

// Verified GTA VI 1.0.2.1 32-bit weapon keys (validated via IS_WEAPON_VALID and
// granted individually via Scarlett's weapon inventory transaction).
constexpr std::array<WeaponKeyEntry, 106> kWeaponCatalog = {{
    // Pistols (8)
    {0x63701876u, "Duke 1922",                   "weap_cat_pistols",      120u},
    {0x29EB8AE0u, "Fairview Kalinga .50",        "weap_cat_pistols",      120u},
    {0xB46F4EFEu, "Girardi ES18",                "weap_cat_pistols",      150u},
    {0x362C337Eu, "Girardi ES9",                 "weap_cat_pistols",      120u},
    {0x5875B5DCu, "Klose K17",                   "weap_cat_pistols",      120u},
    {0x58A6DAA2u, "Klose K17 MCD",               "weap_cat_pistols",      150u},
    {0x9FCAD864u, "Schlamm DRX",                 "weap_cat_pistols",      120u},
    {0xA0F6D6A7u, "Scorpio Nipper .38",          "weap_cat_pistols",      120u},
    // Revolvers (5)
    {0x63900E61u, "Duke Mustang .357",           "weap_cat_revolvers",     90u},
    {0xB0942FB7u, "Hawk & Little .38",           "weap_cat_revolvers",     90u},
    {0x796A1F2Au, "Hawk & Little Morgan",        "weap_cat_revolvers",     90u},
    {0xA96D4140u, "Scorpio Akulus",              "weap_cat_revolvers",     90u},
    {0x40C2BFB8u, "Wortham WCR1",                "weap_cat_revolvers",     90u},
    // SMGs (8)
    {0x78F78BADu, "AdB PD-90",                   "weap_cat_smgs",         250u},
    {0x5EA6E528u, "BZI Vatra",                   "weap_cat_smgs",         250u},
    {0x3B209582u, "Deever Tech DSG",             "weap_cat_smgs",         250u},
    {0x42A2194Au, "Schlamm DW-9",                "weap_cat_smgs",         250u},
    {0x9B877501u, "Vom Feuer VF5",               "weap_cat_smgs",         250u},
    {0xEDDA1BF8u, "Vom Feuer VF5C",              "weap_cat_smgs",         250u},
    {0x241C85A2u, "Wortham W-10",                "weap_cat_smgs",         250u},
    {0x817F229Bu, "Zhang Wu Type 9",             "weap_cat_smgs",         250u},
    // Shotguns (11)
    {0x73C0E6BDu, "Fortune & Son Gorse 425",     "weap_cat_shotguns",      80u},
    {0xF238661Cu, "Fortune & Son Moreland 850",  "weap_cat_shotguns",      80u},
    {0x2E40179Cu, "Girardi AZ1200",              "weap_cat_shotguns",      80u},
    {0xA4C51AAEu, "Girardi Super400",            "weap_cat_shotguns",      80u},
    {0x218CBD7Du, "Girardi Verro",               "weap_cat_shotguns",      80u},
    {0x8A47693Cu, "Goodwin Comshot 12",          "weap_cat_shotguns",      80u},
    {0x62315124u, "Kozlov KVGA-12",              "weap_cat_shotguns",      80u},
    {0x6EE185ACu, "Mason & Keen Longshot",       "weap_cat_shotguns",      80u},
    {0xDD26FA33u, "Mason & Keen Shortstraw",     "weap_cat_shotguns",      80u},
    {0x3A7F4DE1u, "Shrewsbury Drifter",          "weap_cat_shotguns",      80u},
    {0xF6A49C8Cu, "Shrewsbury Hobo",             "weap_cat_shotguns",      80u},
    // Assault & Tactical Rifles (11)
    {0xD20C3144u, "AdB FRA",                     "weap_cat_rifles",       240u},
    {0x298D4E30u, "Duke 556",                    "weap_cat_rifles",       240u},
    {0x1CDD313Eu, "Hillinger Heathen",           "weap_cat_rifles",       240u},
    {0x01B42DD9u, "Kozlov Hind",                 "weap_cat_rifles",       240u},
    {0x5DD5E66Du, "Kozlov KZ-59",                "weap_cat_rifles",       240u},
    {0xB371B958u, "Vom Feuer VF-G1",             "weap_cat_rifles",       240u},
    {0xE685E32Fu, "Hawk & Little Mediator",      "weap_cat_rifles",       180u},
    {0xACBF3E81u, "Hillinger M306",              "weap_cat_rifles",       180u},
    {0xCF339C0Du, "Hillinger M306 TMR",          "weap_cat_rifles",       180u},
    {0x77080F3Eu, "Wortham W-14",                "weap_cat_rifles",       180u},
    {0x5694B416u, "Wortham W-22",                "weap_cat_rifles",       180u},
    // Snipers (5)
    {0xF6F083A9u, "Fairview FF-50",              "weap_cat_snipers",       60u},
    {0x2F824957u, "Fairview FF-SR",              "weap_cat_snipers",       60u},
    {0x13A8DC79u, "Fortune & Son Laird 350",     "weap_cat_snipers",       60u},
    {0x3DB03763u, "Shrewsbury SM-69",            "weap_cat_snipers",       60u},
    {0xC4E9D4EDu, "Shrewsbury SMS-01",           "weap_cat_snipers",       60u},
    // Heavy, LMGs & Launchers (8)
    {0xD1882243u, "AdB M350 Combat MG",          "weap_cat_heavy",        300u},
    {0xF2FB85F4u, "Goodwin LMG 6",               "weap_cat_heavy",        300u},
    {0x9C7767FEu, "Arras Bullhead",              "weap_cat_heavy",         20u},
    {0x7115D13Au, "Deever Tech GLR40",           "weap_cat_heavy",         20u},
    {0x1FEF3CBDu, "Hauners H-AT RPG",            "weap_cat_heavy",         20u},
    {0x9A605B86u, "Hillinger Boomer",            "weap_cat_heavy",         20u},
    {0xCECD88ABu, "Arras Flasher",               "weap_cat_heavy",         25u},
    {0xF591E1D5u, "Coil Shocker",                "weap_cat_heavy",         25u},
    // Explosives (4)
    {0x82ACE2D4u, "Flash Grenade",               "weap_cat_explosives",    10u},
    {0xC24E18BFu, "Frag Grenade",                "weap_cat_explosives",    10u},
    {0x517AB3F0u, "Molotov",                     "weap_cat_explosives",    10u},
    {0x25EAE03Cu, "Sticky Bomb",                 "weap_cat_explosives",    10u},
    // Melee (28)
    {0xA856495Au, "Aluminum Bat",                "weap_cat_melee",          1u},
    {0x29E48687u, "Baseball Bat",                "weap_cat_melee",          1u},
    {0x304358EDu, "Baton",                       "weap_cat_melee",          1u},
    {0xE9578D10u, "Brass Knuckles",              "weap_cat_melee",          1u},
    {0x8D6185FCu, "Bushcraft Knife",             "weap_cat_melee",          1u},
    {0x98E79C22u, "Chef's Knife",                "weap_cat_melee",          1u},
    {0xF59F9D17u, "Claw Hammer",                 "weap_cat_melee",          1u},
    {0xD5B28DE0u, "Cleaver",                     "weap_cat_melee",          1u},
    {0x92B24A47u, "Club Hammer",                 "weap_cat_melee",          1u},
    {0x4969611Cu, "Combat Knife",                "weap_cat_melee",          1u},
    {0xD39BACD9u, "Crowbar",                     "weap_cat_melee",          1u},
    {0xEC26DA4Au, "Diving Knife",                "weap_cat_melee",          1u},
    {0xBB98E9A9u, "EDC Knife",                   "weap_cat_melee",          1u},
    {0x1F1A340Cu, "Fillet Knife",                "weap_cat_melee",          1u},
    {0x6B992EEEu, "Hunting Knife",               "weap_cat_melee",          1u},
    {0xED6E6008u, "Machete",                     "weap_cat_melee",          1u},
    {0x72E7B75Cu, "Mallet",                      "weap_cat_melee",          1u},
    {0x2EDAFB4Bu, "Pipe",                        "weap_cat_melee",          1u},
    {0xDC972F17u, "Pipe Wrench",                 "weap_cat_melee",          1u},
    {0x25DCBACCu, "Pool Cue",                    "weap_cat_melee",          1u},
    {0xFB1F3128u, "Shovel",                      "weap_cat_melee",          1u},
    {0x027DF103u, "Sledgehammer",                "weap_cat_melee",          1u},
    {0x44B3E022u, "Spade",                       "weap_cat_melee",          1u},
    {0xA17B7528u, "Survival Knife",              "weap_cat_melee",          1u},
    {0x3DEF9F33u, "Switchblade",                 "weap_cat_melee",          1u},
    {0xC64CC482u, "Torque Wrench",               "weap_cat_melee",          1u},
    {0x8A545EC9u, "Vegetable Knife",             "weap_cat_melee",          1u},
    {0x6531E559u, "Wrench",                      "weap_cat_melee",          1u},
    // Tools & Sports (18)
    {0x9B1C613Cu, "Binoculars",                  "weap_cat_tools_sports",   1u},
    {0xA6023444u, "Camera",                      "weap_cat_tools_sports",   1u},
    {0xCCCA787Du, "Fishing Rod",                 "weap_cat_tools_sports",   1u},
    {0xEBA4BBDEu, "Flashlight",                  "weap_cat_tools_sports",   1u},
    {0xA2FB1CAEu, "Gas Can",                     "weap_cat_tools_sports", 100u},
    {0xD17E2826u, "Metal Detector",              "weap_cat_tools_sports",   1u},
    {0x665A20B5u, "Basketball",                  "weap_cat_tools_sports",   1u},
    {0x0208AC5Fu, "Driver",                      "weap_cat_tools_sports",   1u},
    {0xB77A8708u, "Easter Egg",                  "weap_cat_tools_sports",   1u},
    {0x300AEA9Fu, "Football",                    "weap_cat_tools_sports",   1u},
    {0x2B14D923u, "Iron",                        "weap_cat_tools_sports",   1u},
    {0x9BFBEA47u, "Mini Football",               "weap_cat_tools_sports",   1u},
    {0x74FBF8D2u, "Mini Putter",                 "weap_cat_tools_sports",   1u},
    {0x1D1EABBBu, "Putter",                      "weap_cat_tools_sports",   1u},
    {0x7B806ACEu, "Tennis Racket",               "weap_cat_tools_sports",   1u},
    {0xC35C9BF1u, "Volleyball",                  "weap_cat_tools_sports",   1u},
    {0x6D3C24F6u, "Wedge",                       "weap_cat_tools_sports",   1u},
    {0x48281305u, "Wheee Disc",                  "weap_cat_tools_sports",   1u},
}};

constexpr std::array<const char*, 14> kBeaufortLabels = {{
    "Auto",
    "0 Glassy Calm",
    "1 Light Air",
    "2 Light Breeze",
    "3 Gentle",
    "4 Moderate",
    "5 Fresh",
    "6 Strong",
    "7 Near Gale",
    "8 Gale",
    "9 Strong Gale",
    "10 Storm",
    "11 Violent",
    "12 Hurricane",
}};

[[nodiscard]] const char* beaufort_label(int scale) noexcept {
    const int idx = std::clamp(scale + 1, 0, static_cast<int>(kBeaufortLabels.size()) - 1);
    return kBeaufortLabels[static_cast<size_t>(idx)];
}

struct TimecyclePreset {
    const char* name;
    const char* display;
};

constexpr std::array<TimecyclePreset, 7> kTimecyclePresets = {{
    {"uw_tc_mod",        "Underwater Tint"},
    {"underwater",       "Deep Underwater"},
    {"PhotoMode",        "Photo Mode"},
    {"Binoculars",       "Binoculars"},
    {"drunk",            "Drunk Haze"},
    {"player_healthlow", "Low Health"},
    {"damage",           "Damage Flash"},
}};

constexpr uint32_t kDefaultScriptedCameraHash = 0x019286A9u; // joaat32("DEFAULT_SCRIPTED_CAMERA")
constexpr uint32_t kDefaultAnimatedCameraHash = 0x397ED48Cu; // joaat32("DEFAULT_ANIMATED_CAMERA"), binary-verified .text:0x04A1DEAF

constexpr std::array<int, 4> kToggleKeyVks = {
    VK_F4,
    VK_INSERT,
    VK_F5,
    VK_HOME,
};

[[nodiscard]] bool handles_equal(vise::NativeHandle a, vise::NativeHandle b) noexcept {
    return a.lo == b.lo && a.hi == b.hi;
}

void park_story_protagonist(const natives::Invoker& inv, vise::NativeHandle ped) {
    if (!inv.ready() || !ped.valid()) {
        return;
    }
    inv.call<void>(natives::hash::CLEAR_PED_TASKS_IMMEDIATELY, ped, false, false);
    inv.call<void>(natives::hash::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS, ped, true);
    inv.call<void>(natives::hash::FREEZE_ENTITY_POSITION, ped, true);
    inv.call<void>(natives::hash::SET_ENTITY_INVINCIBLE, ped, true);
    inv.call<void>(natives::hash::SET_ENTITY_COLLISION, ped, false, false, false);
    (void)scarlett::set_entity_visibility_safe(inv, ped, false);
    inv.call<void>(natives::hash::SET_ENTITY_VISIBLE, ped, false);
}

void unpark_story_protagonist(const natives::Invoker& inv, vise::NativeHandle ped) {
    if (!inv.ready() || !ped.valid()) {
        return;
    }
    const int32_t cur_tid = inv.call<int32_t>(natives::hash::GET_ID_OF_THIS_THREAD);
    (void)scarlett::clear_ped_script_lock(ped, scarlett::PedLockKind::Freeze, false, 0, cur_tid, true);
    (void)scarlett::clear_ped_script_lock(ped, scarlett::PedLockKind::Collision, false, 0, cur_tid, true);
    inv.call<void>(natives::hash::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS, ped, false);
    inv.call<void>(natives::hash::FREEZE_ENTITY_POSITION, ped, false);
    inv.call<void>(natives::hash::SET_ENTITY_INVINCIBLE, ped, false);
    inv.call<void>(natives::hash::SET_ENTITY_COLLISION, ped, true, true, false);
    (void)scarlett::set_entity_visibility_safe(inv, ped, true);
}

void delete_replaced_morph_ped(const natives::Invoker& inv, vise::NativeHandle ped) {
    if (!inv.ready() || !ped.valid()) {
        return;
    }
    if (!inv.call<bool>(natives::hash::DOES_ENTITY_EXIST, ped)) {
        return;
    }
    inv.call<void>(natives::hash::CLEAR_PED_TASKS_IMMEDIATELY, ped, false, false);
    inv.call<void>(natives::hash::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS, ped, true);
    inv.call<void>(natives::hash::FREEZE_ENTITY_POSITION, ped, true);
    inv.call<void>(natives::hash::SET_ENTITY_INVINCIBLE, ped, true);
    inv.call<void>(natives::hash::SET_ENTITY_AS_MISSION_ENTITY, ped, true, true);
    natives::AlignedHandle aligned(ped);
    inv.call<void>(natives::hash::DELETE_PED, &aligned);
    if (inv.call<bool>(natives::hash::DOES_ENTITY_EXIST, ped)) {
        inv.call<void>(natives::hash::DELETE_ENTITY_DEFERRED, ped);
    }
}

[[nodiscard]] bool finite_vec3(vise::Vec3 v) noexcept {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

[[nodiscard]] bool key_down(int vk) noexcept {
    if (vk <= 0 || vk > 255) {
        return false;
    }
    return (GetAsyncKeyState(vk) & 0x8000) != 0;
}

// Scarlett's GET_GAMEPLAY_CAM_ROT(2) returns Euler angles in RADIANS.
[[nodiscard]] vise::Vec3 cam_rot_rad_to_forward(vise::Vec3 rot_rad) noexcept {
    const float cos_x = std::cos(rot_rad.x);
    return {
        -std::sin(rot_rad.z) * cos_x,
         std::cos(rot_rad.z) * cos_x,
         std::sin(rot_rad.x),
    };
}

[[nodiscard]] std::string friendly_weather_label(uint32_t hash) {
    struct KnownWeather {
        const char* key;
        const char* label;
    };
    static constexpr std::array<KnownWeather, 19> kKnown = {{
        {"sun",          "Sun"},
        {"sunny",        "Sunny"},
        {"clear",        "Clear"},
        {"extrasunny",   "Extra Sunny"},
        {"clouds",       "Clouds"},
        {"cloudy",       "Cloudy"},
        {"overcast",     "Overcast"},
        {"rain",         "Rain"},
        {"drizzle",      "Drizzle"},
        {"hail",         "Hail"},
        {"thunder",      "Thunder"},
        {"thunderstorm", "Thunderstorm"},
        {"wind",         "Wind"},
        {"fog",          "Fog"},
        {"foggy",        "Foggy"},
        {"misty",        "Misty"},
        {"hurricane",    "Hurricane"},
        {"smog",         "Smog"},
        {"snow",         "Snow"},
    }};
    for (const auto& k : kKnown) {
        if (natives::joaat32(k.key) == hash) {
            return k.label;
        }
    }
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "Weather 0x%08X", hash);
    return buf;
}

std::string format_cash(int64_t amount) {
    std::string raw = std::to_string(amount < 0 ? -amount : amount);
    std::string out;
    out.reserve(raw.size() + raw.size() / 3u + 2u);
    if (amount < 0) {
        out.push_back('-');
    }
    out.push_back('$');
    const size_t n = raw.size();
    for (size_t i = 0; i < n; ++i) {
        if (i > 0 && ((n - i) % 3u) == 0u) {
            out.push_back(',');
        }
        out.push_back(raw[i]);
    }
    return out;
}

std::string format_engine_rpm(float rpm) {
    if (!std::isfinite(rpm) || rpm < 0.0f) {
        return "N/A";
    }
    const int rpm_int = static_cast<int>(std::round(std::clamp(rpm, 0.0f, 30000.0f)));
    char buf[32]{};
    if (rpm_int >= 1000) {
        std::snprintf(buf, sizeof(buf), "%d,%03d RPM", rpm_int / 1000, rpm_int % 1000);
    } else {
        std::snprintf(buf, sizeof(buf), "%d RPM", rpm_int);
    }
    return buf;
}

struct TrainerRuntimeExt {
    vise::NativeHandle noclip_entity{};
    vise::NativeHandle invisible_ped{};
    vise::NativeHandle invisible_veh{};
    vise::NativeHandle no_gravity_ped{};
    vise::NativeHandle no_gravity_veh{};
    vise::NativeHandle god_mode_ped{};
    vise::NativeHandle god_mode_veh{};
    vise::NativeHandle no_critical_hits_ped{};
    vise::NativeHandle no_ragdoll_ped{};
    vise::NativeHandle inf_stamina_ped{};
    vise::NativeHandle never_drown_ped{};
    vise::NativeHandle inf_ammo_ped{};
    vise::NativeHandle no_reload_ped{};
    vise::NativeHandle damage_mod_ped{};
    int32_t longarm_limit_inv_id = -1;
    int longarm_limit_applied = kMinLongarmCarryLimit;
    vise::NativeHandle proofs_ped{};
    vise::NativeHandle fast_run_ped{};
    bool fast_run_scripted = false;
    vise::NativeHandle top_speed_veh{};
    vise::NativeHandle burnout_veh{};
    vise::NativeHandle inf_fuel_veh{};
    vise::NativeHandle hazards_veh{};
    vise::NativeHandle light_override_veh{};
    uint32_t light_override_mask = 0u;
    vise::NativeHandle seatbelt_ped{};
    vise::NativeHandle prevent_auto_shuffle_ped{};
    vise::NativeHandle crimes_no_stars_ped{};
    vise::NativeHandle police_ignore_ped{};
    vise::NativeHandle everyone_ignore_ped{};

    void clear_all() noexcept {
        *this = TrainerRuntimeExt{};
    }

    void clear_vehicle_refs(vise::NativeHandle veh) noexcept {
        if (!veh.valid()) {
            return;
        }
        if (handles_equal(noclip_entity, veh)) noclip_entity = {};
        if (handles_equal(invisible_veh, veh)) invisible_veh = {};
        if (handles_equal(no_gravity_veh, veh)) no_gravity_veh = {};
        if (handles_equal(god_mode_veh, veh)) god_mode_veh = {};
        if (handles_equal(top_speed_veh, veh)) top_speed_veh = {};
        if (handles_equal(burnout_veh, veh)) burnout_veh = {};
        if (handles_equal(inf_fuel_veh, veh)) inf_fuel_veh = {};
        if (handles_equal(hazards_veh, veh)) hazards_veh = {};
        if (handles_equal(light_override_veh, veh)) {
            light_override_veh = {};
            light_override_mask = 0u;
        }
    }
};

std::mutex g_trainer_ext_mutex;
std::unordered_map<const Trainer*, std::unique_ptr<TrainerRuntimeExt>> g_trainer_exts;

TrainerRuntimeExt& runtime_ext(const Trainer* self) {
    std::lock_guard<std::mutex> lk(g_trainer_ext_mutex);
    auto& slot = g_trainer_exts[self];
    if (!slot) {
        slot = std::make_unique<TrainerRuntimeExt>();
    }
    return *slot;
}

void reset_runtime_ext(const Trainer* self) {
    std::lock_guard<std::mutex> lk(g_trainer_ext_mutex);
    auto it = g_trainer_exts.find(self);
    if (it != g_trainer_exts.end() && it->second) {
        it->second->clear_all();
    }
}

void erase_runtime_ext(const Trainer* self) {
    std::lock_guard<std::mutex> lk(g_trainer_ext_mutex);
    g_trainer_exts.erase(self);
}

// Binary-verified 1.0.2.1 ENTITY::IS_ENTITY_DEAD (2 -> 1: Entity -> bool).
constexpr uint64_t kHashIsEntityDead = 0x18AFB44582A4E077ULL;

[[nodiscard]] bool is_ped_dead_safe(const natives::Invoker& inv, vise::NativeHandle ped) noexcept {
    if (!inv.ready() || !ped.valid()) {
        return false;
    }
    {
        vise::NativeCall nc{};
        nc.push_handle(ped);
        if (inv.call_raw(kHashIsEntityDead, nc) && nc.ctx.return_count >= 1u && nc.return_bool()) {
            return true;
        }
    }
    {
        vise::NativeCall nc{};
        nc.push_handle(ped);
        if (inv.call_raw(natives::hash::GET_ENTITY_HEALTH, nc) && nc.ctx.return_count >= 1u) {
            if (nc.return_i32() <= 0) {
                return true;
            }
        }
    }
    return false;
}

// Maps GTA VI 1.0.2.1 story protagonist model hashes to their PersChar hash (0 if not a protagonist).
[[nodiscard]] uint32_t story_protagonist_perschar_for_model(uint64_t model_hash64) noexcept {
    if (model_hash64 == 0u) {
        return 0u;
    }
    static const uint64_t kStoryJasonModelHash = natives::model_hash64("player_story000_00");
    static const uint64_t kStoryLuciaModelHash = natives::model_hash64("player_story001_00");
    constexpr uint64_t kPlayerJasonModelHash   = 0xB7431D4F0C0A634FULL; // player_jason
    constexpr uint64_t kPlayerLuciaModelHash   = 0xA6B910D64A400959ULL; // player_lucia
    if (model_hash64 == kStoryJasonModelHash || model_hash64 == kPlayerJasonModelHash) {
        return scarlett::kPersCharJason;
    }
    if (model_hash64 == kStoryLuciaModelHash || model_hash64 == kPlayerLuciaModelHash) {
        return scarlett::kPersCharLucia;
    }
    return 0u;
}

bool restore_entity_noclip_state(const natives::Invoker& inv,
                                 vise::NativeHandle ent,
                                 bool is_ped = false,
                                 bool safe_lift_from_geometry = true,
                                 bool has_owner_tid = false,
                                 int32_t owner_tid = 0,
                                 bool drain_script_locks = false) noexcept {
    if (!inv.ready() || !ent.valid() || !inv.call<bool>(natives::hash::DOES_ENTITY_EXIST, ent)) {
        return false;
    }
    if (safe_lift_from_geometry) {
        // Lift the entity cleanly above any intersecting roof/floor surface BEFORE re-enabling
        // collision so RAGE9's physics collider never resolves deep leg/hull penetration on exit.
        const auto cur = inv.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, ent, true);
        if (std::isfinite(cur.x) && std::isfinite(cur.y) && std::isfinite(cur.z)) {
            const vise::Vec3 probe{cur.x, cur.y, cur.z + 2.2f};
            natives::AlignedVec3 normal{};
            float gz = 0.0f;
            if (inv.call<bool>(natives::hash::GET_GROUND_Z_AND_NORMAL, probe, &gz, &normal) &&
                std::isfinite(gz) && gz > -150.0f &&
                gz >= (cur.z - 0.15f) && gz <= (cur.z + 1.95f)) {
                const vise::Vec3 safe_pos{cur.x, cur.y, gz + (is_ped ? 1.05f : 1.35f)};
                inv.call<void>(natives::hash::SET_ENTITY_COORDS_NO_OFFSET,
                               ent, safe_pos, false, false, false, 0.0f);
            }
        }
    }
    bool direct_unlocked = false;
    if (is_ped) {
        const int32_t cur_tid = inv.call<int32_t>(natives::hash::GET_ID_OF_THIS_THREAD);
        const bool col_ok = scarlett::clear_ped_script_lock(
            ent, scarlett::PedLockKind::Collision, has_owner_tid, owner_tid, cur_tid, drain_script_locks);
        const bool frz_ok = scarlett::clear_ped_script_lock(
            ent, scarlett::PedLockKind::Freeze, has_owner_tid, owner_tid, cur_tid, drain_script_locks);
        direct_unlocked = col_ok && frz_ok;
    }
    inv.call<void>(natives::hash::SET_ENTITY_COLLISION, ent, true, true, false);
    inv.call<void>(natives::hash::FREEZE_ENTITY_POSITION, ent, false);
    inv.call<void>(natives::hash::SET_ENTITY_DYNAMIC, ent, true);
    if (is_ped) {
        inv.call<void>(natives::hash::SET_ENTITY_HAS_GRAVITY, ent, true);
    } else {
        inv.call<void>(natives::hash::SET_VEHICLE_GRAVITY, ent, true);
        inv.call<void>(natives::hash::ACTIVATE_PHYSICS, ent);
    }
    const vise::Vec3 wake_vel = safe_lift_from_geometry
                                    ? vise::Vec3{0.0f, 0.0f, -0.05f}
                                    : vise::Vec3{0.0f, 0.0f, 0.0f};
    inv.call<void>(natives::hash::SET_ENTITY_VELOCITY, ent, wake_vel);
    return direct_unlocked;
}

void restore_ped_visibility_state(const natives::Invoker& inv, vise::NativeHandle ped) noexcept {
    if (!inv.ready() || !ped.valid() || !inv.call<bool>(natives::hash::DOES_ENTITY_EXIST, ped)) {
        return;
    }
    (void)scarlett::set_entity_visibility_safe(inv, ped, true);
    inv.call<void>(natives::hash::RESET_ENTITY_ALPHA, ped);
}

void restore_ped_gravity_state(const natives::Invoker& inv, vise::NativeHandle ped) noexcept {
    if (!inv.ready() || !ped.valid() || !inv.call<bool>(natives::hash::DOES_ENTITY_EXIST, ped)) {
        return;
    }
    inv.call<void>(natives::hash::SET_ENTITY_HAS_GRAVITY, ped, true);
}

void restore_veh_gravity_state(const natives::Invoker& inv, vise::NativeHandle veh) noexcept {
    if (!inv.ready() || !veh.valid() || !inv.call<bool>(natives::hash::DOES_ENTITY_EXIST, veh)) {
        return;
    }
    inv.call<void>(natives::hash::SET_VEHICLE_GRAVITY, veh, true);
}

void restore_veh_visibility_state(const natives::Invoker& inv, vise::NativeHandle veh) noexcept {
    if (!inv.ready() || !veh.valid() || !inv.call<bool>(natives::hash::DOES_ENTITY_EXIST, veh)) {
        return;
    }
    inv.call<void>(natives::hash::RESET_ENTITY_ALPHA, veh);
}

constexpr const char* kViseMenuBuildInfo = "vise-menu 1.0.0 (GTA VI 1.0.2.1)";

[[nodiscard]] std::string lookup_vehicle_display_name(uint64_t model_hash) {
    if (model_hash == 0u) {
        return {};
    }
    for (const auto& entry : kVehicleCatalog) {
        if (entry.expected_mm3_lo64 == model_hash) {
            return entry.display;
        }
    }
    return {};
}

[[nodiscard]] float normalize_heading_deg(float heading_rad) noexcept {
    if (!std::isfinite(heading_rad)) {
        return 0.0f;
    }
    const float deg = heading_rad * (180.0f / kPi);
    float norm = std::fmod(deg, 360.0f);
    if (norm < 0.0f) {
        norm += 360.0f;
    }
    if (norm >= 360.0f || !std::isfinite(norm)) {
        norm = 0.0f;
    }
    return norm;
}

[[nodiscard]] std::string format_radio_hash(uint32_t hash) {
    if (hash == 0u || hash == scarlett::kRadioStationOffHash) {
        return "OFF";
    }
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "0x%08X", hash);
    return buf;
}

[[nodiscard]] std::vector<VehiclePreset> built_in_vehicle_presets() {
    return {
        {"Tempesta Track Spec",   "tempesta", "Pegassi Tempesta",    false, true, true,  1.50f, 3, true},
        {"APC Armored Spec",      "apc",      "Hauners APC",         true,  true, false, 1.25f, 2, true},
        {"Lazer Air Superiority", "lazer",    "Hauners P-996 LAZER", true,  true, false, 1.50f, 0, true},
    };
}

[[nodiscard]] std::string describe_vehicle_preset(const VehiclePreset& pr) {
    std::string out = pr.display_name + " [";
    bool first = true;
    auto add_tag = [&](const std::string& tag) {
        if (!first) out += ", ";
        out += tag;
        first = false;
    };
    if (pr.god_mode)          add_tag("God");
    if (pr.bulletproof_tyres) add_tag("BP Tyres");
    if (pr.nitrous)           add_tag("Nitrous");
    if (pr.top_speed_mult > 1.01f) {
        char buf[24]{};
        std::snprintf(buf, sizeof(buf), "%.2fx Top", static_cast<double>(pr.top_speed_mult));
        add_tag(buf);
    }
    if (pr.lights_mode == 1)  add_tag("Lights Off");
    if (pr.lights_mode == 2)  add_tag("Lights On");
    if (pr.lights_mode == 3)  add_tag("High Beams");
    if (first)                add_tag("Stock");
    out += "]";
    return out;
}

[[nodiscard]] int toggle_vk_to_index(int vk) noexcept {
    for (size_t i = 0; i < kToggleKeyVks.size(); ++i) {
        if (kToggleKeyVks[i] == vk) {
            return static_cast<int>(i);
        }
    }
    return 0;
}

MenuRow make_action(std::string label, std::string desc, std::function<void()> fn, std::string right_text = {}) {
    MenuRow r{};
    r.kind = RowKind::Action;
    r.label = std::move(label);
    r.description = std::move(desc);
    r.right_text = std::move(right_text);
    r.on_activate = std::move(fn);
    return r;
}

MenuRow make_submenu(std::string label, std::string desc, std::string target) {
    MenuRow r{};
    r.kind = RowKind::Submenu;
    r.label = std::move(label);
    r.description = std::move(desc);
    r.target_menu = std::move(target);
    return r;
}

MenuRow make_toggle(std::string label, std::string desc, bool val, std::function<void(bool)> fn) {
    MenuRow r{};
    r.kind = RowKind::Toggle;
    r.label = std::move(label);
    r.description = std::move(desc);
    r.bool_val = val;
    r.on_toggle = std::move(fn);
    return r;
}

MenuRow make_int_slider(std::string label, std::string desc, int val, int lo, int hi, int step,
                        std::function<void(int)> fn, std::function<void()> on_act = {},
                        std::string right_text = {}) {
    MenuRow r{};
    r.kind = RowKind::IntSlider;
    r.label = std::move(label);
    r.description = std::move(desc);
    r.right_text = std::move(right_text);
    r.int_val = val;
    r.int_min = lo;
    r.int_max = hi;
    r.int_step = step;
    r.on_int = std::move(fn);
    r.on_activate = std::move(on_act);
    return r;
}

MenuRow make_float_slider(std::string label, std::string desc, float val, float lo, float hi, float step,
                          std::string fmt, std::function<void(float)> fn) {
    MenuRow r{};
    r.kind = RowKind::FloatSlider;
    r.label = std::move(label);
    r.description = std::move(desc);
    r.float_val = val;
    r.float_min = lo;
    r.float_max = hi;
    r.float_step = step;
    r.float_fmt = std::move(fmt);
    r.on_float = std::move(fn);
    return r;
}

MenuRow make_choice(std::string label, std::string desc, std::vector<std::string> choices, int idx,
                    std::function<void(int)> fn) {
    MenuRow r{};
    r.kind = RowKind::Choice;
    r.label = std::move(label);
    r.description = std::move(desc);
    r.choices = std::move(choices);
    r.choice_index = idx;
    r.on_choice = std::move(fn);
    return r;
}

MenuRow make_section(std::string label) {
    MenuRow r{};
    r.kind = RowKind::SectionHeader;
    r.label = std::move(label);
    return r;
}

MenuRow make_search_trigger(std::string label, std::string desc) {
    MenuRow r{};
    r.kind = RowKind::SearchTrigger;
    r.label = std::move(label);
    r.description = std::move(desc);
    r.right_text = "/";
    return r;
}

MenuRow make_text_input(std::string label, std::string desc, std::string prompt,
                        std::function<void(const std::string&)> on_submit,
                        std::string right_text = "TYPE...") {
    MenuRow r{};
    r.kind = RowKind::TextInput;
    r.label = std::move(label);
    r.description = std::move(desc);
    r.input_prompt = std::move(prompt);
    r.right_text = std::move(right_text);
    r.on_text_submit = std::move(on_submit);
    return r;
}

bool parse_menu_suffix_index(std::string_view menu_id, std::string_view prefix, std::size_t& out_idx) noexcept {
    if (menu_id.size() <= prefix.size() || menu_id.compare(0u, prefix.size(), prefix) != 0) {
        return false;
    }
    const std::string_view num = menu_id.substr(prefix.size());
    std::size_t val = 0u;
    const auto res = std::from_chars(num.data(), num.data() + num.size(), val, 10);
    if (res.ec != std::errc{} || res.ptr != num.data() + num.size()) {
        return false;
    }
    out_idx = val;
    return true;
}

} // namespace

Trainer::Trainer() = default;

Trainer::~Trainer() {
    clear_crash_guard();
    erase_runtime_ext(this);
}

void Trainer::attach_host(const vise_host_api_v1* host) {
    host_ = host;
    inv_.bind(host);
    shutting_down_.store(false, std::memory_order_release);
    logged_first_live_tick_ = false;
    uptime_seconds_ = 0.0;
    prev_inf_ammo_ = false;
    prev_no_reload_ = false;
    prev_explosive_ammo_ = false;
    prev_fire_ammo_ = false;
    prev_damage_mod_ = false;
    longarm_limit_modified_ = false;
    last_veh_density_cap_ = 1.0f;
    hud_clock_timer_ = 15.0;
    diag_last_veh_ = {};
    prev_veh_invisible_ = false;
    veh_rainbow_timer_ = 0.0;
    veh_rainbow_index_ = 0u;
    cached_paint_catalog_.clear();
    reset_runtime_ext(this);
    load_favorites();
    load_saved_locations();
    load_loadouts();
}

void Trainer::detach_host() {
    shutting_down_.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(queue_mutex_);
        action_queue_.clear();
    }
    pending_spawn_ = {};
    pending_weapon_ = {};
    pending_tp_ = {};
    nitrous_ = {};
    noclip_target_ = {};
    noclip_pos_ = {};
    noclip_last_set_pos_ = {};
    noclip_has_pos_ = false;
    noclip_force_release_ = false;
    noclip_release_ticks_ = 0;
    noclip_lock_has_tid_ = false;
    noclip_lock_thread_id_ = 0;
    noclip_locked_ent_ = {};
    noclip_locked_is_ped_ = false;
    noclip_unlock_elapsed_sec_ = 0.0;
    noclip_land_ent_ = {};
    noclip_land_ped_ = {};
    noclip_land_grace_sec_ = 0.0;
    freecam_handle_ = -1;
    freecam_pos_ = {};
    freecam_rot_ = {};
    prev_freecam_ = false;
    freecam_has_state_ = false;
    freecam_frozen_ent_ = {};
    freecam_lock_has_tid_ = false;
    freecam_lock_tid_ = 0;
    scarlett::firstperson_native_shutdown();
    fp_cam_handle_ = -1;
    prev_first_person_ = false;
    fp_using_script_cam_ = false;
    last_fp_fov_ = 75.0f;
    fp_clock_sec_ = 0.0;
    keep_area_clear_timer_ = 0.0;
    carry_rt_ = {};
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        carry_.active = false;
        carry_.is_vehicle = false;
    }
    last_veh_handle_ = {};
    last_spawned_veh_ = {};
    diag_last_veh_ = {};
    original_protagonist_ped_ = {};
    original_protagonist_model_hash_ = 0u;
    original_protagonist_perschar_hash_ = 0u;
    original_protagonist_hidden_ = false;
    morphed_temp_peds_.clear();
    orig_ms_per_game_minute_.reset();
    orig_weather_.reset();
    prev_inf_ammo_ = false;
    prev_no_reload_ = false;
    prev_explosive_ammo_ = false;
    prev_fire_ammo_ = false;
    prev_damage_mod_ = false;
    longarm_limit_modified_ = false;
    last_veh_density_cap_ = 1.0f;
    prev_hk_noclip_down_ = false;
    prev_hk_freecam_down_ = false;
    prev_hk_waypoint_down_ = false;
    prev_hk_heal_down_ = false;
    prev_hk_firstperson_down_ = false;
    reset_runtime_ext(this);
    inv_.bind(nullptr);
    host_ = nullptr;
    clear_crash_guard();
}

void Trainer::set_toast_sink(std::function<void(std::string)> sink) {
    std::lock_guard<std::mutex> lk(sink_mutex_);
    toast_sink_ = std::move(sink);
}

void Trainer::set_settings_sink(std::function<void(const MenuSettings&)> sink) {
    std::lock_guard<std::mutex> lk(sink_mutex_);
    settings_sink_ = std::move(sink);
}

void Trainer::enqueue(std::function<void()> fn) {
    if (shutting_down_.load(std::memory_order_acquire)) {
        return;
    }
    std::lock_guard<std::mutex> lk(queue_mutex_);
    action_queue_.push_back(std::move(fn));
}

void Trainer::log(vise_log_level_t level, const std::string& msg) const {
    if (host_ != nullptr) {
        vise::Host(host_).log(level, msg);
    }
}

void Trainer::notify(std::string msg) {
    log(VISE_LOG_INFO, "[vise-menu] " + msg);
    std::function<void(std::string)> sink;
    {
        std::lock_guard<std::mutex> lk(sink_mutex_);
        sink = toast_sink_;
    }
    if (sink) {
        sink(std::move(msg));
    }
}

bool Trainer::is_game_foreground() const noexcept {
    HWND fg = GetForegroundWindow();
    if (fg == nullptr || !IsWindowVisible(fg) || IsIconic(fg)) {
        return false;
    }
    DWORD fg_pid = 0;
    GetWindowThreadProcessId(fg, &fg_pid);
    return fg_pid != 0u && fg_pid == GetCurrentProcessId();
}

vise::NativeHandle Trainer::get_player_ped() const noexcept {
    if (!inv_.ready()) {
        return {};
    }
    auto ped = inv_.call<vise::NativeHandle>(natives::hash::GET_PLAYER_PED, static_cast<int32_t>(0));
    if (!ped.valid()) {
        ped = inv_.call<vise::NativeHandle>(natives::hash::PLAYER_PED_ID);
    }
    if (!ped.valid() || !inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ped)) {
        return {};
    }
    return ped;
}

vise::NativeHandle Trainer::get_player_vehicle(vise::NativeHandle ped) const noexcept {
    if (!inv_.ready() || !ped.valid()) {
        return {};
    }
    const auto veh = inv_.call<vise::NativeHandle>(natives::hash::GET_VEHICLE_PED_IS_USING, ped, false);
    if (!veh.valid() || !inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, veh)) {
        return {};
    }
    return veh;
}

vise::NativeHandle Trainer::get_move_target(vise::NativeHandle ped) const noexcept {
    const auto veh = get_player_vehicle(ped);
    return veh.valid() ? veh : ped;
}

void Trainer::on_script_tick(double dt_seconds) {
    if (shutting_down_.load(std::memory_order_acquire)) {
        return;
    }
    const double dt = std::clamp(dt_seconds, 0.0, 0.25);
    uptime_seconds_ += dt;
    if (crash_guard_active_ && uptime_seconds_ >= 60.0) {
        clear_crash_guard();
    }

    ext_json_sync_timer_ += dt;
    if (ext_json_sync_timer_ >= 1.0) {
        ext_json_sync_timer_ = 0.0;
        (void)extension_registry().sync_json_bridge(false);
    }

    if (inv_.ready()) {
        poll_quick_hotkeys();
    }

    std::deque<std::function<void()>> pending;
    {
        std::lock_guard<std::mutex> lk(queue_mutex_);
        pending.swap(action_queue_);
    }

    if (!inv_.ready()) {
        std::lock_guard<std::mutex> hlk(hud_mutex_);
        hud_.natives_ready = false;
        hud_.in_vehicle = false;
        hud_.noclip_active = false;
        diag_.natives_ready = false;
        diag_.in_vehicle = false;
        return;
    }

    for (auto& fn : pending) {
        if (fn) {
            fn();
        }
    }

    // PersChar despawn/respawn phases operate on pending_wardrobe_op_.perschar while the
    // protagonist ped is despawned, so they must advance before the !ped.valid() early return.
    bool wardrobe_perschar_advanced = false;
    if (pending_wardrobe_op_.phase == WardrobeOpPhase::WaitingPersCharDespawn ||
        pending_wardrobe_op_.phase == WardrobeOpPhase::WaitingPersCharRespawn) {
        advance_wardrobe_op(vise::NativeHandle{}, dt);
        wardrobe_perschar_advanced = true;
    }

    const auto ped = get_player_ped();
    advance_outfit_strip(ped, dt);
    if (!ped.valid()) {
        const double safe_dt = (std::isfinite(dt) && dt > 0.0) ? dt : 0.0;
        auto expire_pending = [&](auto& pending, auto idle_phase) {
            if (pending.phase != idle_phase) {
                pending.elapsed_sec += safe_dt;
                if (pending.elapsed_sec > 8.0) {
                    if (pending.model_hash != 0u) {
                        inv_.call<void>(natives::hash::SET_MODEL_AS_NO_LONGER_NEEDED, pending.model_hash);
                    }
                    pending = {};
                }
            }
        };
        expire_pending(pending_spawn_, SpawnPhase::Idle);
        expire_pending(pending_obj_spawn_, ObjectSpawnPhase::Idle);
        expire_pending(pending_ped_morph_, PedMorphPhase::Idle);
        expire_pending(pending_bg_spawn_, BodyguardSpawnPhase::Idle);
        std::lock_guard<std::mutex> hlk(hud_mutex_);
        hud_.natives_ready = true;
        hud_.in_vehicle = false;
        diag_.natives_ready = true;
        diag_.in_vehicle = false;
        return;
    }

    if (!logged_first_live_tick_) {
        logged_first_live_tick_ = true;
        const auto pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, ped, true);
        const int32_t ch = inv_.call<int32_t>(natives::hash::GET_CLOCK_HOURS);
        const int32_t cm = inv_.call<int32_t>(natives::hash::GET_CLOCK_MINUTES);
        const uintptr_t gbase = scarlett::game_image_base();
        auto weathers = scarlett::read_loaded_weather_hashes();
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            cached_weather_hashes_ = weathers;
        }
        char buf[256]{};
        std::snprintf(buf, sizeof(buf),
                      "[vise-menu] live tick active: ped=(0x%llX,0x%llX) pos=(%.1f,%.1f,%.1f) clock=%02d:%02d base=0x%llX weathers=%zu",
                      static_cast<unsigned long long>(ped.lo),
                      static_cast<unsigned long long>(ped.hi),
                      pos.x, pos.y, pos.z, ch, cm,
                      static_cast<unsigned long long>(gbase),
                      weathers.size());
        log(VISE_LOG_INFO, buf);
    }

    advance_teleport(ped, dt);
    advance_vehicle_spawn(ped, dt);
    advance_weapon_acquire(ped, dt);
    advance_object_spawn(ped, dt);
    advance_ped_morph(ped, dt);
    advance_bodyguard_spawn(ped, dt);
    if (!wardrobe_perschar_advanced) {
        advance_wardrobe_op(ped, dt);
    }
    advance_cannon_vehicle(ped, dt);
    apply_self_tick(ped, dt);
    apply_camera_tick(ped, dt);
    apply_world_tick(dt);
    apply_population_tick(dt);
    apply_wanted_tick(ped);
    apply_vehicle_tick(ped, dt);
    apply_weapon_tick(ped, dt);
    apply_carry_tick(ped, dt);
    apply_bodyguards_tick(ped);
    apply_blips_tick();
    update_hud_snapshot(ped);
}

void Trainer::stop_noclip_unconditionally(vise::NativeHandle target, vise::NativeHandle ped) {
    auto& ext = runtime_ext(this);
    if (!inv_.ready()) {
        ext.noclip_entity = {};
        noclip_target_ = {};
        noclip_has_pos_ = false;
        noclip_release_ticks_ = 0;
        noclip_lock_has_tid_ = false;
        noclip_lock_thread_id_ = 0;
        noclip_locked_ent_ = {};
        noclip_locked_is_ped_ = false;
        noclip_unlock_elapsed_sec_ = 0.0;
        return;
    }

    std::array<vise::NativeHandle, 5> candidates{};
    std::size_t count = 0u;
    auto push_unique = [&](vise::NativeHandle ent) {
        if (!ent.valid()) {
            return;
        }
        for (std::size_t i = 0u; i < count; ++i) {
            if (handles_equal(candidates[i], ent)) {
                return;
            }
        }
        if (count < candidates.size()) {
            candidates[count++] = ent;
        }
    };

    const vise::NativeHandle tracked = ext.noclip_entity.valid() ? ext.noclip_entity : noclip_target_;
    push_unique(ext.noclip_entity);
    push_unique(noclip_target_);
    push_unique(target);
    push_unique(ped);
    if (ped.valid()) {
        push_unique(get_player_vehicle(ped));
    }

    bool ped_direct_unlocked = false;
    for (std::size_t i = 0u; i < count; ++i) {
        const bool is_ped = ped.valid() && handles_equal(candidates[i], ped);
        const bool direct = restore_entity_noclip_state(
            inv_,
            candidates[i],
            is_ped,
            /*safe_lift_from_geometry=*/true,
            noclip_lock_has_tid_,
            noclip_lock_thread_id_,
            /*drain_script_locks=*/is_ped);
        if (is_ped && direct) {
            ped_direct_unlocked = true;
        }
    }

    // On 1.0.2.1 peds, clear_ped_script_lock removes the exact (tid, 0x48391B87) entries from
    // LockTable::Remove (0x019D0A70) immediately on any script thread. Keep the thread-match
    // fallback only when running without the direct 1.0.2.1 lock-table path.
    const int32_t cur_tid = inv_.call<int32_t>(natives::hash::GET_ID_OF_THIS_THREAD);
    if (!noclip_lock_has_tid_ || !noclip_locked_is_ped_ || ped_direct_unlocked ||
        cur_tid == noclip_lock_thread_id_) {
        noclip_lock_has_tid_ = false;
        noclip_lock_thread_id_ = 0;
        noclip_locked_ent_ = {};
        noclip_locked_is_ped_ = false;
        noclip_unlock_elapsed_sec_ = 0.0;
    } else {
        noclip_unlock_elapsed_sec_ = 0.0;
    }

    noclip_land_ent_ = tracked.valid() ? tracked : target;
    noclip_land_ped_ = ped;
    noclip_land_grace_sec_ = 4.0;

    ext.noclip_entity = {};
    noclip_target_ = {};
    noclip_has_pos_ = false;
}

void Trainer::apply_noclip_tick(vise::NativeHandle ped, double dt) {
    auto& ext = runtime_ext(this);
    bool noclip_enabled = false;
    float noclip_speed = 35.0f;
    bool freecam_enabled = false;
    bool force_release = false;
    bool god_mode_on = false;
    bool veh_god_on = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        noclip_enabled = self_.noclip;
        noclip_speed = self_.noclip_speed;
        freecam_enabled = camera_.freecam;
        force_release = noclip_force_release_;
        noclip_force_release_ = false;
        god_mode_on = self_.god_mode;
        veh_god_on = vehicle_.god_mode;
    }

    const auto target = get_move_target(ped);

    // Enforce mutual exclusion between Noclip and Freecam so they never fight over FREEZE_ENTITY_POSITION.
    if (noclip_enabled && freecam_enabled) {
        if (prev_noclip_) {
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                self_.noclip = false;
            }
            noclip_enabled = false;
            force_release = true;
        } else {
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                camera_.freecam = false;
            }
            freecam_enabled = false;
            stop_freecam_unconditionally(ped);
        }
    }

    // If the player dies while in Noclip, cleanly disable Noclip and restore collision/freeze.
    if (noclip_enabled && is_ped_dead_safe(inv_, ped)) {
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            self_.noclip = false;
        }
        stop_noclip_unconditionally(target, ped);
        if (noclip_land_ent_.valid() &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, noclip_land_ent_)) {
            const bool is_player_ped = ped.valid() && handles_equal(noclip_land_ent_, ped);
            if ((is_player_ped && !god_mode_on) || (!is_player_ped && !veh_god_on)) {
                inv_.call<void>(natives::hash::SET_ENTITY_INVINCIBLE, noclip_land_ent_, false);
            }
        }
        if (noclip_land_ped_.valid() && !handles_equal(noclip_land_ped_, noclip_land_ent_) &&
            !god_mode_on &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, noclip_land_ped_)) {
            inv_.call<void>(natives::hash::SET_ENTITY_INVINCIBLE, noclip_land_ped_, false);
        }
        noclip_land_grace_sec_ = 0.0;
        noclip_land_ent_ = {};
        noclip_land_ped_ = {};
        prev_noclip_ = false;
        noclip_release_ticks_ = 3;
        notify("Noclip disabled (player died)");
        return;
    }

    if (!noclip_enabled) {
        if (prev_noclip_ || noclip_target_.valid() || ext.noclip_entity.valid() || force_release) {
            stop_noclip_unconditionally(target, ped);
            prev_noclip_ = false;
            noclip_release_ticks_ = freecam_enabled ? 0 : 3;
        } else if (noclip_lock_has_tid_ && noclip_locked_ent_.valid()) {
            // Fallback when direct 1.0.2.1 lock-table unlock was unavailable: wait for the owning
            // script thread (including tid == 0) to run SET_ENTITY_COLLISION(true).
            noclip_unlock_elapsed_sec_ += std::clamp(dt, 0.0, 0.25);
            const int32_t cur_tid = inv_.call<int32_t>(natives::hash::GET_ID_OF_THIS_THREAD);
            if (cur_tid == noclip_lock_thread_id_ || noclip_unlock_elapsed_sec_ >= 3.0) {
                (void)restore_entity_noclip_state(
                    inv_,
                    noclip_locked_ent_,
                    noclip_locked_is_ped_,
                    /*safe_lift_from_geometry=*/false,
                    noclip_lock_has_tid_,
                    noclip_lock_thread_id_,
                    /*drain_script_locks=*/noclip_locked_is_ped_);
                noclip_lock_has_tid_ = false;
                noclip_lock_thread_id_ = 0;
                noclip_locked_ent_ = {};
                noclip_locked_is_ped_ = false;
                noclip_unlock_elapsed_sec_ = 0.0;
            }
        } else if (noclip_release_ticks_ > 0) {
            if (freecam_enabled) {
                noclip_release_ticks_ = 0;
            } else {
                // Reinforce unfreeze + collision restore across consecutive ticks so physics never sticks.
                if (target.valid()) {
                    const bool target_is_ped_rel = handles_equal(target, ped);
                    (void)restore_entity_noclip_state(
                        inv_, target, target_is_ped_rel,
                        /*safe_lift_from_geometry=*/false,
                        false, 0, /*drain_script_locks=*/target_is_ped_rel);
                }
                if (ped.valid() && !handles_equal(target, ped)) {
                    (void)restore_entity_noclip_state(
                        inv_, ped, true, /*safe_lift_from_geometry=*/false,
                        false, 0, /*drain_script_locks=*/true);
                }
                --noclip_release_ticks_;
            }
        }

        if (noclip_land_grace_sec_ > 0.0) {
            noclip_land_grace_sec_ -= std::clamp(dt, 0.0, 0.25);
            if (noclip_land_grace_sec_ <= 0.0) {
                noclip_land_grace_sec_ = 0.0;
                if (noclip_land_ent_.valid() &&
                    inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, noclip_land_ent_)) {
                    const bool is_player_ped = ped.valid() && handles_equal(noclip_land_ent_, ped);
                    if ((is_player_ped && !god_mode_on) || (!is_player_ped && !veh_god_on)) {
                        inv_.call<void>(natives::hash::SET_ENTITY_INVINCIBLE, noclip_land_ent_, false);
                    }
                }
                if (noclip_land_ped_.valid() && !handles_equal(noclip_land_ped_, noclip_land_ent_) &&
                    !god_mode_on &&
                    inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, noclip_land_ped_)) {
                    inv_.call<void>(natives::hash::SET_ENTITY_INVINCIBLE, noclip_land_ped_, false);
                }
                noclip_land_ent_ = {};
                noclip_land_ped_ = {};
            }
        }
        return;
    }

    noclip_release_ticks_ = 0;
    noclip_land_grace_sec_ = 0.0;

    if (pending_tp_.active) {
        return;
    }

    const vise::NativeHandle tracked = ext.noclip_entity.valid() ? ext.noclip_entity : noclip_target_;
    if (tracked.valid() && !handles_equal(tracked, target)) {
        const bool tracked_is_ped = ped.valid() && handles_equal(tracked, ped);
        (void)restore_entity_noclip_state(
            inv_, tracked, tracked_is_ped, /*safe_lift_from_geometry=*/true,
            noclip_lock_has_tid_, noclip_lock_thread_id_, /*drain_script_locks=*/tracked_is_ped);
        if (inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, tracked) &&
            ((tracked_is_ped && !god_mode_on) || (!tracked_is_ped && !veh_god_on))) {
            inv_.call<void>(natives::hash::SET_ENTITY_INVINCIBLE, tracked, false);
        }
        ext.noclip_entity = {};
        noclip_target_ = {};
        noclip_has_pos_ = false;
        noclip_lock_has_tid_ = false;
        noclip_lock_thread_id_ = 0;
        noclip_locked_ent_ = {};
        noclip_locked_is_ped_ = false;
    }

    const bool target_is_ped = ped.valid() && handles_equal(target, ped);
    const bool entering_noclip = !prev_noclip_ || !noclip_has_pos_;
    if (entering_noclip) {
        noclip_pos_ = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, target, true);
        noclip_last_set_pos_ = noclip_pos_;
        noclip_has_pos_ = finite_vec3(noclip_pos_);
        inv_.call<void>(natives::hash::SET_ENTITY_INVINCIBLE, target, true);
        if (ped.valid() && !handles_equal(target, ped)) {
            inv_.call<void>(natives::hash::SET_ENTITY_INVINCIBLE, ped, true);
        }
        // Acquire collision-off ONCE (never every tick!). On 1.0.2.1 peds, FREEZE_ENTITY_POSITION
        // and SET_ENTITY_COLLISION insert per-script-thread lock tokens (thread_id, 0x48391B87);
        // spamming FREEZE every tick across different threads orphans freeze locks permanently.
        // On-foot ped noclip holds position via gravity-off + zero velocity + coords (zero freeze lock).
        if (!target_is_ped) {
            inv_.call<void>(natives::hash::FREEZE_ENTITY_POSITION, target, true);
        }
        inv_.call<void>(natives::hash::SET_ENTITY_COLLISION, target, false, false, false);
        noclip_lock_thread_id_ = inv_.call<int32_t>(natives::hash::GET_ID_OF_THIS_THREAD);
        noclip_lock_has_tid_ = true;
        noclip_locked_ent_ = target;
        noclip_locked_is_ped_ = target_is_ped;
        noclip_unlock_elapsed_sec_ = 0.0;
    } else if (noclip_has_pos_) {
        // Adopt external teleports (bookmarks / waypoint / script) smoothly.
        const auto cur_pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, target, true);
        if (finite_vec3(cur_pos) && finite_vec3(noclip_last_set_pos_)) {
            const float drift = std::hypot(cur_pos.x - noclip_last_set_pos_.x,
                                           cur_pos.y - noclip_last_set_pos_.y,
                                           cur_pos.z - noclip_last_set_pos_.z);
            if (drift > 2.5f) {
                noclip_pos_ = cur_pos;
                noclip_last_set_pos_ = cur_pos;
            }
        }
    }

    ext.noclip_entity = target;
    noclip_target_ = target;
    prev_noclip_ = true;

    // Hold gravity off & zero velocity every tick without re-inserting per-thread freeze/collision locks.
    if (target_is_ped) {
        inv_.call<void>(natives::hash::SET_ENTITY_HAS_GRAVITY, target, false);
    } else {
        inv_.call<void>(natives::hash::SET_VEHICLE_GRAVITY, target, false);
    }
    inv_.call<void>(natives::hash::SET_ENTITY_VELOCITY, target, vise::Vec3{0.0f, 0.0f, 0.0f});

    // Scarlett's GET_GAMEPLAY_CAM_ROT(2) returns Euler angles in RADIANS.
    const auto cam_rot = inv_.call<vise::Vec3>(natives::hash::GET_GAMEPLAY_CAM_ROT, static_cast<int32_t>(2));
    if (!finite_vec3(cam_rot) || !finite_vec3(noclip_pos_)) {
        return;
    }
    const auto fwd = cam_rot_rad_to_forward(cam_rot);
    const vise::Vec3 right{std::cos(cam_rot.z), std::sin(cam_rot.z), 0.0f};

    vise::Vec3 move{0.0f, 0.0f, 0.0f};
    float speed_mult = 1.0f;
    if (!freecam_enabled && is_game_foreground()) {
        if (key_down('W')) {
            move.x += fwd.x; move.y += fwd.y; move.z += fwd.z;
        }
        if (key_down('S')) {
            move.x -= fwd.x; move.y -= fwd.y; move.z -= fwd.z;
        }
        if (key_down('D')) {
            move.x += right.x; move.y += right.y;
        }
        if (key_down('A')) {
            move.x -= right.x; move.y -= right.y;
        }
        if (key_down(VK_SPACE)) {
            move.z += 1.0f;
        }
        if (key_down(VK_CONTROL)) {
            move.z -= 1.0f;
        }
        if (key_down(VK_SHIFT)) {
            speed_mult = 2.5f;
        } else if (key_down(VK_MENU)) {
            speed_mult = 0.35f;
        }
    }

    const float clamped_dt = static_cast<float>(std::clamp(dt, 0.0, 0.05));
    const float len = std::sqrt(move.x * move.x + move.y * move.y + move.z * move.z);
    if (len > 0.001f) {
        const float step = (noclip_speed * speed_mult * clamped_dt) / len;
        noclip_pos_.x += move.x * step;
        noclip_pos_.y += move.y * step;
        noclip_pos_.z += move.z * step;
    }
    inv_.call<void>(natives::hash::SET_ENTITY_COORDS_NO_OFFSET,
                    target, noclip_pos_, false, false, false, 0.0f);
    if (len > 0.001f) {
        inv_.call<void>(natives::hash::SET_ENTITY_HEADING, target, cam_rot.z);
    }
    noclip_last_set_pos_ = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, target, true);
    if (!finite_vec3(noclip_last_set_pos_)) {
        noclip_last_set_pos_ = noclip_pos_;
    }
}

void Trainer::stop_freecam_unconditionally(vise::NativeHandle ped) {
    if (!inv_.ready()) {
        freecam_handle_ = -1;
        prev_freecam_ = false;
        freecam_has_state_ = false;
        freecam_frozen_ent_ = {};
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            camera_.freecam = false;
        }
        return;
    }

    inv_.call<void>(natives::hash::RENDER_SCRIPT_CAMS,
                    false, false, static_cast<int32_t>(0), true, false, static_cast<int32_t>(0));

    if (freecam_handle_ >= 0) {
        if (inv_.call<bool>(natives::hash::DOES_CAM_EXIST, freecam_handle_)) {
            inv_.call<void>(natives::hash::SET_CAM_ACTIVE, freecam_handle_, false);
            inv_.call<void>(natives::hash::DESTROY_CAM, freecam_handle_, false);
        }
        freecam_handle_ = -1;
    }

    if (!pending_tp_.active) {
        inv_.call<void>(natives::hash::CLEAR_FOCUS);
    }

    bool noclip_active = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        noclip_active = self_.noclip;
    }

    if (!noclip_active && !pending_tp_.active) {
        const int32_t cur_tid = inv_.call<int32_t>(natives::hash::GET_ID_OF_THIS_THREAD);
        if (freecam_frozen_ent_.valid() &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, freecam_frozen_ent_)) {
            if (ped.valid() && handles_equal(freecam_frozen_ent_, ped)) {
                (void)scarlett::clear_ped_script_lock(
                    freecam_frozen_ent_, scarlett::PedLockKind::Freeze,
                    freecam_lock_has_tid_, freecam_lock_tid_, cur_tid, true);
            }
            inv_.call<void>(natives::hash::FREEZE_ENTITY_POSITION, freecam_frozen_ent_, false);
        }
        if (ped.valid()) {
            const auto target = get_move_target(ped);
            if (target.valid() && !handles_equal(target, freecam_frozen_ent_) &&
                inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, target)) {
                if (handles_equal(target, ped)) {
                    (void)scarlett::clear_ped_script_lock(
                        target, scarlett::PedLockKind::Freeze,
                        freecam_lock_has_tid_, freecam_lock_tid_, cur_tid, true);
                }
                inv_.call<void>(natives::hash::FREEZE_ENTITY_POSITION, target, false);
            }
        }
    }

    freecam_frozen_ent_ = {};
    freecam_lock_has_tid_ = false;
    freecam_lock_tid_ = 0;
    prev_freecam_ = false;
    freecam_has_state_ = false;
}

void Trainer::stop_first_person_unconditionally(bool is_shutdown) {
    if (is_shutdown) {
        scarlett::firstperson_native_shutdown();
    } else {
        scarlett::firstperson_native_tick(false, false, fp_clock_sec_);
    }

    if (fp_cam_handle_ >= 0) {
        if (inv_.ready()) {
            if (inv_.call<bool>(natives::hash::DOES_CAM_EXIST, fp_cam_handle_)) {
                inv_.call<void>(natives::hash::SET_CAM_ACTIVE, fp_cam_handle_, false);
                if (freecam_handle_ < 0) {
                    inv_.call<void>(natives::hash::RENDER_SCRIPT_CAMS,
                                    false, false, static_cast<int32_t>(0), true, false, static_cast<int32_t>(0));
                }
                inv_.call<void>(natives::hash::DESTROY_CAM, fp_cam_handle_, false);
            } else if (freecam_handle_ < 0) {
                inv_.call<void>(natives::hash::RENDER_SCRIPT_CAMS,
                                false, false, static_cast<int32_t>(0), true, false, static_cast<int32_t>(0));
            }
        }
        fp_cam_handle_ = -1;
    }

    fp_using_script_cam_ = false;
    prev_first_person_ = false;
}

void Trainer::apply_first_person_tick(vise::NativeHandle ped, double dt) {
    fp_clock_sec_ += (std::isfinite(dt) && dt > 0.0) ? dt : 0.016;

    CameraState cst{};
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        cst = camera_;
    }

    if (!cst.first_person || cst.freecam) {
        if (prev_first_person_ || fp_cam_handle_ >= 0 || fp_using_script_cam_) {
            stop_first_person_unconditionally(false);
        } else {
            // Allow any pending native third-person transition restore to finish cleanly.
            scarlett::firstperson_native_tick(false, false, fp_clock_sec_);
        }
        return;
    }

    const bool dead = !ped.valid() || inv_.call<bool>(natives::hash::IS_ENTITY_DEAD, ped);
    const bool in_veh = !dead && get_player_vehicle(ped).valid();
    const bool paused = dead || (!cst.first_person_in_vehicles && in_veh);

    const bool native_avail = scarlett::firstperson_native_supported(nullptr);
    const bool use_native = (cst.first_person_mode == 0) && native_avail;

    if (use_native) {
        if (fp_cam_handle_ >= 0) {
            if (inv_.call<bool>(natives::hash::DOES_CAM_EXIST, fp_cam_handle_)) {
                inv_.call<void>(natives::hash::SET_CAM_ACTIVE, fp_cam_handle_, false);
                inv_.call<void>(natives::hash::RENDER_SCRIPT_CAMS,
                                false, false, static_cast<int32_t>(0), true, false, static_cast<int32_t>(0));
                inv_.call<void>(natives::hash::DESTROY_CAM, fp_cam_handle_, false);
            }
            fp_cam_handle_ = -1;
        }
        fp_using_script_cam_ = false;
        scarlett::firstperson_native_tick(true, paused, fp_clock_sec_);
        prev_first_person_ = true;
        return;
    }

    // Scripted Eye Cam mode (either explicitly selected or clean fallback when native hook is unavailable).
    scarlett::firstperson_native_tick(false, false, fp_clock_sec_);

    if (paused) {
        if (fp_cam_handle_ >= 0) {
            if (inv_.call<bool>(natives::hash::DOES_CAM_EXIST, fp_cam_handle_)) {
                inv_.call<void>(natives::hash::SET_CAM_ACTIVE, fp_cam_handle_, false);
                inv_.call<void>(natives::hash::RENDER_SCRIPT_CAMS,
                                false, false, static_cast<int32_t>(0), true, false, static_cast<int32_t>(0));
                inv_.call<void>(natives::hash::DESTROY_CAM, fp_cam_handle_, false);
            }
            fp_cam_handle_ = -1;
        }
        fp_using_script_cam_ = false;
        prev_first_person_ = true;
        return;
    }

    if (fp_cam_handle_ >= 0 && !inv_.call<bool>(natives::hash::DOES_CAM_EXIST, fp_cam_handle_)) {
        fp_cam_handle_ = -1;
    }

    const float fov = sanitize_first_person_fov(cst.first_person_fov);
    const float fwd_off = sanitize_first_person_forward(cst.first_person_head_forward);
    const float up_off = sanitize_first_person_height(cst.first_person_head_height);

    const vise::Vec3 ped_pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, ped, true);
    if (!finite_vec3(ped_pos)) {
        return;
    }

    // SKEL_Head = 31086; falls back cleanly to ped center + 0.65m if bone coords are zero or out of range.
    constexpr int32_t kSkelHeadBoneId = 31086;
    vise::Vec3 head_pos = inv_.call<vise::Vec3>(
        natives::hash::GET_PED_BONE_COORDS, ped, kSkelHeadBoneId, vise::Vec3{0.0f, 0.0f, 0.0f});
    const bool bone_valid = finite_vec3(head_pos) &&
                            (std::fabs(head_pos.x) + std::fabs(head_pos.y) + std::fabs(head_pos.z) > 0.01f) &&
                            (std::hypot(head_pos.x - ped_pos.x, head_pos.y - ped_pos.y, head_pos.z - ped_pos.z) <= 5.0f);
    if (!bone_valid) {
        head_pos = {ped_pos.x, ped_pos.y, ped_pos.z + 0.65f};
    }

    vise::Vec3 rot = inv_.call<vise::Vec3>(natives::hash::GET_GAMEPLAY_CAM_ROT, static_cast<int32_t>(2));
    if (!finite_vec3(rot)) {
        rot = {0.0f, 0.0f, inv_.call<float>(natives::hash::GET_ENTITY_HEADING, ped)};
        if (!std::isfinite(rot.z)) {
            rot.z = 0.0f;
        }
    }
    rot.x = std::clamp(rot.x, -1.48f, 1.48f);
    rot.y = 0.0f;

    const vise::Vec3 fwd = cam_rot_rad_to_forward(rot);
    const vise::Vec3 eye_pos{
        head_pos.x + fwd.x * fwd_off,
        head_pos.y + fwd.y * fwd_off,
        head_pos.z + fwd.z * fwd_off + up_off,
    };

    if (fp_cam_handle_ < 0) {
        bool used_fallback = false;
        int32_t cam = inv_.call<int32_t>(
            natives::hash::CREATE_CAMERA_WITH_PARAMS,
            kDefaultScriptedCameraHash, eye_pos, rot, fov, true, static_cast<int32_t>(2));
        if (cam < 0 || !inv_.call<bool>(natives::hash::DOES_CAM_EXIST, cam)) {
            cam = inv_.call<int32_t>(natives::hash::CREATE_CAMERA, kDefaultAnimatedCameraHash, true);
            used_fallback = true;
        }
        if (cam < 0 || !inv_.call<bool>(natives::hash::DOES_CAM_EXIST, cam)) {
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                camera_.first_person = false;
            }
            notify("Failed to create First-Person camera");
            return;
        }

        fp_cam_handle_ = cam;
        if (used_fallback) {
            inv_.call<void>(natives::hash::SET_CAM_COORD, fp_cam_handle_, eye_pos, false);
            inv_.call<void>(natives::hash::SET_CAM_ROT, fp_cam_handle_, rot, static_cast<int32_t>(2), false);
            inv_.call<void>(natives::hash::SET_CAM_FOV, fp_cam_handle_, fov);
        }
        inv_.call<void>(natives::hash::SET_CAM_NEAR_CLIP, fp_cam_handle_, 0.05f);
        inv_.call<void>(natives::hash::SET_CAM_ACTIVE, fp_cam_handle_, true);
        inv_.call<void>(natives::hash::RENDER_SCRIPT_CAMS,
                        true, false, static_cast<int32_t>(0), true, false, static_cast<int32_t>(0));
        last_fp_fov_ = fov;
        fp_using_script_cam_ = true;
        prev_first_person_ = true;
        return;
    }

    inv_.call<void>(natives::hash::SET_CAM_COORD, fp_cam_handle_, eye_pos, false);
    inv_.call<void>(natives::hash::SET_CAM_ROT, fp_cam_handle_, rot, static_cast<int32_t>(2), false);
    if (std::fabs(fov - last_fp_fov_) > 0.01f) {
        inv_.call<void>(natives::hash::SET_CAM_FOV, fp_cam_handle_, fov);
        last_fp_fov_ = fov;
    }
    fp_using_script_cam_ = true;
    prev_first_person_ = true;
}

void Trainer::apply_camera_tick(vise::NativeHandle ped, double dt) {
    CameraState cst{};
    bool noclip_active = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        cst = camera_;
        noclip_active = self_.noclip;
    }

    if (!cst.freecam) {
        if (prev_freecam_ || freecam_handle_ >= 0 || freecam_frozen_ent_.valid()) {
            stop_freecam_unconditionally(ped);
        }
        apply_first_person_tick(ped, dt);
        return;
    }

    fp_clock_sec_ += (std::isfinite(dt) && dt > 0.0) ? dt : 0.016;
    if (prev_first_person_ || fp_cam_handle_ >= 0 || fp_using_script_cam_) {
        stop_first_person_unconditionally(false);
    } else {
        scarlett::firstperson_native_tick(false, false, fp_clock_sec_);
    }

    if (freecam_handle_ >= 0 && !inv_.call<bool>(natives::hash::DOES_CAM_EXIST, freecam_handle_)) {
        freecam_handle_ = -1;
        freecam_has_state_ = false;
    }

    const float fov = sanitize_freecam_fov(cst.fov);
    const float blur = std::clamp(cst.motion_blur, 0.0f, 1.0f);

    if (freecam_handle_ < 0 || !freecam_has_state_) {
        freecam_pos_ = inv_.call<vise::Vec3>(natives::hash::GET_GAMEPLAY_CAM_COORD);
        freecam_rot_ = inv_.call<vise::Vec3>(natives::hash::GET_GAMEPLAY_CAM_ROT, static_cast<int32_t>(2));
        if (!finite_vec3(freecam_pos_) || !finite_vec3(freecam_rot_)) {
            return;
        }
        freecam_rot_.x = std::clamp(freecam_rot_.x, -1.52f, 1.52f);
        freecam_rot_.y = 0.0f;

        bool used_create_camera_fallback = false;
        int32_t cam = inv_.call<int32_t>(
            natives::hash::CREATE_CAMERA_WITH_PARAMS,
            kDefaultScriptedCameraHash, freecam_pos_, freecam_rot_, fov, true, static_cast<int32_t>(2));
        if (cam < 0 || !inv_.call<bool>(natives::hash::DOES_CAM_EXIST, cam)) {
            cam = inv_.call<int32_t>(natives::hash::CREATE_CAMERA, kDefaultAnimatedCameraHash, true);
            used_create_camera_fallback = true;
        }
        if (cam < 0 || !inv_.call<bool>(natives::hash::DOES_CAM_EXIST, cam)) {
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                camera_.freecam = false;
            }
            notify("Failed to create scripted freecam");
            return;
        }

        freecam_handle_ = cam;
        if (used_create_camera_fallback) {
            inv_.call<void>(natives::hash::SET_CAM_COORD, freecam_handle_, freecam_pos_, false);
            inv_.call<void>(natives::hash::SET_CAM_ROT, freecam_handle_, freecam_rot_, static_cast<int32_t>(2), false);
            inv_.call<void>(natives::hash::SET_CAM_FOV, freecam_handle_, fov);
        }
        inv_.call<void>(natives::hash::SET_CAM_ACTIVE, freecam_handle_, true);
        inv_.call<void>(natives::hash::RENDER_SCRIPT_CAMS,
                        true, false, static_cast<int32_t>(0), true, false, static_cast<int32_t>(0));
        inv_.call<void>(natives::hash::SET_CAM_MOTION_BLUR_STRENGTH, freecam_handle_, blur);
        last_freecam_fov_ = fov;
        last_freecam_blur_ = blur;
        freecam_has_state_ = true;
        prev_freecam_ = true;
    }

    if (cst.freeze_player && !noclip_active && !pending_tp_.active && ped.valid()) {
        const auto move_ent = get_move_target(ped);
        if (freecam_frozen_ent_.valid() && !handles_equal(freecam_frozen_ent_, move_ent) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, freecam_frozen_ent_)) {
            if (handles_equal(freecam_frozen_ent_, ped)) {
                const int32_t cur_tid = inv_.call<int32_t>(natives::hash::GET_ID_OF_THIS_THREAD);
                (void)scarlett::clear_ped_script_lock(
                    freecam_frozen_ent_, scarlett::PedLockKind::Freeze,
                    freecam_lock_has_tid_, freecam_lock_tid_, cur_tid, true);
            }
            inv_.call<void>(natives::hash::FREEZE_ENTITY_POSITION, freecam_frozen_ent_, false);
            freecam_frozen_ent_ = {};
            freecam_lock_has_tid_ = false;
            freecam_lock_tid_ = 0;
        }
        if (move_ent.valid() && !handles_equal(freecam_frozen_ent_, move_ent)) {
            inv_.call<void>(natives::hash::FREEZE_ENTITY_POSITION, move_ent, true);
            freecam_frozen_ent_ = move_ent;
            freecam_lock_tid_ = inv_.call<int32_t>(natives::hash::GET_ID_OF_THIS_THREAD);
            freecam_lock_has_tid_ = true;
        }
    } else if (freecam_frozen_ent_.valid() && !noclip_active && !pending_tp_.active) {
        if (inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, freecam_frozen_ent_)) {
            if (ped.valid() && handles_equal(freecam_frozen_ent_, ped)) {
                const int32_t cur_tid = inv_.call<int32_t>(natives::hash::GET_ID_OF_THIS_THREAD);
                (void)scarlett::clear_ped_script_lock(
                    freecam_frozen_ent_, scarlett::PedLockKind::Freeze,
                    freecam_lock_has_tid_, freecam_lock_tid_, cur_tid, true);
            }
            inv_.call<void>(natives::hash::FREEZE_ENTITY_POSITION, freecam_frozen_ent_, false);
        }
        freecam_frozen_ent_ = {};
        freecam_lock_has_tid_ = false;
        freecam_lock_tid_ = 0;
    }

    const float dt_f = static_cast<float>(dt);
    vise::Vec3 move{0.0f, 0.0f, 0.0f};
    float speed_mult = sanitize_freecam_speed_mult(cst.speed_mult);

    const bool search_active = menu_search_active_.load(std::memory_order_acquire);
    const bool menu_open = menu_open_.load(std::memory_order_acquire);

    if (is_game_foreground() && !search_active) {
        const float look_rad = std::clamp(cst.look_speed, 30.0f, 180.0f) * kDegToRad * dt_f;
        const bool look_up    = key_down('I') || (!menu_open && key_down(VK_UP));
        const bool look_down  = key_down('K') || (!menu_open && key_down(VK_DOWN));
        const bool look_left  = key_down('J') || (!menu_open && key_down(VK_LEFT));
        const bool look_right = key_down('L') || (!menu_open && key_down(VK_RIGHT));
        if (look_up)    freecam_rot_.x += look_rad;
        if (look_down)  freecam_rot_.x -= look_rad;
        if (look_left)  freecam_rot_.z += look_rad;
        if (look_right) freecam_rot_.z -= look_rad;
        if (key_down('R')) freecam_rot_.y = 0.0f;

        freecam_rot_.x = std::clamp(freecam_rot_.x, -1.52f, 1.52f);
        freecam_rot_.y = std::clamp(freecam_rot_.y, -1.45f, 1.45f);
        while (freecam_rot_.z > kPi)  freecam_rot_.z -= 2.0f * kPi;
        while (freecam_rot_.z < -kPi) freecam_rot_.z += 2.0f * kPi;

        const auto fwd = cam_rot_rad_to_forward(freecam_rot_);
        const vise::Vec3 right{std::cos(freecam_rot_.z), std::sin(freecam_rot_.z), 0.0f};

        if (key_down('W')) { move.x += fwd.x; move.y += fwd.y; move.z += fwd.z; }
        if (key_down('S')) { move.x -= fwd.x; move.y -= fwd.y; move.z -= fwd.z; }
        if (key_down('D')) { move.x += right.x; move.y += right.y; }
        if (key_down('A')) { move.x -= right.x; move.y -= right.y; }
        if (key_down(VK_SPACE) || key_down('E'))   move.z += 1.0f;
        if (key_down(VK_CONTROL) || key_down('Q')) move.z -= 1.0f;
        if (key_down(VK_SHIFT))      speed_mult *= 2.5f;
        else if (key_down(VK_MENU))  speed_mult *= 0.35f;
    }

    const float len = std::sqrt(move.x * move.x + move.y * move.y + move.z * move.z);
    if (len > 0.001f) {
        const float step = (std::clamp(cst.speed, 5.0f, 150.0f) * speed_mult * dt_f) / len;
        freecam_pos_.x += move.x * step;
        freecam_pos_.y += move.y * step;
        freecam_pos_.z += move.z * step;
    }

    inv_.call<void>(natives::hash::SET_CAM_COORD, freecam_handle_, freecam_pos_, false);
    inv_.call<void>(natives::hash::SET_CAM_ROT, freecam_handle_, freecam_rot_, static_cast<int32_t>(2), false);

    if (std::fabs(fov - last_freecam_fov_) > 0.01f) {
        inv_.call<void>(natives::hash::SET_CAM_FOV, freecam_handle_, fov);
        last_freecam_fov_ = fov;
    }
    if (std::fabs(blur - last_freecam_blur_) > 0.005f) {
        inv_.call<void>(natives::hash::SET_CAM_MOTION_BLUR_STRENGTH, freecam_handle_, blur);
        last_freecam_blur_ = blur;
    }
    if (!pending_tp_.active && !inv_.call<bool>(natives::hash::IS_PLAYER_SWITCH_IN_PROGRESS)) {
        inv_.call<void>(natives::hash::SET_FOCUS_POS_AND_VEL, freecam_pos_, vise::Vec3{0.0f, 0.0f, 0.0f});
    }
}

void Trainer::apply_world_tick(double dt) {
    float ts = 1.0f;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        ts = world_.time_scale;
    }
    if (std::fabs(ts - 1.0f) > 0.01f) {
        time_scale_timer_ += dt;
        if (time_scale_timer_ >= 0.5) {
            time_scale_timer_ = 0.0;
            inv_.call<void>(natives::hash::SET_TIME_SCALE, sanitize_time_scale(ts));
        }
    }
}

ClearAreaResult Trainer::clear_area_entities(ClearAreaMode mode, float radius, bool silent) {
    // 1.0.2.1 Working Clear Area (MIT attribution for population-type filtering & managed array scan: ACDevkit/Kerosene src/world.cpp).
    ClearAreaResult result{};
    if (!inv_.ready()) {
        return result;
    }
    const auto ped = get_player_ped();
    if (!ped.valid() || !inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ped)) {
        return result;
    }
    const vise::Vec3 center = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, ped, true);
    if (!finite_vec3(center)) {
        return result;
    }

    const float safe_radius = (std::isfinite(radius) && radius >= 5.0f) ? std::clamp(radius, 5.0f, 500.0f) : 100.0f;
    bool spare_mission = true;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        spare_mission = pop_.clear_spare_mission_entities;
    }

    const auto player_veh = get_player_vehicle(ped);
    const auto last_player_veh = inv_.call<vise::NativeHandle>(natives::hash::GET_PLAYERS_LAST_VEHICLE);

    const bool do_peds = (mode != ClearAreaMode::Vehicles);
    const bool do_vehs = (mode != ClearAreaMode::Peds);

    auto contains_handle = [](const std::vector<vise::NativeHandle>& list, vise::NativeHandle h) noexcept -> bool {
        for (const auto& existing : list) {
            if (handles_equal(existing, h)) {
                return true;
            }
        }
        return false;
    };

    auto within_radius = [&](vise::NativeHandle ent) noexcept -> bool {
        if (!ent.valid() || !inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ent)) {
            return false;
        }
        const auto pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, ent, true);
        if (!finite_vec3(pos)) {
            return false;
        }
        const float dist = std::hypot(pos.x - center.x, pos.y - center.y, pos.z - center.z);
        return std::isfinite(dist) && dist <= safe_radius;
    };

    std::vector<vise::NativeHandle> cand_peds;
    std::vector<vise::NativeHandle> cand_vehs;
    cand_peds.reserve(64u);
    cand_vehs.reserve(64u);

    auto add_ped_cand = [&](vise::NativeHandle h) {
        if (cand_peds.size() < 256u && h.valid() && !contains_handle(cand_peds, h) && within_radius(h)) {
            cand_peds.push_back(h);
        }
    };
    auto add_veh_cand = [&](vise::NativeHandle h) {
        if (cand_vehs.size() < 256u && h.valid() && !contains_handle(cand_vehs, h) && within_radius(h)) {
            cand_vehs.push_back(h);
        }
    };

    // 1. Direct 1.0.2.1 raw pool walks (full coverage up to 200m+ when live image is mapped).
    if (do_peds) {
        for (const auto& entry : scarlett::find_nearby_peds(inv_, ped, center, safe_radius, 256u)) {
            add_ped_cand(entry.handle);
        }
    }
    if (do_vehs || do_peds) {
        for (const auto& veh : scarlett::find_nearby_vehicles(inv_, center, safe_radius, player_veh, 256u)) {
            add_veh_cand(veh);
        }
    }

    // 2. Verified 1.0.2.1 native nearby arrays (supplements pools + exercises full cleanup in offline tests).
    if (do_peds) {
        alignas(16) uint64_t buf[8]{};
        inv_.call<void>(natives::hash::GET_PED_NEARBY_PEDS, ped, buf, static_cast<int32_t>(-1));
        std::vector<vise::NativeHandle> native_peds;
        if (scarlett::scan_managed_entity_array(buf, native_peds, 256u)) {
            for (const auto& h : native_peds) {
                add_ped_cand(h);
            }
        }
    }
    if (do_vehs || do_peds) {
        alignas(16) uint64_t buf[8]{};
        inv_.call<void>(natives::hash::GET_PED_NEARBY_VEHICLES, ped, buf);
        std::vector<vise::NativeHandle> native_vehs;
        if (scarlett::scan_managed_entity_array(buf, native_vehs, 256u)) {
            for (const auto& h : native_vehs) {
                add_veh_cand(h);
            }
        }
    }

    // Also inspect seats -1..2 of every candidate vehicle so occupants are accounted for.
    for (const auto& v : cand_vehs) {
        for (int32_t seat = -1; seat <= 2; ++seat) {
            const auto occ = inv_.call<vise::NativeHandle>(natives::hash::GET_PED_IN_VEHICLE_SEAT, v, seat);
            if (occ.valid()) {
                add_ped_cand(occ);
            }
        }
    }

    auto is_spawned_by_menu = [&](vise::NativeHandle h) noexcept -> bool {
        if (handles_equal(h, last_spawned_veh_)) {
            return true;
        }
        for (const auto& cv : cannon_vehicles_) {
            if (handles_equal(h, cv)) {
                return true;
            }
        }
        for (const auto& mp : morphed_temp_peds_) {
            if (handles_equal(h, mp)) {
                return true;
            }
        }
        return false;
    };

    auto is_bodyguard = [&](vise::NativeHandle h) noexcept -> bool {
        for (const auto& bg : bodyguards_) {
            if (handles_equal(bg.handle, h)) {
                return true;
            }
        }
        return false;
    };

    auto is_ped_in_vehicle_seats = [&](vise::NativeHandle p, vise::NativeHandle v) noexcept -> bool {
        if (!p.valid() || !v.valid() || !inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, v)) {
            return false;
        }
        for (int32_t seat = -1; seat <= 2; ++seat) {
            const auto occ = inv_.call<vise::NativeHandle>(natives::hash::GET_PED_IN_VEHICLE_SEAT, v, seat);
            if (handles_equal(occ, p)) {
                return true;
            }
        }
        return false;
    };

    constexpr uint32_t kPopTypeStoryMission = 7u;
    auto is_story_mission_entity = [&](vise::NativeHandle h) noexcept -> bool {
        if (!spare_mission || is_spawned_by_menu(h)) {
            return false;
        }
        return inv_.call<uint32_t>(natives::hash::GET_ENTITY_POPULATION_TYPE, h) == kPopTypeStoryMission;
    };

    auto is_protected_ped = [&](vise::NativeHandle p) noexcept -> bool {
        if (!p.valid()) {
            return true;
        }
        if (handles_equal(p, ped)) {
            return true;
        }
        if (original_protagonist_ped_.valid() && handles_equal(p, original_protagonist_ped_)) {
            return true;
        }
        if (carry_rt_.active && carry_rt_.entity.valid() && handles_equal(p, carry_rt_.entity)) {
            return true;
        }
        if (inv_.call<bool>(natives::hash::IS_PED_A_PLAYER, p)) {
            return true;
        }
        if (is_bodyguard(p)) {
            return true;
        }
        if (player_veh.valid() && is_ped_in_vehicle_seats(p, player_veh)) {
            return true;
        }
        if (is_story_mission_entity(p)) {
            return true;
        }
        return false;
    };

    // Determine kept vehicles before deleting anything (protects player's current/last vehicle,
    // mission vehicles, and any vehicle carrying a protected ped).
    std::vector<vise::NativeHandle> kept_vehs;
    for (const auto& v : cand_vehs) {
        if (!inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, v)) {
            continue;
        }
        bool keep = (player_veh.valid() && handles_equal(v, player_veh)) ||
                    (last_player_veh.valid() && handles_equal(v, last_player_veh)) ||
                    (carry_rt_.active && carry_rt_.entity.valid() && handles_equal(v, carry_rt_.entity)) ||
                    is_story_mission_entity(v);
        for (int32_t seat = -1; seat <= 2 && !keep; ++seat) {
            const auto occ = inv_.call<vise::NativeHandle>(natives::hash::GET_PED_IN_VEHICLE_SEAT, v, seat);
            if (occ.valid() && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, occ) && is_protected_ped(occ)) {
                keep = true;
            }
        }
        if (keep) {
            kept_vehs.push_back(v);
        }
    }

    auto is_in_kept_vehicle = [&](vise::NativeHandle p) noexcept -> bool {
        for (const auto& kv : kept_vehs) {
            if (is_ped_in_vehicle_seats(p, kv)) {
                return true;
            }
        }
        return false;
    };

    // 3. Engine area cleanup calls (verified 1.0.2.1 signatures).
    if (mode == ClearAreaMode::Everything) {
        inv_.call<void>(natives::hash::CLEAR_AREA, center, safe_radius, kClearAreaAllFlagsMask);
        inv_.call<void>(natives::hash::CLEAR_AREA_OF_PEDS, center, safe_radius, true, false, static_cast<int32_t>(0));
        inv_.call<void>(natives::hash::STOP_FIRE_IN_RANGE, center, safe_radius);
        inv_.call<void>(natives::hash::REMOVE_DECALS_IN_RANGE, center, safe_radius);
    } else if (mode == ClearAreaMode::Peds) {
        inv_.call<void>(natives::hash::CLEAR_AREA_OF_PEDS, center, safe_radius, true, false, static_cast<int32_t>(0));
    }

    auto delete_world_entity = [&](vise::NativeHandle h, bool is_ped, bool is_veh) noexcept -> bool {
        if (!h.valid() || !inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, h)) {
            return true;
        }
        inv_.call<void>(natives::hash::SET_ENTITY_AS_MISSION_ENTITY, h, true, true);
        if (is_ped) {
            natives::delete_ped_safe(inv_, h);
        } else if (is_veh) {
            remove_spawned_vehicle_blip(h);
            natives::delete_vehicle_safe(inv_, h);
        } else {
            natives::delete_entity_safe(inv_, h);
        }
        if (inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, h)) {
            natives::delete_entity_safe(inv_, h);
        }
        if (inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, h)) {
            inv_.call<void>(natives::hash::DELETE_ENTITY_DEFERRED, h);
        }
        return !inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, h);
    };

    // 4. Delete non-protected peds within radius.
    if (do_peds) {
        for (const auto& p : cand_peds) {
            if (is_protected_ped(p) || is_in_kept_vehicle(p)) {
                ++result.kept_protected;
                continue;
            }
            if (!inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, p)) {
                ++result.peds_removed;
                continue;
            }
            if (delete_world_entity(p, true, false)) {
                ++result.peds_removed;
            }
        }
    }

    // 5. Delete non-protected vehicles (and their non-protected occupants) within radius.
    if (do_vehs) {
        for (const auto& v : cand_vehs) {
            if (contains_handle(kept_vehs, v)) {
                ++result.kept_protected;
                continue;
            }
            if (!inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, v)) {
                ++result.vehicles_removed;
                continue;
            }
            for (int32_t seat = -1; seat <= 2; ++seat) {
                const auto occ = inv_.call<vise::NativeHandle>(natives::hash::GET_PED_IN_VEHICLE_SEAT, v, seat);
                if (occ.valid() && !is_protected_ped(occ) &&
                    inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, occ)) {
                    (void)delete_world_entity(occ, true, false);
                }
            }
            if (delete_world_entity(v, false, true)) {
                ++result.vehicles_removed;
            }
        }
    }

    if (!silent) {
        char buf[160]{};
        if (mode == ClearAreaMode::Vehicles) {
            std::snprintf(buf, sizeof(buf), "Cleared %.0fm: %d vehicle(s)%s",
                          static_cast<double>(safe_radius), result.vehicles_removed,
                          result.kept_protected > 0 ? " (protected kept)" : "");
        } else if (mode == ClearAreaMode::Peds) {
            std::snprintf(buf, sizeof(buf), "Cleared %.0fm: %d ped(s)%s",
                          static_cast<double>(safe_radius), result.peds_removed,
                          result.kept_protected > 0 ? " (protected kept)" : "");
        } else {
            std::snprintf(buf, sizeof(buf), "Cleared %.0fm: %d ped(s), %d vehicle(s)",
                          static_cast<double>(safe_radius), result.peds_removed, result.vehicles_removed);
        }
        notify(buf);
    }

    return result;
}

void Trainer::apply_population_tick(double dt) {
    PopulationState pst{};
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        pst = pop_;
    }

    if (pst.keep_area_clear) {
        keep_area_clear_timer_ += (std::isfinite(dt) && dt > 0.0) ? dt : 0.016;
        if (keep_area_clear_timer_ >= 1.5) {
            keep_area_clear_timer_ = 0.0;
            const std::size_t ridx = static_cast<std::size_t>(
                std::clamp(pst.clear_area_radius_idx, 0, static_cast<int>(kClearAreaRadii.size()) - 1));
            (void)clear_area_entities(ClearAreaMode::Everything, kClearAreaRadii[ridx], true);
        }
    } else {
        keep_area_clear_timer_ = 0.0;
    }

    if (pst.ghost_town) {
        if (std::fabs(last_veh_density_cap_ - 0.0f) > 1e-4f) {
            inv_.call<void>(natives::hash::SET_VEHICLE_DENSITY_MULTIPLIER_CAP, 0.0f);
            last_veh_density_cap_ = 0.0f;
        }
        inv_.call<void>(natives::hash::SET_VEHICLE_DENSITY_MULT_FRAME, 0.0f);
        inv_.call<void>(natives::hash::SET_RANDOM_VEH_DENSITY_MULT_FRAME, 0.0f);
        inv_.call<void>(natives::hash::SET_PARKED_VEH_DENSITY_MULT_FRAME, 0.0f);
        inv_.call<void>(natives::hash::SET_VEHICLE_DENSITY_ON_ROADS_FRAME, 0.0f);
        inv_.call<void>(natives::hash::SET_PED_DENSITY_MULT_FRAME, 0.0f);
        inv_.call<void>(natives::hash::SET_SCENARIO_PED_DENSITY_FRAME, 0.0f);
        inv_.call<void>(natives::hash::SET_WANDERING_PED_DENSITY_FRAME, 0.0f);
        return;
    }

    const float traffic = sanitize_density_mult(pst.traffic_density);
    const float parked = sanitize_density_mult(pst.parked_density);
    const float ped = sanitize_density_mult(pst.ped_density);
    const float scenario_ped = sanitize_unit_float(pst.scenario_ped_density, 1.0f);

    // Binary-verified 1.0.2.1 persistent vehicle density caps (0x0A4A7D1C & 0x0A4A7D24):
    // Consumers clamp via vminss against the cap, so values > 1.0f MUST raise the cap
    // via VEHICLE::_SET_VEHICLE_DENSITY_MULTIPLIER_CAP (0x5500241FDEFFE663).
    const float desired_cap = std::max({1.0f, traffic, parked});
    if (desired_cap > 1.0f + 1e-4f || std::fabs(desired_cap - last_veh_density_cap_) > 1e-4f) {
        inv_.call<void>(natives::hash::SET_VEHICLE_DENSITY_MULTIPLIER_CAP, desired_cap);
        last_veh_density_cap_ = desired_cap;
    }

    if (std::fabs(traffic - 1.0f) > 0.01f) {
        inv_.call<void>(natives::hash::SET_VEHICLE_DENSITY_MULT_FRAME, traffic);
        inv_.call<void>(natives::hash::SET_RANDOM_VEH_DENSITY_MULT_FRAME, traffic);
        inv_.call<void>(natives::hash::SET_VEHICLE_DENSITY_ON_ROADS_FRAME, traffic);
    }
    if (std::fabs(parked - 1.0f) > 0.01f || (traffic > 1.01f && parked < traffic - 0.01f)) {
        inv_.call<void>(natives::hash::SET_PARKED_VEH_DENSITY_MULT_FRAME, parked);
    }

    // PED::SET_PED_DENSITY_MULTIPLIER_THIS_FRAME (0x06DD5880) is unclamped (0..3x works!).
    // PED::SET_SCENARIO_PED_DENSITY_MULTIPLIER_THIS_FRAME (0x06DD588C) and
    // PED::_SET_WANDERING_PED_DENSITY_MULTIPLIER_THIS_FRAME (0x06DD5888) are vminss
    // reduction-only [0.0f..1.0f] in 1.0.2.1.
    if (std::fabs(ped - 1.0f) > 0.01f) {
        inv_.call<void>(natives::hash::SET_PED_DENSITY_MULT_FRAME, ped);
        const float eff_scenario = std::clamp(std::min(ped, scenario_ped), 0.0f, 1.0f);
        inv_.call<void>(natives::hash::SET_SCENARIO_PED_DENSITY_FRAME, eff_scenario);
        if (ped < 1.0f - 0.01f) {
            inv_.call<void>(natives::hash::SET_WANDERING_PED_DENSITY_FRAME, std::clamp(ped, 0.0f, 1.0f));
        }
    } else if (std::fabs(scenario_ped - 1.0f) > 0.01f) {
        inv_.call<void>(natives::hash::SET_SCENARIO_PED_DENSITY_FRAME, scenario_ped);
    }
}

void Trainer::apply_self_tick(vise::NativeHandle ped, double dt) {
    auto& ext = runtime_ext(this);
    SelfState st{};
    bool freecam = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        st = self_;
        freecam = camera_.freecam || freecam_has_state_;
    }

    // God mode: PLAYER::SET_PLAYER_INVINCIBLE (i32 playerIndex, bool) + ENTITY::SET_ENTITY_INVINCIBLE (Ped, bool)
    if (st.god_mode) {
        if (ext.god_mode_ped.valid() && !handles_equal(ext.god_mode_ped, ped) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.god_mode_ped)) {
            inv_.call<void>(natives::hash::SET_ENTITY_INVINCIBLE, ext.god_mode_ped, false);
        }
        const int32_t pid = inv_.call<int32_t>(natives::hash::PLAYER_ID);
        inv_.call<void>(natives::hash::SET_PLAYER_INVINCIBLE, pid, true);
        inv_.call<void>(natives::hash::SET_ENTITY_INVINCIBLE, ped, true);
        ext.god_mode_ped = ped;
        prev_god_mode_ = true;
    } else if (prev_god_mode_ || ext.god_mode_ped.valid()) {
        if (ext.god_mode_ped.valid() && !handles_equal(ext.god_mode_ped, ped) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.god_mode_ped)) {
            inv_.call<void>(natives::hash::SET_ENTITY_INVINCIBLE, ext.god_mode_ped, false);
        }
        const int32_t pid = inv_.call<int32_t>(natives::hash::PLAYER_ID);
        inv_.call<void>(natives::hash::SET_PLAYER_INVINCIBLE, pid, false);
        inv_.call<void>(natives::hash::SET_ENTITY_INVINCIBLE, ped, false);
        ext.god_mode_ped = {};
        prev_god_mode_ = false;
    }

    // Infinite health
    if (st.infinite_health) {
        int32_t max_hp = inv_.call<int32_t>(natives::hash::GET_PED_MAX_HEALTH, ped);
        if (max_hp < 200) {
            max_hp = 200;
        }
        const int32_t cur_hp = inv_.call<int32_t>(natives::hash::GET_ENTITY_HEALTH, ped);
        if (cur_hp < max_hp) {
            inv_.call<void>(natives::hash::SET_ENTITY_HEALTH, ped, max_hp, vise::NativeHandle{}, false, false);
        }
    }

    // Entity damage proofs bitmask
    const uint32_t proofs_mask =
        (st.bulletproof    ? kProofBullet    : 0u) |
        (st.fireproof      ? kProofFire      : 0u) |
        (st.explosionproof ? kProofExplosion : 0u) |
        (st.meleeproof     ? kProofMelee     : 0u);
    if (proofs_mask != 0u) {
        if (ext.proofs_ped.valid() && !handles_equal(ext.proofs_ped, ped) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.proofs_ped)) {
            inv_.call<void>(natives::hash::SET_ENTITY_PROOFS, ext.proofs_ped, static_cast<uint32_t>(0u), false);
        }
        inv_.call<void>(natives::hash::SET_ENTITY_PROOFS, ped, proofs_mask, false);
        ext.proofs_ped = ped;
        last_proofs_mask_ = proofs_mask;
    } else if (last_proofs_mask_ != 0u || ext.proofs_ped.valid()) {
        if (ext.proofs_ped.valid() && !handles_equal(ext.proofs_ped, ped) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.proofs_ped)) {
            inv_.call<void>(natives::hash::SET_ENTITY_PROOFS, ext.proofs_ped, static_cast<uint32_t>(0u), false);
        }
        inv_.call<void>(natives::hash::SET_ENTITY_PROOFS, ped, static_cast<uint32_t>(0u), false);
        ext.proofs_ped = {};
        last_proofs_mask_ = 0u;
    }

    // No Critical Hits (binary-verified 1.0.2.1 PCF_NoCriticalHits = 209; replaces removed SET_PED_SUFFERS_CRITICAL_HITS)
    if (st.no_critical_hits) {
        if (ext.no_critical_hits_ped.valid() && !handles_equal(ext.no_critical_hits_ped, ped) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.no_critical_hits_ped)) {
            inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, ext.no_critical_hits_ped,
                            natives::ped_config_flag::NO_CRITICAL_HITS, false);
        }
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, ped,
                        natives::ped_config_flag::NO_CRITICAL_HITS, true);
        ext.no_critical_hits_ped = ped;
        prev_no_critical_hits_ = true;
    } else if (prev_no_critical_hits_ || ext.no_critical_hits_ped.valid()) {
        if (ext.no_critical_hits_ped.valid() && !handles_equal(ext.no_critical_hits_ped, ped) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.no_critical_hits_ped)) {
            inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, ext.no_critical_hits_ped,
                            natives::ped_config_flag::NO_CRITICAL_HITS, false);
        }
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, ped,
                        natives::ped_config_flag::NO_CRITICAL_HITS, false);
        ext.no_critical_hits_ped = {};
        prev_no_critical_hits_ = false;
    }

    // No ragdoll (SET_PED_CAN_RAGDOLL + SET_PED_CAN_RAGDOLL_FROM_PLAYER_IMPACT; never removed SET_PED_TO_RAGDOLL)
    if (st.no_ragdoll) {
        if (ext.no_ragdoll_ped.valid() && !handles_equal(ext.no_ragdoll_ped, ped) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.no_ragdoll_ped)) {
            inv_.call<void>(natives::hash::SET_PED_CAN_RAGDOLL, ext.no_ragdoll_ped, true);
            inv_.call<void>(natives::hash::SET_PED_CAN_RAGDOLL_FROM_PLAYER_IMPACT, ext.no_ragdoll_ped, true);
        }
        inv_.call<void>(natives::hash::SET_PED_CAN_RAGDOLL, ped, false);
        inv_.call<void>(natives::hash::SET_PED_CAN_RAGDOLL_FROM_PLAYER_IMPACT, ped, false);
        ext.no_ragdoll_ped = ped;
        prev_no_ragdoll_ = true;
    } else if (prev_no_ragdoll_ || ext.no_ragdoll_ped.valid()) {
        if (ext.no_ragdoll_ped.valid() && !handles_equal(ext.no_ragdoll_ped, ped) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.no_ragdoll_ped)) {
            inv_.call<void>(natives::hash::SET_PED_CAN_RAGDOLL, ext.no_ragdoll_ped, true);
            inv_.call<void>(natives::hash::SET_PED_CAN_RAGDOLL_FROM_PLAYER_IMPACT, ext.no_ragdoll_ped, true);
        }
        inv_.call<void>(natives::hash::SET_PED_CAN_RAGDOLL, ped, true);
        inv_.call<void>(natives::hash::SET_PED_CAN_RAGDOLL_FROM_PLAYER_IMPACT, ped, true);
        ext.no_ragdoll_ped = {};
        prev_no_ragdoll_ = false;
    }

    // Invisible (using verified Scarlett visibility native 0x7CD027BC15860A21)
    if (st.invisible) {
        if (ext.invisible_ped.valid() && !handles_equal(ext.invisible_ped, ped)) {
            restore_ped_visibility_state(inv_, ext.invisible_ped);
        }
        (void)scarlett::set_entity_visibility_safe(inv_, ped, false);
        ext.invisible_ped = ped;
        prev_invisible_ = true;
    } else if (prev_invisible_ || ext.invisible_ped.valid()) {
        if (ext.invisible_ped.valid() && !handles_equal(ext.invisible_ped, ped)) {
            restore_ped_visibility_state(inv_, ext.invisible_ped);
        }
        restore_ped_visibility_state(inv_, ped);
        ext.invisible_ped = {};
        prev_invisible_ = false;
    }

    // Faster run. SET_PED_MOVE_RATE_OVERRIDE is hard-clamped to 1.15 in 1.0.2.1, so it cannot
    // carry 1.5x-3.0x. PLAYER::_SET_SCRIPTED_PLAYER_MOVE_SPEED_MULTIPLIER is the locomotion
    // scale (applied while > 0, product clamped to 4.0 by the consumer at 0x140FDC781).
    // The bool selects the single-multiply path. Move-rate is still written so the anim
    // latch tracks the request up to the engine cap. No per-frame coord/velocity injection.
    auto clear_move_rate = [&](vise::NativeHandle who) {
        if (who.valid() && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, who)) {
            (void)scarlett::set_ped_move_rate_unclamped(who, 1.0f, false);
            inv_.call<void>(natives::hash::CLEAR_PED_MOVE_RATE_OVERRIDE, who);
        }
    };
    const bool on_foot = !get_player_vehicle(ped).valid() && !st.noclip && !freecam;
    if (st.fast_run_mult > 1.01f && on_foot) {
        if (ext.fast_run_ped.valid() && !handles_equal(ext.fast_run_ped, ped)) {
            clear_move_rate(ext.fast_run_ped);
        }
        inv_.call<void>(natives::hash::SET_SCRIPTED_PLAYER_MOVE_SPEED_MULTIPLIER, st.fast_run_mult, true);
        // Bypass SET_PED_MOVE_RATE_OVERRIDE's 1.15f native reject guard by writing CPed move
        // component +0x1D1C/+0x1D20 directly (root-motion locomotion + animation speed).
        if (!scarlett::set_ped_move_rate_unclamped(ped, st.fast_run_mult, true)) {
            inv_.call<void>(natives::hash::SET_PED_MOVE_RATE_OVERRIDE, ped, std::min(st.fast_run_mult, 1.15f));
        }
        ext.fast_run_scripted = true;
        ext.fast_run_ped = ped;
        last_fast_run_mult_ = st.fast_run_mult;
    } else if (last_fast_run_mult_ > 1.01f || ext.fast_run_ped.valid() || ext.fast_run_scripted) {
        if (ext.fast_run_ped.valid() && !handles_equal(ext.fast_run_ped, ped)) {
            clear_move_rate(ext.fast_run_ped);
        }
        clear_move_rate(ped);
        if (ext.fast_run_scripted) {
            inv_.call<void>(natives::hash::RESET_SCRIPTED_PLAYER_MOVE_SPEED_MULTIPLIER);
            ext.fast_run_scripted = false;
        }
        ext.fast_run_ped = {};
        last_fast_run_mult_ = 1.0f;
    }

    // Infinite stamina (binary-verified 1.0.2.1 PCF_InfiniteStamina = 540 + fraction 1.0f + depletion 0.0f + recharge 10.0f)
    if (st.infinite_stamina) {
        if (ext.inf_stamina_ped.valid() && !handles_equal(ext.inf_stamina_ped, ped) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.inf_stamina_ped)) {
            inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, ext.inf_stamina_ped,
                            natives::ped_config_flag::INFINITE_STAMINA, false);
            inv_.call<void>(natives::hash::SET_STAMINA_DEPLETION_MULT, ext.inf_stamina_ped, 1.0f);
            inv_.call<void>(natives::hash::SET_STAMINA_RECHARGE_MULT, ext.inf_stamina_ped, 1.0f);
        }
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, ped,
                        natives::ped_config_flag::INFINITE_STAMINA, true);
        inv_.call<void>(natives::hash::RESTORE_PED_STAMINA, ped, 1.0f);
        inv_.call<void>(natives::hash::SET_STAMINA_DEPLETION_MULT, ped, 0.0f);
        inv_.call<void>(natives::hash::SET_STAMINA_RECHARGE_MULT, ped, 10.0f);
        ext.inf_stamina_ped = ped;
        prev_inf_stamina_ = true;
    } else if (prev_inf_stamina_ || ext.inf_stamina_ped.valid()) {
        if (ext.inf_stamina_ped.valid() && !handles_equal(ext.inf_stamina_ped, ped) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.inf_stamina_ped)) {
            inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, ext.inf_stamina_ped,
                            natives::ped_config_flag::INFINITE_STAMINA, false);
            inv_.call<void>(natives::hash::SET_STAMINA_DEPLETION_MULT, ext.inf_stamina_ped, 1.0f);
            inv_.call<void>(natives::hash::SET_STAMINA_RECHARGE_MULT, ext.inf_stamina_ped, 1.0f);
        }
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, ped,
                        natives::ped_config_flag::INFINITE_STAMINA, false);
        inv_.call<void>(natives::hash::SET_STAMINA_DEPLETION_MULT, ped, 1.0f);
        inv_.call<void>(natives::hash::SET_STAMINA_RECHARGE_MULT, ped, 1.0f);
        ext.inf_stamina_ped = {};
        prev_inf_stamina_ = false;
    }

    // Never Drown (binary-verified 1.0.2.1 PCF_DrownsInWater = 211: false = never drown, true = restored default)
    if (st.never_drown) {
        if (ext.never_drown_ped.valid() && !handles_equal(ext.never_drown_ped, ped) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.never_drown_ped)) {
            inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, ext.never_drown_ped,
                            natives::ped_config_flag::DROWNS_IN_WATER, true);
        }
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, ped,
                        natives::ped_config_flag::DROWNS_IN_WATER, false);
        ext.never_drown_ped = ped;
        prev_never_drown_ = true;
    } else if (prev_never_drown_ || ext.never_drown_ped.valid()) {
        if (ext.never_drown_ped.valid() && !handles_equal(ext.never_drown_ped, ped) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.never_drown_ped)) {
            inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, ext.never_drown_ped,
                            natives::ped_config_flag::DROWNS_IN_WATER, true);
        }
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, ped,
                        natives::ped_config_flag::DROWNS_IN_WATER, true);
        ext.never_drown_ped = {};
        prev_never_drown_ = false;
    }

    // Infinite breath underwater
    if (st.infinite_breath) {
        breath_timer_ += dt;
        if (breath_timer_ >= 0.25) {
            breath_timer_ = 0.0;
            inv_.call<void>(natives::hash::REFILL_BREATH, false, 100.0f);
        }
    }

    apply_noclip_tick(ped, dt);

    // No Gravity & Super Jump (only when on foot and not in noclip)
    const bool in_veh = get_player_vehicle(ped).valid();
    const bool fg = is_game_foreground();
    const bool space_now = fg && key_down(VK_SPACE);
    const bool space_edge = space_now && !prev_space_down_;
    prev_space_down_ = space_now;

    if (super_jump_cooldown_ > 0.0) {
        super_jump_cooldown_ = std::max(0.0, super_jump_cooldown_ - dt);
    }

    if (st.low_gravity) {
        if (ext.no_gravity_ped.valid() && !handles_equal(ext.no_gravity_ped, ped)) {
            restore_ped_gravity_state(inv_, ext.no_gravity_ped);
        }
        inv_.call<void>(natives::hash::SET_ENTITY_HAS_GRAVITY, ped, false);
        ext.no_gravity_ped = ped;
        prev_low_gravity_ = true;

        if (!in_veh && !st.noclip && space_now) {
            auto vel = get_entity_root_velocity(inv_, ped);
            if (finite_vec3(vel)) {
                vel.z = std::clamp(vel.z + 12.0f * static_cast<float>(dt), 2.5f, 8.5f);
                inv_.call<void>(natives::hash::SET_ENTITY_VELOCITY, ped, vel);
            }
        }
    } else if (prev_low_gravity_ || ext.no_gravity_ped.valid()) {
        if (ext.no_gravity_ped.valid() && !handles_equal(ext.no_gravity_ped, ped)) {
            restore_ped_gravity_state(inv_, ext.no_gravity_ped);
        }
        restore_ped_gravity_state(inv_, ped);
        ext.no_gravity_ped = {};
        prev_low_gravity_ = false;
    }

    // Super Jump: set CPlayerInfo+0x14 bit 0x08 AND boost vertical + forward velocity on a genuine
    // jump rising edge (works on both keyboard Space and controller jump buttons, Jason/Lucia/NPCs).
    if (st.super_jump && !in_veh && !st.noclip) {
        (void)scarlett::apply_player_reset_flags(ped, scarlett::kPlayerResetSuperJump);
        const auto vel = get_entity_root_velocity(inv_, ped);
        if (finite_vec3(vel)) {
            const bool jump_rise = (prev_ped_vel_z_ < 1.2f && vel.z >= 1.8f);
            const bool space_jump = (space_edge && vel.z >= 0.35f && vel.z < 6.0f);
            if (super_jump_cooldown_ <= 0.0 && (jump_rise || space_jump)) {
                const vise::Vec3 boost{
                    std::clamp(vel.x * 1.35f, -22.0f, 22.0f),
                    std::clamp(vel.y * 1.35f, -22.0f, 22.0f),
                    14.5f,
                };
                inv_.call<void>(natives::hash::SET_ENTITY_VELOCITY, ped, boost);
                super_jump_cooldown_ = 0.65;
            }
            prev_ped_vel_z_ = vel.z;
        }
    } else {
        prev_ped_vel_z_ = 0.0f;
    }
}

void Trainer::apply_wanted_tick(vise::NativeHandle ped) {
    auto& ext = runtime_ext(this);
    WantedState wst{};
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        wst = wanted_;
    }

    if (wst.never_wanted) {
        inv_.call<void>(natives::hash::SET_MAX_WANTED_LEVEL, static_cast<int32_t>(0));
        inv_.call<void>(natives::hash::CLEAR_PLAYER_WANTED_LEVEL, ped);
        prev_never_wanted_ = true;
    } else if (prev_never_wanted_) {
        inv_.call<void>(natives::hash::SET_MAX_WANTED_LEVEL,
                        static_cast<int32_t>(std::clamp(wst.max_wanted_level, 0, kMaxWantedStars)));
        prev_never_wanted_ = false;
    }

    if (wst.crimes_no_stars) {
        if (ext.crimes_no_stars_ped.valid() && !handles_equal(ext.crimes_no_stars_ped, ped) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.crimes_no_stars_ped)) {
            inv_.call<void>(natives::hash::SET_WANTED_ACTION_IGNORED_FOR_PED, ext.crimes_no_stars_ped, false);
        }
        inv_.call<void>(natives::hash::SET_WANTED_ACTION_IGNORED_FOR_PED, ped, true);
        ext.crimes_no_stars_ped = ped;
        prev_crimes_no_stars_ = true;
    } else if (prev_crimes_no_stars_ || ext.crimes_no_stars_ped.valid()) {
        if (ext.crimes_no_stars_ped.valid() && !handles_equal(ext.crimes_no_stars_ped, ped) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.crimes_no_stars_ped)) {
            inv_.call<void>(natives::hash::SET_WANTED_ACTION_IGNORED_FOR_PED, ext.crimes_no_stars_ped, false);
        }
        inv_.call<void>(natives::hash::SET_WANTED_ACTION_IGNORED_FOR_PED, ped, false);
        ext.crimes_no_stars_ped = {};
        prev_crimes_no_stars_ = false;
    }

    auto set_story_ignore_flags = [this](vise::NativeHandle p, bool police_only, bool enable) {
        if (!p.valid() || !inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, p)) {
            return;
        }
        // Story-mode ePedScriptConfigFlags (credit: joeplenty/menyoo-dx12):
        // 7=DontInfluenceWantedLevel, 96=DontBehaveLikeLaw, 97=DisablePoliceInvestigatingBody,
        // 113=CantWitnessCrimes, 57=Avoidance_Ignored_by_All, 193=DontAttackPlayerWithoutWantedLevel.
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, p, static_cast<int32_t>(7), enable);
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, p, static_cast<int32_t>(96), enable);
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, p, static_cast<int32_t>(97), enable);
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, p, static_cast<int32_t>(113), enable);
        if (!police_only) {
            inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, p, static_cast<int32_t>(57), enable);
            inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, p, static_cast<int32_t>(193), enable);
        }
    };

    if (wst.police_ignore) {
        if (ext.police_ignore_ped.valid() && !handles_equal(ext.police_ignore_ped, ped) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.police_ignore_ped)) {
            inv_.call<void>(natives::hash::SET_POLICE_IGNORE_PLAYER, ext.police_ignore_ped, false);
            set_story_ignore_flags(ext.police_ignore_ped, true, false);
        }
        inv_.call<void>(natives::hash::SET_POLICE_IGNORE_PLAYER, ped, true);
        set_story_ignore_flags(ped, true, true);
        ext.police_ignore_ped = ped;
        prev_police_ignore_ = true;
    } else if (prev_police_ignore_ || ext.police_ignore_ped.valid()) {
        if (ext.police_ignore_ped.valid() && !handles_equal(ext.police_ignore_ped, ped) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.police_ignore_ped)) {
            inv_.call<void>(natives::hash::SET_POLICE_IGNORE_PLAYER, ext.police_ignore_ped, false);
            set_story_ignore_flags(ext.police_ignore_ped, true, false);
        }
        inv_.call<void>(natives::hash::SET_POLICE_IGNORE_PLAYER, ped, false);
        if (!wst.everyone_ignore) {
            set_story_ignore_flags(ped, true, false);
        }
        ext.police_ignore_ped = {};
        prev_police_ignore_ = false;
    }

    if (wst.everyone_ignore) {
        if (ext.everyone_ignore_ped.valid() && !handles_equal(ext.everyone_ignore_ped, ped) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.everyone_ignore_ped)) {
            inv_.call<void>(natives::hash::SET_EVERYONE_IGNORE_PLAYER, ext.everyone_ignore_ped, false);
            set_story_ignore_flags(ext.everyone_ignore_ped, false, false);
        }
        inv_.call<void>(natives::hash::SET_EVERYONE_IGNORE_PLAYER, ped, true);
        set_story_ignore_flags(ped, false, true);
        ext.everyone_ignore_ped = ped;
        prev_everyone_ignore_ = true;
    } else if (prev_everyone_ignore_ || ext.everyone_ignore_ped.valid()) {
        if (ext.everyone_ignore_ped.valid() && !handles_equal(ext.everyone_ignore_ped, ped) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.everyone_ignore_ped)) {
            inv_.call<void>(natives::hash::SET_EVERYONE_IGNORE_PLAYER, ext.everyone_ignore_ped, false);
            set_story_ignore_flags(ext.everyone_ignore_ped, false, false);
        }
        inv_.call<void>(natives::hash::SET_EVERYONE_IGNORE_PLAYER, ped, false);
        set_story_ignore_flags(ped, false, false);
        if (wst.police_ignore) {
            set_story_ignore_flags(ped, true, true);
        }
        ext.everyone_ignore_ped = {};
        prev_everyone_ignore_ = false;
    }
}

void Trainer::apply_vehicle_tick(vise::NativeHandle ped, double dt) {
    auto& ext = runtime_ext(this);
    VehicleState vst{};
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        vst = vehicle_;
    }

    const auto veh = get_player_vehicle(ped);

    if (!vst.no_gravity && (prev_veh_no_grav_ || ext.no_gravity_veh.valid())) {
        if (ext.no_gravity_veh.valid() && !handles_equal(ext.no_gravity_veh, veh)) {
            restore_veh_gravity_state(inv_, ext.no_gravity_veh);
        }
        if (veh.valid()) {
            restore_veh_gravity_state(inv_, veh);
        }
        ext.no_gravity_veh = {};
        prev_veh_no_grav_ = false;
    }

    if (!vst.god_mode && (prev_veh_god_ || ext.god_mode_veh.valid())) {
        if (ext.god_mode_veh.valid() && !handles_equal(ext.god_mode_veh, veh) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.god_mode_veh)) {
            apply_vehicle_godmode_flags(inv_, ext.god_mode_veh, false);
        }
        if (veh.valid()) {
            apply_vehicle_godmode_flags(inv_, veh, false);
        }
        ext.god_mode_veh = {};
        prev_veh_god_ = false;
    }

    if (!vst.infinite_fuel && (prev_veh_inf_fuel_ || ext.inf_fuel_veh.valid())) {
        if (ext.inf_fuel_veh.valid() && !handles_equal(ext.inf_fuel_veh, veh) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.inf_fuel_veh)) {
            inv_.call<void>(natives::hash::SET_MIN_PETROL_LEVEL_FRACTION, ext.inf_fuel_veh, 0.0f);
        }
        if (veh.valid()) {
            inv_.call<void>(natives::hash::SET_MIN_PETROL_LEVEL_FRACTION, veh, 0.0f);
        }
        ext.inf_fuel_veh = {};
        prev_veh_inf_fuel_ = false;
    }

    if (!vst.burnout && (prev_veh_burnout_ || ext.burnout_veh.valid())) {
        if (ext.burnout_veh.valid() &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.burnout_veh)) {
            inv_.call<void>(natives::hash::SET_VEHICLE_BURNOUT, ext.burnout_veh, false);
        }
        ext.burnout_veh = {};
        prev_veh_burnout_ = false;
    }

    // Seatbelt (binary-verified 1.0.2.1 PCF_DisableExitThroughWindscreen = 6 [true = ON, NOT GTA V 32!]
    // + SET_PED_CAN_BE_KNOCKED_OFF_VEHICLE(ped, 1) for bikes)
    auto apply_seatbelt_flags = [this](vise::NativeHandle p, bool on) {
        if (!p.valid() || !inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, p)) {
            return;
        }
        // Full 1.0.2.1 Seatbelt ePedScriptConfigFlags (credit: joeplenty/menyoo-dx12):
        // 3=DontAllowToBeDraggedOutOfVehicle, 6=DisableExitThroughWindscreen,
        // 21=FallsOutOfVehicleWhenKilled, 37=CanActivateRagdollWhenVehicleUpsideDown,
        // 90=DisableJumpingFromVehiclesAfterLeader, 125=DisableDragDamage.
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, p,
                        natives::ped_config_flag::DISABLE_EXIT_THROUGH_WINDSCREEN, on);
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, p, static_cast<int32_t>(3), on);
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, p, static_cast<int32_t>(21), !on);
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, p, static_cast<int32_t>(37), !on);
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, p, static_cast<int32_t>(90), on);
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, p, static_cast<int32_t>(125), on);
        inv_.call<void>(natives::hash::SET_PED_CAN_BE_KNOCKED_OFF_VEHICLE, p, static_cast<int32_t>(on ? 1 : 0));
    };

    if (vst.seatbelt) {
        if (ext.seatbelt_ped.valid() && !handles_equal(ext.seatbelt_ped, ped)) {
            apply_seatbelt_flags(ext.seatbelt_ped, false);
        }
        apply_seatbelt_flags(ped, true);
        ext.seatbelt_ped = ped;
        prev_seatbelt_ = true;
    } else if (prev_seatbelt_ || ext.seatbelt_ped.valid()) {
        if (ext.seatbelt_ped.valid() && !handles_equal(ext.seatbelt_ped, ped)) {
            apply_seatbelt_flags(ext.seatbelt_ped, false);
        }
        apply_seatbelt_flags(ped, false);
        ext.seatbelt_ped = {};
        prev_seatbelt_ = false;
    }

    // Prevent Auto-Shuffle to Driver (binary-verified 1.0.2.1 PCF_PreventAutoShuffleToDriversSeat = 51)
    if (vst.prevent_auto_shuffle) {
        if (ext.prevent_auto_shuffle_ped.valid() && !handles_equal(ext.prevent_auto_shuffle_ped, ped) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.prevent_auto_shuffle_ped)) {
            inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, ext.prevent_auto_shuffle_ped,
                            natives::ped_config_flag::PREVENT_AUTO_SHUFFLE_TO_DRIVERS_SEAT, false);
        }
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, ped,
                        natives::ped_config_flag::PREVENT_AUTO_SHUFFLE_TO_DRIVERS_SEAT, true);
        ext.prevent_auto_shuffle_ped = ped;
        prev_prevent_auto_shuffle_ = true;
    } else if (prev_prevent_auto_shuffle_ || ext.prevent_auto_shuffle_ped.valid()) {
        if (ext.prevent_auto_shuffle_ped.valid() && !handles_equal(ext.prevent_auto_shuffle_ped, ped) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.prevent_auto_shuffle_ped)) {
            inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, ext.prevent_auto_shuffle_ped,
                            natives::ped_config_flag::PREVENT_AUTO_SHUFFLE_TO_DRIVERS_SEAT, false);
        }
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, ped,
                        natives::ped_config_flag::PREVENT_AUTO_SHUFFLE_TO_DRIVERS_SEAT, false);
        ext.prevent_auto_shuffle_ped = {};
        prev_prevent_auto_shuffle_ = false;
    }

    // Restore nitrous mod if toggled off or left vehicle
    if (!vst.infinite_nitrous || !veh.valid() ||
        (nitrous_.vehicle.valid() && !handles_equal(nitrous_.vehicle, veh))) {
        if (nitrous_.vehicle.valid() && (nitrous_.installing || nitrous_.active)) {
            if (inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, nitrous_.vehicle) &&
                nitrous_.original_part != scarlett::kNitrousPartHash) {
                inv_.call<void>(natives::hash::SET_VEHICLE_MOD_REMOVE, nitrous_.vehicle, scarlett::kNitrousPartHash);
                if (nitrous_.original_part != 0u) {
                    inv_.call<void>(natives::hash::SET_VEHICLE_MOD_ADD, nitrous_.vehicle, nitrous_.original_part, false);
                }
            }
            nitrous_ = {};
        }
    }

    // Restore vehicle invisibility (ENTITY::RESET_ENTITY_ALPHA) when toggled off, exiting vehicle, or switching vehicles
    if (!vst.vehicle_invisible || !veh.valid() ||
        (ext.invisible_veh.valid() && !handles_equal(ext.invisible_veh, veh))) {
        if (ext.invisible_veh.valid() &&
            (!vst.vehicle_invisible || !veh.valid() || !handles_equal(ext.invisible_veh, veh))) {
            restore_veh_visibility_state(inv_, ext.invisible_veh);
            ext.invisible_veh = {};
        }
        if (!vst.vehicle_invisible && prev_veh_invisible_) {
            if (veh.valid()) {
                restore_veh_visibility_state(inv_, veh);
            }
            prev_veh_invisible_ = false;
        }
    }

    if (!veh.valid()) {
        last_veh_handle_ = {};
        veh_rainbow_timer_ = 0.0;
        return;
    }

    last_veh_handle_ = veh;

    // Vehicle God Mode (normalized [0..1] part health + GlobalECS_G15/G17/C01 protection flags)
    if (vst.god_mode) {
        const bool newly_enabled_or_switched = !prev_veh_god_ || !handles_equal(ext.god_mode_veh, veh);
        if (ext.god_mode_veh.valid() && !handles_equal(ext.god_mode_veh, veh) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.god_mode_veh)) {
            apply_vehicle_godmode_flags(inv_, ext.god_mode_veh, false);
        }
        if (newly_enabled_or_switched || inv_.call<bool>(natives::hash::GET_ENTITY_CAN_BE_DAMAGED, veh)) {
            apply_vehicle_godmode_flags(inv_, veh, true);
            inv_.call<void>(natives::hash::SET_VEHICLE_ENGINE_HEALTH, veh, 1.0f);
            inv_.call<void>(natives::hash::SET_VEHICLE_BODY_HEALTH, veh, 1.0f);
            inv_.call<void>(natives::hash::SET_VEHICLE_PETROL_TANK_HEALTH, veh, 1.0f);
        }
        ext.god_mode_veh = veh;
        prev_veh_god_ = true;
    }

    // Auto-Repair (silently repairs chassis, burst tyres, and normalized [0..1] part health every ~0.5s when damaged)
    if (vst.auto_repair || vst.god_mode) {
        veh_repair_timer_ += dt;
        if (veh_repair_timer_ >= 0.5) {
            veh_repair_timer_ = 0.0;
            bool any_burst = false;
            for (int32_t tyre = 0; tyre < 6; ++tyre) {
                if (inv_.call<bool>(natives::hash::IS_VEHICLE_TYRE_BURST, veh, tyre, false)) {
                    any_burst = true;
                    inv_.call<void>(natives::hash::SET_VEHICLE_TYRE_FIXED, veh, tyre);
                }
            }
            bool damaged = any_burst;
            if (!damaged && vst.auto_repair) {
                const float eng = inv_.call<float>(natives::hash::GET_VEHICLE_ENGINE_HEALTH, veh);
                const float body = inv_.call<float>(natives::hash::GET_VEHICLE_BODY_HEALTH, veh);
                const float tank = inv_.call<float>(natives::hash::GET_VEHICLE_PETROL_TANK_HEALTH, veh);
                damaged = (!std::isfinite(eng) || eng < 0.995f) ||
                          (!std::isfinite(body) || body < 0.995f) ||
                          (!std::isfinite(tank) || tank < 0.995f);
            }
            if (damaged) {
                inv_.call<void>(natives::hash::SET_VEHICLE_FIXED, veh);
                inv_.call<void>(natives::hash::SET_VEHICLE_ENGINE_HEALTH, veh, 1.0f);
                inv_.call<void>(natives::hash::SET_VEHICLE_BODY_HEALTH, veh, 1.0f);
                inv_.call<void>(natives::hash::SET_VEHICLE_PETROL_TANK_HEALTH, veh, 1.0f);
            }
        }
    }

    // Bulletproof tyres
    if (vst.bulletproof_tyres) {
        inv_.call<void>(natives::hash::SET_VEHICLE_TYRES_CAN_BURST, veh, false);
    }

    // Auto-clean (exterior + interior)
    if (vst.auto_clean) {
        inv_.call<void>(natives::hash::SET_VEHICLE_DIRT_LEVEL, veh, 0.0f);
        inv_.call<void>(natives::hash::RESET_ALL_VEHICLE_DIRT, veh);
    }

    // Auto-flip upright (binary-verified 5-cell SET_VEHICLE_ON_GROUND_PROPERLY: veh, false, 0, false)
    if (vst.auto_flip) {
        veh_flip_timer_ += dt;
        if (veh_flip_timer_ >= 0.35) {
            veh_flip_timer_ = 0.0;
            const bool on_wheels = inv_.call<bool>(natives::hash::IS_VEHICLE_ON_ALL_WHEELS, veh);
            const float speed = inv_.call<float>(natives::hash::GET_ENTITY_SPEED, veh);
            if (!on_wheels && speed < 3.0f) {
                inv_.call<bool>(natives::hash::SET_VEHICLE_ON_GROUND_PROPERLY,
                                veh, false, static_cast<int32_t>(0), false);
            }
        }
    }

    // Vehicle No Gravity
    if (vst.no_gravity) {
        if (ext.no_gravity_veh.valid() && !handles_equal(ext.no_gravity_veh, veh)) {
            restore_veh_gravity_state(inv_, ext.no_gravity_veh);
        }
        inv_.call<void>(natives::hash::SET_VEHICLE_GRAVITY, veh, false);
        ext.no_gravity_veh = veh;
        prev_veh_no_grav_ = true;
    }

    // Burnout
    if (vst.burnout) {
        veh_burnout_timer_ += dt;
        if (!handles_equal(ext.burnout_veh, veh) || veh_burnout_timer_ >= 0.75) {
            veh_burnout_timer_ = 0.0;
            inv_.call<void>(natives::hash::SET_VEHICLE_BURNOUT, veh, true);
            ext.burnout_veh = veh;
            prev_veh_burnout_ = true;
        }
    }

    // Top speed multiplier (converts 1.0x..5.0x into pctDelta [-99..100] + cheat power mult)
    if (vst.top_speed_mult > 1.01f) {
        apply_vehicle_top_speed_mult(inv_, veh, vst.top_speed_mult);
        ext.top_speed_veh = veh;
    } else if (ext.top_speed_veh.valid() && handles_equal(ext.top_speed_veh, veh)) {
        apply_vehicle_top_speed_mult(inv_, veh, 1.0f);
        ext.top_speed_veh = {};
    }

    // Horn Boost ('E' / VK_E while menu is closed adds smooth forward velocity)
    bool freecam_on = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        freecam_on = camera_.freecam;
    }
    if (vst.horn_boost && !freecam_on && !menu_open_.load(std::memory_order_acquire) &&
        is_game_foreground() && key_down('E')) {
        const auto fwd = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_FORWARD_VECTOR, veh);
        auto vel = get_entity_root_velocity(inv_, veh);
        if (finite_vec3(fwd) && finite_vec3(vel)) {
            const float flen = std::sqrt(fwd.x * fwd.x + fwd.y * fwd.y + fwd.z * fwd.z);
            if (flen > 0.001f) {
                const float add = 45.0f * static_cast<float>(dt);
                vel.x += (fwd.x / flen) * add;
                vel.y += (fwd.y / flen) * add;
                vel.z += (fwd.z / flen) * add;
                const float spd = std::sqrt(vel.x * vel.x + vel.y * vel.y + vel.z * vel.z);
                if (spd > vst.boost_speed && spd > 0.001f) {
                    const float scale = vst.boost_speed / spd;
                    vel.x *= scale;
                    vel.y *= scale;
                    vel.z *= scale;
                }
                inv_.call<void>(natives::hash::SET_ENTITY_VELOCITY, veh, vel);
            }
        }
    }

    // Rainbow Paint Cycle (cycles through verified 1.0.2.1 curated paint presets every ~0.45s)
    if (vst.rainbow_paint) {
        veh_rainbow_timer_ += dt;
        if (veh_rainbow_timer_ >= 0.45) {
            veh_rainbow_timer_ = 0.0;
            const auto& preset = scarlett::kVehiclePaintPresets[
                veh_rainbow_index_ % scarlett::kVehiclePaintPresets.size()];
            veh_rainbow_index_ = (veh_rainbow_index_ + 1u) % scarlett::kVehiclePaintPresets.size();
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                vehicle_.last_paint_preset_name = preset.name;
            }
            if (cached_paint_catalog_.empty()) {
                cached_paint_catalog_ = scarlett::enumerate_paint_mod_items(inv_);
            }
            uint32_t primary_hash = 0u;
            uint32_t secondary_hash = 0u;
            const bool ok1 = scarlett::find_closest_paint_mod_item(
                cached_paint_catalog_, preset.primary_r, preset.primary_g, preset.primary_b,
                scarlett::kSlotPaint1, primary_hash);
            const bool ok2 = scarlett::find_closest_paint_mod_item(
                cached_paint_catalog_, preset.secondary_r, preset.secondary_g, preset.secondary_b,
                scarlett::kSlotPaint2, secondary_hash);
            if (ok1) {
                inv_.call<void>(natives::hash::SET_VEHICLE_MOD_ADD, veh, primary_hash, false);
            }
            if (ok2 && secondary_hash != primary_hash) {
                inv_.call<void>(natives::hash::SET_VEHICLE_MOD_ADD, veh, secondary_hash, false);
            }
        }
    } else {
        veh_rainbow_timer_ = 0.0;
    }

    // Vehicle Invisibility (verified ENTITY::SET_ENTITY_ALPHA 0xE2618458F20896D4)
    if (vst.vehicle_invisible) {
        inv_.call<void>(natives::hash::SET_ENTITY_ALPHA, veh, static_cast<int32_t>(0), false);
        ext.invisible_veh = veh;
        prev_veh_invisible_ = true;
    }

    // Infinite Fuel: locks CVehicleECS_C12 CFuelTank min-level fraction at 1.0f
    if (vst.infinite_fuel) {
        if (ext.inf_fuel_veh.valid() && !handles_equal(ext.inf_fuel_veh, veh) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.inf_fuel_veh)) {
            inv_.call<void>(natives::hash::SET_MIN_PETROL_LEVEL_FRACTION, ext.inf_fuel_veh, 0.0f);
        }
        inv_.call<void>(natives::hash::SET_MIN_PETROL_LEVEL_FRACTION, veh, 1.0f);
        inv_.call<void>(natives::hash::SET_PETROL_LEVEL_FRACTION, veh, 1.0f);
        ext.inf_fuel_veh = veh;
        prev_veh_inf_fuel_ = true;
    }

    // Real Infinite Nitrous: ensures CVehicleECS_C12 nitrous capacity via _OVERRIDE_NITROUS_CAPACITY
    // (works on any powertrain vehicle) + installs BOOST mod part if available, then keeps level at 1.0f.
    if (vst.infinite_nitrous) {
        if (!inv_.call<bool>(natives::hash::HAS_NITROUS, veh)) {
            inv_.call<void>(natives::hash::OVERRIDE_NITROUS_CAPACITY, veh, 100.0f);
        }
        inv_.call<void>(natives::hash::SET_NITROUS_LEVEL, veh, 1.0f);

        if (!nitrous_.installing && !nitrous_.active) {
            uint32_t orig_part = 0u;
            if (scarlett::read_vehicle_mod_part(veh, scarlett::kNitrousCategoryHash, orig_part)) {
                nitrous_.vehicle = veh;
                nitrous_.original_part = orig_part;
                nitrous_.installing = true;
                nitrous_.active = false;
                nitrous_.elapsed_sec = 0.0;
                if (orig_part != scarlett::kNitrousPartHash) {
                    if (orig_part != 0u) {
                        inv_.call<void>(natives::hash::SET_VEHICLE_MOD_REMOVE, veh, orig_part);
                    }
                    inv_.call<void>(natives::hash::SET_VEHICLE_MOD_ADD, veh, scarlett::kNitrousPartHash, false);
                }
            }
        } else if (nitrous_.installing) {
            nitrous_.elapsed_sec += dt;
            uint32_t cur_part = 0u;
            if (scarlett::read_vehicle_mod_part(veh, scarlett::kNitrousCategoryHash, cur_part) &&
                cur_part == scarlett::kNitrousPartHash) {
                nitrous_.installing = false;
                nitrous_.active = true;
                notify("Nitrous installed & active");
            } else if (nitrous_.elapsed_sec > 5.0) {
                // Keep direct _OVERRIDE_NITROUS_CAPACITY + _SET_NITROUS_LEVEL active even without BOOST mod slot.
                nitrous_.installing = false;
                nitrous_.active = true;
            }
        }
    }
}

bool Trainer::raycast_from_camera(vise::NativeHandle ignore_ent, float max_dist, vise::Vec3& out_hit) const {
    vise::NativeHandle unused_entity{};
    return raycast_from_camera_ex(ignore_ent, max_dist, out_hit, unused_entity, nullptr);
}

bool Trainer::raycast_from_camera_ex(vise::NativeHandle ignore_ent, float max_dist,
                                     vise::Vec3& out_hit, vise::NativeHandle& out_entity,
                                     vise::Vec3* out_forward) const {
    out_entity = {};
    if (!inv_.ready()) {
        return false;
    }
    const auto cam_pos = inv_.call<vise::Vec3>(natives::hash::GET_GAMEPLAY_CAM_COORD);
    const auto cam_rot = inv_.call<vise::Vec3>(natives::hash::GET_GAMEPLAY_CAM_ROT, static_cast<int32_t>(2));
    if (!finite_vec3(cam_pos) || !finite_vec3(cam_rot)) {
        return false;
    }
    const auto fwd = cam_rot_rad_to_forward(cam_rot);
    if (out_forward != nullptr) {
        *out_forward = fwd;
    }

    const vise::Vec3 start_pos{
        cam_pos.x + fwd.x * 1.25f,
        cam_pos.y + fwd.y * 1.25f,
        cam_pos.z + fwd.z * 1.25f,
    };
    const vise::Vec3 end_pos{
        cam_pos.x + fwd.x * max_dist,
        cam_pos.y + fwd.y * max_dist,
        cam_pos.z + fwd.z * max_dist,
    };

    const int32_t handle = inv_.call<int32_t>(
        natives::hash::START_EXPENSIVE_SYNC_LOS_PROBE,
        start_pos, end_pos, static_cast<int32_t>(-1), ignore_ent, static_cast<int32_t>(4));
    if (handle == 0) {
        return false;
    }

    int32_t did_hit = 0;
    natives::AlignedVec3 hit_coords{};
    natives::AlignedVec3 hit_normal{};
    vise::NativeHandle hit_entity{};

    const int32_t status = inv_.call<int32_t>(
        natives::hash::GET_SHAPE_TEST_RESULT,
        handle, &did_hit, &hit_coords, &hit_normal, &hit_entity, false);
    if (status == 2 && did_hit != 0) {
        out_hit = hit_coords.to_vec3();
        out_entity = hit_entity;
        return finite_vec3(out_hit);
    }
    return false;
}

void Trainer::apply_weapon_tick(vise::NativeHandle ped, double dt) {
    auto& ext = runtime_ext(this);
    WeaponState wst{};
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        wst = weapon_;
    }

    // Infinite Ammo (all weapons) -> WEAPON::_SET_PED_INFINITE_AMMO_ALL
    if (wst.infinite_ammo) {
        if (ext.inf_ammo_ped.valid() && !handles_equal(ext.inf_ammo_ped, ped) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.inf_ammo_ped)) {
            inv_.call<void>(natives::hash::SET_PED_INFINITE_AMMO_ALL, ext.inf_ammo_ped, false);
        }
        inv_.call<void>(natives::hash::SET_PED_INFINITE_AMMO_ALL, ped, true);
        ext.inf_ammo_ped = ped;
        prev_inf_ammo_ = true;
    } else if (prev_inf_ammo_ || ext.inf_ammo_ped.valid()) {
        if (ext.inf_ammo_ped.valid() && !handles_equal(ext.inf_ammo_ped, ped) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.inf_ammo_ped)) {
            inv_.call<void>(natives::hash::SET_PED_INFINITE_AMMO_ALL, ext.inf_ammo_ped, false);
        }
        inv_.call<void>(natives::hash::SET_PED_INFINITE_AMMO_ALL, ped, false);
        ext.inf_ammo_ped = {};
        prev_inf_ammo_ = false;
    }

    // No Reload / Infinite Clip -> WEAPON::_SET_PED_INFINITE_AMMO_CLIP
    if (wst.no_reload) {
        if (ext.no_reload_ped.valid() && !handles_equal(ext.no_reload_ped, ped) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.no_reload_ped)) {
            inv_.call<void>(natives::hash::SET_PED_INFINITE_AMMO_CLIP, ext.no_reload_ped, false);
        }
        inv_.call<void>(natives::hash::SET_PED_INFINITE_AMMO_CLIP, ped, true);
        ext.no_reload_ped = ped;
        prev_no_reload_ = true;
    } else if (prev_no_reload_ || ext.no_reload_ped.valid()) {
        if (ext.no_reload_ped.valid() && !handles_equal(ext.no_reload_ped, ped) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.no_reload_ped)) {
            inv_.call<void>(natives::hash::SET_PED_INFINITE_AMMO_CLIP, ext.no_reload_ped, false);
        }
        inv_.call<void>(natives::hash::SET_PED_INFINITE_AMMO_CLIP, ped, false);
        ext.no_reload_ped = {};
        prev_no_reload_ = false;
    }

    // Persistent Explosive Ammo (CPlayerInfo+0x10A bit 0 + per-frame CPlayerInfo+0x14 bit 0x01)
    if (wst.explosive_ammo) {
        const int32_t pid = inv_.call<int32_t>(natives::hash::PLAYER_ID);
        inv_.call<void>(natives::hash::SET_EXPLOSIVE_AMMO_CHEAT, pid, true);
        (void)scarlett::apply_player_reset_flags(ped, scarlett::kPlayerResetExplosiveAmmo);
        prev_explosive_ammo_ = true;
    } else if (prev_explosive_ammo_) {
        const int32_t pid = inv_.call<int32_t>(natives::hash::PLAYER_ID);
        inv_.call<void>(natives::hash::SET_EXPLOSIVE_AMMO_CHEAT, pid, false);
        prev_explosive_ammo_ = false;
    }

    // Persistent Fire Ammo (CPlayerInfo+0x10A bit 1 + per-frame CPlayerInfo+0x14 bit 0x02)
    if (wst.fire_ammo) {
        const int32_t pid = inv_.call<int32_t>(natives::hash::PLAYER_ID);
        inv_.call<void>(natives::hash::SET_FORCE_PLAYER_CHEAT_FLAG, pid, true);
        (void)scarlett::apply_player_reset_flags(ped, scarlett::kPlayerResetFireAmmo);
        prev_fire_ammo_ = true;
    } else if (prev_fire_ammo_) {
        const int32_t pid = inv_.call<int32_t>(natives::hash::PLAYER_ID);
        inv_.call<void>(natives::hash::SET_FORCE_PLAYER_CHEAT_FLAG, pid, false);
        prev_fire_ammo_ = false;
    }

    // Outgoing Damage Multiplier / One-Hit Kill -> PED::_SET_DAMAGE_MODIFIER_FOR_DAMAGE_TYPE(0..18)
    const float effective_dmg_mult = wst.one_hit_kill ? kOneHitKillDamageMult : sanitize_damage_mult(wst.damage_mult);
    const bool dmg_mod_active = wst.one_hit_kill || std::fabs(effective_dmg_mult - 1.0f) > 0.001f;
    if (dmg_mod_active) {
        if (ext.damage_mod_ped.valid() && !handles_equal(ext.damage_mod_ped, ped) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.damage_mod_ped)) {
            apply_outgoing_damage_modifier(inv_, ext.damage_mod_ped, 1.0f);
        }
        apply_outgoing_damage_modifier(inv_, ped, effective_dmg_mult);
        ext.damage_mod_ped = ped;
        prev_damage_mod_ = true;
    } else if (prev_damage_mod_ || ext.damage_mod_ped.valid()) {
        if (ext.damage_mod_ped.valid() && !handles_equal(ext.damage_mod_ped, ped) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.damage_mod_ped)) {
            apply_outgoing_damage_modifier(inv_, ext.damage_mod_ped, 1.0f);
        }
        apply_outgoing_damage_modifier(inv_, ped, 1.0f);
        ext.damage_mod_ped = {};
        prev_damage_mod_ = false;
    }

    // Reconcile persisted/configured longarm carry limit whenever inventory ID or target diverges.
    const int desired_longarm = std::clamp(wst.longarm_carry_limit, kMinLongarmCarryLimit, kMaxLongarmCarryLimit);
    if (desired_longarm != kMinLongarmCarryLimit ||
        longarm_limit_modified_ ||
        ext.longarm_limit_applied != desired_longarm) {
        const int32_t cur_inv_id = inv_.call<int32_t>(natives::hash::INVENTORY_GET_INVENTORY_ID_FROM_PED, ped);
        if (cur_inv_id != -1 && cur_inv_id != 0 &&
            (cur_inv_id != ext.longarm_limit_inv_id || desired_longarm != ext.longarm_limit_applied)) {
            (void)inv_.call<bool>(natives::hash::SET_LONGARM_CARRY_LIMIT,
                                  cur_inv_id,
                                  static_cast<uint32_t>(desired_longarm));
            ext.longarm_limit_inv_id = cur_inv_id;
            ext.longarm_limit_applied = desired_longarm;
            longarm_limit_modified_ = (desired_longarm != kMinLongarmCarryLimit);
        }
    }

    if (special_ammo_cooldown_ > 0.0) {
        special_ammo_cooldown_ = std::max(0.0, special_ammo_cooldown_ - dt);
    }

    const bool any_special = wst.teleport_gun || wst.explosion_gun || wst.airstrike_gun ||
                             wst.delete_gun || wst.vehicle_cannon || wst.launch_gun;
    if (!any_special || special_ammo_cooldown_ > 0.0) {
        return;
    }

    if (!inv_.call<bool>(natives::hash::IS_PED_SHOOTING, ped)) {
        return;
    }

    const auto player_veh = get_player_vehicle(ped);
    const auto ignore_ent = player_veh.valid() ? player_veh : ped;

    vise::Vec3 impact{};
    vise::NativeHandle hit_ent{};
    vise::Vec3 aim_fwd{};
    const bool hit_ok = raycast_from_camera_ex(ignore_ent, 250.0f, impact, hit_ent, &aim_fwd);

    if (wst.vehicle_cannon && scarlett::vehicle_spawner_ready()) {
        constexpr std::array<uint64_t, 6> kCannonModels = {{
            0x81C17FD1616D25F4ULL, // akane
            0x4892BE1F9E76DE37ULL, // banshee
            0x9132B1FA6B156C7CULL, // emerus
            0xF061C09618DF81F2ULL, // comet7
            0x96F79E5E3405B7E9ULL, // coquette4
            0x98616824B640027AULL, // thrax
        }};
        const std::size_t idx = static_cast<std::size_t>(
            std::clamp(wst.vehicle_cannon_model_idx, 0, static_cast<int>(kCannonModels.size()) - 1));
        const uint64_t mhash = kCannonModels[idx];
        const auto ped_pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, ped, true);
        const auto cam_pos = inv_.call<vise::Vec3>(natives::hash::GET_GAMEPLAY_CAM_COORD);
        const auto cam_rot = inv_.call<vise::Vec3>(natives::hash::GET_GAMEPLAY_CAM_ROT, static_cast<int32_t>(2));
        if (finite_vec3(ped_pos) && finite_vec3(cam_pos) && finite_vec3(cam_rot) &&
            inv_.call<bool>(natives::hash::IS_MODEL_VALID, mhash)) {
            const VehicleCannonLaunch pose = compute_vehicle_cannon_launch(ped_pos, cam_pos, cam_rot);
            if (cannon_preloaded_model_ != 0u && cannon_preloaded_model_ != mhash) {
                inv_.call<void>(natives::hash::SET_MODEL_AS_NO_LONGER_NEEDED, cannon_preloaded_model_);
                cannon_preloaded_model_ = 0u;
            }
            if (cannon_preloaded_model_ != mhash) {
                inv_.call<void>(natives::hash::REQUEST_MODEL, mhash);
                cannon_preloaded_model_ = mhash;
            }
            inv_.call<void>(natives::hash::REQUEST_COLLISION_AT_COORD, pose.spawn_pos);
            if (pending_cannon_veh_.phase == CannonVehiclePhase::Idle) {
                pending_cannon_veh_ = {};
                pending_cannon_veh_.phase = CannonVehiclePhase::WaitingModel;
                pending_cannon_veh_.model_hash = mhash;
                pending_cannon_veh_.spawn_pos = pose.spawn_pos;
                pending_cannon_veh_.launch_dir = pose.launch_dir;
                pending_cannon_veh_.spawn_heading = pose.heading_rad;
            } else {
                // Queue latest follow-up shot instead of silently dropping it while a spawn settles.
                queued_cannon_shot_.valid = true;
                queued_cannon_shot_.model_hash = mhash;
                queued_cannon_shot_.pose = pose;
            }
            special_ammo_cooldown_ = 0.25;
        }
    }

    if (!hit_ok) {
        return;
    }

    special_ammo_cooldown_ = std::max(special_ammo_cooldown_, 0.20);
    const int32_t exp_tag = static_cast<int32_t>(std::clamp(wst.explosion_type, 0, 67));

    if (wst.delete_gun && hit_ent.valid() &&
        !handles_equal(hit_ent, ped) &&
        (!player_veh.valid() || !handles_equal(hit_ent, player_veh)) &&
        inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, hit_ent)) {
        remove_spawned_vehicle_blip(hit_ent);
        inv_.call<void>(natives::hash::SET_ENTITY_AS_MISSION_ENTITY, hit_ent, true, true);
        inv_.call<void>(natives::hash::DELETE_ENTITY_DEFERRED, hit_ent);
        notify("Delete Gun: removed entity");
    }

    if (wst.launch_gun && hit_ent.valid() &&
        !handles_equal(hit_ent, ped) &&
        (!player_veh.valid() || !handles_equal(hit_ent, player_veh)) &&
        inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, hit_ent)) {
        const vise::Vec3 vel{
            aim_fwd.x * 45.0f,
            aim_fwd.y * 45.0f,
            std::max(28.0f, aim_fwd.z * 35.0f + 24.0f),
        };
        inv_.call<void>(natives::hash::SET_ENTITY_VELOCITY, hit_ent, vel);
    }

    if (wst.explosion_gun) {
        inv_.call<void>(natives::hash::ADD_EXPLOSION,
                        impact, exp_tag, 1.0f, true, false, 0.35f);
    }

    if (wst.airstrike_gun) {
        constexpr std::array<vise::Vec3, 5> kOffsets = {{
            { 0.0f,  0.0f, 0.2f},
            { 4.5f,  0.0f, 0.5f},
            {-4.5f,  0.0f, 0.5f},
            { 0.0f,  4.5f, 0.5f},
            { 0.0f, -4.5f, 0.5f},
        }};
        for (const auto& off : kOffsets) {
            const vise::Vec3 pt{impact.x + off.x, impact.y + off.y, impact.z + off.z};
            inv_.call<void>(natives::hash::ADD_EXPLOSION,
                            pt, exp_tag, 1.25f, true, false, 0.5f);
        }
    }

    if (wst.teleport_gun) {
        const float hdg = inv_.call<float>(natives::hash::GET_ENTITY_HEADING, ped);
        teleport_entity_safe(ped, {impact.x, impact.y, impact.z + 1.0f}, hdg, true);
    }
}

bool Trainer::is_carry_protected_entity(vise::NativeHandle ent,
                                        vise::NativeHandle player_ped,
                                        vise::NativeHandle player_veh) const noexcept {
    if (!inv_.ready() || !ent.valid() || !inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ent)) {
        return true;
    }
    if (player_ped.valid() && handles_equal(ent, player_ped)) {
        return true;
    }
    if (player_veh.valid() && handles_equal(ent, player_veh)) {
        return true;
    }
    if (original_protagonist_ped_.valid() && handles_equal(ent, original_protagonist_ped_)) {
        return true;
    }
    if (inv_.call<bool>(natives::hash::IS_PED_A_PLAYER, ent)) {
        return true;
    }
    if (inv_.call<bool>(natives::hash::IS_ENTITY_A_VEHICLE, ent)) {
        for (int32_t seat = -1; seat <= 2; ++seat) {
            const auto occ = inv_.call<vise::NativeHandle>(natives::hash::GET_PED_IN_VEHICLE_SEAT, ent, seat);
            if (!occ.valid() || !inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, occ)) {
                continue;
            }
            if ((player_ped.valid() && handles_equal(occ, player_ped)) ||
                (original_protagonist_ped_.valid() && handles_equal(occ, original_protagonist_ped_)) ||
                inv_.call<bool>(natives::hash::IS_PED_A_PLAYER, occ)) {
                return true;
            }
        }
    }
    return false;
}

void Trainer::release_carried_entity(vise::NativeHandle ped, bool throw_forward, bool is_shutdown) {
    const vise::NativeHandle ent = carry_rt_.entity;
    const bool is_veh = carry_rt_.is_vehicle;
    const bool was_active = carry_rt_.active;

    carry_rt_ = {};
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        carry_.active = false;
        carry_.is_vehicle = false;
    }

    if (!was_active || !ent.valid() || !inv_.ready() ||
        !inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ent)) {
        return;
    }

    // Lift cleanly above intersecting geometry BEFORE re-enabling collision so RAGE9 physics never clips/crashes.
    const auto cur = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, ent, true);
    if (finite_vec3(cur)) {
        const vise::Vec3 probe{cur.x, cur.y, cur.z + 2.2f};
        natives::AlignedVec3 normal{};
        float gz = 0.0f;
        if (inv_.call<bool>(natives::hash::GET_GROUND_Z_AND_NORMAL, probe, &gz, &normal) &&
            std::isfinite(gz) && gz > -150.0f &&
            gz >= (cur.z - 0.15f) && gz <= (cur.z + 1.95f)) {
            const vise::Vec3 safe_pos{cur.x, cur.y, gz + (is_veh ? 1.35f : 1.05f)};
            inv_.call<void>(natives::hash::SET_ENTITY_COORDS_NO_OFFSET,
                            ent, safe_pos, false, false, false, 0.0f);
        }
    }

    inv_.call<void>(natives::hash::SET_ENTITY_COLLISION, ent, true, true, false);
    inv_.call<void>(natives::hash::FREEZE_ENTITY_POSITION, ent, false);
    if (is_veh) {
        inv_.call<void>(natives::hash::SET_VEHICLE_GRAVITY, ent, true);
    } else {
        inv_.call<void>(natives::hash::SET_ENTITY_HAS_GRAVITY, ent, true);
    }

    if (throw_forward && !is_shutdown) {
        float throw_speed = kDefaultCarryThrowSpeed;
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            throw_speed = sanitize_carry_throw_speed(carry_.throw_speed);
        }
        vise::Vec3 fwd{0.0f, 1.0f, 0.0f};
        const auto cam_rot = inv_.call<vise::Vec3>(natives::hash::GET_GAMEPLAY_CAM_ROT, static_cast<int32_t>(2));
        if (finite_vec3(cam_rot)) {
            fwd = cam_rot_rad_to_forward(cam_rot);
        } else if (ped.valid()) {
            const auto ped_fwd = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_FORWARD_VECTOR, ped);
            if (finite_vec3(ped_fwd)) {
                fwd = ped_fwd;
            }
        }
        const float flen = std::sqrt(fwd.x * fwd.x + fwd.y * fwd.y + fwd.z * fwd.z);
        if (std::isfinite(flen) && flen > 0.001f) {
            fwd.x /= flen;
            fwd.y /= flen;
            fwd.z /= flen;
        } else {
            fwd = {0.0f, 1.0f, 0.0f};
        }
        const vise::Vec3 throw_vel{
            fwd.x * throw_speed,
            fwd.y * throw_speed,
            fwd.z * throw_speed,
        };
        inv_.call<void>(natives::hash::SET_ENTITY_VELOCITY, ent, throw_vel);
    } else {
        inv_.call<void>(natives::hash::SET_ENTITY_VELOCITY, ent, vise::Vec3{0.0f, 0.0f, -0.05f});
    }
}

bool Trainer::pickup_nearest_carry_entity(vise::NativeHandle ped, bool want_vehicle) {
    if (!inv_.ready() || !ped.valid() || is_ped_dead_safe(inv_, ped)) {
        return false;
    }
    const auto ped_pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, ped, true);
    if (!finite_vec3(ped_pos)) {
        return false;
    }
    const auto player_veh = get_player_vehicle(ped);
    const float max_radius = want_vehicle ? 45.0f : 35.0f;

    std::vector<vise::NativeHandle> candidates;
    candidates.reserve(32u);
    auto push_unique = [&](vise::NativeHandle h) {
        if (!h.valid()) {
            return;
        }
        for (const auto& existing : candidates) {
            if (handles_equal(existing, h)) {
                return;
            }
        }
        candidates.push_back(h);
    };

    if (want_vehicle) {
        for (const auto& veh : scarlett::find_nearby_vehicles(inv_, ped_pos, max_radius, player_veh, 64u)) {
            push_unique(veh);
        }
        alignas(16) uint64_t buf[8]{};
        inv_.call<void>(natives::hash::GET_PED_NEARBY_VEHICLES, ped, buf);
        std::vector<vise::NativeHandle> native_vehs;
        if (scarlett::scan_managed_entity_array(buf, native_vehs, 64u)) {
            for (const auto& h : native_vehs) {
                push_unique(h);
            }
        }
    } else {
        for (const auto& entry : scarlett::find_nearby_peds(inv_, ped, ped_pos, max_radius, 32u)) {
            push_unique(entry.handle);
        }
        alignas(16) uint64_t buf[8]{};
        inv_.call<void>(natives::hash::GET_PED_NEARBY_PEDS, ped, buf, static_cast<int32_t>(-1));
        std::vector<vise::NativeHandle> native_peds;
        if (scarlett::scan_managed_entity_array(buf, native_peds, 64u)) {
            for (const auto& h : native_peds) {
                push_unique(h);
            }
        }
    }

    vise::NativeHandle best{};
    vise::Vec3 best_pos{};
    float best_dist = max_radius + 1.0f;

    for (const auto& cand : candidates) {
        if (is_carry_protected_entity(cand, ped, player_veh)) {
            continue;
        }
        if (inv_.call<bool>(natives::hash::IS_ENTITY_DEAD, cand)) {
            continue;
        }
        const auto cpos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, cand, true);
        if (!finite_vec3(cpos)) {
            continue;
        }
        const float dist = std::hypot(cpos.x - ped_pos.x, cpos.y - ped_pos.y, cpos.z - ped_pos.z);
        if (std::isfinite(dist) && dist <= max_radius && dist < best_dist) {
            best = cand;
            best_pos = cpos;
            best_dist = dist;
        }
    }

    if (!best.valid()) {
        return false;
    }

    if (carry_rt_.active && !handles_equal(carry_rt_.entity, best)) {
        release_carried_entity(ped, false, false);
    }

    carry_rt_.active = true;
    carry_rt_.is_vehicle = want_vehicle;
    carry_rt_.entity = best;
    carry_rt_.hold_pos = best_pos;
    carry_rt_.has_pos = finite_vec3(best_pos);
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        carry_.active = true;
        carry_.is_vehicle = want_vehicle;
    }

    inv_.call<void>(natives::hash::FREEZE_ENTITY_POSITION, best, true);
    inv_.call<void>(natives::hash::SET_ENTITY_COLLISION, best, false, false, false);
    inv_.call<void>(natives::hash::SET_ENTITY_VELOCITY, best, vise::Vec3{0.0f, 0.0f, 0.0f});
    return true;
}

void Trainer::apply_carry_tick(vise::NativeHandle ped, double dt) {
    if (!carry_rt_.active) {
        return;
    }

    CarryState cst{};
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        cst = carry_;
    }

    if (!cst.active) {
        release_carried_entity(ped, false, false);
        notify("Carry released");
        return;
    }

    if (is_ped_dead_safe(inv_, ped)) {
        release_carried_entity(ped, false, false);
        notify("Carry released (player died)");
        return;
    }

    if (!carry_rt_.entity.valid() ||
        !inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, carry_rt_.entity)) {
        carry_rt_ = {};
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            carry_.active = false;
            carry_.is_vehicle = false;
        }
        notify("Carry released (target gone)");
        return;
    }

    const auto player_veh = get_player_vehicle(ped);
    if (is_carry_protected_entity(carry_rt_.entity, ped, player_veh)) {
        release_carried_entity(ped, false, false);
        notify("Carry released (protected entity)");
        return;
    }

    vise::Vec3 cam_pos = inv_.call<vise::Vec3>(natives::hash::GET_GAMEPLAY_CAM_COORD);
    const vise::Vec3 cam_rot = inv_.call<vise::Vec3>(natives::hash::GET_GAMEPLAY_CAM_ROT, static_cast<int32_t>(2));
    vise::Vec3 fwd{0.0f, 1.0f, 0.0f};
    if (finite_vec3(cam_pos) && finite_vec3(cam_rot)) {
        fwd = cam_rot_rad_to_forward(cam_rot);
    } else {
        const auto ped_pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, ped, true);
        if (!finite_vec3(ped_pos)) {
            return;
        }
        cam_pos = {ped_pos.x, ped_pos.y, ped_pos.z + 0.7f};
        const auto ped_fwd = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_FORWARD_VECTOR, ped);
        if (finite_vec3(ped_fwd)) {
            fwd = ped_fwd;
        }
    }

    const float base_dist = sanitize_carry_hold_distance(cst.hold_distance);
    const float hold_dist = carry_rt_.is_vehicle ? std::max(base_dist, 7.5f) : base_dist;
    const vise::Vec3 target_pos{
        cam_pos.x + fwd.x * hold_dist,
        cam_pos.y + fwd.y * hold_dist,
        cam_pos.z + fwd.z * hold_dist,
    };

    const double safe_dt = std::isfinite(dt) ? std::clamp(dt, 0.0, 0.1) : 0.0;
    if (!step_carry_hold_position(carry_rt_.hold_pos, carry_rt_.has_pos, target_pos, safe_dt) ||
        !finite_vec3(carry_rt_.hold_pos)) {
        return;
    }

    inv_.call<void>(natives::hash::FREEZE_ENTITY_POSITION, carry_rt_.entity, true);
    inv_.call<void>(natives::hash::SET_ENTITY_COLLISION, carry_rt_.entity, false, false, false);
    inv_.call<void>(natives::hash::SET_ENTITY_COORDS_NO_OFFSET,
                    carry_rt_.entity, carry_rt_.hold_pos, false, false, false, 0.0f);
    inv_.call<void>(natives::hash::SET_ENTITY_VELOCITY, carry_rt_.entity, vise::Vec3{0.0f, 0.0f, 0.0f});
}

void Trainer::carry_pickup_nearest_npc() {
    enqueue([this]() {
        const auto ped = get_player_ped();
        if (!ped.valid()) {
            notify("Local player not ready");
            return;
        }
        if (pickup_nearest_carry_entity(ped, /*want_vehicle=*/false)) {
            notify("Picked up nearest NPC");
        } else {
            notify("No valid NPC nearby to pick up");
        }
    });
}

void Trainer::carry_pickup_nearest_vehicle() {
    enqueue([this]() {
        const auto ped = get_player_ped();
        if (!ped.valid()) {
            notify("Local player not ready");
            return;
        }
        if (pickup_nearest_carry_entity(ped, /*want_vehicle=*/true)) {
            notify("Picked up nearest vehicle");
        } else {
            notify("No valid vehicle nearby to pick up");
        }
    });
}

void Trainer::carry_drop_gently() {
    enqueue([this]() {
        const auto ped = get_player_ped();
        if (carry_rt_.active) {
            release_carried_entity(ped, /*throw_forward=*/false, false);
            notify("Dropped entity gently");
        } else {
            notify("Not carrying any entity");
        }
    });
}

void Trainer::carry_throw_forward() {
    enqueue([this]() {
        const auto ped = get_player_ped();
        if (!carry_rt_.active) {
            notify("Not carrying any entity");
            return;
        }
        float speed = kDefaultCarryThrowSpeed;
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            speed = sanitize_carry_throw_speed(carry_.throw_speed);
        }
        release_carried_entity(ped, /*throw_forward=*/true, false);
        char buf[64]{};
        std::snprintf(buf, sizeof(buf), "Threw entity forward (%.0f m/s)!", static_cast<double>(speed));
        notify(buf);
    });
}

void Trainer::set_carry_active(bool enabled) {
    if (!enabled) {
        carry_drop_gently();
        return;
    }
    enqueue([this]() {
        const auto ped = get_player_ped();
        if (!ped.valid()) {
            notify("Local player not ready");
            return;
        }
        if (carry_rt_.active) {
            return;
        }
        if (pickup_nearest_carry_entity(ped, false)) {
            notify("Carry Hold ON (NPC)");
        } else if (pickup_nearest_carry_entity(ped, true)) {
            notify("Carry Hold ON (Vehicle)");
        } else {
            notify("No nearby NPC or vehicle to carry");
        }
    });
}

void Trainer::set_carry_throw_speed(float speed_mps) {
    const float clamped = sanitize_carry_throw_speed(speed_mps);
    std::lock_guard<std::mutex> lk(state_mutex_);
    carry_.throw_speed = clamped;
}

void Trainer::set_carry_hold_distance(float dist_m) {
    const float clamped = sanitize_carry_hold_distance(dist_m);
    std::lock_guard<std::mutex> lk(state_mutex_);
    carry_.hold_distance = clamped;
}

bool Trainer::is_carrying_entity() const noexcept {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return carry_.active;
}

bool Trainer::is_carrying_vehicle() const noexcept {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return carry_.active && carry_.is_vehicle;
}

float Trainer::carry_throw_speed() const noexcept {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return sanitize_carry_throw_speed(carry_.throw_speed);
}

float Trainer::carry_hold_distance() const noexcept {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return sanitize_carry_hold_distance(carry_.hold_distance);
}

void Trainer::begin_vehicle_spawn(const std::string& model_name, const std::string& display_name,
                                  std::optional<VehiclePreset> preset) {
    const uint64_t mhash = natives::model_hash64(model_name);
    begin_vehicle_spawn_by_hash(mhash, model_name, display_name, std::move(preset), false);
}

void Trainer::begin_vehicle_spawn_by_hash(uint64_t model_hash, const std::string& model_name,
                                          const std::string& display_name,
                                          std::optional<VehiclePreset> preset,
                                          bool spawn_beside) {
    if (!inv_.ready()) {
        notify("Natives unavailable");
        return;
    }
    if (!scarlett::vehicle_spawner_ready()) {
        notify("Vehicle spawner unavailable (game image not ready)");
        return;
    }
    if (pending_spawn_.phase != SpawnPhase::Idle) {
        notify("Vehicle spawn already in progress");
        return;
    }

    const auto ped = get_player_ped();
    if (!ped.valid()) {
        notify("Local player not ready");
        return;
    }

    if (model_hash == 0u ||
        !inv_.call<bool>(natives::hash::IS_MODEL_VALID, model_hash) ||
        !inv_.call<bool>(natives::hash::IS_MODEL_A_VEHICLE, model_hash)) {
        notify("Invalid vehicle model: " + (display_name.empty() ? model_name : display_name));
        return;
    }

    const auto cur_veh = get_player_vehicle(ped);
    const auto anchor = cur_veh.valid() ? cur_veh : ped;
    const auto anchor_pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, anchor, true);
    const float hdg_rad = inv_.call<float>(natives::hash::GET_ENTITY_HEADING, anchor);
    if (!finite_vec3(anchor_pos) || !std::isfinite(hdg_rad)) {
        notify("Could not read spawn position");
        return;
    }

    vise::Vec3 spawn_pos{};
    if (spawn_beside) {
        // Offset 5.5m to the right of the current vehicle so the clone spawns cleanly alongside.
        const float side_dist = 5.5f;
        spawn_pos = {
            anchor_pos.x + std::cos(hdg_rad) * side_dist,
            anchor_pos.y + std::sin(hdg_rad) * side_dist,
            anchor_pos.z + 0.6f,
        };
    } else {
        const float dist = cur_veh.valid() ? 9.0f : 6.0f;
        spawn_pos = {
            anchor_pos.x - std::sin(hdg_rad) * dist,
            anchor_pos.y + std::cos(hdg_rad) * dist,
            anchor_pos.z + 1.0f,
        };
    }

    pending_spawn_ = {};
    pending_spawn_.phase = SpawnPhase::WaitingModel;
    pending_spawn_.model_name = model_name;
    pending_spawn_.display_name = display_name;
    pending_spawn_.model_hash = model_hash;
    pending_spawn_.owner_ped = ped;
    pending_spawn_.spawn_heading = hdg_rad;
    pending_spawn_.spawn_pos = spawn_pos;
    pending_spawn_.preset_to_apply = std::move(preset);

    inv_.call<void>(natives::hash::REQUEST_MODEL, model_hash);
    inv_.call<void>(natives::hash::REQUEST_COLLISION_AT_COORD, pending_spawn_.spawn_pos);
    notify((spawn_beside ? "Cloning " : "Loading ") + display_name + "...");
}

void Trainer::advance_vehicle_spawn(vise::NativeHandle ped, double dt) {
    if (pending_spawn_.phase == SpawnPhase::Idle) {
        return;
    }
    auto& ext = runtime_ext(this);
    pending_spawn_.elapsed_sec += dt;
    pending_spawn_.poll_timer_sec += dt;

    auto abort_spawn = [&](const std::string& msg) {
        if (pending_spawn_.model_hash != 0u) {
            inv_.call<void>(natives::hash::SET_MODEL_AS_NO_LONGER_NEEDED, pending_spawn_.model_hash);
        }
        pending_spawn_ = {};
        notify(msg);
    };

    if (!handles_equal(ped, pending_spawn_.owner_ped)) {
        abort_spawn("Vehicle spawn cancelled (player changed)");
        return;
    }

    if (pending_spawn_.elapsed_sec > 20.0) {
        abort_spawn("Vehicle spawn timed out: " + pending_spawn_.display_name);
        return;
    }

    if (pending_spawn_.poll_timer_sec < 0.1) {
        return;
    }
    pending_spawn_.poll_timer_sec = 0.0;

    inv_.call<void>(natives::hash::REQUEST_COLLISION_AT_COORD, pending_spawn_.spawn_pos);

    if (pending_spawn_.phase == SpawnPhase::WaitingModel) {
        if (!inv_.call<bool>(natives::hash::HAS_MODEL_LOADED, pending_spawn_.model_hash)) {
            return;
        }
        if (!scarlett::snapshot_vehicle_pool(pending_spawn_.pool_before)) {
            abort_spawn("Vehicle pool unavailable");
            return;
        }

        uint32_t req_id = 0xFFFFFFFFu;
        int status = -1;
        const bool accepted = scarlett::submit_vehicle_create(
            pending_spawn_.model_hash,
            pending_spawn_.spawn_pos,
            pending_spawn_.spawn_heading,
            req_id,
            status);

        if (status == 1 && req_id == 0xFFFFFFFFu) {
            // Queue temporarily busy; retry next poll.
            pending_spawn_.poll_timer_sec = -0.15;
            return;
        }
        if (!accepted) {
            abort_spawn("Vehicle spawn rejected (status=" + std::to_string(status) + ")");
            return;
        }

        pending_spawn_.request_id = req_id;
        pending_spawn_.phase = SpawnPhase::WaitingPoolResult;
        notify("Spawning " + pending_spawn_.display_name + "...");
        return;
    }

    if (pending_spawn_.phase == SpawnPhase::WaitingPoolResult) {
        vise::NativeHandle found{};
        const int match = scarlett::find_spawned_vehicle(
            inv_, pending_spawn_.pool_before,
            pending_spawn_.model_hash, pending_spawn_.spawn_pos, found);

        if (match < 0) {
            abort_spawn("Vehicle pool changed during spawn");
            return;
        }
        if (match > 1) {
            abort_spawn("Spawned " + pending_spawn_.display_name + " (multiple nearby matches)");
            return;
        }
        if (match == 0) {
            return;
        }

        bool spawn_inside = true;
        bool unlock_spawn = true;
        bool delete_prev = true;
        bool spawn_upgraded = false;
        bool spawn_god = false;
        bool tag_blip = false;
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            spawn_inside = vehicle_.spawn_inside;
            unlock_spawn = vehicle_.unlock_on_spawn;
            delete_prev = vehicle_.delete_previous_spawn;
            spawn_upgraded = vehicle_.spawn_upgraded;
            spawn_god = vehicle_.spawn_godmode;
            tag_blip = vehicle_.tag_spawned_vehicles_blip;
        }

        inv_.call<void>(natives::hash::SET_ENTITY_AS_MISSION_ENTITY, found, true, true);
        if (unlock_spawn) {
            scarlett::unlock_and_clear_hotwire(inv_, found);
        }
        if (spawn_upgraded) {
            repair_vehicle_full(inv_, found);
            inv_.call<void>(natives::hash::SET_VEHICLE_TYRE_FIXED, found, static_cast<int32_t>(6));
            inv_.call<void>(natives::hash::SET_VEHICLE_TYRE_FIXED, found, static_cast<int32_t>(7));
            inv_.call<void>(natives::hash::RESET_VEHICLE_WHEELS, found, true);
            inv_.call<void>(natives::hash::SET_VEHICLE_DIRT_LEVEL, found, 0.0f);
            inv_.call<void>(natives::hash::SET_INTERIOR_DIRT_LEVEL, found, 0.0f);
            inv_.call<void>(natives::hash::SET_MUD_LEVEL_FOR_VEHICLE, found, 0.0f);
            inv_.call<void>(natives::hash::RESET_ALL_VEHICLE_DIRT, found);
            inv_.call<void>(natives::hash::SET_VEHICLE_TYRES_CAN_BURST, found, false);
            refill_vehicle_nitrous_and_fuel(inv_, found);
        }
        if (spawn_god) {
            apply_vehicle_godmode_flags(inv_, found, true);
            inv_.call<void>(natives::hash::SET_VEHICLE_TYRES_CAN_BURST, found, false);
        }
        if (pending_spawn_.preset_to_apply.has_value()) {
            const VehiclePreset pr = sanitize_vehicle_preset(*pending_spawn_.preset_to_apply);
            if (pr.god_mode) {
                apply_vehicle_godmode_flags(inv_, found, true);
            }
            if (pr.bulletproof_tyres) {
                inv_.call<void>(natives::hash::SET_VEHICLE_TYRES_CAN_BURST, found, false);
            }
            if (pr.clean) {
                inv_.call<void>(natives::hash::SET_VEHICLE_DIRT_LEVEL, found, 0.0f);
                inv_.call<void>(natives::hash::RESET_ALL_VEHICLE_DIRT, found);
            }
            apply_vehicle_headlights_mode(inv_, found, pr.lights_mode);
            if (pr.top_speed_mult > 1.01f) {
                apply_vehicle_top_speed_mult(inv_, found, pr.top_speed_mult);
            }
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                vehicle_.infinite_nitrous = pr.nitrous;
                vehicle_.top_speed_mult = pr.top_speed_mult;
                if (pr.lights_mode == 1) {
                    vehicle_.lights_mode = 1;
                } else if (pr.lights_mode == 2 || pr.lights_mode == 3) {
                    vehicle_.lights_mode = 2;
                    if (pr.lights_mode == 3) {
                        vehicle_.fullbeam = true;
                    }
                }
                vehicle_.god_mode = pr.god_mode || vehicle_.god_mode;
                vehicle_.bulletproof_tyres = pr.bulletproof_tyres || vehicle_.bulletproof_tyres;
            }
        }
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            last_spawned_model_ = pending_spawn_.model_name;
            favorites_.record_recent_spawn(pending_spawn_.model_name, pending_spawn_.display_name);
        }
        save_favorites();
        if (spawn_inside) {
            const auto cur_veh = get_player_vehicle(ped);
            if (cur_veh.valid() && !handles_equal(cur_veh, found)) {
                if (handles_equal(ext.noclip_entity, cur_veh) || handles_equal(noclip_target_, cur_veh)) {
                    restore_entity_noclip_state(inv_, cur_veh);
                    ext.noclip_entity = {};
                    noclip_target_ = {};
                    noclip_has_pos_ = false;
                }
            }
            inv_.call<void>(natives::hash::TASK_WARP_PED_INTO_VEHICLE, ped, found, static_cast<int32_t>(-1));
            inv_.call<void>(natives::hash::SET_VEHICLE_ENGINE_ON, found, true, true, false);
            pending_spawn_.seating_sent = true;
        }

        const auto active_veh_after = get_player_vehicle(ped);
        if (delete_prev && last_spawned_veh_.valid() &&
            !handles_equal(last_spawned_veh_, found) &&
            !handles_equal(last_spawned_veh_, active_veh_after) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, last_spawned_veh_)) {
            remove_spawned_vehicle_blip(last_spawned_veh_);
            ext.clear_vehicle_refs(last_spawned_veh_);
            inv_.call<void>(natives::hash::SET_ENTITY_AS_MISSION_ENTITY, last_spawned_veh_, true, true);
            inv_.call<void>(natives::hash::DELETE_ENTITY_DEFERRED, last_spawned_veh_);
        }

        last_spawned_veh_ = found;
        if (tag_blip) {
            attach_spawned_vehicle_blip(found);
        }
        pending_spawn_.result_vehicle = found;
        pending_spawn_.post_elapsed_sec = 0.0;

        if (pending_spawn_.seating_sent) {
            pending_spawn_.phase = SpawnPhase::PostProcessing;
        } else {
            abort_spawn("Spawned " + pending_spawn_.display_name);
        }
        return;
    }

    if (pending_spawn_.phase == SpawnPhase::PostProcessing) {
        pending_spawn_.post_elapsed_sec += 0.1;
        const auto cur_veh = get_player_vehicle(ped);
        if (handles_equal(cur_veh, pending_spawn_.result_vehicle)) {
            abort_spawn("Spawned & entered " + pending_spawn_.display_name);
            return;
        }
        if (pending_spawn_.post_elapsed_sec >= 2.0) {
            abort_spawn("Spawned " + pending_spawn_.display_name);
        }
    }
}

void Trainer::begin_weapon_acquire(vise::NativeHandle ped, uint32_t weapon_key,
                                   const std::string& display_name, uint32_t ammo_qty) {
    if (!inv_.ready() || !ped.valid() || weapon_key == 0u) {
        notify("Player or natives unavailable");
        return;
    }
    if (!inv_.call<bool>(natives::hash::IS_WEAPON_VALID, weapon_key)) {
        notify("Weapon not loaded in build: " + display_name);
        return;
    }

    if (pending_weapon_.active) {
        notify("Weapon request already pending");
        return;
    }

    const bool owned = inv_.call<bool>(natives::hash::HAS_PED_GOT_WEAPON,
                                       ped, weapon_key, static_cast<int32_t>(0), false);
    if (owned) {
        inv_.call<void>(natives::hash::SET_CURRENT_PED_WEAPON,
                        ped, weapon_key, true, static_cast<int32_t>(0), false, false, static_cast<int32_t>(4));
        inv_.call<bool>(natives::hash::REFILL_CURRENT_WEAPON_AMMO, ped);
        notify("Equipped " + display_name);
        return;
    }

    scarlett::AsyncEntityTask give_task{};
    std::string give_reason;
    if (scarlett::submit_give_item_task_ex(
            inv_, ped, weapon_key, 1, scarlett::GiveItemFit::SwapRemove, give_task, &give_reason)) {
        pending_weapon_ = {};
        pending_weapon_.active = true;
        pending_weapon_.owner_ped = ped;
        pending_weapon_.weapon_key = weapon_key;
        pending_weapon_.display_name = display_name;
        pending_weapon_.use_give_task = true;
        pending_weapon_.give_task = give_task;
        notify("Acquiring " + display_name + "...");
        return;
    }
    if (scarlett::is_transient_task_token_reason(give_reason)) {
        pending_weapon_ = {};
        pending_weapon_.active = true;
        pending_weapon_.owner_ped = ped;
        pending_weapon_.weapon_key = weapon_key;
        pending_weapon_.display_name = display_name;
        pending_weapon_.awaiting_give_submit = true;
        notify("Acquiring " + display_name + "...");
        return;
    }

    if (!scarlett::weapon_acquire_ready()) {
        notify("Weapon inventory bridge unavailable");
        return;
    }
    if (!scarlett::submit_weapon_acquire(ped, weapon_key, ammo_qty)) {
        notify("Inventory rejected " + display_name + " (slots full?)");
        return;
    }

    pending_weapon_ = {};
    pending_weapon_.active = true;
    pending_weapon_.owner_ped = ped;
    pending_weapon_.weapon_key = weapon_key;
    pending_weapon_.display_name = display_name;
    pending_weapon_.already_owned = false;
    pending_weapon_.elapsed_sec = 0.0;
    notify("Acquiring " + display_name + "...");
}

void Trainer::advance_weapon_acquire(vise::NativeHandle ped, double dt) {
    if (!pending_weapon_.active) {
        if (!pending_weapon_kit_queue_.empty()) {
            advance_weapon_kit_queue(ped);
        }
        return;
    }
    pending_weapon_.elapsed_sec += dt;

    if (!handles_equal(ped, pending_weapon_.owner_ped)) {
        pending_weapon_ = {};
        pending_weapon_kit_queue_.clear();
        pending_kit_name_.clear();
        pending_kit_granted_ = 0;
        return;
    }

    if (pending_weapon_.awaiting_give_submit) {
        scarlett::AsyncEntityTask give_task{};
        std::string give_reason;
        if (scarlett::submit_give_item_task_ex(
                inv_, ped, pending_weapon_.weapon_key, 1,
                scarlett::GiveItemFit::SwapRemove, give_task, &give_reason)) {
            pending_weapon_.awaiting_give_submit = false;
            pending_weapon_.use_give_task = true;
            pending_weapon_.give_task = give_task;
        } else if (scarlett::is_transient_task_token_reason(give_reason) &&
                   pending_weapon_.elapsed_sec < 4.0) {
            return;
        } else if (scarlett::weapon_acquire_ready() &&
                   scarlett::submit_weapon_acquire(ped, pending_weapon_.weapon_key, 120u)) {
            pending_weapon_.awaiting_give_submit = false;
            pending_weapon_.use_give_task = false;
        } else {
            const std::string name = pending_weapon_.display_name;
            const bool quiet = pending_weapon_.quiet_toast;
            pending_weapon_ = {};
            if (!quiet) {
                notify("Inventory rejected " + name);
            } else {
                advance_weapon_kit_queue(ped);
            }
            return;
        }
    }

    if (pending_weapon_.use_give_task && pending_weapon_.give_task.active) {
        vise::NativeHandle unused_handle{};
        bool refused = false;
        const int poll_rc = scarlett::poll_async_entity_task(pending_weapon_.give_task, unused_handle, refused);
        if (poll_rc < 0 && refused) {
            const std::string name = pending_weapon_.display_name;
            const bool quiet = pending_weapon_.quiet_toast;
            pending_weapon_ = {};
            if (quiet) {
                advance_weapon_kit_queue(ped);
            } else {
                notify("Inventory rejected " + name);
            }
            return;
        }
    }

    const bool owned = inv_.call<bool>(natives::hash::HAS_PED_GOT_WEAPON,
                                       ped, pending_weapon_.weapon_key, static_cast<int32_t>(0), false) ||
                       inv_.call<bool>(natives::hash::IS_PED_CARRYING_WEAPON,
                                       ped, pending_weapon_.weapon_key);
    if (owned) {
        const uint32_t ammo_type = inv_.call<uint32_t>(
            natives::hash::GET_PED_AMMO_TYPE_FROM_WEAPON, ped, pending_weapon_.weapon_key);
        if (ammo_type != 0u) {
            int32_t max_ammo = 0;
            (void)inv_.call<bool>(natives::hash::GET_MAX_AMMO, ped, &max_ammo, pending_weapon_.weapon_key);
            if (max_ammo <= 0) {
                max_ammo = 9999;
            }
            inv_.call<void>(natives::hash::SET_PED_AMMO_BY_TYPE, ped, ammo_type, max_ammo, static_cast<uint32_t>(0));
        }
        inv_.call<void>(natives::hash::SET_CURRENT_PED_WEAPON,
                        ped, pending_weapon_.weapon_key, true,
                        static_cast<int32_t>(0), false, false, static_cast<int32_t>(4));
        inv_.call<bool>(natives::hash::REFILL_CURRENT_WEAPON_AMMO, ped);
        const std::string name = pending_weapon_.display_name;
        const bool quiet = pending_weapon_.quiet_toast;
        pending_weapon_ = {};
        if (quiet) {
            ++pending_kit_granted_;
            advance_weapon_kit_queue(ped);
        } else {
            notify("Acquired & equipped " + name);
        }
        return;
    }

    if (pending_weapon_.elapsed_sec >= 4.0) {
        const std::string name = pending_weapon_.display_name;
        const bool quiet = pending_weapon_.quiet_toast;
        pending_weapon_ = {};
        if (quiet) {
            advance_weapon_kit_queue(ped);
        } else {
            notify("Inventory did not confirm " + name + " (slot full?)");
        }
    }
}

void Trainer::begin_weapon_kit(vise::NativeHandle ped, std::size_t kit_index) {
    if (!inv_.ready() || !ped.valid() || kit_index >= kCuratedWeaponKits.size()) {
        notify("Player or natives unavailable");
        return;
    }
    const auto& kit = kCuratedWeaponKits[kit_index];
    pending_weapon_kit_queue_.clear();
    pending_kit_name_ = kit.name;
    pending_kit_granted_ = 0;

    for (const auto& item : kit.items) {
        pending_weapon_kit_queue_.push_back(QueuedWeaponAcquire{
            item.key,
            item.display,
            item.ammo,
        });
    }

    advance_weapon_kit_queue(ped);
}

void Trainer::begin_weapon_loadout_preset(vise::NativeHandle ped, std::size_t preset_index) {
    if (!inv_.ready() || !ped.valid() || preset_index >= kWeaponLoadoutPresets.size()) {
        notify("Player or natives unavailable");
        return;
    }
    bool clear_existing = true;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        clear_existing = weapon_.loadout_clear_existing;
    }
    if (clear_existing) {
        for (int32_t carry_class = 1; carry_class <= 3; ++carry_class) {
            inv_.call<void>(natives::hash::REMOVE_ALL_PED_WEAPONS_OF_CATEGORY, ped, carry_class);
        }
    }

    const auto& preset = kWeaponLoadoutPresets[preset_index];
    pending_weapon_ = {};
    pending_weapon_kit_queue_.clear();
    pending_kit_name_ = preset.name;
    pending_kit_granted_ = 0;

    for (const auto& item : preset.items) {
        pending_weapon_kit_queue_.push_back(QueuedWeaponAcquire{
            item.key,
            item.display,
            item.ammo,
        });
    }

    advance_weapon_kit_queue(ped);
}

void Trainer::save_current_weapon_loadout(vise::NativeHandle ped) {
    if (!inv_.ready() || !ped.valid()) {
        notify("Player or natives unavailable");
        return;
    }

    std::vector<uint32_t> captured;
    captured.reserve(6u);
    auto append_unique = [&](uint32_t key) {
        if (key == 0u || captured.size() >= 6u) {
            return;
        }
        for (uint32_t existing : captured) {
            if (existing == key) {
                return;
            }
        }
        captured.push_back(key);
    };

    // Prefer body-carried weapons (WEAPON::IS_PED_CARRYING_WEAPON, MIT credit: ACDevkit/Kerosene).
    for (const auto& entry : kWeaponCatalog) {
        if (inv_.call<bool>(natives::hash::IS_PED_CARRYING_WEAPON, ped, entry.key)) {
            append_unique(entry.key);
        }
    }

    // Fallback to HAS_PED_GOT_WEAPON if IS_PED_CARRYING_WEAPON returned none.
    if (captured.empty()) {
        for (const auto& entry : kWeaponCatalog) {
            if (inv_.call<bool>(natives::hash::HAS_PED_GOT_WEAPON, ped, entry.key, static_cast<int32_t>(0), false)) {
                append_unique(entry.key);
            }
        }
    }

    uint32_t active_weapon = 0u;
    if (inv_.call<bool>(natives::hash::GET_CURRENT_PED_WEAPON, ped, &active_weapon, static_cast<int32_t>(0), false) &&
        active_weapon != 0u) {
        for (const auto& entry : kWeaponCatalog) {
            if (entry.key == active_weapon) {
                append_unique(active_weapon);
                break;
            }
        }
    }

    if (captured.empty()) {
        notify("No carried verified weapons found to save");
        return;
    }

    const std::size_t count = captured.size();
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        saved_weapon_loadout_ = std::move(captured);
        saved_weapon_loadout_active_ = active_weapon;
    }
    notify("Saved weapon loadout (" + std::to_string(count) + " weapon" + (count == 1u ? "" : "s") + ")");
}

void Trainer::apply_saved_weapon_loadout(vise::NativeHandle ped) {
    if (!inv_.ready() || !ped.valid()) {
        notify("Player or natives unavailable");
        return;
    }

    std::vector<uint32_t> saved;
    uint32_t active_weapon = 0u;
    bool clear_existing = true;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        saved = saved_weapon_loadout_;
        active_weapon = saved_weapon_loadout_active_;
        clear_existing = weapon_.loadout_clear_existing;
    }
    if (saved.empty()) {
        notify("No saved weapon loadout yet");
        return;
    }

    if (clear_existing) {
        for (int32_t carry_class = 1; carry_class <= 3; ++carry_class) {
            inv_.call<void>(natives::hash::REMOVE_ALL_PED_WEAPONS_OF_CATEGORY, ped, carry_class);
        }
    }

    auto make_queued = [](uint32_t key) -> QueuedWeaponAcquire {
        for (const auto& entry : kWeaponCatalog) {
            if (entry.key == key) {
                return QueuedWeaponAcquire{entry.key, entry.display, entry.default_ammo};
            }
        }
        return QueuedWeaponAcquire{key, "Weapon", 120u};
    };

    pending_weapon_ = {};
    pending_weapon_kit_queue_.clear();
    pending_kit_name_ = "Saved Loadout";
    pending_kit_granted_ = 0;

    bool has_active = false;
    for (uint32_t key : saved) {
        if (key == active_weapon && active_weapon != 0u) {
            has_active = true;
            continue;
        }
        pending_weapon_kit_queue_.push_back(make_queued(key));
    }
    if (has_active) {
        pending_weapon_kit_queue_.push_back(make_queued(active_weapon));
    }

    advance_weapon_kit_queue(ped);
}

void Trainer::advance_weapon_kit_queue(vise::NativeHandle ped) {
    if (!inv_.ready() || !ped.valid()) {
        pending_weapon_kit_queue_.clear();
        pending_kit_name_.clear();
        pending_kit_granted_ = 0;
        return;
    }

    while (!pending_weapon_kit_queue_.empty()) {
        if (pending_weapon_.active) {
            return;
        }
        const QueuedWeaponAcquire item = pending_weapon_kit_queue_.front();
        pending_weapon_kit_queue_.pop_front();

        if (item.weapon_key == 0u ||
            !inv_.call<bool>(natives::hash::IS_WEAPON_VALID, item.weapon_key)) {
            continue;
        }

        const bool owned = inv_.call<bool>(natives::hash::HAS_PED_GOT_WEAPON,
                                           ped, item.weapon_key, static_cast<int32_t>(0), false);
        if (owned) {
            const uint32_t ammo_type = inv_.call<uint32_t>(
                natives::hash::GET_PED_AMMO_TYPE_FROM_WEAPON, ped, item.weapon_key);
            if (ammo_type != 0u) {
                int32_t max_ammo = 0;
                (void)inv_.call<bool>(natives::hash::GET_MAX_AMMO, ped, &max_ammo, item.weapon_key);
                if (max_ammo <= 0) {
                    max_ammo = 9999;
                }
                inv_.call<void>(natives::hash::SET_PED_AMMO_BY_TYPE, ped, ammo_type, max_ammo, static_cast<uint32_t>(0));
            }
            inv_.call<void>(natives::hash::SET_CURRENT_PED_WEAPON,
                            ped, item.weapon_key, true,
                            static_cast<int32_t>(0), false, false, static_cast<int32_t>(4));
            inv_.call<bool>(natives::hash::REFILL_CURRENT_WEAPON_AMMO, ped);
            ++pending_kit_granted_;
            continue;
        }

        // Prefer 1.0.2.1 VI_GIVE_ITEM_TO_PED_ASYNC with GiveItemFit::SwapRemove (MIT credit: ACDevkit/Kerosene)
        // so full carry slots replace cleanly without dropping weapons on the ground; fall back to Scarlett tx bridge.
        scarlett::AsyncEntityTask give_task{};
        std::string give_reason;
        if (scarlett::submit_give_item_task_ex(
                inv_, ped, item.weapon_key, 1, scarlett::GiveItemFit::SwapRemove, give_task, &give_reason)) {
            pending_weapon_ = {};
            pending_weapon_.active = true;
            pending_weapon_.owner_ped = ped;
            pending_weapon_.weapon_key = item.weapon_key;
            pending_weapon_.display_name = item.display_name;
            pending_weapon_.already_owned = false;
            pending_weapon_.quiet_toast = true;
            pending_weapon_.use_give_task = true;
            pending_weapon_.give_task = give_task;
            pending_weapon_.elapsed_sec = 0.0;
            return;
        }
        if (scarlett::is_transient_task_token_reason(give_reason)) {
            pending_weapon_ = {};
            pending_weapon_.active = true;
            pending_weapon_.owner_ped = ped;
            pending_weapon_.weapon_key = item.weapon_key;
            pending_weapon_.display_name = item.display_name;
            pending_weapon_.quiet_toast = true;
            pending_weapon_.awaiting_give_submit = true;
            pending_weapon_.elapsed_sec = 0.0;
            return;
        }

        if (scarlett::weapon_acquire_ready() &&
            scarlett::submit_weapon_acquire(ped, item.weapon_key, item.ammo_qty)) {
            pending_weapon_ = {};
            pending_weapon_.active = true;
            pending_weapon_.owner_ped = ped;
            pending_weapon_.weapon_key = item.weapon_key;
            pending_weapon_.display_name = item.display_name;
            pending_weapon_.already_owned = false;
            pending_weapon_.quiet_toast = true;
            pending_weapon_.use_give_task = false;
            pending_weapon_.elapsed_sec = 0.0;
            return;
        }
    }

    if (!pending_kit_name_.empty()) {
        const std::string kit_name = pending_kit_name_;
        const int granted = pending_kit_granted_;
        pending_kit_name_.clear();
        pending_kit_granted_ = 0;
        if (granted > 0) {
            notify("Loadout ready: " + kit_name + " (" + std::to_string(granted) + " weapons)");
        } else {
            notify("Loadout processed: " + kit_name);
        }
    }
}

void Trainer::refill_all_weapon_ammo(vise::NativeHandle ped) {
    if (!inv_.ready() || !ped.valid()) {
        notify("Player or natives unavailable");
        return;
    }

    uint32_t orig_weapon = 0u;
    const bool had_current = inv_.call<bool>(natives::hash::GET_CURRENT_PED_WEAPON,
                                             ped, &orig_weapon, static_cast<int32_t>(0), false);
    inv_.call<bool>(natives::hash::REFILL_CURRENT_WEAPON_AMMO, ped);

    int refilled_count = 0;
    for (const auto& entry : kWeaponCatalog) {
        if (entry.default_ammo <= 1u) {
            continue;
        }
        if (inv_.call<bool>(natives::hash::HAS_PED_GOT_WEAPON,
                            ped, entry.key, static_cast<int32_t>(0), false)) {
            inv_.call<void>(natives::hash::SET_CURRENT_PED_WEAPON,
                            ped, entry.key, true,
                            static_cast<int32_t>(0), false, false, static_cast<int32_t>(4));
            inv_.call<bool>(natives::hash::REFILL_CURRENT_WEAPON_AMMO, ped);
            ++refilled_count;
        }
    }

    if (had_current && orig_weapon != 0u) {
        inv_.call<void>(natives::hash::SET_CURRENT_PED_WEAPON,
                        ped, orig_weapon, true,
                        static_cast<int32_t>(0), false, false, static_cast<int32_t>(4));
        inv_.call<bool>(natives::hash::REFILL_CURRENT_WEAPON_AMMO, ped);
    }

    if (refilled_count > 0) {
        notify("Refilled ammo for " + std::to_string(refilled_count) + " weapons");
    } else {
        notify("All carried weapon ammo refilled");
    }
}

void Trainer::apply_atmosphere_preset(std::size_t preset_index) {
    if (!inv_.ready() || preset_index >= kAtmospherePresets.size()) {
        return;
    }
    const auto& preset = kAtmospherePresets[preset_index];
    const int32_t safe_h = std::clamp(preset.hour, 0, 23);
    const int32_t safe_m = std::clamp(preset.minute, 0, 59);
    const int safe_beaufort = std::clamp(preset.beaufort_scale, kMinBeaufortScale, kMaxBeaufortScale);

    std::vector<uint32_t> loaded_hashes;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        world_.beaufort_scale = safe_beaufort;
        loaded_hashes = cached_weather_hashes_;
    }

    uint32_t weather_hash = natives::joaat32(preset.weather_name);
    if (!loaded_hashes.empty()) {
        const auto has_hash = [&](uint32_t h) {
            return std::find(loaded_hashes.begin(), loaded_hashes.end(), h) != loaded_hashes.end();
        };
        if (!has_hash(weather_hash) && preset.fallback_weather_name != nullptr) {
            const uint32_t fallback_hash = natives::joaat32(preset.fallback_weather_name);
            if (has_hash(fallback_hash)) {
                weather_hash = fallback_hash;
            }
        }
    }

    if (!orig_weather_.has_value()) {
        OriginalWeatherState orig{};
        inv_.call<void>(natives::hash::GET_CURR_WEATHER_STATE, &orig.prev_hash, &orig.next_hash, &orig.blend);
        if (!scarlett::read_weather_frozen_flag(orig.frozen)) {
            orig.frozen = inv_.call<bool>(natives::hash::GET_WEATHER_TYPE_FROZEN) ? 1u : 0u;
        }
        orig_weather_ = orig;
    }

    inv_.call<void>(natives::hash::SET_CLOCK_TIME, safe_h, safe_m, static_cast<int32_t>(0), true);
    inv_.call<void>(natives::hash::SET_CURR_WEATHER_STATE, weather_hash, weather_hash, 0.0f, true);
    inv_.call<void>(natives::hash::OVERRIDE_OCEAN_BEAUFORT_SCALE,
                    static_cast<int32_t>(safe_beaufort), safe_beaufort >= 0);

    notify(std::string("Atmosphere: ") + preset.name);
}

void Trainer::reset_atmosphere_to_live() {
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        world_.freeze_time = false;
        world_.wetness_override = 0.0f;
        world_.wind_speed = 0.0f;
        world_.beaufort_scale = -1;
    }
    if (!inv_.ready()) {
        return;
    }
    if (orig_weather_.has_value()) {
        inv_.call<void>(natives::hash::SET_CURR_WEATHER_STATE,
                        orig_weather_->prev_hash, orig_weather_->next_hash,
                        orig_weather_->blend, orig_weather_->frozen != 0u);
        orig_weather_.reset();
    }
    inv_.call<void>(natives::hash::CLEAR_WETNESS_OVERRIDE);
    inv_.call<void>(natives::hash::SET_WIND_SPEED, -1.0f);
    (void)scarlett::set_clock_paused_safe(inv_, false);
    inv_.call<void>(natives::hash::OVERRIDE_OCEAN_BEAUFORT_SCALE, static_cast<int32_t>(-1), false);
    notify("Atmosphere reset to live weather & clock");
}

void Trainer::teleport_entity_safe(vise::NativeHandle ped, vise::Vec3 pos, float heading, bool save_undo) {
    if (!inv_.ready() || !ped.valid() || !finite_vec3(pos)) {
        return;
    }
    const auto target = get_move_target(ped);
    if (save_undo) {
        const auto cur = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, target, true);
        const float cur_h = inv_.call<float>(natives::hash::GET_ENTITY_HEADING, target);
        if (finite_vec3(cur)) {
            std::lock_guard<std::mutex> lk(state_mutex_);
            teleport_.undo_pos = cur;
            teleport_.undo_heading = std::isfinite(cur_h) ? cur_h : 0.0f;
            teleport_.has_undo = true;
        }
    }

    inv_.call<void>(natives::hash::REQUEST_COLLISION_AT_COORD, pos);
    inv_.call<void>(natives::hash::SET_ENTITY_COORDS_HEADING_NO_OFF, target, pos, heading, false, false, 0.0f);
    if (prev_noclip_) {
        noclip_pos_ = pos;
        noclip_has_pos_ = true;
    }
}

void Trainer::begin_ground_sweep_teleport(vise::NativeHandle ped, float x, float y,
                                          const std::string& label, float fallback_z,
                                          bool need_ground,
                                          std::optional<float> target_heading) {
    if (!inv_.ready() || !ped.valid()) {
        return;
    }
    uint8_t raw_switch = 0u;
    if (inv_.call<bool>(natives::hash::IS_PLAYER_SWITCH_IN_PROGRESS) ||
        (scarlett::read_player_switch_in_progress(raw_switch) && raw_switch != 0u)) {
        notify("Cannot teleport while player switch is active");
        return;
    }

    const auto target = get_move_target(ped);
    const auto cur = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, target, true);
    const float cur_h = inv_.call<float>(natives::hash::GET_ENTITY_HEADING, target);

    if (pending_tp_.active) {
        if (pending_tp_.load_scene_started || inv_.call<bool>(natives::hash::IS_LOAD_SCENE_ACTIVE)) {
            inv_.call<void>(natives::hash::LOAD_SCENE_STOP);
        }
        bool noclip_active = false;
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            noclip_active = self_.noclip;
        }
        if (pending_tp_.froze_entity && !noclip_active &&
            pending_tp_.target_entity.valid() &&
            !handles_equal(pending_tp_.target_entity, target) &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, pending_tp_.target_entity)) {
            if (handles_equal(pending_tp_.target_entity, pending_tp_.owner_ped)) {
                const int32_t cur_tid = inv_.call<int32_t>(natives::hash::GET_ID_OF_THIS_THREAD);
                (void)scarlett::clear_ped_script_lock(
                    pending_tp_.target_entity, scarlett::PedLockKind::Freeze, false, 0, cur_tid, true);
            }
            inv_.call<void>(natives::hash::FREEZE_ENTITY_POSITION, pending_tp_.target_entity, false);
        }
    } else if (finite_vec3(cur)) {
        std::lock_guard<std::mutex> lk(state_mutex_);
        teleport_.undo_pos = cur;
        teleport_.undo_heading = std::isfinite(cur_h) ? cur_h : 0.0f;
        teleport_.has_undo = true;
    }

    const float resolved_heading =
        (target_heading.has_value() && std::isfinite(*target_heading))
            ? *target_heading
            : (std::isfinite(cur_h) ? cur_h : 0.0f);

    pending_tp_ = {};
    pending_tp_.active = true;
    pending_tp_.target_x = x;
    pending_tp_.target_y = y;
    pending_tp_.fallback_z = fallback_z;
    pending_tp_.target_heading = resolved_heading;
    pending_tp_.need_ground = need_ground;
    pending_tp_.moved = false;
    pending_tp_.ready_samples = 0;
    pending_tp_.elapsed_sec = 0.0;
    pending_tp_.settle_sec = 0.0;
    pending_tp_.owner_ped = ped;
    pending_tp_.target_entity = target;
    pending_tp_.label = label;

    inv_.call<void>(natives::hash::FREEZE_ENTITY_POSITION, target, true);
    pending_tp_.froze_entity = true;

    const vise::Vec3 focus_pos{x, y, std::max(fallback_z, 50.0f)};
    inv_.call<void>(natives::hash::SET_FOCUS_POS_AND_VEL, focus_pos, vise::Vec3{0.0f, 0.0f, 0.0f});
    inv_.call<void>(natives::hash::REQUEST_COLLISION_AT_COORD, focus_pos);

    if (inv_.call<bool>(natives::hash::IS_LOAD_SCENE_ACTIVE)) {
        inv_.call<void>(natives::hash::LOAD_SCENE_STOP);
    }
    bool scene_started = inv_.call<bool>(
        natives::hash::LOAD_SCENE_START_SPHERE, focus_pos, 60.0f, static_cast<int32_t>(0));
    if (!scene_started) {
        inv_.call<void>(natives::hash::LOAD_SCENE_STOP);
        scene_started = inv_.call<bool>(
            natives::hash::LOAD_SCENE_START_SPHERE, focus_pos, 60.0f, static_cast<int32_t>(0));
    }
    pending_tp_.load_scene_started = scene_started;
    pending_tp_.load_scene_ready = !scene_started;
    notify("Loading terrain for " + label + "...");
}

void Trainer::begin_waypoint_teleport(vise::NativeHandle ped) {
    if (!inv_.ready() || !ped.valid()) {
        return;
    }
    if (!inv_.call<bool>(natives::hash::IS_WAYPOINT_ACTIVE)) {
        notify("No waypoint set on map");
        return;
    }
    const auto wp = inv_.call<vise::Vec3>(natives::hash::GET_WAYPOINT_COORDS);
    if (!finite_vec3(wp)) {
        notify("Waypoint coordinates unavailable");
        return;
    }
    begin_ground_sweep_teleport(ped, wp.x, wp.y, "waypoint", 200.0f);
}

void Trainer::advance_teleport(vise::NativeHandle ped, double dt) {
    if (!pending_tp_.active) {
        return;
    }
    pending_tp_.elapsed_sec += dt;

    const auto target = get_move_target(ped);
    auto finish_tp = [&](const std::string& msg) {
        if (pending_tp_.load_scene_started || inv_.call<bool>(natives::hash::IS_LOAD_SCENE_ACTIVE)) {
            inv_.call<void>(natives::hash::LOAD_SCENE_STOP);
        }
        inv_.call<void>(natives::hash::CLEAR_FOCUS);
        bool noclip_active = false;
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            noclip_active = self_.noclip;
        }
        if (pending_tp_.froze_entity && !noclip_active &&
            pending_tp_.target_entity.valid() &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, pending_tp_.target_entity)) {
            if (handles_equal(pending_tp_.target_entity, pending_tp_.owner_ped)) {
                const int32_t cur_tid = inv_.call<int32_t>(natives::hash::GET_ID_OF_THIS_THREAD);
                (void)scarlett::clear_ped_script_lock(
                    pending_tp_.target_entity, scarlett::PedLockKind::Freeze, false, 0, cur_tid, true);
            }
            inv_.call<void>(natives::hash::FREEZE_ENTITY_POSITION, pending_tp_.target_entity, false);
        }
        pending_tp_ = {};
        notify(msg);
    };

    if (!handles_equal(ped, pending_tp_.owner_ped) ||
        !handles_equal(target, pending_tp_.target_entity) ||
        !inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, target)) {
        finish_tp("Teleport cancelled");
        return;
    }

    if (pending_tp_.moved) {
        pending_tp_.settle_sec += dt;
        if (pending_tp_.settle_sec >= 0.15) {
            finish_tp("Teleported to " + pending_tp_.label);
        }
        return;
    }

    if (pending_tp_.elapsed_sec >= 10.0) {
        const vise::Vec3 fallback{pending_tp_.target_x, pending_tp_.target_y, pending_tp_.fallback_z};
        inv_.call<void>(natives::hash::SET_ENTITY_COORDS_HEADING_NO_OFF,
                        target, fallback, pending_tp_.target_heading, false, false, 0.0f);
        if (prev_noclip_) {
            noclip_pos_ = fallback;
            noclip_has_pos_ = true;
        }
        finish_tp("Teleported to " + pending_tp_.label + " (fallback height)");
        return;
    }

    const vise::Vec3 probe{pending_tp_.target_x, pending_tp_.target_y, 1000.0f};
    inv_.call<void>(natives::hash::REQUEST_COLLISION_AT_COORD, probe);

    if (pending_tp_.load_scene_started && !pending_tp_.load_scene_ready) {
        if (inv_.call<bool>(natives::hash::IS_LOAD_SCENE_LOADED)) {
            pending_tp_.load_scene_ready = true;
        } else if (pending_tp_.elapsed_sec < 2.5) {
            return;
        } else {
            pending_tp_.load_scene_ready = true;
        }
    }

    float ground_z = pending_tp_.fallback_z;
    if (pending_tp_.need_ground) {
        natives::AlignedVec3 normal{};
        float gz = 0.0f;
        if (!inv_.call<bool>(natives::hash::GET_GROUND_Z_AND_NORMAL, probe, &gz, &normal) ||
            !std::isfinite(gz) || gz < -150.0f) {
            return;
        }
        ground_z = gz + (handles_equal(target, ped) ? 0.6f : 1.2f);
    }

    const vise::Vec3 land{pending_tp_.target_x, pending_tp_.target_y, ground_z};
    if (!inv_.call<bool>(natives::hash::HAS_COLLISION_LOADED_AT_POS, land)) {
        pending_tp_.ready_samples = 0;
        return;
    }
    if (++pending_tp_.ready_samples < 3 || pending_tp_.elapsed_sec < 0.2) {
        return;
    }

    inv_.call<void>(natives::hash::SET_ENTITY_COORDS_HEADING_NO_OFF,
                    target, land, pending_tp_.target_heading, false, false, 0.0f);
    if (prev_noclip_) {
        noclip_pos_ = land;
        noclip_has_pos_ = true;
    }
    pending_tp_.moved = true;
    pending_tp_.settle_sec = 0.0;
}

void Trainer::save_current_position_bookmark(vise::NativeHandle ped) {
    if (!inv_.ready() || !ped.valid()) {
        notify("Player or natives unavailable");
        return;
    }
    const auto target = get_move_target(ped);
    const auto pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, target, true);
    const float hdg = inv_.call<float>(natives::hash::GET_ENTITY_HEADING, target);
    if (!finite_vec3(pos)) {
        notify("Current coordinates unavailable");
        return;
    }
    const float safe_hdg = std::isfinite(hdg) ? hdg : 0.0f;

    std::optional<CustomBookmark> added;
    bool full = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        if (settings_store_.bookmarks().size() >= MenuSettingsStore::kMaxBookmarks) {
            full = true;
        } else {
            added = settings_store_.add_bookmark(pos.x, pos.y, pos.z, safe_hdg);
        }
    }
    if (full) {
        notify("Bookmark limit reached (64/64) - delete one first");
        return;
    }
    if (!added.has_value()) {
        notify("Failed to add bookmark");
        return;
    }

    if (save_profile()) {
        notify("Saved bookmark: " + added->name);
    } else {
        notify("Added " + added->name + " (disk save failed)");
    }
}

void Trainer::save_current_spot_location(vise::NativeHandle ped) {
    if (!inv_.ready() || !ped.valid()) {
        notify("Player or natives unavailable");
        return;
    }
    const auto target = get_move_target(ped);
    const auto pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, target, true);
    const float hdg_rad = inv_.call<float>(natives::hash::GET_ENTITY_HEADING, target);
    if (!finite_vec3(pos)) {
        notify("Current coordinates unavailable");
        return;
    }
    const float heading_deg = normalize_heading_deg(hdg_rad);

    std::string zone_name;
    {
        std::lock_guard<std::mutex> lk(hud_mutex_);
        zone_name = diag_.zone_name;
    }
    if (zone_name.empty()) {
        zone_name = classify_leonida_region(pos.x, pos.y);
    }

    std::optional<SavedLocation> added;
    bool full = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        if (saved_locations_.size() >= SavedLocationStore::kMaxLocations) {
            full = true;
        } else {
            added = saved_locations_.add_auto_named(pos.x, pos.y, pos.z, heading_deg, zone_name);
        }
    }
    if (full) {
        notify("Saved locations limit reached (64/64) - delete one first");
        return;
    }
    if (!added.has_value()) {
        notify("Failed to save current spot");
        return;
    }

    if (save_saved_locations()) {
        notify("Saved spot: " + added->name);
    } else {
        notify("Saved " + added->name + " (disk save failed)");
    }
}

std::string Trainer::format_telemetry_snapshot_line() const {
    const LiveDiagnosticsSnapshot d = diagnostics_snapshot();
    const char* region = classify_leonida_region(d.player_x, d.player_y);
    const float deg = normalize_heading_deg(d.heading_rad);
    const float mph = d.speed_kmh * 0.621371f;
    const std::string protag = d.protagonist_name.empty() ? std::string("Unknown") : d.protagonist_name;
    const std::string radio = format_radio_hash(d.radio_station_hash);

    char veh_buf[256]{};
    if (d.in_vehicle) {
        char fuel_buf[24]{};
        if (d.fuel_pct >= 0.0f) {
            std::snprintf(fuel_buf, sizeof(fuel_buf), "%.0f%%", static_cast<double>(d.fuel_pct));
        } else {
            std::snprintf(fuel_buf, sizeof(fuel_buf), "N/A");
        }
        char rpm_buf[24]{};
        if (d.engine_rpm >= 0.0f && std::isfinite(d.engine_rpm)) {
            std::snprintf(rpm_buf, sizeof(rpm_buf), "%d",
                          static_cast<int>(std::round(std::clamp(d.engine_rpm, 0.0f, 30000.0f))));
        } else {
            std::snprintf(rpm_buf, sizeof(rpm_buf), "N/A");
        }
        std::snprintf(veh_buf, sizeof(veh_buf),
                      "veh=%s(0x%016llX) speed=%.1fkmh/%.1fmph rpm=%s eng=%.0f%% fuel=%s plate=%s",
                      d.vehicle_display_name.empty() ? "Unknown" : d.vehicle_display_name.c_str(),
                      static_cast<unsigned long long>(d.vehicle_model_hash),
                      static_cast<double>(d.speed_kmh),
                      static_cast<double>(mph),
                      rpm_buf,
                      static_cast<double>(d.engine_health_pct),
                      fuel_buf,
                      d.license_plate_text.empty() ? "N/A" : d.license_plate_text.c_str());
    } else {
        std::snprintf(veh_buf, sizeof(veh_buf), "veh=OnFoot");
    }

    char line[512]{};
    std::snprintf(line, sizeof(line),
                  "[vise-menu] telemetry: build=\"%s\" protag=%s(0x%08X) xyz=(%.2f,%.2f,%.2f) "
                  "hdg=%.1fdeg/%.3frad region=\"%s\" %s wanted=%d/6 radio=%s luau=%zu/%zu",
                  kViseMenuBuildInfo,
                  protag.c_str(),
                  d.protagonist_hash,
                  static_cast<double>(d.player_x),
                  static_cast<double>(d.player_y),
                  static_cast<double>(d.player_z),
                  static_cast<double>(deg),
                  static_cast<double>(d.heading_rad),
                  region,
                  veh_buf,
                  std::clamp(d.wanted_level, 0, kMaxWantedStars),
                  radio.c_str(),
                  d.active_luau_scripts,
                  kLuauActiveScriptLimit);
    return line;
}

void Trainer::teleport_to_nearest_road(vise::NativeHandle ped) {
    if (!inv_.ready() || !ped.valid()) {
        notify("Local player not ready");
        return;
    }
    const auto target = get_move_target(ped);
    const auto pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, target, true);
    if (!finite_vec3(pos)) {
        notify("Could not read current position");
        return;
    }

    // Binary-verified 1.0.2.1 PATH::GET_CLOSEST_VEHICLE_NODE_WITH_HEADING (0x34DBCCABDC3002B3):
    //   outPos MUST be alignas(16) (vmovaps!), outHeading is in RADIANS [-pi, +pi].
    natives::AlignedVec3 node_pos{};
    float node_hdg_rad = 0.0f;
    const bool found = inv_.call<bool>(
        natives::hash::PATH_GET_CLOSEST_VEH_NODE_HEADING,
        pos, &node_pos, &node_hdg_rad, static_cast<int32_t>(1));
    if (!found || !finite_vec3(node_pos.to_vec3())) {
        notify("No road node found nearby");
        return;
    }
    const float safe_hdg = std::isfinite(node_hdg_rad)
        ? node_hdg_rad
        : inv_.call<float>(natives::hash::GET_ENTITY_HEADING, target);

    const float dx = node_pos.x - pos.x;
    const float dy = node_pos.y - pos.y;
    const float dist_xy = std::sqrt(dx * dx + dy * dy);
    if (node_pos.z > -100.0f && dist_xy < 150.0f) {
        teleport_entity_safe(ped, {node_pos.x, node_pos.y, node_pos.z + 0.75f}, safe_hdg, true);
        notify("Teleported to nearest road");
    } else {
        const float safe_z = (node_pos.z > -100.0f) ? (node_pos.z + 1.0f) : 100.0f;
        begin_ground_sweep_teleport(ped, node_pos.x, node_pos.y, "nearest road",
                                    safe_z, true, safe_hdg);
    }
}

void Trainer::prune_invalid_bodyguards() {
    if (!inv_.ready()) {
        bodyguard_count_cached_.store(bodyguards_.size(), std::memory_order_release);
        return;
    }
    bodyguards_.erase(
        std::remove_if(bodyguards_.begin(), bodyguards_.end(),
                       [this](const TrackedBodyguard& bg) {
                           return !bg.handle.valid() ||
                                  !inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, bg.handle);
                       }),
        bodyguards_.end());
    bodyguard_count_cached_.store(bodyguards_.size(), std::memory_order_release);
}

void Trainer::configure_bodyguard(vise::NativeHandle player_ped, vise::NativeHandle guard_ped) {
    if (!inv_.ready() || !player_ped.valid() || !guard_ped.valid()) {
        return;
    }

    int formation = 0;
    bool bg_god = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        formation = std::clamp(bodyguard_cfg_.formation, 0, 4);
        bg_god = bodyguard_cfg_.god_mode;
    }

    // Binary-verified 1.0.2.1 CPedGroup setup (NEVER call PLAYER::GET_PLAYER_GROUP!).
    vise::NativeHandle group = inv_.call<vise::NativeHandle>(
        natives::hash::GET_PED_GROUP_INDEX, player_ped);
    if (!group.valid() || !inv_.call<bool>(natives::hash::DOES_GROUP_EXIST, group)) {
        group = inv_.call<vise::NativeHandle>(natives::hash::CREATE_GROUP);
        if (group.valid()) {
            inv_.call<void>(natives::hash::SET_PED_AS_GROUP_LEADER, player_ped, group, true);
        }
    }

    if (group.valid()) {
        inv_.call<void>(natives::hash::SET_GROUP_SEPARATION_RANGE, group, 250.0f);
        inv_.call<void>(natives::hash::SET_GROUP_FORMATION, group, static_cast<int32_t>(formation));
        inv_.call<void>(natives::hash::SET_PED_AS_GROUP_MEMBER, guard_ped, group);
        inv_.call<void>(natives::hash::SET_PED_CAN_TELEPORT_TO_LEADER, guard_ped, group, true);
    }

    // Match player's live relationship group (no hardcoded GTA V strings needed).
    const uint32_t player_rel = inv_.call<uint32_t>(
        natives::hash::GET_PED_RELATIONSHIP_GROUP_HASH, player_ped);
    if (player_rel != 0u) {
        inv_.call<void>(natives::hash::SET_PED_RELATIONSHIP_GROUP_HASH, guard_ped, player_rel);
    }

    // Verified 1.0.2.1 ePedScriptConfigFlags (replaces removed SET_PED_NEVER_LEAVES_GROUP).
    inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, guard_ped,
                    natives::ped_config_flag::NEVER_LEAVES_GROUP, true);
    inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, guard_ped,
                    natives::ped_config_flag::KEEP_RELATIONSHIP_GROUP_AFTER_CLEANUP, true);
    inv_.call<void>(natives::hash::SET_PED_KEEP_TASK, guard_ped, true);

    // Verified 1.0.2.1 combat attributes, ability & accuracy (100 auto-sets PerfectAccuracy).
    inv_.call<void>(natives::hash::SET_PED_COMBAT_ATTRIBUTES, guard_ped, static_cast<int32_t>(6), true);
    inv_.call<void>(natives::hash::SET_PED_COMBAT_ATTRIBUTES, guard_ped, static_cast<int32_t>(7), true);
    inv_.call<void>(natives::hash::SET_PED_COMBAT_ATTRIBUTES, guard_ped, static_cast<int32_t>(43), true);
    inv_.call<void>(natives::hash::SET_PED_COMBAT_ATTRIBUTES, guard_ped, static_cast<int32_t>(107), true);
    inv_.call<void>(natives::hash::SET_PED_COMBAT_ABILITY, guard_ped, static_cast<int32_t>(2));
    inv_.call<void>(natives::hash::SET_PED_ACCURACY, guard_ped, static_cast<int32_t>(100));

    // GTA VI native Buddy link.
    inv_.call<void>(natives::hash::BUDDY_ADD_PED, player_ped, guard_ped);
    inv_.call<void>(natives::hash::SET_ENABLE_BUDDY_MODE, guard_ped, true);

    if (bg_god) {
        inv_.call<void>(natives::hash::SET_ENTITY_INVINCIBLE, guard_ped, true);
    }
}

void Trainer::apply_bodyguards_tick(vise::NativeHandle ped) {
    (void)ped;
    if (bodyguards_.empty()) {
        bodyguard_count_cached_.store(0u, std::memory_order_release);
        return;
    }
    prune_invalid_bodyguards();
    bool bg_god = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        bg_god = bodyguard_cfg_.god_mode;
    }
    if (bg_god) {
        for (const auto& bg : bodyguards_) {
            inv_.call<void>(natives::hash::SET_ENTITY_INVINCIBLE, bg.handle, true);
        }
    }
}

void Trainer::update_hud_snapshot(vise::NativeHandle ped) {
    int speedo_mode = 0;
    bool noclip_active = false;
    std::size_t active_luau = 0u;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        speedo_mode = vehicle_.speedometer_mode;
        noclip_active = self_.noclip;
        active_luau = luau_snapshot_loaded_ ? luau_snapshot_.active_count : 0u;
    }

    const auto pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, ped, true);
    const auto veh = get_player_vehicle(ped);
    const bool in_veh = veh.valid();
    const float raw_hdg = inv_.call<float>(natives::hash::GET_ENTITY_HEADING, in_veh ? veh : ped);
    const float hdg_rad = std::isfinite(raw_hdg) ? raw_hdg : 0.0f;

    float speed_kmh = 0.0f;
    float engine_rpm = -1.0f;
    if (in_veh) {
        speed_kmh = inv_.call<float>(natives::hash::GET_ENTITY_SPEED, veh) * 3.6f;
        if (!std::isfinite(speed_kmh) || speed_kmh < 0.0f) {
            speed_kmh = 0.0f;
        }
        // Binary-verified 1.0.2.1: VEHICLE::GET_VEHICLE_ENVEFF_SCALE (0xC69FD0AC27EBDCDC)
        // returns CVehicleECS_C12 average engine RPM (rad/s * 9.549296f), or -1.0f when invalid.
        const float raw_rpm = inv_.call<float>(natives::hash::GET_VEHICLE_ENVEFF_SCALE, veh);
        if (std::isfinite(raw_rpm) && raw_rpm >= 0.0f) {
            engine_rpm = std::clamp(raw_rpm, 0.0f, 30000.0f);
        }
    }

    int clock_h = 12;
    int clock_m = 0;
    int wanted_lvl = 0;
    uint32_t char_hash = 0u;
    uint32_t radio_hash = 0u;
    std::string protag_name;
    uint64_t veh_model_hash = 0u;
    std::string veh_display;
    float engine_pct = 0.0f;
    float fuel_pct = -1.0f;
    std::string plate_text;
    uint32_t street_hash = 0u;
    uint32_t crossing_hash = 0u;
    bool on_road = false;
    float road_speed_mph = -1.0f;
    {
        std::lock_guard<std::mutex> hlk(hud_mutex_);
        clock_h = hud_.clock_hour;
        clock_m = hud_.clock_min;
        wanted_lvl = hud_.wanted_level;
        protag_name = hud_.protagonist_name;
        char_hash = diag_.protagonist_hash;
        radio_hash = diag_.radio_station_hash;
        veh_model_hash = diag_.vehicle_model_hash;
        veh_display = diag_.vehicle_display_name;
        engine_pct = diag_.engine_health_pct;
        fuel_pct = diag_.fuel_pct;
        plate_text = diag_.license_plate_text;
        street_hash = diag_.street_hash;
        crossing_hash = diag_.crossing_hash;
        on_road = diag_.on_road;
        road_speed_mph = diag_.road_speed_limit_mph;
    }

    const std::string zone_name = classify_leonida_region(pos.x, pos.y);
    const bool veh_changed = !handles_equal(veh, diag_last_veh_);
    diag_last_veh_ = veh;

    hud_clock_timer_ += 1.0;
    const bool slow_refresh = (hud_clock_timer_ >= 15.0);
    if (slow_refresh) {
        hud_clock_timer_ = 0.0;
        clock_h = inv_.call<int32_t>(natives::hash::GET_CLOCK_HOURS);
        clock_m = inv_.call<int32_t>(natives::hash::GET_CLOCK_MINUTES);
        wanted_lvl = std::clamp(
            inv_.call<int32_t>(natives::hash::GET_PLAYER_WANTED_LEVEL, ped), 0, kMaxWantedStars);
        char_hash = inv_.call<uint32_t>(
            natives::hash::GET_PLAYER_CHARACTER_HASH, static_cast<int32_t>(0));
        radio_hash = inv_.call<uint32_t>(natives::hash::GET_PLAYER_RADIO_STATION_HASH);
        protag_name = scarlett::protagonist_name_from_hash(char_hash);

        // Binary-verified 1.0.2.1 PATH:: street/road telemetry.
        street_hash = 0u;
        crossing_hash = 0u;
        inv_.call<void>(natives::hash::PATH_GET_STREET_NAME_AT_COORD, pos, &street_hash, &crossing_hash);
        on_road = inv_.call<bool>(natives::hash::PATH_IS_POINT_ON_ROAD, pos);
        road_speed_mph = -1.0f;
        float node_hdg_rad = 0.0f;
        int32_t num_lanes = 0;
        const int32_t node_id = inv_.call<int32_t>(
            natives::hash::PATH_GET_NTH_CLOSEST_NODE_ID_HDG,
            pos, static_cast<int32_t>(1), &node_hdg_rad, &num_lanes, static_cast<int32_t>(1));
        if (node_id != -1 && inv_.call<bool>(natives::hash::PATH_IS_VEHICLE_NODE_ID_VALID, node_id)) {
            const float raw_mph = inv_.call<float>(
                natives::hash::PATH_GET_ROAD_NODE_SPEED_LIMIT, node_id, true);
            if (std::isfinite(raw_mph) && raw_mph >= 0.0f) {
                road_speed_mph = raw_mph;
            }
        }
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            if (char_hash != 0u && char_hash != cached_protagonist_hash_) {
                wardrobe_inventory_loaded_ = false;
                wardrobe_owned_map_.clear();
                wardrobe_is_male_ = (char_hash != scarlett::kPersCharLucia);
            }
            cached_protagonist_hash_ = char_hash;
            cached_radio_station_hash_ = radio_hash;
            cached_player_model_hash_ = inv_.call<uint64_t>(natives::hash::GET_ENTITY_MODEL, ped);
            wardrobe_state_.equipped_outfit_hash =
                inv_.call<uint32_t>(natives::hash::GET_EQUIPPED_OUTFIT_FOR_PED, ped);
        }
        // Wardrobe inventory is walked only when that menu is opened.
        // A protagonist change used to scan up to 8,192 children on this tick.
    }

    if (!in_veh) {
        veh_model_hash = 0u;
        veh_display.clear();
        engine_pct = 0.0f;
        fuel_pct = -1.0f;
        plate_text.clear();
    } else if (slow_refresh || veh_changed) {
        veh_model_hash = inv_.call<uint64_t>(natives::hash::GET_ENTITY_MODEL, veh);
        veh_display = lookup_vehicle_display_name(veh_model_hash);
        const float raw_eng = inv_.call<float>(natives::hash::GET_VEHICLE_ENGINE_HEALTH, veh);
        engine_pct = std::isfinite(raw_eng) ? (std::clamp(raw_eng, 0.0f, 1.0f) * 100.0f) : 0.0f;
        float fuel_cap = 0.0f;
        float fuel_lvl = 0.0f;
        inv_.call<void>(natives::hash::GET_VEHICLE_PETROL_CAPACITY_AND_LEVEL, veh, &fuel_cap, &fuel_lvl);
        if (std::isfinite(fuel_cap) && fuel_cap > 0.001f && std::isfinite(fuel_lvl)) {
            fuel_pct = std::clamp(fuel_lvl / fuel_cap, 0.0f, 1.0f) * 100.0f;
        } else {
            fuel_pct = -1.0f;
        }
        std::string live_plate;
        if (scarlett::read_vehicle_plate_text(veh, live_plate)) {
            plate_text = std::move(live_plate);
        } else if (veh_changed) {
            plate_text.clear();
        }
    }

    std::lock_guard<std::mutex> hlk(hud_mutex_);
    hud_.show_speedometer = (speedo_mode != 0);
    hud_.use_mph = (speedo_mode == 2);
    hud_.in_vehicle = in_veh;
    hud_.speed_kmh = speed_kmh;
    hud_.engine_rpm = engine_rpm;
    hud_.player_x = pos.x;
    hud_.player_y = pos.y;
    hud_.player_z = pos.z;
    hud_.heading_deg = normalize_heading_deg(hdg_rad);
    hud_.clock_hour = clock_h;
    hud_.clock_min = clock_m;
    hud_.wanted_level = wanted_lvl;
    hud_.noclip_active = noclip_active;
    hud_.freecam_active = (freecam_handle_ >= 0 && freecam_has_state_);
    hud_.natives_ready = true;
    hud_.protagonist_name = protag_name;
    hud_.zone_name = zone_name;
    hud_.street_hash = street_hash;
    hud_.on_road = on_road;

    diag_.natives_ready = true;
    diag_.protagonist_hash = char_hash;
    diag_.protagonist_name = std::move(protag_name);
    diag_.player_x = pos.x;
    diag_.player_y = pos.y;
    diag_.player_z = pos.z;
    diag_.heading_rad = hdg_rad;
    diag_.in_vehicle = in_veh;
    diag_.vehicle_model_hash = veh_model_hash;
    diag_.vehicle_display_name = std::move(veh_display);
    diag_.speed_kmh = speed_kmh;
    diag_.engine_rpm = engine_rpm;
    diag_.engine_health_pct = engine_pct;
    diag_.fuel_pct = fuel_pct;
    diag_.license_plate_text = std::move(plate_text);
    diag_.wanted_level = wanted_lvl;
    diag_.radio_station_hash = radio_hash;
    diag_.active_luau_scripts = active_luau;
    diag_.zone_name = zone_name;
    diag_.street_hash = street_hash;
    diag_.crossing_hash = crossing_hash;
    diag_.on_road = on_road;
    diag_.road_speed_limit_mph = road_speed_mph;
}

void Trainer::try_swap_protagonist_path_a(uint32_t target_perschar_hash) {
    if (!inv_.ready()) {
        notify("Natives unavailable");
        return;
    }

    uint8_t switch_in_progress = 0u;
    if (scarlett::read_player_switch_in_progress(switch_in_progress) && switch_in_progress != 0u) {
        notify("Protagonist swap already in progress");
        return;
    }
    if (inv_.call<bool>(natives::hash::GET_PLAYER_CHARACTER_SWAP_ACTIVE)) {
        notify("Protagonist swap already in progress");
        return;
    }

    const uint32_t cur_hash = inv_.call<uint32_t>(
        natives::hash::GET_PLAYER_CHARACTER_HASH, static_cast<int32_t>(0));
    const uint32_t partner_hash = inv_.call<uint32_t>(
        natives::hash::GET_PARTNER_PLAYER_CHARACTER_HASH);

    if (target_perschar_hash == 0u) {
        if (partner_hash == scarlett::kPersCharJason || partner_hash == scarlett::kPersCharLucia) {
            target_perschar_hash = partner_hash;
        } else if (cur_hash == scarlett::kPersCharJason) {
            target_perschar_hash = scarlett::kPersCharLucia;
        } else if (cur_hash == scarlett::kPersCharLucia) {
            target_perschar_hash = scarlett::kPersCharJason;
        } else {
            notify("Protagonist identity unavailable right now");
            return;
        }
    }

    const char* raw_name = scarlett::protagonist_name_from_hash(target_perschar_hash);
    const std::string target_name = (raw_name[0] != '\0') ? std::string(raw_name) : std::string("Partner");

    if (cur_hash == target_perschar_hash) {
        notify("Already playing as " + target_name);
        return;
    }

    // Verified Path A (safe synchronous swap without scrThread TLS handle allocation):
    // 1) Try live partner ped if target matches current partner.
    vise::NativeHandle target_ped{};
    if (partner_hash == target_perschar_hash) {
        target_ped = inv_.call<vise::NativeHandle>(natives::hash::GET_PARTNER_PED);
    }

    // 2) Fallback: resolve live PersChar by hash -> Ped handle when entity is ready.
    if (!target_ped.valid() &&
        inv_.call<bool>(natives::hash::IS_PERSISTENT_CHARACTER_ENTITY_READY, target_perschar_hash)) {
        const auto pc = inv_.call<vise::NativeHandle>(
            natives::hash::QUERY_PERSCHAR_INDEX_FROM_HASH, target_perschar_hash);
        if (pc.valid()) {
            target_ped = inv_.call<vise::NativeHandle>(natives::hash::GET_PERSCHAR_PED_INDEX, pc);
        }
    }

    if (!target_ped.valid() || !inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, target_ped)) {
        notify(target_name + " is not spawned nearby (Path A requires live ped)");
        return;
    }

    if (!inv_.call<bool>(natives::hash::IS_PROTAGONIST_PED_READY_FOR_SWITCH, target_ped)) {
        notify(target_name + " is not ready for switch right now");
        return;
    }

    // Record pre-swap position & heading BEFORE switching so the player can safely
    // teleport back via the explicit multi-tick ground-sweep action if the partner
    // was inside a locked interior.
    bool captured_pre_swap = false;
    vise::Vec3 pre_swap_pos{};
    float pre_swap_hdg = 0.0f;
    const auto cur_ped = get_player_ped();
    if (cur_ped.valid()) {
        const auto p = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, cur_ped, true);
        if (std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z)) {
            pre_swap_pos = p;
            const float h = inv_.call<float>(natives::hash::GET_ENTITY_HEADING, cur_ped);
            pre_swap_hdg = std::isfinite(h) ? h : 0.0f;
            captured_pre_swap = true;
        }
    }

    // Exact 5-arg (6-cell) ABI for PLAYER::_CHANGE_PLAYER_TO_PED (0x0AB768C90340657C):
    //   +0x00 playerIndex=0, +0x08..+0x10 Ped (16B), +0x18 bKeepTasks=0, +0x20 p3=0, +0x28 p4=0.
    // Note: do NOT call CLEAR_PED_TASKS_IMMEDIATELY or SET_ENTITY_COORDS_NO_OFFSET
    // on the same tick as CHANGE_PLAYER_TO_PED — yanking the newly swapped ped out
    // of its task/interior state mid-handover causes null-deref crashes on the next tick.
    const bool swapped = inv_.call<bool>(
        natives::hash::CHANGE_PLAYER_TO_PED,
        static_cast<int32_t>(0), target_ped, false, false, false);
    if (swapped) {
        if (!original_protagonist_hidden_) {
            original_protagonist_ped_ = {};
            original_protagonist_model_hash_ = 0u;
            original_protagonist_perschar_hash_ = 0u;
        }
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            cached_protagonist_hash_ = target_perschar_hash;
            wardrobe_inventory_loaded_ = false;
            wardrobe_owned_map_.clear();
            wardrobe_is_male_ = (target_perschar_hash != scarlett::kPersCharLucia);
            if (captured_pre_swap) {
                last_pre_swap_pos_ = pre_swap_pos;
                last_pre_swap_hdg_ = pre_swap_hdg;
                has_pre_swap_spot_ = true;
            }
        }
        {
            std::lock_guard<std::mutex> hlk(hud_mutex_);
            hud_.protagonist_name = target_name;
        }
        notify("Switched protagonist to " + target_name);
    } else {
        notify("Protagonist switch to " + target_name + " declined by game");
    }
}

HudState Trainer::hud_snapshot() const {
    std::lock_guard<std::mutex> lk(hud_mutex_);
    return hud_;
}

LiveDiagnosticsSnapshot Trainer::diagnostics_snapshot() const {
    std::lock_guard<std::mutex> lk(hud_mutex_);
    return diag_;
}

void Trainer::trigger_quick_waypoint() {
    enqueue([this]() {
        const auto ped = get_player_ped();
        if (ped.valid()) {
            begin_waypoint_teleport(ped);
        }
    });
}

void Trainer::set_noclip_enabled(bool enabled) {
    bool disabled_freecam = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        self_.noclip = enabled;
        if (!enabled) {
            noclip_force_release_ = true;
        } else if (camera_.freecam) {
            camera_.freecam = false;
            disabled_freecam = true;
        }
    }
    if (disabled_freecam) {
        enqueue([this]() { stop_freecam_unconditionally(get_player_ped()); });
    }
    notify(enabled ? (disabled_freecam ? "Noclip ON (Freecam disabled)" : "Noclip ON (WASD / Space / Ctrl)")
                   : "Noclip OFF");
}

void Trainer::set_freecam_enabled(bool enabled, bool photo_mode_label) {
    bool disabled_noclip = false;
    bool disabled_fp = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        camera_.freecam = enabled;
        if (enabled && self_.noclip) {
            self_.noclip = false;
            noclip_force_release_ = true;
            disabled_noclip = true;
        }
        if (enabled && camera_.first_person) {
            camera_.first_person = false;
            disabled_fp = true;
        }
    }
    if (!enabled) {
        enqueue([this]() { stop_freecam_unconditionally(get_player_ped()); });
    } else {
        if (disabled_noclip) {
            enqueue([this]() {
                const auto p = get_player_ped();
                const auto t = p.valid() ? get_move_target(p) : vise::NativeHandle{};
                stop_noclip_unconditionally(t, p);
                prev_noclip_ = false;
                noclip_release_ticks_ = 0;
            });
        }
        if (disabled_fp) {
            enqueue([this]() { stop_first_person_unconditionally(false); });
        }
    }
    if (photo_mode_label) {
        notify(enabled ? (disabled_noclip ? "Freecam / Photo Mode ON (Noclip disabled)"
                                          : (disabled_fp ? "Freecam / Photo Mode ON (First-Person disabled)"
                                                         : "Freecam / Photo Mode ON"))
                       : "Freecam / Photo Mode OFF");
    } else {
        notify(enabled ? (disabled_noclip ? "Freecam ON (Noclip disabled)"
                                          : (disabled_fp ? "Freecam ON (First-Person disabled)"
                                                         : "Freecam ON (WASD / Arrows or IJKL / QE or Space-Ctrl / Shift)"))
                       : "Freecam OFF");
    }
}

void Trainer::set_first_person_enabled(bool enabled) {
    bool disabled_freecam = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        camera_.first_person = enabled;
        if (enabled && camera_.freecam) {
            camera_.freecam = false;
            disabled_freecam = true;
        }
    }
    if (!enabled) {
        enqueue([this]() { stop_first_person_unconditionally(false); });
    } else if (disabled_freecam) {
        enqueue([this]() { stop_freecam_unconditionally(get_player_ped()); });
    }
    notify(enabled ? (disabled_freecam ? "First-Person View ON (Freecam disabled)" : "First-Person View ON")
                   : "First-Person View OFF");
}

void Trainer::trigger_quick_noclip_toggle() {
    bool next_val = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        next_val = !self_.noclip;
    }
    set_noclip_enabled(next_val);
}

void Trainer::trigger_quick_freecam_toggle() {
    bool next_val = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        next_val = !camera_.freecam;
    }
    set_freecam_enabled(next_val, false);
}

void Trainer::trigger_quick_heal_and_repair() {
    enqueue([this]() {
        const auto ped = get_player_ped();
        if (!ped.valid()) {
            return;
        }
        int32_t max_hp = inv_.call<int32_t>(natives::hash::GET_PED_MAX_HEALTH, ped);
        if (max_hp < 200) {
            max_hp = 200;
        }
        inv_.call<void>(natives::hash::SET_ENTITY_HEALTH, ped, max_hp, vise::NativeHandle{}, false, false);
        (void)refill_ped_armour_6zone(inv_, ped);

        const auto veh = get_player_vehicle(ped);
        if (veh.valid()) {
            repair_vehicle_full(inv_, veh);
            notify("Healed, Armor refilled & Vehicle repaired");
        } else {
            notify("Health & 6-Zone Armor refilled");
        }
    });
}

void Trainer::trigger_quick_first_person_toggle() {
    bool next_val = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        next_val = !camera_.first_person;
    }
    set_first_person_enabled(next_val);
}

void Trainer::set_show_bookmark_blips(bool enabled) {
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        world_.show_bookmark_blips = enabled;
    }
    enqueue([this, enabled]() {
        if (enabled) {
            sync_bookmark_blips();
        } else {
            clear_all_bookmark_blips();
        }
    });
    notify(enabled ? "Bookmark Minimap Blips ON" : "Bookmark Minimap Blips OFF");
}

void Trainer::set_tag_spawned_vehicles_blip(bool enabled) {
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        vehicle_.tag_spawned_vehicles_blip = enabled;
    }
    enqueue([this, enabled]() {
        if (!enabled) {
            clear_all_spawned_vehicle_blips();
            return;
        }
        if (last_spawned_veh_.valid() && inv_.ready() &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, last_spawned_veh_)) {
            attach_spawned_vehicle_blip(last_spawned_veh_);
        }
    });
    notify(enabled ? "Spawned Vehicle Minimap Blips ON" : "Spawned Vehicle Minimap Blips OFF");
}

bool Trainer::show_bookmark_blips_enabled() const noexcept {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return world_.show_bookmark_blips;
}

bool Trainer::tag_spawned_vehicles_blip_enabled() const noexcept {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return vehicle_.tag_spawned_vehicles_blip;
}

void Trainer::clear_all_bookmark_blips() {
    for (auto& entry : bookmark_blips_) {
        natives::remove_blip_safe(inv_, entry.blip);
    }
    bookmark_blips_.clear();
}

void Trainer::sync_bookmark_blips() {
    bool show = false;
    std::vector<vise::Vec3> desired;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        show = world_.show_bookmark_blips;
        if (show) {
            const auto& bms = settings_store_.bookmarks();
            const auto& locs = saved_locations_.locations();
            desired.reserve(bms.size() + locs.size());
            for (const auto& bm : bms) {
                desired.push_back({bm.x, bm.y, bm.z});
            }
            for (const auto& loc : locs) {
                desired.push_back({loc.x, loc.y, loc.z});
            }
        }
    }

    if (!show || !inv_.ready()) {
        clear_all_bookmark_blips();
        return;
    }

    auto near_pos = [](const TrackedBookmarkBlip& a, const vise::Vec3& b) noexcept -> bool {
        const float dx = a.x - b.x;
        const float dy = a.y - b.y;
        const float dz = a.z - b.z;
        return (dx * dx + dy * dy + dz * dz) <= 0.01f;
    };

    std::vector<bool> matched(desired.size(), false);
    std::vector<TrackedBookmarkBlip> kept;
    kept.reserve(desired.size());

    for (auto& existing : bookmark_blips_) {
        const bool alive = (existing.blip != 0) &&
                           inv_.call<bool>(natives::hash::DOES_BLIP_EXIST, existing.blip);
        std::size_t match_idx = desired.size();
        if (alive) {
            for (std::size_t i = 0u; i < desired.size(); ++i) {
                if (!matched[i] && near_pos(existing, desired[i])) {
                    match_idx = i;
                    break;
                }
            }
        }
        if (match_idx < desired.size()) {
            matched[match_idx] = true;
            kept.push_back(existing);
        } else {
            natives::remove_blip_safe(inv_, existing.blip);
        }
    }

    for (std::size_t i = 0u; i < desired.size(); ++i) {
        if (matched[i]) {
            continue;
        }
        const int32_t blip = natives::add_blip_for_coords(
            inv_, desired[i], natives::blip_const::STYLE_DEBUG_PINK);
        if (blip != 0) {
            (void)inv_.call<bool>(natives::hash::BLIP_OVERRIDE_COLOUR,
                                  blip, true, natives::blip_const::COLOR_YELLOW);
            (void)inv_.call<bool>(natives::hash::SET_BLIP_SCALE, blip, 0.85f);
            kept.push_back(TrackedBookmarkBlip{desired[i].x, desired[i].y, desired[i].z, blip});
        }
    }

    bookmark_blips_ = std::move(kept);
}

void Trainer::attach_spawned_vehicle_blip(vise::NativeHandle veh) {
    if (!inv_.ready() || !veh.valid()) {
        return;
    }
    bool enabled = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        enabled = vehicle_.tag_spawned_vehicles_blip;
    }
    if (!enabled) {
        return;
    }

    for (auto& entry : spawned_vehicle_blips_) {
        if (handles_equal(entry.vehicle, veh)) {
            if (entry.blip != 0 && inv_.call<bool>(natives::hash::DOES_BLIP_EXIST, entry.blip)) {
                return;
            }
            natives::remove_blip_safe(inv_, entry.blip);
            entry.blip = natives::add_blip_for_entity(
                inv_, veh, natives::blip_const::STYLE_DEBUG_PINK);
            if (entry.blip != 0) {
                (void)inv_.call<bool>(natives::hash::BLIP_OVERRIDE_COLOUR,
                                      entry.blip, true, natives::blip_const::COLOR_WHITE);
                (void)inv_.call<bool>(natives::hash::SET_BLIP_SCALE, entry.blip, 0.90f);
            }
            return;
        }
    }

    const int32_t blip = natives::add_blip_for_entity(
        inv_, veh, natives::blip_const::STYLE_DEBUG_PINK);
    if (blip != 0) {
        (void)inv_.call<bool>(natives::hash::BLIP_OVERRIDE_COLOUR,
                              blip, true, natives::blip_const::COLOR_WHITE);
        (void)inv_.call<bool>(natives::hash::SET_BLIP_SCALE, blip, 0.90f);
        spawned_vehicle_blips_.push_back(TrackedVehicleBlip{veh, blip});
    }
}

void Trainer::remove_spawned_vehicle_blip(vise::NativeHandle veh) {
    if (!veh.valid() || spawned_vehicle_blips_.empty()) {
        return;
    }
    for (auto it = spawned_vehicle_blips_.begin(); it != spawned_vehicle_blips_.end(); ) {
        if (handles_equal(it->vehicle, veh)) {
            natives::remove_blip_safe(inv_, it->blip);
            it = spawned_vehicle_blips_.erase(it);
        } else {
            ++it;
        }
    }
}

void Trainer::clear_all_spawned_vehicle_blips() {
    for (auto& entry : spawned_vehicle_blips_) {
        natives::remove_blip_safe(inv_, entry.blip);
    }
    spawned_vehicle_blips_.clear();
}

void Trainer::apply_blips_tick() {
    bool show_bm = false;
    bool tag_veh = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        show_bm = world_.show_bookmark_blips;
        tag_veh = vehicle_.tag_spawned_vehicles_blip;
    }

    if (show_bm) {
        sync_bookmark_blips();
    } else if (!bookmark_blips_.empty()) {
        clear_all_bookmark_blips();
    }

    if (!tag_veh) {
        if (!spawned_vehicle_blips_.empty()) {
            clear_all_spawned_vehicle_blips();
        }
        return;
    }

    for (auto it = spawned_vehicle_blips_.begin(); it != spawned_vehicle_blips_.end(); ) {
        const bool veh_alive = it->vehicle.valid() &&
                               inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, it->vehicle);
        if (!veh_alive) {
            natives::remove_blip_safe(inv_, it->blip);
            it = spawned_vehicle_blips_.erase(it);
        } else {
            ++it;
        }
    }
}

QuickHotkeyBindings Trainer::quick_hotkeys() const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return quick_hotkeys_;
}

void Trainer::set_quick_hotkeys(const QuickHotkeyBindings& bindings) {
    QuickHotkeyBindings clean{};
    clean.noclip_vk = sanitize_quick_hotkey_vk(bindings.noclip_vk);
    clean.freecam_vk = sanitize_quick_hotkey_vk(bindings.freecam_vk);
    clean.waypoint_tp_vk = sanitize_quick_hotkey_vk(bindings.waypoint_tp_vk);
    clean.heal_vk = sanitize_quick_hotkey_vk(bindings.heal_vk);
    clean.firstperson_vk = sanitize_quick_hotkey_vk(bindings.firstperson_vk);
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        quick_hotkeys_ = clean;
    }
    maybe_auto_save_profile();
}

void Trainer::poll_quick_hotkeys_with_state(bool foreground,
                                            bool suppressed,
                                            bool noclip_down,
                                            bool freecam_down,
                                            bool waypoint_down,
                                            bool heal_down,
                                            bool firstperson_down) {
    if (!foreground || suppressed) {
        // Latch current physical key state so keys held while unfocused or typing
        // never fire spuriously on the first active tick.
        prev_hk_noclip_down_ = noclip_down;
        prev_hk_freecam_down_ = freecam_down;
        prev_hk_waypoint_down_ = waypoint_down;
        prev_hk_heal_down_ = heal_down;
        prev_hk_firstperson_down_ = firstperson_down;
        return;
    }

    const bool fire_noclip      = noclip_down      && !prev_hk_noclip_down_;
    const bool fire_freecam     = freecam_down     && !prev_hk_freecam_down_;
    const bool fire_waypoint    = waypoint_down    && !prev_hk_waypoint_down_;
    const bool fire_heal        = heal_down        && !prev_hk_heal_down_;
    const bool fire_firstperson = firstperson_down && !prev_hk_firstperson_down_;

    prev_hk_noclip_down_ = noclip_down;
    prev_hk_freecam_down_ = freecam_down;
    prev_hk_waypoint_down_ = waypoint_down;
    prev_hk_heal_down_ = heal_down;
    prev_hk_firstperson_down_ = firstperson_down;

    if (fire_noclip) {
        trigger_quick_noclip_toggle();
    }
    if (fire_freecam) {
        trigger_quick_freecam_toggle();
    }
    if (fire_waypoint) {
        trigger_quick_waypoint();
    }
    if (fire_heal) {
        trigger_quick_heal_and_repair();
    }
    if (fire_firstperson) {
        trigger_quick_first_person_toggle();
    }
}

void Trainer::poll_quick_hotkeys() {
    QuickHotkeyBindings hk{};
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        hk = quick_hotkeys_;
    }
    if (hk.noclip_vk == 0 && hk.freecam_vk == 0 &&
        hk.waypoint_tp_vk == 0 && hk.heal_vk == 0 &&
        hk.firstperson_vk == 0) {
        prev_hk_noclip_down_ = false;
        prev_hk_freecam_down_ = false;
        prev_hk_waypoint_down_ = false;
        prev_hk_heal_down_ = false;
        prev_hk_firstperson_down_ = false;
        return;
    }

    const bool fg = is_game_foreground();
    const bool search_or_text = menu_search_active_.load(std::memory_order_acquire);
    const bool menu_open = menu_open_.load(std::memory_order_acquire);

    auto is_raw_down = [](int vk) noexcept -> bool {
        if (vk <= 0 || vk > 255) {
            return false;
        }
        return (GetAsyncKeyState(vk) & 0x8000) != 0;
    };
    auto is_menu_nav_numpad = [](int vk) noexcept -> bool {
        return vk == VK_NUMPAD0 || vk == VK_NUMPAD2 || vk == VK_NUMPAD4 ||
               vk == VK_NUMPAD5 || vk == VK_NUMPAD6 || vk == VK_NUMPAD8;
    };

    const bool raw_nc = is_raw_down(hk.noclip_vk);
    const bool raw_fc = is_raw_down(hk.freecam_vk);
    const bool raw_wp = is_raw_down(hk.waypoint_tp_vk);
    const bool raw_hl = is_raw_down(hk.heal_vk);
    const bool raw_fp = is_raw_down(hk.firstperson_vk);

    const bool block_nc = menu_open && is_menu_nav_numpad(hk.noclip_vk);
    const bool block_fc = menu_open && is_menu_nav_numpad(hk.freecam_vk);
    const bool block_wp = menu_open && is_menu_nav_numpad(hk.waypoint_tp_vk);
    const bool block_hl = menu_open && is_menu_nav_numpad(hk.heal_vk);
    const bool block_fp = menu_open && is_menu_nav_numpad(hk.firstperson_vk);

    if (block_nc) prev_hk_noclip_down_ = raw_nc;
    if (block_fc) prev_hk_freecam_down_ = raw_fc;
    if (block_wp) prev_hk_waypoint_down_ = raw_wp;
    if (block_hl) prev_hk_heal_down_ = raw_hl;
    if (block_fp) prev_hk_firstperson_down_ = raw_fp;

    poll_quick_hotkeys_with_state(
        fg,
        search_or_text,
        block_nc ? prev_hk_noclip_down_ : raw_nc,
        block_fc ? prev_hk_freecam_down_ : raw_fc,
        block_wp ? prev_hk_waypoint_down_ : raw_wp,
        block_hl ? prev_hk_heal_down_ : raw_hl,
        block_fp ? prev_hk_firstperson_down_ : raw_fp);
}

void Trainer::set_menu_input_state(bool menu_open, bool search_active) noexcept {
    menu_open_.store(menu_open, std::memory_order_release);
    menu_search_active_.store(search_active, std::memory_order_release);
}

bool Trainer::is_menu_search_active() const noexcept {
    return menu_search_active_.load(std::memory_order_acquire);
}

bool Trainer::is_freecam_active() const noexcept {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return camera_.freecam;
}

bool Trainer::is_first_person_active() const noexcept {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return camera_.first_person;
}

std::vector<uint32_t> Trainer::saved_weapon_loadout_snapshot() const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return saved_weapon_loadout_;
}

void Trainer::record_recent_vehicle_spawn(std::string_view model, std::string_view display_name) {
    std::lock_guard<std::mutex> lk(state_mutex_);
    favorites_.record_recent_spawn(model, display_name);
    if (!model.empty()) {
        last_spawned_model_ = std::string(model);
    }
}

std::vector<RecentVehicleEntry> Trainer::recent_vehicle_spawns() const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return favorites_.recent_spawns();
}

void Trainer::shutdown_restore() {
    shutting_down_.store(true, std::memory_order_release);
    clear_crash_guard();
    {
        std::lock_guard<std::mutex> qlk(queue_mutex_);
        action_queue_.clear();
    }
    pending_weapon_kit_queue_.clear();
    pending_kit_name_.clear();
    pending_kit_granted_ = 0;

    auto& ext = runtime_ext(this);

    if (!inv_.ready()) {
        ext.clear_all();
        pending_spawn_ = {};
        pending_weapon_ = {};
        pending_tp_ = {};
        nitrous_ = {};
        noclip_target_ = {};
        noclip_pos_ = {};
        noclip_last_set_pos_ = {};
        noclip_has_pos_ = false;
        noclip_force_release_ = false;
        noclip_release_ticks_ = 0;
        noclip_lock_has_tid_ = false;
        noclip_lock_thread_id_ = 0;
        noclip_locked_ent_ = {};
        noclip_locked_is_ped_ = false;
        noclip_unlock_elapsed_sec_ = 0.0;
        noclip_land_ent_ = {};
        noclip_land_ped_ = {};
        noclip_land_grace_sec_ = 0.0;
        freecam_handle_ = -1;
        prev_freecam_ = false;
        freecam_has_state_ = false;
        freecam_frozen_ent_ = {};
        freecam_lock_has_tid_ = false;
        freecam_lock_tid_ = 0;
        stop_first_person_unconditionally(true);
        keep_area_clear_timer_ = 0.0;
        carry_rt_ = {};
        bookmark_blips_.clear();
        spawned_vehicle_blips_.clear();
        pending_bg_spawn_ = {};
        pending_obj_spawn_ = {};
        pending_ped_morph_ = {};
        pending_wardrobe_op_ = {};
        pending_outfit_strip_ = {};
        pending_cannon_veh_ = {};
        original_protagonist_ped_ = {};
        original_protagonist_model_hash_ = 0u;
        original_protagonist_perschar_hash_ = 0u;
        original_protagonist_hidden_ = false;
        morphed_temp_peds_.clear();
        orig_weather_.reset();
        orig_ms_per_game_minute_.reset();
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            self_.noclip = false;
            self_.invisible = false;
            self_.low_gravity = false;
            self_.god_mode = false;
            camera_.freecam = false;
            camera_.first_person = false;
            pop_.keep_area_clear = false;
            world_.show_bookmark_blips = false;
            world_.time_scale = 1.0f;
            world_.pausemap_zone_override = false;
            vehicle_.tag_spawned_vehicles_blip = false;
            vehicle_.vehicle_invisible = false;
            vehicle_.no_gravity = false;
            vehicle_.god_mode = false;
            carry_.active = false;
            carry_.is_vehicle = false;
            misc_.game_paused = false;
            fx_.night_vision = false;
            fx_.thermal_vision = false;
            fx_.suspend_postfx = false;
            fx_.postfx_active.fill(false);
        }
        return;
    }

    if (menu_control_suppressed_) {
        inv_.call<void>(natives::hash::SET_PLAYER_CONTROL,
                        static_cast<int32_t>(0), true, static_cast<int32_t>(0));
        menu_control_suppressed_ = false;
    }

    if (pending_spawn_.phase != SpawnPhase::Idle && pending_spawn_.model_hash != 0u) {
        inv_.call<void>(natives::hash::SET_MODEL_AS_NO_LONGER_NEEDED, pending_spawn_.model_hash);
        pending_spawn_ = {};
    }
    pending_weapon_ = {};
    if (pending_tp_.active) {
        if (pending_tp_.load_scene_started || inv_.call<bool>(natives::hash::IS_LOAD_SCENE_ACTIVE)) {
            inv_.call<void>(natives::hash::LOAD_SCENE_STOP);
        }
        inv_.call<void>(natives::hash::CLEAR_FOCUS);
        if (pending_tp_.froze_entity && pending_tp_.target_entity.valid() &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, pending_tp_.target_entity)) {
            if (handles_equal(pending_tp_.target_entity, pending_tp_.owner_ped)) {
                const int32_t cur_tid = inv_.call<int32_t>(natives::hash::GET_ID_OF_THIS_THREAD);
                (void)scarlett::clear_ped_script_lock(
                    pending_tp_.target_entity, scarlett::PedLockKind::Freeze, false, 0, cur_tid, true);
            }
            inv_.call<void>(natives::hash::FREEZE_ENTITY_POSITION, pending_tp_.target_entity, false);
        }
        pending_tp_ = {};
    }

    if (nitrous_.vehicle.valid() && (nitrous_.installing || nitrous_.active) &&
        inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, nitrous_.vehicle) &&
        nitrous_.original_part != scarlett::kNitrousPartHash) {
        inv_.call<void>(natives::hash::SET_VEHICLE_MOD_REMOVE, nitrous_.vehicle, scarlett::kNitrousPartHash);
        if (nitrous_.original_part != 0u) {
            inv_.call<void>(natives::hash::SET_VEHICLE_MOD_ADD, nitrous_.vehicle, nitrous_.original_part, false);
        }
    }
    nitrous_ = {};

    const auto ped = get_player_ped();
    const auto veh = ped.valid() ? get_player_vehicle(ped) : vise::NativeHandle{};
    const auto target = veh.valid() ? veh : ped;

    // Release any telekinetically carried entity cleanly before restoring player/camera/physics states.
    release_carried_entity(ped, /*throw_forward=*/false, /*is_shutdown=*/true);

    // Snapshot any existing temporary landing-grace entities BEFORE stop_noclip_unconditionally() overwrites them.
    const vise::NativeHandle prev_land_ent = noclip_land_ent_;
    const vise::NativeHandle prev_land_ped = noclip_land_ped_;
    const bool noclip_was_active = prev_noclip_ || noclip_target_.valid() || ext.noclip_entity.valid();
    const bool had_noclip_invincibility = noclip_was_active || noclip_land_grace_sec_ > 0.0 ||
                                          prev_land_ent.valid() || prev_land_ped.valid();
    if (noclip_was_active) {
        stop_noclip_unconditionally(target, ped);
    }
    if (had_noclip_invincibility) {
        std::array<vise::NativeHandle, 4> inv_ents = {
            prev_land_ent, prev_land_ped, noclip_land_ent_, noclip_land_ped_
        };
        for (std::size_t i = 0u; i < inv_ents.size(); ++i) {
            if (!inv_ents[i].valid()) {
                continue;
            }
            bool dup = false;
            for (std::size_t j = 0u; j < i; ++j) {
                if (handles_equal(inv_ents[j], inv_ents[i])) {
                    dup = true;
                    break;
                }
            }
            if (!dup && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, inv_ents[i])) {
                inv_.call<void>(natives::hash::SET_ENTITY_INVINCIBLE, inv_ents[i], false);
            }
        }
    }
    noclip_land_ent_ = {};
    noclip_land_ped_ = {};
    noclip_land_grace_sec_ = 0.0;
    noclip_release_ticks_ = 0;
    prev_noclip_ = false;

    if (prev_freecam_ || freecam_handle_ >= 0 || freecam_frozen_ent_.valid()) {
        stop_freecam_unconditionally(ped);
    }
    stop_first_person_unconditionally(true);
    clear_all_bookmark_blips();
    clear_all_spawned_vehicle_blips();
    keep_area_clear_timer_ = 0.0;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        self_.noclip = false;
        camera_.freecam = false;
        camera_.first_person = false;
        pop_.keep_area_clear = false;
        world_.show_bookmark_blips = false;
        vehicle_.tag_spawned_vehicles_blip = false;
    }
    inv_.call<void>(natives::hash::SET_GAMEPLAY_CAM_SHAKE_AMPLITUDE, 1.0f);

    if (ext.invisible_ped.valid())  restore_ped_visibility_state(inv_, ext.invisible_ped);
    if (ext.invisible_veh.valid())  restore_veh_visibility_state(inv_, ext.invisible_veh);
    if (ext.no_gravity_ped.valid()) restore_ped_gravity_state(inv_, ext.no_gravity_ped);
    if (ext.no_gravity_veh.valid()) restore_veh_gravity_state(inv_, ext.no_gravity_veh);
    if (ext.god_mode_veh.valid() && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.god_mode_veh)) {
        apply_vehicle_godmode_flags(inv_, ext.god_mode_veh, false);
    }
    if (ext.inf_fuel_veh.valid() && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.inf_fuel_veh)) {
        inv_.call<void>(natives::hash::SET_MIN_PETROL_LEVEL_FRACTION, ext.inf_fuel_veh, 0.0f);
    }
    if (ext.top_speed_veh.valid() && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.top_speed_veh)) {
        apply_vehicle_top_speed_mult(inv_, ext.top_speed_veh, 1.0f);
    }
    if (ext.god_mode_ped.valid() && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.god_mode_ped)) {
        inv_.call<void>(natives::hash::SET_ENTITY_INVINCIBLE, ext.god_mode_ped, false);
    }
    for (const auto& bg : bodyguards_) {
        if (bg.handle.valid() && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, bg.handle)) {
            inv_.call<void>(natives::hash::SET_ENTITY_INVINCIBLE, bg.handle, false);
        }
    }
    bodyguards_.clear();
    bodyguard_count_cached_.store(0u, std::memory_order_release);

    // Clean up all spawned objects, cannon vehicles, pending model requests, and outfit collections.
    for (const auto& obj : spawned_objects_) {
        if (obj.handle.valid() && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, obj.handle)) {
            if (obj.attached_to_player) {
                inv_.call<void>(natives::hash::DETACH_ENTITY, obj.handle, true, true);
            }
            inv_.call<void>(natives::hash::SET_ENTITY_AS_MISSION_ENTITY, obj.handle, true, true);
            natives::delete_object_safe(inv_, obj.handle);
            if (inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, obj.handle)) {
                inv_.call<void>(natives::hash::DELETE_ENTITY_DEFERRED, obj.handle);
            }
        }
    }
    spawned_objects_.clear();
    sync_spawned_objects_cache();

    for (const auto& cveh : cannon_vehicles_) {
        if (cveh.valid() && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, cveh)) {
            inv_.call<void>(natives::hash::SET_ENTITY_AS_MISSION_ENTITY, cveh, true, true);
            inv_.call<void>(natives::hash::DELETE_ENTITY_DEFERRED, cveh);
        }
    }
    cannon_vehicles_.clear();
    if (original_protagonist_ped_.valid()) {
        (void)restore_original_protagonist_internal(true);
    }
    const auto restored_ped = get_player_ped();
    for (const auto& tmp_ped : morphed_temp_peds_) {
        if (tmp_ped.valid() &&
            (!restored_ped.valid() || !handles_equal(tmp_ped, restored_ped)) &&
            (!original_protagonist_ped_.valid() || !handles_equal(tmp_ped, original_protagonist_ped_))) {
            delete_replaced_morph_ped(inv_, tmp_ped);
        }
    }
    morphed_temp_peds_.clear();
    original_protagonist_ped_ = {};
    original_protagonist_model_hash_ = 0u;
    original_protagonist_perschar_hash_ = 0u;
    original_protagonist_hidden_ = false;
    if ((pending_wardrobe_op_.phase == WardrobeOpPhase::WaitingPersCharDespawn ||
         pending_wardrobe_op_.phase == WardrobeOpPhase::WaitingPersCharRespawn) &&
        pending_wardrobe_op_.perschar.valid() &&
        inv_.call<bool>(natives::hash::PERSCHAR_IS_PERSISTENT_CHAR_VALID, pending_wardrobe_op_.perschar)) {
        vise::NativeHandle respawned = inv_.call<vise::NativeHandle>(
            natives::hash::PERSCHAR_FORCE_SPAWN, pending_wardrobe_op_.perschar);
        if (!respawned.valid()) {
            respawned = inv_.call<vise::NativeHandle>(
                natives::hash::GET_PERSCHAR_PED_INDEX, pending_wardrobe_op_.perschar);
        }
        if (respawned.valid() &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, respawned) &&
            !handles_equal(get_player_ped(), respawned)) {
            (void)inv_.call<bool>(
                natives::hash::CHANGE_PLAYER_TO_PED,
                static_cast<int32_t>(0),
                respawned,
                true,
                false,
                false);
        }
    }
    pending_wardrobe_op_ = {};
    release_pending_outfit_strip();

    if (pending_obj_spawn_.phase != ObjectSpawnPhase::Idle && pending_obj_spawn_.model_hash != 0u) {
        inv_.call<void>(natives::hash::SET_MODEL_AS_NO_LONGER_NEEDED, pending_obj_spawn_.model_hash);
    }
    pending_obj_spawn_ = {};

    if (pending_ped_morph_.phase != PedMorphPhase::Idle && pending_ped_morph_.model_hash != 0u) {
        inv_.call<void>(natives::hash::SET_MODEL_AS_NO_LONGER_NEEDED, pending_ped_morph_.model_hash);
    }
    pending_ped_morph_ = {};

    if (pending_bg_spawn_.phase != BodyguardSpawnPhase::Idle && pending_bg_spawn_.model_hash != 0u) {
        inv_.call<void>(natives::hash::SET_MODEL_AS_NO_LONGER_NEEDED, pending_bg_spawn_.model_hash);
    }
    pending_bg_spawn_ = {};

    if (pending_cannon_veh_.phase != CannonVehiclePhase::Idle && pending_cannon_veh_.model_hash != 0u &&
        pending_cannon_veh_.model_hash != cannon_preloaded_model_) {
        inv_.call<void>(natives::hash::SET_MODEL_AS_NO_LONGER_NEEDED, pending_cannon_veh_.model_hash);
    }
    if (cannon_preloaded_model_ != 0u) {
        inv_.call<void>(natives::hash::SET_MODEL_AS_NO_LONGER_NEEDED, cannon_preloaded_model_);
        cannon_preloaded_model_ = 0u;
    }
    pending_cannon_veh_ = {};
    queued_cannon_shot_ = {};
    cannon_impulses_.clear();

    if (natives::is_valid_outfit_collection(saved_outfit_collection_)) {
        inv_.call<void>(natives::hash::RELEASE_OUTFIT_COLLECTION, saved_outfit_collection_);
        saved_outfit_collection_ = kInvalidOutfitCollection;
        std::lock_guard<std::mutex> lk(state_mutex_);
        wardrobe_state_.has_saved_snapshot = false;
    }
    if (facial_mood_applied_) {
        if (restored_ped.valid()) {
            inv_.call<void>(natives::hash::CLEAR_PLAYER_FACIAL_MOOD, restored_ped);
        } else if (ped.valid() && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ped)) {
            inv_.call<void>(natives::hash::CLEAR_PLAYER_FACIAL_MOOD, ped);
        }
        facial_mood_applied_ = false;
    }

    inv_.call<void>(natives::hash::MAP_SET_PAUSEMAP_ZONE_OVERRIDE, false);
    if (ext.crimes_no_stars_ped.valid() && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.crimes_no_stars_ped)) {
        inv_.call<void>(natives::hash::SET_WANTED_ACTION_IGNORED_FOR_PED, ext.crimes_no_stars_ped, false);
    }
    auto clear_story_ignore_flags = [this](vise::NativeHandle p, bool include_everyone) {
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, p, static_cast<int32_t>(7), false);
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, p, static_cast<int32_t>(96), false);
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, p, static_cast<int32_t>(97), false);
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, p, static_cast<int32_t>(113), false);
        if (include_everyone) {
            inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, p, static_cast<int32_t>(57), false);
            inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, p, static_cast<int32_t>(193), false);
        }
    };
    auto clear_seatbelt_flags = [this](vise::NativeHandle p) {
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, p,
                        natives::ped_config_flag::DISABLE_EXIT_THROUGH_WINDSCREEN, false);
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, p, static_cast<int32_t>(3), false);
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, p, static_cast<int32_t>(21), true);
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, p, static_cast<int32_t>(37), true);
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, p, static_cast<int32_t>(90), false);
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, p, static_cast<int32_t>(125), false);
        inv_.call<void>(natives::hash::SET_PED_CAN_BE_KNOCKED_OFF_VEHICLE, p, static_cast<int32_t>(0));
    };

    if (ext.police_ignore_ped.valid() && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.police_ignore_ped)) {
        inv_.call<void>(natives::hash::SET_POLICE_IGNORE_PLAYER, ext.police_ignore_ped, false);
        clear_story_ignore_flags(ext.police_ignore_ped, false);
    }
    if (ext.everyone_ignore_ped.valid() && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.everyone_ignore_ped)) {
        inv_.call<void>(natives::hash::SET_EVERYONE_IGNORE_PLAYER, ext.everyone_ignore_ped, false);
        clear_story_ignore_flags(ext.everyone_ignore_ped, true);
    }
    if (ext.proofs_ped.valid() && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.proofs_ped)) {
        inv_.call<void>(natives::hash::SET_ENTITY_PROOFS, ext.proofs_ped, static_cast<uint32_t>(0u), false);
    }
    if (ext.no_critical_hits_ped.valid() && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.no_critical_hits_ped)) {
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, ext.no_critical_hits_ped,
                        natives::ped_config_flag::NO_CRITICAL_HITS, false);
    }
    if (ext.no_ragdoll_ped.valid() && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.no_ragdoll_ped)) {
        inv_.call<void>(natives::hash::SET_PED_CAN_RAGDOLL, ext.no_ragdoll_ped, true);
        inv_.call<void>(natives::hash::SET_PED_CAN_RAGDOLL_FROM_PLAYER_IMPACT, ext.no_ragdoll_ped, true);
    }
    if (ext.inf_stamina_ped.valid() && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.inf_stamina_ped)) {
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, ext.inf_stamina_ped,
                        natives::ped_config_flag::INFINITE_STAMINA, false);
        inv_.call<void>(natives::hash::SET_STAMINA_DEPLETION_MULT, ext.inf_stamina_ped, 1.0f);
        inv_.call<void>(natives::hash::SET_STAMINA_RECHARGE_MULT, ext.inf_stamina_ped, 1.0f);
    }
    if (ext.never_drown_ped.valid() && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.never_drown_ped)) {
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, ext.never_drown_ped,
                        natives::ped_config_flag::DROWNS_IN_WATER, true);
    }
    if (ext.inf_ammo_ped.valid() && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.inf_ammo_ped)) {
        inv_.call<void>(natives::hash::SET_PED_INFINITE_AMMO_ALL, ext.inf_ammo_ped, false);
    }
    if (ext.no_reload_ped.valid() && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.no_reload_ped)) {
        inv_.call<void>(natives::hash::SET_PED_INFINITE_AMMO_CLIP, ext.no_reload_ped, false);
    }
    if (ext.damage_mod_ped.valid() && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.damage_mod_ped)) {
        apply_outgoing_damage_modifier(inv_, ext.damage_mod_ped, 1.0f);
    }
    if (ext.longarm_limit_inv_id != -1 && ext.longarm_limit_inv_id != 0) {
        (void)inv_.call<bool>(natives::hash::SET_LONGARM_CARRY_LIMIT,
                              ext.longarm_limit_inv_id,
                              static_cast<uint32_t>(kMinLongarmCarryLimit));
        (void)inv_.call<bool>(natives::hash::RESET_LONGARM_CARRY_LIMIT, ext.longarm_limit_inv_id);
    }
    if (ext.fast_run_scripted) {
        inv_.call<void>(natives::hash::RESET_SCRIPTED_PLAYER_MOVE_SPEED_MULTIPLIER);
        ext.fast_run_scripted = false;
    }
    if (ext.fast_run_ped.valid() && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.fast_run_ped)) {
        (void)scarlett::set_ped_move_rate_unclamped(ext.fast_run_ped, 1.0f, false);
        inv_.call<void>(natives::hash::CLEAR_PED_MOVE_RATE_OVERRIDE, ext.fast_run_ped);
    }
    if (ext.burnout_veh.valid() && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.burnout_veh)) {
        inv_.call<void>(natives::hash::SET_VEHICLE_BURNOUT, ext.burnout_veh, false);
    }
    if (ext.hazards_veh.valid() && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.hazards_veh)) {
        inv_.call<void>(natives::hash::SET_VEHICLE_ALL_LIGHTS_ON, ext.hazards_veh, false);
    }
    if (ext.light_override_veh.valid() && ext.light_override_mask != 0u &&
        inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.light_override_veh)) {
        for (size_t i = 0u; i < scarlett::kVerifiedLightGroups.size(); ++i) {
            if ((ext.light_override_mask & (1u << static_cast<uint32_t>(i))) != 0u) {
                const uint32_t ghash = scarlett::kVerifiedLightGroups[i].hash;
                inv_.call<void>(natives::hash::SET_LIGHTS_STATE, ext.light_override_veh, ghash, false,
                                static_cast<int32_t>(0), static_cast<int32_t>(0));
                inv_.call<void>(natives::hash::SET_LIGHTS_TO_CONTROL_INPUT_STATE, ext.light_override_veh, ghash, false,
                                static_cast<int32_t>(0), static_cast<int32_t>(0));
            }
        }
    }
    if (ext.seatbelt_ped.valid() && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.seatbelt_ped)) {
        clear_seatbelt_flags(ext.seatbelt_ped);
    }
    if (ext.prevent_auto_shuffle_ped.valid() && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, ext.prevent_auto_shuffle_ped)) {
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, ext.prevent_auto_shuffle_ped,
                        natives::ped_config_flag::PREVENT_AUTO_SHUFFLE_TO_DRIVERS_SEAT, false);
    }

    auto restore_ped_runtime_state = [&](vise::NativeHandle p) {
        if (!p.valid() || !inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, p)) {
            return;
        }
        restore_ped_visibility_state(inv_, p);
        restore_ped_gravity_state(inv_, p);
        inv_.call<void>(natives::hash::SET_ENTITY_INVINCIBLE, p, false);
        inv_.call<void>(natives::hash::SET_ENTITY_PROOFS, p, static_cast<uint32_t>(0u), false);
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, p,
                        natives::ped_config_flag::NO_CRITICAL_HITS, false);
        inv_.call<void>(natives::hash::SET_PED_CAN_RAGDOLL, p, true);
        inv_.call<void>(natives::hash::SET_PED_CAN_RAGDOLL_FROM_PLAYER_IMPACT, p, true);
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, p,
                        natives::ped_config_flag::INFINITE_STAMINA, false);
        inv_.call<void>(natives::hash::SET_STAMINA_DEPLETION_MULT, p, 1.0f);
        inv_.call<void>(natives::hash::SET_STAMINA_RECHARGE_MULT, p, 1.0f);
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, p,
                        natives::ped_config_flag::DROWNS_IN_WATER, true);
        (void)scarlett::set_ped_move_rate_unclamped(p, 1.0f, false);
        inv_.call<void>(natives::hash::CLEAR_PED_MOVE_RATE_OVERRIDE, p);
        if (ext.fast_run_scripted) {
            inv_.call<void>(natives::hash::RESET_SCRIPTED_PLAYER_MOVE_SPEED_MULTIPLIER);
            ext.fast_run_scripted = false;
        }
        inv_.call<void>(natives::hash::SET_WANTED_ACTION_IGNORED_FOR_PED, p, false);
        inv_.call<void>(natives::hash::SET_POLICE_IGNORE_PLAYER, p, false);
        inv_.call<void>(natives::hash::SET_EVERYONE_IGNORE_PLAYER, p, false);
        clear_story_ignore_flags(p, true);
        inv_.call<void>(natives::hash::SET_PED_INFINITE_AMMO_ALL, p, false);
        inv_.call<void>(natives::hash::SET_PED_INFINITE_AMMO_CLIP, p, false);
        apply_outgoing_damage_modifier(inv_, p, 1.0f);
        clear_seatbelt_flags(p);
        inv_.call<void>(natives::hash::SET_PED_CONFIG_FLAG, p,
                        natives::ped_config_flag::PREVENT_AUTO_SHUFFLE_TO_DRIVERS_SEAT, false);

        if (longarm_limit_modified_) {
            const int32_t cur_inv = inv_.call<int32_t>(natives::hash::INVENTORY_GET_INVENTORY_ID_FROM_PED, p);
            if (cur_inv != -1 && cur_inv != 0 && cur_inv != ext.longarm_limit_inv_id) {
                (void)inv_.call<bool>(natives::hash::SET_LONGARM_CARRY_LIMIT,
                                      cur_inv,
                                      static_cast<uint32_t>(kMinLongarmCarryLimit));
                (void)inv_.call<bool>(natives::hash::RESET_LONGARM_CARRY_LIMIT, cur_inv);
            }
        }
    };

    const vise::NativeHandle active_ped = restored_ped.valid() ? restored_ped : ped;
    if (active_ped.valid()) {
        restore_ped_runtime_state(active_ped);
    }
    if (ped.valid() && !handles_equal(ped, active_ped)) {
        restore_ped_runtime_state(ped);
    }

    const vise::NativeHandle active_veh = active_ped.valid() ? get_player_vehicle(active_ped) : veh;
    auto restore_veh_runtime_state = [&](vise::NativeHandle v) {
        if (!v.valid() || !inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, v)) {
            return;
        }
        inv_.call<void>(natives::hash::FREEZE_ENTITY_POSITION, v, false);
        restore_veh_visibility_state(inv_, v);
        restore_veh_gravity_state(inv_, v);
        apply_vehicle_godmode_flags(inv_, v, false);
        inv_.call<void>(natives::hash::SET_MIN_PETROL_LEVEL_FRACTION, v, 0.0f);
        inv_.call<void>(natives::hash::SET_VEHICLE_BURNOUT, v, false);
        if (!handles_equal(v, ext.top_speed_veh)) {
            apply_vehicle_top_speed_mult(inv_, v, 1.0f);
        }
        bool restore_hazards = false;
        std::array<bool, scarlett::kVerifiedLightGroups.size()> restore_lights{};
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            restore_hazards = vehicle_.hazards;
            restore_lights = vehicle_.light_group_overrides;
        }
        if (restore_hazards && !handles_equal(v, ext.hazards_veh)) {
            inv_.call<void>(natives::hash::SET_VEHICLE_ALL_LIGHTS_ON, v, false);
        }
        if (!handles_equal(v, ext.light_override_veh)) {
            for (size_t i = 0u; i < scarlett::kVerifiedLightGroups.size(); ++i) {
                if (restore_lights[i]) {
                    const uint32_t ghash = scarlett::kVerifiedLightGroups[i].hash;
                    inv_.call<void>(natives::hash::SET_LIGHTS_STATE, v, ghash, false,
                                    static_cast<int32_t>(0), static_cast<int32_t>(0));
                    inv_.call<void>(natives::hash::SET_LIGHTS_TO_CONTROL_INPUT_STATE, v, ghash, false,
                                    static_cast<int32_t>(0), static_cast<int32_t>(0));
                }
            }
        }
    };
    if (active_veh.valid()) {
        restore_veh_runtime_state(active_veh);
    }
    if (veh.valid() && !handles_equal(veh, active_veh)) {
        restore_veh_runtime_state(veh);
    }

    const int32_t pid = inv_.call<int32_t>(natives::hash::PLAYER_ID);
    inv_.call<void>(natives::hash::SET_PLAYER_INVINCIBLE, pid, false);
    inv_.call<void>(natives::hash::SET_EXPLOSIVE_AMMO_CHEAT, pid, false);
    inv_.call<void>(natives::hash::SET_FORCE_PLAYER_CHEAT_FLAG, pid, false);
    inv_.call<void>(natives::hash::SET_MAX_WANTED_LEVEL, static_cast<int32_t>(kMaxWantedStars));

    if (orig_weather_.has_value()) {
        const bool orig_frozen = (orig_weather_->frozen != 0u);
        inv_.call<void>(natives::hash::SET_CURR_WEATHER_STATE,
                        orig_weather_->prev_hash, orig_weather_->next_hash,
                        orig_weather_->blend, orig_frozen);
        inv_.call<void>(natives::hash::SET_WEATHER_TYPE_FROZEN, orig_frozen);
        orig_weather_.reset();
    }
    inv_.call<void>(natives::hash::CLEAR_WETNESS_OVERRIDE);
    inv_.call<void>(natives::hash::SET_WIND_SPEED, -1.0f);
    if (orig_ms_per_game_minute_.has_value()) {
        inv_.call<void>(natives::hash::SET_MS_PER_GAME_MINUTE, *orig_ms_per_game_minute_);
        orig_ms_per_game_minute_.reset();
    }

    bool was_freeze_time = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        was_freeze_time = world_.freeze_time;
    }
    inv_.call<void>(natives::hash::SET_TIME_SCALE, 1.0f);
    if (was_freeze_time) {
        (void)scarlett::set_clock_paused_safe(inv_, false);
    }
    inv_.call<void>(natives::hash::SET_GAME_PAUSED, false);
    inv_.call<void>(natives::hash::SET_HUD_ENABLED, true);
    inv_.call<void>(natives::hash::SET_SHOW_MINIMAP_OVERRIDE, true);
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        self_.invisible = false;
        self_.low_gravity = false;
        self_.god_mode = false;
        self_.noclip = false;
        camera_.freecam = false;
        camera_.first_person = false;
        misc_.hide_hud = false;
        misc_.hide_minimap = false;
        misc_.game_paused = false;
        world_.wetness_override = 0.0f;
        world_.wind_speed = 0.0f;
        world_.freeze_time = false;
        world_.time_scale = 1.0f;
        world_.clock_speed_mult = 1.0f;
        world_.blackout = false;
        world_.pausemap_zone_override = false;
        world_.beaufort_scale = -1;
        world_.water_height_offset = 0.0f;
        world_.wave_height_scaler = 1.0f;
        carry_.active = false;
        carry_.is_vehicle = false;
        vehicle_.vehicle_invisible = false;
        vehicle_.no_gravity = false;
        vehicle_.god_mode = false;
        vehicle_.hazards = false;
        vehicle_.light_group_overrides.fill(false);
        fx_.night_vision = false;
        fx_.thermal_vision = false;
        fx_.suspend_postfx = false;
        fx_.postfx_active.fill(false);
        pop_ = PopulationState{};
    }
    inv_.call<void>(natives::hash::DISABLE_FAR_ARTIFICIAL_LIGHTS, false);
    inv_.call<void>(natives::hash::SET_NIGHTVISION, false);
    inv_.call<void>(natives::hash::SET_THERMAL_VISION_ACTIVE, false);
    inv_.call<void>(natives::hash::ANIMPOSTFX_SUSPEND_UPDATES, false);
    inv_.call<void>(natives::hash::ANIMPOSTFX_STOP_ALL);
    inv_.call<void>(natives::hash::CLEAR_TIMECYCLE_MODIFIER);
    inv_.call<void>(natives::hash::SET_TIMECYCLE_MODIFIER_STRENGTH, 1.0f);
    inv_.call<void>(natives::hash::SET_VEHICLE_DENSITY_MULTIPLIER_CAP, 1.0f);
    last_veh_density_cap_ = 1.0f;
    inv_.call<void>(natives::hash::ENABLE_AMBIENT_ROAD_POPULATION);
    inv_.call<void>(natives::hash::SET_RANDOM_BOATS, true);
    inv_.call<void>(natives::hash::SET_RANDOM_TRAINS, true);
    inv_.call<void>(natives::hash::SET_CREATE_RANDOM_COPS, true);
    inv_.call<void>(natives::hash::OVERRIDE_OCEAN_BEAUFORT_SCALE, static_cast<int32_t>(-1), false);
    inv_.call<void>(natives::hash::SET_GLOBAL_WATER_HEIGHT_OFFSET, 0.0f);
    inv_.call<void>(natives::hash::SET_CALMED_WAVE_HEIGHT_SCALER, 1.0f);
    inv_.call<void>(natives::hash::RESET_WATER_GRID_CENTRE);

    prev_invisible_ = false;
    prev_low_gravity_ = false;
    prev_god_mode_ = false;
    prev_no_critical_hits_ = false;
    prev_no_ragdoll_ = false;
    prev_inf_stamina_ = false;
    prev_never_drown_ = false;
    prev_inf_ammo_ = false;
    prev_no_reload_ = false;
    prev_explosive_ammo_ = false;
    prev_fire_ammo_ = false;
    prev_damage_mod_ = false;
    longarm_limit_modified_ = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        weapon_.longarm_carry_limit = kMinLongarmCarryLimit;
    }
    prev_never_wanted_ = false;
    prev_crimes_no_stars_ = false;
    prev_police_ignore_ = false;
    prev_everyone_ignore_ = false;
    prev_veh_god_ = false;
    prev_veh_no_grav_ = false;
    prev_veh_burnout_ = false;
    prev_veh_inf_fuel_ = false;
    prev_veh_invisible_ = false;
    veh_rainbow_timer_ = 0.0;
    veh_rainbow_index_ = 0u;
    cached_paint_catalog_.clear();
    prev_seatbelt_ = false;
    prev_prevent_auto_shuffle_ = false;
    last_proofs_mask_ = 0u;
    last_fast_run_mult_ = 1.0f;
    ext.clear_all();
}

// ---------------------------------------------------------------------------
// Settings, Tuning & Custom Teleport Bookmarks Persistence
// ---------------------------------------------------------------------------

std::filesystem::path Trainer::config_dir() {
    std::filesystem::path base;
    const wchar_t* local_app_data = _wgetenv(L"LOCALAPPDATA");
    if (local_app_data != nullptr && local_app_data[0] != L'\0') {
        base = std::filesystem::path(local_app_data) / L"VISE";
    } else {
        base = std::filesystem::temp_directory_path() / L"VISE";
    }
    return base;
}

std::filesystem::path Trainer::settings_path() {
    return resolve_default_settings_path();
}

std::filesystem::path Trainer::locations_path() {
    return config_dir() / std::filesystem::path(kSavedLocationsFileName);
}

std::filesystem::path Trainer::resolved_saved_locations_path() const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    if (!saved_locations_path_override_.empty()) {
        return saved_locations_path_override_;
    }
    return locations_path();
}

std::filesystem::path Trainer::favorites_path() {
    return config_dir() / L"favorites.json";
}

std::filesystem::path Trainer::resolved_favorites_path() const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    if (!favorites_path_override_.empty()) {
        return favorites_path_override_;
    }
    return favorites_path();
}

std::filesystem::path Trainer::crash_guard_path() {
    return config_dir() / L"config.applying";
}

void Trainer::clear_crash_guard() {
    if (!crash_guard_active_) {
        return;
    }
    crash_guard_active_ = false;
    std::error_code ec;
    std::filesystem::remove(crash_guard_path(), ec);
}

void Trainer::set_settings_file_path(std::filesystem::path path) {
    std::lock_guard<std::mutex> lk(state_mutex_);
    settings_store_.set_path(std::move(path));
}

std::filesystem::path Trainer::settings_file_path() const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return settings_store_.path();
}

MenuProfileData Trainer::capture_profile_locked() const {
    MenuProfileData prof{};
    prof.ui = sanitize_menu_settings(settings_);
    prof.prefs.set_speedometer_mode(vehicle_.speedometer_mode);
    prof.prefs.fast_run_mult = self_.fast_run_mult;
    prof.prefs.super_jump = self_.super_jump;
    prof.prefs.boost_speed = vehicle_.boost_speed;
    prof.prefs.longarm_carry_limit = weapon_.longarm_carry_limit;
    prof.prefs.noclip_speed = self_.noclip_speed;
    prof.prefs.freecam_speed = camera_.speed;
    prof.prefs.save_toggles = save_toggles_enabled_;
    if (save_toggles_enabled_) {
        prof.prefs.godmode = self_.god_mode;
        prof.prefs.never_wanted = wanted_.never_wanted;
        prof.prefs.infinite_ammo = weapon_.infinite_ammo;
        prof.prefs.vehicle_godmode = vehicle_.god_mode;
        prof.prefs.seatbelt = vehicle_.seatbelt;
    }
    prof.prefs.noclip_hotkey_vk = quick_hotkeys_.noclip_vk;
    prof.prefs.freecam_hotkey_vk = quick_hotkeys_.freecam_vk;
    prof.prefs.waypoint_tp_hotkey_vk = quick_hotkeys_.waypoint_tp_vk;
    prof.prefs.heal_hotkey_vk = quick_hotkeys_.heal_vk;
    prof.prefs.firstperson_hotkey_vk = quick_hotkeys_.firstperson_vk;
    prof.prefs = sanitize_trainer_prefs(prof.prefs);
    prof.bookmarks = settings_store_.bookmarks();
    return prof;
}

void Trainer::maybe_auto_save_profile() {
    bool should_save = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        should_save = auto_save_enabled_;
    }
    if (should_save) {
        (void)save_profile();
    }
}

void Trainer::maybe_auto_save_toggles() {
    bool should_save = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        should_save = auto_save_enabled_ && save_toggles_enabled_;
    }
    if (should_save) {
        (void)save_profile();
    }
}

MenuSettings Trainer::load_settings() {
    MenuSettingsStore loader;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        loader.set_path(settings_store_.path());
    }

    const bool loaded_ok = loader.load();
    const MenuProfileData profile = loader.data();
    const MenuSettings clean_ui = sanitize_menu_settings(profile.ui);
    const TrainerPreferences clean_prefs = sanitize_trainer_prefs(profile.prefs);

    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        settings_store_.set_data(profile);
        settings_ = clean_ui;
        vehicle_.speedometer_mode = clean_prefs.speedometer_mode();
        self_.fast_run_mult = clean_prefs.fast_run_mult;
        self_.super_jump = clean_prefs.super_jump;
        vehicle_.boost_speed = clean_prefs.boost_speed;
        weapon_.longarm_carry_limit = clean_prefs.longarm_carry_limit;
        self_.noclip_speed = clean_prefs.noclip_speed;
        camera_.speed = clean_prefs.freecam_speed;
        save_toggles_enabled_ = clean_prefs.save_toggles;
        if (clean_prefs.save_toggles) {
            self_.god_mode = clean_prefs.godmode;
            wanted_.never_wanted = clean_prefs.never_wanted;
            weapon_.infinite_ammo = clean_prefs.infinite_ammo;
            vehicle_.god_mode = clean_prefs.vehicle_godmode;
            vehicle_.seatbelt = clean_prefs.seatbelt;
        }
        quick_hotkeys_.noclip_vk = clean_prefs.noclip_hotkey_vk;
        quick_hotkeys_.freecam_vk = clean_prefs.freecam_hotkey_vk;
        quick_hotkeys_.waypoint_tp_vk = clean_prefs.waypoint_tp_hotkey_vk;
        quick_hotkeys_.heal_vk = clean_prefs.heal_hotkey_vk;
        quick_hotkeys_.firstperson_vk = clean_prefs.firstperson_hotkey_vk;
        auto_save_enabled_ = true;
    }

    if (loaded_ok) {
        log(VISE_LOG_INFO, "vise-menu: loaded profile settings & " +
            std::to_string(profile.bookmarks.size()) + " bookmark(s)");
    }

    std::function<void(const MenuSettings&)> sink;
    {
        std::lock_guard<std::mutex> lk(sink_mutex_);
        sink = settings_sink_;
    }
    if (sink) {
        sink(clean_ui);
    }
    return clean_ui;
}

bool Trainer::save_profile() {
    std::lock_guard<std::mutex> io_lk(io_mutex_);
    MenuSettingsStore copy;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        MenuProfileData prof = capture_profile_locked();
        settings_store_.set_data(std::move(prof));
        copy = settings_store_;
    }
    return copy.save();
}

bool Trainer::save_settings(const MenuSettings& settings) {
    set_menu_settings(settings);
    return save_profile();
}

void Trainer::reset_settings_to_defaults() {
    const MenuSettings defaults{};
    const TrainerPreferences default_prefs{};
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        settings_ = defaults;
        vehicle_.speedometer_mode = default_prefs.speedometer_mode();
        self_.fast_run_mult = default_prefs.fast_run_mult;
        self_.super_jump = default_prefs.super_jump;
        vehicle_.boost_speed = default_prefs.boost_speed;
        weapon_.longarm_carry_limit = default_prefs.longarm_carry_limit;
        self_.noclip_speed = default_prefs.noclip_speed;
        camera_.speed = default_prefs.freecam_speed;
        save_toggles_enabled_ = default_prefs.save_toggles;
        self_.god_mode = default_prefs.godmode;
        wanted_.never_wanted = default_prefs.never_wanted;
        weapon_.infinite_ammo = default_prefs.infinite_ammo;
        vehicle_.god_mode = default_prefs.vehicle_godmode;
        vehicle_.seatbelt = default_prefs.seatbelt;
        quick_hotkeys_.noclip_vk = default_prefs.noclip_hotkey_vk;
        quick_hotkeys_.freecam_vk = default_prefs.freecam_hotkey_vk;
        quick_hotkeys_.waypoint_tp_vk = default_prefs.waypoint_tp_hotkey_vk;
        quick_hotkeys_.heal_vk = default_prefs.heal_hotkey_vk;
        quick_hotkeys_.firstperson_vk = default_prefs.firstperson_hotkey_vk;
        settings_store_.reset_settings_to_defaults(true);
    }

    std::function<void(const MenuSettings&)> sink;
    {
        std::lock_guard<std::mutex> lk(sink_mutex_);
        sink = settings_sink_;
    }
    if (sink) {
        sink(defaults);
    }
    maybe_auto_save_profile();
}

void Trainer::set_menu_settings(const MenuSettings& settings) {
    const MenuSettings clean = sanitize_menu_settings(settings);
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        settings_ = clean;
    }
    std::function<void(const MenuSettings&)> sink;
    {
        std::lock_guard<std::mutex> lk(sink_mutex_);
        sink = settings_sink_;
    }
    if (sink) {
        sink(clean);
    }
}

MenuSettings Trainer::menu_settings() const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return settings_;
}

std::vector<CustomBookmark> Trainer::custom_bookmarks() const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return settings_store_.bookmarks();
}

void Trainer::set_saved_locations_file_path(std::filesystem::path path) {
    std::lock_guard<std::mutex> lk(state_mutex_);
    saved_locations_path_override_ = std::move(path);
}

bool Trainer::load_saved_locations() {
    const auto path = resolved_saved_locations_path();
    SavedLocationStore loaded{};
    if (!loaded.load_from_file(path)) {
        return false;
    }
    std::lock_guard<std::mutex> lk(state_mutex_);
    saved_locations_ = std::move(loaded);
    return true;
}

bool Trainer::save_saved_locations() const {
    std::lock_guard<std::mutex> io_lk(io_mutex_);
    std::filesystem::path path;
    SavedLocationStore copy;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        path = saved_locations_path_override_.empty() ? locations_path() : saved_locations_path_override_;
        copy = saved_locations_;
    }
    return copy.save_to_file(path);
}

std::vector<SavedLocation> Trainer::saved_locations() const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return saved_locations_.locations();
}

void Trainer::set_favorites_file_path(std::filesystem::path path) {
    std::lock_guard<std::mutex> lk(state_mutex_);
    favorites_path_override_ = std::move(path);
}

bool Trainer::load_favorites() {
    const auto path = resolved_favorites_path();
    VehicleFavoritesStore loaded{};
    if (!loaded.load_from_file(path)) {
        return false;
    }
    std::lock_guard<std::mutex> lk(state_mutex_);
    favorites_ = std::move(loaded);
    return true;
}

bool Trainer::save_favorites() const {
    std::lock_guard<std::mutex> io_lk(io_mutex_);
    std::filesystem::path path;
    VehicleFavoritesStore copy;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        path = favorites_path_override_.empty() ? favorites_path() : favorites_path_override_;
        copy = favorites_;
    }
    return copy.save_to_file(path);
}

std::filesystem::path Trainer::resolved_loadouts_path() const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    if (!loadouts_path_override_.empty()) {
        return loadouts_path_override_;
    }
    return config_dir() / std::filesystem::path(kLoadoutFileName);
}

void Trainer::set_loadouts_file_path(std::filesystem::path path) {
    std::lock_guard<std::mutex> lk(state_mutex_);
    loadouts_path_override_ = std::move(path);
}

bool Trainer::load_loadouts() {
    const auto path = resolved_loadouts_path();
    LoadoutPresetStore loaded{};
    if (!loaded.load_from_file(path)) {
        return false;
    }
    std::lock_guard<std::mutex> lk(state_mutex_);
    loadouts_ = std::move(loaded);
    return true;
}

bool Trainer::save_loadouts() const {
    std::lock_guard<std::mutex> io_lk(io_mutex_);
    std::filesystem::path path;
    LoadoutPresetStore copy;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        path = loadouts_path_override_.empty()
                   ? (config_dir() / std::filesystem::path(kLoadoutFileName))
                   : loadouts_path_override_;
        copy = loadouts_;
    }
    return copy.save_to_file(path);
}

std::vector<LoadoutPreset> Trainer::loadout_presets() const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return loadouts_.presets();
}

bool Trainer::has_pre_swap_spot() const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return has_pre_swap_spot_;
}

void Trainer::apply_loadout_preset(const LoadoutPreset& raw_preset) {
    const LoadoutPreset preset = sanitize_loadout_preset(raw_preset);
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        self_.god_mode = preset.god_mode;
        self_.super_jump = preset.super_jump;
        self_.fast_run_mult = preset.fast_run_mult;
        wanted_.never_wanted = preset.never_wanted;
        weapon_.infinite_ammo = preset.infinite_ammo;
        weapon_.no_reload = preset.no_reload;
        vehicle_.god_mode = preset.vehicle_god_mode;
        vehicle_.bulletproof_tyres = preset.bulletproof_tyres;
        vehicle_.infinite_nitrous = preset.infinite_nitrous;
        if (!preset.paint_preset_name.empty()) {
            vehicle_.last_paint_preset_name = preset.paint_preset_name;
        }
    }

    enqueue([this, preset]() {
        if (!inv_.ready()) {
            notify("Applied toggles for loadout '" + preset.name + "' (offline)");
            return;
        }
        const auto ped = get_player_ped();
        if (!ped.valid()) {
            notify("Player ped unavailable");
            return;
        }

        // 1. Equip saved primary weapon if owned, or acquire it safely.
        if (preset.primary_weapon_hash != 0u) {
            if (inv_.call<bool>(natives::hash::HAS_PED_GOT_WEAPON, ped, preset.primary_weapon_hash,
                                static_cast<int32_t>(0), false)) {
                inv_.call<void>(natives::hash::SET_CURRENT_PED_WEAPON, ped, preset.primary_weapon_hash,
                                true, static_cast<int32_t>(0), false, false, static_cast<int32_t>(0));
            } else {
                begin_weapon_acquire(ped, preset.primary_weapon_hash, preset.name + " weapon", 250u);
            }
        }

        // 2. Apply cosmetics (paints + plate) to current vehicle, or spawn saved model.
        const auto cur_veh = get_player_vehicle(ped);
        if (cur_veh.valid()) {
            if (preset.paint_primary_mod_hash != 0u) {
                inv_.call<void>(natives::hash::SET_VEHICLE_MOD_ADD, cur_veh,
                                preset.paint_primary_mod_hash, false);
            }
            if (preset.paint_secondary_mod_hash != 0u) {
                inv_.call<void>(natives::hash::SET_VEHICLE_MOD_ADD, cur_veh,
                                preset.paint_secondary_mod_hash, false);
            }
            if (!preset.plate_text.empty()) {
                std::string applied_plate;
                if (scarlett::set_vehicle_plate_text(cur_veh, preset.plate_text, &applied_plate)) {
                    std::lock_guard<std::mutex> hlk(hud_mutex_);
                    diag_.license_plate_text = applied_plate;
                }
            }
        } else if (!preset.vehicle_model.empty()) {
            VehiclePreset vp{};
            vp.name = preset.name;
            vp.model = preset.vehicle_model;
            vp.display_name = preset.vehicle_display_name;
            vp.god_mode = preset.vehicle_god_mode;
            vp.bulletproof_tyres = preset.bulletproof_tyres;
            vp.nitrous = preset.infinite_nitrous;
            begin_vehicle_spawn(preset.vehicle_model, preset.vehicle_display_name, vp);
        }

        // 3. Safe multi-tick ground-sweep teleport if preset includes saved coordinates.
        if (preset.has_position) {
            begin_ground_sweep_teleport(
                ped, preset.pos_x, preset.pos_y,
                "loadout '" + preset.name + "'",
                preset.pos_z, true, preset.heading_rad);
        }

        notify("Loaded preset: " + preset.name);
    });
}

// ---------------------------------------------------------------------------
// Hierarchical Menu Page Builders
// ---------------------------------------------------------------------------

MenuPage Trainer::build_page(const std::string& menu_id) {
    if (menu_id == "main")            return build_main_page();
    if (menu_id == "self")            return build_self_page();
    if (menu_id == "self_protagonist") return build_protagonist_page();
    if (menu_id == "self_bodyguards") return build_bodyguards_page();
    if (menu_id == "wanted")          return build_wanted_page();
    if (menu_id == "vehicle")         return build_vehicle_page();
    if (menu_id == "veh_mods")        return build_vehicle_mods_page();
    if (menu_id == "veh_extras")      return build_vehicle_extras_page();
    if (menu_id == "veh_spawner")     return build_vehicle_spawner_page();
    if (menu_id == "veh_favorites")   return build_vehicle_favorites_page();
    if (menu_id == "veh_recent")      return build_vehicle_recent_page();
    if (menu_id == "veh_search")      return build_vehicle_search_page();
    if (menu_id == "veh_presets")     return build_vehicle_presets_page();
    if (menu_id == "veh_spawn_opts")  return build_vehicle_spawn_opts_page();
    if (menu_id.rfind("veh_cat_", 0) == 0) return build_vehicle_category_page(menu_id);
    if (menu_id == "weapon")          return build_weapon_page();
    if (menu_id == "weap_loadouts")   return build_weapon_loadouts_page();
    if (menu_id == "weap_give")       return build_weapon_give_page();
    if (menu_id.rfind("weap_cat_", 0) == 0) return build_weapon_category_page(menu_id);
    if (menu_id == "teleport")        return build_teleport_page();
    if (menu_id == "tp_presets")      return build_teleport_presets_page();
    if (menu_id == "tp_saved_locations") return build_saved_locations_page();
    if (menu_id == "tp_saved" || menu_id == "tp_bookmarks") return build_saved_positions_page();
    if (menu_id == "tp_saved_delete") return build_saved_bookmarks_delete_page();
    if (menu_id == "camera")          return build_camera_page();
    if (menu_id == "camera_freecam")  return build_camera_freecam_page();
    if (menu_id == "world")           return build_world_page();
    if (menu_id == "world_carry")     return build_world_carry_page();
    if (menu_id == "world_zones")     return build_world_zones_page();
    if (menu_id == "world_audio")     return build_world_audio_page();
    if (menu_id == "world_weather")   return build_weather_page();
    if (menu_id == "world_water")     return build_water_page();
    if (menu_id == "world_fx")        return build_world_fx_page();
    if (menu_id == "world_pop")       return build_world_pop_page();
    if (menu_id == "world_time")      return build_time_page();
    if (menu_id == "luau_scripts")    return build_luau_scripts_page();
    if (menu_id == "luau_examples")   return build_luau_examples_page();
    if (menu_id == "extensions")      return build_extensions_page();
    if (menu_id.rfind("ext_", 0) == 0 && menu_id.size() > 4u) {
        return build_extension_submenu_page(menu_id.substr(4u));
    }
    if (menu_id == "misc")            return build_misc_page();
    if (menu_id == "misc_diagnostics") return build_live_diagnostics_page();
    if (menu_id == "loadouts")        return build_loadouts_page();
    if (menu_id == "loadouts_delete") return build_loadouts_delete_page();
    if (menu_id == "settings")        return build_settings_page();
    if (menu_id == "obj_spawner")     return build_object_spawner_page();
    if (menu_id == "obj_verified")    return build_object_verified_page();
    if (menu_id == "obj_live")        return build_object_live_page();
    if (menu_id == "obj_manage")      return build_object_manage_page();
    {
        std::size_t obj_idx = 0u;
        if (parse_menu_suffix_index(menu_id, "obj_inspect_", obj_idx)) {
            return build_object_inspector_page(obj_idx);
        }
    }
    if (menu_id == "wardrobe_models")     return build_wardrobe_models_hub_page();
    if (menu_id == "model_changer")       return build_model_changer_page();
    if (menu_id == "model_quick_picks")   return build_model_quick_picks_page();
    if (menu_id == "model_all")           return build_model_all_page();
    {
        std::size_t ped_cat_idx = 0u;
        if (parse_menu_suffix_index(menu_id, "model_cat_", ped_cat_idx)) {
            return build_model_category_page(ped_cat_idx);
        }
    }
    if (menu_id == "model_nearby")        return build_model_nearby_page();
    {
        std::size_t npc_idx = 0u;
        if (parse_menu_suffix_index(menu_id, "model_nearby_act_", npc_idx)) {
            return build_model_nearby_action_page(npc_idx);
        }
    }
    if (menu_id == "model_verified")      return build_model_verified_page();
    if (menu_id == "model_live")          return build_model_live_page();
    if (menu_id == "wardrobe_customizer") return build_wardrobe_customizer_page();
    if (menu_id == "wardrobe_clothing")   return build_wardrobe_clothing_categories_page();
    if (menu_id == "wardrobe_hair_body")  return build_wardrobe_hair_body_categories_page();
    if (menu_id == "wardrobe_all")        return build_wardrobe_all_page();
    {
        std::size_t ward_cat_idx = 0u;
        if (parse_menu_suffix_index(menu_id, "wardrobe_cat_", ward_cat_idx)) {
            return build_wardrobe_category_page(ward_cat_idx);
        }
    }
    if (menu_id == "wardrobe_catalog")    return build_wardrobe_catalog_page();
    if (menu_id == "wardrobe_strip")      return build_wardrobe_strip_page();
    return build_main_page();
}

MenuPage Trainer::build_main_page() {
    MenuPage p{};
    p.id = "main";
    p.subtitle = "MAIN MENU";
    p.rows.push_back(make_submenu("Self Menu",       "Invincibility, movement, invisibility, noclip, and wallet cash.", "self"));
    p.rows.push_back(make_submenu("Wardrobe & Model Changer",
                                  "Become ANY NPC/ped, copy outfits, equip live wardrobe presets/items, and adjust grooming.",
                                  "wardrobe_models"));
    p.rows.push_back(make_submenu("Wanted Level",    "Adjust or freeze wanted stars and crime response.",             "wanted"));
    p.rows.push_back(make_submenu("Vehicle Menu",    "Spawn vehicles, unlock, warp, repair, boost, nitrous, doors.",  "vehicle"));
    p.rows.push_back(make_submenu(
        "Object Spawner",
        "Human-scale world props, inspector (move/rotate/freeze/attach), and custom 0xHash spawning.",
        "obj_spawner"));
    p.rows.push_back(make_submenu("Weapon Menu",     "Acquire/equip individual weapons, infinite ammo, fun guns.",    "weapon"));
    p.rows.push_back(make_submenu("Teleport Menu",   "Waypoint warp (F6), verified landmarks, hops, saved spots.",    "teleport"));
    p.rows.push_back(make_submenu("Camera & Freecam","6-DoF freecam, live FOV, motion blur, and camera warp.",        "camera"));
    p.rows.push_back(make_submenu("World & Time",    "Loaded weather presets, water, visual FX, traffic, clock.",     "world"));
    {
        MenuRow luau_row = make_submenu(
            "Luau Scripts",
            "Live-enable, disable, hot-reload, and install .luau mods without alt-tabbing.",
            "luau_scripts");
        luau_row.on_activate = [this]() {
            (void)luau_snapshot(true);
        };
        p.rows.push_back(std::move(luau_row));
    }
    {
        auto& reg = extension_registry();
        const std::size_t ext_pages = reg.submenu_count();
        const std::size_t root_items = reg.snapshot_items("").size();
        MenuRow ext_row = make_submenu(
            "Extensions & Custom Menus",
            "Custom submenus, actions, and toggles registered by third-party C++ .asi plugins and .luau scripts.",
            "extensions");
        if (ext_pages > 0u) {
            ext_row.right_text = std::to_string(ext_pages) + (ext_pages == 1u ? " menu" : " menus");
        } else if (root_items > 0u) {
            ext_row.right_text = std::to_string(root_items) + (root_items == 1u ? " item" : " items");
        }
        ext_row.on_activate = [this]() {
            (void)extension_registry().sync_json_bridge(false);
        };
        p.rows.push_back(std::move(ext_row));
    }
    p.rows.push_back(make_submenu("Misc & Radio",    "Radio skip, HUD/minimap visibility, and pause controls.",       "misc"));
    p.rows.push_back(make_submenu("Loadout Presets", "Save, apply, and delete JSON-backed vehicle/player loadouts.",  "loadouts"));
    p.rows.push_back(make_submenu("Settings",        "Menu theme, layout position, toggle key, and persistence.",     "settings"));
    return p;
}

MenuPage Trainer::build_self_page() {
    SelfState st{};
    uint32_t cur_protag = 0u;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        st = self_;
        cur_protag = cached_protagonist_hash_;
    }

    MenuPage p{};
    p.id = "self";
    p.subtitle = "SELF MENU";

    p.rows.push_back(make_action(
        "Full Player Reset (Heal + Armor + Clear Wanted + Clean)",
        "One-click full recovery: restores max health, refills all 6 armor zones, clears wanted stars, and cleans blood/wetness.",
        [this]() {
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                wanted_.wanted_level = 0;
            }
            enqueue([this]() {
                const auto ped = get_player_ped();
                if (!ped.valid()) return;
                int32_t max_hp = inv_.call<int32_t>(natives::hash::GET_PED_MAX_HEALTH, ped);
                if (max_hp < 200) max_hp = 200;
                inv_.call<void>(natives::hash::SET_ENTITY_HEALTH, ped, max_hp, vise::NativeHandle{}, false, false);
                (void)refill_ped_armour_6zone(inv_, ped);
                inv_.call<void>(natives::hash::CLEAR_PLAYER_WANTED_LEVEL, ped);
                inv_.call<void>(natives::hash::CLEAR_PED_BLOOD_DAMAGE, ped);
                inv_.call<void>(natives::hash::CLEAR_PED_WETNESS, ped);
                notify("Full Player Reset complete (Healed, Armored, Wanted Cleared, Cleaned)");
            });
        },
        "RESET"));

    {
        MenuRow protag_row = make_submenu(
            "Protagonist (Jason <-> Lucia)",
            "Safe 1.0.2.1 Path A protagonist switcher (_CHANGE_PLAYER_TO_PED) and PersChar status.",
            "self_protagonist");
        const char* cur_name = scarlett::protagonist_name_from_hash(cur_protag);
        if (cur_name[0] != '\0') {
            protag_row.right_text = cur_name;
        }
        p.rows.push_back(std::move(protag_row));
    }

    {
        const std::size_t bg_count = bodyguard_count_cached_.load(std::memory_order_acquire);
        MenuRow bg_row = make_submenu(
            "Bodyguards & Companions",
            "Verified 1.0.2.1 16B CPedGroup bodyguards: recruit partner, spawn, teleport, heal, formation, dismiss.",
            "self_bodyguards");
        if (bg_count > 0u) {
            bg_row.right_text = std::to_string(bg_count) + " active";
        }
        p.rows.push_back(std::move(bg_row));
    }

    p.rows.push_back(make_toggle("God Mode", "Applies both player and entity invincibility.", st.god_mode,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); self_.god_mode = v; }
            maybe_auto_save_toggles();
            notify(v ? "God Mode ON" : "God Mode OFF");
        }));

    p.rows.push_back(make_toggle("Infinite Health", "Automatically restores health to maximum every tick.", st.infinite_health,
        [this](bool v) { std::lock_guard<std::mutex> lk(state_mutex_); self_.infinite_health = v; }));

    p.rows.push_back(make_toggle("Bulletproof", "Immunity to bullet damage via SET_ENTITY_PROOFS.", st.bulletproof,
        [this](bool v) { std::lock_guard<std::mutex> lk(state_mutex_); self_.bulletproof = v; }));

    p.rows.push_back(make_toggle("Fireproof", "Immunity to fire damage via SET_ENTITY_PROOFS.", st.fireproof,
        [this](bool v) { std::lock_guard<std::mutex> lk(state_mutex_); self_.fireproof = v; }));

    p.rows.push_back(make_toggle("Explosionproof", "Immunity to explosions via SET_ENTITY_PROOFS.", st.explosionproof,
        [this](bool v) { std::lock_guard<std::mutex> lk(state_mutex_); self_.explosionproof = v; }));

    p.rows.push_back(make_toggle("Meleeproof", "Immunity to melee attacks via SET_ENTITY_PROOFS.", st.meleeproof,
        [this](bool v) { std::lock_guard<std::mutex> lk(state_mutex_); self_.meleeproof = v; }));

    p.rows.push_back(make_toggle("No Critical Hits", "Immunity to headshots and critical hits (PCF_NoCriticalHits=209).", st.no_critical_hits,
        [this](bool v) { std::lock_guard<std::mutex> lk(state_mutex_); self_.no_critical_hits = v; }));

    p.rows.push_back(make_toggle("No Ragdoll", "Prevents ragdoll and player-impact knockdown (SET_PED_CAN_RAGDOLL + SET_PED_CAN_RAGDOLL_FROM_PLAYER_IMPACT).", st.no_ragdoll,
        [this](bool v) { std::lock_guard<std::mutex> lk(state_mutex_); self_.no_ragdoll = v; }));

    p.rows.push_back(make_toggle("Invisible", "Hides ped cleanly via Scarlett's visibility native.", st.invisible,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); self_.invisible = v; }
            notify(v ? "Invisibility ON" : "Invisibility OFF");
        }));

    p.rows.push_back(make_toggle("No Gravity", "Disables ped gravity; hold Space on foot to float upward.", st.low_gravity,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); self_.low_gravity = v; }
            notify(v ? "No Gravity ON" : "Gravity restored");
        }));

    p.rows.push_back(make_toggle("Super Jump", "Press Space on foot for a high upward jump impulse.", st.super_jump,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); self_.super_jump = v; }
            maybe_auto_save_profile();
        }));

    p.rows.push_back(make_float_slider("Fast Run Speed", "Overrides ped movement rate (1.0x to 3.0x).",
        st.fast_run_mult, 1.0f, 3.0f, 0.25f, "%.2fx",
        [this](float v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); self_.fast_run_mult = std::clamp(v, 1.0f, 3.0f); }
            maybe_auto_save_profile();
        }));

    p.rows.push_back(make_toggle("Infinite Stamina", "Keeps sprint and swim stamina permanently full (PCF_InfiniteStamina=540 + stamina multipliers).", st.infinite_stamina,
        [this](bool v) { std::lock_guard<std::mutex> lk(state_mutex_); self_.infinite_stamina = v; }));

    p.rows.push_back(make_toggle("Never Drown", "Disables underwater drowning via PCF_DrownsInWater=211 (false).", st.never_drown,
        [this](bool v) { std::lock_guard<std::mutex> lk(state_mutex_); self_.never_drown = v; }));

    p.rows.push_back(make_toggle("Infinite Breath", "Resets underwater drowning timer continuously.", st.infinite_breath,
        [this](bool v) { std::lock_guard<std::mutex> lk(state_mutex_); self_.infinite_breath = v; }));

    p.rows.push_back(make_toggle("Noclip", "Fly freely with WASD, Space/Ctrl, Shift turbo, Alt slow.", st.noclip,
        [this](bool v) { set_noclip_enabled(v); }));

    p.rows.push_back(make_float_slider("Noclip Speed", "Base flight speed in meters per second.",
        st.noclip_speed, 5.0f, 150.0f, 5.0f, "%.0f m/s",
        [this](float v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); self_.noclip_speed = std::clamp(v, 5.0f, 150.0f); }
            maybe_auto_save_profile();
        }));

    p.rows.push_back(make_section("RECOVERY & CURRENCY (WALLET / BANK / STASH)"));

    p.rows.push_back(make_action("Heal & Full Armor", "Restores max health (7-cell ABI) and all 6 body armor zones.",
        [this]() {
            enqueue([this]() {
                const auto ped = get_player_ped();
                if (!ped.valid()) return;
                int32_t max_hp = inv_.call<int32_t>(natives::hash::GET_PED_MAX_HEALTH, ped);
                if (max_hp < 200) max_hp = 200;
                inv_.call<void>(natives::hash::SET_ENTITY_HEALTH, ped, max_hp, vise::NativeHandle{}, false, false);
                (void)refill_ped_armour_6zone(inv_, ped);
                notify("Health & 6-Zone Armor refilled");
            });
        }));

    p.rows.push_back(make_action("Refill Armor (6-Zone)", "Restores all 6 body-part armor zones via _FORCE_SET_PED_ARMOUR_ON_BODY_PART.",
        [this]() {
            enqueue([this]() {
                const auto ped = get_player_ped();
                if (!ped.valid()) return;
                const float total = refill_ped_armour_6zone(inv_, ped);
                if (total > 0.0f) {
                    char buf[64]{};
                    std::snprintf(buf, sizeof(buf), "6-Zone Armor refilled (total %.0f)", static_cast<double>(total));
                    notify(buf);
                } else {
                    notify("6-Zone Armor refilled");
                }
            });
        }));

    p.rows.push_back(make_action("Clean Ped / Clear Blood & Wetness", "Removes visible blood and wetness.",
        [this]() {
            enqueue([this]() {
                const auto ped = get_player_ped();
                if (!ped.valid()) return;
                inv_.call<void>(natives::hash::CLEAR_PED_BLOOD_DAMAGE, ped);
                inv_.call<void>(natives::hash::CLEAR_PED_WETNESS, ped);
                notify("Ped cleaned");
            });
        }));

    const scarlett::CashBucket active_bucket = clamp_cash_bucket(st.cash_bucket);
    const std::string bucket_label = scarlett::cash_bucket_name(active_bucket);

    p.rows.push_back(make_choice("Cash Bucket",
        "Select verified 1.0.2.1 currency bucket: Wallet (0x96F2DE61), Bank (0x545AA73A), or Stash (0xA1768710).",
        {"Wallet", "Bank", "Stash"},
        static_cast<int>(active_bucket),
        [this](int idx) {
            const scarlett::CashBucket next = clamp_cash_bucket(idx);
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                self_.cash_bucket = static_cast<int>(next);
            }
            notify(std::string("Cash Bucket: ") + scarlett::cash_bucket_name(next));
        }));

    p.rows.push_back(make_action("Check All Cash Balances",
        "Reads Wallet (0x96F2DE61), Bank (0x545AA73A), and Stash (0xA1768710) CURRENCY_CASH balances.",
        [this]() {
            enqueue([this]() {
                const auto ped = get_player_ped();
                auto read_one = [&](scarlett::CashBucket b, int64_t& out) -> bool {
                    if (scarlett::read_cash_bucket(b, out)) {
                        return true;
                    }
                    return scarlett::read_cash_bucket_native(inv_, ped, b, out);
                };
                int64_t wallet = 0, bank = 0, stash = 0;
                const bool ok_w = read_one(scarlett::CashBucket::Wallet, wallet);
                const bool ok_b = read_one(scarlett::CashBucket::Bank, bank);
                const bool ok_s = read_one(scarlett::CashBucket::Stash, stash);
                if (!ok_w && !ok_b && !ok_s) {
                    notify("Currency inventory unavailable");
                    return;
                }
                std::string msg = "Wallet: " + (ok_w ? format_cash(wallet) : std::string("N/A")) +
                                  " | Bank: " + (ok_b ? format_cash(bank) : std::string("N/A")) +
                                  " | Stash: " + (ok_s ? format_cash(stash) : std::string("N/A"));
                notify(std::move(msg));
            });
        }));

    p.rows.push_back(make_action("Check Cash Balance",
        "Reads your current CURRENCY_CASH balance in the selected bucket (" + bucket_label + ").",
        [this]() {
            scarlett::CashBucket b = scarlett::CashBucket::Wallet;
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                b = clamp_cash_bucket(self_.cash_bucket);
            }
            enqueue([this, b]() {
                const auto ped = get_player_ped();
                int64_t bal = 0;
                if (scarlett::read_cash_bucket(b, bal) ||
                    scarlett::read_cash_bucket_native(inv_, ped, b, bal)) {
                    notify(std::string(scarlett::cash_bucket_name(b)) + " Cash: " + format_cash(bal));
                } else {
                    notify(std::string(scarlett::cash_bucket_name(b)) + " cash inventory unavailable");
                }
            });
        },
        bucket_label));

    auto add_cash_row = [&](const char* label, int64_t delta) {
        p.rows.push_back(make_action(label,
            "Adds cash directly to the selected currency bucket (" + bucket_label + ").",
            [this, delta]() {
                scarlett::CashBucket b = scarlett::CashBucket::Wallet;
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    b = clamp_cash_bucket(self_.cash_bucket);
                }
                enqueue([this, b, delta]() {
                    int64_t actual = 0;
                    if (scarlett::add_cash_bucket(b, delta, actual)) {
                        notify(std::string(scarlett::cash_bucket_name(b)) + " Cash: " + format_cash(actual));
                    } else {
                        notify(std::string("Failed to update ") + scarlett::cash_bucket_name(b) + " cash");
                    }
                });
            },
            bucket_label));
    };
    add_cash_row("Add Cash +$1,000",     1000LL);
    add_cash_row("Add Cash +$10,000",    10000LL);
    add_cash_row("Add Cash +$100,000",   100000LL);
    add_cash_row("Add Cash +$1,000,000", 1000000LL);

    p.rows.push_back(make_action("Set Cash to $10,000,000",
        "Sets selected currency bucket (" + bucket_label + ") balance directly to $10,000,000.",
        [this]() {
            scarlett::CashBucket b = scarlett::CashBucket::Wallet;
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                b = clamp_cash_bucket(self_.cash_bucket);
            }
            enqueue([this, b]() {
                int64_t actual = 0;
                if (scarlett::set_cash_bucket(b, 10000000LL, actual)) {
                    notify(std::string(scarlett::cash_bucket_name(b)) + " Cash: " + format_cash(actual));
                } else {
                    notify(std::string("Failed to set ") + scarlett::cash_bucket_name(b) + " cash");
                }
            });
        },
        bucket_label));

    p.rows.push_back(make_action("Unstick / Rescue Self", "Unfreezes ped/vehicle, restores collision and clears tasks.",
        [this]() {
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                self_.noclip = false;
                self_.low_gravity = false;
                vehicle_.no_gravity = false;
            }
            enqueue([this]() {
                auto& ext = runtime_ext(this);
                const auto ped = get_player_ped();
                const auto veh = ped.valid() ? get_player_vehicle(ped) : vise::NativeHandle{};
                const auto target = veh.valid() ? veh : ped;
                stop_noclip_unconditionally(target, ped);
                prev_noclip_ = false;
                if (ext.no_gravity_ped.valid()) { restore_ped_gravity_state(inv_, ext.no_gravity_ped); ext.no_gravity_ped = {}; }
                if (ext.no_gravity_veh.valid()) { restore_veh_gravity_state(inv_, ext.no_gravity_veh); ext.no_gravity_veh = {}; }
                prev_low_gravity_ = false;
                prev_veh_no_grav_ = false;
                if (ped.valid()) {
                    restore_ped_gravity_state(inv_, ped);
                    if (veh.valid()) restore_veh_gravity_state(inv_, veh);
                    inv_.call<void>(natives::hash::CLEAR_PED_TASKS_IMMEDIATELY, ped, false, true);
                }
                notify("Player unstuck & restored");
            });
        }));

    return p;
}

MenuPage Trainer::build_protagonist_page() {
    uint32_t cur_protag = 0u;
    bool has_pre_swap = false;
    vise::Vec3 pre_swap_pos{};
    float pre_swap_hdg = 0.0f;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        cur_protag = cached_protagonist_hash_;
        has_pre_swap = has_pre_swap_spot_;
        pre_swap_pos = last_pre_swap_pos_;
        pre_swap_hdg = last_pre_swap_hdg_;
    }

    const char* cur_name = scarlett::protagonist_name_from_hash(cur_protag);
    std::string active_label = (cur_name[0] != '\0') ? std::string(cur_name) : std::string("Unknown");

    MenuPage p{};
    p.id = "self_protagonist";
    p.subtitle = "PROTAGONIST (JASON <-> LUCIA)";

    p.rows.push_back(make_section("SAFE PATH A SWITCH (_CHANGE_PLAYER_TO_PED)"));

    p.rows.push_back(make_action(
        "Swap to Partner",
        "Safely swaps between Jason and Lucia via Path A when the partner ped is spawned and ready.",
        [this]() {
            enqueue([this]() { try_swap_protagonist_path_a(0u); });
        },
        "Now: " + active_label));

    p.rows.push_back(make_action(
        "Switch to Jason",
        "Switches to Jason (player_jason 0x072B3FF4) if his live PersChar ped is spawned and ready.",
        [this]() {
            enqueue([this]() { try_swap_protagonist_path_a(scarlett::kPersCharJason); });
        },
        "0x072B3FF4"));

    p.rows.push_back(make_action(
        "Switch to Lucia",
        "Switches to Lucia (player_lucia 0xD058819F) if her live PersChar ped is spawned and ready.",
        [this]() {
            enqueue([this]() { try_swap_protagonist_path_a(scarlett::kPersCharLucia); });
        },
        "0xD058819F"));

    p.rows.push_back(make_section("POST-SWAP RECOVERY"));

    std::string spot_badge = "None";
    if (has_pre_swap) {
        spot_badge = std::string(classify_leonida_region(pre_swap_pos.x, pre_swap_pos.y));
    }
    p.rows.push_back(make_action(
        "Teleport to Pre-Swap Spot",
        "Safely warps your current protagonist back to your recorded pre-swap location via multi-tick ground sweep (handy if the partner was inside an interior).",
        [this]() {
            enqueue([this]() {
                bool valid_spot = false;
                vise::Vec3 pos{};
                float hdg = 0.0f;
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    valid_spot = has_pre_swap_spot_;
                    pos = last_pre_swap_pos_;
                    hdg = last_pre_swap_hdg_;
                }
                if (!valid_spot) {
                    notify("No pre-swap spot recorded yet");
                    return;
                }
                const auto ped = get_player_ped();
                if (!ped.valid()) {
                    notify("Player ped unavailable");
                    return;
                }
                begin_ground_sweep_teleport(ped, pos.x, pos.y, "pre-swap spot", pos.z, true, hdg);
            });
        },
        spot_badge));

    p.rows.push_back(make_section("LIVE STATUS"));

    p.rows.push_back(make_action(
        "Check Protagonist & Partner Status",
        "Queries current character hash, partner hash, partner ped readiness, and switch lock flag.",
        [this]() {
            enqueue([this]() {
                if (!inv_.ready()) {
                    notify("Natives unavailable");
                    return;
                }
                const uint32_t cur = inv_.call<uint32_t>(
                    natives::hash::GET_PLAYER_CHARACTER_HASH, static_cast<int32_t>(0));
                const uint32_t partner = inv_.call<uint32_t>(
                    natives::hash::GET_PARTNER_PLAYER_CHARACTER_HASH);
                const auto partner_ped = inv_.call<vise::NativeHandle>(natives::hash::GET_PARTNER_PED);
                const bool partner_exists = partner_ped.valid() &&
                    inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, partner_ped);
                const bool partner_ready = partner_exists &&
                    inv_.call<bool>(natives::hash::IS_PROTAGONIST_PED_READY_FOR_SWITCH, partner_ped);

                uint8_t in_prog = 0u;
                (void)scarlett::read_player_switch_in_progress(in_prog);

                const char* cname = scarlett::protagonist_name_from_hash(cur);
                const char* pname = scarlett::protagonist_name_from_hash(partner);
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    cached_protagonist_hash_ = cur;
                }
                {
                    std::lock_guard<std::mutex> hlk(hud_mutex_);
                    hud_.protagonist_name = (cname[0] != '\0') ? std::string(cname) : std::string{};
                }

                char buf[160]{};
                std::snprintf(buf, sizeof(buf),
                              "Active: %s (0x%08X) | Partner: %s (%s) | Lock: %u",
                              cname[0] != '\0' ? cname : "Unknown", cur,
                              pname[0] != '\0' ? pname : "None",
                              partner_ready ? "Ready" : (partner_exists ? "Spawned" : "Not Spawned"),
                              static_cast<unsigned>(in_prog));
                notify(buf);
            });
        },
        active_label));

    return p;
}

MenuPage Trainer::build_bodyguards_page() {
    BodyguardState bst{};
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        bst = bodyguard_cfg_;
    }
    const std::size_t bg_count = bodyguard_count_cached_.load(std::memory_order_acquire);

    MenuPage p{};
    p.id = "self_bodyguards";
    p.subtitle = "BODYGUARDS (" + std::to_string(bg_count) + ")";

    p.rows.push_back(make_section("RECRUIT & SPAWN (1.0.2.1 VERIFIED)"));

    p.rows.push_back(make_action(
        "Recruit Partner as Bodyguard",
        "Recruits your active partner (GET_PARTNER_PED) into your 16B CPedGroup with full combat & Buddy AI.",
        [this]() {
            enqueue([this]() {
                const auto ped = get_player_ped();
                if (!ped.valid()) { notify("Local player not ready"); return; }
                prune_invalid_bodyguards();
                const auto partner = inv_.call<vise::NativeHandle>(natives::hash::GET_PARTNER_PED);
                if (!partner.valid() || handles_equal(partner, ped) ||
                    !inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, partner)) {
                    notify("Partner ped unavailable");
                    return;
                }
                configure_bodyguard(ped, partner);
                bool already_tracked = false;
                for (const auto& bg : bodyguards_) {
                    if (handles_equal(bg.handle, partner)) {
                        already_tracked = true;
                        break;
                    }
                }
                if (!already_tracked) {
                    bodyguards_.push_back(TrackedBodyguard{partner, true});
                    bodyguard_count_cached_.store(bodyguards_.size(), std::memory_order_release);
                }
                notify("Partner recruited as bodyguard");
            });
        },
        "PARTNER"));

    p.rows.push_back(make_action(
        "Spawn Bodyguard (Async)",
        "Enqueues PED::_CREATE_PED_OUTFIT (13-cell ABI, +0x30 pad=0, radians heading, resId=0) nearby.",
        [this]() {
            enqueue([this]() {
                const auto ped = get_player_ped();
                if (!ped.valid()) { notify("Local player not ready"); return; }
                uint64_t model64 = scarlett::pick_loaded_ped_model_hash64(bodyguard_model_cursor_++);
                if (model64 == 0u) {
                    model64 = inv_.call<uint64_t>(natives::hash::GET_ENTITY_MODEL, ped);
                }
                if (model64 == 0u) {
                    notify("No loaded ped model available");
                    return;
                }
                const auto pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, ped, true);
                const float hdg_rad = inv_.call<float>(natives::hash::GET_ENTITY_HEADING, ped);
                const float safe_hdg = std::isfinite(hdg_rad) ? hdg_rad : 0.0f;
                const vise::Vec3 spawn_pos{
                    pos.x - std::sin(safe_hdg) * 3.0f,
                    pos.y + std::cos(safe_hdg) * 3.0f,
                    pos.z,
                };
                inv_.call<void>(natives::hash::REQUEST_MODEL, model64);
                const uint64_t task_handle = inv_.call<uint64_t>(
                    natives::hash::CREATE_PED_OUTFIT,
                    model64,
                    spawn_pos,
                    safe_hdg,
                    false,                  // +0x20 bRegisterAsNetworkObject
                    false,                  // +0x28 bScriptHostPed
                    uint64_t{0},            // +0x30 MANDATORY unread padding slot
                    uint64_t{0},            // +0x38 outfitSpec lo
                    uint64_t{0},            // +0x40 outfitSpec hi
                    true,                   // +0x48 bApplyGroundHeightOffset
                    uint64_t{0},            // +0x50 optionalMetaTags (nullptr)
                    uint64_t{0},            // +0x58 callbackHandle
                    static_cast<int32_t>(0) // +0x60 scriptResourceId = 0 (NEVER -1!)
                );
                if (task_handle != 0u) {
                    notify("Async bodyguard spawn queued");
                } else {
                    notify("Bodyguard spawn requested");
                }
            });
        },
        "ASYNC"));

    p.rows.push_back(make_section("SQUAD MANAGEMENT"));

    p.rows.push_back(make_action(
        "Teleport All Bodyguards to Me",
        "Prunes stale handles and teleports every active bodyguard in a neat semi-circle around you.",
        [this]() {
            enqueue([this]() {
                const auto ped = get_player_ped();
                if (!ped.valid()) { notify("Local player not ready"); return; }
                prune_invalid_bodyguards();
                if (bodyguards_.empty()) {
                    notify("No active bodyguards tracked");
                    return;
                }
                const auto pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, ped, true);
                const float hdg = inv_.call<float>(natives::hash::GET_ENTITY_HEADING, ped);
                const float safe_hdg = std::isfinite(hdg) ? hdg : 0.0f;
                const std::size_t n = bodyguards_.size();
                for (std::size_t i = 0u; i < n; ++i) {
                    const float angle = safe_hdg + (static_cast<float>(i) - static_cast<float>(n - 1u) * 0.5f) * 0.65f;
                    const vise::Vec3 dst{
                        pos.x - std::sin(angle) * 2.5f,
                        pos.y + std::cos(angle) * 2.5f,
                        pos.z + 0.25f,
                    };
                    inv_.call<void>(natives::hash::SET_ENTITY_COORDS_HEADING_NO_OFF,
                                    bodyguards_[i].handle, dst, safe_hdg, false, false, 0.0f);
                }
                notify("Teleported " + std::to_string(n) + " bodyguard" + (n == 1u ? "" : "s") + " to you");
            });
        },
        std::to_string(bg_count)));

    p.rows.push_back(make_action(
        "Heal All Bodyguards",
        "Prunes stale handles, restores max health (7-cell ABI), 6-zone armor, and cleans blood/wetness.",
        [this]() {
            enqueue([this]() {
                prune_invalid_bodyguards();
                if (bodyguards_.empty()) {
                    notify("No active bodyguards tracked");
                    return;
                }
                for (const auto& bg : bodyguards_) {
                    int32_t max_hp = inv_.call<int32_t>(natives::hash::GET_PED_MAX_HEALTH, bg.handle);
                    if (max_hp < 200) max_hp = 200;
                    inv_.call<void>(natives::hash::SET_ENTITY_HEALTH,
                                    bg.handle, max_hp, vise::NativeHandle{}, false, false);
                    (void)refill_ped_armour_6zone(inv_, bg.handle);
                    inv_.call<void>(natives::hash::CLEAR_PED_BLOOD_DAMAGE, bg.handle);
                    inv_.call<void>(natives::hash::CLEAR_PED_WETNESS, bg.handle);
                }
                notify("Healed " + std::to_string(bodyguards_.size()) + " bodyguard" +
                       (bodyguards_.size() == 1u ? "" : "s"));
            });
        }));

    p.rows.push_back(make_toggle(
        "Bodyguard God Mode",
        "Keeps all tracked bodyguards invincible via SET_ENTITY_INVINCIBLE.",
        bst.god_mode,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); bodyguard_cfg_.god_mode = v; }
            enqueue([this, v]() {
                prune_invalid_bodyguards();
                for (const auto& bg : bodyguards_) {
                    inv_.call<void>(natives::hash::SET_ENTITY_INVINCIBLE, bg.handle, v);
                }
                notify(v ? "Bodyguard God Mode ON" : "Bodyguard God Mode OFF");
            });
        }));

    p.rows.push_back(make_choice(
        "Group Formation",
        "Applies verified 1.0.2.1 eFormationType to your 16B CPedGroup via SET_GROUP_FORMATION.",
        {"Loose", "Surround Inward", "Surround Ahead", "Line Abreast", "Follow In Line"},
        std::clamp(bst.formation, 0, 4),
        [this](int idx) {
            const int clamped = std::clamp(idx, 0, 4);
            { std::lock_guard<std::mutex> lk(state_mutex_); bodyguard_cfg_.formation = clamped; }
            enqueue([this, clamped]() {
                const auto ped = get_player_ped();
                if (!ped.valid()) return;
                const auto grp = inv_.call<vise::NativeHandle>(natives::hash::GET_PED_GROUP_INDEX, ped);
                if (grp.valid() && inv_.call<bool>(natives::hash::DOES_GROUP_EXIST, grp)) {
                    inv_.call<void>(natives::hash::SET_GROUP_FORMATION, grp, static_cast<int32_t>(clamped));
                }
            });
        }));

    p.rows.push_back(make_action(
        "Dismiss All Bodyguards",
        "Detaches all tracked bodyguards safely (16B aligned DELETE_PED for spawned guards; partner kept alive).",
        [this]() {
            enqueue([this]() {
                prune_invalid_bodyguards();
                if (bodyguards_.empty()) {
                    notify("No active bodyguards to dismiss");
                    return;
                }
                const std::size_t count = bodyguards_.size();
                for (const auto& bg : bodyguards_) {
                    inv_.call<void>(natives::hash::SET_ENTITY_INVINCIBLE, bg.handle, false);
                    inv_.call<void>(natives::hash::SET_ENABLE_BUDDY_MODE, bg.handle, false);
                    inv_.call<void>(natives::hash::REMOVE_PED_FROM_GROUP, bg.handle);
                    if (!bg.is_partner) {
                        natives::AlignedHandle local(bg.handle);
                        inv_.call<void>(natives::hash::SET_ENTITY_AS_MISSION_ENTITY,
                                        bg.handle, true, true);
                        inv_.call<void>(natives::hash::DELETE_PED, &local);
                    }
                }
                bodyguards_.clear();
                bodyguard_count_cached_.store(0u, std::memory_order_release);
                notify("Dismissed " + std::to_string(count) + " bodyguard" + (count == 1u ? "" : "s"));
            });
        },
        "CLEAR"));

    return p;
}

MenuPage Trainer::build_wanted_page() {
    WantedState wst{};
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        wst = wanted_;
    }

    MenuPage p{};
    p.id = "wanted";
    p.subtitle = "WANTED LEVEL";

    p.rows.push_back(make_toggle("Never Wanted", "Locks max wanted level to 0 and clears stars every tick.", wst.never_wanted,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); wanted_.never_wanted = v; }
            maybe_auto_save_toggles();
            if (v) {
                enqueue([this]() {
                    const auto ped = get_player_ped();
                    inv_.call<void>(natives::hash::SET_MAX_WANTED_LEVEL, static_cast<int32_t>(0));
                    if (ped.valid()) inv_.call<void>(natives::hash::CLEAR_PLAYER_WANTED_LEVEL, ped);
                });
            }
            notify(v ? "Never Wanted ON" : "Never Wanted OFF");
        }));

    p.rows.push_back(make_toggle("Police Ignore Player", "Law enforcement ignores your ped (1.0.2.1 16B Ped scrGuid ABI).", wst.police_ignore,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); wanted_.police_ignore = v; }
            enqueue([this, v]() {
                const auto ped = get_player_ped();
                if (ped.valid()) inv_.call<void>(natives::hash::SET_POLICE_IGNORE_PLAYER, ped, v);
            });
            notify(v ? "Police Ignore Player ON" : "Police Ignore Player OFF");
        }));

    p.rows.push_back(make_toggle("Everyone Ignore Player", "All NPCs and law ignore your ped (1.0.2.1 16B Ped scrGuid ABI).", wst.everyone_ignore,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); wanted_.everyone_ignore = v; }
            enqueue([this, v]() {
                const auto ped = get_player_ped();
                if (ped.valid()) inv_.call<void>(natives::hash::SET_EVERYONE_IGNORE_PLAYER, ped, v);
            });
            notify(v ? "Everyone Ignore Player ON" : "Everyone Ignore Player OFF");
        }));

    p.rows.push_back(make_toggle("Crimes Add No Stars", "Prevents witnessed crimes from triggering wanted level.", wst.crimes_no_stars,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); wanted_.crimes_no_stars = v; }
            enqueue([this, v]() {
                const auto ped = get_player_ped();
                if (ped.valid()) inv_.call<void>(natives::hash::SET_WANTED_ACTION_IGNORED_FOR_PED, ped, v);
            });
        }));

    p.rows.push_back(make_int_slider("Set Wanted Level", "Immediately sets player wanted stars (0 to 6).",
        std::clamp(wst.wanted_level, 0, kMaxWantedStars), 0, kMaxWantedStars, 1,
        [this](int lvl) {
            const int clamped = std::clamp(lvl, 0, kMaxWantedStars);
            int max_lvl = kMaxWantedStars;
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                wanted_.wanted_level = clamped;
                if (clamped > 0) {
                    wanted_.never_wanted = false;
                    if (wanted_.max_wanted_level < clamped) wanted_.max_wanted_level = clamped;
                }
                max_lvl = std::clamp(wanted_.max_wanted_level, 0, kMaxWantedStars);
            }
            enqueue([this, clamped, max_lvl]() {
                const auto ped = get_player_ped();
                if (!ped.valid()) return;
                if (clamped > 0) {
                    inv_.call<void>(natives::hash::SET_MAX_WANTED_LEVEL, static_cast<int32_t>(std::max(clamped, max_lvl)));
                }
                inv_.call<void>(natives::hash::SET_PLAYER_WANTED_LEVEL, ped, static_cast<int32_t>(clamped));
            });
        }));

    p.rows.push_back(make_int_slider("Max Wanted Level", "Caps the maximum wanted level attainable (0 to 6).",
        std::clamp(wst.max_wanted_level, 0, kMaxWantedStars), 0, kMaxWantedStars, 1,
        [this](int lvl) {
            const int clamped = std::clamp(lvl, 0, kMaxWantedStars);
            { std::lock_guard<std::mutex> lk(state_mutex_); wanted_.max_wanted_level = clamped; }
            enqueue([this, clamped]() {
                inv_.call<void>(natives::hash::SET_MAX_WANTED_LEVEL, static_cast<int32_t>(clamped));
            });
        }));

    p.rows.push_back(make_action("Clear Wanted Level Now", "Immediately clears all active wanted stars.",
        [this]() {
            { std::lock_guard<std::mutex> lk(state_mutex_); wanted_.wanted_level = 0; }
            enqueue([this]() {
                const auto ped = get_player_ped();
                if (ped.valid()) {
                    inv_.call<void>(natives::hash::CLEAR_PLAYER_WANTED_LEVEL, ped);
                    notify("Wanted level cleared");
                }
            });
        }));

    return p;
}

MenuPage Trainer::build_vehicle_page() {
    VehicleState vst{};
    std::optional<std::string> top_fav;
    std::size_t recent_count = 0u;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        vst = vehicle_;
        top_fav = favorites_.top_favorite();
        recent_count = favorites_.recent_spawns().size();
    }

    MenuPage p{};
    p.id = "vehicle";
    p.subtitle = "VEHICLE MENU";

    p.rows.push_back(make_section("QUICK ACTIONS"));

    p.rows.push_back(make_action(
        "Full Pit Stop (Repair + Wash + Refuel + Fix Wheels)",
        "One-click full service: repairs chassis & all 8 tyres, resets wheels, deep-washes dirt/mud, refills fuel & nitrous.",
        [this]() {
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                vehicle_.dirt_level = 0.0f;
                vehicle_.interior_dirt_level = 0.0f;
                vehicle_.mud_level = 0.0f;
                vehicle_.engine_health = 1.0f;
            }
            enqueue([this]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) { notify("Not in a vehicle"); return; }
                repair_vehicle_full(inv_, veh);
                inv_.call<void>(natives::hash::SET_VEHICLE_TYRE_FIXED, veh, static_cast<int32_t>(6));
                inv_.call<void>(natives::hash::SET_VEHICLE_TYRE_FIXED, veh, static_cast<int32_t>(7));
                inv_.call<void>(natives::hash::RESET_VEHICLE_WHEELS, veh, true);
                inv_.call<void>(natives::hash::SET_VEHICLE_DIRT_LEVEL, veh, 0.0f);
                inv_.call<void>(natives::hash::SET_INTERIOR_DIRT_LEVEL, veh, 0.0f);
                inv_.call<void>(natives::hash::SET_MUD_LEVEL_FOR_VEHICLE, veh, 0.0f);
                inv_.call<void>(natives::hash::RESET_ALL_VEHICLE_DIRT, veh);
                refill_vehicle_nitrous_and_fuel(inv_, veh);
                notify("Full Pit Stop complete (Repaired, Washed, Refueled, Wheels Fixed)");
            });
        },
        "COMBO"));

    p.rows.push_back(make_action(
        "Flip Vehicle Upright",
        "Rights overturned vehicle via 5-cell SET_VEHICLE_ON_GROUND_PROPERLY with heading-safe rotation fallback.",
        [this]() {
            enqueue([this]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) { notify("Not in a vehicle"); return; }
                const bool ok = inv_.call<bool>(
                    natives::hash::SET_VEHICLE_ON_GROUND_PROPERLY, veh, false, static_cast<int32_t>(0), false);
                if (!ok) {
                    const float hdg = inv_.call<float>(natives::hash::GET_ENTITY_HEADING, veh);
                    const float safe_hdg = std::isfinite(hdg) ? hdg : 0.0f;
                    inv_.call<void>(natives::hash::SET_ENTITY_ROTATION,
                                    veh, vise::Vec3{0.0f, 0.0f, safe_hdg}, static_cast<int32_t>(2), true);
                }
                notify("Vehicle flipped upright");
            });
        }));

    p.rows.push_back(make_action(
        "Clone Current Vehicle",
        "Reads your current vehicle's 64-bit model hash (GET_ENTITY_MODEL) and spawns a fresh copy beside you.",
        [this]() {
            enqueue([this]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) { notify("Not in a vehicle"); return; }
                const uint64_t mhash = inv_.call<uint64_t>(natives::hash::GET_ENTITY_MODEL, veh);
                if (mhash == 0u) { notify("Could not read vehicle model"); return; }
                std::string model_name;
                std::string disp = lookup_vehicle_display_name(mhash);
                for (const auto& entry : kVehicleCatalog) {
                    if (entry.expected_mm3_lo64 == mhash) {
                        model_name = entry.model;
                        break;
                    }
                }
                if (disp.empty()) {
                    char buf[32]{};
                    std::snprintf(buf, sizeof(buf), "0x%016llX", static_cast<unsigned long long>(mhash));
                    disp = buf;
                }
                if (model_name.empty()) {
                    model_name = disp;
                }
                begin_vehicle_spawn_by_hash(mhash, model_name, disp, std::nullopt, true);
            });
        },
        "CLONE"));

    p.rows.push_back(make_action(
        "Super Boost (Launch)",
        "Fires a high-impulse forward launch (+45 m/s) along vehicle heading.",
        [this]() {
            enqueue([this]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) { notify("Not in a vehicle"); return; }
                const auto fwd = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_FORWARD_VECTOR, veh);
                auto vel = get_entity_root_velocity(inv_, veh);
                if (!finite_vec3(fwd) || !finite_vec3(vel)) return;
                const float flen = std::sqrt(fwd.x * fwd.x + fwd.y * fwd.y + fwd.z * fwd.z);
                if (flen < 0.001f) return;
                vel.x += (fwd.x / flen) * 45.0f;
                vel.y += (fwd.y / flen) * 45.0f;
                vel.z += (fwd.z / flen) * 45.0f + 3.5f;
                const float spd = std::sqrt(vel.x * vel.x + vel.y * vel.y + vel.z * vel.z);
                constexpr float kMaxLaunchSpeed = 160.0f;
                float target_spd = spd;
                if (spd > kMaxLaunchSpeed && spd > 0.001f) {
                    const float sc = kMaxLaunchSpeed / spd;
                    vel.x *= sc; vel.y *= sc; vel.z *= sc;
                    target_spd = kMaxLaunchSpeed;
                }
                inv_.call<void>(natives::hash::SET_VEHICLE_FORWARD_SPEED, veh, target_spd, false);
                inv_.call<void>(natives::hash::SET_ENTITY_VELOCITY, veh, vel);
                notify("Super Boost launched!");
            });
        },
        "LAUNCH"));

    p.rows.push_back(make_action(
        "Seat Swap (Driver / Passenger)",
        "Swaps cleanly between driver (-1) and front passenger (0) seat via GET_PED_IN_VEHICLE_SEAT + TASK_WARP.",
        [this]() {
            enqueue([this]() {
                const auto ped = get_player_ped();
                const auto veh = get_player_vehicle(ped);
                if (!ped.valid() || !veh.valid()) { notify("Not in a vehicle"); return; }
                const auto driver = inv_.call<vise::NativeHandle>(
                    natives::hash::GET_PED_IN_VEHICLE_SEAT, veh, static_cast<int32_t>(-1));
                const int32_t next_seat = handles_equal(driver, ped) ? 0 : -1;
                inv_.call<void>(natives::hash::TASK_WARP_PED_INTO_VEHICLE, ped, veh, next_seat);
                notify(next_seat == -1 ? "Swapped to Driver seat" : "Swapped to Passenger seat");
            });
        },
        "SWAP"));

    p.rows.push_back(make_section("SPAWNER & GARAGE"));

    {
        std::string top_fav_label = "None";
        if (top_fav.has_value()) {
            const auto* entry = find_catalog_vehicle_by_model(*top_fav);
            top_fav_label = entry ? std::string(entry->display) : *top_fav;
        }
        p.rows.push_back(make_action(
            "Quick-Spawn Top Favorite",
            "Instantly spawns your #1 pinned favorite vehicle from favorites.json.",
            [this]() {
                std::optional<std::string> fav_model;
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    fav_model = favorites_.top_favorite();
                }
                if (!fav_model.has_value()) {
                    notify("No favorite vehicles pinned yet");
                    return;
                }
                const auto* entry = find_catalog_vehicle_by_model(*fav_model);
                const std::string model = entry ? std::string(entry->model) : *fav_model;
                const std::string display = entry ? std::string(entry->display) : *fav_model;
                enqueue([this, model, display]() {
                    begin_vehicle_spawn(model, display);
                });
            },
            top_fav_label));
    }

    p.rows.push_back(make_action(
        "Pin / Unpin Current Vehicle to Favorites",
        "Reads your current vehicle (or last spawned model) and pins/unpins it in favorites.json.",
        [this]() {
            enqueue([this]() {
                const auto veh = get_player_vehicle(get_player_ped());
                const VehicleEntry* entry = nullptr;
                if (veh.valid()) {
                    const uint64_t mhash = inv_.call<uint64_t>(natives::hash::GET_ENTITY_MODEL, veh);
                    entry = find_catalog_vehicle_by_hash(mhash);
                }
                if (!entry) {
                    std::string fallback_model;
                    {
                        std::lock_guard<std::mutex> lk(state_mutex_);
                        fallback_model = last_spawned_model_;
                    }
                    entry = find_catalog_vehicle_by_model(fallback_model);
                }
                if (!entry) {
                    notify("Enter or spawn a catalog vehicle first");
                    return;
                }
                bool now_fav = false;
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    now_fav = favorites_.toggle_favorite(entry->model);
                }
                save_favorites();
                notify(std::string(now_fav ? "Pinned " : "Unpinned ") + entry->display +
                       (now_fav ? " to Favorites" : " from Favorites"));
            });
        },
        "PIN"));

    p.rows.push_back(make_submenu("Vehicle Spawner",
        "Spawn all " + std::to_string(kVehicleCatalog.size()) + " verified GTA VI 1.0.2.1 vehicles across " +
        std::to_string(kVehicleCategories.size()) + " classes.",
        "veh_spawner"));
    p.rows.push_back(make_submenu(
        "Recently Spawned Vehicles (" + std::to_string(recent_count) + ")",
        "Instant 1-click respawn for your last 10 spawned vehicles.",
        "veh_recent"));
    p.rows.push_back(make_submenu("Spawn Options",   "Configure auto-warp, pit-stop upgrades, unlock, cleanup, and spawn godmode.", "veh_spawn_opts"));
    p.rows.push_back(make_submenu("Mod Parts (1.0.2.1)",
        "Install or remove binary-verified 1.0.2.1 nitrous boost and vehicle tracker mod items.",
        "veh_mods"));
    p.rows.push_back(make_submenu("Sirens, Lights & Appearance",
        "Verified 1.0.2.1 sirens, fullbeam/all lights, dirt & interior sliders, engine health, nitrous, plate.",
        "veh_extras"));

    p.rows.push_back(make_action("Warp Into Nearest Vehicle", "Finds the closest empty vehicle within 75m and warps you into driver seat.",
        [this]() {
            enqueue([this]() {
                const auto ped = get_player_ped();
                if (!ped.valid()) { notify("Local player not ready"); return; }
                const auto pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, ped, true);
                vise::NativeHandle veh{};
                if (!scarlett::find_nearest_empty_vehicle(inv_, pos, 75.0f, veh)) {
                    notify("No empty vehicle within 75m");
                    return;
                }
                scarlett::unlock_and_clear_hotwire(inv_, veh);
                inv_.call<void>(natives::hash::TASK_WARP_PED_INTO_VEHICLE, ped, veh, static_cast<int32_t>(-1));
                inv_.call<void>(natives::hash::SET_VEHICLE_ENGINE_ON, veh, true, true, false);
                notify("Warped into nearest vehicle");
            });
        }));

    p.rows.push_back(make_action("Unlock & Clear Hotwire", "Unlocks doors and clears hotwire state on your current vehicle.",
        [this]() {
            enqueue([this]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) { notify("Not in a vehicle"); return; }
                scarlett::unlock_and_clear_hotwire(inv_, veh);
                notify("Vehicle unlocked & hotwire cleared");
            });
        }));

    p.rows.push_back(make_section("PROTECTION & HANDLING"));

    p.rows.push_back(make_toggle("Vehicle God Mode", "Makes your current vehicle invincible.", vst.god_mode,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.god_mode = v; }
            maybe_auto_save_toggles();
        }));

    p.rows.push_back(make_toggle("Auto-Repair Vehicle", "Silently repairs chassis, burst tyres, and part health every ~0.5s when damaged.", vst.auto_repair,
        [this](bool v) { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.auto_repair = v; }));

    p.rows.push_back(make_toggle("Bulletproof Tyres", "Prevents your current vehicle's tyres from bursting.", vst.bulletproof_tyres,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.bulletproof_tyres = v; }
            enqueue([this, v]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (veh.valid()) inv_.call<void>(natives::hash::SET_VEHICLE_TYRES_CAN_BURST, veh, !v);
            });
        }));

    p.rows.push_back(make_toggle("Seatbelt (No Fly Thru Windscreen)", "Prevents flying through windscreen (PCF_DisableExitThroughWindscreen=6) and bike knock-off.", vst.seatbelt,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.seatbelt = v; }
            maybe_auto_save_toggles();
        }));

    p.rows.push_back(make_toggle("Prevent Auto-Shuffle to Driver", "Stops passenger from sliding into driver seat (PCF_PreventAutoShuffleToDriversSeat=51).", vst.prevent_auto_shuffle,
        [this](bool v) { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.prevent_auto_shuffle = v; }));

    p.rows.push_back(make_toggle("Auto-Clean", "Continuously keeps your current vehicle spotless.", vst.auto_clean,
        [this](bool v) { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.auto_clean = v; }));

    p.rows.push_back(make_toggle("Auto-Flip Upright", "Automatically rights your vehicle when overturned.", vst.auto_flip,
        [this](bool v) { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.auto_flip = v; }));

    p.rows.push_back(make_toggle("Vehicle No Gravity", "Disables gravity on your current vehicle.", vst.no_gravity,
        [this](bool v) { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.no_gravity = v; }));

    p.rows.push_back(make_section("BOOST & NITROUS"));

    p.rows.push_back(make_action("Repair & Wash Now", "Repairs chassis, all 6 tyres, engine/body/petrol tank (1.0), and deep-washes dirt.",
        [this]() {
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                vehicle_.dirt_level = 0.0f;
                vehicle_.interior_dirt_level = 0.0f;
                vehicle_.engine_health = 1.0f;
            }
            enqueue([this]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) { notify("Not in a vehicle"); return; }
                repair_vehicle_full(inv_, veh);
                inv_.call<void>(natives::hash::SET_VEHICLE_DIRT_LEVEL, veh, 0.0f);
                inv_.call<void>(natives::hash::SET_INTERIOR_DIRT_LEVEL, veh, 0.0f);
                inv_.call<void>(natives::hash::RESET_ALL_VEHICLE_DIRT, veh);
                notify("Vehicle repaired & washed");
            });
        }));

    p.rows.push_back(make_action("Speed Boost Now", "Adds forward velocity along vehicle heading (capped at Boost Speed).",
        [this]() {
            enqueue([this]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) { notify("Not in a vehicle"); return; }
                float cap = 70.0f;
                { std::lock_guard<std::mutex> lk(state_mutex_); cap = vehicle_.boost_speed; }
                const auto fwd = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_FORWARD_VECTOR, veh);
                auto vel = get_entity_root_velocity(inv_, veh);
                if (!finite_vec3(fwd) || !finite_vec3(vel)) return;
                const float flen = std::sqrt(fwd.x * fwd.x + fwd.y * fwd.y + fwd.z * fwd.z);
                if (flen < 0.001f) return;
                vel.x += (fwd.x / flen) * 22.0f;
                vel.y += (fwd.y / flen) * 22.0f;
                vel.z += (fwd.z / flen) * 22.0f;
                const float spd = std::sqrt(vel.x * vel.x + vel.y * vel.y + vel.z * vel.z);
                float target_spd = spd;
                if (spd > cap && spd > 0.001f) {
                    const float sc = cap / spd;
                    vel.x *= sc; vel.y *= sc; vel.z *= sc;
                    target_spd = cap;
                }
                inv_.call<void>(natives::hash::SET_VEHICLE_FORWARD_SPEED, veh, target_spd, false);
                inv_.call<void>(natives::hash::SET_ENTITY_VELOCITY, veh, vel);
                notify("Speed boost!");
            });
        }));

    p.rows.push_back(make_action("Instant Stop Vehicle", "Zeroes vehicle forward speed cleanly via 4-cell SET_VEHICLE_FORWARD_SPEED.",
        [this]() {
            enqueue([this]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) { notify("Not in a vehicle"); return; }
                inv_.call<void>(natives::hash::SET_VEHICLE_FORWARD_SPEED, veh, 0.0f, false);
                inv_.call<void>(natives::hash::SET_ENTITY_VELOCITY, veh, vise::Vec3{0.0f, 0.0f, 0.0f});
                notify("Vehicle stopped");
            });
        }));

    p.rows.push_back(make_float_slider("Boost Speed Cap", "Maximum velocity for Speed Boost and Horn Boost (30-150 m/s).",
        vst.boost_speed, 30.0f, 150.0f, 10.0f, "%.0f m/s",
        [this](float v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.boost_speed = std::clamp(v, 30.0f, 150.0f); }
            maybe_auto_save_profile();
        }));

    p.rows.push_back(make_toggle("Horn Boost (Hold E)", "Hold Horn (E) while driving with menu closed for smooth forward boost.", vst.horn_boost,
        [this](bool v) { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.horn_boost = v; }));

    p.rows.push_back(make_toggle("Rainbow Paint Cycle", "Cycles through verified 1.0.2.1 curated paint presets every ~0.45s while driving.", vst.rainbow_paint,
        [this](bool v) { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.rainbow_paint = v; }));

    p.rows.push_back(make_toggle("Vehicle Invisibility", "Hides your current vehicle via ENTITY::SET_ENTITY_ALPHA and resets cleanly on exit/toggle off.", vst.vehicle_invisible,
        [this](bool v) { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.vehicle_invisible = v; }));

    p.rows.push_back(make_action("Refill Nitrous & Fuel",
        "Enables nitrous capacity if missing and refills nitrous, all fuel tanks, and petrol tank health to 100%.",
        [this]() {
            enqueue([this]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) { notify("Not in a vehicle"); return; }
                refill_vehicle_nitrous_and_fuel(inv_, veh);
                notify("Nitrous & fuel refilled (100%)");
            });
        }));

    p.rows.push_back(make_toggle("Infinite Nitrous",
        "Ensures nitrous capacity via _OVERRIDE_NITROUS_CAPACITY and keeps level locked at 100%.", vst.infinite_nitrous,
        [this](bool v) { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.infinite_nitrous = v; }));

    p.rows.push_back(make_toggle("Infinite Fuel",
        "Locks multi-tank fuel minimum fraction at 1.0 via _SET_MIN_PETROL_LEVEL_FRACTION.", vst.infinite_fuel,
        [this](bool v) { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.infinite_fuel = v; }));

    p.rows.push_back(make_float_slider("Top Speed Multiplier", "Modifies current vehicle top speed (1.0x to 5.0x).",
        vst.top_speed_mult, 1.0f, 5.0f, 0.25f, "%.2fx",
        [this](float v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.top_speed_mult = v; }
            enqueue([this, v]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (veh.valid()) apply_vehicle_top_speed_mult(inv_, veh, v);
            });
        }));

    p.rows.push_back(make_section("DOORS, LIGHTS & CONTROLS"));

    p.rows.push_back(make_action("Flip Upright Now", "Sets current vehicle upright on the ground via 5-cell SET_VEHICLE_ON_GROUND_PROPERLY.",
        [this]() {
            enqueue([this]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) { notify("Not in a vehicle"); return; }
                inv_.call<bool>(natives::hash::SET_VEHICLE_ON_GROUND_PROPERLY, veh, false, static_cast<int32_t>(0), false);
                notify("Vehicle flipped upright");
            });
        }));

    p.rows.push_back(make_toggle("Engine On / Off", "Starts or kills the current vehicle's engine.", vst.engine_on,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.engine_on = v; }
            enqueue([this, v]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (veh.valid()) {
                    inv_.call<void>(natives::hash::SET_VEHICLE_ENGINE_ON, veh, v, true, false);
                    notify(v ? "Engine ON" : "Engine OFF");
                }
            });
        }));

    p.rows.push_back(make_toggle("Lock Doors", "Locks or unlocks doors on your current vehicle.", vst.doors_locked,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.doors_locked = v; }
            enqueue([this, v]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (veh.valid()) {
                    inv_.call<void>(natives::hash::SET_VEHICLE_DOORS_LOCKED, veh, static_cast<int32_t>(v ? 2 : 1));
                    notify(v ? "Doors locked" : "Doors unlocked");
                }
            });
        }));

    p.rows.push_back(make_action("Open All Doors", "Opens all doors, hood, and trunk on your current vehicle.",
        [this]() {
            enqueue([this]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) { notify("Not in a vehicle"); return; }
                for (int32_t door = 0; door < 6; ++door) {
                    inv_.call<void>(natives::hash::SET_VEHICLE_DOOR_OPEN, veh, door, false, true);
                }
                notify("Opened all doors");
            });
        }));

    p.rows.push_back(make_action("Close All Doors", "Shuts all doors on your current vehicle.",
        [this]() {
            enqueue([this]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) { notify("Not in a vehicle"); return; }
                inv_.call<void>(natives::hash::SET_VEHICLE_DOORS_SHUT, veh, true);
                notify("Closed all doors");
            });
        }));

    p.rows.push_back(make_choice("Headlights", "Sets headlight mode via SET_VEHICLE_LIGHTS (1=Off, 2=On).",
        {"Off", "On"}, vst.lights_mode == 2 ? 1 : 0,
        [this](int idx) {
            const int32_t mode = (idx >= 1) ? 2 : 1;
            { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.lights_mode = mode; }
            enqueue([this, mode]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (veh.valid()) inv_.call<void>(natives::hash::SET_VEHICLE_LIGHTS, veh, mode);
            });
        }));

    p.rows.push_back(make_toggle("Hazard Lights",
        "Toggles both left & right hazard indicators via _SET_VEHICLE_ALL_LIGHTS_ON (0x330984446DA4D737).",
        vst.hazards,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.hazards = v; }
            enqueue([this, v]() {
                auto& ext = runtime_ext(this);
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) { notify("Not in a vehicle"); return; }
                inv_.call<void>(natives::hash::SET_VEHICLE_ALL_LIGHTS_ON, veh, v);
                ext.hazards_veh = v ? veh : vise::NativeHandle{};
            });
        }));

    p.rows.push_back(make_toggle("Interior Light", "Toggles cabin interior dome light.", vst.interior_light,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.interior_light = v; }
            enqueue([this, v]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (veh.valid()) inv_.call<void>(natives::hash::SET_VEHICLE_INTERIOR_LIGHT, veh, v);
            });
        }));

    p.rows.push_back(make_toggle("Handbrake", "Locks or releases the vehicle handbrake.", vst.handbrake,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.handbrake = v; }
            enqueue([this, v]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (veh.valid()) inv_.call<void>(natives::hash::SET_VEHICLE_HANDBRAKE, veh, v);
            });
        }));

    p.rows.push_back(make_toggle("Burnout Mode", "Holds vehicle in continuous tire burnout.", vst.burnout,
        [this](bool v) { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.burnout = v; }));

    p.rows.push_back(make_choice("Speedometer HUD", "Shows compact digital speedometer when inside a vehicle.",
        {"Off", "KM/H", "MPH"}, vst.speedometer_mode,
        [this](int idx) {
            { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.speedometer_mode = std::clamp(idx, 0, 2); }
            maybe_auto_save_profile();
        }));

    p.rows.push_back(make_toggle("Tag Spawned Vehicles on Minimap",
        "Attaches a minimap blip to newly spawned vehicles and removes all blips cleanly when vehicles are deleted, toggled OFF, or unloaded.",
        vst.tag_spawned_vehicles_blip,
        [this](bool v) { set_tag_spawned_vehicles_blip(v); }));

    p.rows.push_back(make_action("Delete Current Vehicle", "Removes your current vehicle from the world.",
        [this]() {
            enqueue([this]() {
                auto& ext = runtime_ext(this);
                const auto ped = get_player_ped();
                const auto veh = get_player_vehicle(ped);
                if (!veh.valid()) { notify("Not in a vehicle"); return; }
                remove_spawned_vehicle_blip(veh);
                if (handles_equal(ext.noclip_entity, veh) || handles_equal(noclip_target_, veh)) {
                    restore_entity_noclip_state(inv_, veh);
                    noclip_target_ = {};
                    noclip_has_pos_ = false;
                }
                ext.clear_vehicle_refs(veh);
                if (ped.valid()) {
                    inv_.call<void>(natives::hash::CLEAR_PED_TASKS_IMMEDIATELY, ped, false, true);
                }
                inv_.call<void>(natives::hash::SET_ENTITY_AS_MISSION_ENTITY, veh, true, true);
                inv_.call<void>(natives::hash::DELETE_ENTITY_DEFERRED, veh);
                if (handles_equal(veh, last_spawned_veh_)) last_spawned_veh_ = {};
                if (handles_equal(veh, last_veh_handle_)) last_veh_handle_ = {};
                notify("Vehicle deleted");
            });
        }));

    return p;
}

MenuPage Trainer::build_vehicle_mods_page() {
    VehicleState vst{};
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        vst = vehicle_;
    }

    MenuPage p{};
    p.id = "veh_mods";
    p.subtitle = "MOD PARTS & COSMETICS (1.0.2.1)";
    p.searchable = true;

    auto make_hex = [](uint32_t h) {
        char buf[16]{};
        std::snprintf(buf, sizeof(buf), "0x%08X", h);
        return std::string(buf);
    };

    p.rows.push_back(make_section("PAINT PRESETS (g_PaintCatalog + _ADD_MOD_ITEM)"));

    for (const auto& preset : scarlett::kVehiclePaintPresets) {
        const std::string pname(preset.name);
        char rgb_badge[24]{};
        std::snprintf(rgb_badge, sizeof(rgb_badge), "#%02X%02X%02X",
                      preset.primary_r, preset.primary_g, preset.primary_b);
        p.rows.push_back(make_action(
            "Paint: " + pname,
            preset.description,
            [this, preset, pname]() {
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    vehicle_.last_paint_preset_name = pname;
                }
                enqueue([this, preset, pname]() {
                    const auto veh = get_player_vehicle(get_player_ped());
                    if (!veh.valid()) {
                        notify("Not in a vehicle");
                        return;
                    }
                    const auto paints = scarlett::enumerate_paint_mod_items(inv_);
                    uint32_t primary_hash = 0u;
                    uint32_t secondary_hash = 0u;
                    const bool ok1 = scarlett::find_closest_paint_mod_item(
                        paints, preset.primary_r, preset.primary_g, preset.primary_b,
                        scarlett::kSlotPaint1, primary_hash);
                    const bool ok2 = scarlett::find_closest_paint_mod_item(
                        paints, preset.secondary_r, preset.secondary_g, preset.secondary_b,
                        scarlett::kSlotPaint2, secondary_hash);
                    if (!ok1 && !ok2) {
                        notify("Paint catalog unavailable (requires live 1.0.2.1 g_ModItemCatalog)");
                        return;
                    }
                    if (ok1) {
                        inv_.call<void>(natives::hash::SET_VEHICLE_MOD_ADD, veh, primary_hash, false);
                    }
                    if (ok2 && secondary_hash != primary_hash) {
                        inv_.call<void>(natives::hash::SET_VEHICLE_MOD_ADD, veh, secondary_hash, false);
                    }
                    notify("Applied paint preset: " + pname);
                });
            },
            rgb_badge));
    }

    p.rows.push_back(make_section("WINDOW TINT, ROOF, WHEELS & MUD"));

    p.rows.push_back(make_action(
        "Apply Dark Window Tint",
        "Installs a loaded trait-0x86 window tint item from g_ModItemCatalog via _ADD_MOD_ITEM_TO_VEHICLE.",
        [this]() {
            enqueue([this]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) { notify("Not in a vehicle"); return; }
                const auto tints = scarlett::enumerate_trait_mod_items(scarlett::kTraitWindowTint);
                if (tints.empty()) {
                    notify("No loaded trait-0x86 window tint items found");
                    return;
                }
                inv_.call<void>(natives::hash::SET_VEHICLE_MOD_ADD, veh, tints.back(), false);
                notify("Applied window tint");
            });
        },
        "Trait 0x86"));

    p.rows.push_back(make_action(
        "Clear Window Tint",
        "Removes installed trait-0x86 window tint items via _REMOVE_MOD_ITEM_FROM_VEHICLE.",
        [this]() {
            enqueue([this]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) { notify("Not in a vehicle"); return; }
                const auto tints = scarlett::enumerate_trait_mod_items(scarlett::kTraitWindowTint);
                int removed = 0;
                for (uint32_t h : tints) {
                    if (inv_.call<bool>(natives::hash::IS_MOD_INSTALLED_ON_VEHICLE, veh, h)) {
                        inv_.call<void>(natives::hash::SET_VEHICLE_MOD_REMOVE, veh, h);
                        ++removed;
                    }
                }
                notify(removed > 0 ? "Cleared window tint" : "No window tint installed");
            });
        }));

    p.rows.push_back(make_action(
        "Inspect Window Tint & Plate Type",
        "Queries _GET_VEHICLE_WINDOW_TINT (1=tinted, -1=clear), GET_VEHICLE_PLATE_TYPE, and wheel count.",
        [this]() {
            enqueue([this]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) { notify("Not in a vehicle"); return; }
                const int32_t tint = inv_.call<int32_t>(natives::hash::GET_VEHICLE_WINDOW_TINT, veh);
                const int32_t plate_type = inv_.call<int32_t>(natives::hash::GET_VEHICLE_PLATE_TYPE, veh);
                const int32_t wheels = inv_.call<int32_t>(natives::hash::GET_VEHICLE_WHEEL_COUNT, veh);
                const char* ptype_str = (plate_type == 0) ? "Front+Back"
                    : (plate_type == 1 ? "Front" : (plate_type == 2 ? "Back" : "None"));
                char buf[144]{};
                std::snprintf(buf, sizeof(buf), "Tint: %s | Plates: %s | Wheels: %d",
                              tint == 1 ? "Tinted" : "Clear", ptype_str, wheels);
                notify(buf);
            });
        }));

    p.rows.push_back(make_float_slider(
        "Mud Level",
        "Sets normalized vehicle mud level (0.00 clean to 1.00 caked) via _SET_MUD_LEVEL_FOR_VEHICLE.",
        vst.mud_level, 0.0f, 1.0f, 0.05f, "%.2f",
        [this](float v) {
            const float clamped = sanitize_unit_float(v, 0.0f);
            { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.mud_level = clamped; }
            enqueue([this, clamped]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (veh.valid()) {
                    inv_.call<void>(natives::hash::SET_MUD_LEVEL_FOR_VEHICLE, veh, clamped);
                }
            });
        }));

    p.rows.push_back(make_toggle(
        "Unbreakable Lights",
        "Prevents headlights and taillights from breaking on impact via SET_VEHICLE_HAS_UNBREAKABLE_LIGHTS.",
        vst.unbreakable_lights,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.unbreakable_lights = v; }
            enqueue([this, v]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (veh.valid()) {
                    inv_.call<void>(natives::hash::SET_VEHICLE_HAS_UNBREAKABLE_LIGHTS, veh, v);
                    notify(v ? "Unbreakable lights ON" : "Unbreakable lights OFF");
                }
            });
        }));

    p.rows.push_back(make_toggle(
        "Wheels Can Break Off",
        "Controls whether wheels can detach on heavy impacts via SET_VEHICLE_WHEELS_CAN_BREAK.",
        vst.wheels_can_break,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.wheels_can_break = v; }
            enqueue([this, v]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (veh.valid()) {
                    inv_.call<void>(natives::hash::SET_VEHICLE_WHEELS_CAN_BREAK, veh, v);
                    notify(v ? "Wheels can break: ON" : "Wheels indestructible");
                }
            });
        }));

    p.rows.push_back(make_action(
        "Reset Wheel Physics",
        "Resets wheel suspension and alignment state on CVehicleECS_C32 via RESET_VEHICLE_WHEELS.",
        [this]() {
            enqueue([this]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) { notify("Not in a vehicle"); return; }
                inv_.call<void>(natives::hash::RESET_VEHICLE_WHEELS, veh, true);
                notify("Reset vehicle wheels");
            });
        }));

    p.rows.push_back(make_action(
        "Lower Convertible Roof",
        "Lowers the convertible roof immediately via LOWER_CONVERTIBLE_ROOF (if convertible).",
        [this]() {
            enqueue([this]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) { notify("Not in a vehicle"); return; }
                if (!inv_.call<bool>(natives::hash::IS_VEHICLE_A_CONVERTIBLE, veh, false)) {
                    notify("Vehicle is not a convertible");
                    return;
                }
                inv_.call<void>(natives::hash::LOWER_CONVERTIBLE_ROOF, veh, false);
                notify("Lowering convertible roof");
            });
        }));

    p.rows.push_back(make_action(
        "Raise Convertible Roof",
        "Raises the convertible roof via RAISE_CONVERTIBLE_ROOF (if convertible).",
        [this]() {
            enqueue([this]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) { notify("Not in a vehicle"); return; }
                if (!inv_.call<bool>(natives::hash::IS_VEHICLE_A_CONVERTIBLE, veh, false)) {
                    notify("Vehicle is not a convertible");
                    return;
                }
                inv_.call<void>(natives::hash::RAISE_CONVERTIBLE_ROOF, veh, false);
                notify("Raising convertible roof");
            });
        }));

    p.rows.push_back(make_submenu(
        "Loadout Presets...",
        "Save or restore complete vehicle + paint + plate + player loadout presets.",
        "loadouts"));

    p.rows.push_back(make_section("INSTALL VERIFIED MOD PARTS"));

    for (const auto& part : scarlett::kVerifiedModParts) {
        const uint32_t part_hash = part.hash;
        const std::string display(part.display_name);
        p.rows.push_back(make_action(
            "Install " + display,
            part.description,
            [this, part_hash, display]() {
                enqueue([this, part_hash, display]() {
                    const auto veh = get_player_vehicle(get_player_ped());
                    if (!veh.valid()) {
                        notify("Not in a vehicle");
                        return;
                    }
                    inv_.call<void>(natives::hash::SET_VEHICLE_MOD_ADD, veh, part_hash, false);
                    notify("Installed mod part: " + display);
                });
            },
            make_hex(part_hash)));
    }

    p.rows.push_back(make_section("REMOVE VERIFIED MOD PARTS"));

    for (const auto& part : scarlett::kVerifiedModParts) {
        const uint32_t part_hash = part.hash;
        const std::string display(part.display_name);
        p.rows.push_back(make_action(
            "Remove " + display,
            std::string("Removes ") + part.internal_name + " via _REMOVE_MOD_ITEM_FROM_VEHICLE.",
            [this, part_hash, display]() {
                enqueue([this, part_hash, display]() {
                    const auto veh = get_player_vehicle(get_player_ped());
                    if (!veh.valid()) {
                        notify("Not in a vehicle");
                        return;
                    }
                    inv_.call<void>(natives::hash::SET_VEHICLE_MOD_REMOVE, veh, part_hash);
                    notify("Removed mod part: " + display);
                });
            },
            make_hex(part_hash)));
    }

    p.rows.push_back(make_section("SLOT INSPECTION"));

    p.rows.push_back(make_action(
        "Remove Active Tracker (Any Tier)",
        "Queries TRACKER slot (0x8C570222) and removes whichever tracker item is installed.",
        [this]() {
            enqueue([this]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) {
                    notify("Not in a vehicle");
                    return;
                }
                const uint32_t active = inv_.call<uint32_t>(
                    natives::hash::GET_CURRENT_MOD_ITEM_IN_SLOT, veh, scarlett::kTrackerSlotHash);
                if (active == 0u || active == 0xFFFFFFFFu) {
                    notify("No tracker installed in TRACKER slot");
                    return;
                }
                inv_.call<void>(natives::hash::SET_VEHICLE_MOD_REMOVE, veh, active);
                const char* known = scarlett::mod_part_name_from_hash(active);
                char buf[96]{};
                std::snprintf(buf, sizeof(buf), "Removed tracker: %s (0x%08X)",
                              known[0] != '\0' ? known : "Custom", active);
                notify(buf);
            });
        }));

    p.rows.push_back(make_action(
        "Inspect Boost & Tracker Slots",
        "Reads current BOOST (0xCF237743) and TRACKER (0x8C570222) slot items on your vehicle.",
        [this]() {
            enqueue([this]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) {
                    notify("Not in a vehicle");
                    return;
                }
                const uint32_t boost = inv_.call<uint32_t>(
                    natives::hash::GET_CURRENT_MOD_ITEM_IN_SLOT, veh, scarlett::kNitrousCategoryHash);
                const uint32_t tracker = inv_.call<uint32_t>(
                    natives::hash::GET_CURRENT_MOD_ITEM_IN_SLOT, veh, scarlett::kTrackerSlotHash);
                const char* bname = scarlett::mod_part_name_from_hash(boost);
                const char* tname = scarlett::mod_part_name_from_hash(tracker);
                char buf[160]{};
                std::snprintf(buf, sizeof(buf), "BOOST: %s (0x%08X) | TRACKER: %s (0x%08X)",
                              bname[0] != '\0' ? bname : (boost == 0u || boost == 0xFFFFFFFFu ? "None" : "Other"),
                              boost,
                              tname[0] != '\0' ? tname : (tracker == 0u || tracker == 0xFFFFFFFFu ? "None" : "Other"),
                              tracker);
                notify(buf);
            });
        }));

    return p;
}

MenuPage Trainer::build_vehicle_extras_page() {
    VehicleState vst{};
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        vst = vehicle_;
    }

    MenuPage p{};
    p.id = "veh_extras";
    p.subtitle = "SIRENS, LIGHTS & APPEARANCE";

    p.rows.push_back(make_section("EMERGENCY SIRENS"));

    p.rows.push_back(make_toggle("Emergency Siren",
        "Toggles emergency vehicle siren via SET_VEHICLE_SIREN.",
        vst.siren_on,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.siren_on = v; }
            enqueue([this, v]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) { notify("Not in a vehicle"); return; }
                inv_.call<void>(natives::hash::SET_VEHICLE_SIREN, veh, v);
                notify(v ? "Siren ON" : "Siren OFF");
            });
        }));

    p.rows.push_back(make_toggle("Mute Siren Audio (Lights Only)",
        "Mutes siren audio while keeping emergency lightbar active via SET_VEHICLE_HAS_MUTED_SIRENS.",
        vst.siren_muted,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.siren_muted = v; }
            enqueue([this, v]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) { notify("Not in a vehicle"); return; }
                inv_.call<void>(natives::hash::SET_VEHICLE_HAS_MUTED_SIRENS, veh, v);
                notify(v ? "Siren audio muted" : "Siren audio unmuted");
            });
        }));

    p.rows.push_back(make_action("Inspect Siren Status",
        "Reads live IS_VEHICLE_SIREN_ON and IS_VEHICLE_SIREN_AUDIO_ON state.",
        [this]() {
            enqueue([this]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) { notify("Not in a vehicle"); return; }
                const bool on = inv_.call<bool>(natives::hash::IS_VEHICLE_SIREN_ON, veh);
                const bool audio = inv_.call<bool>(natives::hash::IS_VEHICLE_SIREN_AUDIO_ON, veh);
                notify(std::string("Siren: ") + (on ? "ON" : "OFF") +
                       " | Audio: " + (audio ? "PLAYING" : "MUTED/OFF"));
            });
        }));

    p.rows.push_back(make_section("LIGHTING CONTROLS"));

    p.rows.push_back(make_choice("Headlights Mode",
        "Sets headlight mode via SET_VEHICLE_LIGHTS (1=Off, 2=On; 1.0.2.1 rejects >=3 and ignores 0).",
        {"Off", "On"}, vst.lights_mode == 2 ? 1 : 0,
        [this](int idx) {
            const int32_t mode = (idx >= 1) ? 2 : 1;
            { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.lights_mode = mode; }
            enqueue([this, mode]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (veh.valid()) {
                    inv_.call<void>(natives::hash::SET_VEHICLE_LIGHTS, veh, mode);
                }
            });
        }));

    p.rows.push_back(make_toggle("High Beams / Fullbeam",
        "Toggles high-beam headlights via SET_VEHICLE_FULLBEAM.",
        vst.fullbeam,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.fullbeam = v; }
            enqueue([this, v]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) { notify("Not in a vehicle"); return; }
                inv_.call<void>(natives::hash::SET_VEHICLE_FULLBEAM, veh, v);
            });
        }));

    p.rows.push_back(make_toggle("Hazard Lights",
        "Toggles both left (0xE91D4563) & right (0xF9C8D7FC) hazard indicators via _SET_VEHICLE_ALL_LIGHTS_ON.",
        vst.hazards,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.hazards = v; }
            enqueue([this, v]() {
                auto& ext = runtime_ext(this);
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) { notify("Not in a vehicle"); return; }
                inv_.call<void>(natives::hash::SET_VEHICLE_ALL_LIGHTS_ON, veh, v);
                ext.hazards_veh = v ? veh : vise::NativeHandle{};
            });
        }));

    p.rows.push_back(make_toggle("Left Turn Signal",
        "Toggles left turn indicator via SET_VEHICLE_INDICATOR_LIGHTS.",
        vst.indicator_left,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.indicator_left = v; }
            enqueue([this, v]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (veh.valid()) {
                    inv_.call<void>(natives::hash::SET_VEHICLE_INDICATOR_LIGHTS, veh, true, v);
                }
            });
        }));

    p.rows.push_back(make_toggle("Right Turn Signal",
        "Toggles right turn indicator via SET_VEHICLE_INDICATOR_LIGHTS.",
        vst.indicator_right,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.indicator_right = v; }
            enqueue([this, v]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (veh.valid()) {
                    inv_.call<void>(natives::hash::SET_VEHICLE_INDICATOR_LIGHTS, veh, false, v);
                }
            });
        }));

    p.rows.push_back(make_toggle("Interior Dome Light",
        "Toggles cabin interior light via SET_VEHICLE_INTERIORLIGHT.",
        vst.interior_light,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.interior_light = v; }
            enqueue([this, v]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (veh.valid()) {
                    inv_.call<void>(natives::hash::SET_VEHICLE_INTERIOR_LIGHT, veh, v);
                }
            });
        }));

    p.rows.push_back(make_float_slider("Interior Light Intensity",
        "Modulates cabin interior light intensity (0.0 to 5.0) via _SHIFT_VEHICLE_INTERIOR_LIGHT_INTENSITY.",
        vst.interior_light_intensity, 0.0f, 5.0f, 0.25f, "%.2fx",
        [this](float v) {
            const float clamped = std::clamp(v, 0.0f, 5.0f);
            { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.interior_light_intensity = clamped; }
            enqueue([this, clamped]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (veh.valid()) {
                    inv_.call<void>(natives::hash::SHIFT_VEHICLE_INTERIOR_LIGHT_INTENSITY, veh, clamped);
                }
            });
        }));

    p.rows.push_back(make_section("VERIFIED LIGHT-GROUP OVERRIDES"));

    for (size_t i = 0u; i < scarlett::kVerifiedLightGroups.size(); ++i) {
        const auto& grp = scarlett::kVerifiedLightGroups[i];
        const uint32_t ghash = grp.hash;
        p.rows.push_back(make_toggle(
            grp.display_name,
            grp.description,
            vst.light_group_overrides[i],
            [this, i, ghash](bool v) {
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    vehicle_.light_group_overrides[i] = v;
                }
                enqueue([this, i, ghash, v]() {
                    auto& ext = runtime_ext(this);
                    const auto veh = get_player_vehicle(get_player_ped());
                    if (!veh.valid()) { notify("Not in a vehicle"); return; }
                    inv_.call<void>(natives::hash::SET_LIGHTS_STATE, veh, ghash, v,
                                    static_cast<int32_t>(0), static_cast<int32_t>(0));
                    if (!v) {
                        inv_.call<void>(natives::hash::SET_LIGHTS_TO_CONTROL_INPUT_STATE, veh, ghash, false,
                                        static_cast<int32_t>(0), static_cast<int32_t>(0));
                    }
                    const uint32_t bit = 1u << static_cast<uint32_t>(i);
                    if (v) {
                        ext.light_override_veh = veh;
                        ext.light_override_mask |= bit;
                    } else if (handles_equal(ext.light_override_veh, veh)) {
                        ext.light_override_mask &= ~bit;
                        if (ext.light_override_mask == 0u) {
                            ext.light_override_veh = {};
                        }
                    }
                });
            }));
    }

    p.rows.push_back(make_action("Release All Light Overrides",
        "Restores all overridden CVehicleECS_C1C light groups back to vehicle control input.",
        [this]() {
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                vehicle_.light_group_overrides.fill(false);
            }
            enqueue([this]() {
                auto& ext = runtime_ext(this);
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) { notify("Not in a vehicle"); return; }
                for (const auto& grp : scarlett::kVerifiedLightGroups) {
                    inv_.call<void>(natives::hash::SET_LIGHTS_STATE, veh, grp.hash, false,
                                    static_cast<int32_t>(0), static_cast<int32_t>(0));
                    inv_.call<void>(natives::hash::SET_LIGHTS_TO_CONTROL_INPUT_STATE, veh, grp.hash, false,
                                    static_cast<int32_t>(0), static_cast<int32_t>(0));
                }
                ext.light_override_veh = {};
                ext.light_override_mask = 0u;
                notify("Released all light-group overrides");
            });
        }));

    p.rows.push_back(make_section("LICENSE PLATE (8-CHAR MAX)"));

    for (const char* preset : scarlett::kPlatePresets) {
        const std::string plate_str(preset);
        p.rows.push_back(make_action(
            "Set Plate: " + plate_str,
            "Writes custom 8-char plate '" + plate_str + "' directly via 1.0.2.1 CPlateData (0x038A34C0 + 0x03D3B2B0).",
            [this, plate_str]() {
                enqueue([this, plate_str]() {
                    const auto veh = get_player_vehicle(get_player_ped());
                    if (!veh.valid()) { notify("Not in a vehicle"); return; }
                    std::string applied;
                    if (scarlett::set_vehicle_plate_text(veh, plate_str, &applied)) {
                        {
                            std::lock_guard<std::mutex> hlk(hud_mutex_);
                            diag_.license_plate_text = applied;
                        }
                        notify("License plate set to " + applied);
                    } else {
                        notify("Custom plate requires GTA VI 1.0.2.1 live runtime");
                    }
                });
            },
            plate_str));
    }

    p.rows.push_back(make_action("Reset License Plate",
        "Regenerates the vehicle's license plate text via _RESET_VEHICLE_NUMBER_PLATE_TEXT (0x03D45840).",
        [this]() {
            enqueue([this]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) { notify("Not in a vehicle"); return; }
                inv_.call<void>(natives::hash::RESET_VEHICLE_NUMBER_PLATE_TEXT, veh);
                std::string refreshed;
                (void)scarlett::read_vehicle_plate_text(veh, refreshed);
                {
                    std::lock_guard<std::mutex> hlk(hud_mutex_);
                    diag_.license_plate_text = std::move(refreshed);
                }
                notify("License plate reset");
            });
        }));

    p.rows.push_back(make_section("DIRT, ENGINE, NITROUS & DOORS"));

    p.rows.push_back(make_float_slider("Exterior Dirt Level",
        "Sets exterior dirt level (0.00 spotless to 1.00 max) via SET_VEHICLE_DIRT_LEVEL.",
        vst.dirt_level, 0.0f, 1.0f, 0.05f, "%.2f",
        [this](float v) {
            const float clamped = sanitize_unit_float(v, 0.0f);
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                vehicle_.dirt_level = clamped;
                if (clamped > 0.01f) {
                    vehicle_.auto_clean = false;
                }
            }
            enqueue([this, clamped]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (veh.valid()) {
                    inv_.call<void>(natives::hash::SET_VEHICLE_DIRT_LEVEL, veh, clamped);
                }
            });
        }));

    p.rows.push_back(make_float_slider("Interior Dirt Level",
        "Sets cabin interior dirt level (0.00 spotless to 1.00 max) via _SET_INTERIOR_DIRT_LEVEL.",
        vst.interior_dirt_level, 0.0f, 1.0f, 0.05f, "%.2f",
        [this](float v) {
            const float clamped = sanitize_unit_float(v, 0.0f);
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                vehicle_.interior_dirt_level = clamped;
                if (clamped > 0.01f) {
                    vehicle_.auto_clean = false;
                }
            }
            enqueue([this, clamped]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (veh.valid()) {
                    inv_.call<void>(natives::hash::SET_INTERIOR_DIRT_LEVEL, veh, clamped);
                }
            });
        }));

    p.rows.push_back(make_action("Deep Wash (Exterior + Interior)",
        "Clears both exterior and interior dirt (0.0) via _RESET_ALL_VEHICLE_DIRT.",
        [this]() {
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                vehicle_.dirt_level = 0.0f;
                vehicle_.interior_dirt_level = 0.0f;
            }
            enqueue([this]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) { notify("Not in a vehicle"); return; }
                inv_.call<void>(natives::hash::RESET_ALL_VEHICLE_DIRT, veh);
                inv_.call<void>(natives::hash::SET_VEHICLE_DIRT_LEVEL, veh, 0.0f);
                inv_.call<void>(natives::hash::SET_INTERIOR_DIRT_LEVEL, veh, 0.0f);
                notify("Deep washed exterior & interior");
            });
        }));

    p.rows.push_back(make_action("Max Dirt (Exterior + Interior)",
        "Applies maximum normalized dirt (1.0) to exterior & cabin via SET_VEHICLE_DIRT_LEVEL.",
        [this]() {
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                vehicle_.dirt_level = 1.0f;
                vehicle_.interior_dirt_level = 1.0f;
                vehicle_.auto_clean = false;
            }
            enqueue([this]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) { notify("Not in a vehicle"); return; }
                inv_.call<void>(natives::hash::SET_VEHICLE_DIRT_LEVEL, veh, 1.0f);
                inv_.call<void>(natives::hash::SET_INTERIOR_DIRT_LEVEL, veh, 1.0f);
                notify("Applied max dirt (1.00)");
            });
        }));

    p.rows.push_back(make_float_slider("Engine Health",
        "Sets normalized engine health (0.00 = destroyed, 1.00 = pristine) via SET_VEHICLE_ENGINE_HEALTH.",
        vst.engine_health, 0.0f, 1.0f, 0.05f, "%.2f",
        [this](float v) {
            const float clamped = sanitize_unit_float(v, 1.0f);
            { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.engine_health = clamped; }
            enqueue([this, clamped]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (veh.valid()) {
                    inv_.call<void>(natives::hash::SET_VEHICLE_ENGINE_HEALTH, veh, clamped);
                }
            });
        }));

    p.rows.push_back(make_action("Enable Nitrous Capacity (Any Vehicle)",
        "Overrides nitrous tank capacity via _OVERRIDE_NITROUS_CAPACITY and fills to 100%.",
        [this]() {
            enqueue([this]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) { notify("Not in a vehicle"); return; }
                inv_.call<void>(natives::hash::OVERRIDE_NITROUS_CAPACITY, veh, 100.0f);
                inv_.call<void>(natives::hash::SET_NITROUS_LEVEL, veh, 1.0f);
                const bool has_nos = inv_.call<bool>(natives::hash::HAS_NITROUS, veh);
                notify(has_nos ? "Nitrous capacity enabled & filled (100%)" : "Nitrous capacity override sent");
            });
        }));

    p.rows.push_back(make_action("Inspect Fuel & Nitrous",
        "Reads live CVehicleECS_C12 fuel capacity/level and nitrous status.",
        [this]() {
            enqueue([this]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) { notify("Not in a vehicle"); return; }
                float fuel_cap = 0.0f;
                float fuel_lvl = 0.0f;
                inv_.call<void>(natives::hash::GET_VEHICLE_PETROL_CAPACITY_AND_LEVEL, veh, &fuel_cap, &fuel_lvl);
                const bool has_nos = inv_.call<bool>(natives::hash::HAS_NITROUS, veh);
                const bool nos_active = inv_.call<bool>(natives::hash::IS_NITROUS_ACTIVE, veh);
                char buf[128]{};
                std::snprintf(buf, sizeof(buf), "Fuel: %.1f/%.1f | Nitrous: %s (%s)",
                              static_cast<double>(fuel_lvl), static_cast<double>(fuel_cap),
                              has_nos ? "INSTALLED" : "NONE",
                              nos_active ? "BOOSTING" : "IDLE");
                notify(buf);
            });
        }));

    p.rows.push_back(make_action("Inspect Vehicle Doors (0..5)",
        "Queries GET_NUMBER_OF_VEHICLE_DOORS and _DOES_VEHICLE_HAVE_DOOR / IS_VEHICLE_DOOR_DAMAGED (0..5).",
        [this]() {
            enqueue([this]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) { notify("Not in a vehicle"); return; }
                const int32_t count = inv_.call<int32_t>(natives::hash::GET_NUMBER_OF_VEHICLE_DOORS, veh);
                int32_t present = 0;
                int32_t damaged = 0;
                for (int32_t door = 0; door < 6; ++door) {
                    if (inv_.call<bool>(natives::hash::DOES_VEHICLE_HAVE_DOOR, veh, door)) {
                        ++present;
                        if (inv_.call<bool>(natives::hash::IS_VEHICLE_DOOR_DAMAGED, veh, door)) {
                            ++damaged;
                        }
                    }
                }
                char buf[96]{};
                std::snprintf(buf, sizeof(buf), "Doors: %d total (%d script slots, %d damaged)",
                              count, present, damaged);
                notify(buf);
            });
        }));

    return p;
}

MenuRow Trainer::make_vehicle_spawn_row(const std::string& model, const std::string& display, bool is_fav) {
    MenuRow r = make_action(
        display,
        "Spawn '" + model + "' via Scarlett async spawner. Left/Right, F7, or Gamepad X stars/unstars.",
        [this, model, display]() {
            enqueue([this, model, display]() {
                begin_vehicle_spawn(model, display);
            });
        },
        model);
    r.starred = is_fav;
    r.on_secondary = [this, model, display]() {
        bool now_fav = false;
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            now_fav = favorites_.toggle_favorite(model);
        }
        save_favorites();
        notify(now_fav ? ("Starred " + display) : ("Unstarred " + display));
    };
    return r;
}

MenuPage Trainer::build_vehicle_spawner_page() {
    std::vector<std::string> favs;
    size_t preset_count = 0u;
    size_t recent_count = 0u;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        favs = favorites_.favorites();
        preset_count = favorites_.presets().size();
        recent_count = favorites_.recent_spawns().size();
    }

    MenuPage p{};
    p.id = "veh_spawner";
    p.subtitle = "VEHICLE SPAWNER (" + std::to_string(kVehicleCatalog.size()) + ")";

    // Favorites quick-spawn right at the top of the Vehicle Spawner.
    if (!favs.empty()) {
        p.rows.push_back(make_section("FAVORITES (" + std::to_string(favs.size()) + ")"));
        constexpr size_t kMaxInlineFavs = 5u;
        const size_t inline_count = std::min(favs.size(), kMaxInlineFavs);
        for (size_t i = 0; i < inline_count; ++i) {
            const auto* entry = find_catalog_vehicle_by_model(favs[i]);
            const std::string model = entry ? std::string(entry->model) : favs[i];
            const std::string display = entry ? std::string(entry->display) : favs[i];
            p.rows.push_back(make_vehicle_spawn_row(model, display, true));
        }
        p.rows.push_back(make_submenu(
            "Manage Favorites (" + std::to_string(favs.size()) + ")",
            "View all starred vehicles, star current vehicle, or clear favorites (favorites.json).",
            "veh_favorites"));
    } else {
        p.rows.push_back(make_submenu(
            "Favorite Vehicles (0)",
            "Star vehicles with Left/Right, F7, or Gamepad X to pin them here (favorites.json).",
            "veh_favorites"));
    }

    p.rows.push_back(make_submenu(
        "Recently Spawned Vehicles (" + std::to_string(recent_count) + ")",
        "Instant 1-click respawn for your last 10 spawned vehicles.",
        "veh_recent"));

    p.rows.push_back(make_submenu(
        "Quick Search & Filter",
        "Filter all " + std::to_string(kVehicleCatalog.size()) + " vehicles by first letter, brand/make, type, or favorites.",
        "veh_search"));

    p.rows.push_back(make_submenu(
        "Custom Vehicle Presets (" + std::to_string(preset_count) + ")",
        "Save and spawn custom vehicle setups (god mode, tyres, nitrous, top speed, lights).",
        "veh_presets"));

    p.rows.push_back(make_section("VEHICLE CLASSES (" + std::to_string(kVehicleCatalog.size()) + ")"));
    for (const auto& cat : kVehicleCategories) {
        p.rows.push_back(make_submenu(
            std::string(cat.label) + " (" + std::to_string(cat.count) + ")",
            std::to_string(cat.count) + " " + cat.description,
            cat.id));
    }
    return p;
}

MenuPage Trainer::build_vehicle_favorites_page() {
    std::vector<std::string> favs;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        favs = favorites_.favorites();
    }

    MenuPage p{};
    p.id = "veh_favorites";
    p.subtitle = "FAVORITE VEHICLES";

    p.rows.push_back(make_action(
        "Star / Unstar Current Vehicle",
        "Reads your current vehicle model (GET_ENTITY_MODEL) and toggles it in favorites.json.",
        [this]() {
            enqueue([this]() {
                const auto veh = get_player_vehicle(get_player_ped());
                const VehicleEntry* entry = nullptr;
                if (veh.valid()) {
                    const uint64_t mhash = inv_.call<uint64_t>(natives::hash::GET_ENTITY_MODEL, veh);
                    entry = find_catalog_vehicle_by_hash(mhash);
                }
                if (!entry) {
                    std::string fallback_model;
                    {
                        std::lock_guard<std::mutex> lk(state_mutex_);
                        fallback_model = last_spawned_model_;
                    }
                    entry = find_catalog_vehicle_by_model(fallback_model);
                }
                if (!entry) {
                    notify("Enter or spawn a catalog vehicle first");
                    return;
                }
                bool now_fav = false;
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    now_fav = favorites_.toggle_favorite(entry->model);
                }
                save_favorites();
                notify(std::string(now_fav ? "Starred " : "Unstarred ") + entry->display);
            });
        }));

    if (!favs.empty()) {
        p.rows.push_back(make_section("STARRED VEHICLES (" + std::to_string(favs.size()) + ")"));
        for (const auto& model_key : favs) {
            const auto* entry = find_catalog_vehicle_by_model(model_key);
            const std::string model = entry ? std::string(entry->model) : model_key;
            const std::string display = entry ? std::string(entry->display) : model_key;
            p.rows.push_back(make_vehicle_spawn_row(model, display, true));
        }

        p.rows.push_back(make_section("MANAGE"));
        p.rows.push_back(make_action(
            "Clear All Favorites",
            "Removes all starred vehicles from favorites.json.",
            [this]() {
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    favorites_.clear_favorites();
                }
                save_favorites();
                notify("Cleared all favorite vehicles");
            }));
    }

    return p;
}

MenuPage Trainer::build_vehicle_recent_page() {
    std::vector<RecentVehicleEntry> recent;
    VehicleFavoritesStore fav_snapshot{};
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        recent = favorites_.recent_spawns();
        fav_snapshot = favorites_;
    }

    MenuPage p{};
    p.id = "veh_recent";
    p.subtitle = "RECENTLY SPAWNED (" + std::to_string(recent.size()) + "/10)";

    if (recent.empty()) {
        p.rows.push_back(make_section("NO RECENT SPAWNS YET"));
        p.rows.push_back(make_submenu(
            "Open Vehicle Spawner",
            "Spawn any vehicle to add it to your last-10 instant respawn history.",
            "veh_spawner"));
        return p;
    }

    p.rows.push_back(make_section("LAST " + std::to_string(recent.size()) + " SPAWNED VEHICLES"));
    for (const auto& item : recent) {
        const auto* entry = find_catalog_vehicle_by_model(item.model);
        const std::string model = entry ? std::string(entry->model) : item.model;
        const std::string display = entry ? std::string(entry->display) : item.display_name;
        const bool is_fav = fav_snapshot.is_favorite(model);
        p.rows.push_back(make_vehicle_spawn_row(model, display, is_fav));
    }

    p.rows.push_back(make_section("MANAGE"));
    p.rows.push_back(make_action(
        "Clear Recent Spawn History",
        "Clears the list of recently spawned vehicles.",
        [this]() {
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                favorites_.clear_recent_spawns();
            }
            save_favorites();
            notify("Cleared recent vehicle history");
        }));

    return p;
}

MenuPage Trainer::build_vehicle_search_page() {
    VehicleSearchFilter filter{};
    VehicleFavoritesStore fav_snapshot{};
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        filter = vehicle_search_;
        fav_snapshot = favorites_;
    }

    MenuPage p{};
    p.id = "veh_search";
    p.subtitle = "VEHICLE SEARCH & FILTER";

    std::vector<std::string> letter_opts(kVehicleLetterChoices.begin(), kVehicleLetterChoices.end());
    p.rows.push_back(make_choice(
        "Letter Filter",
        "Filter vehicles by first letter of model or display name.",
        std::move(letter_opts), filter.letter_index,
        [this](int idx) {
            std::lock_guard<std::mutex> lk(state_mutex_);
            vehicle_search_.letter_index = std::clamp(idx, 0, static_cast<int>(kVehicleLetterChoices.size()) - 1);
        }));

    std::vector<std::string> brand_opts(kVehicleBrandChoices.begin(), kVehicleBrandChoices.end());
    p.rows.push_back(make_choice(
        "Brand / Make",
        "Filter vehicles by manufacturer or brand keyword.",
        std::move(brand_opts), filter.brand_index,
        [this](int idx) {
            std::lock_guard<std::mutex> lk(state_mutex_);
            vehicle_search_.brand_index = std::clamp(idx, 0, static_cast<int>(kVehicleBrandChoices.size()) - 1);
        }));

    std::vector<std::string> domain_opts(kVehicleDomainChoices.begin(), kVehicleDomainChoices.end());
    p.rows.push_back(make_choice(
        "Vehicle Type",
        "Filter by vehicle domain (Favorites, Street, Off-Road, Air, Water, Utility, Military).",
        std::move(domain_opts), filter.domain_index,
        [this](int idx) {
            std::lock_guard<std::mutex> lk(state_mutex_);
            vehicle_search_.domain_index = std::clamp(idx, 0, static_cast<int>(kVehicleDomainChoices.size()) - 1);
        }));

    if (!filter.is_default()) {
        p.rows.push_back(make_action(
            "Reset All Filters",
            "Clears Letter, Brand, and Type filters back to All.",
            [this]() {
                std::lock_guard<std::mutex> lk(state_mutex_);
                vehicle_search_.reset();
            }));
    }

    std::vector<const VehicleEntry*> matches;
    matches.reserve(kVehicleCatalog.size());
    for (const auto& entry : kVehicleCatalog) {
        const bool is_fav = fav_snapshot.is_favorite(entry.model);
        if (vehicle_matches_filter(entry.model, entry.display, entry.category, is_fav, filter)) {
            matches.push_back(&entry);
        }
    }

    p.rows.push_back(make_section("MATCHES (" + std::to_string(matches.size()) + ")"));
    for (const auto* entry : matches) {
        const bool is_fav = fav_snapshot.is_favorite(entry->model);
        p.rows.push_back(make_vehicle_spawn_row(entry->model, entry->display, is_fav));
    }

    return p;
}

MenuPage Trainer::build_vehicle_presets_page() {
    std::vector<VehiclePreset> custom_presets;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        custom_presets = favorites_.presets();
    }

    MenuPage p{};
    p.id = "veh_presets";
    p.subtitle = "VEHICLE PRESETS";

    p.rows.push_back(make_action(
        "Save Current Vehicle as Preset",
        "Saves your current vehicle model + godmode, tyres, nitrous, top speed, and headlight mode to favorites.json.",
        [this]() {
            enqueue([this]() {
                const auto veh = get_player_vehicle(get_player_ped());
                const VehicleEntry* entry = nullptr;
                if (veh.valid()) {
                    const uint64_t mhash = inv_.call<uint64_t>(natives::hash::GET_ENTITY_MODEL, veh);
                    entry = find_catalog_vehicle_by_hash(mhash);
                }
                if (!entry) {
                    std::string fallback_model;
                    {
                        std::lock_guard<std::mutex> lk(state_mutex_);
                        fallback_model = last_spawned_model_;
                    }
                    entry = find_catalog_vehicle_by_model(fallback_model);
                }
                if (!entry) {
                    notify("Enter or spawn a catalog vehicle first");
                    return;
                }

                VehiclePreset pr{};
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    const size_t idx = favorites_.presets().size() + 1u;
                    char namebuf[96]{};
                    std::snprintf(namebuf, sizeof(namebuf), "Preset #%zu (%s)", idx, entry->display);
                    pr.name = namebuf;
                    pr.model = entry->model;
                    pr.display_name = entry->display;
                    pr.god_mode = vehicle_.god_mode || vehicle_.spawn_godmode;
                    pr.bulletproof_tyres = vehicle_.bulletproof_tyres || vehicle_.spawn_godmode;
                    pr.nitrous = vehicle_.infinite_nitrous;
                    pr.top_speed_mult = vehicle_.top_speed_mult;
                    pr.lights_mode = (vehicle_.lights_mode == 2 && vehicle_.fullbeam) ? 3 : vehicle_.lights_mode;
                    pr.clean = true;
                    favorites_.add_preset(pr);
                }
                save_favorites();
                notify("Saved " + pr.name);
            });
        }));

    if (!custom_presets.empty()) {
        p.rows.push_back(make_section("CUSTOM PRESETS (" + std::to_string(custom_presets.size()) + ")"));
        for (const auto& pr : custom_presets) {
            p.rows.push_back(make_action(
                pr.name,
                "Spawn preset: " + describe_vehicle_preset(pr),
                [this, pr]() {
                    enqueue([this, pr]() {
                        begin_vehicle_spawn(pr.model, pr.name, pr);
                    });
                },
                pr.model));
        }
        p.rows.push_back(make_action(
            "Delete Last Custom Preset",
            "Removes the most recently saved custom vehicle preset.",
            [this]() {
                std::string removed;
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    (void)favorites_.remove_last_preset(&removed);
                }
                if (!removed.empty()) {
                    save_favorites();
                    notify("Deleted " + removed);
                }
            }));
    }

    p.rows.push_back(make_section("FEATURED PRESETS"));
    for (const auto& pr : built_in_vehicle_presets()) {
        p.rows.push_back(make_action(
            pr.name,
            "Spawn verified preset: " + describe_vehicle_preset(pr),
            [this, pr]() {
                enqueue([this, pr]() {
                    begin_vehicle_spawn(pr.model, pr.name, pr);
                });
            },
            pr.model));
    }

    return p;
}

MenuPage Trainer::build_vehicle_category_page(const std::string& category_id) {
    VehicleFavoritesStore fav_snapshot{};
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        fav_snapshot = favorites_;
    }

    MenuPage p{};
    p.id = category_id;
    const auto* cat = find_vehicle_category(category_id);
    p.subtitle = cat ? cat->subtitle : "VEHICLES";
    p.searchable = true;

    for (const auto& entry : kVehicleCatalog) {
        if (category_id == entry.category) {
            const bool is_fav = fav_snapshot.is_favorite(entry.model);
            p.rows.push_back(make_vehicle_spawn_row(entry.model, entry.display, is_fav));
        }
    }
    return p;
}

MenuPage Trainer::build_vehicle_spawn_opts_page() {
    VehicleState vst{};
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        vst = vehicle_;
    }

    MenuPage p{};
    p.id = "veh_spawn_opts";
    p.subtitle = "SPAWN OPTIONS";

    p.rows.push_back(make_toggle("Auto-Warp Into Spawned Vehicle", "Automatically warp into the driver seat of spawned vehicles.",
        vst.spawn_inside, [this](bool v) { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.spawn_inside = v; }));

    p.rows.push_back(make_toggle("Spawn Upgraded / Pit-Stopped", "Repairs chassis/tyres, washes dirt/mud, adds bulletproof tyres, and refills fuel & nitrous on spawn.",
        vst.spawn_upgraded, [this](bool v) { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.spawn_upgraded = v; }));

    p.rows.push_back(make_toggle("Delete Previous Spawned Vehicle", "Removes the previously spawned vehicle when spawning a new one.",
        vst.delete_previous_spawn, [this](bool v) { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.delete_previous_spawn = v; }));

    p.rows.push_back(make_toggle("Unlock & Clear Hotwire", "Automatically unlocks doors and disables hotwire lock on spawn.",
        vst.unlock_on_spawn, [this](bool v) { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.unlock_on_spawn = v; }));

    p.rows.push_back(make_toggle("Spawn Godmode", "Makes newly spawned vehicles invincible with bulletproof tyres.",
        vst.spawn_godmode, [this](bool v) { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.spawn_godmode = v; }));

    p.rows.push_back(make_toggle("Tag Spawned Vehicles on Minimap",
        "Attaches a minimap blip to newly spawned vehicles (MAP::BLIP_ADD_FOR_ENTITY). Auto-cleans on delete, toggle OFF, or unload.",
        vst.tag_spawned_vehicles_blip,
        [this](bool v) { set_tag_spawned_vehicles_blip(v); }));

    return p;
}

MenuPage Trainer::build_weapon_page() {
    WeaponState wst{};
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        wst = weapon_;
    }

    MenuPage p{};
    p.id = "weapon";
    p.subtitle = "WEAPON MENU";

    p.rows.push_back(make_section("WEAPONS & INVENTORY"));

    p.rows.push_back(make_submenu("Acquire / Equip Weapon", "Acquire or equip individual verified GTA VI weapons (respects inventory slots).", "weap_give"));

    {
        std::size_t saved_count = 0u;
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            saved_count = saved_weapon_loadout_.size();
        }
        MenuRow lo_sub = make_submenu(
            "Weapon Loadout Presets",
            "1-click verified GTA VI 1.0.2.1 weapon loadouts (Street Starter, Tactical SWAT, Heavy Firepower, Stealth Ops) + Save/Apply Current Loadout.",
            "weap_loadouts");
        lo_sub.right_text = saved_count > 0u
            ? ("4 + Saved (" + std::to_string(saved_count) + ")")
            : "4 Presets";
        p.rows.push_back(std::move(lo_sub));
    }

    p.rows.push_back(make_section("WEAPON KITS"));

    for (std::size_t ki = 0u; ki < kCuratedWeaponKits.size(); ++ki) {
        const auto& kit = kCuratedWeaponKits[ki];
        p.rows.push_back(make_action(
            kit.name,
            kit.description,
            [this, ki]() {
                enqueue([this, ki]() {
                    const auto ped = get_player_ped();
                    if (!ped.valid()) return;
                    begin_weapon_kit(ped, ki);
                });
            },
            kit.badge));
    }

    p.rows.push_back(make_action(
        "Refill All Ammo",
        "Refills ammunition across all carried verified weapons and restores your active weapon.",
        [this]() {
            enqueue([this]() {
                const auto ped = get_player_ped();
                if (!ped.valid()) return;
                refill_all_weapon_ammo(ped);
            });
        }));

    p.rows.push_back(make_section("INVENTORY SLOTS"));

    const int clamped_longarm = std::clamp(wst.longarm_carry_limit, kMinLongarmCarryLimit, kMaxLongarmCarryLimit);
    p.rows.push_back(make_int_slider("Longarm Carry Limit",
        "Raises protagonist longarm slot cap [2..50] via INVENTORY::_SET_LONGARM_CARRY_LIMIT (default 2, hard-clamped at 50).",
        clamped_longarm, kMinLongarmCarryLimit, kMaxLongarmCarryLimit, 1,
        [this](int v) {
            const int next = std::clamp(v, kMinLongarmCarryLimit, kMaxLongarmCarryLimit);
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                weapon_.longarm_carry_limit = next;
            }
            maybe_auto_save_profile();
            enqueue([this, next]() {
                auto& ext = runtime_ext(this);
                const auto ped = get_player_ped();
                int32_t inv_id = -1;
                if (apply_longarm_carry_limit_for_ped(inv_, ped, next, inv_id)) {
                    ext.longarm_limit_inv_id = inv_id;
                    ext.longarm_limit_applied = next;
                    longarm_limit_modified_ = (next != kMinLongarmCarryLimit);
                    notify("Longarm Carry Limit: " + std::to_string(next));
                } else {
                    notify("Longarm Carry Limit unavailable (no player inventory)");
                }
            });
        },
        {},
        clamped_longarm == kMinLongarmCarryLimit ? "2 (Default)" : std::to_string(clamped_longarm)));

    p.rows.push_back(make_section("COMBAT CHEATS & DAMAGE"));

    p.rows.push_back(make_toggle("Infinite Ammo",
        "Keeps reserve ammo infinite across all weapons via WEAPON::_SET_PED_INFINITE_AMMO_ALL.",
        wst.infinite_ammo,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); weapon_.infinite_ammo = v; }
            maybe_auto_save_toggles();
            notify(v ? "Infinite Ammo ON" : "Infinite Ammo OFF");
        }));

    p.rows.push_back(make_toggle("No Reload / Infinite Clip",
        "Eliminates reloading via WEAPON::_SET_PED_INFINITE_AMMO_CLIP (clip + CombatAttribute 0x6B).",
        wst.no_reload,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); weapon_.no_reload = v; }
            notify(v ? "No Reload / Infinite Clip ON" : "No Reload / Infinite Clip OFF");
        }));

    p.rows.push_back(make_toggle("Explosive Ammo",
        "Persistent explosive ammo cheat via PLAYER::_SET_EXPLOSIVE_AMMO_CHEAT (CPlayerInfo+0x10A bit 0).",
        wst.explosive_ammo,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); weapon_.explosive_ammo = v; }
            enqueue([this, v]() {
                const int32_t pid = inv_.call<int32_t>(natives::hash::PLAYER_ID);
                inv_.call<void>(natives::hash::SET_EXPLOSIVE_AMMO_CHEAT, pid, v);
                prev_explosive_ammo_ = v;
            });
            notify(v ? "Explosive Ammo ON" : "Explosive Ammo OFF");
        }));

    p.rows.push_back(make_toggle("Fire Ammo",
        "Persistent fire ammo cheat via PLAYER::_SET_FORCE_PLAYER_CHEAT_FLAG (CPlayerInfo+0x10A bit 1).",
        wst.fire_ammo,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); weapon_.fire_ammo = v; }
            enqueue([this, v]() {
                const int32_t pid = inv_.call<int32_t>(natives::hash::PLAYER_ID);
                inv_.call<void>(natives::hash::SET_FORCE_PLAYER_CHEAT_FLAG, pid, v);
                prev_fire_ammo_ = v;
            });
            notify(v ? "Fire Ammo ON" : "Fire Ammo OFF");
        }));

    p.rows.push_back(make_toggle("One-Hit Kill",
        "Scales outgoing damage 100x across damage types 0..18 via PED::_SET_DAMAGE_MODIFIER_FOR_DAMAGE_TYPE.",
        wst.one_hit_kill,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); weapon_.one_hit_kill = v; }
            notify(v ? "One-Hit Kill ON (100x Outgoing)" : "One-Hit Kill OFF");
        }));

    p.rows.push_back(make_float_slider("Damage Multiplier",
        "Scales outgoing damage across damage types 0..18 via PED::_SET_DAMAGE_MODIFIER_FOR_DAMAGE_TYPE.",
        sanitize_damage_mult(wst.damage_mult), 0.5f, 25.0f, 0.5f, "%.1fx",
        [this](float v) {
            const float safe = std::isfinite(v) ? std::clamp(v, 0.5f, 25.0f) : 1.0f;
            bool ohk = false;
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                weapon_.damage_mult = safe;
                ohk = weapon_.one_hit_kill;
            }
            char buf[64]{};
            std::snprintf(buf, sizeof(buf),
                          ohk ? "Damage Multiplier: %.1fx (One-Hit Kill ON)" : "Damage Multiplier: %.1fx",
                          static_cast<double>(safe));
            notify(buf);
        }));

    p.rows.push_back(make_section("FUN GUNS & SPECIAL AMMO"));

    p.rows.push_back(make_toggle("Teleport Gun", "Teleports you to where your weapon shots land.", wst.teleport_gun,
        [this](bool v) { std::lock_guard<std::mutex> lk(state_mutex_); weapon_.teleport_gun = v; }));

    p.rows.push_back(make_toggle("Delete Gun", "Safely deletes any world entity you shoot (excludes player & current vehicle).", wst.delete_gun,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); weapon_.delete_gun = v; }
            notify(v ? "Delete Gun ON" : "Delete Gun OFF");
        }));

    p.rows.push_back(make_toggle("Vehicle Cannon", "Launches a spawned vehicle forward along your aim whenever you shoot.", wst.vehicle_cannon,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); weapon_.vehicle_cannon = v; }
            notify(v ? "Vehicle Cannon ON" : "Vehicle Cannon OFF");
        }));

    p.rows.push_back(make_choice("Vehicle Cannon Ammo",
        "Selects which verified 1.0.2.1 vehicle model the Vehicle Cannon fires.",
        {"Declasse Akane", "Bravado Banshee", "Progen Emerus", "Pfister Comet S2", "Coquette D10", "Truffade Thrax"},
        std::clamp(wst.vehicle_cannon_model_idx, 0, 5),
        [this](int idx) {
            set_vehicle_cannon_model_index(idx);
        }));

    p.rows.push_back(make_toggle("Launch / Gravity Gun", "Launches any aimed vehicle, ped, or prop skyward when shot.", wst.launch_gun,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); weapon_.launch_gun = v; }
            notify(v ? "Launch Gun ON" : "Launch Gun OFF");
        }));

    {
        CarryState cst{};
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            cst = carry_;
        }
        MenuRow carry_sub = make_submenu(
            "Carry / Gravity Hold",
            "Telekinetically pick up, float, drop gently, or throw the nearest NPC or vehicle (15-80 m/s).",
            "world_carry");
        if (cst.active) {
            carry_sub.right_text = cst.is_vehicle ? "HOLDING VEH" : "HOLDING NPC";
        }
        p.rows.push_back(std::move(carry_sub));
    }

    p.rows.push_back(make_toggle("Explosion Gun", "Detonates an explosion at your weapon impact point.", wst.explosion_gun,
        [this](bool v) { std::lock_guard<std::mutex> lk(state_mutex_); weapon_.explosion_gun = v; }));

    p.rows.push_back(make_toggle("Airstrike Gun", "Drops a 5-blast cluster around your weapon impact point.", wst.airstrike_gun,
        [this](bool v) { std::lock_guard<std::mutex> lk(state_mutex_); weapon_.airstrike_gun = v; }));

    const int clamped_exp = std::clamp(wst.explosion_type, 0, kExplosionTagMax);
    const std::string exp_label = format_explosion_tag_label(clamped_exp);

    p.rows.push_back(make_int_slider("Explosion Type",
        "Verified 1.0.2.1 eExplosionTag (0-67) for Explosion Gun, Airstrike Gun, and World blast.",
        clamped_exp, 0, kExplosionTagMax, 1,
        [this](int v) {
            const int next = std::clamp(v, 0, kExplosionTagMax);
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                weapon_.explosion_type = next;
            }
            notify("Explosion: " + format_explosion_tag_label(next));
        },
        {},
        exp_label));

    p.rows.push_back(make_action("Detonate Explosion Ahead",
        "Triggers the selected 1.0.2.1 eExplosionTag 12m ahead via 7-cell FIRE::ADD_EXPLOSION.",
        [this]() {
            enqueue([this]() {
                const auto ped = get_player_ped();
                if (!ped.valid()) return;
                int exp_id = kExplosionTagDefault;
                { std::lock_guard<std::mutex> lk(state_mutex_); exp_id = std::clamp(weapon_.explosion_type, 0, kExplosionTagMax); }
                const auto pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, ped, true);
                const auto fwd = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_FORWARD_VECTOR, ped);
                const vise::Vec3 pt{pos.x + fwd.x * 12.0f, pos.y + fwd.y * 12.0f, pos.z + 0.5f};
                inv_.call<void>(natives::hash::ADD_EXPLOSION,
                                pt, static_cast<int32_t>(exp_id), 1.0f, true, false, 0.4f);
                notify("Detonated: " + format_explosion_tag_label(exp_id));
            });
        },
        exp_label));

    p.rows.push_back(make_action("Refill Current Ammo", "Refills ammunition in your equipped weapon.",
        [this]() {
            enqueue([this]() {
                const auto ped = get_player_ped();
                if (ped.valid()) {
                    inv_.call<bool>(natives::hash::REFILL_CURRENT_WEAPON_AMMO, ped);
                    notify("Current weapon ammo refilled");
                }
            });
        }));

    p.rows.push_back(make_action("Remove All Weapons", "Clears all carried weapon categories (Class 1, Shortarms, Longarms).",
        [this]() {
            enqueue([this]() {
                const auto ped = get_player_ped();
                if (ped.valid()) {
                    for (int32_t carry_class = 1; carry_class <= 3; ++carry_class) {
                        inv_.call<void>(natives::hash::REMOVE_ALL_PED_WEAPONS_OF_CATEGORY, ped, carry_class);
                    }
                    notify("All weapons removed");
                }
            });
        }));

    return p;
}

MenuPage Trainer::build_weapon_loadouts_page() {
    bool clear_existing = true;
    std::size_t saved_count = 0u;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        clear_existing = weapon_.loadout_clear_existing;
        saved_count = saved_weapon_loadout_.size();
    }

    MenuPage p{};
    p.id = "weap_loadouts";
    p.subtitle = "WEAPON LOADOUT PRESETS";

    p.rows.push_back(make_section("1-CLICK WEAPON LOADOUTS"));
    for (std::size_t pi = 0u; pi < kWeaponLoadoutPresets.size(); ++pi) {
        const auto& preset = kWeaponLoadoutPresets[pi];
        p.rows.push_back(make_action(
            preset.name,
            preset.description,
            [this, pi]() {
                enqueue([this, pi]() {
                    const auto ped = get_player_ped();
                    if (!ped.valid()) return;
                    begin_weapon_loadout_preset(ped, pi);
                });
            },
            preset.badge));
    }

    p.rows.push_back(make_section("CUSTOM WEAPON LOADOUT"));

    p.rows.push_back(make_action(
        "Save Current Loadout",
        "Captures up to 6 currently carried verified 1.0.2.1 weapons for 1-click re-equip.",
        [this]() {
            enqueue([this]() {
                const auto ped = get_player_ped();
                if (!ped.valid()) return;
                save_current_weapon_loadout(ped);
            });
        },
        saved_count > 0u ? (std::to_string(saved_count) + " Saved") : "None"));

    p.rows.push_back(make_action(
        "Apply Saved Loadout",
        "Equips your previously captured custom weapon loadout with full ammo.",
        [this]() {
            enqueue([this]() {
                const auto ped = get_player_ped();
                if (!ped.valid()) return;
                apply_saved_weapon_loadout(ped);
            });
        },
        saved_count > 0u ? (std::to_string(saved_count) + " Weapons") : "Empty"));

    p.rows.push_back(make_action(
        "Clear Saved Loadout",
        "Clears the saved custom weapon loadout slot.",
        [this]() {
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                saved_weapon_loadout_.clear();
                saved_weapon_loadout_active_ = 0u;
            }
            notify("Saved weapon loadout cleared");
        }));

    p.rows.push_back(make_section("OPTIONS"));
    p.rows.push_back(make_toggle(
        "Clear Existing Slots Before Loadout",
        "Removes existing carried weapons cleanly before applying a loadout preset so slots never drop weapons.",
        clear_existing,
        [this](bool v) {
            std::lock_guard<std::mutex> lk(state_mutex_);
            weapon_.loadout_clear_existing = v;
        }));

    return p;
}

MenuPage Trainer::build_weapon_give_page() {
    MenuPage p{};
    p.id = "weap_give";
    p.subtitle = "ACQUIRE / EQUIP (106)";

    p.rows.push_back(make_section("SELECT ONE WEAPON AT A TIME"));
    p.rows.push_back(make_submenu("Pistols (8)",                   "8 verified pistols.",                      "weap_cat_pistols"));
    p.rows.push_back(make_submenu("Revolvers (5)",                 "5 verified revolvers.",                    "weap_cat_revolvers"));
    p.rows.push_back(make_submenu("SMGs (8)",                      "8 verified submachine guns.",              "weap_cat_smgs"));
    p.rows.push_back(make_submenu("Shotguns (11)",                 "11 verified shotguns.",                    "weap_cat_shotguns"));
    p.rows.push_back(make_submenu("Assault & Tactical Rifles (11)","6 assault rifles + 5 tactical rifles.",    "weap_cat_rifles"));
    p.rows.push_back(make_submenu("Snipers (5)",                   "5 verified sniper rifles.",                "weap_cat_snipers"));
    p.rows.push_back(make_submenu("Heavy, LMGs & Launchers (8)",   "LMGs, launchers, flare & stun guns.",      "weap_cat_heavy"));
    p.rows.push_back(make_submenu("Explosives (4)",                "Grenades, molotovs, sticky bombs.",        "weap_cat_explosives"));
    p.rows.push_back(make_submenu("Melee (28)",                    "Knives, bats, hammers, machetes, tools.",  "weap_cat_melee"));
    p.rows.push_back(make_submenu("Tools & Sports (18)",           "Camera, binoculars, fishing rod, sports.", "weap_cat_tools_sports"));

    return p;
}

MenuPage Trainer::build_weapon_category_page(const std::string& category_id) {
    MenuPage p{};
    p.id = category_id;
    p.searchable = true;
    if      (category_id == "weap_cat_pistols")     p.subtitle = "PISTOLS";
    else if (category_id == "weap_cat_revolvers")   p.subtitle = "REVOLVERS";
    else if (category_id == "weap_cat_smgs")        p.subtitle = "SMGS";
    else if (category_id == "weap_cat_shotguns")    p.subtitle = "SHOTGUNS";
    else if (category_id == "weap_cat_rifles")      p.subtitle = "ASSAULT & TACTICAL";
    else if (category_id == "weap_cat_snipers")     p.subtitle = "SNIPERS";
    else if (category_id == "weap_cat_heavy")       p.subtitle = "HEAVY & LAUNCHERS";
    else if (category_id == "weap_cat_explosives")  p.subtitle = "EXPLOSIVES";
    else if (category_id == "weap_cat_melee")       p.subtitle = "MELEE";
    else                                            p.subtitle = "TOOLS & SPORTS";

    for (const auto& entry : kWeaponCatalog) {
        if (category_id != entry.category) {
            continue;
        }
        const uint32_t key = entry.key;
        const uint32_t ammo = entry.default_ammo;
        std::string display = entry.display;
        char hexbuf[16]{};
        std::snprintf(hexbuf, sizeof(hexbuf), "0x%08X", key);
        p.rows.push_back(make_action(
            display,
            "Acquires (or equips if owned) '" + display + "' via Scarlett inventory transaction.",
            [this, key, display, ammo]() {
                enqueue([this, key, display, ammo]() {
                    const auto ped = get_player_ped();
                    if (!ped.valid()) return;
                    begin_weapon_acquire(ped, key, display, ammo);
                });
            },
            hexbuf));
    }

    return p;
}

MenuPage Trainer::build_teleport_page() {
    TeleportState tst{};
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        tst = teleport_;
    }

    MenuPage p{};
    p.id = "teleport";
    p.subtitle = "TELEPORT MENU";

    {
        std::size_t loc_count = 0u;
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            loc_count = saved_locations_.size();
        }
        MenuRow loc_row = make_submenu(
            "Saved Locations",
            "Save and 1-click warp to custom spots persisted in %LOCALAPPDATA%\\VISE\\saved_locations.json.",
            "tp_saved_locations");
        loc_row.right_text = std::to_string(loc_count) + "/" + std::to_string(SavedLocationStore::kMaxLocations);
        p.rows.push_back(std::move(loc_row));
    }

    {
        const QuickHotkeyBindings hk = quick_hotkeys();
        const std::string wp_badge = (hk.waypoint_tp_vk != 0)
            ? std::string(quick_hotkey_vk_label(hk.waypoint_tp_vk))
            : std::string("TP");
        const std::string wp_desc = (hk.waypoint_tp_vk != 0)
            ? ("Streams collision & probes ground to your map waypoint (Quick Hotkey: " + wp_badge + ").")
            : "Streams collision & probes ground to your map waypoint (bind optional hotkey in Settings).";
        p.rows.push_back(make_action("Teleport to Waypoint", std::move(wp_desc),
            [this]() { trigger_quick_waypoint(); }, std::move(wp_badge)));
    }

    p.rows.push_back(make_action("Teleport to Nearest Road",
        "Finds the closest road node via PATH::GET_CLOSEST_VEHICLE_NODE_WITH_HEADING (16B aligned, radians) and warps cleanly.",
        [this]() {
            enqueue([this]() {
                const auto ped = get_player_ped();
                if (!ped.valid()) { notify("Local player not ready"); return; }
                teleport_to_nearest_road(ped);
            });
        },
        "ROAD"));

    p.rows.push_back(make_submenu("Quick Teleport Presets",
        "Verified 1.0.2.1 Leonida coordinates, sky overlooks, and cardinal hops.", "tp_presets"));

    p.rows.push_back(make_action("Undo Last Teleport", "Returns to your position before the most recent teleport.",
        [this]() {
            enqueue([this]() {
                bool has = false;
                vise::Vec3 prev{};
                float prev_h = 0.0f;
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    has = teleport_.has_undo;
                    prev = teleport_.undo_pos;
                    prev_h = teleport_.undo_heading;
                }
                if (!has) { notify("No previous teleport to undo"); return; }
                const auto ped = get_player_ped();
                if (!ped.valid()) return;
                teleport_entity_safe(ped, prev, prev_h, true);
                notify("Returned to previous position");
            });
        }));

    auto do_tp_forward = [this]() {
        enqueue([this]() {
            const auto ped = get_player_ped();
            if (!ped.valid()) return;
            int dist = 15;
            { std::lock_guard<std::mutex> lk(state_mutex_); dist = teleport_.forward_distance; }
            const auto target = get_move_target(ped);
            const auto pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, target, true);
            const auto fwd = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_FORWARD_VECTOR, target);
            const float hdg = inv_.call<float>(natives::hash::GET_ENTITY_HEADING, target);
            teleport_entity_safe(ped, {pos.x + fwd.x * static_cast<float>(dist),
                                       pos.y + fwd.y * static_cast<float>(dist),
                                       pos.z + 0.5f}, hdg, true);
            notify("Teleported forward " + std::to_string(dist) + "m");
        });
    };

    p.rows.push_back(make_int_slider("Teleport Forward (m)", "Left/Right adjusts distance (5-100m); Enter teleports.",
        tst.forward_distance, 5, 100, 5,
        [this](int v) { std::lock_guard<std::mutex> lk(state_mutex_); teleport_.forward_distance = v; },
        do_tp_forward));

    p.rows.push_back(make_action("Go Forward Now", "Executes forward teleport using the distance above.", do_tp_forward));

    auto do_tp_up = [this]() {
        enqueue([this]() {
            const auto ped = get_player_ped();
            if (!ped.valid()) return;
            int dist = 50;
            { std::lock_guard<std::mutex> lk(state_mutex_); dist = teleport_.up_distance; }
            const auto target = get_move_target(ped);
            const auto pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, target, true);
            const float hdg = inv_.call<float>(natives::hash::GET_ENTITY_HEADING, target);
            teleport_entity_safe(ped, {pos.x, pos.y, pos.z + static_cast<float>(dist)}, hdg, true);
            notify("Teleported up " + std::to_string(dist) + "m");
        });
    };

    p.rows.push_back(make_int_slider("Teleport Up (m)", "Left/Right adjusts height (10-500m); Enter teleports.",
        tst.up_distance, 10, 500, 10,
        [this](int v) { std::lock_guard<std::mutex> lk(state_mutex_); teleport_.up_distance = v; },
        do_tp_up));

    p.rows.push_back(make_action("Go Up Now", "Executes upward teleport using the height above.", do_tp_up));

    p.rows.push_back(make_action("Teleport to Space (4000m)", "Launches you straight to Z = 4000m above current X/Y.",
        [this]() {
            enqueue([this]() {
                const auto ped = get_player_ped();
                if (!ped.valid()) return;
                const auto target = get_move_target(ped);
                const auto pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, target, true);
                const float hdg = inv_.call<float>(natives::hash::GET_ENTITY_HEADING, target);
                teleport_entity_safe(ped, {pos.x, pos.y, 4000.0f}, hdg, true);
                notify("Welcome to 4000m!");
            });
        }));

    {
        std::size_t bm_count = 0u;
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            bm_count = settings_store_.bookmarks().size();
        }
        MenuRow bm_row = make_submenu(
            "Saved Bookmarks",
            "Save up to 64 custom Leonida teleport spots (vise-menu-settings.json) with 1.0.2.1 async streaming.",
            "tp_saved");
        bm_row.right_text = std::to_string(bm_count) + "/" + std::to_string(MenuSettingsStore::kMaxBookmarks);
        p.rows.push_back(std::move(bm_row));
    }

    return p;
}

MenuPage Trainer::build_teleport_presets_page() {
    MenuPage p{};
    p.id = "tp_presets";
    p.subtitle = "LEONIDA LANDMARKS (" + std::to_string(kTeleportPresets.size()) + ")";
    p.searchable = true;

    auto add_preset_section = [&](const char* header, const char* section_key) {
        p.rows.push_back(make_section(header));
        for (const auto& preset : kTeleportPresets) {
            if (std::string_view(preset.section) != section_key) {
                continue;
            }
            p.rows.push_back(make_action(
                preset.name,
                preset.description,
                [this, preset]() {
                    enqueue([this, preset]() {
                        const auto ped = get_player_ped();
                        if (!ped.valid()) return;
                        begin_ground_sweep_teleport(
                            ped, preset.x, preset.y, preset.name,
                            preset.fallback_z, preset.need_ground);
                    });
                },
                preset.tag));
        }
    };

    add_preset_section("VICE CITY & CENTRAL LEONIDA", "vice_city");
    add_preset_section("VICE KEYS", "vice_keys");
    add_preset_section("SOUTH COAST & GRASSRIVERS", "south_coast");
    add_preset_section("PORT GELLHORN, NW & MOUNTAINS", "north_nw");
    add_preset_section("OFFSHORE & DEEP OCEAN", "offshore");
    add_preset_section("VERIFIED SKY OVERLOOKS", "sky");

    p.rows.push_back(make_section("LOCAL SKY & CARDINAL EXPLORE"));

    p.rows.push_back(make_action(
        "Snap Current X/Y to Solid Ground",
        "Probes solid ground at your current X/Y with collision streaming wait.",
        [this]() {
            enqueue([this]() {
                const auto ped = get_player_ped();
                if (!ped.valid()) return;
                const auto target = get_move_target(ped);
                const auto pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, target, true);
                begin_ground_sweep_teleport(ped, pos.x, pos.y, "solid ground", std::max(pos.z, 25.0f));
            });
        },
        "GROUND"));

    auto add_cardinal_hop = [&](const char* label, const char* dir_tag, float dx, float dy) {
        p.rows.push_back(make_action(
            label,
            "Explores 1000m from your current X/Y with collision streaming & ground probe.",
            [this, label, dx, dy]() {
                enqueue([this, label, dx, dy]() {
                    const auto ped = get_player_ped();
                    if (!ped.valid()) return;
                    const auto target = get_move_target(ped);
                    const auto pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, target, true);
                    begin_ground_sweep_teleport(ped, pos.x + dx, pos.y + dy, label, 200.0f);
                });
            },
            dir_tag));
    };

    add_cardinal_hop("Explore North (+1000m Y)", "N +1km",     0.0f,  1000.0f);
    add_cardinal_hop("Explore South (-1000m Y)", "S +1km",     0.0f, -1000.0f);
    add_cardinal_hop("Explore East (+1000m X)",  "E +1km",  1000.0f,     0.0f);
    add_cardinal_hop("Explore West (-1000m X)",  "W +1km", -1000.0f,     0.0f);

    return p;
}

MenuPage Trainer::build_saved_locations_page() {
    std::vector<SavedLocation> locs;
    bool show_bm_blips = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        locs = saved_locations_.locations();
        show_bm_blips = world_.show_bookmark_blips;
    }

    MenuPage p{};
    p.id = "tp_saved_locations";
    p.subtitle = "SAVED LOCATIONS (" + std::to_string(locs.size()) + "/" +
                 std::to_string(SavedLocationStore::kMaxLocations) + ")";

    p.rows.push_back(make_action(
        "Save Current Spot",
        "Auto-names using live zone/area name + slot number (e.g. Vice Beach #1) and saves immediately.",
        [this]() {
            enqueue([this]() {
                const auto ped = get_player_ped();
                if (!ped.valid()) {
                    notify("Player unavailable");
                    return;
                }
                save_current_spot_location(ped);
            });
        },
        std::to_string(locs.size()) + "/" + std::to_string(SavedLocationStore::kMaxLocations)));

    p.rows.push_back(make_toggle(
        "Show Bookmark Blips on Minimap",
        "Places minimap blips for all saved bookmarks & locations (MAP::BLIP_ADD_FOR_COORDS). Removes all blips cleanly when OFF or unloaded.",
        show_bm_blips,
        [this](bool v) { set_show_bookmark_blips(v); }));

    if (!locs.empty()) {
        p.rows.push_back(make_section("SAVED SPOTS (" + std::to_string(locs.size()) + ")"));
        for (std::size_t i = 0u; i < locs.size(); ++i) {
            const SavedLocation loc = locs[i];
            char desc_buf[224]{};
            std::snprintf(desc_buf, sizeof(desc_buf),
                          "%s (%.1f, %.1f, %.1f | %.0f deg) | Enter/A: Safe Warp | X/F7: Delete spot.",
                          loc.zone_name.c_str(),
                          static_cast<double>(loc.x),
                          static_cast<double>(loc.y),
                          static_cast<double>(loc.z),
                          static_cast<double>(loc.heading_deg));
            char coord_tag[48]{};
            std::snprintf(coord_tag, sizeof(coord_tag), "%.0f, %.0f",
                          static_cast<double>(loc.x), static_cast<double>(loc.y));

            MenuRow row = make_action(
                loc.name,
                desc_buf,
                [this, loc]() {
                    enqueue([this, loc]() {
                        const auto ped = get_player_ped();
                        if (!ped.valid()) return;
                        const float heading_rad = loc.heading_deg * (kPi / 180.0f);
                        begin_ground_sweep_teleport(
                            ped, loc.x, loc.y, loc.name, loc.z, true, heading_rad);
                    });
                },
                coord_tag);

            row.on_secondary = [this, i]() {
                std::string removed;
                bool ok = false;
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    ok = saved_locations_.remove_at(i, &removed);
                }
                if (ok) {
                    (void)save_saved_locations();
                    notify("Deleted saved spot: " + removed);
                }
            };
            p.rows.push_back(std::move(row));
        }
    }

    p.rows.push_back(make_section("MANAGE SAVED SPOTS"));

    p.rows.push_back(make_action(
        "Delete Last Saved Spot",
        "Removes the most recently saved custom teleport location.",
        [this]() {
            std::string removed;
            bool ok = false;
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                ok = saved_locations_.delete_last(&removed);
            }
            if (ok) {
                (void)save_saved_locations();
                notify("Deleted saved spot: " + removed);
            } else {
                notify("No saved spots to delete");
            }
        }));

    p.rows.push_back(make_action(
        "Clear All Saved Spots",
        "Deletes all custom saved teleport locations from saved_locations.json.",
        [this]() {
            bool had_any = false;
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                had_any = !saved_locations_.empty();
                saved_locations_.clear();
            }
            if (had_any) {
                (void)save_saved_locations();
                notify("Cleared all saved spots");
            } else {
                notify("No saved spots to clear");
            }
        }));

    return p;
}

MenuPage Trainer::build_saved_positions_page() {
    std::vector<CustomBookmark> bookmarks;
    bool show_bm_blips = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        bookmarks = settings_store_.bookmarks();
        show_bm_blips = world_.show_bookmark_blips;
    }

    MenuPage p{};
    p.id = "tp_saved";
    p.subtitle = "SAVED BOOKMARKS (" + std::to_string(bookmarks.size()) + "/" +
                 std::to_string(MenuSettingsStore::kMaxBookmarks) + ")";

    p.rows.push_back(make_action(
        "Save Current Position",
        "Saves current XYZ & heading into vise-menu-settings.json (auto-named with Leonida region + index).",
        [this]() {
            enqueue([this]() {
                const auto ped = get_player_ped();
                if (!ped.valid()) {
                    notify("Player unavailable");
                    return;
                }
                save_current_position_bookmark(ped);
            });
        },
        std::to_string(bookmarks.size()) + "/" + std::to_string(MenuSettingsStore::kMaxBookmarks)));

    p.rows.push_back(make_toggle(
        "Show Bookmark Blips on Minimap",
        "Places minimap blips for all saved bookmarks (MAP::BLIP_ADD_FOR_COORDS). Syncs automatically on add/delete and removes all blips when OFF or unloaded.",
        show_bm_blips,
        [this](bool v) { set_show_bookmark_blips(v); }));

    if (!bookmarks.empty()) {
        p.rows.push_back(make_section("BOOKMARKS (" + std::to_string(bookmarks.size()) + ")"));
        for (std::size_t i = 0u; i < bookmarks.size(); ++i) {
            const CustomBookmark bm = bookmarks[i];
            const char* region = classify_leonida_region(bm.x, bm.y);
            char desc_buf[192]{};
            std::snprintf(desc_buf, sizeof(desc_buf),
                          "%s (%.1f, %.1f, %.1f) | Enter/A: Async Warp | X/F7/Right: Delete bookmark.",
                          region,
                          static_cast<double>(bm.x),
                          static_cast<double>(bm.y),
                          static_cast<double>(bm.z));
            char coord_tag[48]{};
            std::snprintf(coord_tag, sizeof(coord_tag), "%.0f, %.0f",
                          static_cast<double>(bm.x), static_cast<double>(bm.y));

            MenuRow row = make_action(
                bm.name,
                desc_buf,
                [this, bm]() {
                    enqueue([this, bm]() {
                        const auto ped = get_player_ped();
                        if (!ped.valid()) return;
                        begin_ground_sweep_teleport(
                            ped, bm.x, bm.y, bm.name, bm.z, true, bm.heading_rad);
                    });
                },
                coord_tag);

            row.on_secondary = [this, i]() {
                std::string removed;
                bool ok = false;
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    ok = settings_store_.delete_bookmark(i, &removed);
                }
                if (ok) {
                    (void)save_profile();
                    notify("Deleted bookmark: " + removed);
                }
            };
            p.rows.push_back(std::move(row));
        }

        p.rows.push_back(make_section("MANAGE BOOKMARKS"));

        p.rows.push_back(make_action(
            "Delete Last Bookmark",
            "Removes the most recently saved custom teleport bookmark.",
            [this]() {
                std::string removed;
                bool ok = false;
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    ok = settings_store_.delete_last_bookmark(&removed);
                }
                if (ok) {
                    (void)save_profile();
                    notify("Deleted bookmark: " + removed);
                } else {
                    notify("No bookmarks to delete");
                }
            }));

        p.rows.push_back(make_submenu(
            "Delete Individual Bookmark",
            "Select any saved bookmark to remove it permanently.",
            "tp_saved_delete"));
    }

    return p;
}

MenuPage Trainer::build_saved_bookmarks_delete_page() {
    std::vector<CustomBookmark> bookmarks;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        bookmarks = settings_store_.bookmarks();
    }

    MenuPage p{};
    p.id = "tp_saved_delete";
    p.subtitle = "DELETE BOOKMARK (" + std::to_string(bookmarks.size()) + ")";

    if (bookmarks.empty()) {
        p.rows.push_back(make_action(
            "No Saved Bookmarks",
            "All custom teleport bookmarks have been removed.",
            []() {},
            "EMPTY"));
        return p;
    }

    p.rows.push_back(make_section("SELECT BOOKMARK TO DELETE"));
    for (std::size_t i = 0u; i < bookmarks.size(); ++i) {
        const CustomBookmark bm = bookmarks[i];
        p.rows.push_back(make_action(
            "Delete " + bm.name,
            "Permanently removes '" + bm.name + "' from vise-menu-settings.json.",
            [this, i]() {
                std::string removed;
                bool ok = false;
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    ok = settings_store_.delete_bookmark(i, &removed);
                }
                if (ok) {
                    (void)save_profile();
                    notify("Deleted bookmark: " + removed);
                }
            },
            "DEL"));
    }

    return p;
}

MenuPage Trainer::build_camera_page() {
    CameraState cst{};
    bool freeze_world_time = false;
    bool hide_game_hud = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        cst = camera_;
        freeze_world_time = world_.freeze_time;
        hide_game_hud = misc_.hide_hud;
    }

    MenuPage p{};
    p.id = "camera";
    p.subtitle = "CAMERA & FREECAM";

    p.rows.push_back(make_section("FIRST-PERSON VIEW"));

    {
        const QuickHotkeyBindings hk = quick_hotkeys();
        const std::string fp_desc = (hk.firstperson_vk != 0)
            ? ("GTA VI 1.0.2.1 First-Person View (Quick Hotkey: " +
               std::string(quick_hotkey_vk_label(hk.firstperson_vk)) + "; mutually exclusive with Freecam).")
            : "GTA VI 1.0.2.1 First-Person View (engine-native camera mode with clean scripted eye-cam fallback; mutually exclusive with Freecam).";
        p.rows.push_back(make_toggle(
            "First-Person View",
            std::move(fp_desc),
            cst.first_person,
            [this](bool v) { set_first_person_enabled(v); }));
    }

    p.rows.push_back(make_choice(
        "First-Person Mode",
        "Native uses GTA VI 1.0.2.1's built-in first-person camera (with head hiding & native aim); Scripted Eye Cam enables custom FOV & head-offset tuning.",
        {"Native (1.0.2.1)", "Scripted Eye Cam"},
        std::clamp(cst.first_person_mode, 0, 1),
        [this](int idx) {
            const int clamped = std::clamp(idx, 0, 1);
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                camera_.first_person_mode = clamped;
            }
            notify(clamped == 0 ? "First-Person Mode: Native (1.0.2.1)" : "First-Person Mode: Scripted Eye Cam");
        }));

    p.rows.push_back(make_toggle(
        "First-Person in Vehicles",
        "Keep First-Person active while driving or riding. Off: pauses inside vehicles and restores cleanly on foot.",
        cst.first_person_in_vehicles,
        [this](bool v) {
            std::lock_guard<std::mutex> lk(state_mutex_);
            camera_.first_person_in_vehicles = v;
        }));

    p.rows.push_back(make_float_slider(
        "First-Person FOV",
        "Field of view in degrees for Scripted Eye Cam mode (50-110 deg).",
        sanitize_first_person_fov(cst.first_person_fov), kMinFirstPersonFovDeg, kMaxFirstPersonFovDeg, 2.0f, "%.0f deg",
        [this](float v) {
            const float clamped = sanitize_first_person_fov(v);
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                camera_.first_person_fov = clamped;
            }
            enqueue([this, clamped]() {
                if (fp_cam_handle_ >= 0 && inv_.call<bool>(natives::hash::DOES_CAM_EXIST, fp_cam_handle_)) {
                    inv_.call<void>(natives::hash::SET_CAM_FOV, fp_cam_handle_, clamped);
                    last_fp_fov_ = clamped;
                }
            });
        }));

    p.rows.push_back(make_float_slider(
        "Head Forward Offset",
        "Forward eye offset in meters for Scripted Eye Cam mode (-0.20 to +0.40 m).",
        sanitize_first_person_forward(cst.first_person_head_forward),
        kMinFirstPersonForwardOffset, kMaxFirstPersonForwardOffset, 0.02f, "%.2f m",
        [this](float v) {
            std::lock_guard<std::mutex> lk(state_mutex_);
            camera_.first_person_head_forward = sanitize_first_person_forward(v);
        }));

    p.rows.push_back(make_float_slider(
        "Head Height Offset",
        "Vertical eye offset in meters for Scripted Eye Cam mode (-0.25 to +0.25 m).",
        sanitize_first_person_height(cst.first_person_head_height),
        kMinFirstPersonHeightOffset, kMaxFirstPersonHeightOffset, 0.02f, "%.2f m",
        [this](float v) {
            std::lock_guard<std::mutex> lk(state_mutex_);
            camera_.first_person_head_height = sanitize_first_person_height(v);
        }));

    p.rows.push_back(make_section("FREECAM & PHOTO MODE"));

    {
        MenuRow photo_row = make_submenu(
            "Freecam / Photo Mode",
            "Dedicated photo mode controls: Freecam toggle, 0.25x-5.0x speed, 20-110 FOV, Freeze Time, Hide HUD, and safe warp.",
            "camera_freecam");
        if (cst.freecam) {
            photo_row.right_text = "ON";
        }
        p.rows.push_back(std::move(photo_row));
    }

    p.rows.push_back(make_toggle(
        "Freecam",
        "6-DoF scripted camera: WASD fly, Space/E up, Ctrl/Q down, Arrows/IJKL look, Shift sprint, Alt slow.",
        cst.freecam,
        [this](bool v) { set_freecam_enabled(v, false); }));

    p.rows.push_back(make_float_slider(
        "Freecam Speed Scale",
        "Photo Mode flight speed multiplier (0.25x to 5.00x).",
        sanitize_freecam_speed_mult(cst.speed_mult), kMinFreecamSpeedMult, kMaxFreecamSpeedMult, 0.25f, "%.2fx",
        [this](float v) {
            std::lock_guard<std::mutex> lk(state_mutex_);
            camera_.speed_mult = sanitize_freecam_speed_mult(v);
        }));

    p.rows.push_back(make_float_slider(
        "Freecam Speed",
        "Base flight speed in meters per second (5-150 m/s).",
        cst.speed, 5.0f, 150.0f, 5.0f, "%.0f m/s",
        [this](float v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); camera_.speed = std::clamp(v, 5.0f, 150.0f); }
            maybe_auto_save_profile();
        }));

    p.rows.push_back(make_float_slider(
        "Freecam FOV",
        "Field of view in degrees (20-110 deg).",
        sanitize_freecam_fov(cst.fov), kMinFreecamFovDeg, kMaxFreecamFovDeg, 2.0f, "%.0f deg",
        [this](float v) {
            const float clamped = sanitize_freecam_fov(v);
            { std::lock_guard<std::mutex> lk(state_mutex_); camera_.fov = clamped; }
            enqueue([this, clamped]() {
                if (freecam_handle_ >= 0 && inv_.call<bool>(natives::hash::DOES_CAM_EXIST, freecam_handle_)) {
                    inv_.call<void>(natives::hash::SET_CAM_FOV, freecam_handle_, clamped);
                    last_freecam_fov_ = clamped;
                }
            });
        }));

    p.rows.push_back(make_float_slider(
        "Look Sensitivity",
        "Yaw/pitch rotation speed for Arrows/IJKL (30-180 deg/s).",
        cst.look_speed, 30.0f, 180.0f, 15.0f, "%.0f deg/s",
        [this](float v) { std::lock_guard<std::mutex> lk(state_mutex_); camera_.look_speed = std::clamp(v, 30.0f, 180.0f); }));

    p.rows.push_back(make_float_slider(
        "Freecam Motion Blur",
        "Adjusts active freecam motion blur strength (0.0-1.0).",
        cst.motion_blur, 0.0f, 1.0f, 0.1f, "%.1f",
        [this](float v) {
            const float clamped = std::clamp(v, 0.0f, 1.0f);
            { std::lock_guard<std::mutex> lk(state_mutex_); camera_.motion_blur = clamped; }
            enqueue([this, clamped]() {
                if (freecam_handle_ >= 0 && inv_.call<bool>(natives::hash::DOES_CAM_EXIST, freecam_handle_)) {
                    inv_.call<void>(natives::hash::SET_CAM_MOTION_BLUR_STRENGTH, freecam_handle_, clamped);
                    last_freecam_blur_ = clamped;
                }
            });
        }));

    p.rows.push_back(make_toggle(
        "Freeze Player in Freecam",
        "Keeps your character stationary while flying freecam with WASD.",
        cst.freeze_player,
        [this](bool v) { std::lock_guard<std::mutex> lk(state_mutex_); camera_.freeze_player = v; }));

    p.rows.push_back(make_toggle(
        "Freeze World Time",
        "Pauses the in-game clock for photo mode shots (CLOCK::PAUSE_CLOCK).",
        freeze_world_time,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); world_.freeze_time = v; }
            enqueue([this, v]() {
                if (scarlett::set_clock_paused_safe(inv_, v)) {
                    notify(v ? "World time frozen" : "World time resumed");
                } else {
                    log(VISE_LOG_WARN, "set_clock_paused_safe failed for world time freeze toggle");
                    notify("Freeze time failed (clock global not writable)");
                }
            });
        }));

    p.rows.push_back(make_toggle(
        "Hide Game HUD",
        "Hides the in-game HUD cleanly for screenshots (restored on unload).",
        hide_game_hud,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); misc_.hide_hud = v; }
            enqueue([this, v]() {
                inv_.call<void>(natives::hash::SET_HUD_ENABLED, !v);
                notify(v ? "Game HUD hidden" : "Game HUD shown");
            });
        }));

    p.rows.push_back(make_section("CAMERA ACTIONS"));

    p.rows.push_back(make_action(
        "Teleport Player to Freecam",
        "Streams ground collision and safely teleports your ped or vehicle to the freecam position.",
        [this]() {
            enqueue([this]() {
                const auto ped = get_player_ped();
                if (!ped.valid()) return;
                vise::Vec3 pos{};
                float yaw = 0.0f;
                if (freecam_handle_ >= 0 && freecam_has_state_) {
                    pos = freecam_pos_;
                    yaw = freecam_rot_.z;
                } else {
                    pos = inv_.call<vise::Vec3>(natives::hash::GET_GAMEPLAY_CAM_COORD);
                    yaw = inv_.call<vise::Vec3>(natives::hash::GET_GAMEPLAY_CAM_ROT, static_cast<int32_t>(2)).z;
                }
                if (!finite_vec3(pos)) {
                    notify("Camera position unavailable");
                    return;
                }
                const float safe_yaw = std::isfinite(yaw) ? yaw : 0.0f;
                begin_ground_sweep_teleport(ped, pos.x, pos.y, "freecam", pos.z, true, safe_yaw);
            });
        }));

    p.rows.push_back(make_float_slider(
        "Gameplay Shake Amplitude",
        "Scales gameplay camera shake intensity (0.0x to 2.0x).",
        cst.shake_amplitude, 0.0f, 2.0f, 0.1f, "%.1fx",
        [this](float v) {
            const float clamped = std::clamp(v, 0.0f, 2.0f);
            { std::lock_guard<std::mutex> lk(state_mutex_); camera_.shake_amplitude = clamped; }
            enqueue([this, clamped]() {
                inv_.call<void>(natives::hash::SET_GAMEPLAY_CAM_SHAKE_AMPLITUDE, clamped);
            });
        }));

    p.rows.push_back(make_action(
        "Reset Gameplay Camera",
        "Instantly disables freecam and first-person view, destroys scripted cameras, and restores normal view.",
        [this]() {
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                camera_.freecam = false;
                camera_.first_person = false;
                camera_.speed_mult = 1.0f;
                camera_.fov = 60.0f;
                camera_.motion_blur = 0.0f;
                camera_.shake_amplitude = 1.0f;
            }
            enqueue([this]() {
                stop_freecam_unconditionally(get_player_ped());
                stop_first_person_unconditionally(false);
                inv_.call<void>(natives::hash::SET_GAMEPLAY_CAM_SHAKE_AMPLITUDE, 1.0f);
                notify("Gameplay camera restored");
            });
        }));

    return p;
}

MenuPage Trainer::build_camera_freecam_page() {
    CameraState cst{};
    bool freeze_world_time = false;
    bool hide_game_hud = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        cst = camera_;
        freeze_world_time = world_.freeze_time;
        hide_game_hud = misc_.hide_hud;
    }

    MenuPage p{};
    p.id = "camera_freecam";
    p.subtitle = "FREECAM / PHOTO MODE";

    p.rows.push_back(make_toggle(
        "Freecam / Photo Mode",
        "Starts smoothly at gameplay camera pos/rot. WASD fly, Q/E or Space/Ctrl up/down, Arrows/IJKL look, Shift sprint.",
        cst.freecam,
        [this](bool v) { set_freecam_enabled(v, true); }));

    p.rows.push_back(make_float_slider(
        "Freecam Speed",
        "Photo Mode flight speed multiplier (0.25x to 5.00x).",
        sanitize_freecam_speed_mult(cst.speed_mult), kMinFreecamSpeedMult, kMaxFreecamSpeedMult, 0.25f, "%.2fx",
        [this](float v) {
            std::lock_guard<std::mutex> lk(state_mutex_);
            camera_.speed_mult = sanitize_freecam_speed_mult(v);
        }));

    p.rows.push_back(make_float_slider(
        "Freecam FOV",
        "Field of view in degrees (20-110 deg).",
        sanitize_freecam_fov(cst.fov), kMinFreecamFovDeg, kMaxFreecamFovDeg, 2.0f, "%.0f deg",
        [this](float v) {
            const float clamped = sanitize_freecam_fov(v);
            { std::lock_guard<std::mutex> lk(state_mutex_); camera_.fov = clamped; }
            enqueue([this, clamped]() {
                if (freecam_handle_ >= 0 && inv_.call<bool>(natives::hash::DOES_CAM_EXIST, freecam_handle_)) {
                    inv_.call<void>(natives::hash::SET_CAM_FOV, freecam_handle_, clamped);
                    last_freecam_fov_ = clamped;
                }
            });
        }));

    p.rows.push_back(make_section("PHOTO MODE ENVIRONMENT"));

    p.rows.push_back(make_toggle(
        "Freeze World Time",
        "Pauses the in-game clock while framing shots (restored on unload).",
        freeze_world_time,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); world_.freeze_time = v; }
            enqueue([this, v]() {
                if (scarlett::set_clock_paused_safe(inv_, v)) {
                    notify(v ? "World time frozen" : "World time resumed");
                } else {
                    log(VISE_LOG_WARN, "set_clock_paused_safe failed for world time freeze toggle");
                    notify("Freeze time failed (clock global not writable)");
                }
            });
        }));

    p.rows.push_back(make_toggle(
        "Hide Game HUD",
        "Hides the in-game HUD cleanly for screenshots (restored on unload).",
        hide_game_hud,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); misc_.hide_hud = v; }
            enqueue([this, v]() {
                inv_.call<void>(natives::hash::SET_HUD_ENABLED, !v);
                notify(v ? "Game HUD hidden" : "Game HUD shown");
            });
        }));

    p.rows.push_back(make_toggle(
        "Freeze Player in Freecam",
        "Keeps your character stationary while flying freecam.",
        cst.freeze_player,
        [this](bool v) { std::lock_guard<std::mutex> lk(state_mutex_); camera_.freeze_player = v; }));

    p.rows.push_back(make_float_slider(
        "Motion Blur",
        "Adjusts active freecam motion blur strength (0.0-1.0).",
        cst.motion_blur, 0.0f, 1.0f, 0.1f, "%.1f",
        [this](float v) {
            const float clamped = std::clamp(v, 0.0f, 1.0f);
            { std::lock_guard<std::mutex> lk(state_mutex_); camera_.motion_blur = clamped; }
            enqueue([this, clamped]() {
                if (freecam_handle_ >= 0 && inv_.call<bool>(natives::hash::DOES_CAM_EXIST, freecam_handle_)) {
                    inv_.call<void>(natives::hash::SET_CAM_MOTION_BLUR_STRENGTH, freecam_handle_, clamped);
                    last_freecam_blur_ = clamped;
                }
            });
        }));

    p.rows.push_back(make_section("ACTIONS"));

    p.rows.push_back(make_action(
        "Teleport Player to Freecam",
        "Streams ground collision and safely warps your ped or vehicle to the freecam position.",
        [this]() {
            enqueue([this]() {
                const auto ped = get_player_ped();
                if (!ped.valid()) return;
                vise::Vec3 pos{};
                float yaw = 0.0f;
                if (freecam_handle_ >= 0 && freecam_has_state_) {
                    pos = freecam_pos_;
                    yaw = freecam_rot_.z;
                } else {
                    pos = inv_.call<vise::Vec3>(natives::hash::GET_GAMEPLAY_CAM_COORD);
                    yaw = inv_.call<vise::Vec3>(natives::hash::GET_GAMEPLAY_CAM_ROT, static_cast<int32_t>(2)).z;
                }
                if (!finite_vec3(pos)) {
                    notify("Camera position unavailable");
                    return;
                }
                const float safe_yaw = std::isfinite(yaw) ? yaw : 0.0f;
                begin_ground_sweep_teleport(ped, pos.x, pos.y, "freecam", pos.z, true, safe_yaw);
            });
        },
        "WARP"));

    p.rows.push_back(make_action(
        "Reset Gameplay Camera",
        "Disables freecam, destroys scripted camera, and restores normal view.",
        [this]() {
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                camera_.freecam = false;
                camera_.speed_mult = 1.0f;
                camera_.fov = 60.0f;
                camera_.motion_blur = 0.0f;
            }
            enqueue([this]() {
                stop_freecam_unconditionally(get_player_ped());
                notify("Gameplay camera restored");
            });
        }));

    return p;
}

MenuPage Trainer::build_world_page() {
    WorldState wst{};
    bool hide_minimap = false;
    int exp_tag = kExplosionTagDefault;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        wst = world_;
        hide_minimap = misc_.hide_minimap;
        exp_tag = std::clamp(weapon_.explosion_type, 0, kExplosionTagMax);
    }

    MenuPage p{};
    p.id = "world";
    p.subtitle = "WORLD & TIME";

    p.rows.push_back(make_submenu("Zones & Pathfind",       "Live Leonida area/street hash, road warps, minimap zone & density.", "world_zones"));
    p.rows.push_back(make_submenu("Weather",                "Apply live loaded weather types via SET_CURR_WEATHER_STATE.",   "world_weather"));
    p.rows.push_back(make_submenu("Time",                   "Jump to time presets, step hours, pause, or scale clock speed.",  "world_time"));
    p.rows.push_back(make_submenu("Ocean & Water",          "Beaufort waves (-1..12), Flood Leonida (-10..+100m), wave calm.", "world_water"));
    p.rows.push_back(make_submenu("Audio & Radio",          "Skip radio forward (+5 min), turn vehicle radio off, inspect hash.", "world_audio"));
    p.rows.push_back(make_submenu("Visual FX / PostFX",     "Verified 1.0.2.1 AnimPostFX stacks, vision modes, and timecycles.", "world_fx"));
    p.rows.push_back(make_submenu("Traffic & Population",   "Ghost Town 0x, Rush Hour 3x cap bypass, ped crowds, Clear Area.", "world_pop"));
    {
        CarryState cst{};
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            cst = carry_;
        }
        MenuRow carry_sub = make_submenu(
            "Carry / Telekinesis Throw",
            "Pick up nearest NPC or vehicle, float smoothly in front of camera, drop gently, or throw forward.",
            "world_carry");
        if (cst.active) {
            carry_sub.right_text = cst.is_vehicle ? "HOLDING VEH" : "HOLDING NPC";
        }
        p.rows.push_back(std::move(carry_sub));
    }

    p.rows.push_back(make_section("ATMOSPHERE PRESETS"));

    for (std::size_t ai = 0u; ai < kAtmospherePresets.size(); ++ai) {
        const auto& preset = kAtmospherePresets[ai];
        p.rows.push_back(make_action(
            preset.name,
            preset.description,
            [this, ai]() {
                enqueue([this, ai]() {
                    apply_atmosphere_preset(ai);
                });
            },
            preset.badge));
    }

    p.rows.push_back(make_action(
        "Reset to Live Weather & Clock",
        "Restores dynamic live weather, resumes the clock, clears wetness/wind overrides, and sets ocean waves to Auto.",
        [this]() {
            enqueue([this]() {
                reset_atmosphere_to_live();
            });
        }));

    p.rows.push_back(make_section("WORLD CONTROLS"));

    p.rows.push_back(make_float_slider("Time Scale / Slow-Mo", "Adjusts simulation speed from 0.05x to 1.00x (guards against 0.0 lock).",
        sanitize_time_scale(wst.time_scale), kMinSafeTimeScale, kMaxSafeTimeScale, 0.05f, "%.2fx",
        [this](float v) {
            const float clamped = sanitize_time_scale(v);
            { std::lock_guard<std::mutex> lk(state_mutex_); world_.time_scale = clamped; }
            enqueue([this, clamped]() {
                inv_.call<void>(natives::hash::SET_TIME_SCALE, clamped);
            });
        }));

    p.rows.push_back(make_choice(
        "Slow-Motion Preset",
        "Quick-select simulation time scale: 1.0x (Normal), 0.5x (Half), 0.25x (Bullet-Time), or 0.1x (Ultra Slow). Restored to 1.0x on unload.",
        {"1.0x", "0.5x", "0.25x", "0.1x"},
        time_scale_to_preset_index(wst.time_scale),
        [this](int idx) {
            const int safe_idx = std::clamp(idx, 0, static_cast<int>(kSlowMoTimeScalePresets.size()) - 1);
            const float clamped = sanitize_time_scale(kSlowMoTimeScalePresets[static_cast<std::size_t>(safe_idx)]);
            { std::lock_guard<std::mutex> lk(state_mutex_); world_.time_scale = clamped; }
            enqueue([this, clamped]() {
                inv_.call<void>(natives::hash::SET_TIME_SCALE, clamped);
                char buf[48]{};
                std::snprintf(buf, sizeof(buf), "Time Scale: %.2fx", static_cast<double>(clamped));
                notify(buf);
            });
        }));

    p.rows.push_back(make_toggle("Blackout / Disable Far Lights", "Disables distant artificial world lights.", wst.blackout,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); world_.blackout = v; }
            enqueue([this, v]() {
                inv_.call<void>(natives::hash::DISABLE_FAR_ARTIFICIAL_LIGHTS, v);
            });
        }));

    p.rows.push_back(make_toggle("Hide Radar / Minimap",
        "Toggles minimap visibility via MAP::_SET_SHOW_MINIMAP_OVERRIDE (restored on unload).",
        hide_minimap,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); misc_.hide_minimap = v; }
            enqueue([this, v]() { inv_.call<void>(natives::hash::SET_SHOW_MINIMAP_OVERRIDE, !v); });
        }));

    p.rows.push_back(make_toggle("Show Bookmark Blips on Minimap",
        "Displays minimap blips for all saved bookmarks & locations (MAP::BLIP_ADD_FOR_COORDS). Zero leaked blips on toggle OFF or unload.",
        wst.show_bookmark_blips,
        [this](bool v) { set_show_bookmark_blips(v); }));

    auto make_clear_area = [&](const char* label, float radius) {
        p.rows.push_back(make_action(label, "Clears non-protected peds, vehicles, fires, and decals around your position (spares player, current vehicle, and story missions).",
            [this, radius]() {
                enqueue([this, radius]() {
                    (void)clear_area_entities(ClearAreaMode::Everything, radius, false);
                });
            }));
    };
    make_clear_area("Clear Area (50m)",  50.0f);
    make_clear_area("Clear Area (150m)", 150.0f);

    p.rows.push_back(make_action("Gravity Well / Black Hole Pulse", "Creates a gravity well 12m ahead of your character.",
        [this]() {
            enqueue([this]() {
                const auto ped = get_player_ped();
                if (!ped.valid()) return;
                const auto pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, ped, true);
                const auto fwd = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_FORWARD_VECTOR, ped);
                const vise::Vec3 well{pos.x + fwd.x * 12.0f, pos.y + fwd.y * 12.0f, pos.z + 1.5f};
                inv_.call<int32_t>(natives::hash::CREATE_GRAVITY_WELL,
                                   static_cast<int32_t>(0), ped,
                                   well.x, well.y, well.z,
                                   30.0f, 65.0f, 5.0f, true);
                notify("Gravity well triggered!");
            });
        }));

    p.rows.push_back(make_action("Trigger Explosion Ahead",
        "Triggers the active verified 1.0.2.1 eExplosionTag 12m ahead via 7-cell FIRE::ADD_EXPLOSION.",
        [this]() {
            enqueue([this]() {
                const auto ped = get_player_ped();
                if (!ped.valid()) return;
                int active_tag = kExplosionTagDefault;
                { std::lock_guard<std::mutex> lk(state_mutex_); active_tag = std::clamp(weapon_.explosion_type, 0, kExplosionTagMax); }
                const auto pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, ped, true);
                const auto fwd = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_FORWARD_VECTOR, ped);
                const vise::Vec3 pt{pos.x + fwd.x * 12.0f, pos.y + fwd.y * 12.0f, pos.z + 0.5f};
                inv_.call<void>(natives::hash::ADD_EXPLOSION,
                                pt, static_cast<int32_t>(active_tag), 1.0f, true, false, 0.4f);
                notify("Explosion: " + format_explosion_tag_label(active_tag));
            });
        },
        format_explosion_tag_label(exp_tag)));

    return p;
}

MenuPage Trainer::build_world_carry_page() {
    CarryState cst{};
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        cst = carry_;
    }

    MenuPage p{};
    p.id = "world_carry";
    p.subtitle = "CARRY / TELEKINESIS";

    p.rows.push_back(make_section("TELEKINESIS / GRAVITY HOLD"));

    {
        MenuRow hold_toggle = make_toggle(
            "Carry / Gravity Hold",
            "Toggle OFF to release any held entity cleanly; toggle ON to grab the nearest NPC or vehicle.",
            cst.active,
            [this](bool v) { set_carry_active(v); });
        if (cst.active) {
            hold_toggle.right_text = cst.is_vehicle ? "Vehicle" : "NPC";
        }
        p.rows.push_back(std::move(hold_toggle));
    }

    p.rows.push_back(make_action(
        "Pick Up Nearest NPC",
        "Grabs the closest non-protected NPC within 35m and floats them smoothly in front of your camera (spares player & preserved protagonist).",
        [this]() { carry_pickup_nearest_npc(); }));

    p.rows.push_back(make_action(
        "Pick Up Nearest Vehicle",
        "Grabs the closest non-protected vehicle within 45m and floats it smoothly in front of your camera (spares current player vehicle).",
        [this]() { carry_pickup_nearest_vehicle(); }));

    p.rows.push_back(make_action(
        "Drop Gently",
        "Safely lifts above ground geometry, restores collision & gravity, and sets down the carried entity gently.",
        [this]() { carry_drop_gently(); }));

    char throw_badge[32]{};
    const float throw_spd = sanitize_carry_throw_speed(cst.throw_speed);
    std::snprintf(throw_badge, sizeof(throw_badge), "%.0f m/s", static_cast<double>(throw_spd));

    p.rows.push_back(make_action(
        "Throw Forward!",
        "Restores collision & gravity cleanly and launches the carried entity along your camera forward vector.",
        [this]() { carry_throw_forward(); },
        throw_badge));

    p.rows.push_back(make_section("TUNING"));

    p.rows.push_back(make_float_slider(
        "Throw Strength",
        "Forward launch speed applied by Throw Forward! (15 to 80 m/s).",
        throw_spd, kMinCarryThrowSpeed, kMaxCarryThrowSpeed, 5.0f, "%.0f m/s",
        [this](float v) { set_carry_throw_speed(v); }));

    p.rows.push_back(make_float_slider(
        "Hold Distance",
        "Floating hold distance in front of the gameplay camera (3 to 15m; vehicles keep >= 7.5m clearance).",
        sanitize_carry_hold_distance(cst.hold_distance), kMinCarryHoldDistance, kMaxCarryHoldDistance, 1.0f, "%.0f m",
        [this](float v) { set_carry_hold_distance(v); }));

    return p;
}

MenuPage Trainer::build_world_zones_page() {
    const LiveDiagnosticsSnapshot d = diagnostics_snapshot();
    WorldState wst{};
    PopulationState pst{};
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        wst = world_;
        pst = pop_;
    }

    const std::string area_label = d.zone_name.empty()
        ? std::string(classify_leonida_region(d.player_x, d.player_y))
        : d.zone_name;

    char street_buf[32]{};
    if (d.street_hash != 0u) {
        std::snprintf(street_buf, sizeof(street_buf), "0x%08X", d.street_hash);
    } else {
        std::snprintf(street_buf, sizeof(street_buf), "None");
    }

    char cross_buf[32]{};
    if (d.crossing_hash != 0u) {
        std::snprintf(cross_buf, sizeof(cross_buf), "0x%08X", d.crossing_hash);
    } else {
        std::snprintf(cross_buf, sizeof(cross_buf), "None");
    }

    char spd_lim_buf[32]{};
    if (d.road_speed_limit_mph >= 0.0f && std::isfinite(d.road_speed_limit_mph)) {
        std::snprintf(spd_lim_buf, sizeof(spd_lim_buf), "%.0f MPH",
                      static_cast<double>(d.road_speed_limit_mph));
    } else {
        std::snprintf(spd_lim_buf, sizeof(spd_lim_buf), "N/A");
    }

    MenuPage p{};
    p.id = "world_zones";
    p.subtitle = "ZONES & PATHFIND";

    p.rows.push_back(make_section("LIVE LOCATION & ROAD TELEMETRY"));
    p.rows.push_back(make_action(
        "Current Area / Region",
        "Live Leonida sector derived from verified 1.0.2.1 coordinate bounds.",
        {},
        area_label));
    p.rows.push_back(make_action(
        "Current Street Hash",
        "Live JOAAT32 street hash from PATH::GET_STREET_NAME_AT_COORD (0x4B3E1B3FD14BEF8D).",
        {},
        street_buf));
    p.rows.push_back(make_action(
        "Crossing Road Hash",
        "Live JOAAT32 crossing street hash from PATH::GET_STREET_NAME_AT_COORD.",
        {},
        cross_buf));
    p.rows.push_back(make_action(
        "On Road / Speed Limit",
        "Live PATH::IS_POINT_ON_ROAD + PATH::_GET_ROAD_NODE_SPEED_LIMIT readout.",
        {},
        std::string(d.on_road ? "On Road | " : "Off Road | ") + spd_lim_buf));

    p.rows.push_back(make_section("ROAD & PATHFIND UTILITIES"));
    p.rows.push_back(make_action(
        "Teleport to Nearest Road",
        "Warps cleanly to the closest vehicle node via PATH::GET_CLOSEST_VEHICLE_NODE_WITH_HEADING.",
        [this]() {
            enqueue([this]() {
                const auto ped = get_player_ped();
                if (!ped.valid()) { notify("Local player not ready"); return; }
                teleport_to_nearest_road(ped);
            });
        },
        "ROAD"));

    p.rows.push_back(make_action(
        "Teleport to Safe Sidewalk",
        "Queries PATH::GET_SAFE_COORD_FOR_PED (navmesh within 25m) and warps you to safe ground.",
        [this]() {
            enqueue([this]() {
                const auto ped = get_player_ped();
                if (!ped.valid()) { notify("Local player not ready"); return; }
                const auto target = get_move_target(ped);
                const auto pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, target, true);
                const float hdg = inv_.call<float>(natives::hash::GET_ENTITY_HEADING, target);
                natives::AlignedVec3 safe_pos{};
                const bool ok = inv_.call<bool>(
                    natives::hash::PATH_GET_SAFE_COORD_FOR_PED,
                    pos, true, &safe_pos, static_cast<int32_t>(16));
                if (!ok || !finite_vec3(safe_pos.to_vec3())) {
                    notify("No safe ped coord found nearby");
                    return;
                }
                teleport_entity_safe(ped, {safe_pos.x, safe_pos.y, safe_pos.z + 0.5f},
                                     std::isfinite(hdg) ? hdg : 0.0f, true);
                notify("Teleported to safe sidewalk");
            });
        },
        "SAFE"));

    p.rows.push_back(make_action(
        "Teleport to Random Nearby Road (500m)",
        "Calls 8-cell PATH::GET_RANDOM_VEHICLE_NODE (+0x18/+0x28 padded 0) and streams you there.",
        [this]() {
            enqueue([this]() {
                const auto ped = get_player_ped();
                if (!ped.valid()) { notify("Local player not ready"); return; }
                const auto target = get_move_target(ped);
                const auto pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, target, true);
                natives::AlignedVec3 rand_pos{};
                int32_t node_id = 0;
                // Binary-verified 1.0.2.1 8-cell ABI: +0x18 (cell 3) and +0x28 (cell 5) are skipped!
                const bool ok = inv_.call<bool>(
                    natives::hash::PATH_GET_RANDOM_VEHICLE_NODE,
                    pos, 500.0f, uint64_t{0}, true, uint64_t{0}, &rand_pos, &node_id);
                if (!ok || !finite_vec3(rand_pos.to_vec3())) {
                    notify("No random road node found within 500m");
                    return;
                }
                const float safe_z = (rand_pos.z > -100.0f) ? (rand_pos.z + 1.0f) : 100.0f;
                begin_ground_sweep_teleport(ped, rand_pos.x, rand_pos.y, "random road", safe_z, true);
            });
        },
        "500m"));

    p.rows.push_back(make_section("MAP ZONE & QUICK POPULATION"));
    p.rows.push_back(make_action(
        "Reset Minimap Zone to WORLD",
        "Calls MAP::_RESET_MINIMAP_CURRENT_ZONE (0xA880E58B7A250B3F -> JOAAT32(\"WORLD\") 0x9099ABE4).",
        [this]() {
            enqueue([this]() {
                inv_.call<void>(natives::hash::MAP_RESET_MINIMAP_CURRENT_ZONE);
                notify("Minimap zone reset to WORLD");
            });
        },
        "WORLD"));

    p.rows.push_back(make_toggle(
        "Pausemap Zone Override",
        "Toggles MAP::_SET_PAUSEMAP_ZONE_OVERRIDE_ACTIVE (0x93987664031AED3F).",
        wst.pausemap_zone_override,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); world_.pausemap_zone_override = v; }
            enqueue([this, v]() {
                inv_.call<void>(natives::hash::MAP_SET_PAUSEMAP_ZONE_OVERRIDE, v);
                notify(v ? "Pausemap Zone Override ON" : "Pausemap Zone Override OFF");
            });
        }));

    p.rows.push_back(make_toggle(
        "Ghost Town Mode (0x Traffic & Peds)",
        "Quick toggle for 0.0x traffic & ped density + ambient sweep.",
        pst.ghost_town,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); pop_.ghost_town = v; }
            enqueue([this, v]() {
                if (v) {
                    inv_.call<void>(natives::hash::SET_VEHICLE_DENSITY_MULTIPLIER_CAP, 0.0f);
                    last_veh_density_cap_ = 0.0f;
                    inv_.call<void>(natives::hash::CLEAR_AMBIENT_VEHICLE_POPULATION);
                    inv_.call<void>(natives::hash::CLEAR_ALL_PED_POPULATION, true, true, true);
                    notify("Ghost Town Mode ON (0x Traffic & Peds)");
                } else {
                    float restore_cap = 1.0f;
                    {
                        std::lock_guard<std::mutex> lk(state_mutex_);
                        restore_cap = std::max({1.0f,
                                                sanitize_density_mult(pop_.traffic_density),
                                                sanitize_density_mult(pop_.parked_density)});
                    }
                    inv_.call<void>(natives::hash::SET_VEHICLE_DENSITY_MULTIPLIER_CAP, restore_cap);
                    last_veh_density_cap_ = restore_cap;
                    notify("Ghost Town Mode OFF");
                }
            });
        }));

    p.rows.push_back(make_float_slider(
        "Traffic Density Multiplier",
        "Ambient vehicle traffic density (0.0x..3.0x; raises persistent cap when > 1.0x).",
        sanitize_density_mult(pst.traffic_density), kMinDensityMult, kMaxDensityMult, 0.1f, "%.1fx",
        [this](float v) {
            const float clamped = sanitize_density_mult(v);
            std::lock_guard<std::mutex> lk(state_mutex_);
            pop_.traffic_density = clamped;
            if (clamped > 0.0f) pop_.ghost_town = false;
        }));

    p.rows.push_back(make_float_slider(
        "Ped Crowd Density Multiplier",
        "Ambient pedestrian density (0.0x..3.0x unclamped via SET_PED_DENSITY_MULTIPLIER_THIS_FRAME).",
        sanitize_density_mult(pst.ped_density), kMinDensityMult, kMaxDensityMult, 0.1f, "%.1fx",
        [this](float v) {
            const float clamped = sanitize_density_mult(v);
            std::lock_guard<std::mutex> lk(state_mutex_);
            pop_.ped_density = clamped;
            if (clamped > 0.0f) pop_.ghost_town = false;
        }));

    return p;
}

MenuPage Trainer::build_world_audio_page() {
    uint32_t station_hash = 0u;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        station_hash = cached_radio_station_hash_;
    }

    auto format_station = [](uint32_t hash) -> std::string {
        if (hash == 0u || hash == scarlett::kRadioStationOffHash) {
            return "OFF";
        }
        char buf[16]{};
        std::snprintf(buf, sizeof(buf), "0x%08X", hash);
        return buf;
    };

    MenuPage p{};
    p.id = "world_audio";
    p.subtitle = "AUDIO & RADIO";

    p.rows.push_back(make_section("RADIO STATUS (1.0.2.1)"));

    p.rows.push_back(make_action(
        "Current Radio Station Hash",
        "Queries AUDIO::_GET_PLAYER_RADIO_STATION_HASH (0x0329D4DB2FC4C2D5) and unlocked station count.",
        [this, format_station]() {
            enqueue([this, format_station]() {
                if (!inv_.ready()) {
                    notify("Natives unavailable");
                    return;
                }
                const uint32_t h = inv_.call<uint32_t>(natives::hash::GET_PLAYER_RADIO_STATION_HASH);
                const int32_t unlocked = inv_.call<int32_t>(natives::hash::GET_NUM_UNLOCKED_RADIO_STATIONS);
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    cached_radio_station_hash_ = h;
                }
                notify("Radio Station: " + format_station(h) +
                       " | Unlocked: " + std::to_string(std::max(0, unlocked)));
            });
        },
        format_station(station_hash)));

    p.rows.push_back(make_section("RADIO CONTROLS"));

    p.rows.push_back(make_action(
        "Skip Radio Forward (+5 min)",
        "Advances active radio playback by 300.0s via AUDIO::SKIP_RADIO_FORWARD (0x71D163DA92244226).",
        [this]() {
            enqueue([this]() {
                inv_.call<void>(natives::hash::SKIP_RADIO_FORWARD);
                notify("Skipped radio forward (+5 min)");
            });
        },
        "+300s"));

    p.rows.push_back(make_action(
        "Turn Vehicle Radio Off",
        "Tunes current vehicle to OFF (0x077E9145) via AUDIO::_CHANGE_ENTITY_RADIO_STATION.",
        [this]() {
            enqueue([this]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) {
                    notify("Not in a vehicle");
                    return;
                }
                inv_.call<bool>(natives::hash::CHANGE_ENTITY_RADIO_STATION,
                                veh, scarlett::kRadioStationOffHash, true, false);
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    cached_radio_station_hash_ = scarlett::kRadioStationOffHash;
                }
                notify("Vehicle radio turned OFF (0x077E9145)");
            });
        },
        "0x077E9145"));

    p.rows.push_back(make_action(
        "Next Unlocked Vehicle Station",
        "Cycles unlocked runtime stations via GET_RADIO_STATION_NAME + _CHANGE_ENTITY_RADIO_STATION.",
        [this, format_station]() {
            enqueue([this, format_station]() {
                const auto veh = get_player_vehicle(get_player_ped());
                if (!veh.valid()) {
                    notify("Not in a vehicle");
                    return;
                }
                const int32_t count = inv_.call<int32_t>(natives::hash::GET_NUM_UNLOCKED_RADIO_STATIONS);
                if (count <= 0) {
                    notify("No unlocked radio stations reported");
                    return;
                }
                int idx = 0;
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    idx = cached_radio_station_cursor_ % count;
                    cached_radio_station_cursor_ = (idx + 1) % count;
                }
                const uint32_t next_hash = inv_.call<uint32_t>(natives::hash::GET_RADIO_STATION_NAME, idx);
                if (next_hash == 0u) {
                    notify("Station index returned empty hash");
                    return;
                }
                inv_.call<bool>(natives::hash::CHANGE_ENTITY_RADIO_STATION, veh, next_hash, true, false);
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    cached_radio_station_hash_ = next_hash;
                }
                notify("Tuned vehicle radio: " + format_station(next_hash));
            });
        }));

    return p;
}

MenuPage Trainer::build_weather_page() {
    WorldState wst{};
    std::vector<uint32_t> loaded_hashes;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        wst = world_;
        loaded_hashes = cached_weather_hashes_;
    }

    MenuPage p{};
    p.id = "world_weather";
    p.subtitle = "WEATHER";

    auto apply_weather_hash = [this](uint32_t hash, const std::string& label) {
        enqueue([this, hash, label]() {
            if (!orig_weather_.has_value()) {
                OriginalWeatherState orig{};
                inv_.call<void>(natives::hash::GET_CURR_WEATHER_STATE, &orig.prev_hash, &orig.next_hash, &orig.blend);
                if (!scarlett::read_weather_frozen_flag(orig.frozen)) {
                    orig.frozen = inv_.call<bool>(natives::hash::GET_WEATHER_TYPE_FROZEN) ? 1u : 0u;
                }
                orig_weather_ = orig;
            }
            inv_.call<void>(natives::hash::SET_CURR_WEATHER_STATE, hash, hash, 0.0f, true);
            notify("Weather: " + label);
        });
    };

    if (!loaded_hashes.empty()) {
        p.rows.push_back(make_section("LOADED WEATHER TYPES (" + std::to_string(loaded_hashes.size()) + ")"));
        for (uint32_t h : loaded_hashes) {
            const std::string label = friendly_weather_label(h);
            char hexbuf[16]{};
            std::snprintf(hexbuf, sizeof(hexbuf), "0x%08X", h);
            p.rows.push_back(make_action(
                label,
                "Applies loaded 1.0.2.1 weather via 4-arg SET_CURR_WEATHER_STATE.",
                [apply_weather_hash, h, label]() { apply_weather_hash(h, label); },
                hexbuf));
        }
    } else {
        p.rows.push_back(make_section("STANDARD WEATHER PRESETS"));
        constexpr std::array<const char*, 8> kFallback = {
            "sunny", "clear", "clouds", "overcast", "rain", "thunder", "fog", "hurricane"
        };
        for (const char* name : kFallback) {
            const uint32_t h = natives::joaat32(name);
            const std::string label = friendly_weather_label(h);
            p.rows.push_back(make_action(
                label,
                "Applies weather preset via 4-arg SET_CURR_WEATHER_STATE.",
                [apply_weather_hash, h, label]() { apply_weather_hash(h, label); }));
        }
    }

    p.rows.push_back(make_section("WEATHER CONTROLS"));

    p.rows.push_back(make_action("Restore Original Weather", "Restores the weather state, wetness, and wind speed overrides.",
        [this]() {
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                world_.wetness_override = 0.0f;
                world_.wind_speed = 0.0f;
            }
            enqueue([this]() {
                if (orig_weather_.has_value()) {
                    inv_.call<void>(natives::hash::SET_CURR_WEATHER_STATE,
                                    orig_weather_->prev_hash, orig_weather_->next_hash,
                                    orig_weather_->blend, orig_weather_->frozen != 0u);
                    orig_weather_.reset();
                }
                inv_.call<void>(natives::hash::CLEAR_WETNESS_OVERRIDE);
                inv_.call<void>(natives::hash::SET_WIND_SPEED, -1.0f);
                notify("Weather restored");
            });
        }));

    p.rows.push_back(make_action("Refresh Loaded Weather List", "Re-reads the live 1.0.2.1 weather hash table.",
        [this]() {
            enqueue([this]() {
                auto list = scarlett::read_loaded_weather_hashes();
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    cached_weather_hashes_ = list;
                }
                notify("Loaded " + std::to_string(list.size()) + " weather types");
            });
        }));

    p.rows.push_back(make_action("Force Lightning Flash", "Triggers an immediate lightning flash in the sky.",
        [this]() {
            enqueue([this]() {
                inv_.call<void>(natives::hash::FORCE_LIGHTNING_FLASH);
                notify("Lightning flash!");
            });
        }));

    p.rows.push_back(make_float_slider(
        "Surface Wetness Override",
        "Overrides world surface wetness (0.0 dry to 1.0 soaked; binary-verified 0xA0A82DD5D52BBF6E).",
        sanitize_unit_float(wst.wetness_override, 0.0f), 0.0f, 1.0f, 0.1f, "%.1f",
        [this](float v) {
            const float clamped = sanitize_unit_float(v, 0.0f);
            { std::lock_guard<std::mutex> lk(state_mutex_); world_.wetness_override = clamped; }
            enqueue([this, clamped]() { inv_.call<void>(natives::hash::SET_WETNESS_OVERRIDE, clamped); });
        }));

    p.rows.push_back(make_action(
        "Clear Surface Wetness Override",
        "Restores dynamic weather-driven surface wetness (binary-verified 0xA117AF47CF2C2E11).",
        [this]() {
            { std::lock_guard<std::mutex> lk(state_mutex_); world_.wetness_override = 0.0f; }
            enqueue([this]() {
                inv_.call<void>(natives::hash::CLEAR_WETNESS_OVERRIDE);
                notify("Surface wetness override cleared");
            });
        }));

    p.rows.push_back(make_float_slider("Wind Speed", "Sets minimum global wind speed floor (0.0 to 50.0).",
        sanitize_wind_speed(wst.wind_speed), 0.0f, kMaxWindSpeed, 5.0f, "%.0f",
        [this](float v) {
            const float clamped = sanitize_wind_speed(v);
            { std::lock_guard<std::mutex> lk(state_mutex_); world_.wind_speed = clamped; }
            enqueue([this, clamped]() { inv_.call<void>(natives::hash::SET_WIND_SPEED, clamped); });
        }));

    return p;
}

MenuPage Trainer::build_water_page() {
    WorldState wst{};
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        wst = world_;
    }

    MenuPage p{};
    p.id = "world_water";
    p.subtitle = "OCEAN & WATER";

    auto apply_beaufort = [this](int scale) {
        const int clamped = std::clamp(scale, kMinBeaufortScale, kMaxBeaufortScale);
        { std::lock_guard<std::mutex> lk(state_mutex_); world_.beaufort_scale = clamped; }
        enqueue([this, clamped]() {
            inv_.call<void>(natives::hash::OVERRIDE_OCEAN_BEAUFORT_SCALE,
                            static_cast<int32_t>(clamped), clamped >= 0);
        });
    };

    p.rows.push_back(make_int_slider(
        "Ocean Wave Intensity (Beaufort)",
        "Ocean wave spectrum (-1 Auto, 0 Glassy Calm .. 12 Hurricane) via WATER::_OVERRIDE_OCEAN_BEAUFORT_SCALE.",
        std::clamp(wst.beaufort_scale, kMinBeaufortScale, kMaxBeaufortScale),
        kMinBeaufortScale, kMaxBeaufortScale, 1,
        apply_beaufort, {}, beaufort_label(wst.beaufort_scale)));

    p.rows.push_back(make_section("OCEAN PRESETS"));
    p.rows.push_back(make_action("Glassy Calm Ocean (0)", "Flat mirror water.", [this, apply_beaufort]() { apply_beaufort(0); notify("Ocean: Glassy Calm"); }));
    p.rows.push_back(make_action("Rough Seas (6)", "Strong breeze swells.", [this, apply_beaufort]() { apply_beaufort(6); notify("Ocean: Rough Seas"); }));
    p.rows.push_back(make_action("Hurricane Waves (12)", "Maximum storm waves.", [this, apply_beaufort]() { apply_beaufort(12); notify("Ocean: Hurricane Waves"); }));
    p.rows.push_back(make_action("Auto Ocean Waves (-1)", "Restores dynamic weather waves.", [this, apply_beaufort]() { apply_beaufort(-1); notify("Ocean: Auto waves"); }));

    p.rows.push_back(make_section("FLOOD LEONIDA & WAVE SCALER"));

    p.rows.push_back(make_float_slider(
        "Global Water Height Offset (Flood)",
        "Flood Leonida! Global water elevation delta (-10.0m to +100.0m) via WATER::_SET_GLOBAL_WATER_HEIGHT_OFFSET.",
        sanitize_water_height_offset(wst.water_height_offset),
        kMinWaterHeightOffset, kMaxWaterHeightOffset, 1.0f, "%.1f m",
        [this](float v) {
            const float clamped = sanitize_water_height_offset(v);
            { std::lock_guard<std::mutex> lk(state_mutex_); world_.water_height_offset = clamped; }
            enqueue([this, clamped]() { inv_.call<void>(natives::hash::SET_GLOBAL_WATER_HEIGHT_OFFSET, clamped); });
        }));

    p.rows.push_back(make_action(
        "Reset Water Level (0m)",
        "Quickly resets global water height offset back to 0.0m.",
        [this]() {
            { std::lock_guard<std::mutex> lk(state_mutex_); world_.water_height_offset = 0.0f; }
            enqueue([this]() {
                inv_.call<void>(natives::hash::SET_GLOBAL_WATER_HEIGHT_OFFSET, 0.0f);
                notify("Water level reset (0.0m)");
            });
        }));

    p.rows.push_back(make_float_slider(
        "Calmed Wave Height Scaler",
        "Calmed-zone wave height multiplier (0.1x to 5.0x, strictly > 0.0) via WATER::SET_CALMED_WAVE_HEIGHT_SCALER.",
        sanitize_calmed_wave_scaler(wst.wave_height_scaler),
        kMinCalmedWaveScaler, kMaxCalmedWaveScaler, 0.1f, "%.2fx",
        [this](float v) {
            const float clamped = sanitize_calmed_wave_scaler(v);
            { std::lock_guard<std::mutex> lk(state_mutex_); world_.wave_height_scaler = clamped; }
            enqueue([this, clamped]() { inv_.call<void>(natives::hash::SET_CALMED_WAVE_HEIGHT_SCALER, clamped); });
        }));

    p.rows.push_back(make_action("Reset All Water Overrides", "Restores Beaufort Auto (-1), 0.0m height offset, 1.0x calmed wave scaler.",
        [this]() {
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                world_.beaufort_scale = -1;
                world_.water_height_offset = 0.0f;
                world_.wave_height_scaler = 1.0f;
            }
            enqueue([this]() {
                inv_.call<void>(natives::hash::OVERRIDE_OCEAN_BEAUFORT_SCALE, static_cast<int32_t>(-1), false);
                inv_.call<void>(natives::hash::SET_GLOBAL_WATER_HEIGHT_OFFSET, 0.0f);
                inv_.call<void>(natives::hash::SET_CALMED_WAVE_HEIGHT_SCALER, 1.0f);
                inv_.call<void>(natives::hash::CLEAR_WATER_EFFECT_AREAS);
                inv_.call<void>(natives::hash::RESET_WATER_GRID_CENTRE);
                notify("All water overrides reset");
            });
        }));

    return p;
}

MenuPage Trainer::build_world_fx_page() {
    VisualFxState fxst{};
    bool blackout = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        fxst = fx_;
        blackout = world_.blackout;
    }

    MenuPage p{};
    p.id = "world_fx";
    p.subtitle = "VISUAL FX / POSTFX";

    p.rows.push_back(make_section("VISION MODES"));

    p.rows.push_back(make_toggle("Night Vision", "Toggles night vision post-processing via GRAPHICS::SET_NIGHTVISION.", fxst.night_vision,
        [this](bool v) {
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                fx_.night_vision = v;
                fx_.postfx_active[0] = v;
            }
            enqueue([this, v]() {
                inv_.call<void>(natives::hash::SET_NIGHTVISION, v);
                notify(v ? "Night Vision ON" : "Night Vision OFF");
            });
        }));

    p.rows.push_back(make_toggle("Thermal Vision", "Toggles thermal vision via GRAPHICS::_SET_THERMAL_VISION_ACTIVE.", fxst.thermal_vision,
        [this](bool v) {
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                fx_.thermal_vision = v;
                fx_.postfx_active[1] = v;
            }
            enqueue([this, v]() {
                inv_.call<void>(natives::hash::SET_THERMAL_VISION_ACTIVE, v);
                notify(v ? "Thermal Vision ON" : "Thermal Vision OFF");
            });
        }));

    p.rows.push_back(make_toggle("Blackout / Disable Far Lights", "Disables distant artificial city lights.", blackout,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); world_.blackout = v; }
            enqueue([this, v]() { inv_.call<void>(natives::hash::DISABLE_FAR_ARTIFICIAL_LIGHTS, v); });
        }));

    p.rows.push_back(make_section("ANIMPOSTFX STACKS (1.0.2.1)"));

    for (size_t i = 0; i < scarlett::kVerifiedPostFxPresets.size(); ++i) {
        const auto& fx_entry = scarlett::kVerifiedPostFxPresets[i];
        const uint32_t stack_hash = fx_entry.stack_hash;
        const std::string display(fx_entry.display_name);
        p.rows.push_back(make_toggle(
            display,
            fx_entry.description,
            fxst.postfx_active[i],
            [this, i, stack_hash, display](bool v) {
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    fx_.postfx_active[i] = v;
                    if (stack_hash == scarlett::kPostFxNightVision) {
                        fx_.night_vision = v;
                    } else if (stack_hash == scarlett::kPostFxThermalVision) {
                        fx_.thermal_vision = v;
                    }
                }
                enqueue([this, stack_hash, display, v]() {
                    if (v) {
                        inv_.call<void>(natives::hash::PLAY_ANIMPOSTFX_STACKHASH, stack_hash);
                        notify("PostFX ON: " + display);
                    } else {
                        inv_.call<void>(natives::hash::STOP_ANIMPOSTFX_STACKHASH, stack_hash);
                        notify("PostFX OFF: " + display);
                    }
                });
            }));
    }

    p.rows.push_back(make_action("Stop All PostFX",
        "Stops all active script-layer AnimPostFX stacks via GRAPHICS::ANIMPOSTFX_STOP_ALL.",
        [this]() {
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                fx_.night_vision = false;
                fx_.thermal_vision = false;
                fx_.postfx_active.fill(false);
            }
            enqueue([this]() {
                inv_.call<void>(natives::hash::ANIMPOSTFX_STOP_ALL);
                notify("Stopped all AnimPostFX");
            });
        }));

    p.rows.push_back(make_section("TIMECYCLE MODIFIER"));

    p.rows.push_back(make_float_slider("Timecycle Strength", "Adjusts active timecycle modifier blend weight (0.0 to 2.0).",
        fxst.timecycle_strength, 0.0f, 2.0f, 0.1f, "%.1f",
        [this](float v) {
            const float clamped = std::clamp(v, 0.0f, 2.0f);
            { std::lock_guard<std::mutex> lk(state_mutex_); fx_.timecycle_strength = clamped; }
            enqueue([this, clamped]() { inv_.call<void>(natives::hash::SET_TIMECYCLE_MODIFIER_STRENGTH, clamped); });
        }));

    p.rows.push_back(make_action("Clear Timecycle Modifier", "Clears the active timecycle modifier via GRAPHICS::CLEAR_TIMECYCLE_MODIFIER.",
        [this]() {
            enqueue([this]() {
                inv_.call<void>(natives::hash::CLEAR_TIMECYCLE_MODIFIER);
                notify("Timecycle modifier cleared");
            });
        }));

    p.rows.push_back(make_section("TIMECYCLE PRESETS"));

    for (const auto& tc : kTimecyclePresets) {
        const char* name = tc.name;
        std::string display = tc.display;
        p.rows.push_back(make_action(display, std::string("Applies timecycle '") + name + "'.",
            [this, name, display]() {
                enqueue([this, name, display]() {
                    float strength = 1.0f;
                    { std::lock_guard<std::mutex> lk(state_mutex_); strength = fx_.timecycle_strength; }
                    inv_.call<void>(natives::hash::SET_TIMECYCLE_MODIFIER_BY_HASH, natives::joaat32(name));
                    inv_.call<void>(natives::hash::SET_TIMECYCLE_MODIFIER_STRENGTH, strength);
                    notify("Timecycle: " + display);
                });
            }, name));
    }

    p.rows.push_back(make_action("Reset All Visual FX", "Clears vision modes, AnimPostFX, and timecycle modifier.",
        [this]() {
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                fx_.timecycle_strength = 1.0f;
                fx_.night_vision = false;
                fx_.thermal_vision = false;
                fx_.suspend_postfx = false;
                fx_.postfx_active.fill(false);
            }
            enqueue([this]() {
                inv_.call<void>(natives::hash::SET_NIGHTVISION, false);
                inv_.call<void>(natives::hash::SET_THERMAL_VISION_ACTIVE, false);
                inv_.call<void>(natives::hash::ANIMPOSTFX_SUSPEND_UPDATES, false);
                inv_.call<void>(natives::hash::ANIMPOSTFX_STOP_ALL);
                inv_.call<void>(natives::hash::CLEAR_TIMECYCLE_MODIFIER);
                inv_.call<void>(natives::hash::SET_TIMECYCLE_MODIFIER_STRENGTH, 1.0f);
                notify("All visual FX reset");
            });
        }));

    return p;
}

MenuPage Trainer::build_world_pop_page() {
    PopulationState pst{};
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        pst = pop_;
    }

    MenuPage p{};
    p.id = "world_pop";
    p.subtitle = "TRAFFIC & POPULATION";

    p.rows.push_back(make_section("MODES & QUICK PRESETS"));
    p.rows.push_back(make_toggle("Ghost Town Mode (0x Traffic & Peds)",
        "Per-frame sets 0.0x traffic, random/parked vehicles, and peds + sweeps ambient population.",
        pst.ghost_town,
        [this](bool v) {
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                pop_.ghost_town = v;
            }
            enqueue([this, v]() {
                if (v) {
                    inv_.call<void>(natives::hash::SET_VEHICLE_DENSITY_MULTIPLIER_CAP, 0.0f);
                    last_veh_density_cap_ = 0.0f;
                    inv_.call<void>(natives::hash::CLEAR_AMBIENT_VEHICLE_POPULATION);
                    inv_.call<void>(natives::hash::CLEAR_ALL_PED_POPULATION, true, true, true);
                    notify("Ghost Town Mode ON (0x Traffic & Peds)");
                } else {
                    float restore_cap = 1.0f;
                    {
                        std::lock_guard<std::mutex> lk(state_mutex_);
                        restore_cap = std::max({1.0f,
                                                sanitize_density_mult(pop_.traffic_density),
                                                sanitize_density_mult(pop_.parked_density)});
                    }
                    inv_.call<void>(natives::hash::SET_VEHICLE_DENSITY_MULTIPLIER_CAP, restore_cap);
                    last_veh_density_cap_ = restore_cap;
                    notify("Ghost Town Mode OFF");
                }
            });
        }));

    p.rows.push_back(make_action("Quick Preset: Rush Hour Chaos (3x Traffic & Crowds)",
        "Raises persistent vehicle density cap to 3.0x and maximizes traffic & ped crowds.",
        [this]() {
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                pop_.ghost_town = false;
                pop_.traffic_density = 3.0f;
                pop_.parked_density = 3.0f;
                pop_.ped_density = 3.0f;
                pop_.scenario_ped_density = 1.0f;
                pop_.disable_road_pop = false;
            }
            enqueue([this]() {
                inv_.call<void>(natives::hash::ENABLE_AMBIENT_ROAD_POPULATION);
                inv_.call<void>(natives::hash::SET_VEHICLE_DENSITY_MULTIPLIER_CAP, 3.0f);
                last_veh_density_cap_ = 3.0f;
                inv_.call<void>(natives::hash::INSTANTLY_FILL_VEHICLE_POPULATION);
                inv_.call<void>(natives::hash::INSTANTLY_FILL_PED_POPULATION);
                notify("Preset: Rush Hour Chaos (3x Traffic & Crowds)");
            });
        }));

    p.rows.push_back(make_action("Quick Preset: Normal Population (1x)",
        "Restores 1.0x traffic & ped density and resets persistent vehicle density cap to 1.0x.",
        [this]() {
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                pop_.ghost_town = false;
                pop_.traffic_density = 1.0f;
                pop_.parked_density = 1.0f;
                pop_.ped_density = 1.0f;
                pop_.scenario_ped_density = 1.0f;
                pop_.disable_road_pop = false;
            }
            enqueue([this]() {
                inv_.call<void>(natives::hash::ENABLE_AMBIENT_ROAD_POPULATION);
                inv_.call<void>(natives::hash::SET_VEHICLE_DENSITY_MULTIPLIER_CAP, 1.0f);
                last_veh_density_cap_ = 1.0f;
                notify("Preset: Normal Population (1x)");
            });
        }));

    p.rows.push_back(make_section("DENSITY MULTIPLIERS"));
    p.rows.push_back(make_float_slider("Traffic Density Multiplier",
        "Ambient traffic density (0.0x..3.0x). Calls _SET_VEHICLE_DENSITY_MULTIPLIER_CAP when > 1.0x.",
        sanitize_density_mult(pst.traffic_density), kMinDensityMult, kMaxDensityMult, 0.1f, "%.1fx",
        [this](float v) {
            const float clamped = sanitize_density_mult(v);
            std::lock_guard<std::mutex> lk(state_mutex_);
            pop_.traffic_density = clamped;
            if (clamped > 0.0f) {
                pop_.ghost_town = false;
            }
        }));
    p.rows.push_back(make_float_slider("Parked Vehicle Density",
        "Parked vehicle density multiplier (0.0x..3.0x). Raises persistent cap when > 1.0x.",
        sanitize_density_mult(pst.parked_density), kMinDensityMult, kMaxDensityMult, 0.1f, "%.1fx",
        [this](float v) {
            const float clamped = sanitize_density_mult(v);
            std::lock_guard<std::mutex> lk(state_mutex_);
            pop_.parked_density = clamped;
            if (clamped > 0.0f) {
                pop_.ghost_town = false;
            }
        }));
    p.rows.push_back(make_float_slider("Ped Crowd Density Multiplier",
        "Ambient ped density (0.0x..3.0x unclamped); scenario ped setter clamped to 0.0x..1.0x.",
        sanitize_density_mult(pst.ped_density), kMinDensityMult, kMaxDensityMult, 0.1f, "%.1fx",
        [this](float v) {
            const float clamped = sanitize_density_mult(v);
            std::lock_guard<std::mutex> lk(state_mutex_);
            pop_.ped_density = clamped;
            if (clamped > 0.0f) {
                pop_.ghost_town = false;
            }
        }));
    p.rows.push_back(make_float_slider("Scenario Ped Density",
        "Sidewalk scenario ped density (0.0x..1.0x; reduction-only vminss in 1.0.2.1).",
        sanitize_unit_float(pst.scenario_ped_density, 1.0f), 0.0f, 1.0f, 0.1f, "%.1fx",
        [this](float v) {
            const float clamped = sanitize_unit_float(v, 1.0f);
            std::lock_guard<std::mutex> lk(state_mutex_);
            pop_.scenario_ped_density = clamped;
        }));

    p.rows.push_back(make_section("AREA CLEANUP"));

    const int radius_idx = std::clamp(pst.clear_area_radius_idx, 0, static_cast<int>(kClearAreaRadii.size()) - 1);
    const float selected_radius = kClearAreaRadii[static_cast<std::size_t>(radius_idx)];
    char rad_badge[24]{};
    std::snprintf(rad_badge, sizeof(rad_badge), "%.0fm", static_cast<double>(selected_radius));

    p.rows.push_back(make_choice(
        "Clear Area Radius",
        "Radius around the player for Clear Everything, Clear Vehicles, Clear NPCs / Peds, and Keep Area Clear.",
        {"25 m", "50 m", "100 m", "200 m"},
        radius_idx,
        [this](int idx) {
            const int clamped = std::clamp(idx, 0, static_cast<int>(kClearAreaRadii.size()) - 1);
            std::lock_guard<std::mutex> lk(state_mutex_);
            pop_.clear_area_radius_idx = clamped;
        }));

    p.rows.push_back(make_toggle(
        "Spare Story Mission Entities",
        "Skips story mission characters & vehicles (population type 7) during Clear Area sweeps so missions never break.",
        pst.clear_spare_mission_entities,
        [this](bool v) {
            std::lock_guard<std::mutex> lk(state_mutex_);
            pop_.clear_spare_mission_entities = v;
        }));

    p.rows.push_back(make_action(
        "Clear Everything (Radius)",
        "Removes non-protected vehicles, peds, fires, and decals within the selected radius. Never deletes player, current/last vehicle, bodyguards, or preserved protagonist.",
        [this]() {
            enqueue([this]() {
                int ridx = 2;
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    ridx = std::clamp(pop_.clear_area_radius_idx, 0, static_cast<int>(kClearAreaRadii.size()) - 1);
                }
                (void)clear_area_entities(ClearAreaMode::Everything, kClearAreaRadii[static_cast<std::size_t>(ridx)], false);
            });
        },
        rad_badge));

    p.rows.push_back(make_action(
        "Clear Vehicles (Radius)",
        "Deletes non-protected vehicles (and their non-protected occupants) within the selected radius. Always spares your current and last vehicle.",
        [this]() {
            enqueue([this]() {
                int ridx = 2;
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    ridx = std::clamp(pop_.clear_area_radius_idx, 0, static_cast<int>(kClearAreaRadii.size()) - 1);
                }
                (void)clear_area_entities(ClearAreaMode::Vehicles, kClearAreaRadii[static_cast<std::size_t>(ridx)], false);
            });
        },
        rad_badge));

    p.rows.push_back(make_action(
        "Clear NPCs / Peds (Radius)",
        "Deletes non-protected pedestrians within the selected radius. Always spares player, preserved protagonist, bodyguards, and passengers in your vehicle.",
        [this]() {
            enqueue([this]() {
                int ridx = 2;
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    ridx = std::clamp(pop_.clear_area_radius_idx, 0, static_cast<int>(kClearAreaRadii.size()) - 1);
                }
                (void)clear_area_entities(ClearAreaMode::Peds, kClearAreaRadii[static_cast<std::size_t>(ridx)], false);
            });
        },
        rad_badge));

    p.rows.push_back(make_toggle(
        "Keep Area Clear",
        "Silently sweeps non-protected vehicles and peds within the selected radius every 1.5s while moving.",
        pst.keep_area_clear,
        [this](bool v) {
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                pop_.keep_area_clear = v;
            }
            notify(v ? "Keep Area Clear ON" : "Keep Area Clear OFF");
        }));

    p.rows.push_back(make_action("Clear Area Around Player (100m)",
        "Clears non-protected vehicles, peds, fires, and decals within 100m via verified 1.0.2.1 pool sweeps + MISC::CLEAR_AREA.",
        [this]() {
            enqueue([this]() {
                (void)clear_area_entities(ClearAreaMode::Everything, 100.0f, false);
            });
        }));
    p.rows.push_back(make_action("Clear Ambient Traffic Now", "Clears ambient road & vehicle population immediately.",
        [this]() {
            enqueue([this]() {
                inv_.call<void>(natives::hash::CLEAR_AMBIENT_VEHICLE_POPULATION);
                inv_.call<void>(natives::hash::CLEAR_AMBIENT_ROAD_POPULATION);
                notify("Ambient traffic cleared");
            });
        }));
    p.rows.push_back(make_action("Clear All Ambient Peds Now", "Clears all ambient pedestrians.",
        [this]() {
            enqueue([this]() {
                inv_.call<void>(natives::hash::CLEAR_ALL_PED_POPULATION, true, true, true);
                notify("Ambient peds cleared");
            });
        }));
    p.rows.push_back(make_action("Instantly Repopulate World", "Refills vehicle and pedestrian population around you.",
        [this]() {
            enqueue([this]() {
                inv_.call<void>(natives::hash::INSTANTLY_FILL_VEHICLE_POPULATION);
                inv_.call<void>(natives::hash::INSTANTLY_FILL_PED_POPULATION);
                notify("Repopulating traffic & peds...");
            });
        }));
    p.rows.push_back(make_action("Reset Population Defaults",
        "Restores all density sliders & persistent caps to 1.0x and ambient spawners.",
        [this]() {
            { std::lock_guard<std::mutex> lk(state_mutex_); pop_ = PopulationState{}; }
            enqueue([this]() {
                inv_.call<void>(natives::hash::SET_VEHICLE_DENSITY_MULTIPLIER_CAP, 1.0f);
                last_veh_density_cap_ = 1.0f;
                inv_.call<void>(natives::hash::ENABLE_AMBIENT_ROAD_POPULATION);
                inv_.call<void>(natives::hash::SET_RANDOM_BOATS, true);
                inv_.call<void>(natives::hash::SET_RANDOM_TRAINS, true);
                inv_.call<void>(natives::hash::SET_CREATE_RANDOM_COPS, true);
                notify("Population defaults restored");
            });
        }));

    p.rows.push_back(make_section("AMBIENT SPAWNERS"));
    p.rows.push_back(make_toggle("Disable Road Population", "Disables ambient road traffic.", pst.disable_road_pop,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); pop_.disable_road_pop = v; }
            enqueue([this, v]() {
                if (v) {
                    inv_.call<void>(natives::hash::DISABLE_AMBIENT_ROAD_POPULATION, true, true);
                    notify("Ambient road population disabled");
                } else {
                    inv_.call<void>(natives::hash::ENABLE_AMBIENT_ROAD_POPULATION);
                    notify("Ambient road population enabled");
                }
            });
        }));
    p.rows.push_back(make_toggle("Random Boats", "Enables or disables ambient boat traffic.", pst.random_boats,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); pop_.random_boats = v; }
            enqueue([this, v]() { inv_.call<void>(natives::hash::SET_RANDOM_BOATS, v); });
        }));
    p.rows.push_back(make_toggle("Random Trains", "Enables or disables ambient trains.", pst.random_trains,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); pop_.random_trains = v; }
            enqueue([this, v]() { inv_.call<void>(natives::hash::SET_RANDOM_TRAINS, v); });
        }));
    p.rows.push_back(make_toggle("Random Cops", "Enables or disables ambient patrol cops.", pst.random_cops,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); pop_.random_cops = v; }
            enqueue([this, v]() { inv_.call<void>(natives::hash::SET_CREATE_RANDOM_COPS, v); });
        }));

    return p;
}

MenuPage Trainer::build_time_page() {
    WorldState wst{};
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        wst = world_;
    }

    MenuPage p{};
    p.id = "world_time";
    p.subtitle = "TIME OF DAY";

    auto add_time_preset = [&](const char* label, int32_t hour, int32_t minute) {
        const int32_t safe_h = std::clamp(hour, 0, 23);
        const int32_t safe_m = std::clamp(minute, 0, 59);
        p.rows.push_back(make_action(label, "Sets the in-game clock to this time via 4-arg CLOCK::SET_CLOCK_TIME.",
            [this, label, safe_h, safe_m]() {
                enqueue([this, label, safe_h, safe_m]() {
                    inv_.call<void>(natives::hash::SET_CLOCK_TIME, safe_h, safe_m, static_cast<int32_t>(0), true);
                    notify(std::string("Time: ") + label);
                });
            }));
    };

    add_time_preset("Morning (08:00)",    8,  0);
    add_time_preset("Noon (12:00)",      12,  0);
    add_time_preset("Afternoon (16:00)", 16,  0);
    add_time_preset("Sunset (19:30)",    19, 30);
    add_time_preset("Night (23:00)",     23,  0);
    add_time_preset("Midnight (00:00)",   0,  0);

    p.rows.push_back(make_section("CLOCK CONTROLS"));

    p.rows.push_back(make_action("+1 Hour", "Advances the in-game clock by one hour.",
        [this]() {
            enqueue([this]() {
                const int32_t cur_h = inv_.call<int32_t>(natives::hash::GET_CLOCK_HOURS);
                const int32_t h = (((cur_h + 1) % 24) + 24) % 24;
                const int32_t m = std::clamp(inv_.call<int32_t>(natives::hash::GET_CLOCK_MINUTES), 0, 59);
                inv_.call<void>(natives::hash::SET_CLOCK_TIME, h, m, static_cast<int32_t>(0), true);
                char buf[32]{};
                std::snprintf(buf, sizeof(buf), "Time: %02d:%02d", h, m);
                notify(buf);
            });
        }));

    p.rows.push_back(make_action("-1 Hour", "Rewinds the in-game clock by one hour.",
        [this]() {
            enqueue([this]() {
                const int32_t cur_h = inv_.call<int32_t>(natives::hash::GET_CLOCK_HOURS);
                const int32_t h = (((cur_h + 23) % 24) + 24) % 24;
                const int32_t m = std::clamp(inv_.call<int32_t>(natives::hash::GET_CLOCK_MINUTES), 0, 59);
                inv_.call<void>(natives::hash::SET_CLOCK_TIME, h, m, static_cast<int32_t>(0), true);
                char buf[32]{};
                std::snprintf(buf, sizeof(buf), "Time: %02d:%02d", h, m);
                notify(buf);
            });
        }));

    p.rows.push_back(make_toggle("Freeze Time", "Pauses progression of the in-game clock via PAUSE_CLOCK(bool).", wst.freeze_time,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); world_.freeze_time = v; }
            enqueue([this, v]() {
                if (scarlett::set_clock_paused_safe(inv_, v)) {
                    notify(v ? "Clock paused" : "Clock resumed");
                } else {
                    log(VISE_LOG_WARN, "set_clock_paused_safe failed for camera clock pause toggle");
                    notify("Clock pause failed (clock global not writable)");
                }
            });
        }));

    p.rows.push_back(make_choice(
        "Slow-Motion Preset",
        "Quick-select simulation time scale: 1.0x, 0.5x, 0.25x, or 0.1x (MISC::SET_TIME_SCALE; restored to 1.0x on unload).",
        {"1.0x", "0.5x", "0.25x", "0.1x"},
        time_scale_to_preset_index(wst.time_scale),
        [this](int idx) {
            const int safe_idx = std::clamp(idx, 0, static_cast<int>(kSlowMoTimeScalePresets.size()) - 1);
            const float clamped = sanitize_time_scale(kSlowMoTimeScalePresets[static_cast<std::size_t>(safe_idx)]);
            { std::lock_guard<std::mutex> lk(state_mutex_); world_.time_scale = clamped; }
            enqueue([this, clamped]() {
                inv_.call<void>(natives::hash::SET_TIME_SCALE, clamped);
                char buf[48]{};
                std::snprintf(buf, sizeof(buf), "Time Scale: %.2fx", static_cast<double>(clamped));
                notify(buf);
            });
        }));

    p.rows.push_back(make_float_slider("Clock Speed", "Scales how fast in-game minutes pass (0.2x to 10.0x).",
        wst.clock_speed_mult, 0.2f, 10.0f, 0.2f, "%.1fx",
        [this](float v) {
            const float clamped = std::clamp(v, 0.2f, 10.0f);
            { std::lock_guard<std::mutex> lk(state_mutex_); world_.clock_speed_mult = clamped; }
            enqueue([this, clamped]() {
                if (!orig_ms_per_game_minute_.has_value()) {
                    const int32_t cur = inv_.call<int32_t>(natives::hash::GET_MS_PER_GAME_MINUTE);
                    if (cur >= 1 && cur <= 600000) {
                        orig_ms_per_game_minute_ = cur;
                    }
                }
                if (orig_ms_per_game_minute_.has_value()) {
                    const int32_t target = static_cast<int32_t>(std::clamp<long>(
                        std::lround(static_cast<double>(*orig_ms_per_game_minute_) / clamped), 1L, 600000L));
                    inv_.call<void>(natives::hash::SET_MS_PER_GAME_MINUTE, target);
                }
            });
        }));

    return p;
}

LuauScriptSnapshot Trainer::luau_snapshot(bool force_refresh) {
    constexpr auto kRefreshInterval = std::chrono::milliseconds(1500);
    const auto now = std::chrono::steady_clock::now();

    LuauScriptManager mgr_copy;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        if (!force_refresh && luau_snapshot_loaded_ && (now - luau_last_scan_) < kRefreshInterval) {
            return luau_snapshot_;
        }
        mgr_copy = luau_mgr_;
    }

    LuauScriptSnapshot fresh = mgr_copy.scan();
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        luau_snapshot_ = fresh;
        luau_snapshot_loaded_ = true;
        luau_last_scan_ = now;
    }
    return fresh;
}

MenuPage Trainer::build_luau_scripts_page() {
    const LuauScriptSnapshot snap = luau_snapshot(false);
    const auto dir_u8 = snap.scripts_dir.u8string();
    const std::string dir_str(reinterpret_cast<const char*>(dir_u8.data()), dir_u8.size());

    MenuPage p{};
    p.id = "luau_scripts";
    p.subtitle = "LUAU SCRIPTS (" + std::to_string(snap.active_count) + "/" +
                 std::to_string(kLuauActiveScriptLimit) + ")";

    p.rows.push_back(make_action(
        "Refresh List",
        "Rescans " + (dir_str.empty() ? std::string("scripts/") : dir_str) +
            " for active, disabled, and example .luau mods.",
        [this]() {
            const auto fresh = luau_snapshot(true);
            if (fresh.scripts_dir_rejected) {
                notify("Scripts folder rejected (symlink)");
            } else if (!fresh.scripts_dir_exists) {
                notify("Scripts folder not found");
            } else {
                notify("Luau scripts: " + std::to_string(fresh.active_count) + " active, " +
                       std::to_string(fresh.disabled_count) + " disabled");
            }
        },
        std::to_string(snap.scripts.size()) + " found"));

    p.rows.push_back(make_action(
        "Reload All Active Scripts",
        "Touches every active .luau file's timestamp so vise-luau.asi hot-reloads them in place.",
        [this]() {
            LuauScriptManager mgr_copy;
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                mgr_copy = luau_mgr_;
            }
            const auto res = mgr_copy.reload_all_active();
            (void)luau_snapshot(true);
            notify(res.message);
        },
        std::to_string(snap.active_count) + " active"));

    p.rows.push_back(make_action(
        "Create Starter Script",
        "Generates a clean starter_demo.luau template inside scripts/ ready for live hot-reload.",
        [this]() {
            LuauScriptManager mgr_copy;
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                mgr_copy = luau_mgr_;
            }
            const auto res = mgr_copy.create_starter_script();
            (void)luau_snapshot(true);
            notify(res.message);
        },
        "NEW"));

    if (!snap.examples.empty()) {
        MenuRow ex_row = make_submenu(
            "Import / Install Example Mod",
            "Browse " + std::to_string(snap.examples.size()) +
                " example .luau mod(s) in scripts/examples/ and copy one into scripts/ live.",
            "luau_examples");
        ex_row.on_activate = [this]() {
            (void)luau_snapshot(true);
        };
        p.rows.push_back(std::move(ex_row));
    }

    if (snap.scripts_dir_rejected) {
        p.rows.push_back(make_section("SCRIPTS FOLDER ERROR"));
        p.rows.push_back(make_action(
            "Scripts Folder Rejected",
            "Refused symlinked or non-directory scripts path: " + dir_str,
            [this]() {
                (void)luau_snapshot(true);
                notify("Scripts path rejected (must be a real directory)");
            },
            "SYMLINK"));
        return p;
    }

    if (!snap.scripts_dir_exists) {
        p.rows.push_back(make_section("SCRIPTS FOLDER"));
        p.rows.push_back(make_action(
            "Scripts Folder Missing",
            "Expected folder: " + (dir_str.empty() ? std::string("<unknown>") : dir_str) +
                ". Create it and choose Refresh List.",
            [this, dir_str]() {
                (void)luau_snapshot(true);
                notify("Missing: " + (dir_str.empty() ? std::string("scripts/") : dir_str));
            },
            "MISSING"));
        return p;
    }

    p.rows.push_back(make_section(
        "SCRIPTS (" + std::to_string(snap.active_count) + " ACTIVE / " +
        std::to_string(snap.disabled_count) + " DISABLED)"));

    if (snap.scripts.empty()) {
        p.rows.push_back(make_action(
            "No .luau Scripts Found",
            "Place .luau files in " + dir_str +
                (snap.examples.empty() ? "." : " or install one from Import / Install Example Mod."),
            [this]() {
                const auto fresh = luau_snapshot(true);
                notify("Found " + std::to_string(fresh.scripts.size()) + " .luau script(s)");
            },
            "EMPTY"));
        return p;
    }

    for (const auto& entry : snap.scripts) {
        std::string desc;
        if (entry.active) {
            desc = "[ACTIVE] " + entry.display_name + " (" + format_script_size(entry.size_bytes) +
                   (entry.oversized ? ", >64 KB limit!" : "") +
                   ") - Enter/A: Disable | X/F7: Hot-Reload.";
        } else {
            desc = "[DISABLED] " + entry.display_name + " (" + format_script_size(entry.size_bytes) +
                   (entry.oversized ? ", >64 KB limit!" : "") +
                   ") - Enter/A: Enable & hot-load live.";
        }

        const std::string fname = entry.filename;
        const bool was_active = entry.active;
        MenuRow row = make_toggle(
            entry.filename,
            std::move(desc),
            entry.active,
            [this, fname](bool enable) {
                LuauScriptManager mgr_copy;
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    mgr_copy = luau_mgr_;
                }
                const auto res = mgr_copy.toggle_script(fname, enable);
                (void)luau_snapshot(true);
                notify(res.message);
            });
        row.right_text = format_script_size(entry.size_bytes) + (entry.oversized ? "!" : "");
        row.on_secondary = [this, fname, was_active]() {
            if (!was_active) {
                notify("Enable " + fname + " first to hot-reload");
                return;
            }
            LuauScriptManager mgr_copy;
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                mgr_copy = luau_mgr_;
            }
            const auto res = mgr_copy.reload_script(fname);
            (void)luau_snapshot(true);
            notify(res.message);
        };
        p.rows.push_back(std::move(row));
    }

    if (snap.active_count > 0u) {
        p.rows.push_back(make_section("HOT-RELOAD ACTIVE"));
        for (const auto& entry : snap.scripts) {
            if (!entry.active) {
                continue;
            }
            const std::string fname = entry.filename;
            p.rows.push_back(make_action(
                "Reload " + entry.filename,
                "Touches last-write timestamp of " + entry.filename +
                    " so vise-luau.asi immediately reloads it in place.",
                [this, fname]() {
                    LuauScriptManager mgr_copy;
                    {
                        std::lock_guard<std::mutex> lk(state_mutex_);
                        mgr_copy = luau_mgr_;
                    }
                    const auto res = mgr_copy.reload_script(fname);
                    (void)luau_snapshot(true);
                    notify(res.message);
                },
                "RELOAD"));
        }
    }

    return p;
}

MenuPage Trainer::build_luau_examples_page() {
    const LuauScriptSnapshot snap = luau_snapshot(false);

    MenuPage p{};
    p.id = "luau_examples";
    p.subtitle = "EXAMPLE LUAU MODS (" + std::to_string(snap.examples.size()) + ")";

    p.rows.push_back(make_action(
        "Refresh Examples",
        "Rescans scripts/examples/ for installable .luau mods.",
        [this]() {
            const auto fresh = luau_snapshot(true);
            notify("Examples available: " + std::to_string(fresh.examples.size()));
        },
        std::to_string(snap.examples.size()) + " found"));

    p.rows.push_back(make_section("SCRIPTS/EXAMPLES"));

    if (snap.examples.empty()) {
        p.rows.push_back(make_action(
            "No Example Scripts Found",
            "Place .luau example mods inside scripts/examples/ and choose Refresh Examples.",
            [this]() {
                (void)luau_snapshot(true);
                notify("No example .luau scripts found");
            },
            "EMPTY"));
        return p;
    }

    for (const auto& ex : snap.examples) {
        const std::string size_str = format_script_size(ex.size_bytes);
        std::string badge = "INSTALL";
        std::string desc;
        if (ex.active_installed) {
            badge = "ACTIVE";
            desc = ex.display_name + " (" + size_str + ") is already active in scripts/.";
        } else if (ex.already_installed) {
            badge = "DISABLED";
            desc = ex.display_name + " (" + size_str +
                   ") is already installed in scripts/.disabled/ - toggle it ON in Luau Scripts.";
        } else {
            desc = "Copies examples/" + ex.filename + " (" + size_str +
                   ") into scripts/ to activate it live.";
        }

        const std::string fname = ex.filename;
        p.rows.push_back(make_action(
            ex.filename,
            std::move(desc),
            [this, fname]() {
                LuauScriptManager mgr_copy;
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    mgr_copy = luau_mgr_;
                }
                const auto res = mgr_copy.install_example(fname, false);
                (void)luau_snapshot(true);
                notify(res.message);
            },
            std::move(badge)));
    }

    return p;
}

MenuPage Trainer::build_misc_page() {
    MiscState mst{};
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        mst = misc_;
    }

    MenuPage p{};
    p.id = "misc";
    p.subtitle = "MISC & RADIO";

    p.rows.push_back(make_submenu(
        "Live Diagnostics",
        "Inspect live protagonist, XYZ/heading, Leonida region, vehicle health/fuel, wanted, radio, and Luau status.",
        "misc_diagnostics"));

    p.rows.push_back(make_action("Next Radio Track", "Skips forward to the next track on the active radio station.",
        [this]() {
            enqueue([this]() {
                inv_.call<void>(natives::hash::SKIP_RADIO_FORWARD);
                notify("Skipped radio track");
            });
        }));

    p.rows.push_back(make_toggle("Hide HUD", "Toggles the game's global HUD visibility.", mst.hide_hud,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); misc_.hide_hud = v; }
            enqueue([this, v]() { inv_.call<void>(natives::hash::SET_HUD_ENABLED, !v); });
        }));

    p.rows.push_back(make_toggle("Hide Minimap", "Toggles minimap visibility override.", mst.hide_minimap,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); misc_.hide_minimap = v; }
            enqueue([this, v]() { inv_.call<void>(natives::hash::SET_SHOW_MINIMAP_OVERRIDE, !v); });
        }));

    p.rows.push_back(make_action("Clear Timecycle Modifier", "Removes any active screen/post-FX timecycle modifier.",
        [this]() {
            enqueue([this]() {
                inv_.call<void>(natives::hash::CLEAR_TIMECYCLE_MODIFIER);
                notify("Timecycle modifier cleared");
            });
        }));

    p.rows.push_back(make_toggle("Pause Game", "Pauses or resumes the game world simulation.", mst.game_paused,
        [this](bool v) {
            { std::lock_guard<std::mutex> lk(state_mutex_); misc_.game_paused = v; }
            enqueue([this, v]() { inv_.call<void>(natives::hash::SET_GAME_PAUSED, v); });
        }));

    return p;
}

MenuPage Trainer::build_live_diagnostics_page() {
    const LiveDiagnosticsSnapshot d = diagnostics_snapshot();
    const LuauScriptSnapshot luau_snap = luau_snapshot(false);
    const std::size_t active_luau = luau_snap.scripts_dir_exists
        ? luau_snap.active_count
        : d.active_luau_scripts;

    const char* region = classify_leonida_region(d.player_x, d.player_y);
    const float deg = normalize_heading_deg(d.heading_rad);
    const float mph = d.speed_kmh * 0.621371f;

    char protag_buf[64]{};
    const char* protag_label = d.protagonist_name.empty() ? "Unknown" : d.protagonist_name.c_str();
    std::snprintf(protag_buf, sizeof(protag_buf), "%s (0x%08X)", protag_label, d.protagonist_hash);

    char xyz_buf[64]{};
    std::snprintf(xyz_buf, sizeof(xyz_buf), "%.1f, %.1f, %.1f",
                  static_cast<double>(d.player_x),
                  static_cast<double>(d.player_y),
                  static_cast<double>(d.player_z));

    char hdg_buf[64]{};
    std::snprintf(hdg_buf, sizeof(hdg_buf), "%.1f deg / %.2f rad",
                  static_cast<double>(deg),
                  static_cast<double>(d.heading_rad));

    std::string veh_model_right = "On Foot";
    std::string veh_model_desc = "Currently on foot (not inside a vehicle).";
    std::string veh_speed_right = "0 KM/H | 0 MPH";
    std::string veh_rpm_right = "N/A";
    std::string veh_eng_right = "N/A";
    std::string veh_fuel_right = "N/A";
    std::string veh_plate_right = "N/A";

    if (d.in_vehicle) {
        char mhash_buf[32]{};
        std::snprintf(mhash_buf, sizeof(mhash_buf), "0x%016llX",
                      static_cast<unsigned long long>(d.vehicle_model_hash));
        veh_model_right = mhash_buf;
        if (!d.vehicle_display_name.empty()) {
            veh_model_desc = "Active vehicle: " + d.vehicle_display_name + " (" + mhash_buf + ").";
        } else {
            veh_model_desc = std::string("Active vehicle 64-bit MurmurHash3 model key: ") + mhash_buf + ".";
        }

        char spd_buf[64]{};
        std::snprintf(spd_buf, sizeof(spd_buf), "%.0f KM/H | %.0f MPH",
                      static_cast<double>(d.speed_kmh),
                      static_cast<double>(mph));
        veh_speed_right = spd_buf;

        if (d.engine_rpm >= 0.0f && std::isfinite(d.engine_rpm)) {
            veh_rpm_right = format_engine_rpm(d.engine_rpm);
        }

        char eng_buf[32]{};
        std::snprintf(eng_buf, sizeof(eng_buf), "%.0f%%", static_cast<double>(d.engine_health_pct));
        veh_eng_right = eng_buf;

        if (d.fuel_pct >= 0.0f) {
            char fuel_buf[32]{};
            std::snprintf(fuel_buf, sizeof(fuel_buf), "%.0f%%", static_cast<double>(d.fuel_pct));
            veh_fuel_right = fuel_buf;
        }

        if (!d.license_plate_text.empty()) {
            veh_plate_right = d.license_plate_text;
        }
    }

    const int wanted = std::clamp(d.wanted_level, 0, kMaxWantedStars);
    const std::string wanted_right = std::to_string(wanted) + " / 6 Stars";
    const std::string radio_right = format_radio_hash(d.radio_station_hash);
    const std::string luau_right = std::to_string(active_luau) + " / " + std::to_string(kLuauActiveScriptLimit);

    MenuPage p{};
    p.id = "misc_diagnostics";
    p.subtitle = "LIVE DIAGNOSTICS";

    p.rows.push_back(make_section("PLAYER & REGION"));
    p.rows.push_back(make_action(
        "Protagonist",
        "Active protagonist identity and 32-bit persCharHash (Jason 0x072B3FF4 / Lucia 0xD058819F).",
        {},
        protag_buf));
    p.rows.push_back(make_action(
        "Player XYZ",
        "Live world coordinates (X, Y, Z) updated on the game script tick.",
        {},
        xyz_buf));
    p.rows.push_back(make_action(
        "Heading",
        "Live entity heading in degrees [0..360) and native Scarlett radians.",
        {},
        hdg_buf));
    p.rows.push_back(make_action(
        "Leonida Region",
        "Map sector derived from verified 1.0.2.1 Leonida coordinate bounds.",
        {},
        region));
    {
        char st_buf[48]{};
        if (d.street_hash != 0u) {
            std::snprintf(st_buf, sizeof(st_buf), "0x%08X", d.street_hash);
        } else {
            std::snprintf(st_buf, sizeof(st_buf), "None");
        }
        p.rows.push_back(make_action(
            "Street Hash",
            "Live JOAAT32 street hash via PATH::GET_STREET_NAME_AT_COORD (0x4B3E1B3FD14BEF8D).",
            {},
            st_buf));

        char road_buf[48]{};
        if (d.road_speed_limit_mph >= 0.0f && std::isfinite(d.road_speed_limit_mph)) {
            std::snprintf(road_buf, sizeof(road_buf), "%s | %.0f MPH",
                          d.on_road ? "On Road" : "Off Road",
                          static_cast<double>(d.road_speed_limit_mph));
        } else {
            std::snprintf(road_buf, sizeof(road_buf), "%s", d.on_road ? "On Road" : "Off Road");
        }
        p.rows.push_back(make_action(
            "Road / Speed Limit",
            "Live PATH::IS_POINT_ON_ROAD + PATH::_GET_ROAD_NODE_SPEED_LIMIT status.",
            {},
            road_buf));
    }

    p.rows.push_back(make_section("CURRENT VEHICLE"));
    p.rows.push_back(make_action("Vehicle Model Hash", veh_model_desc, {}, veh_model_right));
    p.rows.push_back(make_action(
        "Vehicle Speed",
        "Live entity velocity in both KM/H and MPH.",
        {},
        veh_speed_right));
    p.rows.push_back(make_action(
        "Engine RPM",
        "Live CVehicleECS_C12 average engine RPM via GET_VEHICLE_ENVEFF_SCALE (0xC69FD0AC27EBDCDC).",
        {},
        veh_rpm_right));
    p.rows.push_back(make_action(
        "Engine Health",
        "Normalized 1.0.2.1 engine health [0..100%] via GET_VEHICLE_ENGINE_HEALTH.",
        {},
        veh_eng_right));
    p.rows.push_back(make_action(
        "Fuel Level",
        "Current multi-tank petrol fraction [0..100%] via GET_VEHICLE_PETROL_CAPACITY_AND_LEVEL.",
        {},
        veh_fuel_right));
    p.rows.push_back(make_action(
        "License Plate",
        "Live decoded 1.0.2.1 CPlateData text (max 8 chars via 0x012941F0).",
        {},
        veh_plate_right));

    p.rows.push_back(make_section("WORLD & RUNTIME"));
    p.rows.push_back(make_action(
        "Wanted Level",
        "Current 1.0.2.1 eWantedLevel star rating (0..6).",
        {},
        wanted_right));
    p.rows.push_back(make_action(
        "Active Radio Station",
        "Live AUDIO::_GET_PLAYER_RADIO_STATION_HASH readout.",
        {},
        radio_right));
    p.rows.push_back(make_action(
        "Active Luau Scripts",
        "Active scripts in scripts/ out of vise-luau's 8-script limit.",
        {},
        luau_right));
    p.rows.push_back(make_action(
        "VISE Menu Build",
        "Loaded plugin version and target GTA VI build.",
        {},
        kViseMenuBuildInfo));

    p.rows.push_back(make_section("QUICK ACTIONS"));
    p.rows.push_back(make_action(
        "Log Full Telemetry Snapshot",
        "Writes a crisp one-line telemetry summary (protagonist, XYZ, region, vehicle, wanted, radio, Luau) to vise.log.",
        [this]() {
            const std::string line = format_telemetry_snapshot_line();
            log(VISE_LOG_INFO, line);
            notify("Telemetry snapshot logged to vise.log");
        },
        "LOG"));
    p.rows.push_back(make_action(
        "Save Current Spot to Bookmarks",
        "Saves your current coordinates & heading as a custom teleport bookmark in vise-menu-settings.json.",
        [this]() {
            enqueue([this]() {
                const auto ped = get_player_ped();
                if (!ped.valid()) {
                    notify("Player unavailable");
                    return;
                }
                save_current_position_bookmark(ped);
            });
        },
        "SAVE"));

    return p;
}

MenuPage Trainer::build_loadouts_page() {
    std::vector<LoadoutPreset> presets;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        presets = loadouts_.presets();
    }

    MenuPage p{};
    p.id = "loadouts";
    p.subtitle = "LOADOUT PRESETS (" + std::to_string(presets.size()) + ")";
    p.searchable = presets.size() >= 6u;

    p.rows.push_back(make_section("CAPTURE & MANAGE"));

    p.rows.push_back(make_action(
        "Save Current Loadout",
        "Snapshots current vehicle model, paint slot items, plate, toggles, equipped weapon, and position to loadouts.json.",
        [this]() {
            enqueue([this]() {
                LoadoutPreset snap{};
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    snap.god_mode = self_.god_mode;
                    snap.super_jump = self_.super_jump;
                    snap.fast_run_mult = self_.fast_run_mult;
                    snap.never_wanted = wanted_.never_wanted;
                    snap.infinite_ammo = weapon_.infinite_ammo;
                    snap.no_reload = weapon_.no_reload;
                    snap.vehicle_god_mode = vehicle_.god_mode;
                    snap.bulletproof_tyres = vehicle_.bulletproof_tyres;
                    snap.infinite_nitrous = vehicle_.infinite_nitrous;
                    snap.paint_preset_name = vehicle_.last_paint_preset_name;
                    snap.vehicle_model = last_spawned_model_;
                }

                if (inv_.ready()) {
                    const auto ped = get_player_ped();
                    if (ped.valid()) {
                        const auto pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, ped, true);
                        if (std::isfinite(pos.x) && std::isfinite(pos.y) && std::isfinite(pos.z)) {
                            snap.has_position = true;
                            snap.pos_x = pos.x;
                            snap.pos_y = pos.y;
                            snap.pos_z = pos.z;
                            const float h = inv_.call<float>(natives::hash::GET_ENTITY_HEADING, ped);
                            snap.heading_rad = std::isfinite(h) ? h : 0.0f;
                        }
                        uint32_t weap = 0u;
                        if (inv_.call<bool>(natives::hash::GET_CURRENT_PED_WEAPON, ped, &weap,
                                            static_cast<int32_t>(0), false)) {
                            snap.primary_weapon_hash = weap;
                        }
                        const auto veh = get_player_vehicle(ped);
                        if (veh.valid()) {
                            const uint64_t mhash = inv_.call<uint64_t>(natives::hash::GET_ENTITY_MODEL, veh);
                            if (const auto* entry = find_catalog_vehicle_by_hash(mhash)) {
                                snap.vehicle_model = entry->model;
                                snap.vehicle_display_name = entry->display;
                            }
                            const uint32_t p1 = inv_.call<uint32_t>(
                                natives::hash::GET_CURRENT_MOD_ITEM_IN_SLOT, veh, scarlett::kSlotPaint1);
                            const uint32_t p2 = inv_.call<uint32_t>(
                                natives::hash::GET_CURRENT_MOD_ITEM_IN_SLOT, veh, scarlett::kSlotPaint2);
                            if (p1 != 0u && p1 != 0xFFFFFFFFu) {
                                snap.paint_primary_mod_hash = p1;
                            }
                            if (p2 != 0u && p2 != 0xFFFFFFFFu) {
                                snap.paint_secondary_mod_hash = p2;
                            }
                            std::string plate;
                            if (scarlett::read_vehicle_plate_text(veh, plate)) {
                                snap.plate_text = std::move(plate);
                            }
                        }
                    }
                }

                std::string saved_name;
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    const std::string hint = !snap.vehicle_display_name.empty()
                        ? snap.vehicle_display_name
                        : (snap.has_position ? std::string(classify_leonida_region(snap.pos_x, snap.pos_y))
                                             : std::string("Loadout"));
                    snap.name = loadouts_.make_auto_name(hint);
                    saved_name = loadouts_.upsert(std::move(snap)).name;
                }
                const bool ok = save_loadouts();
                notify(ok ? ("Saved loadout: " + saved_name) : ("Saved loadout (disk write failed): " + saved_name));
            });
        },
        "SAVE"));

    p.rows.push_back(make_submenu(
        "Delete Loadout...",
        "Select any saved loadout preset to permanently remove from loadouts.json.",
        "loadouts_delete"));

    p.rows.push_back(make_section("SAVED LOADOUTS"));

    if (presets.empty()) {
        p.rows.push_back(make_action(
            "No Saved Loadouts Yet",
            "Use 'Save Current Loadout' above to snapshot your vehicle, paints, plate, toggles, and position.",
            nullptr,
            "Empty"));
    } else {
        for (std::size_t i = 0u; i < presets.size(); ++i) {
            const LoadoutPreset pr = presets[i];
            std::string desc = "Apply loadout '" + pr.name + "'";
            if (!pr.vehicle_display_name.empty()) {
                desc += " | Vehicle: " + pr.vehicle_display_name;
            }
            if (!pr.plate_text.empty()) {
                desc += " | Plate: " + pr.plate_text;
            }
            if (!pr.paint_preset_name.empty()) {
                desc += " | Paint: " + pr.paint_preset_name;
            }
            if (pr.has_position) {
                desc += " | Teleports to saved spot";
            }
            desc += " (Right/F7/X: Delete)";

            std::string badge = !pr.plate_text.empty()
                ? pr.plate_text
                : (!pr.vehicle_display_name.empty() ? pr.vehicle_display_name : "LOAD");

            MenuRow row = make_action(
                pr.name,
                std::move(desc),
                [this, pr]() {
                    apply_loadout_preset(pr);
                },
                std::move(badge));
            row.on_secondary = [this, pname = pr.name]() {
                bool removed = false;
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    removed = loadouts_.remove_by_name(pname);
                }
                if (removed) {
                    (void)save_loadouts();
                    notify("Deleted loadout: " + pname);
                }
            };
            p.rows.push_back(std::move(row));
        }
    }

    return p;
}

MenuPage Trainer::build_loadouts_delete_page() {
    std::vector<LoadoutPreset> presets;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        presets = loadouts_.presets();
    }

    MenuPage p{};
    p.id = "loadouts_delete";
    p.subtitle = "DELETE LOADOUT (" + std::to_string(presets.size()) + ")";

    if (presets.empty()) {
        p.rows.push_back(make_action(
            "No Saved Loadouts",
            "There are no saved loadouts to delete.",
            nullptr,
            "Empty"));
        return p;
    }

    for (std::size_t i = 0u; i < presets.size(); ++i) {
        const std::string pname = presets[i].name;
        p.rows.push_back(make_action(
            "Delete: " + pname,
            "Permanently deletes loadout '" + pname + "' from loadouts.json.",
            [this, pname]() {
                bool removed = false;
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    removed = loadouts_.remove_by_name(pname);
                }
                if (removed) {
                    (void)save_loadouts();
                    notify("Deleted loadout: " + pname);
                }
            },
            "DEL"));
    }

    p.rows.push_back(make_section("DANGER ZONE"));
    p.rows.push_back(make_action(
        "Clear All Loadouts",
        "Removes all saved loadout presets from loadouts.json.",
        [this]() {
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                loadouts_.clear();
            }
            (void)save_loadouts();
            notify("Cleared all saved loadouts");
        },
        "CLEAR"));

    return p;
}

void Trainer::set_extension_registry(PluginMenuRegistry* registry) noexcept {
    ext_registry_.store(registry, std::memory_order_release);
}

PluginMenuRegistry& Trainer::extension_registry() const noexcept {
    PluginMenuRegistry* custom = ext_registry_.load(std::memory_order_acquire);
    return custom ? *custom : global_plugin_menu_registry();
}

MenuPage Trainer::build_extensions_page() {
    auto& reg = extension_registry();
    const auto submenus = reg.snapshot_submenus();
    const auto root_items = reg.snapshot_items("");

    MenuPage p{};
    p.id = "extensions";
    p.subtitle = "EXTENSIONS & CUSTOM MENUS";
    p.searchable = (submenus.size() + root_items.size()) >= 8u;

    if (!root_items.empty()) {
        p.rows.push_back(make_section("QUICK ITEMS"));
        for (const auto& item : root_items) {
            const vise_menu_ext_handle_t h = item.handle;
            const std::string item_label = item.label;
            const std::string item_desc = item.description.empty()
                ? "Registered custom item."
                : item.description;
            if (item.kind == ExtItemKind::Toggle) {
                MenuRow r = make_toggle(item_label, item_desc, item.toggle_state,
                    [this, h, item_label](bool enabled) {
                        auto* reg_ptr = &extension_registry();
                        if (inv_.ready()) {
                            enqueue([reg_ptr, h, enabled]() {
                                (void)reg_ptr->invoke_toggle(h, enabled);
                            });
                        } else {
                            (void)reg_ptr->invoke_toggle(h, enabled);
                        }
                        notify(item_label + (enabled ? " ON" : " OFF"));
                    });
                r.right_text = (item.source == ExtSource::LuauJson) ? "Luau" : "Plugin";
                p.rows.push_back(std::move(r));
            } else {
                MenuRow r = make_action(item_label, item_desc,
                    [this, h]() {
                        auto* reg_ptr = &extension_registry();
                        if (inv_.ready()) {
                            enqueue([reg_ptr, h]() {
                                (void)reg_ptr->invoke_action(h);
                            });
                        } else {
                            (void)reg_ptr->invoke_action(h);
                        }
                    });
                r.right_text = (item.source == ExtSource::LuauJson) ? "Luau" : "Plugin";
                p.rows.push_back(std::move(r));
            }
        }
    }

    if (!submenus.empty()) {
        p.rows.push_back(make_section("REGISTERED SUBMENUS"));
        for (const auto& sub : submenus) {
            MenuRow r = make_submenu(
                sub.title,
                sub.description,
                "ext_" + sub.page_id);
            const char* tag = (sub.source == ExtSource::LuauJson) ? "Luau" : "Plugin";
            r.right_text = std::string(tag) + " (" + std::to_string(sub.item_count) + ")";
            p.rows.push_back(std::move(r));
        }
    }

    if (submenus.empty() && root_items.empty()) {
        p.rows.push_back(make_section("NO EXTENSIONS REGISTERED"));
        p.rows.push_back(make_action(
            "No custom plugin or script menus yet",
            "C++ .asi plugins can call GetProcAddress(vise-menu.asi, \"vise_menu_get_ext_v1\") to mount submenus. "
            "Luau scripts can write %LOCALAPPDATA%\\VISE\\custom_menu.json.",
            [this]() {
                notify("See %LOCALAPPDATA%\\VISE\\custom_menu.json or vise_menu_get_ext_v1()");
            }));
    }

    p.rows.push_back(make_section("SCRIPT BRIDGE"));
    p.rows.push_back(make_action(
        "Refresh Script Menus (custom_menu.json)",
        "Re-reads %LOCALAPPDATA%\\VISE\\custom_menu.json to pick up newly registered .luau script menus.",
        [this]() {
            if (extension_registry().sync_json_bridge(true)) {
                notify("Custom script menus reloaded");
            } else {
                notify("No custom_menu.json found or no changes");
            }
        }));

    return p;
}

MenuPage Trainer::build_extension_submenu_page(const std::string& page_id) {
    auto& reg = extension_registry();
    const auto sub_opt = reg.find_submenu(page_id);
    const auto items = reg.snapshot_items(page_id);

    MenuPage p{};
    p.id = "ext_" + page_id;
    p.subtitle = sub_opt.has_value() ? sub_opt->title : page_id;
    p.searchable = items.size() >= 10u;

    if (!sub_opt.has_value()) {
        p.rows.push_back(make_action(
            "Submenu no longer registered",
            "The plugin or script that registered this submenu has unloaded it.",
            []() {}));
        return p;
    }

    if (items.empty()) {
        p.rows.push_back(make_action(
            "No items in this submenu",
            "This extension submenu has no registered actions or toggles yet.",
            []() {}));
        return p;
    }

    for (const auto& item : items) {
        const vise_menu_ext_handle_t h = item.handle;
        const std::string item_label = item.label;
        const std::string item_desc = item.description.empty()
            ? sub_opt->description
            : item.description;
        if (item.kind == ExtItemKind::Toggle) {
            MenuRow r = make_toggle(item_label, item_desc, item.toggle_state,
                [this, h, item_label](bool enabled) {
                    auto* reg_ptr = &extension_registry();
                    if (inv_.ready()) {
                        enqueue([reg_ptr, h, enabled]() {
                            (void)reg_ptr->invoke_toggle(h, enabled);
                        });
                    } else {
                        (void)reg_ptr->invoke_toggle(h, enabled);
                    }
                    notify(item_label + (enabled ? " ON" : " OFF"));
                });
            p.rows.push_back(std::move(r));
        } else {
            MenuRow r = make_action(item_label, item_desc,
                [this, h]() {
                    auto* reg_ptr = &extension_registry();
                    if (inv_.ready()) {
                        enqueue([reg_ptr, h]() {
                            (void)reg_ptr->invoke_action(h);
                        });
                    } else {
                        (void)reg_ptr->invoke_action(h);
                    }
                });
            p.rows.push_back(std::move(r));
        }
    }

    return p;
}

MenuPage Trainer::build_settings_page() {
    const MenuSettings cfg = menu_settings();
    int speedo_mode = 0;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        speedo_mode = std::clamp(vehicle_.speedometer_mode, 0, 2);
    }

    MenuPage p{};
    p.id = "settings";
    p.subtitle = "SETTINGS";

    p.rows.push_back(make_section("APPEARANCE"));

    p.rows.push_back(make_choice("Theme", "Switches header banner and accent color palette.",
        {"Classic Blue", "Vice Dusk", "Crimson", "Emerald", "Midnight"}, cfg.theme,
        [this](int idx) {
            auto s = menu_settings();
            s.theme = idx;
            set_menu_settings(s);
            maybe_auto_save_profile();
        }));

    p.rows.push_back(make_choice("UI Scale",
        "Scales menu dimensions, typography, speedometer, and telemetry HUD for 1440p/4K or Steam Deck.",
        {"0.85x", "1.0x", "1.15x", "1.3x", "1.5x"}, ui_scale_to_preset_index(cfg.ui_scale),
        [this](int idx) {
            auto s = menu_settings();
            const std::size_t ci = static_cast<std::size_t>(
                std::clamp(idx, 0, static_cast<int>(kUiScalePresets.size()) - 1));
            s.ui_scale = kUiScalePresets[ci];
            set_menu_settings(s);
            maybe_auto_save_profile();
        }));

    p.rows.push_back(make_choice("Menu Opacity",
        "Adjusts menu and HUD panel background opacity (80% to 100%) without dimming text readability.",
        {"80%", "90%", "95%", "100%"}, menu_opacity_to_preset_index(cfg.menu_opacity),
        [this](int idx) {
            auto s = menu_settings();
            const std::size_t ci = static_cast<std::size_t>(
                std::clamp(idx, 0, static_cast<int>(kMenuOpacityPresets.size()) - 1));
            s.menu_opacity = kMenuOpacityPresets[ci];
            set_menu_settings(s);
            maybe_auto_save_profile();
        }));

    p.rows.push_back(make_float_slider("Menu Width", "Normalized menu width (0.18 to 0.30 of screen width).",
        cfg.width, 0.18f, 0.30f, 0.005f, "%.3f",
        [this](float v) {
            auto s = menu_settings();
            s.width = v;
            set_menu_settings(s);
            maybe_auto_save_profile();
        }));

    p.rows.push_back(make_float_slider("Position X", "Horizontal menu anchor (0.01 to 0.75).",
        cfg.pos_x, 0.01f, 0.75f, 0.01f, "%.2f",
        [this](float v) {
            auto s = menu_settings();
            s.pos_x = v;
            set_menu_settings(s);
            maybe_auto_save_profile();
        }));

    p.rows.push_back(make_float_slider("Position Y", "Vertical menu anchor (0.01 to 0.40).",
        cfg.pos_y, 0.01f, 0.40f, 0.01f, "%.2f",
        [this](float v) {
            auto s = menu_settings();
            s.pos_y = v;
            set_menu_settings(s);
            maybe_auto_save_profile();
        }));

    p.rows.push_back(make_choice("Toggle Key", "Primary hotkey to open or hide the menu.",
        {"F4", "Insert", "F5", "Home"}, toggle_vk_to_index(cfg.toggle_vk),
        [this](int idx) {
            auto s = menu_settings();
            const size_t clamped = static_cast<size_t>(std::clamp(idx, 0, static_cast<int>(kToggleKeyVks.size()) - 1));
            s.toggle_vk = kToggleKeyVks[clamped];
            set_menu_settings(s);
            maybe_auto_save_profile();
        }));

    p.rows.push_back(make_section("CONTROLS & QUICK HOTKEYS (OPT-IN)"));
    {
        const QuickHotkeyBindings hk = quick_hotkeys();
        std::vector<std::string> hk_labels;
        hk_labels.reserve(kQuickHotkeyChoices.size());
        for (const auto& c : kQuickHotkeyChoices) {
            hk_labels.emplace_back(c.label);
        }

        auto choice_vk_at = [](int idx) noexcept -> int {
            const std::size_t ci = static_cast<std::size_t>(
                std::clamp(idx, 0, static_cast<int>(kQuickHotkeyChoices.size()) - 1));
            return kQuickHotkeyChoices[ci].vk;
        };

        p.rows.push_back(make_choice("Noclip Quick Hotkey",
            "Optional 1-key Noclip toggle (default Off to avoid Kerosene/vise-mnk key conflicts). Auto-saved.",
            hk_labels, quick_hotkey_vk_to_index(hk.noclip_vk),
            [this, choice_vk_at](int idx) {
                QuickHotkeyBindings cur = quick_hotkeys();
                cur.noclip_vk = choice_vk_at(idx);
                set_quick_hotkeys(cur);
                notify(std::string("Noclip Hotkey: ") + quick_hotkey_vk_label(cur.noclip_vk));
            }));

        p.rows.push_back(make_choice("Freecam Quick Hotkey",
            "Optional 1-key Freecam toggle (default Off to avoid Kerosene/vise-mnk key conflicts). Auto-saved.",
            hk_labels, quick_hotkey_vk_to_index(hk.freecam_vk),
            [this, choice_vk_at](int idx) {
                QuickHotkeyBindings cur = quick_hotkeys();
                cur.freecam_vk = choice_vk_at(idx);
                set_quick_hotkeys(cur);
                notify(std::string("Freecam Hotkey: ") + quick_hotkey_vk_label(cur.freecam_vk));
            }));

        p.rows.push_back(make_choice("Waypoint TP Quick Hotkey",
            "Optional 1-key Teleport to Waypoint hotkey (default Off to avoid Kerosene F6 conflicts). Auto-saved.",
            hk_labels, quick_hotkey_vk_to_index(hk.waypoint_tp_vk),
            [this, choice_vk_at](int idx) {
                QuickHotkeyBindings cur = quick_hotkeys();
                cur.waypoint_tp_vk = choice_vk_at(idx);
                set_quick_hotkeys(cur);
                notify(std::string("Waypoint TP Hotkey: ") + quick_hotkey_vk_label(cur.waypoint_tp_vk));
            }));

        p.rows.push_back(make_choice("Heal & Repair Quick Hotkey",
            "Optional 1-key Heal, 6-Zone Armor & Vehicle Repair hotkey (default Off). Auto-saved.",
            hk_labels, quick_hotkey_vk_to_index(hk.heal_vk),
            [this, choice_vk_at](int idx) {
                QuickHotkeyBindings cur = quick_hotkeys();
                cur.heal_vk = choice_vk_at(idx);
                set_quick_hotkeys(cur);
                notify(std::string("Heal & Repair Hotkey: ") + quick_hotkey_vk_label(cur.heal_vk));
            }));

        p.rows.push_back(make_choice("First-Person Quick Hotkey",
            "Optional 1-key First-Person View toggle (default Off; mutually exclusive with Freecam). Auto-saved.",
            hk_labels, quick_hotkey_vk_to_index(hk.firstperson_vk),
            [this, choice_vk_at](int idx) {
                QuickHotkeyBindings cur = quick_hotkeys();
                cur.firstperson_vk = choice_vk_at(idx);
                set_quick_hotkeys(cur);
                notify(std::string("First-Person Hotkey: ") + quick_hotkey_vk_label(cur.firstperson_vk));
            }));
    }

    p.rows.push_back(make_section("HUD, GAMEPAD & FEEDBACK"));

    p.rows.push_back(make_toggle("Live Telemetry HUD",
        "Shows a compact corner HUD bar with XYZ coords, clock, wanted stars, noclip status, and FPS.",
        cfg.show_telemetry_hud,
        [this](bool v) {
            auto s = menu_settings();
            s.show_telemetry_hud = v;
            set_menu_settings(s);
            maybe_auto_save_profile();
            notify(v ? "Telemetry HUD ON" : "Telemetry HUD OFF");
        }));

    p.rows.push_back(make_choice("Speedometer HUD",
        "Enables the digital vehicle speedometer and selects KM/H or MPH units (persisted).",
        {"Off", "KM/H", "MPH"}, speedo_mode,
        [this](int idx) {
            { std::lock_guard<std::mutex> lk(state_mutex_); vehicle_.speedometer_mode = std::clamp(idx, 0, 2); }
            maybe_auto_save_profile();
        }));

    p.rows.push_back(make_toggle("Xbox Gamepad Navigation",
        "Enables dynamic XInput controller navigation (D-Pad, A=Select, B=Back, X=Favorite).",
        cfg.gamepad_enabled,
        [this](bool v) {
            auto s = menu_settings();
            s.gamepad_enabled = v;
            set_menu_settings(s);
            maybe_auto_save_profile();
            notify(v ? "Xbox Gamepad Nav ON" : "Xbox Gamepad Nav OFF");
        }));

    p.rows.push_back(make_choice("Gamepad Open Combo",
        "Controller button chord to open or hide the menu.",
        {"RB + D-Pad Left", "RB + A", "LB + D-Pad Left"}, cfg.gamepad_combo,
        [this](int idx) {
            auto s = menu_settings();
            s.gamepad_combo = std::clamp(idx, 0, static_cast<int>(GamepadCombo::Count) - 1);
            set_menu_settings(s);
            maybe_auto_save_profile();
        }));

    p.rows.push_back(make_toggle("Menu Sound & Haptics",
        "Subtle UI audio cues and short Xbox controller haptic feedback on menu actions.",
        cfg.sound_haptics,
        [this](bool v) {
            auto s = menu_settings();
            s.sound_haptics = v;
            set_menu_settings(s);
            maybe_auto_save_profile();
        }));

    p.rows.push_back(make_section("PERSISTENCE"));

    p.rows.push_back(make_toggle("Persist Core Gameplay Toggles",
        "Auto-saves God Mode, Never Wanted, Infinite Ammo, Vehicle God Mode, and Seatbelt across restarts.",
        save_toggles_enabled(),
        [this](bool v) {
            set_save_toggles_enabled(v);
            notify(v ? "Core toggles will persist across launches" : "Core toggles will NOT persist");
        }));

    p.rows.push_back(make_action("Save Settings Now",
        "Atomically writes theme, HUD, tuning sliders, and bookmarks to vise-menu-settings.json.",
        [this]() {
            if (save_profile()) notify("Settings & bookmarks saved");
            else notify("Failed to save settings");
        }));

    p.rows.push_back(make_action("Load Saved Settings",
        "Reloads persisted settings, tuning sliders, and bookmarks from vise-menu-settings.json.",
        [this]() {
            load_settings();
            notify("Settings & bookmarks reloaded");
        }));

    p.rows.push_back(make_action("Reset Settings to Defaults",
        "Restores default theme, HUD, layout, audio, and tuning sliders (preserves saved bookmarks).",
        [this]() {
            reset_settings_to_defaults();
            notify("Settings reset to defaults");
        }));

    return p;
}

// ---------------------------------------------------------------------------
// Core Toggle Persistence & Vehicle Cannon Helpers
// ---------------------------------------------------------------------------

void Trainer::set_save_toggles_enabled(bool enabled) {
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        save_toggles_enabled_ = enabled;
    }
    maybe_auto_save_profile();
}

bool Trainer::save_toggles_enabled() const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return save_toggles_enabled_;
}

void Trainer::set_vehicle_cannon_model_index(int idx) {
    std::lock_guard<std::mutex> lk(state_mutex_);
    weapon_.vehicle_cannon_model_idx = std::clamp(idx, 0, 5);
}

int Trainer::vehicle_cannon_model_index() const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return std::clamp(weapon_.vehicle_cannon_model_idx, 0, 5);
}

void Trainer::advance_cannon_vehicle(vise::NativeHandle ped, double dt) {
    (void)ped;
    // Keep preloaded cannon model warm while Vehicle Cannon is enabled; release when turned off.
    bool cannon_enabled = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        cannon_enabled = weapon_.vehicle_cannon;
    }
    if (!cannon_enabled && pending_cannon_veh_.phase == CannonVehiclePhase::Idle &&
        cannon_preloaded_model_ != 0u) {
        inv_.call<void>(natives::hash::SET_MODEL_AS_NO_LONGER_NEEDED, cannon_preloaded_model_);
        cannon_preloaded_model_ = 0u;
        queued_cannon_shot_ = {};
    }

    // Re-apply physics wake + forward launch across the first few ticks after spawn so newly
    // created mid-air vehicles never settle frozen/asleep in mid-air.
    for (auto it = cannon_impulses_.begin(); it != cannon_impulses_.end();) {
        if (it->ticks_left <= 0 || !entity_guid_callable(it->veh) ||
            !inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, it->veh)) {
            it = cannon_impulses_.erase(it);
            continue;
        }
        inv_.call<void>(natives::hash::FREEZE_ENTITY_POSITION, it->veh, false);
        inv_.call<void>(natives::hash::SET_ENTITY_DYNAMIC, it->veh, true);
        inv_.call<void>(natives::hash::SET_ENTITY_HAS_GRAVITY, it->veh, true);
        inv_.call<void>(natives::hash::SET_VEHICLE_GRAVITY, it->veh, true);
        inv_.call<void>(natives::hash::ACTIVATE_PHYSICS, it->veh);
        inv_.call<void>(natives::hash::SET_ENTITY_HEADING, it->veh, it->heading_rad);
        inv_.call<void>(natives::hash::SET_VEHICLE_FORWARD_SPEED, it->veh, 60.0f, false);
        inv_.call<void>(natives::hash::SET_ENTITY_VELOCITY, it->veh, it->velocity);
        --it->ticks_left;
        if (it->ticks_left <= 0) {
            it = cannon_impulses_.erase(it);
        } else {
            ++it;
        }
    }

    if (pending_cannon_veh_.phase == CannonVehiclePhase::Idle) {
        if (queued_cannon_shot_.valid && cannon_enabled) {
            pending_cannon_veh_ = {};
            pending_cannon_veh_.phase = CannonVehiclePhase::WaitingModel;
            pending_cannon_veh_.model_hash = queued_cannon_shot_.model_hash;
            pending_cannon_veh_.spawn_pos = queued_cannon_shot_.pose.spawn_pos;
            pending_cannon_veh_.launch_dir = queued_cannon_shot_.pose.launch_dir;
            pending_cannon_veh_.spawn_heading = queued_cannon_shot_.pose.heading_rad;
            queued_cannon_shot_ = {};
        } else {
            return;
        }
    }
    pending_cannon_veh_.elapsed_sec += dt;
    pending_cannon_veh_.poll_timer_sec += dt;

    auto finish_cannon = [&]() {
        if (pending_cannon_veh_.model_hash != 0u &&
            pending_cannon_veh_.model_hash != cannon_preloaded_model_) {
            inv_.call<void>(natives::hash::SET_MODEL_AS_NO_LONGER_NEEDED, pending_cannon_veh_.model_hash);
        }
        pending_cannon_veh_ = {};
    };

    if (pending_cannon_veh_.elapsed_sec > 4.0) {
        finish_cannon();
        return;
    }
    if (pending_cannon_veh_.poll_timer_sec < 0.03) {
        return;
    }
    pending_cannon_veh_.poll_timer_sec = 0.0;

    if (pending_cannon_veh_.phase == CannonVehiclePhase::WaitingModel) {
        if (!inv_.call<bool>(natives::hash::HAS_MODEL_LOADED, pending_cannon_veh_.model_hash)) {
            return;
        }
        if (!scarlett::snapshot_vehicle_pool(pending_cannon_veh_.pool_before)) {
            finish_cannon();
            return;
        }
        uint32_t req_id = 0xFFFFFFFFu;
        int status = -1;
        const bool accepted = scarlett::submit_vehicle_create(
            pending_cannon_veh_.model_hash,
            pending_cannon_veh_.spawn_pos,
            pending_cannon_veh_.spawn_heading,
            req_id,
            status);
        if (status == 1 && req_id == 0xFFFFFFFFu) {
            return;
        }
        if (!accepted) {
            finish_cannon();
            return;
        }
        pending_cannon_veh_.phase = CannonVehiclePhase::WaitingSettle;
        pending_cannon_veh_.settle_sec = pending_cannon_veh_.elapsed_sec;
        return;
    }

    if (pending_cannon_veh_.phase == CannonVehiclePhase::WaitingSettle) {
        if ((pending_cannon_veh_.elapsed_sec - pending_cannon_veh_.settle_sec) < 0.15) {
            return;
        }
        pending_cannon_veh_.phase = CannonVehiclePhase::WaitingPoolResult;
    }

    if (pending_cannon_veh_.phase == CannonVehiclePhase::WaitingPoolResult) {
        vise::NativeHandle found{};
        const int match = scarlett::find_spawned_vehicle(
            inv_, pending_cannon_veh_.pool_before,
            pending_cannon_veh_.model_hash, pending_cannon_veh_.spawn_pos, found);
        if (match < 0) {
            finish_cannon();
            return;
        }
        if (match == 0) {
            return;
        }
        if (!entity_guid_callable(found) ||
            !inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, found)) {
            return;
        }
        const vise::Vec3 launch_vel{
            pending_cannon_veh_.launch_dir.x * 65.0f,
            pending_cannon_veh_.launch_dir.y * 65.0f,
            pending_cannon_veh_.launch_dir.z * 65.0f + 4.0f,
        };
        inv_.call<void>(natives::hash::SET_ENTITY_AS_MISSION_ENTITY, found, true, true);
        inv_.call<void>(natives::hash::FREEZE_ENTITY_POSITION, found, false);
        inv_.call<void>(natives::hash::SET_ENTITY_DYNAMIC, found, true);
        inv_.call<void>(natives::hash::SET_ENTITY_HAS_GRAVITY, found, true);
        inv_.call<void>(natives::hash::SET_VEHICLE_GRAVITY, found, true);
        inv_.call<void>(natives::hash::ACTIVATE_PHYSICS, found);
        inv_.call<void>(natives::hash::SET_ENTITY_HEADING, found, pending_cannon_veh_.spawn_heading);
        inv_.call<void>(natives::hash::SET_VEHICLE_FORWARD_SPEED, found, 60.0f, false);
        inv_.call<void>(natives::hash::SET_ENTITY_VELOCITY, found, launch_vel);
        cannon_impulses_.push_back(CannonImpulse{found, launch_vel, pending_cannon_veh_.spawn_heading, 4});
        cannon_vehicles_.push_back(found);
        while (cannon_vehicles_.size() > 6u) {
            const auto oldest = cannon_vehicles_.front();
            cannon_vehicles_.pop_front();
            if (entity_guid_callable(oldest) &&
                inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, oldest)) {
                inv_.call<void>(natives::hash::SET_ENTITY_AS_MISSION_ENTITY, oldest, true, true);
                inv_.call<void>(natives::hash::DELETE_ENTITY_DEFERRED, oldest);
            }
        }
        finish_cannon();
    }
}

// ---------------------------------------------------------------------------
// Object Spawner (Menyoo-style, verified 1.0.2.1 OBJECT:: & ENTITY:: ABI)
// ---------------------------------------------------------------------------

void Trainer::set_object_spawn_options(const ObjectSpawnOptions& opts) {
    std::lock_guard<std::mutex> lk(state_mutex_);
    object_spawn_opts_ = opts;
}

ObjectSpawnOptions Trainer::object_spawn_options() const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return object_spawn_opts_;
}

void Trainer::sync_spawned_objects_cache() {
    std::lock_guard<std::mutex> lk(state_mutex_);
    spawned_objects_cache_ = spawned_objects_;
}

void Trainer::prune_invalid_spawned_objects() {
    if (!inv_.ready()) {
        return;
    }
    const std::size_t before = spawned_objects_.size();
    spawned_objects_.erase(
        std::remove_if(spawned_objects_.begin(), spawned_objects_.end(),
                       [this](const SpawnedObjectEntry& entry) {
                           return !entry.handle.valid() ||
                                  !inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, entry.handle);
                       }),
        spawned_objects_.end());
    if (spawned_objects_.size() != before) {
        sync_spawned_objects_cache();
    }
}

void Trainer::spawn_object_by_hash(uint64_t hash64, const std::string& label,
                                   bool place_on_ground, bool dynamic) {
    const ObjectSpawnOptions opts = object_spawn_options();
    spawn_object_by_hash(hash64, label, place_on_ground, dynamic, opts.spawn_frozen);
}

void Trainer::spawn_object_by_hash(uint64_t hash64, const std::string& label,
                                   bool place_on_ground, bool dynamic, bool spawn_frozen) {
    if (hash64 == 0u) {
        notify("Invalid object model hash");
        return;
    }
    const std::string resolved_label = label.empty() ? format_hash64(hash64) : label;
    enqueue([this, hash64, resolved_label, place_on_ground, dynamic, spawn_frozen]() {
        if (!inv_.ready()) {
            notify("Natives unavailable");
            return;
        }
        if (pending_obj_spawn_.phase != ObjectSpawnPhase::Idle) {
            notify("Object spawn already in progress");
            return;
        }
        const auto ped = get_player_ped();
        if (!ped.valid()) {
            notify("Local player not ready");
            return;
        }
        if (!inv_.call<bool>(natives::hash::IS_MODEL_VALID, hash64)) {
            notify("Object model not valid in build: " + resolved_label);
            return;
        }
        const auto pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, ped, true);
        const float hdg = inv_.call<float>(natives::hash::GET_ENTITY_HEADING, ped);
        if (!finite_vec3(pos)) {
            notify("Could not read player coordinates");
            return;
        }
        const float safe_hdg = std::isfinite(hdg) ? hdg : 0.0f;
        const vise::Vec3 spawn_pos{
            pos.x - std::sin(safe_hdg) * 3.5f,
            pos.y + std::cos(safe_hdg) * 3.5f,
            pos.z + 0.5f,
        };

        pending_obj_spawn_ = {};
        pending_obj_spawn_.phase = ObjectSpawnPhase::WaitingModel;
        pending_obj_spawn_.model_hash = hash64;
        pending_obj_spawn_.label = resolved_label;
        pending_obj_spawn_.spawn_pos = spawn_pos;
        pending_obj_spawn_.place_on_ground = place_on_ground;
        pending_obj_spawn_.spawn_frozen = spawn_frozen;
        pending_obj_spawn_.dynamic = dynamic;

        inv_.call<void>(natives::hash::REQUEST_MODEL, hash64);
        inv_.call<void>(natives::hash::REQUEST_COLLISION_AT_COORD, spawn_pos);
        notify("Loading prop " + resolved_label + "...");
    });
}

void Trainer::spawn_object_by_name(const std::string& name_or_hex) {
    uint64_t hash64 = 0u;
    std::string label;
    if (!parse_model_name_or_hash64(name_or_hex, hash64, label)) {
        notify("Enter a valid prop name or 0x... hash64");
        return;
    }
    const ObjectSpawnOptions opts = object_spawn_options();
    spawn_object_by_hash(hash64, label, opts.place_on_ground, opts.dynamic, opts.spawn_frozen);
}

void Trainer::advance_object_spawn(vise::NativeHandle ped, double dt) {
    (void)ped;
    if (pending_obj_spawn_.phase == ObjectSpawnPhase::Idle) {
        return;
    }
    pending_obj_spawn_.elapsed_sec += dt;
    pending_obj_spawn_.poll_timer_sec += dt;

    auto abort_obj = [&](const std::string& msg) {
        if (pending_obj_spawn_.model_hash != 0u) {
            inv_.call<void>(natives::hash::SET_MODEL_AS_NO_LONGER_NEEDED, pending_obj_spawn_.model_hash);
        }
        pending_obj_spawn_ = {};
        if (!msg.empty()) {
            notify(msg);
        }
    };

    if (pending_obj_spawn_.elapsed_sec > 12.0) {
        abort_obj("Prop spawn timed out: " + pending_obj_spawn_.label);
        return;
    }

    // Poll every tick when waiting on a live TLS async object task or retrying transient token lookup;
    // throttle legacy polling to 80ms.
    const bool fast_poll =
        (pending_obj_spawn_.phase == ObjectSpawnPhase::WaitingEntity && pending_obj_spawn_.use_task_spawner) ||
        (pending_obj_spawn_.phase == ObjectSpawnPhase::WaitingModel && pending_obj_spawn_.spawn_task.submit_retries > 0);
    if (!fast_poll && pending_obj_spawn_.poll_timer_sec < 0.08) {
        return;
    }
    pending_obj_spawn_.poll_timer_sec = 0.0;

    if (pending_obj_spawn_.phase == ObjectSpawnPhase::WaitingModel) {
        if (!inv_.call<bool>(natives::hash::HAS_MODEL_LOADED, pending_obj_spawn_.model_hash)) {
            return;
        }
        // On live GTA VI 1.0.2.1 (game_image_base() != 0), ALWAYS use the TLS object task token spawner
        // and NEVER fall back to create_object_no_offset_async(..., resId=0), which faults in 0x0192D41A.
        // Only use the offline fallback when game_image_base() == 0 (offline/mocked tests).
        if (scarlett::game_image_base() != 0u) {
            constexpr int32_t kMaxTaskSubmitRetries = 90;
            const int32_t retries = pending_obj_spawn_.spawn_task.submit_retries;
            std::string reason;
            if (scarlett::submit_object_create_task(
                    inv_,
                    pending_obj_spawn_.model_hash,
                    pending_obj_spawn_.spawn_pos,
                    pending_obj_spawn_.dynamic,
                    false,
                    0u,
                    pending_obj_spawn_.spawn_task,
                    &reason)) {
                pending_obj_spawn_.use_task_spawner = true;
                pending_obj_spawn_.phase = ObjectSpawnPhase::WaitingEntity;
                pending_obj_spawn_.elapsed_sec = 0.0;
                return;
            }
            if (scarlett::is_transient_task_token_reason(reason) && retries < kMaxTaskSubmitRetries) {
                pending_obj_spawn_.spawn_task.submit_retries = retries + 1;
                return;
            }
            const std::string detail = reason.empty() ? "unknown" : reason;
            log(VISE_LOG_WARN, "Object task spawner unavailable for " + pending_obj_spawn_.label + ": " + detail);
            abort_obj("Prop task spawner unavailable for " + pending_obj_spawn_.label + " (" + detail + ")");
            return;
        }

        pending_obj_spawn_.use_task_spawner = false;
        const uint64_t task = natives::create_object_no_offset_async(
            inv_,
            pending_obj_spawn_.model_hash,
            pending_obj_spawn_.spawn_pos,
            pending_obj_spawn_.dynamic,
            false,
            0u);
        (void)task;
        pending_obj_spawn_.phase = ObjectSpawnPhase::WaitingEntity;
        pending_obj_spawn_.elapsed_sec = 0.0;
        return;
    }

    if (pending_obj_spawn_.phase == ObjectSpawnPhase::WaitingEntity) {
        vise::NativeHandle obj{};
        if (pending_obj_spawn_.use_task_spawner) {
            bool refused = false;
            const int poll = scarlett::poll_async_entity_task(pending_obj_spawn_.spawn_task, obj, refused);
            if (poll == 0) {
                return;
            }
            if (poll < 0 || !obj.valid() || !inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, obj)) {
                abort_obj(refused ? ("Prop spawn refused by engine: " + pending_obj_spawn_.label)
                                  : ("Prop spawn failed: " + pending_obj_spawn_.label));
                return;
            }
        } else {
            if (pending_obj_spawn_.elapsed_sec > 4.0) {
                abort_obj("Prop spawned (handle not captured): " + pending_obj_spawn_.label);
                return;
            }
            // Binary-verified 6-cell OBJECT::GET_CLOSEST_OBJECT_OF_TYPE (+0x20 pad=0).
            obj = natives::get_closest_object_of_type(
                inv_, pending_obj_spawn_.spawn_pos, 6.0f, pending_obj_spawn_.model_hash, false);
            if (!obj.valid() || !inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, obj)) {
                return;
            }
            for (const auto& existing : spawned_objects_) {
                if (handles_equal(existing.handle, obj)) {
                    return;
                }
            }
        }

        inv_.call<void>(natives::hash::SET_ENTITY_AS_MISSION_ENTITY, obj, true, true);
        if (pending_obj_spawn_.place_on_ground) {
            (void)inv_.call<bool>(natives::hash::PLACE_OBJECT_ON_GROUND_PROPERLY, obj, true, false);
        }
        if (pending_obj_spawn_.spawn_frozen) {
            inv_.call<void>(natives::hash::FREEZE_ENTITY_POSITION, obj, true);
        }
        inv_.call<void>(natives::hash::SET_ENTITY_COLLISION, obj, true, true, false);

        prune_invalid_spawned_objects();
        while (spawned_objects_.size() >= kMaxSpawnedObjects) {
            const auto oldest = spawned_objects_.front();
            spawned_objects_.erase(spawned_objects_.begin());
            if (oldest.handle.valid() && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, oldest.handle)) {
                if (oldest.attached_to_player) {
                    inv_.call<void>(natives::hash::DETACH_ENTITY, oldest.handle, true, true);
                }
                natives::delete_object_safe(inv_, oldest.handle);
                if (inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, oldest.handle)) {
                    inv_.call<void>(natives::hash::DELETE_ENTITY_DEFERRED, oldest.handle);
                }
            }
        }

        SpawnedObjectEntry entry{};
        entry.handle = obj;
        entry.model_hash64 = pending_obj_spawn_.model_hash;
        entry.label = pending_obj_spawn_.label;
        entry.frozen = pending_obj_spawn_.spawn_frozen;
        entry.collision_enabled = true;
        entry.visible = true;
        entry.attached_to_player = false;
        entry.dynamic = pending_obj_spawn_.dynamic;
        spawned_objects_.push_back(entry);
        sync_spawned_objects_cache();

        abort_obj("Spawned prop: " + entry.label);
    }
}

void Trainer::object_bring_to_player(std::size_t idx) {
    enqueue([this, idx]() {
        prune_invalid_spawned_objects();
        if (idx >= spawned_objects_.size()) {
            notify("Object no longer exists");
            return;
        }
        const auto ped = get_player_ped();
        if (!ped.valid()) return;
        auto& entry = spawned_objects_[idx];
        if (entry.attached_to_player) {
            inv_.call<void>(natives::hash::DETACH_ENTITY, entry.handle, true, true);
            entry.attached_to_player = false;
        }
        const auto pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, ped, true);
        const float hdg = inv_.call<float>(natives::hash::GET_ENTITY_HEADING, ped);
        if (!finite_vec3(pos)) return;
        const float safe_hdg = std::isfinite(hdg) ? hdg : 0.0f;
        const vise::Vec3 dst{
            pos.x - std::sin(safe_hdg) * 3.0f,
            pos.y + std::cos(safe_hdg) * 3.0f,
            pos.z + 0.5f,
        };
        inv_.call<void>(natives::hash::SET_ENTITY_COORDS_NO_OFFSET, entry.handle, dst, false, false, false, 0.0f);
        sync_spawned_objects_cache();
        notify("Brought " + entry.label + " to you");
    });
}

void Trainer::object_teleport_to(std::size_t idx) {
    enqueue([this, idx]() {
        prune_invalid_spawned_objects();
        if (idx >= spawned_objects_.size()) {
            notify("Object no longer exists");
            return;
        }
        const auto ped = get_player_ped();
        if (!ped.valid()) return;
        const auto& entry = spawned_objects_[idx];
        const auto pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, entry.handle, true);
        if (!finite_vec3(pos)) return;
        const float hdg = inv_.call<float>(natives::hash::GET_ENTITY_HEADING, ped);
        teleport_entity_safe(ped, {pos.x, pos.y, pos.z + 1.5f}, std::isfinite(hdg) ? hdg : 0.0f, true);
        notify("Teleported to " + entry.label);
    });
}

void Trainer::object_place_on_ground(std::size_t idx) {
    enqueue([this, idx]() {
        prune_invalid_spawned_objects();
        if (idx >= spawned_objects_.size()) {
            notify("Object no longer exists");
            return;
        }
        const auto& entry = spawned_objects_[idx];
        const bool ok = inv_.call<bool>(natives::hash::PLACE_OBJECT_ON_GROUND_PROPERLY, entry.handle, true, false);
        notify(ok ? ("Placed " + entry.label + " on ground") : ("Ground snap failed for " + entry.label));
    });
}

void Trainer::object_toggle_freeze(std::size_t idx) {
    enqueue([this, idx]() {
        prune_invalid_spawned_objects();
        if (idx >= spawned_objects_.size()) {
            notify("Object no longer exists");
            return;
        }
        auto& entry = spawned_objects_[idx];
        entry.frozen = !entry.frozen;
        inv_.call<void>(natives::hash::FREEZE_ENTITY_POSITION, entry.handle, entry.frozen);
        sync_spawned_objects_cache();
        notify(entry.label + (entry.frozen ? " frozen" : " unfrozen"));
    });
}

void Trainer::object_toggle_collision(std::size_t idx) {
    enqueue([this, idx]() {
        prune_invalid_spawned_objects();
        if (idx >= spawned_objects_.size()) {
            notify("Object no longer exists");
            return;
        }
        auto& entry = spawned_objects_[idx];
        entry.collision_enabled = !entry.collision_enabled;
        inv_.call<void>(natives::hash::SET_ENTITY_COLLISION, entry.handle, entry.collision_enabled, true, false);
        sync_spawned_objects_cache();
        notify(entry.label + (entry.collision_enabled ? " collision ON" : " collision OFF"));
    });
}

void Trainer::object_toggle_visible(std::size_t idx) {
    enqueue([this, idx]() {
        prune_invalid_spawned_objects();
        if (idx >= spawned_objects_.size()) {
            notify("Object no longer exists");
            return;
        }
        auto& entry = spawned_objects_[idx];
        entry.visible = !entry.visible;
        (void)scarlett::set_entity_visibility_safe(inv_, entry.handle, entry.visible);
        sync_spawned_objects_cache();
        notify(entry.label + (entry.visible ? " visible" : " hidden"));
    });
}

void Trainer::object_nudge(std::size_t idx, float dx, float dy, float dz) {
    enqueue([this, idx, dx, dy, dz]() {
        prune_invalid_spawned_objects();
        if (idx >= spawned_objects_.size()) {
            notify("Object no longer exists");
            return;
        }
        const auto& entry = spawned_objects_[idx];
        const auto pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, entry.handle, true);
        if (!finite_vec3(pos)) return;
        const vise::Vec3 next{
            pos.x + (std::isfinite(dx) ? dx : 0.0f),
            pos.y + (std::isfinite(dy) ? dy : 0.0f),
            pos.z + (std::isfinite(dz) ? dz : 0.0f),
        };
        inv_.call<void>(natives::hash::SET_ENTITY_COORDS_NO_OFFSET, entry.handle, next, false, false, false, 0.0f);
    });
}

void Trainer::object_rotate(std::size_t idx, float dpitch_deg, float droll_deg, float dyaw_deg) {
    enqueue([this, idx, dpitch_deg, droll_deg, dyaw_deg]() {
        prune_invalid_spawned_objects();
        if (idx >= spawned_objects_.size()) {
            notify("Object no longer exists");
            return;
        }
        const auto& entry = spawned_objects_[idx];
        auto rot = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_ROTATION, entry.handle, static_cast<int32_t>(2));
        if (!finite_vec3(rot)) {
            rot = {0.0f, 0.0f, 0.0f};
        }
        rot.x += (std::isfinite(dpitch_deg) ? dpitch_deg : 0.0f) * kDegToRad;
        rot.y += (std::isfinite(droll_deg) ? droll_deg : 0.0f) * kDegToRad;
        rot.z += (std::isfinite(dyaw_deg) ? dyaw_deg : 0.0f) * kDegToRad;
        inv_.call<void>(natives::hash::SET_ENTITY_ROTATION, entry.handle, rot, static_cast<int32_t>(2), true);
    });
}

void Trainer::object_attach_to_player(std::size_t idx) {
    enqueue([this, idx]() {
        prune_invalid_spawned_objects();
        if (idx >= spawned_objects_.size()) {
            notify("Object no longer exists");
            return;
        }
        const auto ped = get_player_ped();
        if (!ped.valid()) return;
        auto& entry = spawned_objects_[idx];
        if (entry.frozen) {
            inv_.call<void>(natives::hash::FREEZE_ENTITY_POSITION, entry.handle, false);
            entry.frozen = false;
        }
        // Binary-verified 14-cell ENTITY::ATTACH_ENTITY_TO_ENTITY (rotOffset in RADIANS).
        natives::attach_entity_to_entity_rad(
            inv_,
            entry.handle,
            ped,
            static_cast<int32_t>(0),
            vise::Vec3{0.0f, 0.85f, 0.25f},
            vise::Vec3{0.0f, 0.0f, 0.0f},
            false,
            false,
            false,
            static_cast<int32_t>(2));
        entry.attached_to_player = true;
        sync_spawned_objects_cache();
        notify("Attached " + entry.label + " to player");
    });
}

void Trainer::object_detach(std::size_t idx) {
    enqueue([this, idx]() {
        prune_invalid_spawned_objects();
        if (idx >= spawned_objects_.size()) {
            notify("Object no longer exists");
            return;
        }
        auto& entry = spawned_objects_[idx];
        inv_.call<void>(natives::hash::DETACH_ENTITY, entry.handle, true, entry.collision_enabled);
        entry.attached_to_player = false;
        sync_spawned_objects_cache();
        notify("Detached " + entry.label);
    });
}

void Trainer::object_delete(std::size_t idx) {
    enqueue([this, idx]() {
        prune_invalid_spawned_objects();
        if (idx >= spawned_objects_.size()) {
            notify("Object no longer exists");
            return;
        }
        const auto entry = spawned_objects_[idx];
        spawned_objects_.erase(spawned_objects_.begin() + static_cast<std::ptrdiff_t>(idx));
        if (entry.handle.valid() && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, entry.handle)) {
            if (entry.attached_to_player) {
                inv_.call<void>(natives::hash::DETACH_ENTITY, entry.handle, true, true);
            }
            inv_.call<void>(natives::hash::SET_ENTITY_AS_MISSION_ENTITY, entry.handle, true, true);
            natives::delete_object_safe(inv_, entry.handle);
            if (inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, entry.handle)) {
                inv_.call<void>(natives::hash::DELETE_ENTITY_DEFERRED, entry.handle);
            }
        }
        sync_spawned_objects_cache();
        notify("Deleted " + entry.label);
    });
}

void Trainer::object_delete_all() {
    enqueue([this]() {
        const std::size_t count = spawned_objects_.size();
        for (const auto& entry : spawned_objects_) {
            if (entry.handle.valid() && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, entry.handle)) {
                if (entry.attached_to_player) {
                    inv_.call<void>(natives::hash::DETACH_ENTITY, entry.handle, true, true);
                }
                inv_.call<void>(natives::hash::SET_ENTITY_AS_MISSION_ENTITY, entry.handle, true, true);
                natives::delete_object_safe(inv_, entry.handle);
                if (inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, entry.handle)) {
                    inv_.call<void>(natives::hash::DELETE_ENTITY_DEFERRED, entry.handle);
                }
            }
        }
        spawned_objects_.clear();
        sync_spawned_objects_cache();
        notify(count > 0u ? ("Deleted " + std::to_string(count) + " spawned object(s)")
                          : "No spawned objects to delete");
    });
}

void Trainer::refresh_live_object_models() {
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        if (live_objects_scan_in_flight_) {
            return;
        }
        live_objects_scan_in_flight_ = true;
    }
    enqueue([this]() {
        struct ScanGuard {
            Trainer* self;
            ~ScanGuard() {
                std::lock_guard<std::mutex> lk(self->state_mutex_);
                self->live_objects_scan_in_flight_ = false;
            }
        } guard{this};

        auto live = scarlett::enumerate_human_scale_props(256u);
        const std::size_t n = live.size();
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            live_object_models_cache_ = std::move(live);
            live_objects_auto_loaded_ = true;
        }
        notify("Loaded " + std::to_string(n) + " human-scale world prop(s)");
    });
}

void Trainer::ensure_live_object_models_loaded() {
    bool should_load = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        if (!live_objects_scan_in_flight_ &&
            (!live_objects_auto_loaded_ || live_object_models_cache_.empty())) {
            live_objects_auto_loaded_ = true;
            live_objects_scan_in_flight_ = true;
            should_load = true;
        }
    }
    if (should_load) {
        enqueue([this]() {
            struct ScanGuard {
                Trainer* self;
                ~ScanGuard() {
                    std::lock_guard<std::mutex> lk(self->state_mutex_);
                    self->live_objects_scan_in_flight_ = false;
                }
            } guard{this};

            auto live = scarlett::enumerate_human_scale_props(256u);
            const std::size_t n = live.size();
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                live_object_models_cache_ = std::move(live);
            }
            if (n > 0u) {
                notify("Auto-loaded " + std::to_string(n) + " human-scale world prop(s)");
            }
        });
    }
}

std::vector<SpawnedObjectEntry> Trainer::spawned_objects_snapshot() const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return spawned_objects_cache_;
}

std::vector<LiveModelEntry> Trainer::live_object_models_snapshot() const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return live_object_models_cache_;
}

std::size_t Trainer::live_object_models_count() const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return live_object_models_cache_.size();
}

// ---------------------------------------------------------------------------
// Manual Ped Model Changer (Crash-free TLS script-program task-token spawner
// + PLAYER::_CHANGE_PLAYER_TO_PED + 2,319 categorized named peds)
// NOTE: PLAYER::SET_PLAYER_MODEL (0x895CEAF912BFC7FF) is DEAD in 1.0.2.1.
// ---------------------------------------------------------------------------

int32_t Trainer::find_ped_vehicle_seat(vise::NativeHandle ped, vise::NativeHandle veh) const noexcept {
    if (!inv_.ready() || !ped.valid() || !veh.valid()) {
        return -2;
    }
    for (int32_t seat = -1; seat <= 7; ++seat) {
        const auto occupant = inv_.call<vise::NativeHandle>(natives::hash::GET_PED_IN_VEHICLE_SEAT, veh, seat);
        if (handles_equal(occupant, ped)) {
            return seat;
        }
    }
    return -1;
}

void Trainer::begin_ped_morph_internal(uint64_t hash64, const std::string& label,
                                       vise::NativeHandle source_outfit_ped, bool copy_outfit) {
    if (!inv_.ready()) {
        notify("Natives unavailable");
        return;
    }
    if (pending_ped_morph_.phase != PedMorphPhase::Idle) {
        notify("Model morph already in progress");
        return;
    }
    const auto ped = get_player_ped();
    if (!ped.valid()) {
        notify("Local player not ready");
        return;
    }

    const uint32_t requested_perschar = story_protagonist_perschar_for_model(hash64);

    // If currently morphed into an NPC and the user picks their preserved story protagonist
    // (or the other story protagonist) from the ped catalog, restore original_protagonist_ped_
    // instantaneously instead of attempting to spawn a duplicate protagonist copy (which times out).
    if (original_protagonist_ped_.valid() && original_protagonist_hidden_) {
        uint64_t saved_model = original_protagonist_model_hash_;
        if (saved_model == 0u &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, original_protagonist_ped_)) {
            saved_model = inv_.call<uint64_t>(natives::hash::GET_ENTITY_MODEL, original_protagonist_ped_);
        }
        uint32_t saved_perschar = original_protagonist_perschar_hash_;
        if (saved_perschar == 0u) {
            saved_perschar = story_protagonist_perschar_for_model(saved_model);
        }
        if (saved_perschar == 0u &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, original_protagonist_ped_)) {
            saved_perschar = scarlett::resolve_ped_perschar_hash(inv_, original_protagonist_ped_);
        }
        if (saved_perschar == 0u) {
            saved_perschar = inv_.call<uint32_t>(
                natives::hash::GET_PLAYER_CHARACTER_HASH, static_cast<int32_t>(0));
        }

        const bool matches_saved_model = (saved_model != 0u && hash64 == saved_model);
        const bool matches_saved_perschar =
            (requested_perschar != 0u && saved_perschar != 0u && requested_perschar == saved_perschar);
        if (matches_saved_model || matches_saved_perschar) {
            if (restore_original_protagonist_internal(true)) {
                const uint32_t resolved_perschar =
                    (requested_perschar != 0u) ? requested_perschar : saved_perschar;
                const char* pname = scarlett::protagonist_name_from_hash(resolved_perschar);
                if (pname[0] != '\0') {
                    notify(std::string("Restored ") + pname);
                } else {
                    notify("Restored original protagonist ped");
                }
                return;
            }
        } else if (requested_perschar != 0u) {
            // Morphed into an NPC and selected the *other* story protagonist: restore first, then Path A swap.
            (void)restore_original_protagonist_internal(true);
            try_swap_protagonist_path_a(requested_perschar);
            return;
        }
    } else if (requested_perschar != 0u) {
        // Not morphed: route story protagonist selections through Path A protagonist switch instead of spawning duplicates.
        const uint32_t cur_protag = inv_.call<uint32_t>(
            natives::hash::GET_PLAYER_CHARACTER_HASH, static_cast<int32_t>(0));
        if (cur_protag == scarlett::kPersCharJason || cur_protag == scarlett::kPersCharLucia) {
            if (requested_perschar == cur_protag) {
                const char* pname = scarlett::protagonist_name_from_hash(cur_protag);
                notify(std::string("Already playing as ") + (pname[0] != '\0' ? pname : "protagonist"));
                return;
            }
            try_swap_protagonist_path_a(requested_perschar);
            return;
        }
        const uint64_t cur_model = inv_.call<uint64_t>(natives::hash::GET_ENTITY_MODEL, ped);
        if (cur_model != 0u && cur_model == hash64) {
            const char* pname = scarlett::protagonist_name_from_hash(requested_perschar);
            notify(std::string("Already playing as ") + (pname[0] != '\0' ? pname : label));
            return;
        }
    }

    if (hash64 == 0u ||
        !inv_.call<bool>(natives::hash::IS_MODEL_VALID, hash64) ||
        !inv_.call<bool>(natives::hash::IS_MODEL_A_PED, hash64)) {
        notify("Invalid or unshipped ped model: " + label);
        return;
    }

    const auto pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, ped, true);
    const float hdg = inv_.call<float>(natives::hash::GET_ENTITY_HEADING, ped);
    if (!finite_vec3(pos)) {
        notify("Could not read player position");
        return;
    }
    const float safe_hdg = std::isfinite(hdg) ? hdg : 0.0f;
    const auto veh = get_player_vehicle(ped);
    const int32_t seat = veh.valid() ? find_ped_vehicle_seat(ped, veh) : -2;
    const float spawn_offset = veh.valid() ? 3.0f : 1.5f;

    pending_ped_morph_ = {};
    pending_ped_morph_.phase = PedMorphPhase::WaitingModel;
    pending_ped_morph_.model_hash = hash64;
    pending_ped_morph_.label = label.empty() ? format_hash64(hash64) : label;
    pending_ped_morph_.target_pos = pos;
    pending_ped_morph_.target_heading = safe_hdg;
    pending_ped_morph_.spawn_pos = {
        pos.x - std::sin(safe_hdg) * spawn_offset,
        pos.y + std::cos(safe_hdg) * spawn_offset,
        pos.z,
    };
    pending_ped_morph_.spawn_heading = safe_hdg;
    pending_ped_morph_.old_ped = ped;
    pending_ped_morph_.target_veh = veh;
    pending_ped_morph_.target_seat = seat;
    pending_ped_morph_.source_outfit_ped = source_outfit_ped;
    pending_ped_morph_.copy_outfit = copy_outfit;

    inv_.call<void>(natives::hash::REQUEST_MODEL, hash64);
    notify("Loading ped model " + pending_ped_morph_.label + "...");
}

void Trainer::advance_ped_morph(vise::NativeHandle ped, double dt) {
    if (pending_ped_morph_.phase == PedMorphPhase::Idle) {
        return;
    }
    pending_ped_morph_.elapsed_sec += dt;
    pending_ped_morph_.poll_timer_sec += dt;

    auto abort_morph = [&](const std::string& msg, bool cleanup_pending_ped = false) {
        if (cleanup_pending_ped && pending_ped_morph_.new_ped.valid()) {
            const auto active_now = get_player_ped();
            if (!handles_equal(pending_ped_morph_.new_ped, active_now) &&
                !handles_equal(pending_ped_morph_.new_ped, original_protagonist_ped_) &&
                inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, pending_ped_morph_.new_ped)) {
                natives::AlignedHandle aligned(pending_ped_morph_.new_ped);
                inv_.call<void>(natives::hash::DELETE_PED, &aligned);
            }
        }
        if (pending_ped_morph_.model_hash != 0u) {
            inv_.call<void>(natives::hash::SET_MODEL_AS_NO_LONGER_NEEDED, pending_ped_morph_.model_hash);
        }
        pending_ped_morph_ = {};
        if (!msg.empty()) {
            notify(msg);
        }
    };

    if (pending_ped_morph_.elapsed_sec > 18.0) {
        abort_morph("Ped model morph timed out: " + pending_ped_morph_.label, true);
        return;
    }

    if (pending_ped_morph_.phase == PedMorphPhase::WaitingModel) {
        if (pending_ped_morph_.spawn_task.submit_retries == 0 && pending_ped_morph_.poll_timer_sec < 0.05) {
            return;
        }
        pending_ped_morph_.poll_timer_sec = 0.0;
        if (!inv_.call<bool>(natives::hash::HAS_MODEL_LOADED, pending_ped_morph_.model_hash)) {
            return;
        }

        const auto cur_ped = ped.valid() ? ped : get_player_ped();
        const auto cur_pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, cur_ped, true);
        const float cur_hdg = inv_.call<float>(natives::hash::GET_ENTITY_HEADING, cur_ped);
        const auto cur_veh = cur_ped.valid() ? get_player_vehicle(cur_ped) : vise::NativeHandle{};
        const int32_t cur_seat = cur_veh.valid() ? find_ped_vehicle_seat(cur_ped, cur_veh) : -2;
        if (finite_vec3(cur_pos)) {
            const float safe_hdg = std::isfinite(cur_hdg) ? cur_hdg : pending_ped_morph_.spawn_heading;
            const float offset = cur_veh.valid() ? 3.0f : 1.5f;
            pending_ped_morph_.target_pos = cur_pos;
            pending_ped_morph_.target_heading = safe_hdg;
            pending_ped_morph_.spawn_heading = safe_hdg;
            pending_ped_morph_.spawn_pos = {
                cur_pos.x - std::sin(safe_hdg) * offset,
                cur_pos.y + std::cos(safe_hdg) * offset,
                cur_pos.z,
            };
        }
        pending_ped_morph_.old_ped = cur_ped;
        pending_ped_morph_.target_veh = cur_veh;
        pending_ped_morph_.target_seat = cur_seat;

        // Crash-free 1.0.2.1 TLS script-program task-token ped spawner (NEVER calls resId=0).
        constexpr int32_t kMaxTaskSubmitRetries = 90;
        const int32_t retries = pending_ped_morph_.spawn_task.submit_retries;
        std::string reason;
        if (!scarlett::submit_ped_create_task(
                inv_,
                pending_ped_morph_.model_hash,
                pending_ped_morph_.spawn_pos,
                pending_ped_morph_.spawn_heading,
                pending_ped_morph_.spawn_task,
                &reason)) {
            if (scarlett::game_image_base() != 0u &&
                scarlett::is_transient_task_token_reason(reason) &&
                retries < kMaxTaskSubmitRetries) {
                pending_ped_morph_.spawn_task.submit_retries = retries + 1;
                return;
            }
            const std::string detail = reason.empty() ? "unknown" : reason;
            log(VISE_LOG_WARN, "Ped task spawner unavailable for " + pending_ped_morph_.label + ": " + detail);
            abort_morph("Ped task spawner unavailable for " + pending_ped_morph_.label + " (" + detail + ")");
            return;
        }
        pending_ped_morph_.phase = PedMorphPhase::WaitingSpawnTask;
        pending_ped_morph_.elapsed_sec = 0.0;
        return;
    }

    if (pending_ped_morph_.phase == PedMorphPhase::WaitingSpawnTask) {
        vise::NativeHandle new_ped{};
        bool refused = false;
        const int poll = scarlett::poll_async_entity_task(pending_ped_morph_.spawn_task, new_ped, refused);
        if (poll == 0) {
            return;
        }
        if (poll < 0 || !new_ped.valid() || !inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, new_ped)) {
            abort_morph(refused ? ("Engine refused ped spawn: " + pending_ped_morph_.label)
                                : ("Ped spawn failed/timed out: " + pending_ped_morph_.label));
            return;
        }

        const auto old_ped = get_player_ped();
        const auto old_pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, old_ped, true);
        const float old_hdg = inv_.call<float>(natives::hash::GET_ENTITY_HEADING, old_ped);
        const auto old_veh = old_ped.valid() ? get_player_vehicle(old_ped) : vise::NativeHandle{};
        const int32_t old_seat = old_veh.valid() ? find_ped_vehicle_seat(old_ped, old_veh) : -2;
        if (finite_vec3(old_pos)) {
            pending_ped_morph_.target_pos = old_pos;
            pending_ped_morph_.target_heading = std::isfinite(old_hdg) ? old_hdg : pending_ped_morph_.target_heading;
        }
        pending_ped_morph_.old_ped = old_ped;
        pending_ped_morph_.target_veh = old_veh;
        pending_ped_morph_.target_seat = old_seat;
        pending_ped_morph_.new_ped = new_ped;

        // 1. Guard against degenerate handle aliasing, immobilize & disarm newly spawned ped
        // before handover so hostile animals (alligators/sharks/snakes) cannot bite the player
        // during the 1-2 tick swap window.
        if (handles_equal(new_ped, old_ped)) {
            log(VISE_LOG_WARN, "Ped spawn returned active player handle for " + pending_ped_morph_.label);
            abort_morph("Ped spawn returned active player ped: " + pending_ped_morph_.label);
            return;
        }
        inv_.call<void>(natives::hash::FREEZE_ENTITY_POSITION, new_ped, true);
        inv_.call<void>(natives::hash::SET_ENTITY_COLLISION, new_ped, false, false, false);
        inv_.call<void>(natives::hash::CLEAR_PED_TASKS_IMMEDIATELY, new_ped, false, false);
        (void)scarlett::set_entity_visibility_safe(inv_, new_ped, true);
        inv_.call<void>(natives::hash::SET_ENTITY_AS_MISSION_ENTITY, new_ped, true, true);

        // 2. Copy outfit if requested (e.g. Become Nearest / Nearby NPC).
        if (pending_ped_morph_.copy_outfit && pending_ped_morph_.source_outfit_ped.valid() &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, pending_ped_morph_.source_outfit_ped)) {
            (void)copy_outfit_between_peds(pending_ped_morph_.source_outfit_ped, new_ped);
        }

        // 3. Preserve original story protagonist handle (NEVER delete Jason/Lucia!).
        const bool old_is_temp = std::any_of(
            morphed_temp_peds_.begin(), morphed_temp_peds_.end(),
            [&](vise::NativeHandle h) { return handles_equal(h, old_ped); });
        if (old_ped.valid() && !old_is_temp && !original_protagonist_ped_.valid()) {
            original_protagonist_ped_ = old_ped;
            original_protagonist_model_hash_ = inv_.call<uint64_t>(natives::hash::GET_ENTITY_MODEL, old_ped);
            uint32_t pc_hash = scarlett::resolve_ped_perschar_hash(inv_, old_ped);
            if (pc_hash == 0u) {
                pc_hash = story_protagonist_perschar_for_model(original_protagonist_model_hash_);
            }
            original_protagonist_perschar_hash_ = pc_hash;
        }

        // 4. Switch player control cleanly to the new ped.
        const bool swapped = inv_.call<bool>(
            natives::hash::CHANGE_PLAYER_TO_PED,
            static_cast<int32_t>(0),
            new_ped,
            true,
            false,
            false);

        if (!swapped) {
            natives::AlignedHandle aligned(new_ped);
            inv_.call<void>(natives::hash::DELETE_PED, &aligned);
            abort_morph("Model morph rejected by engine: " + pending_ped_morph_.label);
            return;
        }

        pending_ped_morph_.phase = PedMorphPhase::WaitingPlayerSwap;
        pending_ped_morph_.elapsed_sec = 0.0;
        return;
    }

    if (pending_ped_morph_.phase == PedMorphPhase::WaitingPlayerSwap) {
        const auto np = pending_ped_morph_.new_ped;
        const auto cur_player = get_player_ped();
        if (!handles_equal(cur_player, np)) {
            if (pending_ped_morph_.elapsed_sec > 4.0) {
                abort_morph("Player switch did not settle for: " + pending_ped_morph_.label, true);
            }
            return;
        }

        const auto old_ped = pending_ped_morph_.old_ped;
        if (!pending_ped_morph_.old_ped_settled) {
            const bool old_exists = old_ped.valid() &&
                inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, old_ped);
            const auto action = classify_replaced_player_ped(
                old_exists,
                handles_equal(old_ped, np),
                handles_equal(old_ped, original_protagonist_ped_));
            if (action == ReplacedPedAction::ParkStoryProtagonist) {
                // Freeze, block events, and hide. Visibility alone leaves the AI fighting.
                park_story_protagonist(inv_, old_ped);
                original_protagonist_hidden_ = true;
            } else if (action == ReplacedPedAction::DeleteMorphedPed) {
                morphed_temp_peds_.erase(
                    std::remove_if(morphed_temp_peds_.begin(), morphed_temp_peds_.end(),
                                   [&](vise::NativeHandle h) { return handles_equal(h, old_ped); }),
                    morphed_temp_peds_.end());
                delete_replaced_morph_ped(inv_, old_ped);
            }
            pending_ped_morph_.old_ped_settled = true;
        }

        if (!handles_equal(np, original_protagonist_ped_)) {
            morphed_temp_peds_.push_back(np);
        }

        // Teleport new ped to exact prior position, heading, and vehicle seat if applicable.
        if (pending_ped_morph_.target_veh.valid() &&
            pending_ped_morph_.target_seat >= -1 &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, pending_ped_morph_.target_veh)) {
            inv_.call<void>(natives::hash::TASK_WARP_PED_INTO_VEHICLE,
                            np, pending_ped_morph_.target_veh, pending_ped_morph_.target_seat);
        } else if (finite_vec3(pending_ped_morph_.target_pos)) {
            inv_.call<void>(natives::hash::SET_ENTITY_COORDS_HEADING_NO_OFF,
                            np,
                            pending_ped_morph_.target_pos,
                            pending_ped_morph_.target_heading,
                            false,
                            false,
                            0.0f);
        }

        // Unfreeze, re-enable collision, and re-assert full visibility after player handover.
        inv_.call<void>(natives::hash::FREEZE_ENTITY_POSITION, np, false);
        inv_.call<void>(natives::hash::SET_ENTITY_COLLISION, np, true, true, false);
        (void)scarlett::set_entity_visibility_safe(inv_, np, true);

        const uint64_t actual_model = inv_.call<uint64_t>(natives::hash::GET_ENTITY_MODEL, np);
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            cached_player_model_hash_ = (actual_model != 0u) ? actual_model : pending_ped_morph_.model_hash;
        }
        {
            char diag[256]{};
            std::snprintf(
                diag, sizeof(diag),
                "Ped morph settled: label=%s old=(0x%llX,0x%llX) new=(0x%llX,0x%llX) req_model=0x%016llX actual_model=0x%016llX protag_hidden=%d",
                pending_ped_morph_.label.c_str(),
                static_cast<unsigned long long>(old_ped.lo),
                static_cast<unsigned long long>(old_ped.hi),
                static_cast<unsigned long long>(np.lo),
                static_cast<unsigned long long>(np.hi),
                static_cast<unsigned long long>(pending_ped_morph_.model_hash),
                static_cast<unsigned long long>(actual_model),
                original_protagonist_hidden_ ? 1 : 0);
            log(VISE_LOG_INFO, diag);
        }

        abort_morph("Morphed into " + pending_ped_morph_.label);
    }
}

void Trainer::change_player_model_hash(uint64_t hash64, const std::string& label) {
    if (hash64 == 0u) {
        notify("Invalid ped model hash");
        return;
    }
    const std::string resolved_label = label.empty() ? format_hash64(hash64) : label;
    enqueue([this, hash64, resolved_label]() {
        begin_ped_morph_internal(hash64, resolved_label, vise::NativeHandle{}, false);
    });
}

void Trainer::change_player_model_name(const std::string& name_or_hex) {
    uint64_t hash64 = 0u;
    std::string label;
    if (!parse_model_name_or_hash64(name_or_hex, hash64, label)) {
        notify("Enter a valid ped model name or 0x... hash64");
        return;
    }
    change_player_model_hash(hash64, label);
}

void Trainer::refresh_nearby_npcs() {
    enqueue([this]() {
        const auto ped = get_player_ped();
        if (!ped.valid()) {
            notify("Local player not ready");
            return;
        }
        const auto pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, ped, true);
        auto nearby = scarlett::find_nearby_peds(inv_, ped, pos, 120.0f, 32u);
        std::vector<NearbyNpcInspectInfo> inspect;
        inspect.reserve(nearby.size());
        for (const auto& entry : nearby) {
            NearbyNpcInspectInfo info{};
            if (entry.handle.valid() && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, entry.handle)) {
                info.health = inv_.call<int32_t>(natives::hash::GET_ENTITY_HEALTH, entry.handle);
                info.max_health = inv_.call<int32_t>(natives::hash::GET_PED_MAX_HEALTH, entry.handle);
            }
            inspect.push_back(info);
        }
        const std::size_t n = nearby.size();
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            nearby_npcs_cache_ = std::move(nearby);
            nearby_npcs_inspect_cache_ = std::move(inspect);
        }
        notify("Found " + std::to_string(n) + " nearby NPC(s)");
    });
}

void Trainer::become_nearest_npc(bool copy_outfit) {
    enqueue([this, copy_outfit]() {
        const auto ped = get_player_ped();
        if (!ped.valid()) {
            notify("Local player not ready");
            return;
        }
        const auto pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, ped, true);
        auto nearby = scarlett::find_nearby_peds(inv_, ped, pos, 120.0f, 16u);
        std::vector<NearbyNpcInspectInfo> inspect;
        inspect.reserve(nearby.size());
        for (const auto& entry : nearby) {
            NearbyNpcInspectInfo info{};
            if (entry.handle.valid() && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, entry.handle)) {
                info.health = inv_.call<int32_t>(natives::hash::GET_ENTITY_HEALTH, entry.handle);
                info.max_health = inv_.call<int32_t>(natives::hash::GET_PED_MAX_HEALTH, entry.handle);
            }
            inspect.push_back(info);
        }
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            nearby_npcs_cache_ = nearby;
            nearby_npcs_inspect_cache_ = std::move(inspect);
        }
        if (nearby.empty()) {
            notify("No nearby NPC found within 120m");
            return;
        }
        const auto& target = nearby.front();
        begin_ped_morph_internal(target.model_hash64, target.label, target.handle, copy_outfit);
    });
}

void Trainer::become_nearby_npc(std::size_t idx, bool copy_outfit) {
    enqueue([this, idx, copy_outfit]() {
        NearbyPedEntry target{};
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            if (idx >= nearby_npcs_cache_.size()) {
                notify("Nearby NPC index out of range - refresh first");
                return;
            }
            target = nearby_npcs_cache_[idx];
        }
        begin_ped_morph_internal(target.model_hash64, target.label, target.handle, copy_outfit);
    });
}

// Nearby NPC Quick Actions (NPC inspector patterns inspired by ACDevkit/Kerosene src/npc.cpp, MIT).
void Trainer::teleport_to_nearby_npc(std::size_t idx) {
    enqueue([this, idx]() {
        const auto ped = get_player_ped();
        if (!ped.valid()) {
            notify("Local player not ready");
            return;
        }
        NearbyPedEntry target{};
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            if (idx >= nearby_npcs_cache_.size()) {
                notify("Nearby NPC index out of range - refresh first");
                return;
            }
            target = nearby_npcs_cache_[idx];
        }
        if (!target.handle.valid() || !inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, target.handle)) {
            notify("Target NPC no longer exists");
            return;
        }
        const auto npc_pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, target.handle, true);
        if (!finite_vec3(npc_pos)) {
            notify("Target NPC coordinates unavailable");
            return;
        }
        const float npc_hdg = inv_.call<float>(natives::hash::GET_ENTITY_HEADING, target.handle);
        const float safe_hdg = std::isfinite(npc_hdg) ? npc_hdg : 0.0f;
        const auto npc_fwd = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_FORWARD_VECTOR, target.handle);
        const float fwd_len_sq = npc_fwd.x * npc_fwd.x + npc_fwd.y * npc_fwd.y;
        vise::Vec3 dst{};
        if (finite_vec3(npc_fwd) && fwd_len_sq > 0.01f) {
            dst = {npc_pos.x - npc_fwd.x * 2.0f, npc_pos.y - npc_fwd.y * 2.0f, npc_pos.z + 0.1f};
        } else {
            dst = {npc_pos.x + std::sin(safe_hdg) * 2.0f,
                   npc_pos.y - std::cos(safe_hdg) * 2.0f,
                   npc_pos.z + 0.1f};
        }
        teleport_entity_safe(ped, dst, safe_hdg, true);
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            if (idx < nearby_npcs_cache_.size() &&
                handles_equal(nearby_npcs_cache_[idx].handle, target.handle)) {
                nearby_npcs_cache_[idx].distance_m = 2.0f;
            }
        }
        notify("Teleported to " + target.label);
    });
}

void Trainer::bring_nearby_npc(std::size_t idx) {
    enqueue([this, idx]() {
        const auto ped = get_player_ped();
        if (!ped.valid()) {
            notify("Local player not ready");
            return;
        }
        NearbyPedEntry target{};
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            if (idx >= nearby_npcs_cache_.size()) {
                notify("Nearby NPC index out of range - refresh first");
                return;
            }
            target = nearby_npcs_cache_[idx];
        }
        if (!target.handle.valid() || !inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, target.handle)) {
            notify("Target NPC no longer exists");
            return;
        }
        if (handles_equal(target.handle, ped)) {
            notify("Cannot bring your own player ped");
            return;
        }
        const auto player_pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, ped, true);
        if (!finite_vec3(player_pos)) {
            notify("Player coordinates unavailable");
            return;
        }
        const float player_hdg = inv_.call<float>(natives::hash::GET_ENTITY_HEADING, ped);
        const float safe_hdg = std::isfinite(player_hdg) ? player_hdg : 0.0f;
        const auto player_fwd = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_FORWARD_VECTOR, ped);
        const float fwd_len_sq = player_fwd.x * player_fwd.x + player_fwd.y * player_fwd.y;
        vise::Vec3 dst{};
        if (finite_vec3(player_fwd) && fwd_len_sq > 0.01f) {
            dst = {player_pos.x + player_fwd.x * 2.0f,
                   player_pos.y + player_fwd.y * 2.0f,
                   player_pos.z + 0.1f};
        } else {
            dst = {player_pos.x - std::sin(safe_hdg) * 2.0f,
                   player_pos.y + std::cos(safe_hdg) * 2.0f,
                   player_pos.z + 0.1f};
        }
        float face_hdg = safe_hdg + kPi;
        if (face_hdg > kPi) {
            face_hdg -= 2.0f * kPi;
        }
        inv_.call<void>(natives::hash::SET_ENTITY_COORDS_HEADING_NO_OFF,
                        target.handle, dst, face_hdg, false, false, 0.0f);
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            if (idx < nearby_npcs_cache_.size() &&
                handles_equal(nearby_npcs_cache_[idx].handle, target.handle)) {
                nearby_npcs_cache_[idx].distance_m = 2.0f;
            }
        }
        notify("Brought " + target.label + " to you");
    });
}

void Trainer::heal_nearby_npc(std::size_t idx) {
    enqueue([this, idx]() {
        NearbyPedEntry target{};
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            if (idx >= nearby_npcs_cache_.size()) {
                notify("Nearby NPC index out of range - refresh first");
                return;
            }
            target = nearby_npcs_cache_[idx];
        }
        if (!target.handle.valid() || !inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, target.handle)) {
            notify("Target NPC no longer exists");
            return;
        }
        int32_t max_hp = inv_.call<int32_t>(natives::hash::GET_PED_MAX_HEALTH, target.handle);
        if (max_hp < 200) {
            max_hp = 200;
        }
        inv_.call<void>(natives::hash::SET_ENTITY_HEALTH,
                        target.handle, max_hp, vise::NativeHandle{}, false, false);
        inv_.call<void>(natives::hash::CLEAR_PED_BLOOD_DAMAGE, target.handle);
        inv_.call<void>(natives::hash::CLEAR_PED_WETNESS, target.handle);
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            if (idx < nearby_npcs_cache_.size() &&
                handles_equal(nearby_npcs_cache_[idx].handle, target.handle)) {
                if (nearby_npcs_inspect_cache_.size() < nearby_npcs_cache_.size()) {
                    nearby_npcs_inspect_cache_.resize(nearby_npcs_cache_.size());
                }
                nearby_npcs_inspect_cache_[idx].health = max_hp;
                nearby_npcs_inspect_cache_[idx].max_health = max_hp;
            }
        }
        notify("Healed " + target.label + " (HP " + std::to_string(max_hp) + ")");
    });
}

void Trainer::spawn_nearby_npc_as_bodyguard(std::size_t idx) {
    enqueue([this, idx]() {
        const auto ped = get_player_ped();
        if (!ped.valid()) {
            notify("Local player not ready");
            return;
        }
        NearbyPedEntry target{};
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            if (idx >= nearby_npcs_cache_.size()) {
                notify("Nearby NPC index out of range - refresh first");
                return;
            }
            target = nearby_npcs_cache_[idx];
        }
        if (target.model_hash64 == 0u) {
            notify("Target NPC model hash unavailable");
            return;
        }
        if (pending_bg_spawn_.phase != BodyguardSpawnPhase::Idle) {
            notify("Bodyguard spawn already in progress");
            return;
        }
        if (!inv_.call<bool>(natives::hash::IS_MODEL_VALID, target.model_hash64) ||
            !inv_.call<bool>(natives::hash::IS_MODEL_A_PED, target.model_hash64)) {
            notify("Model is not a valid ped: " + target.label);
            return;
        }

        const auto pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, ped, true);
        const float hdg = inv_.call<float>(natives::hash::GET_ENTITY_HEADING, ped);
        const float safe_hdg = std::isfinite(hdg) ? hdg : 0.0f;

        pending_bg_spawn_ = {};
        pending_bg_spawn_.phase = BodyguardSpawnPhase::WaitingModel;
        pending_bg_spawn_.model_hash = target.model_hash64;
        pending_bg_spawn_.label = target.label.empty() ? format_hash64(target.model_hash64) : target.label;
        pending_bg_spawn_.spawn_heading = safe_hdg;
        pending_bg_spawn_.spawn_pos = {
            pos.x - std::sin(safe_hdg) * 2.5f,
            pos.y + std::cos(safe_hdg) * 2.5f,
            pos.z,
        };
        pending_bg_spawn_.source_outfit_ped = target.handle;

        inv_.call<void>(natives::hash::REQUEST_MODEL, target.model_hash64);
        notify("Spawning bodyguard copy: " + pending_bg_spawn_.label + "...");
    });
}

void Trainer::advance_bodyguard_spawn(vise::NativeHandle ped, double dt) {
    if (pending_bg_spawn_.phase == BodyguardSpawnPhase::Idle) {
        return;
    }
    pending_bg_spawn_.elapsed_sec += dt;
    pending_bg_spawn_.poll_timer_sec += dt;

    auto abort_spawn = [&](const std::string& msg) {
        if (pending_bg_spawn_.model_hash != 0u) {
            inv_.call<void>(natives::hash::SET_MODEL_AS_NO_LONGER_NEEDED, pending_bg_spawn_.model_hash);
        }
        pending_bg_spawn_ = {};
        if (!msg.empty()) {
            notify(msg);
        }
    };

    if (pending_bg_spawn_.elapsed_sec > 12.0) {
        abort_spawn("Bodyguard spawn timed out: " + pending_bg_spawn_.label);
        return;
    }

    if (pending_bg_spawn_.phase == BodyguardSpawnPhase::WaitingModel) {
        if (pending_bg_spawn_.spawn_task.submit_retries == 0 && pending_bg_spawn_.poll_timer_sec < 0.05) {
            return;
        }
        pending_bg_spawn_.poll_timer_sec = 0.0;
        if (!inv_.call<bool>(natives::hash::HAS_MODEL_LOADED, pending_bg_spawn_.model_hash)) {
            return;
        }

        const auto cur_ped = ped.valid() ? ped : get_player_ped();
        const auto cur_pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, cur_ped, true);
        const float cur_hdg = inv_.call<float>(natives::hash::GET_ENTITY_HEADING, cur_ped);
        if (finite_vec3(cur_pos)) {
            const float safe_hdg = std::isfinite(cur_hdg) ? cur_hdg : pending_bg_spawn_.spawn_heading;
            pending_bg_spawn_.spawn_heading = safe_hdg;
            pending_bg_spawn_.spawn_pos = {
                cur_pos.x - std::sin(safe_hdg) * 2.5f,
                cur_pos.y + std::cos(safe_hdg) * 2.5f,
                cur_pos.z,
            };
        }

        constexpr int32_t kMaxTaskSubmitRetries = 30;
        const int32_t retries = pending_bg_spawn_.spawn_task.submit_retries;
        std::string reason;
        if (!scarlett::submit_ped_create_task(
                inv_,
                pending_bg_spawn_.model_hash,
                pending_bg_spawn_.spawn_pos,
                pending_bg_spawn_.spawn_heading,
                pending_bg_spawn_.spawn_task,
                &reason)) {
            if (scarlett::game_image_base() != 0u &&
                scarlett::is_transient_task_token_reason(reason) &&
                retries < kMaxTaskSubmitRetries) {
                pending_bg_spawn_.spawn_task.submit_retries = retries + 1;
                return;
            }
            const std::string detail = reason.empty() ? "unknown" : reason;
            abort_spawn("Bodyguard spawner unavailable (" + detail + ")");
            return;
        }
        pending_bg_spawn_.phase = BodyguardSpawnPhase::WaitingSpawnTask;
        pending_bg_spawn_.elapsed_sec = 0.0;
        return;
    }

    if (pending_bg_spawn_.phase == BodyguardSpawnPhase::WaitingSpawnTask) {
        vise::NativeHandle guard_ped{};
        bool refused = false;
        const int poll = scarlett::poll_async_entity_task(pending_bg_spawn_.spawn_task, guard_ped, refused);
        if (poll == 0) {
            return;
        }
        if (poll < 0 || !guard_ped.valid() || !inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, guard_ped)) {
            abort_spawn(refused ? ("Engine refused bodyguard spawn: " + pending_bg_spawn_.label)
                                : ("Bodyguard spawn failed: " + pending_bg_spawn_.label));
            return;
        }

        (void)scarlett::set_entity_visibility_safe(inv_, guard_ped, true);
        inv_.call<void>(natives::hash::SET_ENTITY_AS_MISSION_ENTITY, guard_ped, true, true);
        if (pending_bg_spawn_.source_outfit_ped.valid() &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, pending_bg_spawn_.source_outfit_ped)) {
            (void)copy_outfit_between_peds(pending_bg_spawn_.source_outfit_ped, guard_ped);
        }

        const auto cur_ped = ped.valid() ? ped : get_player_ped();
        if (cur_ped.valid()) {
            prune_invalid_bodyguards();
            configure_bodyguard(cur_ped, guard_ped);
        }
        bodyguards_.push_back(TrackedBodyguard{guard_ped, false});
        bodyguard_count_cached_.store(bodyguards_.size(), std::memory_order_release);

        abort_spawn("Spawned bodyguard copy: " + pending_bg_spawn_.label);
    }
}

void Trainer::delete_nearby_npc(std::size_t idx) {
    enqueue([this, idx]() {
        const auto player_ped = get_player_ped();
        NearbyPedEntry target{};
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            if (idx >= nearby_npcs_cache_.size()) {
                notify("Nearby NPC index out of range - refresh first");
                return;
            }
            target = nearby_npcs_cache_[idx];
        }
        if (!target.handle.valid()) {
            notify("Target NPC handle invalid");
            return;
        }
        // Strict safety guard: NEVER allow deleting player ped, preserved original protagonist, or story partner!
        if ((player_ped.valid() && handles_equal(target.handle, player_ped)) ||
            inv_.call<bool>(natives::hash::IS_PED_A_PLAYER, target.handle)) {
            notify("Refused: cannot delete player ped");
            return;
        }
        if (original_protagonist_ped_.valid() && handles_equal(target.handle, original_protagonist_ped_)) {
            notify("Refused: cannot delete preserved original protagonist ped");
            return;
        }
        const auto partner_ped = inv_.call<vise::NativeHandle>(natives::hash::GET_PARTNER_PED);
        if (partner_ped.valid() && handles_equal(target.handle, partner_ped)) {
            notify("Refused: cannot delete story partner ped");
            return;
        }
        if (!inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, target.handle)) {
            notify("Target NPC no longer exists");
            return;
        }

        // Remove from tracked bodyguards if present.
        const auto bg_before = bodyguards_.size();
        bodyguards_.erase(
            std::remove_if(bodyguards_.begin(), bodyguards_.end(),
                           [&](const TrackedBodyguard& bg) { return handles_equal(bg.handle, target.handle); }),
            bodyguards_.end());
        if (bodyguards_.size() != bg_before) {
            bodyguard_count_cached_.store(bodyguards_.size(), std::memory_order_release);
        }

        inv_.call<void>(natives::hash::SET_ENTITY_AS_MISSION_ENTITY, target.handle, true, true);
        natives::delete_ped_safe(inv_, target.handle);
        if (inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, target.handle)) {
            inv_.call<void>(natives::hash::DELETE_ENTITY_DEFERRED, target.handle);
        }

        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            if (idx < nearby_npcs_cache_.size() &&
                handles_equal(nearby_npcs_cache_[idx].handle, target.handle)) {
                nearby_npcs_cache_.erase(nearby_npcs_cache_.begin() + static_cast<std::ptrdiff_t>(idx));
                if (idx < nearby_npcs_inspect_cache_.size()) {
                    nearby_npcs_inspect_cache_.erase(
                        nearby_npcs_inspect_cache_.begin() + static_cast<std::ptrdiff_t>(idx));
                }
            }
        }
        notify("Deleted NPC: " + target.label);
    });
}

void Trainer::refresh_live_ped_models() {
    enqueue([this]() {
        auto live = scarlett::enumerate_loaded_ped_models(512u);
        const std::size_t n = live.size();
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            live_ped_models_cache_ = std::move(live);
        }
        notify("Discovered " + std::to_string(n) + " loaded ped model(s)");
    });
}

void Trainer::validate_ped_category(std::size_t category_idx) {
    if (category_idx >= ped_catalog::kPedCategories.size()) {
        return;
    }
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        if (ped_cat_validated_[category_idx]) {
            return;
        }
    }
    enqueue([this, category_idx]() {
        if (!inv_.ready()) {
            return;
        }
        const auto& cat = ped_catalog::kPedCategories[category_idx];
        const std::size_t first = static_cast<std::size_t>(cat.first_index);
        const std::size_t end = std::min(first + static_cast<std::size_t>(cat.count),
                                         ped_catalog::kPedCatalog.size());
        std::vector<uint8_t> results;
        results.reserve(end - first);
        for (std::size_t i = first; i < end; ++i) {
            const uint64_t h = ped_catalog::kPedCatalog[i].model_hash64;
            const bool ok = (h != 0u) && inv_.call<bool>(natives::hash::IS_MODEL_A_PED, h);
            results.push_back(ok ? static_cast<uint8_t>(1u) : static_cast<uint8_t>(2u));
        }
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            for (std::size_t j = 0u; j < results.size(); ++j) {
                ped_model_valid_cache_[first + j] = results[j];
            }
            ped_cat_validated_[category_idx] = true;
        }
    });
}

void Trainer::set_ped_show_all_models(bool show_all) {
    std::lock_guard<std::mutex> lk(state_mutex_);
    ped_show_all_models_ = show_all;
}

bool Trainer::ped_show_all_models() const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return ped_show_all_models_;
}

bool Trainer::restore_original_protagonist_internal(bool quiet_if_not_morphed) {
    if (!inv_.ready()) {
        if (!quiet_if_not_morphed) {
            notify("Natives unavailable");
        }
        return false;
    }
    const auto cur_ped = get_player_ped();
    if (!original_protagonist_ped_.valid() ||
        !inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, original_protagonist_ped_)) {
        original_protagonist_ped_ = {};
        original_protagonist_model_hash_ = 0u;
        original_protagonist_perschar_hash_ = 0u;
        original_protagonist_hidden_ = false;
        if (!quiet_if_not_morphed) {
            notify("Already on story protagonist ped");
        }
        return false;
    }
    if (handles_equal(cur_ped, original_protagonist_ped_)) {
        if (original_protagonist_hidden_) {
            unpark_story_protagonist(inv_, original_protagonist_ped_);
            original_protagonist_hidden_ = false;
        }
        if (!quiet_if_not_morphed) {
            notify("Already on original protagonist ped");
        }
        return true;
    }

    const auto pos = cur_ped.valid()
                         ? inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, cur_ped, true)
                         : vise::Vec3{};
    const float hdg = cur_ped.valid()
                          ? inv_.call<float>(natives::hash::GET_ENTITY_HEADING, cur_ped)
                          : 0.0f;
    const auto veh = cur_ped.valid() ? get_player_vehicle(cur_ped) : vise::NativeHandle{};
    const int32_t seat = veh.valid() ? find_ped_vehicle_seat(cur_ped, veh) : -2;

    const auto orig = original_protagonist_ped_;
    unpark_story_protagonist(inv_, orig);
    original_protagonist_hidden_ = false;

    if (finite_vec3(pos)) {
        inv_.call<void>(natives::hash::SET_ENTITY_COORDS_HEADING_NO_OFF,
                        orig, pos, std::isfinite(hdg) ? hdg : 0.0f, false, false, 0.0f);
    }

    const bool swapped = inv_.call<bool>(
        natives::hash::CHANGE_PLAYER_TO_PED,
        static_cast<int32_t>(0),
        orig,
        true,
        false,
        false);
    if (!swapped) {
        park_story_protagonist(inv_, orig);
        original_protagonist_hidden_ = true;
        if (!quiet_if_not_morphed) {
            notify("Failed to switch back to original protagonist ped");
        }
        return false;
    }

    if (veh.valid() && seat >= -1 && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, veh)) {
        inv_.call<void>(natives::hash::TASK_WARP_PED_INTO_VEHICLE, orig, veh, seat);
    }

    // Delete the ped we just swapped away from. It is never the story protagonist.
    morphed_temp_peds_.erase(
        std::remove_if(morphed_temp_peds_.begin(), morphed_temp_peds_.end(),
                       [&](vise::NativeHandle h) { return handles_equal(h, cur_ped); }),
        morphed_temp_peds_.end());
    if (cur_ped.valid() && !handles_equal(cur_ped, orig)) {
        delete_replaced_morph_ped(inv_, cur_ped);
    }

    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        cached_player_model_hash_ = original_protagonist_model_hash_;
        if (original_protagonist_perschar_hash_ == scarlett::kPersCharJason ||
            original_protagonist_perschar_hash_ == scarlett::kPersCharLucia) {
            cached_protagonist_hash_ = original_protagonist_perschar_hash_;
            wardrobe_is_male_ = (original_protagonist_perschar_hash_ != scarlett::kPersCharLucia);
        }
        wardrobe_inventory_loaded_ = false;
        wardrobe_owned_map_.clear();
    }

    // Back on the original story protagonist: clear saved morph state so future
    // Jason <-> Lucia switches followed by new NPC morphs capture the active protagonist cleanly.
    original_protagonist_ped_ = {};
    original_protagonist_model_hash_ = 0u;
    original_protagonist_perschar_hash_ = 0u;
    original_protagonist_hidden_ = false;

    if (!quiet_if_not_morphed) {
        notify("Restored original protagonist ped");
    }
    return true;
}

void Trainer::restore_original_protagonist() {
    enqueue([this]() {
        (void)restore_original_protagonist_internal(false);
    });
}

void Trainer::restore_protagonist(bool lucia) {
    enqueue([this, lucia]() {
        const uint32_t target_hash = lucia ? scarlett::kPersCharLucia : scarlett::kPersCharJason;
        const bool restored_from_morph = restore_original_protagonist_internal(true);
        if (restored_from_morph) {
            const uint32_t cur_hash = inv_.call<uint32_t>(
                natives::hash::GET_PLAYER_CHARACTER_HASH, static_cast<int32_t>(0));
            if (cur_hash == target_hash) {
                notify(lucia ? "Restored Lucia" : "Restored Jason");
                return;
            }
        }
        try_swap_protagonist_path_a(target_hash);
    });
}

std::vector<NearbyPedEntry> Trainer::nearby_npcs_snapshot() const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return nearby_npcs_cache_;
}

std::vector<LiveModelEntry> Trainer::live_ped_models_snapshot() const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return live_ped_models_cache_;
}

uint64_t Trainer::current_player_model_hash() const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return cached_player_model_hash_;
}

// ---------------------------------------------------------------------------
// Character Customizer & Wardrobe (6,311 named items across 43 categories
// + Inventory Wardrobe runtime + PersChar rebuild + COutfitManager)
// ---------------------------------------------------------------------------

void Trainer::sync_player_wardrobe_cache(const scarlett::PlayerWardrobeState& state) {
    std::unordered_map<uint32_t, bool> owned_map;
    owned_map.reserve(state.items.size() * 2u + 16u);
    for (const auto& item : state.items) {
        auto it = owned_map.find(item.item_hash);
        if (it == owned_map.end()) {
            owned_map.emplace(item.item_hash, item.worn);
        } else if (item.worn) {
            it->second = true;
        }
    }
    std::lock_guard<std::mutex> lk(state_mutex_);
    wardrobe_owned_map_ = std::move(owned_map);
    wardrobe_is_male_ = state.is_male;
    wardrobe_inventory_loaded_ = true;
}

void Trainer::refresh_player_wardrobe(bool silent) {
    enqueue([this, silent]() {
        if (!inv_.ready()) {
            if (!silent) {
                notify("Natives unavailable");
            }
            return;
        }
        const auto ped = get_player_ped();
        if (!ped.valid()) {
            if (!silent) {
                notify("Local player not ready");
            }
            return;
        }
        scarlett::PlayerWardrobeState state{};
        if (scarlett::load_player_wardrobe(inv_, ped, state, -1)) {
            const std::size_t owned_cnt = state.items.size();
            const bool is_male = state.is_male;
            sync_player_wardrobe_cache(state);
            if (!silent) {
                notify(std::string(is_male ? "Jason" : "Lucia") + " wardrobe loaded (" +
                       std::to_string(owned_cnt) + " owned items)");
            }
            return;
        }
        // Fallback gender detection from protagonist character hash if inventory tree unavailable.
        const uint32_t ch = inv_.call<uint32_t>(
            natives::hash::GET_PLAYER_CHARACTER_HASH, static_cast<int32_t>(0));
        if (ch == scarlett::kPersCharJason || ch == scarlett::kPersCharLucia) {
            std::lock_guard<std::mutex> lk(state_mutex_);
            wardrobe_is_male_ = (ch != scarlett::kPersCharLucia);
        }
        if (!silent) {
            notify("Story wardrobe inventory unavailable (switch back to Jason/Lucia)");
        }
    });
}

void Trainer::begin_wardrobe_perschar_rebuild(vise::NativeHandle ped, bool is_male, const std::string& label) {
    if (!inv_.ready() || !ped.valid()) {
        return;
    }
    uint32_t char_hash = scarlett::resolve_ped_perschar_hash(inv_, ped);
    if (char_hash != scarlett::kPersCharJason && char_hash != scarlett::kPersCharLucia) {
        char_hash = is_male ? scarlett::kPersCharJason : scarlett::kPersCharLucia;
    }
    vise::NativeHandle pc = inv_.call<vise::NativeHandle>(natives::hash::PERSCHAR_GET_INDEX_FROM_PED, ped);
    if (!pc.valid() || !inv_.call<bool>(natives::hash::PERSCHAR_IS_PERSISTENT_CHAR_VALID, pc)) {
        pc = inv_.call<vise::NativeHandle>(natives::hash::QUERY_PERSCHAR_INDEX_FROM_HASH, char_hash);
    }
    if (!pc.valid() || !inv_.call<bool>(natives::hash::PERSCHAR_IS_PERSISTENT_CHAR_VALID, pc)) {
        pc = inv_.call<vise::NativeHandle>(natives::hash::PERSCHAR_CREATE_PERSISTENT_CHARACTER, char_hash);
    }
    if (!pc.valid() || !inv_.call<bool>(natives::hash::PERSCHAR_IS_PERSISTENT_CHAR_VALID, pc)) {
        return;
    }

    const auto pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, ped, true);
    const float hdg = inv_.call<float>(natives::hash::GET_ENTITY_HEADING, ped);
    const auto veh = get_player_vehicle(ped);
    const int32_t seat = veh.valid() ? find_ped_vehicle_seat(ped, veh) : -2;

    pending_wardrobe_op_ = {};
    pending_wardrobe_op_.phase = WardrobeOpPhase::WaitingPersCharDespawn;
    pending_wardrobe_op_.label = label;
    pending_wardrobe_op_.is_male = is_male;
    pending_wardrobe_op_.perschar = pc;
    pending_wardrobe_op_.saved_pos = pos;
    pending_wardrobe_op_.saved_heading = std::isfinite(hdg) ? hdg : 0.0f;
    pending_wardrobe_op_.saved_veh = veh;
    pending_wardrobe_op_.saved_seat = seat;
    pending_wardrobe_op_.wait_ticks = 0;
    pending_wardrobe_op_.elapsed_sec = 0.0;

    inv_.call<void>(natives::hash::PERSCHAR_FORCE_DESPAWN, pc);
}

void Trainer::equip_catalog_wardrobe_item(uint32_t item_hash, const std::string& label, bool equip_on) {
    if (item_hash == 0u) {
        notify("Invalid wardrobe item hash");
        return;
    }
    if (wardrobe_logic::is_wardrobe_body_item(item_hash)) {
        notify("Base body item stays equipped");
        return;
    }
    const std::string resolved = label.empty() ? format_hash32(item_hash) : label;
    enqueue([this, item_hash, resolved, equip_on]() {
        if (!inv_.ready()) {
            notify("Natives unavailable");
            return;
        }
        if (pending_wardrobe_op_.phase != WardrobeOpPhase::Idle) {
            notify("Wardrobe update already in progress");
            return;
        }
        const auto ped = get_player_ped();
        if (!ped.valid()) {
            notify("Local player not ready");
            return;
        }

        // On live GTA VI 1.0.2.1, dress the ped directly in place via the game's
        // look-inventory pipeline (0x01AD8D40 -> 0x01AD8A60 -> 0x02772770 -> 0x027993D0)
        // and MetaPed category removal (0x027AB720). This applies clothing, outfits,
        // hairstyles, hair colors, and cosmetics on the first click without waiting on
        // inventory grants or PersChar respawns.
        if (scarlett::game_image_base() != 0u) {
            const uint32_t protag = scarlett::resolve_ped_perschar_hash(inv_, ped);
            if (protag != live_dressed_protag_) {
                live_dressed_items_.clear();
                live_dressed_protag_ = protag;
            }
            if (protag != 0u) {
                (void)scarlett::clear_story_outfit_overrides(inv_, ped, protag);
            }

            scarlett::PlayerWardrobeState state{};
            const bool has_wardrobe = scarlett::load_player_wardrobe(inv_, ped, state, -1);
            if (has_wardrobe && state.find_owned(item_hash) != nullptr) {
                scarlett::AsyncEntityTask unused_task{};
                const auto st = scarlett::equip_wardrobe_inventory_item(
                    inv_, ped, state, item_hash, equip_on, unused_task);
                if (st == scarlett::WardrobeEquipStatus::EquippedImmediately) {
                    scarlett::PlayerWardrobeState refreshed{};
                    if (scarlett::load_player_wardrobe(inv_, ped, refreshed, state.is_male ? 1 : 0)) {
                        state = refreshed;
                        sync_player_wardrobe_cache(refreshed);
                    }
                }
            }

            auto lookup_cat = [](uint32_t h) noexcept -> std::optional<uint16_t> {
                const auto* ci = wardrobe_catalog::find_wardrobe_item(h);
                return (ci != nullptr) ? std::optional<uint16_t>(ci->category_idx) : std::nullopt;
            };
            const auto* target_ci = wardrobe_catalog::find_wardrobe_item(item_hash);

            std::vector<uint32_t> remove_cats;
            if (target_ci != nullptr) {
                wardrobe_logic::append_metaped_categories_for_wardrobe_category(
                    target_ci->category_idx, remove_cats);
            }

            const std::vector<uint32_t> pieces = wardrobe_logic::build_live_dress_piece_list(
                state.items, live_dressed_items_, item_hash, equip_on, lookup_cat);

            if (!equip_on) {
                if (target_ci != nullptr && target_ci->category_idx >= 31u && remove_cats.empty()) {
                    notify("Select another style to replace: " + resolved);
                    return;
                }
                std::string rm_reason;
                const bool removed = !remove_cats.empty() &&
                    scarlett::remove_ped_metaped_categories(
                        inv_, ped, remove_cats.data(), remove_cats.size(), &rm_reason);
                char log_buf[160]{};
                std::snprintf(log_buf, sizeof(log_buf),
                              "[wardrobe] live unequip: item=0x%08X cats=%zu ok=%d reason=%s",
                              item_hash, remove_cats.size(), removed ? 1 : 0,
                              rm_reason.empty() ? "-" : rm_reason.c_str());
                log(VISE_LOG_INFO, log_buf);
                notify(removed ? ("Unequipped: " + resolved) : ("Could not unequip: " + resolved));
                return;
            }

            // Dress directly in place with the updated piece list (which already omits
            // conflicting pieces) instead of pre-stripping MetaPed categories first, so
            // swapping shirts/tops transitions atomically without a brief naked flash frame.
            std::string dress_reason;
            const bool dressed = scarlett::dress_ped_live_items(
                inv_, ped, pieces.data(), pieces.size(), &dress_reason);
            char log_buf[192]{};
            std::snprintf(log_buf, sizeof(log_buf),
                          "[wardrobe] live dress: item=0x%08X pieces=%zu ok=%d reason=%s",
                          item_hash, pieces.size(), dressed ? 1 : 0,
                          dress_reason.empty() ? "-" : dress_reason.c_str());
            log(dressed ? VISE_LOG_INFO : VISE_LOG_WARN, log_buf);
            if (dressed) {
                notify("Equipped: " + resolved);
                return;
            }
            notify("Failed to equip " + resolved + (dress_reason.empty() ? "" : (" (" + dress_reason + ")")));
            return;
        }

        scarlett::PlayerWardrobeState state{};
        if (!scarlett::load_player_wardrobe(inv_, ped, state, -1)) {
            // Non-protagonist ped or offline mock: fall back to outfit collection API.
            if (equip_on) {
                const uint32_t coll = inv_.call<uint32_t>(natives::hash::REQUEST_OUTFIT_COLLECTION);
                if (natives::is_valid_outfit_collection(coll)) {
                    (void)inv_.call<bool>(natives::hash::COPY_PED_OUTFIT_TO_COLLECTION, ped, coll);
                    const uint64_t pair = natives::pack_outfit_item_pair(item_hash, 0u);
                    bool applied = false;
                    if (inv_.call<bool>(natives::hash::INSERT_OUTFIT_COLLECTION_ITEM, coll, pair)) {
                        applied = inv_.call<bool>(
                            natives::hash::FORCE_APPLY_OUTFIT_AND_OV_FROM_COLL,
                            coll, uint64_t{0}, ped, uint64_t{0}, uint64_t{0}, uint32_t{0});
                    }
                    inv_.call<void>(natives::hash::RELEASE_OUTFIT_COLLECTION, coll);
                    notify(applied ? ("Equipped " + resolved) : ("Story wardrobe unavailable for " + resolved));
                    return;
                }
            } else {
                inv_.call<void>(natives::hash::REMOVE_OUTFIT_KIT_FROM_PED, ped, item_hash);
            }
            notify("Story wardrobe unavailable (switch to Jason or Lucia)");
            return;
        }

        scarlett::AsyncEntityTask give_task{};
        std::string reason;
        const auto st = scarlett::equip_wardrobe_inventory_item(
            inv_, ped, state, item_hash, equip_on, give_task, &reason);

        switch (st) {
            case scarlett::WardrobeEquipStatus::EquippedImmediately: {
                scarlett::PlayerWardrobeState refreshed{};
                if (scarlett::load_player_wardrobe(inv_, ped, refreshed, state.is_male ? 1 : 0)) {
                    sync_player_wardrobe_cache(refreshed);
                }
                begin_wardrobe_perschar_rebuild(ped, state.is_male, resolved);
                notify((equip_on ? "Equipped: " : "Unequipped: ") + resolved);
                break;
            }
            case scarlett::WardrobeEquipStatus::EnqueuedGiveItem: {
                pending_wardrobe_op_ = {};
                pending_wardrobe_op_.phase = WardrobeOpPhase::WaitingGiveTask;
                pending_wardrobe_op_.item_hash = item_hash;
                pending_wardrobe_op_.label = resolved;
                pending_wardrobe_op_.equip_on = equip_on;
                pending_wardrobe_op_.is_male = state.is_male;
                pending_wardrobe_op_.give_task = give_task;
                pending_wardrobe_op_.elapsed_sec = 0.0;
                notify("Unlocking & equipping: " + resolved + "...");
                break;
            }
            case scarlett::WardrobeEquipStatus::NotWorn:
                notify("Not currently worn: " + resolved);
                break;
            case scarlett::WardrobeEquipStatus::Failed:
            default:
                if (equip_on &&
                    scarlett::game_image_base() != 0u &&
                    scarlett::is_transient_task_token_reason(reason)) {
                    pending_wardrobe_op_ = {};
                    pending_wardrobe_op_.phase = WardrobeOpPhase::WaitingGiveSubmit;
                    pending_wardrobe_op_.item_hash = item_hash;
                    pending_wardrobe_op_.label = resolved;
                    pending_wardrobe_op_.equip_on = equip_on;
                    pending_wardrobe_op_.is_male = state.is_male;
                    pending_wardrobe_op_.give_task.submit_retries = 1;
                    pending_wardrobe_op_.elapsed_sec = 0.0;
                    notify("Unlocking & equipping: " + resolved + "...");
                    break;
                }
                if (!reason.empty()) {
                    log(VISE_LOG_WARN, "Wardrobe item update failed for " + resolved + ": " + reason);
                    notify("Failed to update wardrobe item: " + resolved + " (" + reason + ")");
                } else {
                    notify("Failed to update wardrobe item: " + resolved);
                }
                break;
        }
    });
}

void Trainer::release_pending_outfit_strip() {
    if (natives::is_valid_outfit_collection(pending_outfit_strip_.collection) && inv_.ready()) {
        inv_.call<void>(natives::hash::RELEASE_OUTFIT_COLLECTION, pending_outfit_strip_.collection);
    }
    pending_outfit_strip_ = {};
}

void Trainer::advance_outfit_strip(vise::NativeHandle ped, double dt) {
    if (pending_outfit_strip_.phase != OutfitStripPhase::WaitingRequest) {
        return;
    }
    pending_outfit_strip_.elapsed_sec += dt;
    vise::NativeHandle target = pending_outfit_strip_.ped.valid() ? pending_outfit_strip_.ped : ped;
    const bool ped_ok = target.valid() &&
        inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, target);
    const bool timed_out = pending_outfit_strip_.elapsed_sec > 8.0;
    if (!ped_ok || timed_out) {
        log(VISE_LOG_WARN, timed_out
            ? "[wardrobe] outfit request timed out; collection released"
            : "[wardrobe] outfit request dropped; ped gone");
        release_pending_outfit_strip();
        return;
    }
    const bool loaded = inv_.call<bool>(
        natives::hash::HAS_OUTFIT_REQUEST_LOADED,
        pending_outfit_strip_.request_lo,
        pending_outfit_strip_.request_hi);
    if (!loaded) {
        return;
    }
    char req_msg[128]{};
    std::snprintf(req_msg, sizeof(req_msg),
                  "[wardrobe] applying outfit req lo=0x%016llX hi=0x%08X",
                  static_cast<unsigned long long>(pending_outfit_strip_.request_lo),
                  pending_outfit_strip_.request_hi);
    log(VISE_LOG_INFO, req_msg);
    const bool applied = inv_.call<bool>(
        natives::hash::APPLY_OUTFIT_REQUEST_TO_PED,
        target,
        pending_outfit_strip_.request_lo,
        pending_outfit_strip_.request_hi,
        false);
    log(VISE_LOG_INFO, applied
        ? "[wardrobe] outfit request applied"
        : "[wardrobe] outfit request loaded but apply returned 0");
    release_pending_outfit_strip();
}

void Trainer::advance_wardrobe_op(vise::NativeHandle ped, double dt) {
    if (pending_wardrobe_op_.phase == WardrobeOpPhase::Idle) {
        return;
    }
    pending_wardrobe_op_.elapsed_sec += dt;

    if (pending_wardrobe_op_.phase == WardrobeOpPhase::WaitingGiveSubmit) {
        constexpr int32_t kMaxTaskSubmitRetries = 90;
        const auto cur_ped = ped.valid() ? ped : get_player_ped();
        if (!cur_ped.valid()) {
            const std::string lbl = pending_wardrobe_op_.label;
            pending_wardrobe_op_ = {};
            notify("Failed to unlock wardrobe item: " + lbl + " (invalid_ped)");
            return;
        }
        const int32_t retries = pending_wardrobe_op_.give_task.submit_retries;
        scarlett::AsyncEntityTask give_task{};
        std::string reason;
        if (scarlett::submit_give_item_task(
                inv_, cur_ped, pending_wardrobe_op_.item_hash, 1, give_task, &reason)) {
            pending_wardrobe_op_.give_task = give_task;
            pending_wardrobe_op_.phase = WardrobeOpPhase::WaitingGiveTask;
            pending_wardrobe_op_.elapsed_sec = 0.0;
            return;
        }
        if (scarlett::is_transient_task_token_reason(reason) &&
            retries < kMaxTaskSubmitRetries &&
            pending_wardrobe_op_.elapsed_sec <= 6.0) {
            pending_wardrobe_op_.give_task.submit_retries = retries + 1;
            return;
        }
        const std::string lbl = pending_wardrobe_op_.label;
        const std::string detail = reason.empty() ? "unknown" : reason;
        pending_wardrobe_op_ = {};
        log(VISE_LOG_WARN, "Wardrobe item update failed for " + lbl + ": " + detail);
        notify("Failed to update wardrobe item: " + lbl + " (" + detail + ")");
        return;
    }

    if (pending_wardrobe_op_.phase == WardrobeOpPhase::WaitingGiveTask) {
        vise::NativeHandle dummy{};
        bool refused = false;
        const int poll = scarlett::poll_async_entity_task(pending_wardrobe_op_.give_task, dummy, refused);
        if (poll == 0) {
            return;
        }
        if (poll < 0) {
            const std::string lbl = pending_wardrobe_op_.label;
            pending_wardrobe_op_ = {};
            notify(refused ? ("Engine refused wardrobe grant: " + lbl)
                           : ("Failed to unlock wardrobe item: " + lbl));
            return;
        }
        // Item granted; wait briefly for inventory tree to reflect the new GUID, then equip.
        pending_wardrobe_op_.phase = WardrobeOpPhase::WaitingEquipAfterGive;
        pending_wardrobe_op_.wait_ticks = 0;
        pending_wardrobe_op_.elapsed_sec = 0.0;
        return;
    }

    if (pending_wardrobe_op_.phase == WardrobeOpPhase::WaitingEquipAfterGive) {
        ++pending_wardrobe_op_.wait_ticks;
        const auto cur_ped = ped.valid() ? ped : get_player_ped();
        scarlett::PlayerWardrobeState state{};
        const bool loaded = cur_ped.valid() &&
            scarlett::load_player_wardrobe(inv_, cur_ped, state, pending_wardrobe_op_.is_male ? 1 : 0);
        if (loaded && state.find_owned(pending_wardrobe_op_.item_hash) != nullptr) {
            scarlett::AsyncEntityTask unused_task{};
            const auto st = scarlett::equip_wardrobe_inventory_item(
                inv_, cur_ped, state, pending_wardrobe_op_.item_hash, true, unused_task);
            scarlett::PlayerWardrobeState refreshed{};
            if (scarlett::load_player_wardrobe(inv_, cur_ped, refreshed, state.is_male ? 1 : 0)) {
                sync_player_wardrobe_cache(refreshed);
            }
            const std::string lbl = pending_wardrobe_op_.label;
            const bool is_male = state.is_male;
            pending_wardrobe_op_ = {};
            if (st == scarlett::WardrobeEquipStatus::EquippedImmediately) {
                begin_wardrobe_perschar_rebuild(cur_ped, is_male, lbl);
                notify("Unlocked & equipped: " + lbl);
            } else {
                notify("Unlocked (equip failed): " + lbl);
            }
            return;
        }
        if (pending_wardrobe_op_.wait_ticks >= 30 || pending_wardrobe_op_.elapsed_sec > 2.5) {
            const std::string lbl = pending_wardrobe_op_.label;
            pending_wardrobe_op_ = {};
            notify("Unlocked item (select again to equip): " + lbl);
        }
        return;
    }

    if (pending_wardrobe_op_.phase == WardrobeOpPhase::WaitingPersCharDespawn) {
        ++pending_wardrobe_op_.wait_ticks;
        if (pending_wardrobe_op_.wait_ticks < 2) {
            return;
        }
        if (pending_wardrobe_op_.perschar.valid() &&
            inv_.call<bool>(natives::hash::PERSCHAR_IS_PERSISTENT_CHAR_VALID, pending_wardrobe_op_.perschar)) {
            pending_wardrobe_op_.respawned_ped = inv_.call<vise::NativeHandle>(
                natives::hash::PERSCHAR_FORCE_SPAWN, pending_wardrobe_op_.perschar);
            pending_wardrobe_op_.phase = WardrobeOpPhase::WaitingPersCharRespawn;
            pending_wardrobe_op_.wait_ticks = 0;
            pending_wardrobe_op_.elapsed_sec = 0.0;
        } else {
            pending_wardrobe_op_ = {};
        }
        return;
    }

    if (pending_wardrobe_op_.phase == WardrobeOpPhase::WaitingPersCharRespawn) {
        ++pending_wardrobe_op_.wait_ticks;
        vise::NativeHandle new_ped = pending_wardrobe_op_.respawned_ped;
        if ((!new_ped.valid() || !inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, new_ped)) &&
            pending_wardrobe_op_.perschar.valid()) {
            new_ped = inv_.call<vise::NativeHandle>(
                natives::hash::GET_PERSCHAR_PED_INDEX, pending_wardrobe_op_.perschar);
        }

        const bool exists = new_ped.valid() && inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, new_ped);
        const bool ready = exists && (inv_.call<bool>(natives::hash::IS_PED_READY_TO_RENDER, new_ped) ||
                                      pending_wardrobe_op_.elapsed_sec > 0.5);
        if (!ready) {
            if (pending_wardrobe_op_.elapsed_sec > 3.0) {
                pending_wardrobe_op_ = {};
            }
            return;
        }

        if (!handles_equal(get_player_ped(), new_ped)) {
            (void)inv_.call<bool>(
                natives::hash::CHANGE_PLAYER_TO_PED,
                static_cast<int32_t>(0),
                new_ped,
                true,
                false,
                false);
        }
        if (pending_wardrobe_op_.saved_veh.valid() &&
            pending_wardrobe_op_.saved_seat >= -1 &&
            inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, pending_wardrobe_op_.saved_veh)) {
            inv_.call<void>(natives::hash::TASK_WARP_PED_INTO_VEHICLE,
                            new_ped, pending_wardrobe_op_.saved_veh, pending_wardrobe_op_.saved_seat);
        } else if (finite_vec3(pending_wardrobe_op_.saved_pos)) {
            inv_.call<void>(natives::hash::SET_ENTITY_COORDS_HEADING_NO_OFF,
                            new_ped,
                            pending_wardrobe_op_.saved_pos,
                            pending_wardrobe_op_.saved_heading,
                            false,
                            false,
                            0.0f);
        }
        if (original_protagonist_ped_.valid() && !original_protagonist_hidden_) {
            original_protagonist_ped_ = new_ped;
        }
        scarlett::PlayerWardrobeState refreshed{};
        if (scarlett::load_player_wardrobe(inv_, new_ped, refreshed, pending_wardrobe_op_.is_male ? 1 : 0)) {
            sync_player_wardrobe_cache(refreshed);
        }
        pending_wardrobe_op_ = {};
    }
}

void Trainer::set_wardrobe_show_all_genders(bool show_all) {
    std::lock_guard<std::mutex> lk(state_mutex_);
    wardrobe_show_all_genders_ = show_all;
}

bool Trainer::wardrobe_show_all_genders() const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return wardrobe_show_all_genders_;
}

bool Trainer::wardrobe_is_male() const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    if (wardrobe_inventory_loaded_) {
        return wardrobe_is_male_;
    }
    return cached_protagonist_hash_ != scarlett::kPersCharLucia;
}

bool Trainer::copy_outfit_between_peds(vise::NativeHandle src_ped, vise::NativeHandle dst_ped) noexcept {
    if (!inv_.ready() || !src_ped.valid() || !dst_ped.valid()) {
        return false;
    }
    const uint32_t coll = inv_.call<uint32_t>(natives::hash::REQUEST_OUTFIT_COLLECTION);
    if (!natives::is_valid_outfit_collection(coll)) {
        return false;
    }
    bool copied = inv_.call<bool>(natives::hash::COPY_APPEARANCE_OF_PED_TO_COLL, src_ped, coll);
    if (!copied) {
        copied = inv_.call<bool>(natives::hash::COPY_PED_OUTFIT_TO_COLLECTION, src_ped, coll);
    }
    bool applied = false;
    if (copied) {
        applied = inv_.call<bool>(
            natives::hash::FORCE_APPLY_OUTFIT_AND_OV_FROM_COLL,
            coll, uint64_t{0}, dst_ped, uint64_t{0}, uint64_t{0}, uint32_t{0});
        if (!applied) {
            applied = inv_.call<bool>(
                natives::hash::FORCE_APPLY_OUTFIT_FROM_COLL,
                coll, uint64_t{0}, dst_ped, uint32_t{0});
        }
    }
    inv_.call<void>(natives::hash::RELEASE_OUTFIT_COLLECTION, coll);
    return applied;
}

void Trainer::copy_outfit_from_nearest_npc() {
    enqueue([this]() {
        const auto ped = get_player_ped();
        if (!ped.valid()) {
            notify("Local player not ready");
            return;
        }
        const auto pos = inv_.call<vise::Vec3>(natives::hash::GET_ENTITY_COORDS, ped, true);
        auto nearby = scarlett::find_nearby_peds(inv_, ped, pos, 120.0f, 16u);
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            nearby_npcs_cache_ = nearby;
        }
        if (nearby.empty()) {
            notify("No nearby NPC found within 120m");
            return;
        }
        const bool ok = copy_outfit_between_peds(nearby.front().handle, ped);
        notify(ok ? ("Copied outfit from " + nearby.front().label)
                  : "Failed to copy outfit from nearest NPC");
    });
}

void Trainer::copy_outfit_from_nearby_npc(std::size_t idx) {
    enqueue([this, idx]() {
        const auto ped = get_player_ped();
        if (!ped.valid()) {
            notify("Local player not ready");
            return;
        }
        NearbyPedEntry target{};
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            if (idx >= nearby_npcs_cache_.size()) {
                notify("Nearby NPC index out of range — refresh first");
                return;
            }
            target = nearby_npcs_cache_[idx];
        }
        if (!target.handle.valid() || !inv_.call<bool>(natives::hash::DOES_ENTITY_EXIST, target.handle)) {
            notify("Target NPC no longer exists");
            return;
        }
        const bool ok = copy_outfit_between_peds(target.handle, ped);
        notify(ok ? ("Copied outfit from " + target.label) : "Failed to copy NPC outfit");
    });
}

void Trainer::apply_outfit_preset(uint32_t preset_hash, const std::string& label) {
    const std::string resolved = label.empty() ? format_hash32(preset_hash) : label;
    enqueue([this, preset_hash, resolved]() {
        const auto ped = get_player_ped();
        if (!ped.valid()) {
            notify("Local player not ready");
            return;
        }
        const bool ok = inv_.call<bool>(natives::hash::SET_PRESET_OUTFIT_FOR_PED, ped, preset_hash);
        if (ok) {
            std::lock_guard<std::mutex> lk(state_mutex_);
            wardrobe_state_.equipped_outfit_hash = preset_hash;
        }
        notify(ok ? ("Applied preset outfit: " + resolved)
                  : ("Preset outfit not accepted: " + resolved));
    });
}

void Trainer::equip_wardrobe_item(uint32_t item_hash, const std::string& label, uint32_t variant_hash) {
    if (item_hash == 0u) {
        notify("Invalid wardrobe item hash");
        return;
    }
    if (variant_hash == 0u && scarlett::game_image_base() != 0u) {
        equip_catalog_wardrobe_item(item_hash, label, true);
        return;
    }
    const std::string resolved = label.empty() ? format_hash32(item_hash) : label;
    enqueue([this, item_hash, resolved, variant_hash]() {
        const auto ped = get_player_ped();
        if (!ped.valid()) {
            notify("Local player not ready");
            return;
        }
        const uint32_t coll = inv_.call<uint32_t>(natives::hash::REQUEST_OUTFIT_COLLECTION);
        if (!natives::is_valid_outfit_collection(coll)) {
            notify("Failed to allocate outfit collection");
            return;
        }
        (void)inv_.call<bool>(natives::hash::COPY_PED_OUTFIT_TO_COLLECTION, ped, coll);
        const uint64_t pair = natives::pack_outfit_item_pair(item_hash, variant_hash);
        const bool inserted = inv_.call<bool>(natives::hash::INSERT_OUTFIT_COLLECTION_ITEM, coll, pair);
        bool applied = false;
        if (inserted) {
            applied = inv_.call<bool>(
                natives::hash::FORCE_APPLY_OUTFIT_AND_OV_FROM_COLL,
                coll, uint64_t{0}, ped, uint64_t{0}, uint64_t{0}, uint32_t{0});
            if (!applied) {
                applied = inv_.call<bool>(
                    natives::hash::FORCE_APPLY_OUTFIT_FROM_COLL,
                    coll, uint64_t{0}, ped, uint32_t{0});
            }
        }
        inv_.call<void>(natives::hash::RELEASE_OUTFIT_COLLECTION, coll);
        notify(applied ? ("Equipped " + resolved) : ("Item incompatible with ped: " + resolved));
    });
}

void Trainer::remove_wardrobe_item(uint32_t item_hash, const std::string& label) {
    if (item_hash == 0u) {
        notify("Invalid wardrobe item hash");
        return;
    }
    const std::string resolved = label.empty() ? format_hash32(item_hash) : label;
    enqueue([this, item_hash, resolved]() {
        const auto ped = get_player_ped();
        if (!ped.valid()) {
            notify("Local player not ready");
            return;
        }
        inv_.call<void>(natives::hash::REMOVE_OUTFIT_KIT_FROM_PED, ped, item_hash);
        const uint32_t coll = inv_.call<uint32_t>(natives::hash::REQUEST_OUTFIT_COLLECTION);
        if (natives::is_valid_outfit_collection(coll)) {
            if (inv_.call<bool>(natives::hash::COPY_PED_OUTFIT_TO_COLLECTION, ped, coll) &&
                inv_.call<bool>(natives::hash::REMOVE_OUTFIT_COLLECTION_ITEM, coll, item_hash)) {
                (void)inv_.call<bool>(
                    natives::hash::FORCE_APPLY_OUTFIT_AND_OV_FROM_COLL,
                    coll, uint64_t{0}, ped, uint64_t{0}, uint64_t{0}, uint32_t{0});
            }
            inv_.call<void>(natives::hash::RELEASE_OUTFIT_COLLECTION, coll);
        }
        notify("Removed " + resolved);
    });
}

void Trainer::remove_wardrobe_tag(uint32_t tag_hash, const std::string& label) {
    if (tag_hash == 0u) {
        notify("Invalid wardrobe tag hash");
        return;
    }
    const std::string resolved = label.empty() ? format_hash32(tag_hash) : label;
    enqueue([this, tag_hash, resolved]() {
        const auto ped = get_player_ped();
        if (!ped.valid()) {
            notify("Local player not ready");
            return;
        }

        const uint32_t protag = scarlett::resolve_ped_perschar_hash(inv_, ped);
        if (protag != live_dressed_protag_) {
            live_dressed_items_.clear();
            live_dressed_protag_ = protag;
        } else if (!live_dressed_items_.empty()) {
            live_dressed_items_.erase(
                std::remove_if(live_dressed_items_.begin(), live_dressed_items_.end(),
                               [tag_hash](uint32_t h) {
                                   const auto* ci = wardrobe_catalog::find_wardrobe_item(h);
                                   return ci != nullptr &&
                                          wardrobe_logic::wardrobe_category_should_strip(tag_hash, ci->category_idx);
                               }),
                live_dressed_items_.end());
        }
        size_t unequipped = 0u;
        if (protag != 0u) {
            scarlett::PlayerWardrobeState state{};
            if (scarlett::load_player_wardrobe(inv_, ped, state, -1)) {
                bool cleared_preset = false;
                (void)scarlett::strip_wardrobe_inventory_slot(
                    inv_, ped, state, tag_hash, &unequipped, &cleared_preset, false);
                scarlett::PlayerWardrobeState refreshed{};
                if (scarlett::load_player_wardrobe(inv_, ped, refreshed, state.is_male ? 1 : 0)) {
                    sync_player_wardrobe_cache(refreshed);
                }
            }
        }

        {
            char begin_buf[128]{};
            std::snprintf(
                begin_buf, sizeof(begin_buf),
                "[wardrobe] strip begin: tag=0x%08X protag=0x%08X unequipped=%zu",
                tag_hash, protag, unequipped);
            log(VISE_LOG_INFO, begin_buf);
        }

        const scarlett::OutfitSlotStripResult stripped =
            scarlett::strip_ped_outfit_slot(inv_, ped, tag_hash);
        if (!stripped.collection_ready) {
            log(VISE_LOG_ERROR, "[wardrobe] outfit collection was not allocated");
        }
        char slot_buf[160]{};
        if (stripped.removed == 0u && stripped.distinct_slot_count > 0u) {
            size_t used = 0u;
            for (uint32_t i = 0u; i < stripped.distinct_slot_count && used + 12u < sizeof(slot_buf); ++i) {
                const int wrote = std::snprintf(
                    slot_buf + used, sizeof(slot_buf) - used,
                    "%s%08X", (i == 0u) ? "" : ",", stripped.distinct_slots[i]);
                if (wrote < 0) {
                    break;
                }
                used += static_cast<size_t>(wrote);
            }
        } else {
            slot_buf[0] = '-';
            slot_buf[1] = '\0';
        }
        char diag[320]{};
        std::snprintf(
            diag, sizeof(diag),
            "[wardrobe] ped_is_protag=%d inspected=%u removed=%u unequipped=%zu slots=%s knocked=%d applied=%d req=%d",
            stripped.ped_is_protag ? 1 : 0,
            stripped.inspected,
            stripped.removed,
            unequipped,
            slot_buf,
            stripped.knocked_props ? 1 : 0,
            stripped.applied ? 1 : 0,
            stripped.request_pending ? 1 : 0);
        if (stripped.request_pending) {
            release_pending_outfit_strip();
            pending_outfit_strip_.phase = OutfitStripPhase::WaitingRequest;
            pending_outfit_strip_.collection = stripped.collection;
            pending_outfit_strip_.ped = ped;
            pending_outfit_strip_.request_lo = stripped.request_lo;
            pending_outfit_strip_.request_hi = stripped.request_hi;
            pending_outfit_strip_.elapsed_sec = 0.0;
        }
        log(VISE_LOG_INFO, diag);

        const size_t n = unequipped + static_cast<size_t>(stripped.removed);
        if (stripped.removed > 0u && !stripped.request_pending && unequipped == 0u && !stripped.knocked_props) {
            notify("Outfit request not armed for " + resolved);
        } else if (n > 0u) {
            notify("Stripped " + resolved + " (" + std::to_string(n) + (n == 1u ? " item)" : " items)"));
        } else if (stripped.knocked_props) {
            notify("Stripped " + resolved);
        } else if (!stripped.collection_ready) {
            notify("Failed to allocate outfit collection");
        } else {
            notify("Nothing worn in slot: " + resolved);
        }
    });
}

void Trainer::reset_default_protagonist_outfit() {
    enqueue([this]() {
        const auto ped = get_player_ped();
        if (!ped.valid()) {
            notify("Local player not ready");
            return;
        }
        uint32_t perschar = scarlett::resolve_ped_perschar_hash(inv_, ped);
        if (perschar != scarlett::kPersCharJason && perschar != scarlett::kPersCharLucia) {
            perschar = scarlett::kPersCharJason;
        }
        live_dressed_items_.clear();
        live_dressed_protag_ = perschar;
        if (scarlett::game_image_base() != 0u) {
            std::string dress_reason;
            const bool ok = scarlett::dress_ped_live_items(inv_, ped, nullptr, 0u, &dress_reason);
            notify(ok ? "Restored default protagonist outfit"
                      : ("Failed to restore default outfit" + (dress_reason.empty() ? "" : (" (" + dress_reason + ")"))));
            return;
        }
        uint32_t out_ctx = 0u;
        const uint32_t coll = natives::get_default_outfit_collection_for_perschar(inv_, perschar, 0u, &out_ctx);
        if (!natives::is_valid_outfit_collection(coll)) {
            notify("Default protagonist outfit unavailable");
            return;
        }
        const bool ok = inv_.call<bool>(
            natives::hash::FORCE_APPLY_OUTFIT_AND_OV_FROM_COLL,
            coll, uint64_t{0}, ped, uint64_t{0}, uint64_t{0}, uint32_t{0});
        inv_.call<void>(natives::hash::RELEASE_OUTFIT_COLLECTION, coll);
        notify(ok ? "Restored default protagonist outfit" : "Failed to restore default outfit");
    });
}

void Trainer::save_outfit_snapshot() {
    enqueue([this]() {
        const auto ped = get_player_ped();
        if (!ped.valid()) {
            notify("Local player not ready");
            return;
        }
        const uint32_t coll = inv_.call<uint32_t>(natives::hash::REQUEST_OUTFIT_COLLECTION);
        if (!natives::is_valid_outfit_collection(coll)) {
            notify("Failed to allocate outfit snapshot");
            return;
        }
        bool copied = inv_.call<bool>(natives::hash::COPY_APPEARANCE_OF_PED_TO_COLL, ped, coll);
        if (!copied) {
            copied = inv_.call<bool>(natives::hash::COPY_PED_OUTFIT_TO_COLLECTION, ped, coll);
        }
        if (!copied) {
            inv_.call<void>(natives::hash::RELEASE_OUTFIT_COLLECTION, coll);
            notify("Failed to capture current outfit");
            return;
        }
        if (natives::is_valid_outfit_collection(saved_outfit_collection_)) {
            inv_.call<void>(natives::hash::RELEASE_OUTFIT_COLLECTION, saved_outfit_collection_);
        }
        saved_outfit_collection_ = coll;
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            wardrobe_state_.has_saved_snapshot = true;
        }
        notify("Saved current outfit snapshot");
    });
}

void Trainer::apply_saved_outfit_snapshot() {
    enqueue([this]() {
        const auto ped = get_player_ped();
        if (!ped.valid()) {
            notify("Local player not ready");
            return;
        }
        if (!natives::is_valid_outfit_collection(saved_outfit_collection_)) {
            notify("No saved outfit snapshot yet");
            return;
        }
        bool ok = inv_.call<bool>(
            natives::hash::FORCE_APPLY_OUTFIT_AND_OV_FROM_COLL,
            saved_outfit_collection_, uint64_t{0}, ped, uint64_t{0}, uint64_t{0}, uint32_t{0});
        if (!ok) {
            ok = inv_.call<bool>(
                natives::hash::FORCE_APPLY_OUTFIT_FROM_COLL,
                saved_outfit_collection_, uint64_t{0}, ped, uint32_t{0});
        }
        notify(ok ? "Restored saved outfit snapshot" : "Failed to apply saved outfit snapshot");
    });
}

void Trainer::refresh_live_wardrobe_catalog() {
    enqueue([this]() {
        const auto ped = get_player_ped();
        uint32_t body_type = 0u;
        if (ped.valid()) {
            (void)scarlett::read_ped_body_type(ped, body_type);
        }
        auto presets = scarlett::enumerate_loaded_outfit_presets(256u);
        auto items = scarlett::enumerate_loaded_outfit_items(body_type, true, 512u);
        const std::size_t np = presets.size();
        const std::size_t ni = items.size();
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            live_outfit_presets_cache_ = std::move(presets);
            live_wardrobe_items_cache_ = std::move(items);
        }
        notify("Loaded " + std::to_string(np) + " preset(s) & " + std::to_string(ni) + " wardrobe item(s)");
    });
}

void Trainer::set_outfit_dirt_level(float level) {
    const float clamped = sanitize_unit_float(level, 0.0f);
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        wardrobe_state_.outfit_dirt = clamped;
    }
    enqueue([this, clamped]() {
        const auto ped = get_player_ped();
        if (!ped.valid()) return;
        char buf[96]{};
        std::snprintf(buf, sizeof(buf), "[vise-menu] outfit dirt level -> %.2f", static_cast<double>(clamped));
        log(VISE_LOG_INFO, buf);
        if (clamped <= 0.001f) {
            inv_.call<void>(natives::hash::CLEAR_PED_ENV_DIRT, ped);
        }
        inv_.call<void>(natives::hash::SET_OUTFIT_DIRT_LEVEL, ped, clamped);
    });
}

void Trainer::set_outfit_wetness_level(float level) {
    const float clamped = sanitize_unit_float(level, 0.0f);
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        wardrobe_state_.outfit_wetness = clamped;
    }
    enqueue([this, clamped]() {
        const auto ped = get_player_ped();
        if (!ped.valid()) return;
        char buf[96]{};
        std::snprintf(buf, sizeof(buf), "[vise-menu] outfit wetness level -> %.2f", static_cast<double>(clamped));
        log(VISE_LOG_INFO, buf);
        if (clamped <= 0.001f) {
            inv_.call<void>(natives::hash::CLEAR_PED_WETNESS, ped);
        } else {
            inv_.call<void>(natives::hash::SET_OUTFIT_WETNESS_LEVEL, ped, clamped);
            inv_.call<void>(natives::hash::SET_PED_WETNESS_AMOUNT, ped, clamped);
        }
    });
}

void Trainer::set_hair_wetness_level(float level) {
    const float clamped = sanitize_unit_float(level, 0.0f);
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        wardrobe_state_.hair_wetness = clamped;
    }
    enqueue([this, clamped]() {
        const auto ped = get_player_ped();
        if (!ped.valid()) return;
        char buf[96]{};
        std::snprintf(buf, sizeof(buf), "[vise-menu] hair wetness level -> %.2f", static_cast<double>(clamped));
        log(VISE_LOG_INFO, buf);
        inv_.call<void>(natives::hash::SET_PED_HAIR_WETNESS, ped, clamped);
    });
}

void Trainer::set_ped_sweat_level(float level) {
    const float clamped = sanitize_unit_float(level, 0.0f);
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        wardrobe_state_.ped_sweat = clamped;
    }
    enqueue([this, clamped]() {
        const auto ped = get_player_ped();
        if (!ped.valid()) return;
        char buf[96]{};
        std::snprintf(buf, sizeof(buf), "[vise-menu] ped sweat level -> %.2f", static_cast<double>(clamped));
        log(VISE_LOG_INFO, buf);
        if (clamped <= 0.001f) {
            inv_.call<void>(natives::hash::CLEAR_PED_SWEAT, ped);
        } else {
            inv_.call<void>(natives::hash::SET_PED_SWEAT, ped, clamped * 100.0f);
        }
    });
}

void Trainer::clean_character_all() {
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        wardrobe_state_.outfit_dirt = 0.0f;
        wardrobe_state_.outfit_wetness = 0.0f;
        wardrobe_state_.hair_wetness = 0.0f;
        wardrobe_state_.ped_sweat = 0.0f;
    }
    enqueue([this]() {
        const auto ped = get_player_ped();
        if (!ped.valid()) return;
        inv_.call<void>(natives::hash::CLEAR_PED_BLOOD_DAMAGE, ped);
        inv_.call<void>(natives::hash::CLEAR_PED_ENV_DIRT, ped);
        inv_.call<void>(natives::hash::SET_OUTFIT_DIRT_LEVEL, ped, 0.0f);
        inv_.call<void>(natives::hash::CLEAR_PED_WETNESS, ped);
        inv_.call<void>(natives::hash::SET_OUTFIT_WETNESS_LEVEL, ped, 0.0f);
        inv_.call<void>(natives::hash::SET_PED_HAIR_WETNESS, ped, 0.0f);
        inv_.call<void>(natives::hash::CLEAR_PED_SWEAT, ped);
        notify("Character spotless (blood, dirt, wetness & sweat cleared)");
    });
}

void Trainer::knock_off_ped_props(bool hat, bool glasses, bool helmet) {
    enqueue([this, hat, glasses, helmet]() {
        const auto ped = get_player_ped();
        if (!ped.valid()) return;
        // Binary-verified 6-cell PED::KNOCK_OFF_PED_PROP (+0x10 UNREAD pad = 0).
        natives::knock_off_ped_prop_safe(inv_, ped, hat, glasses, helmet);
        notify("Knocked off ped props");
    });
}

void Trainer::reset_ped_props_visibility() {
    enqueue([this]() {
        const auto ped = get_player_ped();
        if (!ped.valid()) return;
        inv_.call<void>(natives::hash::RESET_ALL_PED_PROPS_VISIBILITY, ped);
        notify("Reset ped props visibility");
    });
}

void Trainer::set_facial_mood(int idx) {
    const int clamped = std::clamp(idx, 0, static_cast<int>(kFacialMoodPresets.size()) - 1);
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        wardrobe_state_.facial_mood_index = clamped;
    }
    enqueue([this, clamped]() {
        const auto ped = get_player_ped();
        if (!ped.valid()) return;
        const auto& preset = kFacialMoodPresets[static_cast<std::size_t>(clamped)];
        if (preset.mood_hash == 0u) {
            inv_.call<void>(natives::hash::CLEAR_PLAYER_FACIAL_MOOD, ped);
            facial_mood_applied_ = false;
            notify("Facial mood cleared");
        } else {
            // Binary-verified 4-cell PED::_SET_PLAYER_FACIAL_MOOD (priority 0..6, scrThread TLS).
            inv_.call<void>(natives::hash::SET_PLAYER_FACIAL_MOOD,
                            ped, preset.mood_hash, static_cast<uint32_t>(4u));
            facial_mood_applied_ = true;
            notify(std::string("Facial mood: ") + preset.display_name);
        }
    });
}

std::vector<LiveOutfitPresetEntry> Trainer::live_outfit_presets_snapshot() const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return live_outfit_presets_cache_;
}

std::vector<LiveWardrobeItemEntry> Trainer::live_wardrobe_items_snapshot() const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return live_wardrobe_items_cache_;
}

WardrobeGroomingState Trainer::wardrobe_state_snapshot() const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return wardrobe_state_;
}

// ---------------------------------------------------------------------------
// Object Spawner, Manual Ped Model Changer & Character Customizer UI Pages
// ---------------------------------------------------------------------------

MenuPage Trainer::build_object_spawner_page() {
    const ObjectSpawnOptions opts = object_spawn_options();
    const auto spawned = spawned_objects_snapshot();
    const std::size_t live_obj_count = live_object_models_count();

    MenuPage p{};
    p.id = "obj_spawner";
    p.subtitle = "OBJECT SPAWNER";

    p.rows.push_back(make_section("WORLD PROPS (HUMAN-SCALE)"));

    {
        MenuRow live_row = make_submenu(
            "Nearby / Live World Props (Human-Scale)",
            "Human-scale chairs, crates, tables, barrels, barriers, cones, lamps & benches (zero giant >14m shells) - press Enter to load & spawn.",
            "obj_live");
        live_row.right_text = (live_obj_count == 0u) ? "SCAN" : std::to_string(live_obj_count);
        live_row.on_activate = [this]() {
            ensure_live_object_models_loaded();
        };
        p.rows.push_back(std::move(live_row));
    }

    p.rows.push_back(make_action(
        "Refresh Human-Scale World Props",
        "Rescans live g_ObjectPool + CModelInfo for nearby human-scale props with exact [WxDxHm] dimensions.",
        [this]() {
            refresh_live_object_models();
        },
        "REFRESH"));

    p.rows.push_back(make_section("MANAGE SPAWNED"));

    {
        MenuRow manage_row = make_submenu(
            "Manage Spawned Objects (" + std::to_string(spawned.size()) + ")",
            "Object Inspector: Bring, Teleport To, Place on Ground, Freeze, Collision, Visible, Nudge X/Y/Z, Rotate, Attach/Detach, Delete.",
            "obj_manage");
        p.rows.push_back(std::move(manage_row));
    }

    p.rows.push_back(make_action(
        "Delete All Spawned Objects",
        "Deletes every tracked spawned object safely via 16-byte aligned OBJECT::DELETE_OBJECT.",
        [this]() {
            object_delete_all();
        },
        std::to_string(spawned.size())));

    p.rows.push_back(make_section("SPAWN OPTIONS"));

    p.rows.push_back(make_toggle(
        "Place On Ground",
        "Snaps newly spawned props cleanly onto the ground via PLACE_OBJECT_ON_GROUND_PROPERLY.",
        opts.place_on_ground,
        [this](bool v) {
            ObjectSpawnOptions next = object_spawn_options();
            next.place_on_ground = v;
            set_object_spawn_options(next);
            notify(v ? "Object Spawn: Place On Ground ON" : "Object Spawn: Place On Ground OFF");
        }));

    p.rows.push_back(make_toggle(
        "Spawn Frozen",
        "Freezes newly spawned props in place (FREEZE_ENTITY_POSITION) for precise placement.",
        opts.spawn_frozen,
        [this](bool v) {
            ObjectSpawnOptions next = object_spawn_options();
            next.spawn_frozen = v;
            set_object_spawn_options(next);
            notify(v ? "Object Spawn: Spawn Frozen ON" : "Object Spawn: Spawn Frozen OFF");
        }));

    p.rows.push_back(make_toggle(
        "Dynamic Physics",
        "Spawns objects with dynamic physics enabled instead of static props.",
        opts.dynamic,
        [this](bool v) {
            ObjectSpawnOptions next = object_spawn_options();
            next.dynamic = v;
            set_object_spawn_options(next);
            notify(v ? "Object Spawn: Dynamic Physics ON" : "Object Spawn: Dynamic Physics OFF");
        }));

    p.rows.push_back(make_section("CUSTOM PROP"));

    p.rows.push_back(make_text_input(
        "Custom Prop (Name / 0xHash)",
        "Enter any prop archetype name (MM3-64) or 64-bit 0xHash, then press Enter to spawn in front of you.",
        "PROP",
        [this](const std::string& raw) {
            spawn_object_by_name(raw);
        }));

    return p;
}

MenuPage Trainer::build_object_verified_page() {
    MenuPage p{};
    p.id = "obj_verified";
    p.subtitle = "VERIFIED PROPS CATALOG (" + std::to_string(kVerifiedPropCatalog.size()) + ")";
    p.searchable = true;

    p.rows.push_back(make_search_trigger(
        "Filter Verified Props (/ or Ctrl+F)",
        "Type to filter verified GTA VI 1.0.2.1 props by name, category, or hash."));

    for (const auto& entry : kVerifiedPropCatalog) {
        const uint64_t hash = entry.hash64;
        const std::string display = entry.display_name;
        const std::string desc = std::string(entry.description) + " [" + format_hash64(hash) + "]";
        p.rows.push_back(make_action(
            display,
            desc,
            [this, hash, display]() {
                const ObjectSpawnOptions o = object_spawn_options();
                spawn_object_by_hash(hash, display, o.place_on_ground, o.dynamic, o.spawn_frozen);
            },
            entry.category));
    }

    return p;
}

MenuPage Trainer::build_object_live_page() {
    const auto live_objs = live_object_models_snapshot();

    MenuPage p{};
    p.id = "obj_live";
    p.subtitle = "HUMAN-SCALE WORLD PROPS (" + std::to_string(live_objs.size()) + ")";
    p.searchable = true;
    p.rows.reserve(live_objs.size() + 4u);

    p.rows.push_back(make_action(
        "Refresh Human-Scale World Props",
        "Scans live g_ObjectPool & CModelInfo for human-scale props (rejecting >14m building shells).",
        [this]() {
            refresh_live_object_models();
        },
        "REFRESH"));

    p.rows.push_back(make_search_trigger(
        "Filter World Props (/ or Ctrl+F)",
        "Type dimensions, name, or 0xHash fragment to filter human-scale world props."));

    if (live_objs.empty()) {
        p.rows.push_back(make_action(
            "No live human-scale props scanned yet (Select Refresh)",
            "Press Enter to scan nearby world props from live game RAM.",
            [this]() {
                refresh_live_object_models();
            }));
    } else {
        for (const auto& entry : live_objs) {
            const uint64_t hash = entry.hash64;
            const std::string lbl = entry.label;
            const bool is_world = (lbl.rfind("World Prop", 0) == 0);
            p.rows.push_back(make_action(
                lbl,
                "Enter: Spawn right in front of you [" + format_hash64(hash) + "].",
                [this, hash, lbl]() {
                    const ObjectSpawnOptions o = object_spawn_options();
                    spawn_object_by_hash(hash, lbl, o.place_on_ground, o.dynamic, o.spawn_frozen);
                },
                entry.is_known ? "KNOWN" : (is_world ? "WORLD" : "PROP")));
        }
    }

    return p;
}

MenuPage Trainer::build_object_manage_page() {
    const auto spawned = spawned_objects_snapshot();

    MenuPage p{};
    p.id = "obj_manage";
    p.subtitle = "SPAWNED OBJECTS (" + std::to_string(spawned.size()) + ")";
    p.searchable = true;

    if (spawned.empty()) {
        p.rows.push_back(make_action(
            "No spawned objects tracked",
            "Spawn a prop from Object Spawner first, then manage it here.",
            []() {}));
        return p;
    }

    for (std::size_t i = 0u; i < spawned.size(); ++i) {
        const auto& obj = spawned[i];
        std::string status;
        if (obj.attached_to_player) status += "ATT ";
        if (obj.frozen) status += "FRZ ";
        if (!obj.visible) status += "HID ";
        if (!obj.collision_enabled) status += "NOCOL ";
        if (!status.empty() && status.back() == ' ') {
            status.pop_back();
        }
        MenuRow row = make_submenu(
            "#" + std::to_string(i + 1u) + " " + obj.label,
            "Open Object Inspector for " + obj.label + " (" + format_hash64(obj.model_hash64) + ").",
            "obj_inspect_" + std::to_string(i));
        row.right_text = status;
        p.rows.push_back(std::move(row));
    }

    p.rows.push_back(make_section("BULK CLEANUP"));
    p.rows.push_back(make_action(
        "Delete All Spawned Objects",
        "Removes all " + std::to_string(spawned.size()) + " tracked spawned objects.",
        [this]() {
            object_delete_all();
        },
        "CLEAR"));

    return p;
}

MenuPage Trainer::build_object_inspector_page(std::size_t idx) {
    const auto spawned = spawned_objects_snapshot();

    MenuPage p{};
    p.id = "obj_inspect_" + std::to_string(idx);
    p.subtitle = "OBJECT INSPECTOR";

    if (idx >= spawned.size()) {
        p.rows.push_back(make_action(
            "Object no longer exists (Press Back)",
            "This spawned object was deleted or despawned.",
            []() {}));
        return p;
    }

    const SpawnedObjectEntry& obj = spawned[idx];
    p.subtitle = "INSPECT #" + std::to_string(idx + 1u) + " " + obj.label;

    p.rows.push_back(make_section("POSITION & TELEPORT"));
    p.rows.push_back(make_action(
        "Bring To Me",
        "Moves this object directly in front of the player.",
        [this, idx]() { object_bring_to_player(idx); },
        "BRING"));
    p.rows.push_back(make_action(
        "Teleport To Object",
        "Teleports the player right beside this spawned object.",
        [this, idx]() { object_teleport_to(idx); },
        "WARP"));
    p.rows.push_back(make_action(
        "Place On Ground",
        "Snaps this object onto the ground below it via PLACE_OBJECT_ON_GROUND_PROPERLY.",
        [this, idx]() { object_place_on_ground(idx); },
        "SNAP"));

    p.rows.push_back(make_section("PROPERTIES"));
    p.rows.push_back(make_toggle(
        "Freeze Position",
        "Toggles FREEZE_ENTITY_POSITION on this spawned object.",
        obj.frozen,
        [this, idx](bool) { object_toggle_freeze(idx); }));
    p.rows.push_back(make_toggle(
        "Collision",
        "Toggles SET_ENTITY_COLLISION on this spawned object.",
        obj.collision_enabled,
        [this, idx](bool) { object_toggle_collision(idx); }));
    p.rows.push_back(make_toggle(
        "Visible",
        "Toggles visibility (SET_ENTITY_VISIBLE) on this spawned object.",
        obj.visible,
        [this, idx](bool) { object_toggle_visible(idx); }));
    p.rows.push_back(make_toggle(
        "Attach To Player",
        "Attaches or detaches this object to/from the player ped (radian ATTACH_ENTITY_TO_ENTITY).",
        obj.attached_to_player,
        [this, idx](bool v) {
            if (v) {
                object_attach_to_player(idx);
            } else {
                object_detach(idx);
            }
        }));

    p.rows.push_back(make_section("NUDGE (+/-0.5M)"));
    p.rows.push_back(make_action("Nudge X (+0.5m)", "Moves object +0.5m along world X.", [this, idx]() { object_nudge(idx, 0.5f, 0.0f, 0.0f); }, "+0.5 X"));
    p.rows.push_back(make_action("Nudge X (-0.5m)", "Moves object -0.5m along world X.", [this, idx]() { object_nudge(idx, -0.5f, 0.0f, 0.0f); }, "-0.5 X"));
    p.rows.push_back(make_action("Nudge Y (+0.5m)", "Moves object +0.5m along world Y.", [this, idx]() { object_nudge(idx, 0.0f, 0.5f, 0.0f); }, "+0.5 Y"));
    p.rows.push_back(make_action("Nudge Y (-0.5m)", "Moves object -0.5m along world Y.", [this, idx]() { object_nudge(idx, 0.0f, -0.5f, 0.0f); }, "-0.5 Y"));
    p.rows.push_back(make_action("Nudge Z (+0.5m)", "Raises object +0.5m along world Z.", [this, idx]() { object_nudge(idx, 0.0f, 0.0f, 0.5f); }, "+0.5 Z"));
    p.rows.push_back(make_action("Nudge Z (-0.5m)", "Lowers object -0.5m along world Z.", [this, idx]() { object_nudge(idx, 0.0f, 0.0f, -0.5f); }, "-0.5 Z"));

    p.rows.push_back(make_section("ROTATE (+/-15 DEG)"));
    p.rows.push_back(make_action("Rotate Yaw (+15 deg)", "Rotates object +15 degrees around Z (yaw).", [this, idx]() { object_rotate(idx, 0.0f, 0.0f, 15.0f); }, "+15Y"));
    p.rows.push_back(make_action("Rotate Yaw (-15 deg)", "Rotates object -15 degrees around Z (yaw).", [this, idx]() { object_rotate(idx, 0.0f, 0.0f, -15.0f); }, "-15Y"));
    p.rows.push_back(make_action("Rotate Pitch (+15 deg)", "Tilts object +15 degrees in pitch.", [this, idx]() { object_rotate(idx, 15.0f, 0.0f, 0.0f); }, "+15P"));
    p.rows.push_back(make_action("Rotate Pitch (-15 deg)", "Tilts object -15 degrees in pitch.", [this, idx]() { object_rotate(idx, -15.0f, 0.0f, 0.0f); }, "-15P"));

    p.rows.push_back(make_section("REMOVE"));
    p.rows.push_back(make_action(
        "Delete Object",
        "Deletes this spawned object safely and removes it from tracking.",
        [this, idx]() { object_delete(idx); },
        "DELETE"));

    return p;
}

MenuPage Trainer::build_wardrobe_models_hub_page() {
    MenuPage p{};
    p.id = "wardrobe_models";
    p.subtitle = "WARDROBE & MODEL CHANGER";

    p.rows.push_back(make_section("CUSTOMIZATION SUBMENUS"));
    {
        MenuRow mc_row = make_submenu(
            "Model Changer (NPCs & Peds)",
            "2,319 categorized named peds (including Animals, Police, Gangs, Story), Become Nearest NPC, and safe Jason/Lucia restore.",
            "model_changer");
        mc_row.right_text = std::to_string(ped_catalog::kPedCatalog.size()) + " peds";
        p.rows.push_back(std::move(mc_row));
    }
    {
        MenuRow wc_row = make_submenu(
            "Character Customizer & Wardrobe",
            "6,311 named clothing, hair & body items across 43 categories, NPC outfit copy, snapshots, moods, and grooming.",
            "wardrobe_customizer");
        wc_row.right_text = std::to_string(wardrobe_catalog::kWardrobeItems.size()) + " items";
        wc_row.on_activate = [this]() {
            refresh_player_wardrobe(true);
        };
        p.rows.push_back(std::move(wc_row));
    }

    p.rows.push_back(make_section("QUICK ACTIONS"));
    p.rows.push_back(make_action(
        "Become Nearest NPC (1-Click)",
        "Crash-free morph into the nearest world NPC's model and copies their outfit.",
        [this]() { become_nearest_npc(true); },
        "MORPH"));
    p.rows.push_back(make_action(
        "Copy Outfit from Nearest NPC",
        "Copies the nearest NPC's outfit onto your current ped without changing models.",
        [this]() { copy_outfit_from_nearest_npc(); },
        "COPY"));
    p.rows.push_back(make_action(
        "Clean All (Blood/Dirt/Wet/Sweat)",
        "Clears blood damage, outfit dirt, body/hair wetness, and sweat in one click.",
        [this]() { clean_character_all(); },
        "CLEAN"));
    p.rows.push_back(make_action(
        "Restore Jason",
        "1-click safe recovery back to Jason protagonist ped.",
        [this]() { restore_protagonist(false); },
        "JASON"));
    p.rows.push_back(make_action(
        "Restore Lucia",
        "1-click safe recovery back to Lucia protagonist ped.",
        [this]() { restore_protagonist(true); },
        "LUCIA"));

    return p;
}

MenuPage Trainer::build_model_changer_page() {
    const auto nearby = nearby_npcs_snapshot();
    const auto live_peds = live_ped_models_snapshot();
    const bool show_all = ped_show_all_models();

    MenuPage p{};
    p.id = "model_changer";
    p.subtitle = "MODEL CHANGER (" + std::to_string(ped_catalog::kPedCatalog.size()) + " PEDS)";

    p.rows.push_back(make_section("BECOME LIVE NPCS"));
    p.rows.push_back(make_action(
        "Become Nearest NPC (1-Click)",
        "Crash-free morph into the closest world NPC via TLS task spawner + _CHANGE_PLAYER_TO_PED.",
        [this]() { become_nearest_npc(true); },
        "MORPH"));

    {
        MenuRow quick_row = make_submenu(
            "Quick Picks (Popular & Animals)",
            "1-click favorites: Bullfrog, Toad, Alligator, Sharks, Orca, Dolphin, Vice City Police, SWAT, Firefighter & EMT.",
            "model_quick_picks");
        quick_row.right_text = std::to_string(kPedQuickPicks.size());
        p.rows.push_back(std::move(quick_row));
    }

    {
        MenuRow nearby_row = make_submenu(
            "Nearby NPCs (Refresh)",
            "Scan nearby live NPCs in g_RawPedPool with distance & model hash - Become NPC or Copy Outfit.",
            "model_nearby");
        if (!nearby.empty()) {
            nearby_row.right_text = std::to_string(nearby.size());
        }
        nearby_row.on_activate = [this]() {
            refresh_nearby_npcs();
        };
        p.rows.push_back(std::move(nearby_row));
    }

    {
        MenuRow search_all_row = make_submenu(
            "Search All 2,300+ Peds",
            "Search across all " + std::to_string(ped_catalog::kPedCatalog.size()) +
                " named GTA VI peds & animals using the / search bar - Enter to morph.",
            "model_all");
        search_all_row.right_text = std::to_string(ped_catalog::kPedCatalog.size());
        p.rows.push_back(std::move(search_all_row));
    }

    p.rows.push_back(make_section("PED CATEGORIES (9)"));
    for (std::size_t ci = 0u; ci < ped_catalog::kPedCategories.size(); ++ci) {
        const auto& cat = ped_catalog::kPedCategories[ci];
        std::string desc = "Browse & search " + std::to_string(cat.count) + " named " + cat.name + " ped models.";
        if (ci == 4u) {
            desc = "Frog, Gator, Shark, Dog, Cat, Birds, Wildlife & more (" + std::to_string(cat.count) + " animals) - Enter to morph!";
        }
        MenuRow cat_row = make_submenu(
            cat.name,
            std::move(desc),
            "model_cat_" + std::to_string(ci));
        cat_row.right_text = std::to_string(cat.count);
        cat_row.on_activate = [this, ci]() {
            validate_ped_category(ci);
        };
        p.rows.push_back(std::move(cat_row));
    }

    p.rows.push_back(make_section("LIVE & CUSTOM"));
    {
        MenuRow live_row = make_submenu(
            "Live Loaded Ped Models (CModelInfo)",
            "Enumerate and morph into ANY loaded ped archetype (MI_TYPE_PED == 6) currently in game RAM.",
            "model_live");
        if (!live_peds.empty()) {
            live_row.right_text = std::to_string(live_peds.size());
        }
        live_row.on_activate = [this]() {
            if (live_ped_models_snapshot().empty()) {
                refresh_live_ped_models();
            }
        };
        p.rows.push_back(std::move(live_row));
    }

    p.rows.push_back(make_text_input(
        "Custom Name / 0xHash",
        "Enter any ped model name (MM3-64) or 64-bit 0xHash, then press Enter to morph.",
        "PED MODEL",
        [this](const std::string& raw) {
            change_player_model_name(raw);
        }));

    p.rows.push_back(make_toggle(
        "Show Unshipped / Unavailable Models",
        "When OFF, categories hide models that fail live IS_MODEL_A_PED checks. Turn ON to display every catalog entry.",
        show_all,
        [this](bool v) {
            set_ped_show_all_models(v);
            notify(v ? "Ped Catalog: Showing all entries" : "Ped Catalog: Hiding unshipped entries");
        }));

    p.rows.push_back(make_section("PROTAGONIST RECOVERY"));
    p.rows.push_back(make_action(
        "Restore Original Protagonist",
        "Unhides and switches cleanly back to your saved original protagonist ped.",
        [this]() { restore_original_protagonist(); },
        "RESTORE"));
    p.rows.push_back(make_action(
        "Restore Jason",
        "1-click safe recovery back to Jason protagonist ped.",
        [this]() { restore_protagonist(false); },
        "JASON"));
    p.rows.push_back(make_action(
        "Restore Lucia",
        "1-click safe recovery back to Lucia protagonist ped.",
        [this]() { restore_protagonist(true); },
        "LUCIA"));

    return p;
}

MenuPage Trainer::build_model_quick_picks_page() {
    MenuPage p{};
    p.id = "model_quick_picks";
    p.subtitle = "QUICK PICKS (" + std::to_string(kPedQuickPicks.size()) + " FAVORITES)";
    p.searchable = true;

    p.rows.push_back(make_search_trigger(
        "Filter Quick Picks (/ or Ctrl+F)",
        "Filter curated animals, police, SWAT, firefighter & paramedic favorites."));

    p.rows.push_back(make_section("ANIMALS & WILDLIFE"));
    for (const auto& pick : kPedQuickPicks) {
        if (!pick.is_animal) {
            continue;
        }
        const uint64_t hash = pick.model_hash64;
        const std::string model_name = pick.model_name;
        const std::string display = pick.display_name;
        p.rows.push_back(make_action(
            display,
            "Verified model '" + model_name + "' [" + format_hash64(hash) + "] - Enter to morph.",
            [this, hash, model_name]() {
                change_player_model_hash(hash, model_name);
            },
            pick.badge));
    }

    p.rows.push_back(make_section("POLICE, SWAT & FIRST RESPONDERS"));
    for (const auto& pick : kPedQuickPicks) {
        if (pick.is_animal) {
            continue;
        }
        const uint64_t hash = pick.model_hash64;
        const std::string model_name = pick.model_name;
        const std::string display = pick.display_name;
        p.rows.push_back(make_action(
            display,
            "Verified model '" + model_name + "' [" + format_hash64(hash) + "] - Enter to morph.",
            [this, hash, model_name]() {
                change_player_model_hash(hash, model_name);
            },
            pick.badge));
    }

    p.rows.push_back(make_section("PROTAGONIST RECOVERY"));
    p.rows.push_back(make_action(
        "Restore Original Protagonist",
        "Unhides and switches cleanly back to your saved original protagonist ped.",
        [this]() { restore_original_protagonist(); },
        "RESTORE"));
    p.rows.push_back(make_action(
        "Restore Jason",
        "1-click safe recovery back to Jason protagonist ped.",
        [this]() { restore_protagonist(false); },
        "JASON"));
    p.rows.push_back(make_action(
        "Restore Lucia",
        "1-click safe recovery back to Lucia protagonist ped.",
        [this]() { restore_protagonist(true); },
        "LUCIA"));

    return p;
}

MenuPage Trainer::build_model_all_page() {
    bool show_all = false;
    std::array<uint8_t, ped_catalog::kPedCatalog.size()> valid_cache{};
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        show_all = ped_show_all_models_;
        valid_cache = ped_model_valid_cache_;
    }

    MenuPage p{};
    p.id = "model_all";
    p.subtitle = "ALL PEDS (" + std::to_string(ped_catalog::kPedCatalog.size()) + ")";
    p.searchable = true;
    p.rows.reserve(ped_catalog::kPedCatalog.size() + 3u);

    p.rows.push_back(make_search_trigger(
        "Search All 2,300+ Peds (/ or Ctrl+F)",
        "Type any ped or animal name (e.g. shark, gator, frog, dog, cop, lucia) to filter instantly."));

    p.rows.push_back(make_toggle(
        "Show Unshipped / Unavailable Models",
        "Show models marked unavailable by live IS_MODEL_A_PED validation.",
        show_all,
        [this](bool v) { set_ped_show_all_models(v); }));

    for (std::size_t i = 0u; i < ped_catalog::kPedCatalog.size(); ++i) {
        const uint8_t vst = valid_cache[i];
        if (!show_all && vst == 2u) {
            continue;
        }
        const auto& entry = ped_catalog::kPedCatalog[i];
        const uint64_t hash = entry.model_hash64;
        const std::string name = entry.name;
        const char* cat_name = (entry.category_idx < ped_catalog::kPedCategories.size())
                                   ? ped_catalog::kPedCategories[entry.category_idx].name
                                   : "Ped";
        std::string badge = (vst == 1u) ? "VALID" : ((vst == 2u) ? "N/A" : cat_name);
        p.rows.push_back(make_action(
            name,
            std::string(cat_name) + " | Enter to morph [" + format_hash64(hash) + "].",
            [this, hash, name]() {
                change_player_model_hash(hash, name);
            },
            std::move(badge)));
    }

    return p;
}

MenuPage Trainer::build_model_category_page(std::size_t category_idx) {
    MenuPage p{};
    p.id = "model_cat_" + std::to_string(category_idx);
    if (category_idx >= ped_catalog::kPedCategories.size()) {
        p.subtitle = "PED CATEGORY";
        p.rows.push_back(make_action("Invalid ped category (Press Back)", "Press Back to return to Model Changer.", []() {}));
        return p;
    }

    const auto& cat = ped_catalog::kPedCategories[category_idx];
    const std::size_t first = static_cast<std::size_t>(cat.first_index);
    const std::size_t end = std::min(first + static_cast<std::size_t>(cat.count),
                                     ped_catalog::kPedCatalog.size());

    bool show_all = false;
    bool validated = false;
    std::vector<uint8_t> cat_valid;
    cat_valid.reserve(end - first);
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        show_all = ped_show_all_models_;
        validated = ped_cat_validated_[category_idx];
        for (std::size_t i = first; i < end; ++i) {
            cat_valid.push_back(ped_model_valid_cache_[i]);
        }
    }

    std::size_t visible_count = 0u;
    for (uint8_t v : cat_valid) {
        if (show_all || v != 2u) {
            ++visible_count;
        }
    }

    p.subtitle = std::string(cat.name) + " (" + std::to_string(visible_count) + ")";
    p.searchable = true;
    p.rows.reserve(visible_count + 4u);

    p.rows.push_back(make_search_trigger(
        std::string("Filter ") + cat.name + " (/ or Ctrl+F)",
        "Type a name fragment to filter this ped category."));

    p.rows.push_back(make_toggle(
        "Show Unshipped / Unavailable Models",
        validated ? "Live IS_MODEL_A_PED filter active. Toggle ON to show unshipped entries too."
                  : "Automatically checks IS_MODEL_A_PED on live game; toggle ON to show all entries.",
        show_all,
        [this](bool v) { set_ped_show_all_models(v); }));

    for (std::size_t offset = 0u; offset < cat_valid.size(); ++offset) {
        const uint8_t vst = cat_valid[offset];
        if (!show_all && vst == 2u) {
            continue;
        }
        const auto& entry = ped_catalog::kPedCatalog[first + offset];
        const uint64_t hash = entry.model_hash64;
        const std::string name = entry.name;
        const char* badge = (vst == 1u) ? "VALID" : ((vst == 2u) ? "N/A" : "");
        p.rows.push_back(make_action(
            name,
            std::string(cat.name) + " | Enter to morph [" + format_hash64(hash) + "].",
            [this, hash, name]() {
                change_player_model_hash(hash, name);
            },
            badge));
    }

    return p;
}

MenuPage Trainer::build_model_nearby_page() {
    std::vector<NearbyPedEntry> nearby;
    std::vector<NearbyNpcInspectInfo> inspect;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        nearby = nearby_npcs_cache_;
        inspect = nearby_npcs_inspect_cache_;
    }

    MenuPage p{};
    p.id = "model_nearby";
    p.subtitle = "NEARBY NPCS (" + std::to_string(nearby.size()) + ")";
    p.searchable = true;

    p.rows.push_back(make_action(
        "Refresh Nearby NPCs",
        "Rescans g_RawPedPool around the player, capturing distance, model hash, and health.",
        [this]() { refresh_nearby_npcs(); },
        "REFRESH"));

    if (nearby.empty()) {
        p.rows.push_back(make_action(
            "No nearby NPCs found (Select Refresh)",
            "Press Enter to scan nearby world peds around you.",
            [this]() { refresh_nearby_npcs(); }));
    } else {
        for (std::size_t i = 0u; i < nearby.size(); ++i) {
            const auto& npc = nearby[i];
            char dist_buf[24]{};
            std::snprintf(dist_buf, sizeof(dist_buf), "%.1fm", static_cast<double>(npc.distance_m));
            std::string hp_part;
            if (i < inspect.size() && (inspect[i].health > 0 || inspect[i].max_health > 0)) {
                hp_part = " | HP: " + std::to_string(inspect[i].health);
                if (inspect[i].max_health > 0) {
                    hp_part += "/" + std::to_string(inspect[i].max_health);
                }
            }
            MenuRow row = make_submenu(
                npc.label,
                "Distance: " + std::string(dist_buf) + hp_part + " | Model: " + format_hash64(npc.model_hash64) +
                    " - Select to Inspect / Quick Actions.",
                "model_nearby_act_" + std::to_string(i));
            row.right_text = dist_buf;
            p.rows.push_back(std::move(row));
        }
    }

    return p;
}

MenuPage Trainer::build_model_nearby_action_page(std::size_t idx) {
    std::vector<NearbyPedEntry> nearby;
    std::vector<NearbyNpcInspectInfo> inspect;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        nearby = nearby_npcs_cache_;
        inspect = nearby_npcs_inspect_cache_;
    }

    MenuPage p{};
    p.id = "model_nearby_act_" + std::to_string(idx);
    p.subtitle = "NEARBY NPC INSPECTOR";

    if (idx >= nearby.size()) {
        p.rows.push_back(make_action(
            "NPC entry expired (Refresh Nearby NPCs)",
            "Press Back and refresh the Nearby NPCs list.",
            [this]() { refresh_nearby_npcs(); }));
        return p;
    }

    const auto& npc = nearby[idx];
    const NearbyNpcInspectInfo info = (idx < inspect.size()) ? inspect[idx] : NearbyNpcInspectInfo{};
    char dist_buf[24]{};
    std::snprintf(dist_buf, sizeof(dist_buf), "%.1fm", static_cast<double>(npc.distance_m));
    const std::string hash_str = format_hash64(npc.model_hash64);
    const std::string hp_str = (info.max_health > 0)
        ? (std::to_string(info.health) + " / " + std::to_string(info.max_health))
        : std::to_string(info.health);

    p.subtitle = npc.label + " (" + dist_buf + ")";

    p.rows.push_back(make_section("NPC INSPECTOR"));
    p.rows.push_back(make_action(
        "Model Name",
        "Ped archetype name: " + npc.label + " (MM3-64 " + hash_str + ").",
        []() {},
        npc.label));
    p.rows.push_back(make_action(
        "MM3-64 Hash",
        "64-bit GTA VI 1.0.2.1 model hash for " + npc.label + ".",
        []() {},
        hash_str));
    p.rows.push_back(make_action(
        "Distance & Health",
        "Last scanned distance (" + std::string(dist_buf) + ") and health (HP " + hp_str + ").",
        [this]() { refresh_nearby_npcs(); },
        std::string(dist_buf) + " | HP " + hp_str));

    p.rows.push_back(make_section("QUICK ACTIONS"));
    p.rows.push_back(make_action(
        "Become This NPC",
        "Morph into " + npc.label + " (" + hash_str + ") and copy their exact outfit.",
        [this, idx]() { become_nearby_npc(idx, true); },
        "MORPH"));
    p.rows.push_back(make_action(
        "Become This NPC (Model Only)",
        "Morph into " + npc.label + " using its default ped appearance.",
        [this, idx]() { become_nearby_npc(idx, false); },
        "MODEL"));
    p.rows.push_back(make_action(
        "Copy Outfit from This NPC",
        "Copies this NPC's outfit collection onto your current character.",
        [this, idx]() { copy_outfit_from_nearby_npc(idx); },
        "OUTFIT"));
    p.rows.push_back(make_action(
        "Teleport To NPC",
        "Safely warps you right behind " + npc.label + " (saves Undo Last Teleport).",
        [this, idx]() { teleport_to_nearby_npc(idx); },
        "TP"));
    p.rows.push_back(make_action(
        "Bring NPC Here",
        "Moves " + npc.label + " directly in front of you facing your character.",
        [this, idx]() { bring_nearby_npc(idx); },
        "BRING"));
    p.rows.push_back(make_action(
        "Heal NPC",
        "Restores " + npc.label + " to max health and cleans blood & wetness.",
        [this, idx]() { heal_nearby_npc(idx); },
        "HEAL"));
    p.rows.push_back(make_action(
        "Spawn Copy as Bodyguard",
        "Spawns a copy of " + npc.label + " via the 1.0.2.1 TLS task spawner and recruits them into your bodyguard squad.",
        [this, idx]() { spawn_nearby_npc_as_bodyguard(idx); },
        "GUARD"));
    p.rows.push_back(make_action(
        "Delete NPC",
        "Deletes " + npc.label + " from the world (refuses to delete player ped, preserved protagonist, or partner).",
        [this, idx]() { delete_nearby_npc(idx); },
        "DEL"));

    return p;
}

MenuPage Trainer::build_model_verified_page() {
    MenuPage p{};
    p.id = "model_verified";
    p.subtitle = "VERIFIED PED & WILDLIFE (" + std::to_string(kVerifiedPedCatalog.size()) + ")";
    p.searchable = true;

    p.rows.push_back(make_search_trigger(
        "Filter Verified Ped Models (/ or Ctrl+F)",
        "Type to filter protagonists and wildlife ped models."));

    for (const auto& entry : kVerifiedPedCatalog) {
        const uint64_t hash = entry.hash64;
        const std::string display = entry.display_name;
        p.rows.push_back(make_action(
            display,
            std::string(entry.description),
            [this, hash, display]() {
                change_player_model_hash(hash, display);
            },
            entry.category));
    }

    return p;
}

MenuPage Trainer::build_model_live_page() {
    const auto live_peds = live_ped_models_snapshot();

    MenuPage p{};
    p.id = "model_live";
    p.subtitle = "LIVE LOADED PED MODELS (" + std::to_string(live_peds.size()) + ")";
    p.searchable = true;

    p.rows.push_back(make_action(
        "Refresh Live Ped Models (CModelInfo)",
        "Scans CModelInfo (MI_TYPE_PED == 6) for every loaded ped archetype in RAM.",
        [this]() { refresh_live_ped_models(); },
        "REFRESH"));

    p.rows.push_back(make_search_trigger(
        "Filter Live Ped Models (/ or Ctrl+F)",
        "Type a name or 0xHash fragment to filter live CModelInfo ped models."));

    if (live_peds.empty()) {
        p.rows.push_back(make_action(
            "No live ped models scanned yet (Select Refresh)",
            "Press Enter to scan CModelInfo for loaded ped models.",
            [this]() { refresh_live_ped_models(); }));
    } else {
        for (const auto& entry : live_peds) {
            const uint64_t hash = entry.hash64;
            const std::string lbl = entry.label;
            p.rows.push_back(make_action(
                lbl,
                "Morph into live CModelInfo ped " + format_hash64(hash) + ".",
                [this, hash, lbl]() {
                    change_player_model_hash(hash, lbl);
                },
                entry.is_known ? "KNOWN" : "LIVE"));
        }
    }

    return p;
}

MenuPage Trainer::build_wardrobe_customizer_page() {
    const WardrobeGroomingState wst = wardrobe_state_snapshot();
    const auto presets = live_outfit_presets_snapshot();
    const auto items = live_wardrobe_items_snapshot();
    const bool is_male = wardrobe_is_male();
    const bool show_all_genders = wardrobe_show_all_genders();

    std::size_t owned_count = 0u;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        owned_count = wardrobe_owned_map_.size();
    }

    MenuPage p{};
    p.id = "wardrobe_customizer";
    p.subtitle = std::string("WARDROBE (") + (is_male ? "JASON" : "LUCIA") + ")";

    p.rows.push_back(make_section("NAMED WARDROBE (6,311 ITEMS)"));
    {
        MenuRow cloth_row = make_submenu(
            "Clothing Categories (31)",
            "T-Shirts, Shirts, Hoodies, Jackets, Vests, Pants, Shorts, Dresses, Shoes, Hats, Helmets, Masks, Glasses, Watches, Bags, Armor & Outfits.",
            "wardrobe_clothing");
        cloth_row.right_text = "31 cats";
        cloth_row.on_activate = [this]() {
            refresh_player_wardrobe(true);
        };
        p.rows.push_back(std::move(cloth_row));
    }
    {
        MenuRow hair_row = make_submenu(
            "Hair & Body Categories (12)",
            "Hairstyles, Hair Color, Facial Hair, Eyebrows, Makeup, Nails, Tattoos, Piercings & Earrings, Grills, Chest Hair.",
            "wardrobe_hair_body");
        hair_row.right_text = "12 cats";
        hair_row.on_activate = [this]() {
            refresh_player_wardrobe(true);
        };
        p.rows.push_back(std::move(hair_row));
    }
    {
        MenuRow all_row = make_submenu(
            "Search All Wardrobe Items",
            "Search all 6,311 named clothing & cosmetic items via / - Enter to equip (auto-unlocks if unowned), Right/F7 to unequip.",
            "wardrobe_all");
        all_row.right_text = show_all_genders ? "ALL" : (is_male ? "JASON" : "LUCIA");
        all_row.on_activate = [this]() {
            refresh_player_wardrobe(true);
        };
        p.rows.push_back(std::move(all_row));
    }
    p.rows.push_back(make_toggle(
        "Show All Genders",
        "OFF filters automatically to current protagonist (Jason = Male/Unisex, Lucia = Female/Unisex). Turn ON to browse all items.",
        show_all_genders,
        [this](bool v) {
            set_wardrobe_show_all_genders(v);
            notify(v ? "Wardrobe: Showing all genders" : "Wardrobe: Auto-filtered to current protagonist");
        }));
    p.rows.push_back(make_action(
        "Refresh Wardrobe Inventory",
        "Reloads live owned & worn [WORN]/[OWNED] tags from your character's inventory.",
        [this]() { refresh_player_wardrobe(false); },
        owned_count > 0u ? (std::to_string(owned_count) + " owned") : "SYNC"));

    p.rows.push_back(make_section("OUTFITS & SNAPSHOTS"));
    p.rows.push_back(make_action(
        "Copy Outfit from Nearest NPC",
        "Copies the nearest NPC's outfit collection onto your player ped.",
        [this]() { copy_outfit_from_nearest_npc(); },
        "COPY"));
    p.rows.push_back(make_action(
        "Save Current Outfit Snapshot",
        "Captures your current ped outfit into a persistent outfit collection snapshot.",
        [this]() { save_outfit_snapshot(); },
        wst.has_saved_snapshot ? "SAVED" : "SAVE"));
    p.rows.push_back(make_action(
        "Restore Saved Snapshot",
        "Re-applies your previously saved outfit snapshot onto the player ped.",
        [this]() { apply_saved_outfit_snapshot(); },
        wst.has_saved_snapshot ? "READY" : "NONE"));
    p.rows.push_back(make_action(
        "Reset Default Protagonist Outfit",
        "Restores Jason or Lucia's default outfit via _GET_DEFAULT_OUTFIT_COLLECTION_FOR_PERSCHAR.",
        [this]() { reset_default_protagonist_outfit(); },
        "RESET"));
    {
        MenuRow strip_row = make_submenu(
            "Strip / Remove by Slot Tag",
            "Remove clothing items by slot tag (Hat, Glasses, Mask, Shirt, Jacket, Pants, Shoes, Bag, Jewelry).",
            "wardrobe_strip");
        strip_row.right_text = std::to_string(kWardrobeStripTags.size()) + " slots";
        p.rows.push_back(std::move(strip_row));
    }
    {
        MenuRow cat_row = make_submenu(
            "Outfit Presets & Live Catalog Items",
            "Browse live COutfitManager presets, clothing items, and kits - Enter to equip, Right/F7/X to remove.",
            "wardrobe_catalog");
        const std::size_t total = presets.size() + items.size();
        if (total > 0u) {
            cat_row.right_text = std::to_string(total);
        }
        cat_row.on_activate = [this]() {
            if (live_outfit_presets_snapshot().empty() && live_wardrobe_items_snapshot().empty()) {
                refresh_live_wardrobe_catalog();
            }
        };
        p.rows.push_back(std::move(cat_row));
    }

    p.rows.push_back(make_section("GROOMING & APPEARANCE"));

    auto make_pct_slider = [](std::string label, std::string desc, float val01, std::function<void(float)> fn) {
        const int pct = std::clamp(static_cast<int>(std::lround(val01 * 100.0f)), 0, 100);
        return make_int_slider(
            std::move(label),
            std::move(desc),
            pct, 0, 100, 5,
            [cb = std::move(fn)](int v) {
                cb(static_cast<float>(std::clamp(v, 0, 100)) / 100.0f);
            },
            {},
            std::to_string(pct) + "%");
    };

    p.rows.push_back(make_pct_slider(
        "Dirt Level",
        "Adjusts outfit dirt intensity (0..100%) via PED::_SET_OUTFIT_DIRT_LEVEL.",
        wst.outfit_dirt,
        [this](float f) { set_outfit_dirt_level(f); }));
    p.rows.push_back(make_pct_slider(
        "Wetness Level",
        "Adjusts outfit & ped wetness (0..100%) via _SET_OUTFIT_WETNESS_LEVEL + _SET_PED_WETNESS_AMOUNT.",
        wst.outfit_wetness,
        [this](float f) { set_outfit_wetness_level(f); }));
    p.rows.push_back(make_pct_slider(
        "Hair Wetness",
        "Adjusts hair wetness (0..100%) via PED::_SET_PED_HAIR_WETNESS.",
        wst.hair_wetness,
        [this](float f) { set_hair_wetness_level(f); }));
    p.rows.push_back(make_pct_slider(
        "Sweat Level",
        "Adjusts ped sweat intensity (0..100%) via PED::SET_PED_SWEAT.",
        wst.ped_sweat,
        [this](float f) { set_ped_sweat_level(f); }));

    p.rows.push_back(make_action(
        "Clean All (Blood/Dirt/Wet/Sweat)",
        "Instantly clears blood, dirt, outfit/hair wetness, and sweat.",
        [this]() { clean_character_all(); },
        "CLEAN"));

    {
        std::vector<std::string> mood_labels;
        mood_labels.reserve(kFacialMoodPresets.size());
        for (const auto& m : kFacialMoodPresets) {
            mood_labels.emplace_back(m.display_name);
        }
        p.rows.push_back(make_choice(
            "Facial Mood",
            "Cycles player facial expression via PED::_SET_PLAYER_FACIAL_MOOD / _CLEAR_PLAYER_FACIAL_MOOD.",
            std::move(mood_labels),
            wst.facial_mood_index,
            [this](int idx) { set_facial_mood(idx); }));
    }

    p.rows.push_back(make_action(
        "Knock Off Hat / Props",
        "Knocks off headwear, glasses, and helmet via verified 6-cell PED::KNOCK_OFF_PED_PROP.",
        [this]() { knock_off_ped_props(true, true, true); },
        "DROP"));
    p.rows.push_back(make_action(
        "Reset Props Visibility",
        "Restores visibility of all worn ped props via PED::_RESET_ALL_PED_PROPS_VISIBILITY.",
        [this]() { reset_ped_props_visibility(); },
        "SHOW"));

    return p;
}

MenuPage Trainer::build_wardrobe_clothing_categories_page() {
    const bool is_male = wardrobe_is_male();
    const bool show_all = wardrobe_show_all_genders();

    std::array<std::size_t, wardrobe_catalog::kWardrobeCategories.size()> counts{};
    for (const auto& item : wardrobe_catalog::kWardrobeItems) {
        if (item.category_idx < counts.size() &&
            wardrobe_catalog::item_matches_gender(item, is_male, show_all)) {
            ++counts[item.category_idx];
        }
    }

    MenuPage p{};
    p.id = "wardrobe_clothing";
    p.subtitle = std::string("CLOTHING CATEGORIES (31) - ") + (show_all ? "ALL" : (is_male ? "JASON" : "LUCIA"));
    p.searchable = true;
    p.rows.reserve(35u);

    p.rows.push_back(make_search_trigger(
        "Filter Clothing Categories (/ or Ctrl+F)",
        "Type a clothing category name (e.g. Hoodie, Shoes, Hats, Glasses, Outfits)."));

    for (std::size_t ci = 0u; ci < wardrobe_catalog::kWardrobeCategories.size(); ++ci) {
        const auto& cat = wardrobe_catalog::kWardrobeCategories[ci];
        if (cat.group != 0u) {
            continue;
        }
        MenuRow row = make_submenu(
            cat.name,
            "Browse " + std::to_string(counts[ci]) + " " + cat.name + " item(s) - Enter to equip, Right/F7 to unequip.",
            "wardrobe_cat_" + std::to_string(ci));
        row.right_text = std::to_string(counts[ci]);
        p.rows.push_back(std::move(row));
    }

    return p;
}

MenuPage Trainer::build_wardrobe_hair_body_categories_page() {
    const bool is_male = wardrobe_is_male();
    const bool show_all = wardrobe_show_all_genders();

    std::array<std::size_t, wardrobe_catalog::kWardrobeCategories.size()> counts{};
    for (const auto& item : wardrobe_catalog::kWardrobeItems) {
        if (item.category_idx < counts.size() &&
            wardrobe_catalog::item_matches_gender(item, is_male, show_all)) {
            ++counts[item.category_idx];
        }
    }

    MenuPage p{};
    p.id = "wardrobe_hair_body";
    p.subtitle = std::string("HAIR & BODY CATEGORIES (12) - ") + (show_all ? "ALL" : (is_male ? "JASON" : "LUCIA"));
    p.searchable = true;
    p.rows.reserve(16u);

    p.rows.push_back(make_search_trigger(
        "Filter Hair & Body Categories (/ or Ctrl+F)",
        "Type a category name (e.g. Hairstyles, Tattoos, Makeup, Piercings, Grills)."));

    for (std::size_t ci = 0u; ci < wardrobe_catalog::kWardrobeCategories.size(); ++ci) {
        const auto& cat = wardrobe_catalog::kWardrobeCategories[ci];
        if (cat.group != 1u) {
            continue;
        }
        MenuRow row = make_submenu(
            cat.name,
            "Browse " + std::to_string(counts[ci]) + " " + cat.name + " item(s) - Enter to equip, Right/F7 to unequip.",
            "wardrobe_cat_" + std::to_string(ci));
        row.right_text = std::to_string(counts[ci]);
        p.rows.push_back(std::move(row));
    }

    return p;
}

MenuPage Trainer::build_wardrobe_category_page(std::size_t category_idx) {
    MenuPage p{};
    p.id = "wardrobe_cat_" + std::to_string(category_idx);
    if (category_idx >= wardrobe_catalog::kWardrobeCategories.size()) {
        p.subtitle = "WARDROBE CATEGORY";
        p.rows.push_back(make_action("Invalid wardrobe category (Press Back)", "Press Back to return to Wardrobe.", []() {}));
        return p;
    }

    const bool is_male = wardrobe_is_male();
    const bool show_all = wardrobe_show_all_genders();
    std::unordered_map<uint32_t, bool> owned_map;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        owned_map = wardrobe_owned_map_;
    }

    const auto& cat = wardrobe_catalog::kWardrobeCategories[category_idx];
    p.searchable = true;

    std::vector<const wardrobe_catalog::WardrobeCatalogItem*> matched;
    matched.reserve(256u);
    for (const auto& item : wardrobe_catalog::kWardrobeItems) {
        if (item.category_idx == static_cast<uint16_t>(category_idx) &&
            wardrobe_catalog::item_matches_gender(item, is_male, show_all)) {
            matched.push_back(&item);
        }
    }

    p.subtitle = std::string(cat.name) + " (" + std::to_string(matched.size()) + ")";
    p.rows.reserve(matched.size() + 4u);

    p.rows.push_back(make_search_trigger(
        std::string("Filter ") + cat.name + " (/ or Ctrl+F)",
        "Type an item or color name to filter. Enter equips (auto-grants if unowned), Right/F7 unequips."));

    p.rows.push_back(make_toggle(
        "Show All Genders",
        "Auto-filtered to " + std::string(is_male ? "Jason (Male/Any)" : "Lucia (Female/Any)") + " when OFF.",
        show_all,
        [this](bool v) { set_wardrobe_show_all_genders(v); }));

    if (matched.empty()) {
        p.rows.push_back(make_action(
            "No items in this category for current protagonist",
            "Toggle 'Show All Genders' ON above to view opposite-gender items.",
            [this]() { set_wardrobe_show_all_genders(true); }));
    } else {
        for (const auto* item : matched) {
            const uint32_t hash = item->item_hash;
            const std::string lbl = wardrobe_catalog::format_wardrobe_item_label(*item);
            std::string badge;
            const auto oit = owned_map.find(hash);
            if (oit != owned_map.end()) {
                badge = oit->second ? "[WORN]" : "[OWNED]";
            }
            MenuRow row = make_action(
                lbl,
                "Enter: Equip (auto-unlocks if unowned) | Right / F7: Unequip [" + format_hash32(hash) + "].",
                [this, hash, lbl]() { equip_catalog_wardrobe_item(hash, lbl, true); },
                std::move(badge));
            row.on_secondary = [this, hash, lbl]() { equip_catalog_wardrobe_item(hash, lbl, false); };
            p.rows.push_back(std::move(row));
        }
    }

    return p;
}

MenuPage Trainer::build_wardrobe_all_page() {
    const bool is_male = wardrobe_is_male();
    const bool show_all = wardrobe_show_all_genders();
    std::unordered_map<uint32_t, bool> owned_map;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        owned_map = wardrobe_owned_map_;
    }

    MenuPage p{};
    p.id = "wardrobe_all";
    p.searchable = true;
    p.rows.reserve(wardrobe_catalog::kWardrobeItems.size() + 3u);

    p.rows.push_back(make_search_trigger(
        "Search All Wardrobe Items (/ or Ctrl+F)",
        "Type any clothing, hair, tattoo, or color name - Enter to equip, Right/F7 to unequip."));

    p.rows.push_back(make_toggle(
        "Show All Genders",
        "Auto-filtered to " + std::string(is_male ? "Jason (Male/Any)" : "Lucia (Female/Any)") + " when OFF.",
        show_all,
        [this](bool v) { set_wardrobe_show_all_genders(v); }));

    std::size_t shown = 0u;
    for (const auto& item : wardrobe_catalog::kWardrobeItems) {
        if (!wardrobe_catalog::item_matches_gender(item, is_male, show_all)) {
            continue;
        }
        ++shown;
        const uint32_t hash = item.item_hash;
        const std::string lbl = wardrobe_catalog::format_wardrobe_item_label(item);
        const char* cat_name = (item.category_idx < wardrobe_catalog::kWardrobeCategories.size())
                                   ? wardrobe_catalog::kWardrobeCategories[item.category_idx].name
                                   : "Wardrobe";
        std::string badge;
        const auto oit = owned_map.find(hash);
        if (oit != owned_map.end()) {
            badge = oit->second ? "[WORN]" : "[OWNED]";
        }
        MenuRow row = make_action(
            lbl,
            std::string(cat_name) + " | Enter: Equip | Right / F7: Unequip [" + format_hash32(hash) + "].",
            [this, hash, lbl]() { equip_catalog_wardrobe_item(hash, lbl, true); },
            std::move(badge));
        row.on_secondary = [this, hash, lbl]() { equip_catalog_wardrobe_item(hash, lbl, false); };
        p.rows.push_back(std::move(row));
    }

    p.subtitle = "ALL WARDROBE ITEMS (" + std::to_string(shown) + ")";
    return p;
}

MenuPage Trainer::build_wardrobe_catalog_page() {
    const auto presets = live_outfit_presets_snapshot();
    const auto items = live_wardrobe_items_snapshot();

    MenuPage p{};
    p.id = "wardrobe_catalog";
    p.subtitle = "OUTFIT PRESETS & LIVE ITEMS";
    p.searchable = true;

    p.rows.push_back(make_action(
        "Refresh Live Wardrobe Catalog",
        "Scans live COutfitManager presets, clothing items, and kits for your current ped body type.",
        [this]() { refresh_live_wardrobe_catalog(); },
        "REFRESH"));

    p.rows.push_back(make_search_trigger(
        "Filter Presets & Items (/ or Ctrl+F)",
        "Type a name or 0xHash fragment to filter live wardrobe presets, kits, and items."));

    p.rows.push_back(make_text_input(
        "Equip Custom Item / Kit (Name / 0xHash)",
        "Enter a 32-bit JOAAT32 item/kit name or 0xHash and press Enter to equip it onto your outfit.",
        "ITEM/KIT",
        [this](const std::string& raw) {
            uint32_t hash = 0u;
            std::string label;
            if (!parse_hash32_or_name(raw, hash, label)) {
                notify("Invalid item name or 0xHash");
                return;
            }
            equip_wardrobe_item(hash, label);
        }));

    p.rows.push_back(make_text_input(
        "Apply Custom Outfit Preset (Name / 0xHash)",
        "Enter a 32-bit JOAAT32 preset outfit name or 0xHash and press Enter to apply.",
        "PRESET",
        [this](const std::string& raw) {
            uint32_t hash = 0u;
            std::string label;
            if (!parse_hash32_or_name(raw, hash, label)) {
                notify("Invalid preset name or 0xHash");
                return;
            }
            apply_outfit_preset(hash, label);
        }));

    p.rows.push_back(make_section("LIVE OUTFIT PRESETS (" + std::to_string(presets.size()) + ")"));
    if (presets.empty()) {
        p.rows.push_back(make_action(
            "No live presets scanned yet (Select Refresh)",
            "Press Enter to scan COutfitManager presets in live game RAM.",
            [this]() { refresh_live_wardrobe_catalog(); }));
    } else {
        for (const auto& pr : presets) {
            const uint32_t hash = pr.preset_hash;
            const std::string lbl = pr.label;
            p.rows.push_back(make_action(
                lbl,
                "Apply live COutfitManager preset " + format_hash32(hash) + " via _SET_PRESET_OUTFIT_FOR_PED.",
                [this, hash, lbl]() { apply_outfit_preset(hash, lbl); },
                "PRESET"));
        }
    }

    p.rows.push_back(make_section("LIVE CATALOG ITEMS & KITS (" + std::to_string(items.size()) + ")"));
    if (items.empty()) {
        p.rows.push_back(make_action(
            "No live catalog items scanned yet (Select Refresh)",
            "Press Enter to scan COutfitManager items & kits for your current ped body type.",
            [this]() { refresh_live_wardrobe_catalog(); }));
    } else {
        for (const auto& it : items) {
            const uint32_t hash = it.item_hash;
            const uint32_t var = it.default_variant_hash;
            const std::string lbl = it.label;
            MenuRow row = make_action(
                lbl,
                "Enter: Equip on player | Right / F7 / X: Remove item (" + format_hash32(hash) + ").",
                [this, hash, lbl, var]() { equip_wardrobe_item(hash, lbl, var); },
                it.is_kit ? "KIT" : "ITEM");
            row.on_secondary = [this, hash, lbl]() { remove_wardrobe_item(hash, lbl); };
            p.rows.push_back(std::move(row));
        }
    }

    return p;
}

MenuPage Trainer::build_wardrobe_strip_page() {
    MenuPage p{};
    p.id = "wardrobe_strip";
    p.subtitle = "STRIP / REMOVE BY SLOT TAG";
    p.searchable = true;

    for (const auto& tag : kWardrobeStripTags) {
        const uint32_t h = tag.tag_hash;
        const std::string name = tag.display_name;
        p.rows.push_back(make_action(
            "Remove " + name,
            std::string(tag.description) + " [" + format_hash32(h) + "]",
            [this, h, name]() { remove_wardrobe_tag(h, name); },
            tag.tag_name));
    }

    return p;
}

} // namespace vise_menu
