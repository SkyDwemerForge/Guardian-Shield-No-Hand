#include "PCH.h"
#include "FirstPersonShield.h"
#include "DetourHook.h"
#include "ShieldExclusion.h"

namespace
{
    using SlotMask = REX::TEnumSet<RE::BIPED_MODEL::BipedObjectSlot, std::uint32_t>;
    using InitWornArmorAddon_t = void(RE::TESObjectARMA *, RE::TESObjectARMO *, RE::BSTSmartPointer<RE::BipedAnim> *,
                                      RE::SEX);
    InitWornArmorAddon_t *g_originalInitWornArmorAddon = nullptr;

    using LoadBipedParts_t = void(RE::BipedAnim *, float, bool);
    LoadBipedParts_t *g_originalLoadBipedParts = nullptr;

    // Allows more slots in first person for the lifetime of the object.
    class FirstPersonSlotScope
    {
    public:
        FirstPersonSlotScope(RE::TESRace &race, const SlotMask &slots)
            : m_mask(race.bipedModelData.bipedObjectSlots), m_previous(m_mask)
        {
            m_mask.set(slots.get());
        }
        ~FirstPersonSlotScope() { m_mask = m_previous; }

        FirstPersonSlotScope(const FirstPersonSlotScope &) = delete;
        FirstPersonSlotScope &operator=(const FirstPersonSlotScope &) = delete;

    private:
        SlotMask &m_mask;
        SlotMask m_previous;
    };

    // The race of the player when the biped is the first person one, otherwise null.
    RE::TESRace *GetFirstPersonRace(const RE::BipedAnim *biped)
    {
        constexpr bool kFirstPerson = true;
        auto *player = RE::PlayerCharacter::GetSingleton();
        if (!player || !biped || player->GetBiped1(kFirstPerson).get() != biped)
            return nullptr;
        auto *base = player->GetActorBase();
        return base ? base->race : nullptr;
    }

    // The slots of the biped that hold a Guardian Shield.
    SlotMask GetGuardianShieldSlots(const RE::BipedAnim &biped)
    {
        SlotMask slots;
        for (std::uint32_t slot = 0; slot < RE::BIPED_OBJECTS::kEditorTotal; ++slot)
        {
            const auto *item = biped.objects[slot].item;
            const auto *armor = item ? item->As<RE::TESObjectARMO>() : nullptr;
            if (armor && ShieldExclusion::IsGuardianShield(armor))
                slots.set(static_cast<RE::BIPED_MODEL::BipedObjectSlot>(1u << slot));
        }
        return slots;
    }

#ifdef DEBUG_LOGGING
    bool HasLoadedShield(const RE::BipedAnim &biped)
    {
        return std::ranges::any_of(biped.objects, [](const RE::BIPOBJECT &object) {
            const auto *armor = object.item ? object.item->As<RE::TESObjectARMO>() : nullptr;
            return armor && ShieldExclusion::IsGuardianShield(armor) && object.partClone;
        });
    }
#endif

    // In first person the game skips armor in slots missing from the race, and only the usual shield slot is there.
    // It checks twice: when the armor is put on the body, and again when the models of the body are loaded.
    void InitWornArmorAddon(RE::TESObjectARMA *addon, RE::TESObjectARMO *armor,
                            RE::BSTSmartPointer<RE::BipedAnim> *biped, RE::SEX sex)
    {
        auto *race = armor && ShieldExclusion::IsGuardianShield(armor) && biped ? GetFirstPersonRace(biped->get()) : nullptr;
        if (!race)
            return g_originalInitWornArmorAddon(addon, armor, biped, sex);

        const FirstPersonSlotScope scope{*race, addon->bipedModelData.bipedObjectSlots};
        g_originalInitWornArmorAddon(addon, armor, biped, sex);
        DEBUG_LOG("[FirstPersonShield] {:08X} added to the first person body", armor->GetFormID());
    }

    void LoadBipedParts(RE::BipedAnim *biped, float weight, bool unknown)
    {
        auto *race = GetFirstPersonRace(biped);
        const auto slots = race ? GetGuardianShieldSlots(*biped) : SlotMask{};
        if (!slots.underlying())
            return g_originalLoadBipedParts(biped, weight, unknown);

        const FirstPersonSlotScope scope{*race, slots};
        g_originalLoadBipedParts(biped, weight, unknown);
        DEBUG_LOG("[FirstPersonShield] first person models loaded, shield present: {}", HasLoadedShield(*biped));
    }
}

void FirstPersonShield::Install()
{
    if (!ShieldExclusion::HasGuardianShields())
        return;

    // The second function is only identified on AE.
    if (!REL::Module::IsAE())
    {
        spdlog::warn("First person shield is only supported on Skyrim AE; the shield stays hidden in first person.");
        return;
    }

    const REL::Relocation<InitWornArmorAddon_t *> initWornArmorAddon{REL::ID(17759)};
    const REL::Relocation<LoadBipedParts_t *> loadBipedParts{REL::ID(15678)};
    g_originalInitWornArmorAddon = initWornArmorAddon.get();
    g_originalLoadBipedParts = loadBipedParts.get();

    auto error = AttachDetour(reinterpret_cast<PVOID *>(&g_originalInitWornArmorAddon),
                              reinterpret_cast<PVOID>(&InitWornArmorAddon));
    if (error == NO_ERROR)
        error = AttachDetour(reinterpret_cast<PVOID *>(&g_originalLoadBipedParts),
                             reinterpret_cast<PVOID>(&LoadBipedParts));
    if (error != NO_ERROR)
    {
        spdlog::error("First person hook failed (error {}); the shield stays hidden in first person.", error);
        return;
    }
    spdlog::info("First person shield hooks installed.");
}
