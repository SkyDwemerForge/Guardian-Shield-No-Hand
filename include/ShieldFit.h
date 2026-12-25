#pragma once

// Fits the player's third person Guardian Shield to the thickness of the forearm.
namespace ShieldFit
{
    // Call once, after ShieldExclusion::Install.
    void Install();

    // Call before a save is loaded, so that no model of the old one is kept alive.
    void ReleaseReferences();
}
