#pragma once

#include <detours.hpp>

// Redirects a game function. On success, original points to the code that runs the previous behavior.
inline LONG AttachDetour(PVOID *original, PVOID replacement)
{
    if (const auto error = DetourTransactionBegin(); error != NO_ERROR)
        return error;
    auto error = DetourUpdateThread(GetCurrentThread());
    if (error == NO_ERROR)
        error = DetourAttach(original, replacement);
    if (error != NO_ERROR)
    {
        DetourTransactionAbort();
        return error;
    }
    return DetourTransactionCommit();
}
