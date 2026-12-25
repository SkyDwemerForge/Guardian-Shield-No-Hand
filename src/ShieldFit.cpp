#include "PCH.h"
#include "ShieldFit.h"
#include "ArmSurface.h"
#include "ShieldExclusion.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <numbers>
#include <optional>
#include <thread>

namespace
{
    // How often the forearm is checked for changes.
    constexpr auto kCheckInterval = 250ms;
    // How often the plate follows the opening of the shield. At most once per frame.
    constexpr auto kPoseInterval = 15ms;

    // Nodes and values of the forearm models, made by tools/attach_shield_to_forearm.py.
    constexpr auto kPlateNode = "NiNode001";
    constexpr auto kStrapNode = "grip";
    constexpr auto kStrapBaseNode = "golden grip";
    constexpr float kMaleScale = 1.0f;
    constexpr float kFemaleScale = 0.85f;
    constexpr float kScaleTolerance = 0.01f;
    // The strap along the normal of the plate: where it meets the plate, and the inside of its highest point.
    constexpr float kStrapBase = -2.1f;
    constexpr float kStrapInnerTop = 5.87f;
    // Across the arm, from the middle to each side: the inside of the strap, and the end of its base.
    constexpr float kStrapInnerWidth = 4.1f;
    constexpr float kStrapOuterWidth = 5.16f;
    // Pose of the closed plate relative to the bone that carries the shield. The animation changes it in the game.
    const RE::NiMatrix3 kClosedPlateRotation{{0.996342f, -0.085459f, 0.0f},
                                             {-0.085456f, -0.996312f, -0.007695f},
                                             {0.000658f, 0.007667f, -0.999971f}};
    constexpr RE::NiPoint3 kMaleClosedPosition{3.585624f, -0.366383f, 4.156466f};
    constexpr RE::NiPoint3 kFemaleClosedPosition{3.937186f, -0.311011f, 3.531960f};
    // How much the plate turns from closed to open, in radians.
    constexpr float kOpeningAngle = 54.7f * std::numbers::pi_v<float> / 180.0f;
    constexpr float kMinOpeningChange = 0.001f;

    // Space left between the forearm and the shield, in game units.
    constexpr float kGap = 0.3f;
    // The back of the plate is hollow around its highest edge, so the closed plate only touches the forearm this deep.
    constexpr float kPlateHollow = 0.4f;
    constexpr float kMinPlateOffset = -6.0f;
    constexpr float kMaxClosedOffset = 3.0f;
    // Lower than the closed one, because the open plate is in front of the fingers.
    constexpr float kMaxOpenOffset = 2.0f;
    constexpr float kMinStrapScale = 0.70f;
    constexpr float kMaxStrapScale = 1.75f;
    constexpr float kMinStrapWidth = 0.65f;
    // The plate ends at 5.2. Past this, less than half of the base would be on it.
    constexpr float kMaxStrapReach = 5.5f;
    constexpr float kMaxStrapWidth = kMaxStrapReach / kStrapOuterWidth;

    // The default is the model as it was made.
    struct Fit
    {
        // How far the plate moves towards the forearm.
        float closedOffset = 0.0f;
        float openOffset = 0.0f;
        // Only for the closed plate, because the open one is in front of the hand.
        float closedTilt = 0.0f;
        float strapScale = 1.0f;
        // Across the arm: scale of the strap with its base, and how far both move to be centered on the forearm.
        float strapWidth = 1.0f;
        float strapShift = 0.0f;
    };

    // The parts of a loaded shield that the fit changes. They belong to this copy of the model only.
    struct ShieldParts
    {
        RE::NiPointer<RE::NiAVObject> root;
        RE::NiPointer<RE::NiAVObject> plate;
        RE::NiPointer<RE::NiAVObject> strap;
        RE::NiPointer<RE::NiAVObject> strapBase;
        RE::NiTransform originalStrap;
        RE::NiTransform originalStrapBase;
        float modelScale;
    };

    std::atomic<bool> g_taskPending{false};
    std::atomic<bool> g_hasFit{false};

    // The shield that is being fitted, and what the forearm had when it was measured.
    struct FittedShield
    {
        RE::NiPointer<RE::NiAVObject> model;
        // Empty when the model is not the expected one.
        std::optional<ShieldParts> parts;
        Fit fit;
        // How open the shield was when the plate was last placed. Empty when it has to be placed again.
        std::optional<float> opening;
        ArmSurface::Signature measured;
        // A change seen in the last check, not measured yet.
        std::optional<ArmSurface::Signature> changed;
    };

    // Only used in the game's main thread. Never destroyed, because the game's objects are gone when the plugin unloads.
    FittedShield &GetFittedShield()
    {
        static auto *shield = new FittedShield;
        return *shield;
    }

    RE::BSTSmartPointer<RE::BipedAnim> GetThirdPersonBody()
    {
        constexpr bool kFirstPerson = false;
        const auto *player = RE::PlayerCharacter::GetSingleton();
        return player ? player->GetBiped1(kFirstPerson) : nullptr;
    }

    RE::NiAVObject *FindShieldModel(const RE::BipedAnim &biped)
    {
        for (const auto &object : biped.objects)
        {
            const auto *armor = object.item ? object.item->As<RE::TESObjectARMO>() : nullptr;
            if (object.partClone && armor && ShieldExclusion::IsGuardianShield(armor))
                return object.partClone.get();
        }
        return nullptr;
    }

    std::optional<ShieldParts> FindParts(RE::NiAVObject &model)
    {
        auto *plate = model.GetObjectByName(kPlateNode);
        auto *strap = model.GetObjectByName(kStrapNode);
        auto *strapBase = model.GetObjectByName(kStrapBaseNode);
        if (!plate || !strap || !strapBase)
        {
            spdlog::error("Shield fit: the shield model has no node '{}'; it stays as it is.",
                          !plate ? kPlateNode : (!strap ? kStrapNode : kStrapBaseNode));
            return std::nullopt;
        }
        // The game renames the root of the model. A plate without one would hang directly from a bone of the player.
        auto *root = plate == &model ? nullptr : plate->parent;
        if (!root)
        {
            spdlog::error("Shield fit: node '{}' has no parent in the shield model; it stays as it is.", kPlateNode);
            return std::nullopt;
        }

        const float scale = plate->local.scale;
        const auto isScale = [scale](float expected) { return std::abs(scale - expected) < kScaleTolerance; };
        if (!isScale(kMaleScale) && !isScale(kFemaleScale))
        {
            spdlog::error("Shield fit: unexpected scale {} in node '{}'; the shield stays as it is.", scale, kPlateNode);
            return std::nullopt;
        }
        return ShieldParts{.root = RE::NiPointer{root},
                           .plate = RE::NiPointer{plate},
                           .strap = RE::NiPointer{strap},
                           .strapBase = RE::NiPointer{strapBase},
                           .originalStrap = strap->local,
                           .originalStrapBase = strapBase->local,
                           .modelScale = scale};
    }

    RE::NiTransform GetClosedPlate(float modelScale)
    {
        RE::NiTransform pose;
        pose.rotate = kClosedPlateRotation;
        pose.translate = modelScale < kMaleScale - kScaleTolerance ? kFemaleClosedPosition : kMaleClosedPosition;
        pose.scale = modelScale;
        return pose;
    }

    RE::NiTransform FitWidth(RE::NiTransform transform, const Fit &fit)
    {
        for (auto &value : transform.rotate.entry[1])
            value *= fit.strapWidth;
        transform.translate.y = transform.translate.y * fit.strapWidth + fit.strapShift;
        return transform;
    }

    // Always starts from the original model, so that repeated fits do not add up.
    void PlaceStrap(const ShieldParts &parts, const Fit &fit)
    {
        auto strap = FitWidth(parts.originalStrap, fit);
        for (auto &value : strap.rotate.entry[2])
            value *= fit.strapScale;
        strap.translate.z = kStrapBase + (strap.translate.z - kStrapBase) * fit.strapScale;
        parts.strap->local = strap;
        parts.strapBase->local = FitWidth(parts.originalStrapBase, fit);
    }

    // From 0, closed, to 1, open. The animation of the model is the only thing that turns the plate.
    float GetOpening(const RE::NiAVObject &plate)
    {
        const auto turn = plate.local.rotate * kClosedPlateRotation.Transpose();
        const float cosine = (turn.entry[0][0] + turn.entry[1][1] + turn.entry[2][2] - 1.0f) / 2.0f;
        return std::clamp(std::acos(std::clamp(cosine, -1.0f, 1.0f)) / kOpeningAngle, 0.0f, 1.0f);
    }

    // The root carries the animated plate, so moving it never fights with the animation.
    void PlacePlate(const ShieldParts &parts, const Fit &fit, float opening)
    {
        const float offset = std::lerp(fit.closedOffset, fit.openOffset, opening);
        const float tilt = std::lerp(fit.closedTilt, 0.0f, opening);
        const float sine = std::sin(tilt);
        const float cosine = std::cos(tilt);
        // In the space of the closed plate: turned across the arm, then moved along its new normal.
        RE::NiTransform move;
        move.rotate = RE::NiMatrix3{{cosine, 0.0f, -sine}, {0.0f, 1.0f, 0.0f}, {sine, 0.0f, cosine}};
        move.translate = RE::NiPoint3{-sine, 0.0f, cosine} * offset;

        const auto closedPlate = GetClosedPlate(parts.modelScale);
        parts.root->local = closedPlate * move * closedPlate.Invert();
    }

    void UpdatePlate()
    {
        auto &shield = GetFittedShield();
        if (!shield.parts)
            return;
        const float opening = GetOpening(*shield.parts->plate);
        if (shield.opening && std::abs(*shield.opening - opening) < kMinOpeningChange)
            return;
        shield.opening = opening;
        PlacePlate(*shield.parts, shield.fit, opening);
    }

    // How tall the inside of the strap is with a fit, along the normal of the plate.
    float GetStrapTop(const Fit &fit)
    {
        return fit.closedOffset + kStrapBase + (kStrapInnerTop - kStrapBase) * fit.strapScale;
    }

    void FitStrapWidth(const ArmSurface::Measurement &arm, Fit &fit)
    {
        if (!arm.positiveWidth.surface || !arm.negativeWidth.surface)
            return;
        const float positive = *arm.positiveWidth.surface + kGap;
        const float negative = *arm.negativeWidth.surface + kGap;
        fit.strapWidth = std::clamp((positive + negative) / 2.0f / kStrapInnerWidth, kMinStrapWidth, kMaxStrapWidth);
        const float maxShift = kMaxStrapReach - kStrapOuterWidth * fit.strapWidth;
        fit.strapShift = std::clamp((positive - negative) / 2.0f, -maxShift, maxShift);
    }

    // A side that could not be measured keeps the model as it was made.
    Fit ComputeFit(const ArmSurface::Measurement &arm)
    {
        Fit fit;
        if (!arm.plate.surface)
            return fit;
        fit.closedOffset = std::clamp(*arm.plate.surface + kPlateHollow, kMinPlateOffset, kMaxClosedOffset);
        fit.openOffset =
            std::clamp(arm.untiltedPlate.surface.value_or(*arm.plate.surface) - kGap, kMinPlateOffset, kMaxOpenOffset);
        fit.closedTilt = arm.tilt;
        FitStrapWidth(arm, fit);
        if (!arm.strap.surface)
            return fit;
        const float innerHeight = *arm.strap.surface + kGap - fit.closedOffset;
        fit.strapScale =
            std::clamp((innerHeight - kStrapBase) / (kStrapInnerTop - kStrapBase), kMinStrapScale, kMaxStrapScale);
        return fit;
    }

    void ReportFailure(const ArmSurface::Measurement &arm)
    {
        const auto report = [&arm](const ArmSurface::Side &side, std::string_view result) {
            spdlog::warn("Shield fit: forearm not measured ({} of {} required cells, {} meshes); {}.", side.cells.size(),
                         side.requiredCells, arm.meshes, result);
        };
        if (!arm.plate.surface)
            report(arm.plate, "the shield stays as it is");
        else if (!arm.strap.surface)
            report(arm.strap, "the strap keeps its height");
        else if (!arm.positiveWidth.surface || !arm.negativeWidth.surface)
            report(arm.positiveWidth.surface ? arm.negativeWidth : arm.positiveWidth, "the strap keeps its width");
    }

#ifdef DEBUG_LOGGING
    bool IsLimited(float value, float lowest, float highest)
    {
        return value <= lowest || value >= highest;
    }

    void LogFit(const RE::BipedAnim &biped, const ArmSurface::Measurement &arm, const Fit &fit, float modelScale,
                std::chrono::duration<float, std::milli> elapsed)
    {
        constexpr float kCentimetersPerUnit = 1.43f;
        const float toCentimeters = kCentimetersPerUnit * modelScale;
        const auto percentage = [](const std::vector<float> &cells, auto &&isCrossed) {
            return cells.empty() ? 0.0f
                                 : 100.0f * static_cast<float>(std::ranges::count_if(cells, isCrossed)) /
                                       static_cast<float>(cells.size());
        };
        const auto name = [&biped](RE::BIPED_OBJECT slot) {
            const auto *item = biped.objects[slot].item;
            return item ? item->GetName() : "-";
        };
        const auto *player = RE::PlayerCharacter::GetSingleton();
        const auto *base = player ? player->GetActorBase() : nullptr;
        const float strapTop = GetStrapTop(fit);
        const float plateBack = fit.closedOffset - kPlateHollow;

        spdlog::info("[ShieldFit] worn: body '{}', hands '{}', forearms '{}'; {} model, weight {:.0f}",
                     name(RE::BIPED_OBJECTS::kBody), name(RE::BIPED_OBJECTS::kHands),
                     name(RE::BIPED_OBJECTS::kForearms), modelScale < kMaleScale - kScaleTolerance ? "female" : "male",
                     base ? base->weight : -1.0f);
        spdlog::info("[ShieldFit] {} meshes, {} unknown bones, {:.2f} ms; plate {} cells, surface {:.2f}; strap {} cells, surface {:.2f}",
                     arm.meshes, arm.unknownBones, elapsed.count(), arm.plate.cells.size(), arm.plate.surface.value_or(NAN),
                     arm.strap.cells.size(), arm.strap.surface.value_or(NAN));
        spdlog::info("[ShieldFit] tilt {:.1f} degrees, offset {:.2f}{} closed and {:.2f} open, strap scale {:.2f}{}; plate gap {:.2f} cm, crossed {:.0f}%; "
                     "strap gap {:.2f} cm, crossed {:.0f}%",
                     fit.closedTilt * 180.0f / std::numbers::pi_v<float>, fit.closedOffset,
                     IsLimited(fit.closedOffset, kMinPlateOffset, kMaxClosedOffset) ? " (limited)" : "", fit.openOffset,
                     fit.strapScale, IsLimited(fit.strapScale, kMinStrapScale, kMaxStrapScale) ? " (limited)" : "",
                     (arm.plate.surface.value_or(NAN) - plateBack) * toCentimeters,
                     percentage(arm.plate.cells, [&](float height) { return height < plateBack; }),
                     (strapTop - arm.strap.surface.value_or(NAN)) * toCentimeters,
                     percentage(arm.strap.cells, [&](float height) { return height > strapTop; }));
        const float innerWidth = kStrapInnerWidth * fit.strapWidth;
        spdlog::info("[ShieldFit] width: arm {:.2f} and {:.2f} ({} and {} cells); strap width {:.2f}{}, shift {:.2f}; side gaps {:.2f} and {:.2f} cm",
                     arm.positiveWidth.surface.value_or(NAN), arm.negativeWidth.surface.value_or(NAN),
                     arm.positiveWidth.cells.size(), arm.negativeWidth.cells.size(), fit.strapWidth,
                     IsLimited(fit.strapWidth, kMinStrapWidth, kMaxStrapWidth) ? " (limited)" : "", fit.strapShift,
                     (innerWidth + fit.strapShift - arm.positiveWidth.surface.value_or(NAN)) * toCentimeters,
                     (innerWidth - fit.strapShift - arm.negativeWidth.surface.value_or(NAN)) * toCentimeters);
    }
#endif

    void FitShield(const RE::BipedAnim &biped)
    {
        auto &shield = GetFittedShield();
#ifdef DEBUG_LOGGING
        const auto start = std::chrono::steady_clock::now();
#endif
        const auto arm = ArmSurface::Measure(biped, GetClosedPlate(shield.parts->modelScale));
        shield.fit = ComputeFit(arm);
#ifdef DEBUG_LOGGING
        LogFit(biped, arm, shield.fit, shield.parts->modelScale, std::chrono::steady_clock::now() - start);
#endif
        ReportFailure(arm);
        PlaceStrap(*shield.parts, shield.fit);
        shield.opening.reset();
        g_hasFit.store(true);
    }

    void StartFitting(const RE::BipedAnim &biped, RE::NiAVObject &model)
    {
        auto &shield = GetFittedShield();
        shield.model.reset(&model);
        shield.parts = FindParts(model);
        shield.measured = ArmSurface::GetSignature(biped);
        if (shield.parts)
            FitShield(biped);
    }

    // Changing armor takes more than one step in the game, so a change is only measured when it stops changing.
    void UpdateFitting(const RE::BipedAnim &biped)
    {
        auto &shield = GetFittedShield();
        if (!shield.parts)
            return;
        auto current = ArmSurface::GetSignature(biped);
        if (current == shield.measured)
        {
            shield.changed.reset();
            return;
        }
        if (current != shield.changed)
        {
            shield.changed = std::move(current);
            return;
        }
        shield.measured = std::move(current);
        shield.changed.reset();
        FitShield(biped);
    }

    void CheckShield()
    {
        const auto biped = GetThirdPersonBody();
        auto *model = biped ? FindShieldModel(*biped) : nullptr;
        if (!model)
            ShieldFit::ReleaseReferences();
        else if (model == GetFittedShield().model.get())
            UpdateFitting(*biped);
        else
            StartFitting(*biped, *model);
    }

    void RunTask()
    {
        static auto nextCheck = std::chrono::steady_clock::time_point{};
        const auto now = std::chrono::steady_clock::now();
        if (now >= nextCheck)
        {
            nextCheck = now + kCheckInterval;
            CheckShield();
        }
        UpdatePlate();
    }

    // Only queues tasks, and never more than one. When the game stops running them, nothing else is queued.
    void QueueTasks(const SKSE::TaskInterface *tasks)
    {
        while (true)
        {
            std::this_thread::sleep_for(g_hasFit.load() ? kPoseInterval : kCheckInterval);
            if (g_taskPending.exchange(true))
                continue;
            tasks->AddTask([] {
                g_taskPending.store(false);
                RunTask();
            });
        }
    }
}

void ShieldFit::ReleaseReferences()
{
    g_hasFit.store(false);
    GetFittedShield() = {};
}

void ShieldFit::Install()
{
    if (!ShieldExclusion::HasGuardianShields())
        return;
    const auto *tasks = SKSE::GetTaskInterface();
    if (!tasks)
    {
        spdlog::error("Shield fit: SKSE task queue unavailable; the shield is not fitted to the forearm.");
        return;
    }
    // Detached, so that it never delays the end of the game.
    std::thread{QueueTasks, tasks}.detach();
    spdlog::info("Shield fit installed.");
}
