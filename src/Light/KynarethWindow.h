#pragma once

// The altar window is part of WRTempIntStr01 (73B8C) inside and
// WRTempleOfK01 (51926) outside. The two shells have different scales.
namespace KynarethWindow
{
    constexpr std::uint32_t Temple = 1, City = 2;
    inline RE::NiPoint3 Center(std::uint32_t side)
    {
        return side == Temple ? RE::NiPoint3(224.f, -375.f, 242.f) : RE::NiPoint3(23418.f, -2624.64f, -2799.5f);
    }

    inline RE::NiTransform ToOther(std::uint32_t side)
    {
        RE::NiTransform transform;
        transform.rotate.MakeZRotation(0.75f * std::numbers::pi_v<float>);
        transform.translate = Center(City) - transform.rotate * Center(Temple);
        return side == Temple ? transform : transform.Invert();
    }

    inline std::uint32_t Region(RE::PlayerCharacter* player)
    {
        if (!player) return 0;
        auto* cell = player->GetParentCell();
        if (!cell) return 0;
        if (cell->GetFormID() == 0x165A7) return Temple;
        if (cell->IsInteriorCell()) return 0;
        auto* world = player->GetWorldspace();
        return world && world->GetFormID() == 0x1A26F &&
            (player->GetPosition() - Center(City)).Length() < 3600.f ? City : 0;
    }
}
