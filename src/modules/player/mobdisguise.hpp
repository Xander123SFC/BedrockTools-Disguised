#pragma once

#include "../Module.hpp"

// Client-side only: while enabled, hit a nearby mob to copy its look.
// In third person your own player model is drawn as that mob.
// Other players do not see this.
class MobDisguiseModule : public Module {
public:
    MobDisguiseModule();
    ~MobDisguiseModule() override;

    void onInit() override;
    void onEnable() override;
    void onDisable() override;
    void onFrame() override;

    void loadConfig(const nlohmann::json& j) override;
    void saveConfig(nlohmann::json& j) override;
};
