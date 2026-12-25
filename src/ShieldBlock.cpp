#include "PCH.h"
#include "ShieldBlock.h"
#include "DetourHook.h"
#include "ShieldExclusion.h"

#include <cmath>
#include <random>

#ifdef DEBUG_LOGGING
    #include <array>
    #include <atomic>
    #include <string>
#endif

namespace
{
    using GetEquippedShield_t = RE::TESObjectARMO *(RE::Actor *);
    GetEquippedShield_t *g_originalGetEquippedShield = nullptr;

    // The visible equipment is where the game itself looks for the shield, and it has a fixed size.
    RE::TESObjectARMO *FindWornGuardianShield(const RE::Actor *actor)
    {
        constexpr bool kFirstPerson = false;
        const auto &biped = actor->GetBiped1(kFirstPerson);
        if (!biped)
            return nullptr;
        for (std::size_t slot = 0; slot < RE::BIPED_OBJECTS::kEditorTotal; ++slot)
        {
            auto *item = biped->objects[slot].item;
            auto *armor = item ? item->As<RE::TESObjectARMO>() : nullptr;
            if (armor && ShieldExclusion::IsGuardianShield(armor))
                return armor;
        }
        return nullptr;
    }

    bool IsBlockingOrBashing(const RE::Actor *actor)
    {
        return actor->IsBlocking() || actor->AsActorState()->GetAttackState() == RE::ATTACK_STATE_ENUM::kBash;
    }

#ifdef DEBUG_LOGGING
    void LogAnswerChange(const RE::TESObjectARMO *guardian)
    {
        static std::atomic<RE::FormID> lastAnswer{0};
        const auto answer = guardian ? guardian->GetFormID() : 0;
        if (lastAnswer.exchange(answer) != answer)
            DEBUG_LOG("[ShieldBlock] player shield is now {:08X}", answer);
    }
#endif

#ifdef DEBUG_LOGGING
    // Temporary probe for the spec 004 tests: what the game computed for each hit.
    using ApplyDamageReduction_t = void(RE::HitData *, bool);
    ApplyDamageReduction_t *g_originalApplyDamageReduction = nullptr;

    std::string ListBlockPerks(RE::Actor *actor)
    {
        struct Perk
        {
            RE::FormID id;
            const char *name;
        };
        constexpr std::array<Perk, 9> kPerks{{{0xBCCAE, "ShieldWall1"},
                                              {0xD8C33, "QuickReflexes"},
                                              {0x58F67, "PowerBash"},
                                              {0x5F594, "DeadlyBash"},
                                              {0x58F68, "DeflectArrows"},
                                              {0x58F69, "ElementalProtection"},
                                              {0x106253, "BlockRunner"},
                                              {0x58F66, "DisarmingBash"},
                                              {0x58F6A, "ShieldCharge"}}};
        std::string names;
        for (const auto &[id, name] : kPerks)
        {
            auto *perk = RE::TESForm::LookupByID<RE::BGSPerk>(id);
            if (perk && actor->HasPerk(perk))
                names.append(names.empty() ? "" : ",").append(name);
        }
        return names.empty() ? "none" : names;
    }

    void ApplyDamageReduction(RE::HitData *hit, bool disableBlocking)
    {
        const float incoming = hit->totalDamage;
        g_originalApplyDamageReduction(hit, disableBlocking);

        using Flag = RE::HitData::Flag;
        const auto target = hit->target.get();
        const auto aggressor = hit->aggressor.get();
        const bool playerHit = target && target->IsPlayerRef();
        const bool playerAttack = aggressor && aggressor->IsPlayerRef();
        if (!playerHit && !playerAttack)
            return;
        auto *player = playerHit ? target.get() : aggressor.get();
        DEBUG_LOG("[HitProbe] {} blocked={} withWeapon={} percent={:.4f} incoming={:.2f} final={:.2f} stagger={:.2f} "
                  "power={} bash={} attack={} attackState={} predict={} weapon='{}' block={:.0f} perks={}",
                  playerHit ? "player hit" : "player attack", hit->flags.any(Flag::kBlocked),
                  hit->flags.any(Flag::kBlockWithWeapon), hit->percentBlocked, incoming, hit->totalDamage, hit->stagger,
                  hit->flags.any(Flag::kPowerAttack), hit->flags.any(Flag::kBash),
                  hit->attackData ? hit->attackData->event.c_str() : "none",
                  aggressor ? static_cast<std::uint32_t>(aggressor->AsActorState()->GetAttackState()) : 0,
                  hit->flags.any(Flag::kPredictDamage),
                  hit->weapon ? hit->weapon->GetName() : "none",
                  player->AsActorValueOwner()->GetActorValue(RE::ActorValue::kBlock), ListBlockPerks(player));
    }

    // Temporary probe for the spec 004 tests: what the perks leave of a spell that reaches the player.
    class SpellHitProbe : public RE::BSTEventSink<RE::TESHitEvent>
    {
    public:
        RE::BSEventNotifyControl ProcessEvent(const RE::TESHitEvent *event, RE::BSTEventSource<RE::TESHitEvent> *) override
        {
            auto *player = RE::PlayerCharacter::GetSingleton();
            if (!event || event->target.get() != player)
                return RE::BSEventNotifyControl::kContinue;
            auto *spell = RE::TESForm::LookupByID<RE::MagicItem>(event->source);
            if (!spell)
                return RE::BSEventNotifyControl::kContinue;

            float magnitude = 100.0f;
            RE::BGSEntryPoint::HandleEntryPoint(RE::BGSEntryPoint::ENTRY_POINT::kModIncomingSpellMagnitude,
                                                static_cast<RE::Actor *>(player), spell, &magnitude);
            DEBUG_LOG("[SpellProbe] '{}' ({:08X}) blocking={} guardian={} perks leave {:.0f}% fire={} frost={} shock={} "
                      "health={:.1f}",
                      spell->GetName(), event->source, player->IsBlocking(), FindWornGuardianShield(player) != nullptr,
                      magnitude, spell->HasKeywordString("MagicDamageFire"), spell->HasKeywordString("MagicDamageFrost"),
                      spell->HasKeywordString("MagicDamageShock"),
                      player->AsActorValueOwner()->GetActorValue(RE::ActorValue::kHealth));
            return RE::BSEventNotifyControl::kContinue;
        }
    };
#endif

    // The game asks this for block damage, stagger, bash, Block experience and impact effects. The Guardian Shield is
    // outside the shield slot, so the game would find none and use the weapon instead.
    RE::TESObjectARMO *GetEquippedShield(RE::Actor *actor)
    {
        if (auto *shield = g_originalGetEquippedShield(actor))
            return shield;
        if (!actor->IsPlayerRef())
            return nullptr;
        auto *guardian = IsBlockingOrBashing(actor) ? FindWornGuardianShield(actor) : nullptr;
#ifdef DEBUG_LOGGING
        LogAnswerChange(guardian);
#endif
        return guardian;
    }

    using AddImpact_t = RE::Projectile::ImpactData *(RE::ArrowProjectile *, RE::TESObjectREFR *, const RE::NiPoint3 &,
                                                     const RE::NiPoint3 &, RE::hkpCollidable *, std::int32_t,
                                                     std::uint32_t);
    REL::Relocation<AddImpact_t *> g_originalAddImpact;

    // Degrees between where the actor faces and where the arrow comes from: 0 is straight ahead.
    float GetIncomingAngle(const RE::Actor *actor, const RE::NiPoint3 &velocity)
    {
        const float arrowHeading = std::atan2(-velocity.x, -velocity.y);
        const float difference = std::remainder(arrowHeading - actor->GetAngleZ(), RE::NI_TWO_PI);
        return std::abs(RE::rad_to_deg(difference));
    }

    // The same cone the game uses for melee blocks.
    float GetBlockConeAngle()
    {
        constexpr float kGameDefault = 35.0f;
        auto *settings = RE::GameSettingCollection::GetSingleton();
        const auto *setting = settings ? settings->GetSetting("fCombatHitConeAngle") : nullptr;
        return setting ? setting->GetFloat() : kGameDefault;
    }

    bool RollDeflection(float chance)
    {
        thread_local std::minstd_rand generator{std::random_device{}()};
        return std::uniform_real_distribution<float>{0.0f, 100.0f}(generator) < chance;
    }

    // What the game does when an arrow touches a shield: allow the block, then let the perks deflect the arrow.
    void MarkAsShieldImpact(RE::ArrowProjectile *arrow, RE::Projectile::ImpactData *impact, RE::Actor *target)
    {
        arrow->GetProjectileRuntimeData().flags.set(RE::Projectile::Flags::kUnk27);

        float deflectChance = 0.0f;
        RE::BGSEntryPoint::HandleEntryPoint(RE::BGSEntryPoint::ENTRY_POINT::kModShieldDeflectArrowChance, target,
                                            &deflectChance);

        constexpr RE::FormID kMaterialShieldHeavy = 0x16979;
        auto *material = RE::TESForm::LookupByID<RE::BGSMaterialType>(kMaterialShieldHeavy);
        if (material)
            impact->material = material;
        const bool sticks = material && material->flags.any(RE::BGSMaterialType::FLAG::kArrowsStick);
        const bool deflected = RollDeflection(deflectChance);
        const auto result = sticks && !deflected ? RE::ImpactResult::kStick : RE::ImpactResult::kBounce;
        impact->impactResult = result;
        arrow->GetMissileRuntimeData().impactResult = result;
        DEBUG_LOG("[ShieldBlock] arrow on shield: deflect chance {:.0f}, deflected {}", deflectChance, deflected);
    }

    // The game only lets an arrow be blocked when it touches the collision of an item in the shield slot, which the
    // Guardian Shield does not have.
    RE::Projectile::ImpactData *AddArrowImpact(RE::ArrowProjectile *arrow, RE::TESObjectREFR *target,
                                               const RE::NiPoint3 &location, const RE::NiPoint3 &velocity,
                                               RE::hkpCollidable *collidable, std::int32_t a6, std::uint32_t a7)
    {
        const auto flightVelocity = arrow->GetProjectileRuntimeData().velocity;
        auto *impact = g_originalAddImpact(arrow, target, location, velocity, collidable, a6, a7);
        if (!impact || !target || !target->IsPlayerRef())
            return impact;
        if (arrow->GetProjectileRuntimeData().flags.any(RE::Projectile::Flags::kUnk27))
            return impact;

        auto *player = target->As<RE::Actor>();
        if (!player || !player->IsBlocking() || !FindWornGuardianShield(player))
            return impact;

        const float angle = GetIncomingAngle(player, flightVelocity);
        const float cone = GetBlockConeAngle();
        DEBUG_LOG("[ShieldBlock] arrow while blocking: angle {:.0f} of {:.0f}, speed {:.0f}", angle, cone,
                  flightVelocity.Length());
        if (angle <= cone)
            MarkAsShieldImpact(arrow, impact, player);
        return impact;
    }

    void InstallArrowHook()
    {
        const std::size_t addImpactIndex = REL::Module::IsVR() ? 0xBE : 0xBD;
        REL::Relocation<std::uintptr_t> vtable{RE::VTABLE_ArrowProjectile[0]};
        g_originalAddImpact = vtable.write_vfunc(addImpactIndex, &AddArrowImpact);
        spdlog::info("Arrow block hook installed.");
    }
}

void ShieldBlock::Install()
{
    if (!ShieldExclusion::HasGuardianShields())
        return;

    const REL::Relocation<GetEquippedShield_t *> target{RELOCATION_ID(37624, 38577)};
    g_originalGetEquippedShield = target.get();
    if (const auto error = AttachDetour(reinterpret_cast<PVOID *>(&g_originalGetEquippedShield),
                                      reinterpret_cast<PVOID>(&GetEquippedShield));
        error != NO_ERROR)
    {
        spdlog::error("Shield block hook failed (error {}); blocks keep using the weapon.", error);
        return;
    }
    spdlog::info("Shield block hook installed.");
    InstallArrowHook();

#ifdef DEBUG_LOGGING
    const REL::Relocation<ApplyDamageReduction_t *> probe{RELOCATION_ID(42842, 44014)};
    g_originalApplyDamageReduction = probe.get();
    const auto probeError = AttachDetour(reinterpret_cast<PVOID *>(&g_originalApplyDamageReduction),
                                       reinterpret_cast<PVOID>(&ApplyDamageReduction));
    DEBUG_LOG("[HitProbe] install error {}", probeError);
    static SpellHitProbe spellProbe;
    RE::ScriptEventSourceHolder::GetSingleton()->AddEventSink<RE::TESHitEvent>(&spellProbe);
#endif
}
