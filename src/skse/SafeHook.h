#pragma once

#include <Windows.h>
#include <detours/Detours.h>
#include "HookTargets.h"
#include "TerrainNodeGuards.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace snan::skse
{
    namespace safe_hook
    {
        // Validates that the first >= 5 bytes at `code` are whole, position-independent x64 prologue
        // instructions (no RIP-relative operands, no branches) safe for Nukem9/Detours' verbatim copy.
        inline std::size_t SafePrologueLength(const std::uint8_t* code, std::size_t size) noexcept
        {
            return guards::SafePrologueLength(code, size);
        }

        // Safely installs an entry detour using Nukem9/Detours:
        // - If an existing E9 or FF 25 jump is present, resolves its target and forwards directly to the
        //   validated predecessor (NEVER executing Nukem's un-relocated copy of the jump!).
        // - If intact, verifies SafePrologueLength >= 5 before detouring; declines unknown patches.
        template <typename Fn>
        bool InstallSafeEntryDetour(
            std::uintptr_t site,
            Fn replacement,
            std::atomic<Fn>& outOriginal,
            bool& outChained) noexcept
        {
            outChained = false;
            const auto repAddr = reinterpret_cast<std::uintptr_t>(replacement);
            if (!IsExecutable(site) || !IsExecutable(repAddr) || site == repAddr) {
                return false;
            }
            if (outOriginal.load(std::memory_order_acquire) != nullptr) {
                return true;
            }

            std::array<std::uint8_t, 32> bytes{};
            if (!ReadMem(site, bytes.data(), bytes.size())) {
                return false;
            }

            const bool priorJump = (bytes[0] == 0xE9u) || (bytes[0] == 0xFFu && bytes[1] == 0x25u);
            if (priorJump) {
                const std::uintptr_t previous = EntryJumpTarget(site);
                if (!previous || previous == repAddr) {
                    return false;
                }
                outOriginal.store(reinterpret_cast<Fn>(previous), std::memory_order_release);
                const std::uintptr_t tramp = Detours::X64::DetourFunction(site, repAddr);
                if (!tramp) {
                    outOriginal.store(nullptr, std::memory_order_release);
                    return false;
                }
                outChained = true;
                return true;
            }

            if (SafePrologueLength(bytes.data(), bytes.size()) == 0u) {
                return false;
            }

            const std::uintptr_t tramp = Detours::X64::DetourFunction(site, repAddr);
            if (!tramp) {
                return false;
            }
            outOriginal.store(reinterpret_cast<Fn>(tramp), std::memory_order_release);
            return true;
        }

        // Chains cleanly onto an existing 5-byte `E8 rel32` call site (e.g., Renderer::End+0x9 DXGIPresent
        // shared by OAR, wheeler, Modex, SkyPrompt, PhotoMode, and SkyrimVanitySystem).
        template <typename Fn>
        bool InstallSafeCall5(
            std::uintptr_t callSite,
            Fn replacement,
            std::atomic<Fn>& outOriginal) noexcept
        {
            const auto repAddr = reinterpret_cast<std::uintptr_t>(replacement);
            if (!IsExecutable(callSite) || !IsExecutable(repAddr)) {
                return false;
            }
            if (outOriginal.load(std::memory_order_acquire) != nullptr) {
                return true;
            }
            const std::uintptr_t existingTarget = DirectCallTarget(callSite);
            if (!existingTarget || existingTarget == repAddr) {
                return false;
            }
            // Publish existing target BEFORE patching so concurrent callers immediately chain.
            outOriginal.store(reinterpret_cast<Fn>(existingTarget), std::memory_order_release);
            auto& tramp = SKSE::GetTrampoline();
            const std::uintptr_t prev = tramp.write_call<5>(callSite, repAddr);
            if (!prev) {
                outOriginal.store(nullptr, std::memory_order_release);
                return false;
            }
            outOriginal.store(reinterpret_cast<Fn>(prev), std::memory_order_release);
            return true;
        }

        // Atomic CAS vtable patcher for singleton engine vtables (BSShadowLight, BSShaderAccumulator, BSResource).
        template <typename Fn>
        bool PatchVTableSlotCAS(
            void* instanceOrVtbl,
            bool isInstance,
            std::size_t index,
            Fn replacement,
            std::atomic<Fn>& outOriginal) noexcept
        {
            if (!instanceOrVtbl || !replacement) {
                return false;
            }
            std::uintptr_t vtableAddr = 0u;
            if (isInstance) {
                if (!ReadMem(reinterpret_cast<std::uintptr_t>(instanceOrVtbl), &vtableAddr, sizeof(vtableAddr))) {
                    return false;
                }
            } else {
                vtableAddr = reinterpret_cast<std::uintptr_t>(instanceOrVtbl);
            }
            if (!vtableAddr) {
                return false;
            }

            auto** slot = reinterpret_cast<void**>(vtableAddr) + index;
            const auto repPtr = reinterpret_cast<void*>(replacement);
            if (!IsExecutable(reinterpret_cast<std::uintptr_t>(repPtr))) {
                return false;
            }

            DWORD oldProtect = 0;
            if (!::VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProtect)) {
                return false;
            }

            bool installed = false;
            for (int attempt = 0; attempt < 4; ++attempt) {
                void* current = *slot;
                if (!current || !IsExecutable(reinterpret_cast<std::uintptr_t>(current))) {
                    break;
                }
                if (current == repPtr) {
                    installed = (outOriginal.load(std::memory_order_acquire) != nullptr);
                    break;
                }
                const Fn prevSaved = outOriginal.load(std::memory_order_acquire);
                outOriginal.store(reinterpret_cast<Fn>(current), std::memory_order_release);
                void* exchanged = ::InterlockedCompareExchangePointer(slot, repPtr, current);
                if (exchanged == current) {
                    installed = true;
                    break;
                }
                outOriginal.store(prevSaved, std::memory_order_release);
            }

            DWORD ignored = 0;
            ::VirtualProtect(slot, sizeof(void*), oldProtect, &ignored);
            return installed;
        }
    }
}

