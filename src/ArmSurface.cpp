#include "PCH.h"
#include "ArmSurface.h"
#include "ShieldExclusion.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <numbers>
#include <ranges>
#include <span>

namespace
{
    // All lengths in game units, in the space of the closed plate: x along the arm, y across it, z to the strap.
    struct Area
    {
        float halfLength;
        float halfWidth;
        std::size_t minCells;
        float percentile;
    };
    constexpr Area kPlateArea{9.4f, 5.2f, 60, 0.10f};
    constexpr Area kStrapArea{1.3f, 4.0f, 12, 0.95f};
    // Under the strap, but seen from the side: its width is the height of the forearm.
    constexpr Area kWidthArea{1.3f, 12.0f, 12, 0.90f};
    // Smaller than a cell, so that a triangle leaves no empty cell inside it.
    constexpr float kSampleSpacing = 0.5f;
    constexpr float kMinArmWeight = 0.5f;
    // The slope of the forearm: lowest cells of each column, compared with columns at least this far.
    constexpr std::size_t kMinColumnCells = 4;
    constexpr float kColumnPercentile = 0.20f;
    constexpr int kMinColumnDistance = 3;
    constexpr float kMinTilt = -10.0f * std::numbers::pi_v<float> / 180.0f;
    constexpr float kMaxTilt = 20.0f * std::numbers::pi_v<float> / 180.0f;

    struct ArmBone
    {
        std::string_view name;
        // From this bone to the one that carries the shield, in the rest pose of the vanilla skeleton.
        RE::NiTransform toCarrier;
    };

    RE::NiTransform MakeTransform(const std::array<float, 9> &rotation, float x)
    {
        RE::NiTransform transform;
        for (std::size_t i = 0; i < rotation.size(); ++i)
            transform.rotate.entry[i / 3][i % 3] = rotation[i];
        transform.translate.x = x;
        return transform;
    }

    // The first one carries the shield. The others are only used when a mesh does not have it.
    const std::array<ArmBone, 4> &GetArmBones()
    {
        static const std::array<ArmBone, 4> bones{{
            {"NPC L ForearmTwist1 [LLt1]", RE::NiTransform{}},
            {"NPC L Forearm [LLar]",
             MakeTransform({0, 0, 1, 0.067631f, -0.997710f, 0, 0.997710f, 0.067631f, 0}, -10.117274f)},
            {"NPC L ForearmTwist2 [LLt2]",
             MakeTransform({1, 0, 0, 0, 0.999790f, -0.020504f, 0, 0.020504f, 0.999790f}, -5.478641f)},
            {"NPC L Hand [LHnd]",
             MakeTransform({0.019199f, 0.104760f, 0.994313f, 0.999816f, -0.002012f, -0.019093f, 0, 0.994496f,
                            -0.104779f},
                           5.929399f)},
        }};
        return bones;
    }

    int FloorToInt(float value)
    {
        return static_cast<int>(std::floor(value));
    }

    // Values must be sorted and not empty.
    float GetPercentile(const std::vector<float> &values, float percentile)
    {
        const float position = percentile * static_cast<float>(values.size() - 1);
        const auto index = static_cast<std::size_t>(position);
        const auto next = std::min(index + 1, values.size() - 1);
        return std::lerp(values[index], values[next], position - static_cast<float>(index));
    }

    // Keeps the outermost point of each cell of 1 x 1 unit.
    class CellGrid
    {
    public:
        CellGrid(const Area &area, bool keepHighest)
            : m_area(area), m_keepHighest(keepHighest), m_firstColumn(FloorToInt(-area.halfLength)),
              m_firstRow(FloorToInt(-area.halfWidth)), m_rows(FloorToInt(area.halfWidth) - m_firstRow + 1),
              m_cells(static_cast<std::size_t>((FloorToInt(area.halfLength) - m_firstColumn + 1) * m_rows))
        {
        }

        void Add(const RE::NiPoint3 &point)
        {
            if (std::abs(point.x) > m_area.halfLength || std::abs(point.y) > m_area.halfWidth)
                return;
            const int column = FloorToInt(point.x) - m_firstColumn;
            const int row = FloorToInt(point.y) - m_firstRow;
            auto &cell = m_cells[static_cast<std::size_t>(column * m_rows + row)];
            if (!cell || (m_keepHighest ? point.z > cell->z : point.z < cell->z))
                cell = point;
        }

        std::vector<RE::NiPoint3> GetPoints() const
        {
            std::vector<RE::NiPoint3> points;
            for (const auto &cell : m_cells)
            {
                if (cell)
                    points.push_back(*cell);
            }
            return points;
        }

        ArmSurface::Side GetSide(float tilt) const
        {
            ArmSurface::Side side;
            side.requiredCells = m_area.minCells;
            for (const auto &point : GetPoints())
                side.cells.push_back(point.z * std::cos(tilt) - point.x * std::sin(tilt));
            std::ranges::sort(side.cells);
            if (side.cells.size() >= side.requiredCells)
                side.surface = GetPercentile(side.cells, m_area.percentile);
            return side;
        }

    private:
        Area m_area;
        bool m_keepHighest;
        int m_firstColumn;
        int m_firstRow;
        int m_rows;
        std::vector<std::optional<RE::NiPoint3>> m_cells;
    };

    // The median slope between columns, so that a buckle or a spike does not tilt the plate.
    float GetTilt(const std::vector<RE::NiPoint3> &points)
    {
        std::map<int, std::vector<float>> columns;
        for (const auto &point : points)
            columns[FloorToInt(point.x)].push_back(point.z);
        std::erase_if(columns, [](const auto &column) { return column.second.size() < kMinColumnCells; });
        for (auto &heights : columns | std::views::values)
            std::ranges::sort(heights);

        std::vector<float> slopes;
        for (const auto &[from, fromHeights] : columns)
        {
            for (const auto &[to, toHeights] : columns)
            {
                if (to - from >= kMinColumnDistance)
                    slopes.push_back((GetPercentile(toHeights, kColumnPercentile) -
                                      GetPercentile(fromHeights, kColumnPercentile)) /
                                     static_cast<float>(to - from));
            }
        }
        if (slopes.empty())
            return 0.0f;
        std::ranges::sort(slopes);
        return std::clamp(std::atan(GetPercentile(slopes, 0.5f)), kMinTilt, kMaxTilt);
    }

    struct ArmGrids
    {
        CellGrid plate{kPlateArea, false};
        CellGrid strap{kStrapArea, true};
        CellGrid positiveWidth{kWidthArea, true};
        CellGrid negativeWidth{kWidthArea, true};

        // Samples the whole triangle, because one can be larger than a cell.
        void AddTriangle(const RE::NiPoint3 &a, const RE::NiPoint3 &b, const RE::NiPoint3 &c)
        {
            if (std::min({a.x, b.x, c.x}) > kPlateArea.halfLength || std::max({a.x, b.x, c.x}) < -kPlateArea.halfLength)
                return;

            const float longest = std::max({a.GetDistance(b), b.GetDistance(c), c.GetDistance(a)});
            const int steps = std::clamp(static_cast<int>(std::ceil(longest / kSampleSpacing)), 1, kMaxSteps);
            for (int i = 0; i <= steps; ++i)
            {
                for (int j = 0; j <= steps - i; ++j)
                {
                    const auto point = a + (b - a) * (static_cast<float>(i) / static_cast<float>(steps)) +
                                       (c - a) * (static_cast<float>(j) / static_cast<float>(steps));
                    plate.Add(point);
                    strap.Add(point);
                    positiveWidth.Add({point.x, point.z, point.y});
                    negativeWidth.Add({point.x, point.z, -point.y});
                }
            }
        }

        ArmSurface::Measurement GetMeasurement() const
        {
            const float tilt = GetTilt(plate.GetPoints());
            return {tilt,
                    plate.GetSide(tilt),
                    strap.GetSide(tilt),
                    plate.GetSide(0.0f),
                    positiveWidth.GetSide(0.0f),
                    negativeWidth.GetSide(0.0f)};
        }

    private:
        static constexpr int kMaxSteps = 100;
    };

    // Weights are never negative, infinite or NaN.
    float WeightFromHalf(std::uint16_t half)
    {
        const std::uint32_t exponent = (half >> 10) & 0x1F;
        const std::uint32_t mantissa = half & 0x3FF;
        if (exponent == 0)
            return static_cast<float>(mantissa) / static_cast<float>(1 << 24);
        return std::bit_cast<float>(((exponent + 112) << 23) | (mantissa << 13));
    }

    // Vertices of a skinned mesh as the game keeps them in memory.
    struct VertexBlock
    {
        static constexpr std::size_t kInfluences = 4;

        const std::uint8_t *data;
        std::size_t count;
        std::size_t stride;
        std::size_t skinOffset;

        RE::NiPoint3 GetPosition(std::size_t vertex) const
        {
            RE::NiPoint3 position;
            std::memcpy(&position, data + vertex * stride, sizeof(position));
            return position;
        }

        float GetWeight(std::size_t vertex, const std::vector<bool> &bones) const
        {
            std::array<std::uint16_t, kInfluences> weights;
            std::array<std::uint8_t, kInfluences> indices;
            const auto *skin = data + vertex * stride + skinOffset;
            std::memcpy(weights.data(), skin, sizeof(weights));
            std::memcpy(indices.data(), skin + sizeof(weights), sizeof(indices));
            float total = 0.0f;
            for (std::size_t i = 0; i < kInfluences; ++i)
            {
                if (indices[i] < bones.size() && bones[indices[i]])
                    total += WeightFromHalf(weights[i]);
            }
            return total;
        }
    };

    // Vertices that follow the arm, in the space of the closed plate.
    struct ArmVertices
    {
        std::vector<RE::NiPoint3> positions;
        std::vector<bool> onArm;
    };

    ArmVertices GetArmVertices(const VertexBlock &block, const std::vector<bool> &armBones, const RE::NiTransform &toPlate)
    {
        ArmVertices vertices{std::vector<RE::NiPoint3>(block.count), std::vector<bool>(block.count)};
        for (std::size_t i = 0; i < block.count; ++i)
        {
            if (block.GetWeight(i, armBones) <= kMinArmWeight)
                continue;
            vertices.onArm[i] = true;
            vertices.positions[i] = toPlate * block.GetPosition(i);
        }
        return vertices;
    }

    void AddTriangles(std::span<const std::uint16_t> indices, const ArmVertices &vertices, ArmGrids &grids)
    {
        for (std::size_t i = 0; i + 2 < indices.size(); i += 3)
        {
            const auto triangle = indices.subspan(i, 3);
            const bool onArm = std::ranges::all_of(triangle, [&](std::uint16_t index) {
                return index < vertices.onArm.size() && vertices.onArm[index];
            });
            if (onArm)
                grids.AddTriangle(vertices.positions[triangle[0]], vertices.positions[triangle[1]],
                                  vertices.positions[triangle[2]]);
        }
    }

    // The game keeps the skeleton of an actor in a flat list, and only some of its bones also exist as nodes.
    // A mesh that follows one of the others has no node for it, only the address of its transform in that list.
    class BoneNames
    {
    public:
        explicit BoneNames(RE::NiAVObject *root)
        {
            const auto *tree = FindBoneTree(root);
            if (!tree)
                return;
            const auto &runtime = tree->GetRuntimeData();
            if (runtime.boneEntries)
                m_bones = {runtime.boneEntries, runtime.numBones};
        }

        // Empty when the bone is unknown.
        std::string_view Get(const RE::NiSkinInstance &skin, std::uint32_t index) const
        {
            if (const auto *node = skin.bones ? skin.bones[index] : nullptr)
                return node->name;
            const auto *world = skin.boneWorldTransforms ? skin.boneWorldTransforms[index] : nullptr;
            if (!world || m_bones.empty())
                return {};
            const auto distance =
                reinterpret_cast<std::uintptr_t>(world) - reinterpret_cast<std::uintptr_t>(&m_bones.front().world);
            const auto position = distance / sizeof(Bone);
            if (distance % sizeof(Bone) != 0 || position >= m_bones.size())
                return {};
            return m_bones[position].nodeName;
        }

    private:
        using Bone = RE::BSFlattenedBoneTree::BoneEntry;

        static RE::BSFlattenedBoneTree *FindBoneTree(RE::NiAVObject *root)
        {
            for (auto *object = root; object; object = object->parent)
            {
                if (auto *tree = netimmerse_cast<RE::BSFlattenedBoneTree *>(object))
                    return tree;
            }
            return root ? FindBoneTreeBelow(*root) : nullptr;
        }

        static RE::BSFlattenedBoneTree *FindBoneTreeBelow(RE::NiAVObject &object)
        {
            if (auto *tree = netimmerse_cast<RE::BSFlattenedBoneTree *>(&object))
                return tree;
            auto *node = object.AsNode();
            if (!node)
                return nullptr;
            for (const auto &child : node->GetChildren())
            {
                if (auto *tree = child ? FindBoneTreeBelow(*child) : nullptr)
                    return tree;
            }
            return nullptr;
        }

        std::span<const Bone> m_bones;
    };

    // Which bones of a mesh belong to the arm, and how to take the mesh to the space of the closed plate.
    struct ArmSkin
    {
        std::vector<bool> armBones;
        RE::NiTransform toPlate;
    };

    std::optional<ArmSkin> FindArmSkin(const RE::NiSkinInstance &skin, const BoneNames &names,
                                       const RE::NiTransform &carrierToPlate)
    {
        const auto *data = skin.skinData.get();
        if (!data)
            return std::nullopt;

        const auto &armBones = GetArmBones();
        ArmSkin result{std::vector<bool>(data->GetBoneCount()), {}};
        auto reference = armBones.size();
        for (std::uint32_t i = 0; i < data->GetBoneCount(); ++i)
        {
            const auto match = std::ranges::find(armBones, names.Get(skin, i), &ArmBone::name);
            if (match == armBones.end())
                continue;
            result.armBones[i] = true;
            const auto order = static_cast<std::size_t>(match - armBones.begin());
            if (order < reference)
            {
                reference = order;
                result.toPlate = carrierToPlate * match->toCarrier * data->GetBoneDataSkinToBone(i);
            }
        }
        if (reference == armBones.size())
            return std::nullopt;
        return result;
    }

    std::optional<VertexBlock> GetVertexBlock(RE::NiSkinPartition &partitions)
    {
        using Vertex = RE::BSGraphics::Vertex;
        if (partitions.numPartitions == 0 || !partitions.partitions.data())
            return std::nullopt;
        auto &first = partitions.partitions.data()[0];
        if (!first.buffData || !first.buffData->rawVertexData || !first.vertexDesc.HasFlag(Vertex::VF_VERTEX) ||
            !first.vertexDesc.HasFlag(Vertex::VF_SKINNED))
            return std::nullopt;

        const VertexBlock block{first.buffData->rawVertexData, partitions.vertexCount, first.vertexDesc.GetSize(),
                                first.vertexDesc.GetAttributeOffset(Vertex::VA_SKINNING)};
        constexpr auto kSkinSize = VertexBlock::kInfluences * (sizeof(std::uint16_t) + sizeof(std::uint8_t));
        if (block.skinOffset < sizeof(RE::NiPoint3) || block.skinOffset + kSkinSize > block.stride)
            return std::nullopt;
        return block;
    }

    // The game hides the parts of a mesh that another item covers.
    bool IsPartitionVisible(RE::NiSkinInstance &skin, std::uint32_t partition)
    {
        auto *dismember = netimmerse_cast<RE::BSDismemberSkinInstance *>(&skin);
        if (!dismember)
            return true;
        const auto &runtime = dismember->GetRuntimeData();
        if (!runtime.partitions || std::cmp_greater_equal(partition, runtime.numPartitions))
            return true;
        return runtime.partitions[partition].visible;
    }

    RE::NiPointer<RE::NiSkinInstance> GetSkin(RE::BSGeometry &geometry)
    {
        // Dynamic meshes, such as heads, keep their positions elsewhere.
        if (geometry.AsDynamicTriShape())
            return nullptr;
        const auto &skin = geometry.GetGeometryRuntimeData().skinInstance;
        return skin && skin->skinPartition ? skin : nullptr;
    }

    std::uint32_t CountUnknownBones(RE::BSGeometry &geometry, const BoneNames &names)
    {
        const auto skin = GetSkin(geometry);
        std::uint32_t count = 0;
        for (std::uint32_t i = 0; skin && skin->skinData && i < skin->skinData->GetBoneCount(); ++i)
            count += names.Get(*skin, i).empty() ? 1 : 0;
        return count;
    }

    // Returns whether the mesh is on the arm and could be read.
    bool AddMesh(RE::BSGeometry &geometry, const BoneNames &names, const RE::NiTransform &carrierToPlate, ArmGrids &grids)
    {
        // Held while reading, because a body mod can replace them.
        const auto skin = GetSkin(geometry);
        const auto armSkin = skin ? FindArmSkin(*skin, names, carrierToPlate) : std::nullopt;
        if (!armSkin)
            return false;
        const auto partitions = skin->skinPartition;
        const auto block = GetVertexBlock(*partitions);
        if (!block)
            return false;

        const auto vertices = GetArmVertices(*block, armSkin->armBones, armSkin->toPlate);
        for (std::uint32_t i = 0; i < partitions->numPartitions; ++i)
        {
            const auto &partition = partitions->partitions.data()[i];
            if (partition.triList && IsPartitionVisible(*skin, i))
                AddTriangles({partition.triList, partition.triangles * std::size_t{3}}, vertices, grids);
        }
        return true;
    }

    void AddToSignature(RE::BSGeometry &geometry, const BoneNames &names, ArmSurface::Signature &signature)
    {
        const auto skin = GetSkin(geometry);
        if (!skin || !FindArmSkin(*skin, names, RE::NiTransform{}))
            return;
        signature.objects.emplace_back(skin->skinPartition.get());
        for (std::uint32_t i = 0; i < skin->skinPartition->numPartitions; ++i)
            signature.visibleParts.push_back(IsPartitionVisible(*skin, i));
    }

    template <class Visitor>
    void VisitVisibleMeshes(RE::NiAVObject &object, Visitor &visitor)
    {
        if (object.GetAppCulled())
            return;
        if (auto *geometry = object.AsGeometry())
            return visitor(*geometry);
        auto *node = object.AsNode();
        if (!node)
            return;
        for (const auto &child : node->GetChildren())
        {
            if (child)
                VisitVisibleMeshes(*child, visitor);
        }
    }

    // Everything the player wears, except the Guardian Shield and weapons.
    std::vector<RE::NiAVObject *> GetWornModels(const RE::BipedAnim &biped)
    {
        std::vector<RE::NiAVObject *> models;
        // The slots after these hold weapons and the quiver.
        for (const auto &object : std::span{biped.objects}.first(RE::BIPED_OBJECTS::kEditorTotal))
        {
            const auto *armor = object.item ? object.item->As<RE::TESObjectARMO>() : nullptr;
            // An item can fill several slots with the same model.
            if (object.partClone && !ShieldExclusion::IsGuardianShield(armor) &&
                !std::ranges::contains(models, object.partClone.get()))
                models.push_back(object.partClone.get());
        }
        return models;
    }
}

ArmSurface::Signature ArmSurface::GetSignature(const RE::BipedAnim &biped)
{
    Signature signature;
    const BoneNames names{biped.root};
    auto visitor = [&](RE::BSGeometry &geometry) { AddToSignature(geometry, names, signature); };
    for (auto *model : GetWornModels(biped))
    {
        signature.objects.emplace_back(model);
        VisitVisibleMeshes(*model, visitor);
    }
    return signature;
}

ArmSurface::Measurement ArmSurface::Measure(const RE::BipedAnim &biped, const RE::NiTransform &closedPlate)
{
    const auto carrierToPlate = closedPlate.Invert();
    const BoneNames names{biped.root};
    ArmGrids grids;
    std::uint32_t meshes = 0;
    std::uint32_t unknownBones = 0;
    auto visitor = [&](RE::BSGeometry &geometry) {
        meshes += AddMesh(geometry, names, carrierToPlate, grids) ? 1 : 0;
        unknownBones += CountUnknownBones(geometry, names);
    };
    for (auto *model : GetWornModels(biped))
        VisitVisibleMeshes(*model, visitor);
    auto measurement = grids.GetMeasurement();
    measurement.meshes = meshes;
    measurement.unknownBones = unknownBones;
    return measurement;
}
