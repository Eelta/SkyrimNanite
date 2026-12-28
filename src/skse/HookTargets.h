#pragma once
// Where the calls and jumps in the running game lead. Only reads, so it needs neither SKSE nor Detours.
#include <Windows.h>

#include <algorithm>
#include <array>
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

        // `mov reg, imm64; jmp reg` through rax, r10 or r11, as some hook libraries write their stubs.
        inline std::uintptr_t AbsoluteJumpTarget(std::uintptr_t site) noexcept
        {
            std::array<std::uint8_t, 13> code{};
            // The rax form is one byte shorter and may end its page.
            if (!ReadMem(site, code.data(), 13u) && !ReadMem(site, code.data(), 12u)) {
                return 0u;
            }
            const bool rax = code[0] == 0x48u && code[1] == 0xB8u && code[10] == 0xFFu && code[11] == 0xE0u;
            const bool r10 = code[0] == 0x49u && code[1] == 0xBAu && code[10] == 0x41u && code[11] == 0xFFu && code[12] == 0xE2u;
            const bool r11 = code[0] == 0x49u && code[1] == 0xBBu && code[10] == 0x41u && code[11] == 0xFFu && code[12] == 0xE3u;
            std::uintptr_t target = 0u;
            if (rax || r10 || r11) {
                std::memcpy(&target, code.data() + 2u, sizeof(target));
            }
            return target;
        }

        // Resolves an existing entry jump (E9 rel32, FF 25 [rip+disp32] or the absolute jump above) installed by another plugin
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
            } else {
                target = AbsoluteJumpTarget(site);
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

        // The module that a call leads to in the end, through up to four stubs in memory outside of any module.
        // Null for anything else than an `E8 rel32` call, and for stubs of an unknown kind.
        inline HMODULE CallOwner(std::uintptr_t callSite) noexcept
        {
            auto target = DirectCallTarget(callSite);
            for (int hop = 0; target && hop < 5; ++hop) {
                HMODULE owner{};
                if (::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                         reinterpret_cast<LPCWSTR>(target), &owner)) {
                    return owner;
                }
                target = EntryJumpTarget(target);
            }
            return nullptr;
        }
    }
}
