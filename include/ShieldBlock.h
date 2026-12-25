#pragma once

// Makes the game treat the player's blocks and bashes as shield ones while a Guardian Shield is worn.
namespace ShieldBlock
{
    // Call once, after ShieldExclusion::Install.
    void Install();
}
