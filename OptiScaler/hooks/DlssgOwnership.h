#pragma once

namespace DlssgOwnership
{
enum class Role
{
    Skip,
    Game,
    Local
};

// GetModuleFileName reports what was loaded, which may differ from the request.
// A short second load must never install another hook over a live slot. A fresh
// mapping at the same address has no live slot after releaseDeadSlots.
constexpr Role Select(bool sameMapping, bool gameSlot, bool localSlot, bool localPath, bool localOutput,
                      bool knownLocal, bool scan) noexcept
{
    if (!sameMapping || (gameSlot && localSlot))
        return Role::Skip;
    if (gameSlot || localSlot)
        return scan ? Role::Skip : localSlot ? Role::Local : Role::Game;
    if (knownLocal)
        return localPath ? Role::Local : Role::Skip;
    if (localPath && localOutput)
        return Role::Local;
    if (localPath && scan)
        return Role::Skip;
    return Role::Game;
}
} // namespace DlssgOwnership
