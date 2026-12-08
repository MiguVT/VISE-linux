#include <vise/process_scanner.hpp>

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#  define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <limits>
#include <span>
#ifdef _MSC_VER
#  define VISE_TRY __try
#  define VISE_EXCEPT __except (EXCEPTION_EXECUTE_HANDLER)
#else
#  define VISE_TRY if (true)
#  define VISE_EXCEPT else
#endif


namespace vise::core {
namespace {

constexpr std::size_t pe_header_scan_bytes = 4096u;

bool is_readable_protection(DWORD protect) noexcept
{
    if ((protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u)
        return false;

    const DWORD base_protect = protect & 0xFFu;
    switch (base_protect) {
    case PAGE_READONLY:
    case PAGE_READWRITE:
    case PAGE_WRITECOPY:
    case PAGE_EXECUTE_READ:
    case PAGE_EXECUTE_READWRITE:
    case PAGE_EXECUTE_WRITECOPY:
        return true;
    default:
        return false;
    }
}

bool is_executable_protection(DWORD protect) noexcept
{
    if ((protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u)
        return false;

    const DWORD base_protect = protect & 0xFFu;
    switch (base_protect) {
    case PAGE_EXECUTE:
    case PAGE_EXECUTE_READ:
    case PAGE_EXECUTE_READWRITE:
    case PAGE_EXECUTE_WRITECOPY:
        return true;
    default:
        return false;
    }
}

// Isolated SEH helper with no C++ objects requiring unwinding so another
// thread unmapping or changing protection on a region mid-scan cannot fault.
bool try_copy_pe_header_bytes(const void* base_address,
                              std::size_t copy_size,
                              std::byte* out_buffer) noexcept
{
    if (!base_address || !out_buffer || copy_size < 2u)
        return false;

    VISE_TRY {
        const auto* probe = static_cast<const unsigned char*>(base_address);
        if (probe[0] != 'M' || probe[1] != 'Z')
            return false;
        std::memcpy(out_buffer, base_address, copy_size);
        return true;
    } VISE_EXCEPT {
        return false;
    }
}

bool try_match_bytes_guarded(const void* address,
                             const uint8_t* expected,
                             std::size_t length) noexcept
{
    if (!address || !expected || length == 0u)
        return false;

    VISE_TRY {
        return std::memcmp(address, expected, length) == 0;
    } VISE_EXCEPT {
        return false;
    }
}

bool verify_mapped_code_region(std::uintptr_t image_base, const Profile& profile) noexcept
{
    if (!profile.script_tick.has_value())
        return true;

    const auto& hook = *profile.script_tick;
    if (hook.rva == 0u || hook.prologue.empty())
        return true;
    if (hook.rva >= profile.pe_image_size ||
        hook.prologue.size() > static_cast<std::size_t>(profile.pe_image_size - hook.rva)) {
        return false;
    }
    if (image_base > std::numeric_limits<std::uintptr_t>::max() - hook.rva)
        return false;

    const auto target_addr = reinterpret_cast<LPCVOID>(image_base + hook.rva);
    MEMORY_BASIC_INFORMATION code_mbi{};
    if (VirtualQuery(target_addr, &code_mbi, sizeof(code_mbi)) != sizeof(code_mbi))
        return false;
    if (code_mbi.State != MEM_COMMIT || !is_executable_protection(code_mbi.Protect))
        return false;

    return try_match_bytes_guarded(target_addr, hook.prologue.data(), hook.prologue.size());
}

} // namespace

std::optional<MappedImageMatch> find_mapped_pe_for_profile(const Profile& profile) noexcept
{
    if (profile.pe_image_size == 0u)
        return std::nullopt;

    std::array<std::byte, pe_header_scan_bytes> header_buffer{};

    std::uintptr_t address = 0;
    MEMORY_BASIC_INFORMATION mbi{};
    while (VirtualQuery(reinterpret_cast<LPCVOID>(address), &mbi, sizeof(mbi)) == sizeof(mbi)) {
        const auto region_base = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
        const auto region_size = static_cast<std::size_t>(mbi.RegionSize);
        if (region_size == 0u)
            break;

        if (mbi.State == MEM_COMMIT &&
            region_size >= pe_header_scan_bytes &&
            is_readable_protection(mbi.Protect)) {
            const std::size_t copy_size = std::min<std::size_t>(region_size, pe_header_scan_bytes);
            if (try_copy_pe_header_bytes(mbi.BaseAddress, copy_size, header_buffer.data())) {
                const auto pe = inspect_pe_header(
                    std::span<const std::byte>(header_buffer.data(), copy_size));
                if (pe.has_value() &&
                    pe->image_size == profile.pe_image_size &&
                    pe->coff_timestamp == profile.coff_timestamp &&
                    verify_mapped_code_region(region_base, profile)) {
                    return MappedImageMatch{region_base, *pe};
                }
            }
        }

        if (region_base > std::numeric_limits<std::uintptr_t>::max() - region_size)
            break;
        const std::uintptr_t next_address = region_base + region_size;
        if (next_address <= address)
            break;
        address = next_address;
    }

    return std::nullopt;
}

} // namespace vise::core

#else

namespace vise::core {

std::optional<MappedImageMatch> find_mapped_pe_for_profile(const Profile& profile) noexcept
{
    (void)profile;
    return std::nullopt;
}

} // namespace vise::core

#endif
