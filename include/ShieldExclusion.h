#pragma once

// Keeps the player from wearing a regular shield and a Guardian Shield at the same time.
namespace ShieldExclusion
{
    // Call once, after the game data is loaded.
    void Install();

    // Both are only valid after Install.
    bool HasGuardianShields();
    bool IsGuardianShield(const RE::TESObjectARMO *armor);
}
