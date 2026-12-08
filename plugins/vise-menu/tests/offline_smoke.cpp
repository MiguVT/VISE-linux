#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <vise/offline_core.hpp>
#include <vise.hpp>

#include "../src/natives.hpp"

#include <cstdio>
#include <cstdint>
#include <string>
#include <string_view>

namespace {

struct SmokeLogState {
    int loaded_offline = 0;
    int unloaded_cleanly = 0;
};

void smoke_log(void* ctx, vise_log_level_t /*level*/, vise_str_view_t message) noexcept {
    auto* st = static_cast<SmokeLogState*>(ctx);
    const std::string_view text = message.data ? vise::view(message) : std::string_view{};
    if (text.find("offline mode") != std::string_view::npos) {
        ++st->loaded_offline;
    }
    if (text.find("unloaded cleanly") != std::string_view::npos) {
        ++st->unloaded_cleanly;
    }
    if (!text.empty()) {
        std::fwrite(text.data(), 1, text.size(), stdout);
        std::fputc('\n', stdout);
    }
}

BOOL CALLBACK count_visible_process_windows(HWND hwnd, LPARAM lparam) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == GetCurrentProcessId() && IsWindowVisible(hwnd)) {
        auto* count = reinterpret_cast<int*>(lparam);
        ++(*count);
    }
    return TRUE;
}

int fail(const char* reason) {
    std::fprintf(stderr, "vise_menu_offline_smoke FAIL: %s\n", reason);
    return 1;
}

bool verify_hashes() {
    using vise_menu::natives::joaat32;
    using vise_menu::natives::model_hash64;

    // Standard case-insensitive JOAAT32 vectors (verified weaponspec_* & weather keys).
    if (joaat32("") != 0x00000000u) return false;
    if (joaat32("chassis") != 0xD418625Eu) return false;
    if (joaat32("CHASSIS") != 0xD418625Eu) return false;
    if (joaat32("player") != 0x6F0783F5u) return false;
    if (joaat32("extrasunny") != joaat32("EXTRASUNNY")) return false;
    if (joaat32("weaponspec_pistol_polymer_default") != 0x5875B5DCu) return false;
    if (joaat32("weaponspec_autorifle_carbine_default") != 0x298D4E30u) return false;
    if (joaat32("weaponspec_launched_rpg_default") != 0x1FEF3CBDu) return false;
    if (joaat32("weaponspec_melee_machete_default") != 0xED6E6008u) return false;
    if (joaat32("DEFAULT_SCRIPTED_CAMERA") != 0x019286A9u) return false;
    if (joaat32("DEFAULT_ANIMATED_CAMERA") != 0x397ED48Cu) return false;
    if (joaat32("uw_tc_mod") != 0x15493AEBu) return false;
    if (joaat32("PhotoMode") != 0xE1B6886Fu) return false;
    if (joaat32("CURRENCY_CASH") != 0x7C407083u) return false;
    if (joaat32("PATHSET_PLAYER_CURRENCY") != 0x96F2DE61u) return false;
    if (joaat32("PATHSET_PLAYER_CURRENCY_BANK") != 0x545AA73Au) return false;
    if (joaat32("PATHSET_PLAYER_CURRENCY_STASH") != 0xA1768710u) return false;
    // All 7 binary-verified 1.0.2.1 weather hashes from weather-time-water-1.0.2.1.json
    if (joaat32("THUNDER") != 0xB677829Fu) return false;
    if (joaat32("HAIL") != 0x75A9E268u) return false;
    if (joaat32("RAIN") != 0x54A69840u) return false;
    if (joaat32("SNOW") != 0xEFB6EFF6u) return false;
    if (joaat32("FOG") != 0xD61BDE01u) return false;
    if (joaat32("SUN") != 0x47AE791Au) return false;
    if (joaat32("WIND") != 0x35369828u) return false;

    // Standard case-insensitive MurmurHash3_x64_128 (seed 0, low 64 bits) vectors
    // cross-checked against re_vehicles_deep.json and re_ped_world_deep.json.
    if (model_hash64("") != 0x0000000000000000ULL) return false;
    if (model_hash64("banshee") != model_hash64("BANSHEE")) return false;
    if (model_hash64("banshee") != 0x4892BE1F9E76DE37ULL) return false;
    if (model_hash64("cheetah2") != 0xA7F6AF9F0637077CULL) return false;
    if (model_hash64("cheetah2") != model_hash64("Cheetah2")) return false;
    if (model_hash64("rhino") != 0x833F7939ECB6A4E3ULL) return false;
    if (model_hash64("akane") != 0x81C17FD1616D25F4ULL) return false;
    if (model_hash64("airgator") != 0x10880FEC5B245C35ULL) return false;
    if (model_hash64("hydra") != 0xE056CAF6ED883052ULL) return false;
    if (model_hash64("sandking_4dr") != 0x5414B212485DF7C9ULL) return false;
    if (model_hash64("trailergooseneck") != 0x524EE43F28963650ULL) return false;
    if (model_hash64("player_zero") != 0xC2EF4E3028B7EF11ULL) return false;
    if (model_hash64("player_one") != 0x0D55AC9A19F4487AULL) return false;
    if (model_hash64("player_two") != 0x86537EC76F8A2C28ULL) return false;
    if (model_hash64("player_three") != 0xB0B9B0861AB8A109ULL) return false;
    if (model_hash64("a_c_alligator_01") != 0xE16499EB1B7A6734ULL) return false;
    if (model_hash64("a_c_sharktiger") != 0xD5F0871D393437EFULL) return false;
    if (model_hash64("a_m_y_skater_01") != 0x4BEC7AD8E68C98D3ULL) return false;

    // Exercise 16-byte block loop + tail switch (> 16 bytes).
    const uint64_t long_lo = model_hash64("weaponspec_pistol_polymer_default");
    const uint64_t long_hi = model_hash64("WEAPONSPEC_PISTOL_POLYMER_DEFAULT");
    if (long_lo != 0xD4088950DC370E89ULL || long_lo != long_hi) return false;

    // Compile-time check key verified 1.0.2.1 native hashes.
    using namespace vise_menu::natives::hash;
    static_assert(GET_PLAYER_PED == 0x2DFE46C8D8A0DAA1ULL);
    static_assert(SET_PLAYER_INVINCIBLE == 0x7FB384F8DD8F14DFULL);
    static_assert(SET_POLICE_IGNORE_PLAYER == 0x3CDC5451252F7504ULL);
    static_assert(SET_EVERYONE_IGNORE_PLAYER == 0x76DA47ADCB9CF589ULL);
    static_assert(SET_PLAYER_WANTED_LEVEL == 0x88C97E5E37D82C5FULL);
    static_assert(GET_PLAYER_WANTED_LEVEL == 0xF6740262543ACD06ULL);
    static_assert(CLEAR_PLAYER_WANTED_LEVEL == 0x6D738559B1B46693ULL);
    static_assert(SET_MAX_WANTED_LEVEL == 0x11DC91E6D75B42D3ULL);
    static_assert(FORCE_SET_PED_ARMOUR_ON_BODY_PART == 0xD4074D363491668FULL);
    static_assert(GET_PED_TOTAL_ARMOUR == 0x6FC6758E4241EB7CULL);
    static_assert(GET_ENTITY_VELOCITY == 0x27306B56B7FA2D4EULL);
    static_assert(CLEAR_PED_TASKS_IMMEDIATELY == 0x834CDF67555CB075ULL);
    static_assert(GET_GROUND_Z_AND_NORMAL == 0x9CE61954D5D63565ULL);
    static_assert(SET_TIME_SCALE == 0xAF7AB7A9697D509FULL);
    static_assert(SET_ENTITY_VISIBLE_REAL == 0x7CD027BC15860A21ULL);
    static_assert(TASK_WARP_PED_INTO_VEHICLE == 0xEE3A097B6582F6EBULL);
    static_assert(SET_CLOCK_TIME == 0x04D21127C5AD3A60ULL);
    static_assert(GET_CURR_WEATHER_STATE == 0xCBD0EB0DF539864DULL);
    static_assert(SET_CURR_WEATHER_STATE == 0x5E2192A205C1C357ULL);
    static_assert(SET_WEATHER_TYPE_FROZEN == 0x247EEB5028B53208ULL);
    static_assert(GET_WEATHER_TYPE_FROZEN == 0x538F38AD956F1774ULL);
    static_assert(SET_WETNESS_OVERRIDE == 0xA0A82DD5D52BBF6EULL);
    static_assert(CLEAR_WETNESS_OVERRIDE == 0xA117AF47CF2C2E11ULL);
    static_assert(SET_WIND_SPEED == 0x23FB56602FF3D27DULL);
    static_assert(IS_WEAPON_VALID == 0xA30CCB4C6C838EE9ULL);
    static_assert(HAS_PED_GOT_WEAPON == 0x770BD74372134FD0ULL);
    static_assert(SET_CURRENT_PED_WEAPON == 0xAB6883F352096D4DULL);
    static_assert(SET_PED_INFINITE_AMMO_ALL == 0xB97496400434A90CULL);
    static_assert(SET_PED_INFINITE_AMMO_CLIP == 0x494358BE0455E1F9ULL);
    static_assert(REMOVE_ALL_PED_WEAPONS_OF_CATEGORY == 0xB6BD7F776A5B4AECULL);
    static_assert(SET_EXPLOSIVE_AMMO_CHEAT == 0xFC2FB742A0E6A6F3ULL);
    static_assert(SET_FORCE_PLAYER_CHEAT_FLAG == 0x080FFE81EDA3499EULL);
    static_assert(SET_DAMAGE_MODIFIER_FOR_DAMAGE_TYPE == 0x382010F8E2E729CBULL);
    static_assert(GET_DAMAGE_MODIFIER_FOR_DAMAGE_TYPE == 0xF5F81D30CBD8EC18ULL);
    static_assert(INVENTORY_GET_INVENTORY_ID_FROM_PED == 0x5C09919CEC2DCB5DULL);
    static_assert(INVENTORY_GET_ITEM_QUANTITY_IN_PATHSET == 0xF130826A5222E183ULL);
    static_assert(SET_LONGARM_CARRY_LIMIT == 0x8534B36C6846E0EFULL);
    static_assert(RESET_LONGARM_CARRY_LIMIT == 0xE099B0504524EC04ULL);
    static_assert(SET_NITROUS_LEVEL == 0xF8608BD96BB7A1E7ULL);
    static_assert(SET_VEHICLE_MOD_ADD == 0xF8D9720AB9633C40ULL);
    static_assert(SET_VEHICLE_MOD_REMOVE == 0xBAF45734DD937C4EULL);
    static_assert(REQUEST_COLLISION_AT_COORD == 0x9D5FCC36F5C8DF0EULL);
    static_assert(REQUEST_ADDITIONAL_COLLISION == 0xAF2E76B07C5728E9ULL);
    static_assert(HAS_COLLISION_LOADED_AT_POS == 0xEC63BA54940423B9ULL);
    static_assert(LOAD_SCENE_START_SPHERE == 0x40D0E830AEC0755AULL);
    static_assert(LOAD_SCENE_STOP == 0x63C1863CA574FEE6ULL);
    static_assert(IS_LOAD_SCENE_ACTIVE == 0x3888A0D530BA20AFULL);
    static_assert(IS_LOAD_SCENE_LOADED == 0xA3F8F868F6F608E4ULL);
    static_assert(IS_PLAYER_SWITCH_IN_PROGRESS == 0xAD6886E212DF34E0ULL);
    static_assert(SET_FOCUS_POS_AND_VEL == 0x99BABF1DDA091077ULL);
    static_assert(CLEAR_FOCUS == 0x1B6C104179335083ULL);
    static_assert(IS_WAYPOINT_ACTIVE == 0x3954A11BDFD4E440ULL);
    static_assert(GET_WAYPOINT_COORDS == 0x3C0878C4D64CF2F8ULL);
    static_assert(SET_SHOW_MINIMAP_OVERRIDE == 0xA1EA197B49682366ULL);
    static_assert(OVERRIDE_OCEAN_BEAUFORT_SCALE == 0x077EC09603F21411ULL);
    static_assert(SET_GLOBAL_WATER_HEIGHT_OFFSET == 0x0E6AB09603F21411ULL);
    static_assert(SET_CALMED_WAVE_HEIGHT_SCALER == 0x72311B09CC69CACFULL);
    static_assert(CREATE_CAMERA == 0x15B993B9A8320786ULL);
    static_assert(CREATE_CAMERA_WITH_PARAMS == 0xD81D29F467466460ULL);
    static_assert(SET_CAM_COORD == 0x611B6219061182BEULL);
    static_assert(SET_CAM_ROT == 0xF52878E69C20597EULL);
    static_assert(SET_CAM_FOV == 0x77262BD6D89991A6ULL);
    static_assert(RENDER_SCRIPT_CAMS == 0x1B6BD1B0CCD7EE98ULL);
    static_assert(DESTROY_CAM == 0x2802AEBAB1981F49ULL);
    static_assert(DOES_CAM_EXIST == 0x89B028FBEAC52BA8ULL);
    static_assert(GET_GAMEPLAY_CAM_FOV == 0x311391AF095691A5ULL);
    static_assert(SET_TIMECYCLE_MODIFIER_STRENGTH == 0x3AB3C0C80248B363ULL);
    static_assert(SET_NIGHTVISION == 0x2F40D851A5AE175EULL);
    static_assert(SET_THERMAL_VISION_ACTIVE == 0xC9A1158E603136A2ULL);
    static_assert(ANIMPOSTFX_STOP_ALL == 0xB39B02DE99A9F5F2ULL);
    static_assert(SET_VEHICLE_DENSITY_MULT_FRAME == 0x03D84ECC9F9C8B14ULL);
    static_assert(SET_RANDOM_VEH_DENSITY_MULT_FRAME == 0x6F1E15F3E06E2BBBULL);
    static_assert(SET_PARKED_VEH_DENSITY_MULT_FRAME == 0xC729E2B501205689ULL);
    static_assert(SET_VEHICLE_DENSITY_ON_ROADS_FRAME == 0x48E24B3273B0167DULL);
    static_assert(SET_VEHICLE_DENSITY_MULTIPLIER_CAP == 0x5500241FDEFFE663ULL);
    static_assert(SET_PED_DENSITY_MULT_FRAME == 0x20E10293D13ADD21ULL);
    static_assert(SET_SCENARIO_PED_DENSITY_FRAME == 0x5E3FC76785AA9EBCULL);
    static_assert(SET_WANDERING_PED_DENSITY_FRAME == 0x1DF591DA54F2AAC0ULL);
    static_assert(DISABLE_AMBIENT_ROAD_POPULATION == 0x577DA37A39233D5CULL);
    static_assert(ENABLE_AMBIENT_ROAD_POPULATION == 0x1ADD715E436F420BULL);
    static_assert(CLEAR_AMBIENT_VEHICLE_POPULATION == 0xDDC1721536129101ULL);
    static_assert(CLEAR_ALL_PED_POPULATION == 0x61911F28A157AEF7ULL);
    static_assert(INSTANTLY_FILL_VEHICLE_POPULATION == 0xCFD94ED0E00FF24BULL);
    static_assert(INSTANTLY_FILL_PED_POPULATION == 0xF06B837EB8A6338CULL);
    static_assert(CLEAR_AREA == 0x15882A4EC477D569ULL);
    static_assert(CLEAR_AREA_OF_PEDS == 0x13EF4B1E67AE2185ULL);
    static_assert(GET_ENTITY_MODEL == 0x6DEF2C9A2589560CULL);
    static_assert(DELETE_ENTITY_DEFERRED == 0x18DF83E9A16B15F6ULL);
    static_assert(SET_VEHICLE_SIREN == 0xBF8DB1700AE93DC1ULL);
    static_assert(IS_VEHICLE_SIREN_ON == 0x2BD8340A7E0612F6ULL);
    static_assert(IS_VEHICLE_SIREN_AUDIO_ON == 0xC32047AEEAF9E21BULL);
    static_assert(SET_VEHICLE_HAS_MUTED_SIRENS == 0xA8F21F3C1960BF50ULL);
    static_assert(SET_VEHICLE_FULLBEAM == 0x9408EC238C9C66B2ULL);
    static_assert(SET_VEHICLE_ALL_LIGHTS_ON == 0x330984446DA4D737ULL);
    static_assert(GET_LIGHTS_STATE == 0x67AB7A0838693A63ULL);
    static_assert(SET_LIGHTS_STATE == 0x322DBCF7D628E999ULL);
    static_assert(SET_LIGHTS_TO_CONTROL_INPUT_STATE == 0xE4DD7ADCA161102BULL);
    static_assert(SHIFT_VEHICLE_INTERIOR_LIGHT_INTENSITY == 0xAB0EAE71BC5183FCULL);
    static_assert(GET_VEHICLE_DIRT_LEVEL == 0x08DEC77710F86AAAULL);
    static_assert(SET_INTERIOR_DIRT_LEVEL == 0x5575CDEB38C8B5A0ULL);
    static_assert(GET_INTERIOR_DIRT_LEVEL == 0x5F025CB9FDEB6D7DULL);
    static_assert(RESET_ALL_VEHICLE_DIRT == 0x64F3F1110638A77EULL);
    static_assert(GET_VEHICLE_ENVEFF_SCALE == 0xC69FD0AC27EBDCDCULL);
    static_assert(GET_VEHICLE_PLATE_TYPE == 0x326D86CE4371B078ULL);
    static_assert(RESET_VEHICLE_NUMBER_PLATE_TEXT == 0x627BE048D91DF1C7ULL);
    static_assert(HAS_NITROUS == 0xCAC43A3DF62352DDULL);
    static_assert(IS_NITROUS_ACTIVE == 0x6A3A984C13B3B0E7ULL);
    static_assert(OVERRIDE_NITROUS_CAPACITY == 0x20040CD6E8318D64ULL);
    static_assert(SET_VEHICLE_TYRE_BULLETPROOF == 0x066BB7701A1F08A3ULL);
    static_assert(SET_VEHICLE_ENGINE_HEALTH == 0x74B9AB107423A466ULL);
    static_assert(SET_VEHICLE_BODY_HEALTH == 0x0D73985FAA33551BULL);
    static_assert(SET_VEHICLE_PETROL_TANK_HEALTH == 0x1C4136B3954D6E71ULL);
    static_assert(SET_VEHICLE_STRONG == 0x36077FC254CEAAEAULL);
    static_assert(SET_VEHICLE_CAN_BE_VISIBLY_DAMAGED == 0x17EEABE3B407ECE5ULL);
    static_assert(SET_VEHICLE_DEFORMATION_DISABLED == 0xDD0FC4180A6C4582ULL);
    static_assert(SHIELD_VEHICLE_PROOFS == 0x05ACF97CB2FF90DCULL);
    static_assert(SET_VEHICLE_BURNOUT == 0x7DC679BC88D6D0F1ULL);
    static_assert(GET_PED_IN_VEHICLE_SEAT == 0x8F49AC9944BF22DDULL);
    static_assert(SET_VEHICLE_FORWARD_SPEED == 0x60ED09180606D50BULL);
    static_assert(SET_VEHICLE_ON_GROUND_PROPERLY == 0xFE1F80AD8D9CCCDAULL);
    static_assert(SET_VEHICLE_OUT_OF_CONTROL == 0x6F3C6EA75E7D4D13ULL);
    static_assert(EXPLODE_VEHICLE == 0x13A896288A231261ULL);
    static_assert(SET_VEHICLE_DOORS_LOCKED_FOR_PED == 0x88EA2F09E464074EULL);
    static_assert(SET_VEHICLE_CHEAT_POWER_INCREASE == 0xAD41E5E73182066BULL);
    static_assert(GET_VEHICLE_PETROL_CAPACITY_AND_LEVEL == 0x9D3825FF88C2ACF0ULL);
    static_assert(SET_PETROL_LEVEL_FRACTION == 0x27AF2B2CB362AC7BULL);
    static_assert(SET_MIN_PETROL_LEVEL_FRACTION == 0x6B5AE56CDDA2D72AULL);
    static_assert(GET_NUMBER_OF_VEHICLE_DOORS == 0x187C68171888220CULL);
    static_assert(DOES_VEHICLE_HAVE_DOOR == 0x668E1BDBC2DA5019ULL);
    static_assert(IS_VEHICLE_DOOR_DAMAGED == 0x1CCF9BB8A9653CFAULL);
    static_assert(ADD_EXPLOSION == 0x6256DACF8290A709ULL);
    static_assert(GET_PLAYER_CHARACTER_HASH == 0x6BB683FC651CCE47ULL);
    static_assert(GET_PARTNER_PLAYER_CHARACTER_HASH == 0xD619914E19AA62DDULL);
    static_assert(GET_PARTNER_PED == 0xDA47D31E9BE29968ULL);
    static_assert(CHANGE_PLAYER_TO_PED == 0x0AB768C90340657CULL);
    static_assert(IS_PROTAGONIST_PED_READY_FOR_SWITCH == 0x317FC19343F91A7BULL);
    static_assert(QUERY_PERSCHAR_INDEX_FROM_HASH == 0xCFF4391AEED220A9ULL);
    static_assert(GET_PERSCHAR_PED_INDEX == 0x9351E011CE38F58EULL);
    static_assert(IS_PERSISTENT_CHARACTER_ENTITY_READY == 0xCD0642905E055F22ULL);
    static_assert(IS_MOD_INSTALLED_ON_VEHICLE == 0x2A3EF9B7C56C783AULL);
    static_assert(GET_CURRENT_MOD_ITEM_IN_SLOT == 0x5F92584040AFFA8BULL);
    static_assert(SKIP_RADIO_FORWARD == 0x71D163DA92244226ULL);
    static_assert(CHANGE_ENTITY_RADIO_STATION == 0xBB4785FF35F169D8ULL);
    static_assert(GET_PLAYER_RADIO_STATION_HASH == 0x0329D4DB2FC4C2D5ULL);
    static_assert(PLAY_ANIMPOSTFX_STACKHASH == 0x4750A74C6472A2B3ULL);
    static_assert(STOP_ANIMPOSTFX_STACKHASH == 0x0A91EC79125A3413ULL);
    static_assert(IS_ANIMPOSTFX_STACKHASH_PLAYING == 0x651F95D81107C58AULL);
    static_assert(CLEAR_TIMECYCLE_MODIFIER == 0x29CB6E04F1C0B50DULL);
    static_assert(SET_PED_CONFIG_FLAG == 0x40BE3B9CE6EC01B3ULL);
    static_assert(GET_PED_CONFIG_FLAG == 0x376D4AEC811ACEE7ULL);
    static_assert(SET_PED_CAN_RAGDOLL == 0xA95AB1D54ED7C88FULL);
    static_assert(SET_PED_CAN_RAGDOLL_FROM_PLAYER_IMPACT == 0x16F545DA2066C11AULL);
    static_assert(SET_PED_CAN_BE_KNOCKED_OFF_VEHICLE == 0xE4B883B7859ACA96ULL);
    static_assert(CREATE_OBJECT == 0x62D7F2A8EC299D67ULL);
    static_assert(CREATE_OBJECT_NO_OFFSET == 0xB5D931480F975EE7ULL);
    static_assert(DELETE_OBJECT == 0x78DD3D9C6CE6EBD9ULL);
    static_assert(PLACE_OBJECT_ON_GROUND_PROPERLY == 0x11DF055CA757AF15ULL);
    static_assert(ATTACH_ENTITY_TO_ENTITY == 0x54F86920946442C7ULL);
    static_assert(DETACH_ENTITY == 0x4071352C9B321629ULL);
    static_assert(SET_PRESET_OUTFIT_FOR_PED == 0x047A20AA90AD25A6ULL);
    static_assert(COPY_PED_OUTFIT_TO_COLLECTION == 0xB50C7619AE6B8700ULL);
    static_assert(FORCE_APPLY_OUTFIT_AND_OV_FROM_COLL == 0xE8D8030504D180D3ULL);
    static_assert(REMOVE_OUTFIT_COLL_ITEMS_WITH_TAG == 0xE046A2B252AF148FULL);
    static_assert(SET_OUTFIT_DIRT_LEVEL == 0x93CA7214A2F6FBF2ULL);
    static_assert(SET_OUTFIT_WETNESS_LEVEL == 0xF035151831499B64ULL);
    static_assert(SET_PED_HAIR_WETNESS == 0x10128FD6A87EE4A5ULL);
    static_assert(SET_PED_SWEAT == 0xA69C82E0D84FBFA0ULL);
    static_assert(SET_PLAYER_FACIAL_MOOD == 0x59791CA11BEAE9E6ULL);
    static_assert(KNOCK_OFF_PED_PROP == 0xC99EA0B790287E95ULL);
    static_assert(RESET_ALL_PED_PROPS_VISIBILITY == 0xCAFC7CEBDD4BECF4ULL);

    // Binary-verified GTA VI 1.0.2.1 ePedScriptConfigFlags (NOT GTA V flag IDs).
    using namespace vise_menu::natives::ped_config_flag;
    static_assert(DISABLE_EXIT_THROUGH_WINDSCREEN == 6 && DISABLE_EXIT_THROUGH_WINDSCREEN != 32);
    static_assert(PREVENT_AUTO_SHUFFLE_TO_DRIVERS_SEAT == 51);
    static_assert(NO_CRITICAL_HITS == 209);
    static_assert(DROWNS_IN_WATER == 211);
    static_assert(INFINITE_STAMINA == 540);

    return true;
}

} // namespace

int main(int argc, char** argv) {
    if (!verify_hashes()) {
        return fail("joaat32 / model_hash64 verification failed");
    }

    if (argc < 2 || argv[1] == nullptr || argv[1][0] == '\0') {
        return fail("missing path to vise-menu.asi");
    }

    HMODULE mod = LoadLibraryA(argv[1]);
    if (mod == nullptr) {
        std::fprintf(stderr, "LoadLibraryA(%s) failed with error %lu\n",
                     argv[1], static_cast<unsigned long>(GetLastError()));
        return 1;
    }

    auto entry = reinterpret_cast<vise_plugin_entry_fn>(GetProcAddress(mod, "vise_plugin_init"));
    auto shutdown = reinterpret_cast<vise_plugin_shutdown_fn>(GetProcAddress(mod, "vise_plugin_shutdown"));
    if (entry == nullptr) {
        FreeLibrary(mod);
        return fail("missing vise_plugin_init export");
    }
    if (shutdown == nullptr) {
        FreeLibrary(mod);
        return fail("missing vise_plugin_shutdown export");
    }

    SmokeLogState logs{};
    {
        vise::offline::Core core(&smoke_log, &logs, false);
        vise::offline::Core::Plugin session(core);

        const auto st = session.start(entry, shutdown);
        if (st != VISE_OK) {
            FreeLibrary(mod);
            return fail("plugin start returned non-OK status");
        }
        if (session.info() == nullptr || vise::view(session.info()->name) != "vise-menu") {
            session.stop();
            FreeLibrary(mod);
            return fail("unexpected plugin metadata name");
        }

        for (int i = 0; i < 3; ++i) {
            if (core.dispatch(1.0 / 60.0) != VISE_OK) {
                session.stop();
                FreeLibrary(mod);
                return fail("core.dispatch failed during offline tick");
            }
            if (session.faulted()) {
                session.stop();
                FreeLibrary(mod);
                return fail("plugin faulted during offline tick");
            }
        }

        int visible_windows = 0;
        EnumWindows(&count_visible_process_windows, reinterpret_cast<LPARAM>(&visible_windows));
        if (visible_windows != 0) {
            session.stop();
            FreeLibrary(mod);
            return fail("overlay window popped in offline mode");
        }

        session.stop();
    }

    FreeLibrary(mod);

    if (logs.loaded_offline != 1) {
        return fail("expected offline-mode startup log");
    }
    if (logs.unloaded_cleanly != 1) {
        return fail("expected clean shutdown log");
    }

    std::puts("vise_menu_offline_smoke PASS");
    return 0;
}
