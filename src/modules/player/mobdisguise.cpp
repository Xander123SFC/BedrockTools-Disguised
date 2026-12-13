#include "mobdisguise.hpp"

#include "modules/ModuleRegistry.hpp"

#include "core/memory/Hooks.hpp"
#include "sdk/world/NearbyActors.hpp"
#include <bedrocktools/events/EventBus.hpp>
#include <bedrocktools/memory/Signatures.hpp>
#include <bedrocktools/sdk/world/Actor.hpp>
#include <pl/Logger.hpp>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

// How it works (v1, untested on 1.26.70):
//  1. Hit a nearby mob while the module is on. The hit is cancelled and that mob becomes the "model source".
//  2. In ActorRenderDispatcher::render, when the actor being drawn is the local player and the camera is in
//     third person, the actor argument is swapped for the model source. Position and rotation are left as the
//     engine passed them, so the mob is drawn where your player would be.
//  3. If the model source leaves the nearby-actor query (despawned, killed, too far), the disguise is dropped.
//
// Known limits: the mob animates from its own state, not yours; only you see it; hitting mobs is disabled
// while the module is enabled (toggle it off to fight).

namespace {

namespace bt = bedrocktools;

using RenderFn = void (*)(void*, void*, void*, void*, void*, int);
using PerspectiveFn = int (*)(void*);
using IsPlayerFn = bool (*)(void*);

// Same values the Hitbox module uses for its nearby-mob query and mob check.
constexpr int kMobActorType = 0x100;
constexpr std::uint32_t kMobCategory = 2;
constexpr float kSearchRadius = 48.0f;

MobDisguiseModule* g_module = nullptr;

RenderFn g_renderOriginal = nullptr;
PerspectiveFn g_perspectiveOriginal = nullptr;
IsPlayerFn g_isPlayer = nullptr;

bt::hooks::Handle g_renderHook = nullptr;
bt::hooks::Handle g_perspectiveHook = nullptr;

bt::events::Subscription g_tickSubscription = 0;
bt::events::Subscription g_attackSubscription = 0;

std::atomic<void*> g_localPlayer{nullptr};
std::atomic<void*> g_target{nullptr};
std::atomic<int> g_perspective{0}; // 0 = first person (assumed), anything else = third person

// Debug counters shown on screen (v2).
std::atomic<int> g_attackSeen{0};
std::atomic<int> g_perspectiveCalls{0};
std::atomic<int> g_renderAny{0};
std::atomic<int> g_renderLocal{0};
std::atomic<int> g_renderSwapped{0};
std::atomic<std::uint32_t> g_lastCategories{0};

void renderDetour(void* self, void* context, void* actor, void* position, void* rotation, int ignoreLighting) {
    if (!g_renderOriginal) return;

    g_renderAny.fetch_add(1, std::memory_order_relaxed);
    const bool isLocal = actor && actor == g_localPlayer.load(std::memory_order_acquire);
    if (isLocal) g_renderLocal.fetch_add(1, std::memory_order_relaxed);

    void* target = g_target.load(std::memory_order_acquire);
    if (target && isLocal && g_module && g_module->enabled &&
        g_perspective.load(std::memory_order_acquire) != 0) {
        actor = target;
        g_renderSwapped.fetch_add(1, std::memory_order_relaxed);
    }
    g_renderOriginal(self, context, actor, position, rotation, ignoreLighting);
}

int perspectiveDetour(void* self) {
    const int perspective = g_perspectiveOriginal ? g_perspectiveOriginal(self) : 0;
    g_perspective.store(perspective, std::memory_order_release);
    g_perspectiveCalls.fetch_add(1, std::memory_order_relaxed);
    return perspective;
}

bool targetStillNearby(bt::sdk::Actor* player, void* target) {
    const bt::sdk::NearbyActors nearby{player, {kSearchRadius, kSearchRadius, kSearchRadius}, kMobActorType};
    for (const auto& entry : nearby.entries()) {
        if (entry.actor == target) return true;
    }
    return false;
}

void onTick(bt::events::LocalPlayerTickEvent& event) {
    g_localPlayer.store(event.player, std::memory_order_release);
    if (!g_module || !g_module->enabled) return;

    void* target = g_target.load(std::memory_order_acquire);
    if (target && !targetStillNearby(event.player, target)) {
        g_target.store(nullptr, std::memory_order_release);
    }
}

void onAttack(bt::events::AttackEvent& event) {
    if (!g_module || !g_module->enabled || !event.target) return;
    g_attackSeen.fetch_add(1, std::memory_order_relaxed);
    g_lastCategories.store(event.target->categories(), std::memory_order_relaxed);
    if (g_isPlayer && g_isPlayer(event.target)) return;
    // v2 debug: no category requirement, so any non-player actor can be picked.

    // Hitting the current model source again goes back to human form.
    void* current = g_target.load(std::memory_order_acquire);
    g_target.store(current == event.target ? nullptr : event.target, std::memory_order_release);
    event.cancel();
}

void removeHooks() {
    bt::hooks::remove(g_renderHook);
    bt::hooks::remove(g_perspectiveHook);
    g_renderHook = nullptr;
    g_perspectiveHook = nullptr;
    g_renderOriginal = nullptr;
    g_perspectiveOriginal = nullptr;
}

} // namespace

MobDisguiseModule::MobDisguiseModule()
    : Module("Mob Disguise", "Hit a mob to wear its model in third person (client-side only).") {
    g_module = this;
}

MobDisguiseModule::~MobDisguiseModule() {
    onDisable();
    if (g_tickSubscription) bt::events::bus().unsubscribe(g_tickSubscription);
    if (g_attackSubscription) bt::events::bus().unsubscribe(g_attackSubscription);
    g_tickSubscription = 0;
    g_attackSubscription = 0;
    if (g_module == this) g_module = nullptr;
}

void MobDisguiseModule::onInit() {
    g_isPlayer = reinterpret_cast<IsPlayerFn>(bt::memory::resolve(bt::memory::SignatureId::ActorIsPlayer));
    bt::sdk::NearbyActors::initialize();

    if (!g_tickSubscription) {
        g_tickSubscription = bt::events::bus().subscribe<bt::events::LocalPlayerTickEvent>(onTick);
    }
    if (!g_attackSubscription) {
        g_attackSubscription = bt::events::bus().subscribe<bt::events::AttackEvent>(onAttack);
    }
}

void MobDisguiseModule::onEnable() {
    if (g_renderHook) return;

    const auto render = bt::memory::resolve(bt::memory::SignatureId::ActorRenderDispatcherRender);
    const auto perspective = bt::memory::resolve(bt::memory::SignatureId::GetPerspective);
    if (!render || !perspective) {
        pl::log::Logger::getOrCreate("BedrockTools").error(
            "Mob Disguise signatures missing: render={}, perspective={}", render, perspective);
        return;
    }

    g_renderHook = bt::hooks::install(reinterpret_cast<void*>(render), reinterpret_cast<void*>(renderDetour),
        reinterpret_cast<void**>(&g_renderOriginal));
    g_perspectiveHook = bt::hooks::install(reinterpret_cast<void*>(perspective),
        reinterpret_cast<void*>(perspectiveDetour), reinterpret_cast<void**>(&g_perspectiveOriginal));

    if (!g_renderHook || !g_perspectiveHook) {
        pl::log::Logger::getOrCreate("BedrockTools").error("Mob Disguise hook installation failed");
        removeHooks();
    }
}

void MobDisguiseModule::onDisable() {
    g_target.store(nullptr, std::memory_order_release);
    removeHooks();
}

void MobDisguiseModule::onFrame() {
    char categories[32];
    std::snprintf(categories, sizeof(categories), "0x%X", g_lastCategories.load(std::memory_order_relaxed));

    std::vector<std::string> lines = {
        "MD hits seen: " + std::to_string(g_attackSeen.load()) + "  last categories: " + categories,
        std::string("MD mob picked: ") + (g_target.load() ? "yes" : "no"),
        "MD perspective: " + std::to_string(g_perspective.load()) + " (calls " + std::to_string(g_perspectiveCalls.load()) + ")",
        "MD renders: any " + std::to_string(g_renderAny.load()) + ", local " + std::to_string(g_renderLocal.load()) +
            ", swapped " + std::to_string(g_renderSwapped.load()),
    };

    std::vector<PLModMenu_DrawCommand> commands;
    float y = 150.0f;
    for (const auto& line : lines) {
        PLModMenu_DrawCommand command = {};
        command.type = PL_DRAW_TEXT;
        command.x = -10010.0f;
        command.y = y;
        command.w = -1.0f;
        command.h = 28.0f;
        command.size = 28.0f;
        command.color = 0xFFFFFF00;
        command.text = line.c_str();
        commands.push_back(command);
        y += 34.0f;
    }
    submitDrawCommands(moduleId, commands);
}

void MobDisguiseModule::loadConfig(const nlohmann::json& j) {
    Module::loadConfig(j);
}

void MobDisguiseModule::saveConfig(nlohmann::json& j) {
    Module::saveConfig(j);
}
