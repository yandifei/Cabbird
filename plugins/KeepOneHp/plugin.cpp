// Keep One HP -- hold monsters at one drop of HP, per category.
//
// Implementation: inject the game's own HP-lock element (LockHpElement, config
// 601500101) onto each enabled-category target. The element's Execute() calls
// AliveProperty.AddLockHpData on the target, so the lock belongs to the target
// and every damage source keeps it alive. Release tears the element down the way
// the game does when it expires -- RemoveLockHpData on the element's own lock id,
// then OnReset_Internal -- and finally frees it from AliveElementSystem, so no
// element survives to re-clamp a target that was supposed to be released.
//
// The lock band is in ten-thousandths of maximum HP. BOSS floor = 100 (1%),
// normal/special floor = 1 (one unit). No player buff, no hooks, no death
// interception -- the element is the whole mechanism.
//
// Every managed field is read through Runtime::TryField/Read, which resolves the
// offset from metadata and rejects a field that does not fit its declaring class.
// There is no hard-coded object offset left: those silently corrupt memory after
// a game update, and an unchecked one reads out of bounds on a surprise element.

#include "cabbird/plugin_support/feature_hotkeys.hpp"
#include "cabbird/plugin_support/native_runtime.hpp"

#include "cabbird/sdk/config_save_queue.hpp"
#include "cabbird/sdk/cpp.hpp"
#include "cabbird/sdk/localization.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "cabbird/sdk/services/il2cpp.h"
#include "cabbird/sdk/services/platform.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cstdint>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace cabbird::sdk;
using cabbird::plugins::native::Require;
using Object = CabbirdIl2CppObjectV1;
using Class = CabbirdIl2CppClassV1;
using Runtime = cabbird::plugins::native::Runtime;
using Clock = std::chrono::steady_clock;

constexpr auto kSettingsId = "keep-one-hp-settings";
// `enabled` is required; the rest are optional. `interval` is kept only so a
// document written by an older release (which had a refresh interval) keeps
// loading after that setting was removed from the UI.
constexpr const char* kSchema = R"({"type":"object","additionalProperties":false,"required":["enabled"],"properties":{"enabled":{"type":"boolean"},"interval":{"type":"integer","minimum":10,"maximum":5000},"boss":{"type":"boolean"},"rare":{"type":"boolean"},"normal":{"type":"boolean"},"excludeBoss":{"type":"boolean"},"onlyFlash":{"type":"boolean"},"onlyColor":{"type":"boolean"},"onlyColorful":{"type":"boolean"}}})";

// Managed identities. Only full-name/type/size validated metadata is used.
constexpr const char* kManager = "Lens.Gameplay.Modules.BigWorld.EntityManager";
constexpr const char* kHandle = "Lens.Gameplay.Modules.BigWorld.EntityHandle";
constexpr const char* kEntity = "Lens.Gameplay.Modules.BigWorld.Entity";
constexpr const char* kData = "Lens.Gameplay.Modules.BigWorld.BaseData";
constexpr const char* kAliveProperty = "Lens.Gameplay.Modules.BigWorld.AliveProperty";
constexpr const char* kElementProperty = "Lens.Gameplay.Modules.BigWorld.ElementProperty";
constexpr const char* kEntityType = "Lens.Gameplay.Modules.BigWorld.EEntityType";
constexpr const char* kCampType = "Lens.Gameplay.Modules.BigWorld.ECampType";
constexpr const char* kAliveState = "Lens.Gameplay.Modules.BigWorld.EEntityAliveState";
constexpr const char* kSpecialType = "Lens.Gameplay.Modules.BigWorld.EMonsterSpecialType";
constexpr const char* kMonsterType = "Lens.Gameplay.Modules.BigWorld.EMonsterType";
constexpr const char* kMonsters =
    "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.EntityHandle>";
constexpr const char* kInt = "System.Int32";
constexpr const char* kElementSystem = "Lens.Gameplay.Modules.BigWorld.AliveElementSystem";
constexpr const char* kElementBase = "Lens.Gameplay.Modules.BigWorld.BaseElement";
constexpr const char* kLockElement = "Lens.Gameplay.Modules.BigWorld.LockHpElement";
constexpr const char* kAddElement = "Lens.Gameplay.Modules.BigWorld.AddElementStruct";
constexpr const char* kUInt64 = "System.UInt64";

// HP lock band in ten-thousandths of the maximum HP.
constexpr std::int32_t kFloor = 1;         // normal/special: one unit
constexpr std::int32_t kBossFloor = 100;   // BOSS: 1%
constexpr std::int32_t kCeiling = 10000;
// The lock element that carries the whole mechanism.
constexpr std::int32_t kTargetLockConfigId = 601500101;
// Lifetime written into AddElementStruct.duration. DEFAULT.duration is 0, which
// makes the element reset the instant it is created, so a finite lifetime is
// required. It stays bounded so an element orphaned by a crash lapses instead of
// pinning a target forever; a normal release frees it long before that.
constexpr float kElementDuration = 3600.0f;
// Re-run the scan (and injection/removal) this often. The element is permanent,
// so this only needs to refresh newly spawned / declassified targets.
constexpr auto kPassInterval = std::chrono::milliseconds(300);
// Per-target injection cooldown so an element is never re-created every pass.
constexpr auto kInjectCooldown = std::chrono::seconds(15);
// Log-once keys carry entity ids, so an endless session would grow the set
// without bound. Past this many distinct keys it rotates.
constexpr std::size_t kLoggedKeys = 4096;

struct Settings {
    int enabled{0};   // fail-closed: a fresh install never injects on its own
    int boss{1};
    int rare{1};
    int normal{1};
    bool operator==(const Settings&) const = default;
};

enum class Category : std::int32_t { Normal, Special, Boss };

struct Rarity {
    std::int32_t normal{}, color{}, flash{}, flash_color{}, colorful{}, flash_colorful{};
};
struct State {
    std::set<std::int32_t> held;   // entity ids currently locked
    cabbird::plugins::native::Cache cache;
    bool enums_ready{};
    std::int32_t alive{};
    std::int32_t boss{};
    std::int32_t monster_boss{};
    std::set<std::int32_t> kinds;
    std::set<std::int32_t> camps;
    Rarity rarity;
};
struct PassRequest {
    State* state{};
    Settings settings{};
};

const CabbirdCoreServiceV1* g_core{};
const CabbirdUiServiceV1* g_ui{};
const CabbirdIl2CppServiceV2* g_il2cpp{};
const CabbirdConfigServiceV1* g_config{};
const CabbirdJsonServiceV1* g_json{};
const CabbirdGameLifecycleServiceV1* g_lifecycle{};
const CabbirdNotificationsServiceV1* g_notify{};
cabbird::sdk::Localizer g_text;
cabbird::sdk::ConfigSaveQueue g_save;
cabbird::plugins::FeatureHotkeys g_hotkeys;
State g_state;
std::mutex g_lock;
Settings g_settings;
Settings g_effective;
std::atomic_bool g_running{};
std::atomic<std::uint32_t> g_locked{};
std::atomic_bool g_failed{};
bool g_applied{};
bool g_reported_enabled{};
CabbirdGenerationHandleV1 g_cleanup{};
Clock::time_point g_next_pass{};
std::mutex g_status_mutex;
std::string g_status;
std::mutex g_log_mutex;
std::set<std::uint64_t> g_logged;

std::mutex g_inject_cooldown_mutex;
std::map<std::int32_t, Clock::time_point> g_inject_cooldown;

CabbirdStatusV1 Status(std::uint32_t code) { return {code, 0, {}}; }
CabbirdStatusV1 Success() { return Status(CABBIRD_STATUS_V1_OK); }
bool Succeeded(CabbirdStatusV1 s) { return s.code == CABBIRD_STATUS_V1_OK; }
// V2 admission already guarantees every entry, but the callback receives a raw
// table and dereferences it directly, so the pointers actually used are re-checked.
bool ApiReady(const CabbirdIl2CppApiV2* api) {
    return api != nullptr && api->struct_size >= sizeof(*api) && api->api_version == 2 &&
        api->v1.il2cpp_class_from_name && api->v1.il2cpp_class_get_parent &&
        api->v1.il2cpp_class_get_type && api->v1.il2cpp_class_get_field_from_name &&
        api->v1.il2cpp_field_get_type && api->v1.il2cpp_field_get_value &&
        api->v1.il2cpp_field_static_get_value && api->v1.il2cpp_field_get_flags &&
        api->v1.il2cpp_object_get_class && api->v1.il2cpp_runtime_invoke &&
        api->v1.il2cpp_class_get_method_from_name && api->v1.il2cpp_class_is_assignable_from &&
        api->il2cpp_field_get_offset && api->il2cpp_class_value_size &&
        api->il2cpp_class_instance_size &&
        api->il2cpp_class_from_type && api->il2cpp_class_is_valuetype;
}
void Publish(const char* key, const char* fallback, std::string_view detail = {}) {
    try {
        const std::string_view values[]{detail};
        auto text = g_text.Format(key, fallback, values);
        std::scoped_lock lock(g_status_mutex);
        if (g_status == text) return;
        g_status = std::move(text);
        if (g_core && g_core->log)
            g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(g_status));
    } catch (...) {}
}
std::string StatusDetail(CabbirdStatusV1 status) {
    const auto code = std::to_string(status.code);
    const std::string message = status.message.data
        ? std::string(status.message.data, status.message.size) : std::string{};
    const std::string_view values[]{code, message};
    return g_text.Format("status.detail", "code {0}: {1}", values);
}
CabbirdByteSpanV1 Bytes(std::string_view text) {
    return {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()};
}
struct JsonNode {
    CabbirdGenerationHandleV1 handle{};
    ~JsonNode() { if (handle.id && g_json) static_cast<void>(g_json->release(g_json->user, handle)); }
};
void LogOnce(std::uint64_t key, const std::string& message) {
    try {
        std::scoped_lock guard(g_log_mutex);
        if (!g_logged.insert(key).second) return;
        if (g_logged.size() > kLoggedKeys) g_logged.clear();
        if (g_core && g_core->log)
            g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(message));
    } catch (...) {}
}
void NotifyEnabled(bool enabled) {
    if (!g_notify || !g_notify->post) return;
    try {
        const auto title = g_text.Text("notify.title", "Keep One HP");
        const auto body = g_text.Text(enabled ? "notify.enabled" : "notify.disabled",
            enabled ? "Lock is on" : "Lock is off");
        CabbirdGenerationHandleV1 handle{};
        static_cast<void>(g_notify->post(g_notify->user, CABBIRD_NOTIFICATION_V1_INFO,
            StringView(title), StringView(body), 2000, &handle));
    } catch (...) {}
}

// ---------------------------------------------------------------------------
// Managed access (Game thread only, inside one with_runtime callback)
// ---------------------------------------------------------------------------

Class* ClassOf(Runtime& r, Object* object) { return r.Api().v1.il2cpp_object_get_class(object); }

Object* Property(Runtime& r, Object* object, const char* name, const char* type) {
    const std::string getter = std::string("get_") + name;
    return r.Invoke(r.Method(ClassOf(r, object), getter.c_str(), type), object);
}
template <class T>
T Get(Runtime& r, Object* object, const char* name, const char* type) {
    return r.Value<T>(Property(r, object, name, type), type);
}

Object* DataOf(Runtime& r, Object* handle) {
    if (!handle) return nullptr;
    if (!r.Value<bool>(r.Invoke(r.Method(ClassOf(r, handle), "IsValid", "System.Boolean"), handle)))
        return nullptr;
    auto* entity = r.Invoke(r.Method(ClassOf(r, handle), "get_entity", kEntity), handle);
    if (!entity) return nullptr;
    auto* data = r.Ref(entity, "data", "@ref");
    Require(!data || r.Is(data, r.Class(kData)), "entity data reference type mismatch");
    return data;
}
bool EntityDead(Runtime& r, std::int32_t entity) {
    auto value = entity;
    return r.Value<bool>(r.Invoke(
        r.Method(kManager, "IsEntityDead", "System.Boolean", {kInt}, true), nullptr, {&value}));
}
Object* AlivePropertyOf(Runtime& r, Object* data) {
    return Property(r, data, "aliveProperty", kAliveProperty);
}
Object* ElementPropertyOf(Runtime& r, Object* data) {
    return Property(r, data, "elementProperty", kElementProperty);
}

void ResolveEnums(Runtime& r, State& state) {
    if (state.enums_ready) return;
    state.alive = r.Enum(kAliveState, "Alive");
    state.boss = r.Enum(kEntityType, "KiBoBoss");
    state.monster_boss = r.Enum(kMonsterType, "BOSS");
    for (const char* name : {"Monster", "KiBoMonster", "KiBoBoss"})
        state.kinds.insert(r.Enum(kEntityType, name));
    for (const char* name : {"Monster", "Monster2"})
        state.camps.insert(r.Enum(kCampType, name));
    state.rarity.normal = r.Enum(kSpecialType, "Normal");
    state.rarity.color = r.Enum(kSpecialType, "Color");
    state.rarity.flash = r.Enum(kSpecialType, "Flash");
    state.rarity.flash_color = r.Enum(kSpecialType, "FlashAndColor");
    state.rarity.colorful = r.Enum(kSpecialType, "Colorful");
    state.rarity.flash_colorful = r.Enum(kSpecialType, "FlashAndColorful");
    state.enums_ready = true;
}

Category CategoryOf(const State& state, std::int32_t kind, std::int32_t special,
                    std::int32_t monster_type) {
    if (kind == state.boss || monster_type == state.monster_boss) return Category::Boss;
    return special == state.rarity.normal ? Category::Normal : Category::Special;
}

// Variant signals, same ones the GlobalExtermination plugin uses.
struct VariantSignals {
    std::int32_t special{};     // SpecialTypeParam (0 = Normal)
    bool flash{};
    std::int32_t colorful{};    // ColorfulId
    std::int32_t specialParam{};// SpecialParam (special colour)
};
VariantSignals ReadVariantSignals(Runtime& r, Object* data) {
    VariantSignals out{};
    // SpecialTypeParam is an enum; reading it as Int32 throws.
    try { out.special = Get<std::int32_t>(r, data, "SpecialTypeParam", kSpecialType); } catch (...) {}
    try { out.flash = Get<bool>(r, data, "IsFlash", "System.Boolean"); } catch (...) {}
    try {
        out.colorful = Get<std::int32_t>(r, data, "ColorfulId", kInt);
    } catch (...) {
        try {
            out.colorful = static_cast<std::int32_t>(
                Get<std::uint32_t>(r, data, "ColorfulId", "System.UInt32"));
        } catch (...) {}
    }
    try { out.specialParam = Get<std::int32_t>(r, data, "SpecialParam", kInt); } catch (...) {}
    return out;
}
bool LooksSpecial(const VariantSignals& s) {
    return s.special != 0 || s.flash || s.colorful > 0 || s.specialParam > 0;
}
// petId of the species. MonsterData.get_config() returns Azur.Gameplay.Table.TDEnemy.
std::int32_t PetIdOf(Runtime& r, Object* data) {
    try {
        Object* config = nullptr;
        try {
            config = r.Invoke(r.Method(ClassOf(r, data), "get_config",
                "Azur.Gameplay.Table.TDEnemy"), data);
        } catch (...) {}
        if (config == nullptr) {
            try { config = r.Invoke(r.Method(ClassOf(r, data), "get_config", "@ref"), data); }
            catch (...) {}
        }
        if (config == nullptr) {
            try { config = r.Ref(data, "config", "@ref"); } catch (...) {}
        }
        if (config == nullptr) return 0;
        auto* getter = r.Method(ClassOf(r, config), "get_petId", kInt);
        return r.Value<std::int32_t>(r.Invoke(getter, config));
    } catch (...) {}
    return 0;
}
bool IsRareSpecies(std::int32_t pet_id) { return pet_id == 500220 || pet_id == 500313; }

struct CategoryPolicy { bool enabled; std::int32_t floor; };
CategoryPolicy PolicyFor(Category category, const Settings& settings) {
    switch (category) {
        case Category::Boss:    return {settings.boss   != 0, kBossFloor};
        // "Normal Kibo" is the catch-all: it also covers special Kibo, so a user
        // who only wants "everything that is not a BOSS" needs one switch. The
        // special switch still lets them lock specials while normals stay free.
        case Category::Special: return {settings.rare != 0 || settings.normal != 0, kFloor};
        case Category::Normal:  return {settings.normal != 0, kFloor};
    }
    return {false, kFloor};
}
bool Wanted(Category category, const Settings& settings) {
    return PolicyFor(category, settings).enabled;
}
std::int32_t FloorOf(Category category) {
    return category == Category::Boss ? kBossFloor : kFloor;
}

void RemoveLock(Runtime& r, Object* property, std::int32_t id) {
    auto value = id;
    r.Invoke(r.Method(ClassOf(r, property), "RemoveLockHpData", "System.Void", {kInt}),
        property, {&value});
}

// ---------------------------------------------------------------------------
// Lock elements
//
// The element is located through the game's own element system instead of by
// walking element lists and poking object memory:
//   HasElement(handle, configId, out unique) -> present, plus the id that the
//                                               game's FreeElement takes
//   GetExistByUniqueId(unique)               -> the element instance
// Every field read goes through Runtime::TryField/Read, which resolves the offset
// from metadata and refuses a field that does not fit its declaring class.
// ---------------------------------------------------------------------------

constexpr const char* kLowPercent = "m_lowPercent";
constexpr const char* kHighPercent = "m_highPercent";
constexpr const char* kLockHpId = "m_lockHpId";

// Unique id of the target's 601500101 element, or 0 when it carries none.
bool HasElementSupported(Runtime& r) {
    return r.TryMethod(kElementSystem, "HasElement", "System.Boolean",
        {kHandle, kInt, "System.UInt64&"}, true) != nullptr;
}
std::uint64_t LockElementUnique(Runtime& r, Object* handle) {
    if (handle == nullptr) return 0;
    const auto* has = r.TryMethod(kElementSystem, "HasElement", "System.Boolean",
        {kHandle, kInt, "System.UInt64&"}, true);
    if (has == nullptr) return 0;
    std::uint64_t unique = 0;
    std::int32_t config = kTargetLockConfigId;
    if (!r.Value<bool>(r.Invoke(has, nullptr, {handle, &config, &unique}))) return 0;
    return unique;
}

Object* LockElementOf(Runtime& r, Object* elements, std::uint64_t unique) {
    if (elements == nullptr || unique == 0) return nullptr;
    const auto* by_id = r.TryMethod(ClassOf(r, elements), "GetExistByUniqueId", kElementBase,
        {kUInt64}, false);
    if (by_id == nullptr) return nullptr;
    auto id = unique;
    return r.Invoke(by_id, elements, {&id});
}

// Visits every LockHpElement the target carries. The class name filter plus the
// checked field reads in ConfigureLockElement/TeardownLockElement mean an
// unexpected element is skipped, never interpreted as one of ours.
template <class Visit>
void ForEachLockElement(Runtime& r, Object* elements, Visit&& visit) {
    if (elements == nullptr) return;
    for (const char* getter : {"get_existElements", "get_injectedElements"}) {
        Object* list = nullptr;
        try { list = r.Invoke(r.Method(ClassOf(r, elements), getter, "@ref"), elements); }
        catch (...) { continue; }
        for (auto* element : r.Items(list)) {
            if (element == nullptr) continue;
            try {
                if (r.TypeName(element).find("LockHpElement") == std::string::npos) continue;
            } catch (...) { continue; }
            visit(element);
        }
    }
}

void FreeLockElement(Runtime& r, std::uint64_t unique) {
    if (unique == 0) return;
    const auto* free_one = r.TryMethod(kElementSystem, "FreeElement", "System.Void",
        {kUInt64, kInt}, true);
    if (free_one == nullptr) return;
    auto id = unique;
    std::int32_t config = kTargetLockConfigId;
    r.Invoke(free_one, nullptr, {&id, &config});
}

// "Holding" means the target's own AliveProperty carries the floor we asked for.
bool LockEngaged(Runtime& r, Object* data, std::int32_t floor) {
    if (data == nullptr || floor <= 0) return false;
    try {
        auto* property = AlivePropertyOf(r, data);
        if (property == nullptr) return false;
        std::int32_t total = 0, bar = 0;
        try { total = Get<std::int32_t>(r, property, "lockTotalHpPercent", kInt); } catch (...) {}
        try { bar = Get<std::int32_t>(r, property, "lockHpPercent", kInt); } catch (...) {}
        return total >= floor || bar >= floor;
    } catch (...) { return false; }
}

struct Band { std::int32_t low{}, high{}; };
Band StoredBand(Runtime& r, Object* element) {
    Band band{};
    try {
        if (auto* field = r.TryField(kLockElement, kLowPercent, kInt))
            band.low = r.Read<std::int32_t>(element, field);
        if (auto* field = r.TryField(kLockElement, kHighPercent, kInt))
            band.high = r.Read<std::int32_t>(element, field);
    } catch (...) { return {}; }
    return band;
}

// Writes the floor and runs Execute() only when the stored band differs: Execute
// re-adds the lock every time, so repeating it resets the element for nothing.
void ConfigureLockElement(Runtime& r, Object* element, std::int32_t floor) {
    if (element == nullptr) return;
    const auto band = StoredBand(r, element);
    if (band.low == floor && band.high == kCeiling) return;
    std::int32_t low = floor, high = kCeiling;
    bool total = true;
    r.Invoke(r.Method(ClassOf(r, element), "SetLockPercent", "System.Void",
        {kInt, kInt, "System.Boolean"}), element, {&low, &high, &total});
    r.Invoke(r.Method(ClassOf(r, element), "Execute", "System.Void"), element);
}

// Tears one element down exactly the way the game does when it expires, then
// frees it from the element system. The lock id is read first because
// OnReset_Internal clears the field it lives in.
void TeardownLockElement(Runtime& r, Object* property, Object* element, std::uint64_t unique) {
    if (element != nullptr) {
        if (property != nullptr) {
            try {
                if (auto* field = r.TryField(kLockElement, kLockHpId, kInt)) {
                    const auto lock_id = r.Read<std::int32_t>(element, field);
                    if (lock_id > 0) RemoveLock(r, property, lock_id);
                }
            } catch (...) {}
        }
        // Reset the stored floor so a later Execute cannot re-clamp the target.
        try {
            std::int32_t low = 0, high = kCeiling;
            bool total = true;
            r.Invoke(r.Method(ClassOf(r, element), "SetLockPercent", "System.Void",
                {kInt, kInt, "System.Boolean"}), element, {&low, &high, &total});
        } catch (...) {}
        try {
            r.Invoke(r.Method(ClassOf(r, element), "OnReset_Internal", "System.Void"), element);
        } catch (...) {}
    }
    try { FreeLockElement(r, unique); } catch (...) {}
}

// Remove every 601500101 lock from ONE target.
void ReleaseTargetLock(Runtime& r, Object* handle, Object* data, std::int32_t entity) {
    try {
        auto* property = AlivePropertyOf(r, data);
        auto* elements = ElementPropertyOf(r, data);
        const auto unique = LockElementUnique(r, handle);
        if (unique != 0) {
            // Freeing an element invalidates the instance, so the sweep below
            // must not also touch it: tear down through the id and stop there.
            if (auto* element = LockElementOf(r, elements, unique))
                TeardownLockElement(r, property, element, unique);
            else
                FreeLockElement(r, unique);
        } else if (!HasElementSupported(r)) {
            // HasElement is not present on every build, so fall back to the
            // target's own element lists. OnReset_Internal is the game's expiry
            // path: it drops the lock id and clears the band.
            ForEachLockElement(r, elements, [&](Object* element) {
                try { TeardownLockElement(r, property, element, 0); } catch (...) {}
            });
        }
        // The config-scoped free is the game's release path for the player; on a
        // monster the element teardown above is what actually unlocks.
        try {
            const auto* release = r.TryMethod(kElementSystem, "FreeElementByConfigID",
                "System.Void", {kInt, kInt}, true);
            if (release != nullptr) {
                std::int32_t config = kTargetLockConfigId, who = entity;
                r.Invoke(release, nullptr, {&config, &who});
            }
        } catch (...) {}
    } catch (...) {}
}

bool InjectCooldownOk(std::int32_t entity) {
    const auto now = Clock::now();
    std::scoped_lock guard(g_inject_cooldown_mutex);
    // Evict only what has expired: clearing the whole table let every target
    // re-inject at once and left entries for entities that no longer exist.
    for (auto it = g_inject_cooldown.begin(); it != g_inject_cooldown.end();) {
        if (now - it->second >= kInjectCooldown) it = g_inject_cooldown.erase(it);
        else ++it;
    }
    auto& last = g_inject_cooldown[entity];
    if (last != Clock::time_point{} && now - last < kInjectCooldown) return false;
    last = now;
    return true;
}

// Injects 601500101 onto `entity` through the game's own element system.
void InjectLockElement(Runtime& r, std::int32_t entity) {
    const auto& api = r.Api();
    auto* elementClass = r.Class(kAddElement);
    auto* verifyClass = r.Class("CustomBattleVerifyInfo");
    if (elementClass == nullptr || verifyClass == nullptr) return;
    std::uint32_t alignment{};
    const auto elementSize = api.il2cpp_class_value_size(elementClass, &alignment);
    const auto verifySize = api.il2cpp_class_value_size(verifyClass, &alignment);
    if (elementSize <= 0 || elementSize > 0x400) return;
    auto* defaults = api.v1.il2cpp_class_get_field_from_name(elementClass, "DEFAULT");
    auto* verifyNull = api.v1.il2cpp_class_get_field_from_name(verifyClass, "s_null");
    if (defaults == nullptr || verifyNull == nullptr) return;
    std::vector<std::uint8_t> element(static_cast<std::size_t>(elementSize), 0);
    std::vector<std::uint8_t> verify(
        static_cast<std::size_t>(verifySize > 0 ? verifySize : 1), 0);
    api.v1.il2cpp_field_static_get_value(defaults, element.data());
    if (verifySize > 0) api.v1.il2cpp_field_static_get_value(verifyNull, verify.data());
    // DEFAULT.duration is 0, which makes the element reset on creation. A static
    // value-type field is copied without the object header, so the by-value
    // offset is the metadata offset minus one header (two pointers).
    if (auto* duration = r.TryField(kAddElement, "duration", "System.Single")) {
        const auto offset = api.il2cpp_field_get_offset(duration);
        constexpr std::size_t kHeader = 2 * sizeof(void*);
        if (offset >= kHeader && offset - kHeader + sizeof(float) <= element.size()) {
            float bounded = kElementDuration;
            std::memcpy(element.data() + (offset - kHeader), &bounded, sizeof(bounded));
        }
    }
    const auto* inject = r.TryMethod(kElementSystem, "InjectElement", "System.Void",
        {kInt, kInt, kInt, kInt, kAddElement, "CustomBattleVerifyInfo",
         "System.Collections.Generic.List<Protocal.Cs.AttributeEntry>", kInt,
         "System.Collections.Generic.List<Protocal.Cs.BattleLinkNode>", kInt,
         kUInt64, kInt}, true);
    if (inject == nullptr) return;
    std::int32_t config = kTargetLockConfigId;
    std::int32_t zero = 0;
    std::int32_t who = entity;
    std::uint64_t generation = 0;
    void* args[12] = {&config, &zero, &who, &who, element.data(), verify.data(), nullptr,
                      &zero, nullptr, &zero, &generation, &zero};
    r.Invoke(inject, nullptr, std::span<void* const>(args, 12));
    LogOnce((static_cast<std::uint64_t>(entity) << 8) | 21,
        "targetLock injected: entity=" + std::to_string(entity) +
            " cfg=" + std::to_string(config));
}

// Injects (once) and configures the lock. Returns true only when the target is
// actually holding, so a failed injection never counts as a locked target.
bool ApplyTargetLock(Runtime& r, Object* handle, Object* data, std::int32_t entity,
                     Category category) {
    const auto floor = FloorOf(category);
    auto* elements = ElementPropertyOf(r, data);
    if (elements == nullptr) return false;
    // Fast path: the target already carries the floor we want.
    if (LockEngaged(r, data, floor)) return true;
    const auto configure = [&] {
        const auto unique = LockElementUnique(r, handle);
        if (unique != 0) {
            ConfigureLockElement(r, LockElementOf(r, elements, unique), floor);
            return;
        }
        // Only sweep when the element id cannot be queried at all; otherwise a
        // miss means "not there yet" and a foreign element must not be touched.
        if (!HasElementSupported(r)) {
            ForEachLockElement(r, elements, [&](Object* element) {
                try { ConfigureLockElement(r, element, floor); } catch (...) {}
            });
        }
    };
    configure();
    if (LockEngaged(r, data, floor)) return true;
    // Nothing is holding: either the element was never injected or it is spent.
    // Clear whatever is there and inject again, rate-limited per target.
    if (!InjectCooldownOk(entity)) return false;
    const auto stale = LockElementUnique(r, handle);
    auto* property = AlivePropertyOf(r, data);
    if (stale != 0) {
        if (auto* element = LockElementOf(r, elements, stale))
            TeardownLockElement(r, property, element, stale);
    } else if (!HasElementSupported(r)) {
        ForEachLockElement(r, elements, [&](Object* element) {
            try { TeardownLockElement(r, property, element, 0); } catch (...) {}
        });
    }
    InjectLockElement(r, entity);
    configure();
    return LockEngaged(r, data, floor);
}

CabbirdStatusV1 CABBIRD_CALL LockPass(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& request = *static_cast<PassRequest*>(raw);
    auto& state = *request.state;
    const auto settings = request.settings;
    try {
        if (!ApiReady(api))
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        Runtime r(*api, &state.cache);
        ResolveEnums(r, state);

        // Scan: GetAllMonsters + GetKiBoEntityList + GetKiBoBoss, dedup by entityId.
        std::vector<Object*> handles;
        try {
            auto* list = r.Invoke(r.Method(kManager, "GetAllMonsters", kMonsters, {}, true));
            for (auto* h : r.Items(list)) handles.push_back(h);
        } catch (...) {}
        try {
            auto* kibo = r.Invoke(r.Method(kManager, "GetKiBoEntityList", kMonsters, {}, true));
            std::set<std::int32_t> known;
            for (auto* h : handles) {
                auto* dd = DataOf(r, h);
                if (!dd) continue;
                try { known.insert(Get<std::int32_t>(r, dd, "entityId", kInt)); } catch (...) {}
            }
            for (auto* h : r.Items(kibo)) {
                auto* dd = DataOf(r, h);
                if (!dd) continue;
                std::int32_t id = 0;
                try { id = Get<std::int32_t>(r, dd, "entityId", kInt); } catch (...) {}
                if (id <= 0 || known.count(id) != 0) continue;
                handles.push_back(h);
                known.insert(id);
            }
        } catch (...) {}
        try {
            auto* bossHandle = r.Invoke(r.Method(kManager, "GetKiBoBoss", kHandle, {}, true));
            if (bossHandle) {
                auto* bd = DataOf(r, bossHandle);
                const auto bid = bd ? Get<std::int32_t>(r, bd, "entityId", kInt) : 0;
                bool duplicate = false;
                if (bid > 0) {
                    for (auto* h : handles) {
                        auto* dd = DataOf(r, h);
                        if (dd && Get<std::int32_t>(r, dd, "entityId", kInt) == bid) {
                            duplicate = true; break;
                        }
                    }
                }
                if (!duplicate) handles.push_back(bossHandle);
            }
        } catch (...) {}

        std::set<std::int32_t> live;
        for (auto* handle : handles) {
            try {
                auto* data = DataOf(r, handle);
                if (!data) continue;
                const auto kind = Get<std::int32_t>(r, data, "entityType", kEntityType);
                std::int32_t monster_type{};
                try { monster_type = Get<std::int32_t>(r, data, "monsterType", kMonsterType); } catch (...) {}
                const bool is_boss = monster_type == state.monster_boss;
                const auto early_pet = PetIdOf(r, data);
                const bool rare_species = IsRareSpecies(early_pet);
                const auto entity = Get<std::int32_t>(r, data, "entityId", kInt);

                // kind filter (boss and rare species bypass)
                if (!is_boss && !rare_species && state.kinds.count(kind) == 0) continue;
                const auto camp = Get<std::int32_t>(r, data, "campType", kCampType);
                const auto alive_state = Get<std::int32_t>(r, data, "aliveState", kAliveState);
                if (state.camps.count(camp) == 0 && !rare_species) continue;
                if (alive_state != state.alive) continue;

                // Classify. A missing SpecialTypeParam must not drop the target:
                // BOSS and rare species do not carry the variant flags at all, and
                // the old fail-closed skip silently ignored them.
                const auto signals = ReadVariantSignals(r, data);
                auto category = CategoryOf(state, kind, signals.special, monster_type);
                if (category == Category::Normal && (LooksSpecial(signals) || rare_species))
                    category = Category::Special;

                if (!Wanted(category, settings)) {
                    ReleaseTargetLock(r, handle, data, entity);
                    LogOnce((static_cast<std::uint64_t>(entity) << 8) | 19,
                        "lock released (category disabled): entity=" + std::to_string(entity));
                    continue;
                }
                if (entity <= 0 || EntityDead(r, entity)) continue;
                if (ApplyTargetLock(r, handle, data, entity, category)) {
                    LogOnce((static_cast<std::uint64_t>(entity) << 8) | 2,
                        "target acquired: entity=" + std::to_string(entity) +
                            " cat=" + std::to_string(static_cast<int>(category)));
                    live.insert(entity);
                }
            } catch (...) {}
        }

        // Targets that left the list but stay locked: unlock (ReleaseTargetLock is
        // idempotent and harmless if the entity is already gone).
        for (const auto entity : state.held) {
            if (live.count(entity)) continue;
            try {
                auto id = entity;
                auto* handle = r.Invoke(r.Method(kManager, "GetEntity", kHandle, {kInt}, true),
                    nullptr, {&id});
                auto* data = DataOf(r, handle);
                if (data) {
                    ReleaseTargetLock(r, handle, data, entity);
                    LogOnce((static_cast<std::uint64_t>(entity) << 8) | 19,
                        "lock released (stale): entity=" + std::to_string(entity));
                }
            } catch (...) {}
        }
        state.held = std::move(live);
        g_locked.store(static_cast<std::uint32_t>(state.held.size()), std::memory_order_relaxed);
        g_failed.store(false, std::memory_order_relaxed);
        return Success();
    } catch (const std::exception& error) {
        g_failed.store(true, std::memory_order_relaxed);
        try { Publish("status.failed", "Lock pass failed: {0}", error.what()); } catch (...) {}
        return Status(CABBIRD_STATUS_V1_FAILED);
    } catch (...) {
        g_failed.store(true, std::memory_order_relaxed);
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

CabbirdStatusV1 CABBIRD_CALL ReleaseAll(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& state = *static_cast<State*>(raw);
    try {
        if (!ApiReady(api))
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        Runtime r(*api, &state.cache);
        for (const auto entity : state.held) {
            try {
                auto id = entity;
                auto* handle = r.Invoke(r.Method(kManager, "GetEntity", kHandle, {kInt}, true),
                    nullptr, {&id});
                auto* data = DataOf(r, handle);
                // ReleaseTargetLock owns the single config-scoped free; calling it
                // here as well used to run FreeElementByConfigID twice per target.
                if (data) ReleaseTargetLock(r, handle, data, id);
            } catch (...) {}
        }
        state.held.clear();
        g_locked.store(0, std::memory_order_relaxed);
        g_failed.store(false, std::memory_order_relaxed);
        if (g_core && g_core->log)
            g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                StringView("releaseAll done: locks removed from every guarded target"));
        return Success();
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

// ---------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------

const char* Toggle(bool value) { return value ? "true" : "false"; }
// The caller holds g_lock.
void PersistLocked() {
    const std::string document =
        std::string("{\"enabled\":") + Toggle(g_settings.enabled != 0) +
        ",\"boss\":" + Toggle(g_settings.boss != 0) +
        ",\"rare\":" + Toggle(g_settings.rare != 0) +
        ",\"normal\":" + Toggle(g_settings.normal != 0) + "}";
    if (!g_save.Queue(document))
        Publish("settings.queue-failed", "Settings could not be queued for saving.");
}
void Persist() {
    std::scoped_lock guard(g_lock);
    PersistLocked();
}

void RestoreSettings() {
    std::size_t size{};
    std::uint32_t version{};
    auto status = g_config->read(g_config->user, StringView(kSettingsId), &version, {}, &size);
    if (status.code == CABBIRD_STATUS_V1_NOT_FOUND) return;
    if ((status.code != CABBIRD_STATUS_V1_OK && status.code != CABBIRD_STATUS_V1_BUFFER_TOO_SMALL) ||
        version != 1 || size == 0 || size > 4096)
        throw std::runtime_error(StatusDetail(status));
    std::vector<std::uint8_t> bytes(size);
    status = g_config->read(g_config->user, StringView(kSettingsId), &version,
        {bytes.data(), bytes.size()}, &size);
    if (status.code != CABBIRD_STATUS_V1_OK || version != 1 || size > bytes.size())
        throw std::runtime_error(StatusDetail(status));
    JsonNode document;
    status = g_json->parse(g_json->user, {reinterpret_cast<const char*>(bytes.data()), size}, &document.handle);
    if (status.code != CABBIRD_STATUS_V1_OK) throw std::runtime_error(StatusDetail(status));

    Settings restored;
    const auto boolean = [&](const char* key, int& target, bool required) {
        JsonNode node;
        const auto found = g_json->object_find(g_json->user, document.handle, StringView(key), &node.handle);
        if (found.code == CABBIRD_STATUS_V1_NOT_FOUND) {
            if (required) throw std::runtime_error("missing required setting");
            return;
        }
        std::int32_t value{};
        if (found.code != CABBIRD_STATUS_V1_OK ||
            g_json->boolean_value(g_json->user, node.handle, &value).code != CABBIRD_STATUS_V1_OK)
            throw std::runtime_error("boolean setting failed the registered contract");
        target = value != 0 ? 1 : 0;
    };
    boolean("enabled", restored.enabled, true);
    boolean("boss", restored.boss, false);
    boolean("rare", restored.rare, false);
    boolean("normal", restored.normal, false);
    std::scoped_lock guard(g_lock);
    g_settings = restored;
    g_effective = restored;
}

// ---------------------------------------------------------------------------
// Plugin entry points
// ---------------------------------------------------------------------------

CabbirdStatusV1 BindHotkeys(const CabbirdHostApiV1* host) {
    const auto toggle = [](const char* id, const char* key, const char* english, int Settings::* member) {
        return cabbird::plugins::FeatureHotkeys::Entry{id, key, english,
            [member] {
                std::scoped_lock guard(g_lock);
                return bool(g_effective.*member);
            },
            [member](bool value, bool transient) {
                std::scoped_lock guard(g_lock);
                g_effective.*member = value ? 1 : 0;
                if (transient || g_settings.*member == (value ? 1 : 0)) return;
                g_settings.*member = value ? 1 : 0;
                PersistLocked();
            },
            {}};
    };
    return g_hotkeys.Bind(host, g_text,
        {toggle("enable", "hotkeys.toggle", "Toggle the 1 HP lock", &Settings::enabled)});
}

CabbirdStatusV1 CABBIRD_CALL StopCleanup(void* raw) {
    auto& state = *static_cast<State*>(raw);
    try {
        bool ok = g_hotkeys.ReleaseHolds();
        if (!Succeeded(g_il2cpp->with_runtime_v2(g_il2cpp->user, ReleaseAll, &state))) ok = false;
        state.held.clear();
        g_locked.store(0, std::memory_order_relaxed);
        return ok ? Success() : Status(CABBIRD_STATUS_V1_FAILED);
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** context) {
    if (!host || !context) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *context = nullptr;
    try {
        const Host services(host);
        g_core = services.Query<CabbirdCoreServiceV1>(CABBIRD_CORE_SERVICE_V1_ID).get();
        g_ui = services.Query<CabbirdUiServiceV1>(CABBIRD_UI_SERVICE_V1_ID).get();
        g_config = services.Query<CabbirdConfigServiceV1>(CABBIRD_CONFIG_SERVICE_V1_ID).get();
        g_json = services.Query<CabbirdJsonServiceV1>(CABBIRD_JSON_SERVICE_V1_ID).get();
        g_notify = services.Query<CabbirdNotificationsServiceV1>(CABBIRD_NOTIFICATIONS_SERVICE_V1_ID).get();
        g_lifecycle = services.Query<CabbirdGameLifecycleServiceV1>(CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID).get();
        const auto il2cpp = Host(host).Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V2_ID, 2);
        g_il2cpp = il2cpp && il2cpp->struct_size >= sizeof(CabbirdIl2CppServiceV2) ? il2cpp.get() : nullptr;
        if (!g_core || g_core->struct_size < sizeof(*g_core) || !g_core->log ||
            !g_ui || g_ui->struct_size < sizeof(*g_ui) || !g_ui->begin_window || !g_ui->end_window ||
            !g_ui->checkbox || !g_ui->text ||
            !g_config || g_config->struct_size < sizeof(*g_config) || !g_config->register_schema ||
            !g_config->read || !g_config->write_atomic ||
            !g_json || g_json->struct_size < sizeof(*g_json) || !g_json->parse || !g_json->release ||
            !g_json->object_find || !g_json->boolean_value ||
            !g_lifecycle || g_lifecycle->struct_size < sizeof(*g_lifecycle) ||
            !g_lifecycle->register_stop_cleanup || !g_lifecycle->unregister_stop_cleanup ||
            !g_il2cpp || g_il2cpp->struct_size < sizeof(*g_il2cpp) || !g_il2cpp->with_runtime_v2)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        g_text = cabbird::sdk::Localizer(host);
        g_save.Bind(host, g_config, kSettingsId, 1);
        g_state = {};
        {
            std::scoped_lock guard(g_lock);
            g_settings = {};
            g_effective = {};
        }
        g_locked.store(0);
        g_failed.store(false);
        g_applied = false;
        g_reported_enabled = false;
        g_next_pass = {};
        g_status.clear();
        {
            std::scoped_lock guard(g_log_mutex);
            g_logged.clear();
        }
        {
            std::scoped_lock guard(g_inject_cooldown_mutex);
            g_inject_cooldown.clear();
        }
        CabbirdGenerationHandleV1 registration{};
        auto status = g_config->register_schema(g_config->user, StringView(kSettingsId), 1,
            Bytes(kSchema), &registration);
        if (status.code != CABBIRD_STATUS_V1_OK) return status;
        try { RestoreSettings(); }
        catch (const std::exception& error) {
            Publish("settings.restore-failed", "Saved settings could not be restored: {0}", error.what());
        }
        status = BindHotkeys(host);
        if (status.code != CABBIRD_STATUS_V1_OK) return status;
        status = g_lifecycle->register_stop_cleanup(g_lifecycle->user, StopCleanup, &g_state, &g_cleanup);
        if (!Succeeded(status)) return status;
        *context = &g_state;
        return Success();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 CABBIRD_CALL Start(void*) {
    g_running.store(true);
    g_next_pass = {};
    return Success();
}

CabbirdStatusV1 CABBIRD_CALL Stop(void*, std::uint32_t) {
    try {
        g_running.store(false);
        {
            std::scoped_lock guard(g_lock);
            g_settings.enabled = 0;
            g_effective = g_settings;
        }
        g_applied = false;
        bool ok = true;
        if (g_lifecycle != nullptr && g_cleanup.id) {
            const auto status = g_lifecycle->unregister_stop_cleanup(g_lifecycle->user, g_cleanup);
            if (Succeeded(status) || status.code == CABBIRD_STATUS_V1_NOT_FOUND) g_cleanup = {};
            else ok = false;
        }
        if (!g_hotkeys.Stop()) ok = false;
        if (!g_save.Flush()) ok = false;
        // Read the atomic counter: g_state.held belongs to the game thread.
        if (g_locked.load(std::memory_order_relaxed) != 0) ok = false;
        return ok ? Success() : Status(CABBIRD_STATUS_V1_FAILED);
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

void CABBIRD_CALL Unload(void*) {
    try {
        g_save.Reset();
        g_core = nullptr; g_ui = nullptr; g_il2cpp = nullptr; g_config = nullptr; g_json = nullptr;
        g_notify = nullptr;
        g_text = {};
        g_status.clear();
        g_state = {};
        {
            std::scoped_lock guard(g_log_mutex);
            g_logged.clear();
        }
        {
            std::scoped_lock guard(g_inject_cooldown_mutex);
            g_inject_cooldown.clear();
        }
    } catch (...) {}
}

void CABBIRD_CALL Update(void*, double) {
    try {
        if (!g_running.load()) return;
        {
            std::scoped_lock guard(g_lock);
            g_effective = g_settings;
        }
        g_hotkeys.Update();
        Settings effective;
        {
            std::scoped_lock guard(g_lock);
            effective = g_effective;
        }
        if (effective.enabled != (g_reported_enabled ? 1 : 0)) {
            g_reported_enabled = effective.enabled != 0;
            NotifyEnabled(g_reported_enabled);
        }
        if (!effective.enabled) {
            if (g_applied) {
                g_applied = false;
                g_next_pass = {};
                static_cast<void>(g_il2cpp->with_runtime_v2(g_il2cpp->user, ReleaseAll, &g_state));
            }
            return;
        }
        g_applied = true;
        const auto now = Clock::now();
        if (now < g_next_pass) return;
        g_next_pass = now + kPassInterval;
        PassRequest request{&g_state, effective};
        static_cast<void>(g_il2cpp->with_runtime_v2(g_il2cpp->user, LockPass, &request));
    } catch (...) {}
}

void CABBIRD_CALL Draw(void*, const CabbirdUiServiceV1* ui) {
    try {
        if (!ui || ui->struct_size < sizeof(*ui) || !ui->begin_window || !ui->end_window ||
            !ui->checkbox || !ui->text || !g_running.load())
            return;
        const auto title = g_text.Label("window.title", "Keep One HP", "keep-one-hp");
        int open = 1;
        const cabbird::sdk::UiWindow window(ui, title, &open);
        if (!window) {
            g_hotkeys.CancelCapture();
            return;
        }
        Settings edited;
        {
            std::scoped_lock guard(g_lock);
            edited = g_settings;
        }
        const auto previous = edited;
        const auto toggle = [&](const char* key, const char* fallback, int& value, const char* id) {
            int state = value != 0 ? 1 : 0;
            const auto text = g_text.Text(key, fallback) + "###" + id;
            if (ui->checkbox(ui->user, StringView(text), &state)) value = state != 0 ? 1 : 0;
        };
        toggle("settings.enabled", "Enabled", edited.enabled, "keep-one-hp-enabled");
        toggle("settings.boss", "BOSS lock 1%", edited.boss, "keep-one-hp-boss");
        toggle("settings.rare", "Special Kibo lock at 1 HP (rare / flash / color / starry)",
            edited.rare, "keep-one-hp-rare");
        toggle("settings.normal", "Normal Kibo lock at 1 HP (includes special Kibo)",
            edited.normal, "keep-one-hp-normal");

        const std::string locked_text = std::to_string(g_locked.load());
        const std::string_view locked_values[]{locked_text};
        const auto locked = g_text.Format("status.locked", "Locked monsters: {0}", locked_values);
        ui->text(ui->user, StringView(locked));
        if (g_failed.load()) {
            const auto failed = g_text.Text("status.failed-hint", "Lock pass failed, see the log");
            ui->text(ui->user, StringView(failed));
        }
        if (!(previous == edited)) {
            {
                std::scoped_lock guard(g_lock);
                g_settings = edited;
                g_effective = edited;
            }
            Persist();
        }
        g_hotkeys.Draw(ui);
    } catch (...) {}
}
} // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* descriptor) {
    if (!descriptor || descriptor->struct_size < sizeof(*descriptor))
        return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {}};
    *descriptor = {sizeof(*descriptor), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
        StringView("laoyb114514.keep-one-hp"), StringView("Keep One HP"), StringView("laoyb114514 / yandifei"),
        StringView("1.0.0"), Load, Start, Stop, Unload, Update, Draw};
    return Success();
}
