#pragma once

#include <optional>
#include <string>
#include <vector>

// Measures what covers the player's left forearm: skin, sleeves and gauntlets, with body morphs already applied.
namespace ArmSurface
{
    // One side of the forearm, as distances in the space of the closed plate.
    struct Side
    {
        // Outermost distance of each cell of the measured area, sorted.
        std::vector<float> cells;
        std::size_t requiredCells = 0;
        // Without isolated spikes. Empty when there are fewer cells than required.
        std::optional<float> surface;
    };

    struct Measurement
    {
        // Angle in radians that makes the plate follow the forearm, which gets thinner towards the wrist.
        float tilt = 0.0f;
        // Heights along the normal of a plate with that tilt, which grow from the plate to the strap.
        Side plate;
        Side strap;
        // The plate side for a plate without tilt.
        Side untiltedPlate;
        // How far the forearm reaches under the strap to each side, from the middle of the plate.
        Side positiveWidth;
        Side negativeWidth;
        std::uint32_t meshes = 0;
        // Bones that could not be identified. Any of them can hide a part of the forearm.
        std::uint32_t unknownBones = 0;
    };

    // What a measurement depends on. Equal signatures give equal measurements.
    struct Signature
    {
        // Worn models and the vertices of their meshes on the arm. Held, so that a new object never reuses an address.
        std::vector<RE::NiPointer<RE::NiRefObject>> objects;
        // Which parts of those meshes the game shows.
        std::vector<bool> visibleParts;

        bool operator==(const Signature &) const = default;
    };

    // Cheap enough to be called often, because it does not read vertices.
    Signature GetSignature(const RE::BipedAnim &biped);

    // closedPlate is the pose of the closed plate relative to the bone that carries the shield.
    Measurement Measure(const RE::BipedAnim &biped, const RE::NiTransform &closedPlate);
}
