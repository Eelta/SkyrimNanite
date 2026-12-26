#pragma once

#include <Windows.h>
#include <detours/Detours.h>
#include "TerrainNodeGuards.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <string>

namespace snan::skse
{
    namespace safe_hook
    {
        inline bool ReadMem(std::uintptr_t address, void* out, std::size_t size) noexcept
        {
            SIZE_T bytesRead = 0;
            return address != 0u &&
                   ::ReadProcessMemory(::GetCurrentProcess(), reinterpret_cast<LPCVOID>(address), out, size, &bytesRead) != FALSE &&
                   bytesRead == size;
        }

        inline bool IsExecutable(std::uintptr_t address) noexcept
        {
            if (address == 0u) {
                return false;
            }
            MEMORY_BASIC_INFORMATION mbi{};
            if (::VirtualQuery(reinterpret_cast<LPCVOID>(address), &mbi, sizeof(mbi)) != sizeof(mbi)) {
                return false;
            }
            if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u) {
                return false;
            }
            constexpr DWORD kExecMask =
                PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
            return (mbi.Protect & kExecMask) != 0u;
        }

        inline std::string FormatEntryBytesHex(std::uintptr_t site, std::size_t count = 16u)
        {
            std::array<std::uint8_t, 32> buf{};
            const std::size_t n = std::min(count, buf.size());
            if (!ReadMem(site, buf.data(), n)) {
                return "<unreadable>";
            }
            std::string out;
            out.reserve(n * 3u);
            for (std::size_t i = 0; i < n; ++i) {
                if (i > 0u) out.push_back(' ');
                out += std::format("{:02X}", buf[i]);
            }
            return out;
        }

        inline std::uintptr_t RelativeTarget(std::uintptr_t site, std::size_t instrLen, const void* disp32Ptr) noexcept
        {
            std::int32_t rel = 0;
            std::memcpy(&rel, disp32Ptr, sizeof(rel));
            return static_cast<std::uintptr_t>(static_cast<std::intptr_t>(site) + static_cast<std::intptr_t>(instrLen) + rel);
        }

        // Resolves an existing entry jump (E9 rel32 or FF 25 [rip+disp32]) installed by another plugin
        // (e.g., SSE Engine Fixes, Community Shaders, HardwareTextureStreaming, TRP).
        inline std::uintptr_t EntryJumpTarget(std::uintptr_t site) noexcept
        {
            std::array<std::uint8_t, 6> bytes{};
            if (!ReadMem(site, bytes.data(), bytes.size())) {
                return 0u;
            }
            std::uintptr_t target = 0u;
            if (bytes[0] == 0xE9u) {
                target = RelativeTarget(site, 5u, bytes.data() + 1u);
            } else if (bytes[0] == 0xFFu && bytes[1] == 0x25u) {
                const std::uintptr_t slotAddr = RelativeTarget(site, 6u, bytes.data() + 2u);
                if (!ReadMem(slotAddr, &target, sizeof(target))) {
                    return 0u;
                }
            }
            return (target != 0u && target != site && IsExecutable(target)) ? target : 0u;
        }

        // Resolves a 5-byte direct relative call (`E8 rel32`) target (e.g. Renderer::End+0x9 DXGIPresent call).
        inline std::uintptr_t DirectCallTarget(std::uintptr_t callSite) noexcept
        {
            std::array<std::uint8_t, 5> bytes{};
            if (!ReadMem(callSite, bytes.data(), bytes.size()) || bytes[0] != 0xE8u) {
                return 0u;
            }
            const std::uintptr_t target = RelativeTarget(callSite, 5u, bytes.data() + 1u);
            return (target != 0u && target != callSite && IsExecutable(target)) ? target : 0u;
        }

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

