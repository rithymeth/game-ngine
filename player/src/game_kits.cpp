#include "aether/player/game.h"
#include "game_runtime.h"

#include "aether/core/log.h"
#include <cstring>
#include "aether/gameplay/gameplay_kit.h"
#if AETHER_KIT_INVENTORY
#include "aether/inventory/inventory_system.h"
#endif
#if AETHER_KIT_INTERACTION
#include "aether/interaction/interaction_system.h"
#endif
#if AETHER_KIT_QUESTS
#include "aether/quests/quest_system.h"
#endif
#if AETHER_KIT_INVENTORY
#include "aether/inventory/inventory_kit.h"
#endif
#if AETHER_KIT_INTERACTION
#include "aether/interaction/interaction_kit.h"
#endif
#if AETHER_KIT_QUESTS
#include "aether/quests/quests_kit.h"
#endif
#if AETHER_KIT_FORCEFIELDS
#include "aether/forcefields/forcefields_kit.h"
#endif
#if AETHER_KIT_DESTRUCTION
#include "aether/destruction/destruction_kit.h"
#endif
#if AETHER_KIT_VEHICLES
#include "aether/vehicles/vehicles_kit.h"
#endif
#if AETHER_KIT_ROPES
#include "aether/ropes/ropes_kit.h"
#endif
#if AETHER_KIT_WATER
#include "aether/water/water_kit.h"
#endif
#if AETHER_KIT_FIRE
#include "aether/fire/fire_kit.h"
#endif
#if AETHER_KIT_CHECKPOINTS
#include "aether/checkpoints/checkpoints_kit.h"
#endif
#if AETHER_KIT_SPAWNER
#include "aether/spawner/spawner_kit.h"
#endif
#if AETHER_KIT_ACHIEVEMENTS
#include "aether/achievements/achievements_kit.h"
#endif
#if AETHER_KIT_TIMEOFDAY
#include "aether/timeofday/timeofday_kit.h"
#endif
#if AETHER_KIT_WEATHER
#include "aether/weather/weather_kit.h"
#endif
#if AETHER_KIT_DIALOGUE
#include "aether/dialogue/dialogue_kit.h"
#endif
#if AETHER_KIT_LOOT
#include "aether/loot/loot_kit.h"
#endif
#if AETHER_KIT_CRAFTING
#include "aether/crafting/crafting_kit.h"
#endif

namespace aether::player {

void Game::BuildKits() {
    // Optional kit selection is kept out of the player runtime implementation. Each kit declares its own
    // dependencies and stages; the registry resolves the final install order.
    kits_.Add(gas::MakeGameplayKit(&effects_, &abilities_));
#if AETHER_KIT_INVENTORY
    kits_.Add(inv::MakeInventoryKit(&items_, &effects_));
#endif
#if AETHER_KIT_INTERACTION
    kits_.Add(interact::MakeInteractionKit());
#endif
#if AETHER_KIT_QUESTS
    kits_.Add(quest::MakeQuestsKit(&quests_, &effects_));
#endif
#if AETHER_KIT_FORCEFIELDS
    kits_.Add(ff::MakeForceFieldsKit());
#endif
#if AETHER_KIT_DESTRUCTION
    kits_.Add(destruction::MakeDestructionKit());
#endif
#if AETHER_KIT_VEHICLES
    kits_.Add(vehicles::MakeVehiclesKit());
#endif
#if AETHER_KIT_ROPES
    kits_.Add(ropes::MakeRopesKit());
#endif
#if AETHER_KIT_WATER
    kits_.Add(water::MakeWaterKit());
#endif
#if AETHER_KIT_FIRE
    kits_.Add(fire::MakeFireKit());
#endif
#if AETHER_KIT_CHECKPOINTS
    kits_.Add(chk::MakeCheckpointsKit());
#endif
#if AETHER_KIT_SPAWNER
    kits_.Add(spawn::MakeSpawnerKit());
#endif
#if AETHER_KIT_ACHIEVEMENTS
    kits_.Add(ach::MakeAchievementsKit(&achievements_));
#endif
#if AETHER_KIT_TIMEOFDAY
    kits_.Add(tod::MakeTimeOfDayKit());
#endif
#if AETHER_KIT_WEATHER
    kits_.Add(weather::MakeWeatherKit());
#endif
#if AETHER_KIT_DIALOGUE
    kits_.Add(dlg::MakeDialogueKit(&dialogues_));
#endif
#if AETHER_KIT_LOOT && AETHER_KIT_INVENTORY
    kits_.Add(loot::MakeLootKit(&loot_tables_, &items_));
#endif
#if AETHER_KIT_CRAFTING && AETHER_KIT_INVENTORY
    kits_.Add(craft::MakeCraftingKit(&recipes_, &items_));
#endif
    if (!kits_.Resolve()) {
        for (const std::string& error : kits_.Errors()) AETHER_LOG_ERROR("Player", "Kits: %s", error.c_str());
    }
}

void Game::ApplyKitStage(SystemDesc& system, const std::string& name) const {
    for (const kit::KitStage& stage : kits_.Stages()) {
        if (stage.name != name) continue;
        system.name = stage.name;
        system.after = stage.after;
        return;
    }
    AETHER_LOG_ERROR("Player", "Kits: no stage named %s", name.c_str());
}

void Game::LoadKitAssets() {
    if (kit_assets_loaded_) return;
    kit_assets_loaded_ = true;
    kit::KitAssetContext context;
    for (const GameManifest::Asset& asset : package_.Manifest().assets) {
        context.assets.push_back({asset.importer, asset.path});
    }
    context.read_content = [this](const std::string& path, std::vector<u8>& bytes, std::string* error) {
        return package_.ReadContent(path, bytes, error);
    };
    context.report = [this](const kit::KitAssetDiagnostic& diagnostic) {
        if (diagnostic.content_read_failure) {
            warnings_.push_back(diagnostic.message);
            return;
        }
        const std::string message = diagnostic.path.empty() ? diagnostic.message : diagnostic.path + ": " + diagnostic.message;
        effect_warnings_.push_back(message);
        AETHER_LOG_WARN("Player", "%s", message.c_str());
    };
    kits_.LoadAssets(context);
}

void Game::CreateKitRuntime() {
    kit::KitRuntimeContext context;
    context.world = world_.get();
    context.find_service = [this](const char* name) -> void* {
        if (std::strcmp(name, "game.effects") == 0) return runtime_->effects.get();
        if (std::strcmp(name, "game.abilities") == 0) return runtime_->abilities.get();
#if AETHER_KIT_INVENTORY
        if (std::strcmp(name, "inventory.items") == 0) return &items_;
#endif
#if AETHER_KIT_QUESTS
        if (std::strcmp(name, "quests.library") == 0) return &quests_;
        if (std::strcmp(name, "game.localization") == 0) return localization_.get();
#endif
#if AETHER_KIT_SPAWNER
        if (std::strcmp(name, "spawner.spawn") == 0) {
            spawn_function_ = [this](const std::string& prefab, const Transform& place) { return SpawnPrefab(prefab, place); };
            return &spawn_function_;
        }
#endif
#if AETHER_KIT_ACHIEVEMENTS
        if (std::strcmp(name, "achievements.library") == 0) return &achievements_;
#endif
#if AETHER_KIT_ACHIEVEMENTS || AETHER_KIT_CHECKPOINTS
        if (std::strcmp(name, "save.bag") == 0) return saves_ ? &saves_->Bag() : nullptr; // the bag a save slot writes: these kits keep their progress in it
#endif
#if AETHER_KIT_CHECKPOINTS
        if (std::strcmp(name, "checkpoints.scene") == 0) {
            scene_name_function_ = [this]() { return scene_; };
            return &scene_name_function_;
        }
#endif
#if AETHER_KIT_DIALOGUE
        if (std::strcmp(name, "dialogue.library") == 0) return &dialogues_;
#endif
#if AETHER_KIT_LOOT
        if (std::strcmp(name, "loot.tables") == 0) return &loot_tables_;
#endif
#if AETHER_KIT_CRAFTING
        if (std::strcmp(name, "crafting.recipes") == 0) return &recipes_;
#endif
        return nullptr;
    };
    runtime_->kit_runtimes = kits_.CreateRuntime(context);
}

void Game::AddInventoryStage() {
#if AETHER_KIT_INVENTORY
    inv::InventorySystem* inventory_system = runtime_ ? runtime_->kit_runtimes.Get<inv::InventorySystem>("Inventory", "InventorySystem") : nullptr;
    SystemDesc inventory = inv::MakeInventorySystem(inventory_system, [this](const inv::ItemEvent& e) {
        if (!runtime_) return;
        using Kind = inv::ItemEvent::Kind;
        // Quest objectives consume inventory events in the Quests stage, so Inventory has no direct dependency on it.
        if (kits_.Has("Quests")) runtime_->kit_events.Publish(e);
#if AETHER_GAME_SCRIPTING
        if (runtime_->scripts) {
            const f64 count = static_cast<f64>(e.count);
            switch (e.kind) {
            case Kind::Added: runtime_->scripts->SendEvent(e.entity, "OnItemAdded", {e.item, count}); break;
            case Kind::Removed: runtime_->scripts->SendEvent(e.entity, "OnItemRemoved", {e.item, count}); break;
            case Kind::Equipped: runtime_->scripts->SendEvent(e.entity, "OnItemEquipped", {e.item, e.slot}); break;
            case Kind::Unequipped: runtime_->scripts->SendEvent(e.entity, "OnItemUnequipped", {e.item, e.slot}); break;
            case Kind::Used: runtime_->scripts->SendEvent(e.entity, "OnItemUsed", {e.item}); break;
            }
        }
#endif
        if (!runtime_->blueprints) return;
        switch (e.kind) {
        case Kind::Added: {
            const bp::VmValue args[] = {e.item, e.count};
            runtime_->blueprints->VM().Dispatch(e.entity, inv::InventorySystem::kAddedEvent, args);
            break;
        }
        case Kind::Removed: {
            const bp::VmValue args[] = {e.item, e.count};
            runtime_->blueprints->VM().Dispatch(e.entity, inv::InventorySystem::kRemovedEvent, args);
            break;
        }
        case Kind::Equipped:
        case Kind::Unequipped: {
            const bp::VmValue args[] = {e.item, e.slot};
            const char* event = e.kind == Kind::Equipped ? inv::InventorySystem::kEquippedEvent : inv::InventorySystem::kUnequippedEvent;
            runtime_->blueprints->VM().Dispatch(e.entity, event, args);
            break;
        }
        case Kind::Used: {
            const bp::VmValue args[] = {e.item};
            runtime_->blueprints->VM().Dispatch(e.entity, inv::InventorySystem::kUsedEvent, args);
            break;
        }
        }
    });
    ApplyKitStage(inventory, "Player.Inventory");
    runtime_->stages[inventory.name] = std::move(inventory);
#endif
}

void Game::AddInteractionStage() {
#if AETHER_KIT_INTERACTION
    interact::InteractionSystem* interaction_system = runtime_ ? runtime_->kit_runtimes.Get<interact::InteractionSystem>("Interaction", "InteractionSystem") : nullptr;
    SystemDesc interaction = interact::MakeInteractionSystem(interaction_system, [this](const interact::InteractionEvent& e) {
        if (!runtime_) return;
        const bool succeeded = e.kind == interact::InteractionEvent::Kind::Interacted;
#if AETHER_GAME_SCRIPTING
        if (runtime_->scripts) {
            if (succeeded) runtime_->scripts->SendEvent(e.target, "OnInteract", {script::EntityRef{e.interactor}});
            else runtime_->scripts->SendEvent(e.interactor, "OnInteractFailed", {script::EntityRef{e.target}, std::string(interact::ReasonName(e.reason))});
        }
#endif
        if (!runtime_->blueprints) return;
        if (succeeded) {
            const bp::VmValue args[] = {e.interactor};
            runtime_->blueprints->VM().Dispatch(e.target, interact::InteractionSystem::kInteractEvent, args);
        } else {
            const bp::VmValue args[] = {e.target, std::string(interact::ReasonName(e.reason))};
            runtime_->blueprints->VM().Dispatch(e.interactor, interact::InteractionSystem::kFailedEvent, args);
        }
    });
    ApplyKitStage(interaction, "Player.Interaction");
    runtime_->stages[interaction.name] = std::move(interaction);
#endif
}

void Game::AddQuestsStage() {
#if AETHER_KIT_QUESTS
    quest::QuestSystem* quest_system = runtime_ ? runtime_->kit_runtimes.Get<quest::QuestSystem>("Quests", "QuestSystem") : nullptr;
    SystemDesc quests = quest::MakeQuestsSystem(quest_system, [this](quest::QuestSystem& system) {
        if (!runtime_) return;
#if AETHER_KIT_INVENTORY
        for (const inv::ItemEvent& item : runtime_->kit_events.Drain<inv::ItemEvent>()) {
            if (item.kind == inv::ItemEvent::Kind::Added || item.kind == inv::ItemEvent::Kind::Removed) {
                system.Notify(item.entity, quest::Objective::Kind::Count, item.item,
                              item.kind == inv::ItemEvent::Kind::Added ? item.count : -item.count);
            }
        }
#endif
    }, [this](const quest::QuestEvent& e) {
        if (!runtime_) return;
        using Kind = quest::QuestEvent::Kind;
#if AETHER_KIT_INVENTORY
        inv::InventorySystem* inventory = runtime_->kit_runtimes.Get<inv::InventorySystem>("Inventory", "InventorySystem");
        if (e.kind == Kind::Completed && inventory) {
            for (const quest::RewardItem& reward : e.reward_items) inventory->Add(e.entity, reward.item, reward.count);
        }
#endif
#if AETHER_GAME_SCRIPTING
        if (runtime_->scripts) {
            const f64 progress = static_cast<f64>(e.progress), required = static_cast<f64>(e.required);
            switch (e.kind) {
            case Kind::Started: runtime_->scripts->SendEvent(e.entity, "OnQuestStarted", {e.quest}); break;
            case Kind::ObjectiveProgress: runtime_->scripts->SendEvent(e.entity, "OnQuestProgress", {e.quest, e.objective, progress, required}); break;
            case Kind::ObjectiveCompleted: runtime_->scripts->SendEvent(e.entity, "OnQuestObjectiveCompleted", {e.quest, e.objective}); break;
            case Kind::Completed: runtime_->scripts->SendEvent(e.entity, "OnQuestCompleted", {e.quest}); break;
            case Kind::Failed: runtime_->scripts->SendEvent(e.entity, "OnQuestFailed", {e.quest}); break;
            case Kind::Abandoned: runtime_->scripts->SendEvent(e.entity, "OnQuestAbandoned", {e.quest}); break;
            }
        }
#endif
        if (!runtime_->blueprints) return;
        switch (e.kind) {
        case Kind::Started: {
            const bp::VmValue args[] = {e.quest};
            runtime_->blueprints->VM().Dispatch(e.entity, "Event.OnQuestStarted", args);
            break;
        }
        case Kind::ObjectiveProgress: {
            const bp::VmValue args[] = {e.quest, e.objective, e.progress, e.required};
            runtime_->blueprints->VM().Dispatch(e.entity, "Event.OnQuestProgress", args);
            break;
        }
        case Kind::Completed: {
            const bp::VmValue args[] = {e.quest};
            runtime_->blueprints->VM().Dispatch(e.entity, "Event.OnQuestCompleted", args);
            break;
        }
        case Kind::Failed: {
            const bp::VmValue args[] = {e.quest};
            runtime_->blueprints->VM().Dispatch(e.entity, "Event.OnQuestFailed", args);
            break;
        }
        case Kind::ObjectiveCompleted:
        case Kind::Abandoned: break;
        }
    });
    ApplyKitStage(quests, "Player.Quests");
    for (const char* other : {"Inventory", "Interaction"}) {
        if (kits_.Has(other)) quests.after.push_back(std::string("Player.") + other);
    }
    runtime_->stages[quests.name] = std::move(quests);
#endif
}

void Game::AddCheckpointsStage() {
#if AETHER_KIT_CHECKPOINTS
    chk::CheckpointSystem* checkpoint_system = runtime_ ? runtime_->kit_runtimes.Get<chk::CheckpointSystem>("Checkpoints", "CheckpointSystem") : nullptr;
    SystemDesc checkpoints = chk::MakeCheckpointsSystem(checkpoint_system, [this](const chk::CheckpointEvent& e) {
        if (!runtime_) return;
#if AETHER_GAME_SCRIPTING
        if (runtime_->scripts) runtime_->scripts->SendEvent(e.checkpoint, "OnCheckpoint", {script::EntityRef{e.activator}});
#endif
    });
    ApplyKitStage(checkpoints, "Player.Checkpoints");
    runtime_->stages[checkpoints.name] = std::move(checkpoints);
#endif
}

void Game::AddSpawnerStage() {
#if AETHER_KIT_SPAWNER
    spawn::SpawnerSystem* spawner_system = runtime_ ? runtime_->kit_runtimes.Get<spawn::SpawnerSystem>("Spawner", "SpawnerSystem") : nullptr;
    SystemDesc spawner = spawn::MakeSpawnerSystem(spawner_system, [this](const spawn::SpawnEvent& e) {
        if (!runtime_) return;
#if AETHER_GAME_SCRIPTING
        if (runtime_->scripts) runtime_->scripts->SendEvent(e.spawner, "OnSpawned", {script::EntityRef{e.spawned}});
#endif
    });
    ApplyKitStage(spawner, "Player.Spawner");
    runtime_->stages[spawner.name] = std::move(spawner);
#endif
}

void Game::AddTimeOfDayStage() {
#if AETHER_KIT_TIMEOFDAY
    SystemDesc time_of_day = tod::MakeTimeOfDaySystem(&clock_);
    ApplyKitStage(time_of_day, "Player.TimeOfDay");
    runtime_->stages[time_of_day.name] = std::move(time_of_day);
#endif
}

void Game::AddWeatherStage() {
#if AETHER_KIT_WEATHER
    SystemDesc weather = weather::MakeWeatherSystem(&weather_);
    ApplyKitStage(weather, "Player.Weather");
    runtime_->stages[weather.name] = std::move(weather);
#endif
}

void Game::AddFireStage() {
#if AETHER_KIT_FIRE
    fire::FireSystem* fire_system = runtime_ ? runtime_->kit_runtimes.Get<fire::FireSystem>("Fire", "FireSystem") : nullptr;
    SystemDesc fire = fire::MakeFireSystem(fire_system);
    ApplyKitStage(fire, "Player.Fire");
    runtime_->stages[fire.name] = std::move(fire);
#endif
}

} // namespace aether::player
