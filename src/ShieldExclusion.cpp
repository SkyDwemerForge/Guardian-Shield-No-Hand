#include "PCH.h"
#include "ShieldExclusion.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <vector>

namespace
{
    constexpr auto kGuardianPlugin = "GuardianShieldSLN.esp"sv;
    constexpr std::array<RE::FormID, 8> kGuardianLocalIDs{0x805, 0x806, 0x807, 0x808, 0x809, 0x81A, 0x81B, 0xD62};

    enum class ShieldKind
    {
        kNone,
        kCommon,
        kGuardian
    };

    struct WornShield
    {
        RE::TESObjectARMO *armor;
        RE::ExtraDataList *extraList;
    };

    // Filled once in Install, before the sink is registered; read-only afterwards.
    std::vector<RE::FormID> g_guardianIDs;
    std::atomic<RE::FormID> g_lastEquipped{0};
    // Set when the removal has to wait for a container or barter menu to close.
    std::atomic<bool> g_removalDeferred{false};

    void ResolveGuardianShields()
    {
        auto *dataHandler = RE::TESDataHandler::GetSingleton();
        if (!dataHandler)
            return;

        std::vector<RE::FormID> missing;
        for (const auto localID : kGuardianLocalIDs)
        {
            const auto *armor = dataHandler->LookupForm<RE::TESObjectARMO>(localID, kGuardianPlugin);
            if (!armor)
            {
                missing.push_back(localID);
                continue;
            }
            g_guardianIDs.push_back(armor->GetFormID());
            if (armor->IsShield())
            {
                spdlog::warn("{} (0x{:X}) still uses the shield slot; is the no-hand patch active?", armor->GetName(),
                             localID);
            }
        }

        if (g_guardianIDs.empty())
            return;
        for (const auto localID : missing)
        {
            spdlog::warn("Guardian Shield variant 0x{:X} not found in {}.", localID, kGuardianPlugin);
        }
    }

    ShieldKind Classify(const RE::TESForm *form)
    {
        const auto *armor = form ? form->As<RE::TESObjectARMO>() : nullptr;
        if (!armor)
            return ShieldKind::kNone;
        // The list comes first so that a variant left in the shield slot is still a Guardian Shield.
        if (ShieldExclusion::IsGuardianShield(armor))
            return ShieldKind::kGuardian;
        return armor->IsShield() ? ShieldKind::kCommon : ShieldKind::kNone;
    }

    std::vector<WornShield> FindWornShields(RE::PlayerCharacter *player, ShieldKind kind)
    {
        std::vector<WornShield> worn;
        const auto inventory =
            player->GetInventory([kind](const RE::TESBoundObject &object) { return Classify(&object) == kind; });
        for (const auto &[object, data] : inventory)
        {
            const auto &entry = data.second;
            if (!entry || !entry->extraLists)
                continue;
            for (auto *extraList : *entry->extraLists)
            {
                if (extraList && (extraList->HasType<RE::ExtraWorn>() || extraList->HasType<RE::ExtraWornLeft>()))
                {
                    worn.push_back({object->As<RE::TESObjectARMO>(), extraList});
                    break;
                }
            }
        }
        return worn;
    }

    void Unequip(RE::PlayerCharacter *player, const WornShield &shield)
    {
        auto *equipManager = RE::ActorEquipManager::GetSingleton();
        if (!equipManager)
            return;
        DEBUG_LOG("[ShieldExclusion] removing {} ({:08X})", shield.armor->GetName(), shield.armor->GetFormID());
        // The extra list picks the worn copy. Applied now, because queued changes would wait for menus to close,
        // and not forced, so that items the game keeps equipped stay equipped.
        constexpr bool kQueueEquip = false;
        constexpr bool kForceEquip = false;
        equipManager->UnequipObject(player, shield.armor, shield.extraList, 1, nullptr, kQueueEquip, kForceEquip);
    }

    // Unequipping can free the item's extra list, which the open menu still points to. The list must be rebuilt in
    // the same task, before the menu reads it again.
    void RefreshInventoryMenu(RE::UI *ui)
    {
        const auto menu = ui->GetMenu<RE::InventoryMenu>();
        if (auto *itemList = menu ? menu->GetRuntimeData().itemList : nullptr)
            itemList->Update();
    }

    // These menus also cache extra lists, but mix the player's items with someone else's.
    bool IsTradeMenuOpen(RE::UI *ui)
    {
        return ui->IsMenuOpen(RE::ContainerMenu::MENU_NAME) || ui->IsMenuOpen(RE::BarterMenu::MENU_NAME);
    }

    void RemoveOppositeShield(RE::FormID equippedID)
    {
        // Another shield was equipped meanwhile; its own task decides.
        if (g_lastEquipped.load() != equippedID)
            return;

        auto *player = RE::PlayerCharacter::GetSingleton();
        auto *ui = RE::UI::GetSingleton();
        const auto kind = Classify(RE::TESForm::LookupByID(equippedID));
        if (!player || !ui || kind == ShieldKind::kNone)
            return;
        if (IsTradeMenuOpen(ui))
        {
            g_removalDeferred.store(true);
            return;
        }

        const auto isEquippedShield = [equippedID](const WornShield &shield) {
            return shield.armor->GetFormID() == equippedID;
        };
        if (!std::ranges::any_of(FindWornShields(player, kind), isEquippedShield))
            return;

        const auto opposite = kind == ShieldKind::kGuardian ? ShieldKind::kCommon : ShieldKind::kGuardian;
        const auto wornOpposite = FindWornShields(player, opposite);
        if (wornOpposite.empty())
            return;
        for (const auto &shield : wornOpposite)
        {
            Unequip(player, shield);
        }
        RefreshInventoryMenu(ui);
    }

    // Equipment must not change inside an event, and menu lists may only be touched from a UI task.
    void QueueRemoval(RE::FormID equippedID)
    {
        if (const auto *tasks = SKSE::GetTaskInterface())
            tasks->AddUITask([equippedID] { RemoveOppositeShield(equippedID); });
    }

    class EquipSink final : public RE::BSTEventSink<RE::TESEquipEvent>
    {
    public:
        static EquipSink *GetSingleton()
        {
            static EquipSink singleton;
            return &singleton;
        }

        RE::BSEventNotifyControl ProcessEvent(const RE::TESEquipEvent *event,
                                              RE::BSTEventSource<RE::TESEquipEvent> *) override
        {
            if (!event || !event->equipped || !event->actor || !event->actor->IsPlayerRef())
                return RE::BSEventNotifyControl::kContinue;

            const auto formID = event->baseObject;
            const auto kind = Classify(RE::TESForm::LookupByID(formID));
            if (kind == ShieldKind::kNone)
                return RE::BSEventNotifyControl::kContinue;

            DEBUG_LOG("[ShieldExclusion] {} shield equipped ({:08X})",
                      kind == ShieldKind::kGuardian ? "guardian" : "common", formID);
            g_lastEquipped.store(formID);
            QueueRemoval(formID);
            return RE::BSEventNotifyControl::kContinue;
        }
    };

    class MenuSink final : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
    {
    public:
        static MenuSink *GetSingleton()
        {
            static MenuSink singleton;
            return &singleton;
        }

        RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent *event,
                                              RE::BSTEventSource<RE::MenuOpenCloseEvent> *) override
        {
            if (event && !event->opening &&
                (event->menuName == RE::ContainerMenu::MENU_NAME || event->menuName == RE::BarterMenu::MENU_NAME) &&
                g_removalDeferred.exchange(false))
            {
                QueueRemoval(g_lastEquipped.load());
            }
            return RE::BSEventNotifyControl::kContinue;
        }
    };
}

bool ShieldExclusion::HasGuardianShields()
{
    return !g_guardianIDs.empty();
}

bool ShieldExclusion::IsGuardianShield(const RE::TESObjectARMO *armor)
{
    return armor && std::ranges::contains(g_guardianIDs, armor->GetFormID());
}

void ShieldExclusion::Install()
{
    ResolveGuardianShields();
    if (g_guardianIDs.empty())
    {
        spdlog::info("No Guardian Shield found in {}; the plugin stays inactive.", kGuardianPlugin);
        return;
    }

    auto *events = RE::ScriptEventSourceHolder::GetSingleton();
    auto *ui = RE::UI::GetSingleton();
    if (!events || !ui)
    {
        spdlog::error("Game event sources unavailable; the plugin stays inactive.");
        return;
    }
    ui->AddEventSink<RE::MenuOpenCloseEvent>(MenuSink::GetSingleton());
    events->AddEventSink<RE::TESEquipEvent>(EquipSink::GetSingleton());
    spdlog::info("Found {} of {} Guardian Shield variants.", g_guardianIDs.size(), kGuardianLocalIDs.size());
}
