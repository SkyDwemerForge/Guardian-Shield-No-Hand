#include "PCH.h"
#include "ShieldModels.h"
#include "ShieldExclusion.h"

#include <algorithm>
#include <format>
#include <set>
#include <string>

namespace
{
    constexpr auto kExtension = ".nif"sv;

    // The forearm model that sits next to the original one, or empty when it is not installed.
    std::string FindForearmModel(std::string_view original, std::string_view suffix)
    {
        if (!original.ends_with(kExtension))
            return {};
        auto path = std::format("{}{}{}", original.substr(0, original.size() - kExtension.size()), suffix, kExtension);
        const RE::BSResourceNiBinaryStream file{"meshes\\" + path};
        return file.good() ? path : std::string{};
    }

    // First person keeps the original model: there the wrist bends while blocking, and the forearm would tilt the shield.
    bool UseForearmModels(RE::TESObjectARMA &addon)
    {
        const std::string original = addon.bipedModels[RE::SEXES::kMale].GetModel();
        const auto male = FindForearmModel(original, "_Forearm"sv);
        const auto female = FindForearmModel(original, "_ForearmFemale"sv);
        if (male.empty() || female.empty())
            return false;

        for (auto &model : addon.bipedModel1stPersons)
        {
            if (std::string_view{model.GetModel()}.empty())
                model.SetModel(original.c_str());
        }
        addon.bipedModels[RE::SEXES::kMale].SetModel(male.c_str());
        addon.bipedModels[RE::SEXES::kFemale].SetModel(female.c_str());
        return true;
    }
}

void ShieldModels::Install()
{
    auto *dataHandler = RE::TESDataHandler::GetSingleton();
    if (!dataHandler || !ShieldExclusion::HasGuardianShields())
        return;

    std::set<RE::TESObjectARMA *> addons;
    for (const auto *armor : dataHandler->GetFormArray<RE::TESObjectARMO>())
    {
        if (armor && ShieldExclusion::IsGuardianShield(armor))
            addons.insert(armor->armorAddons.begin(), armor->armorAddons.end());
    }
    addons.erase(nullptr);

    const auto changed = std::ranges::count_if(addons, [](auto *addon) { return UseForearmModels(*addon); });
    spdlog::info("{} of {} Guardian Shield models attached to the forearm.", changed, addons.size());
}
