#include <vise/core_config.hpp>
#include <vise/code_locator.hpp>
#include <vise/core_runtime.h>
#include <vise/fault_guard.hpp>
#include <vise/hud_hint.hpp>
#include <vise/interaction_text.hpp>
#include <vise/inline_hook.hpp>
#include <vise/native_registry.hpp>
#include <vise/near_hook.hpp>
#include <vise/offline_core.hpp>
#include <vise/process_scanner.hpp>
#include <vise/profile.hpp>
#include <vise/program_task_cache.hpp>
#include <vise/script_tick_scheduler.hpp>
#include <vise/text_labels.hpp>
#include <vise.hpp>
#include <vise_luau.h>

#if defined(VISE_CORE_HAS_DX12_OVERLAY) && VISE_CORE_HAS_DX12_OVERLAY
#  include <vise/dx12_imgui_overlay.hpp>
#endif

#include <offline_plugin_manager.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#  define NOMINMAX
#endif
#include <windows.h>
#if defined(_MSC_VER)
#  include <intrin.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

static_assert(offsetof(vise_core_status_info_t, tick_count) == VISE_CORE_STATUS_INFO_V1_SIZE);
static_assert(sizeof(vise_core_status_info_t) == 40u);
static_assert(vise::core::NativeCallContext::max_native_args == VISE_NATIVE_MAX_ARGS);
static_assert(VISE_NATIVE_MAX_ARGS == 32u);

namespace {

HMODULE g_core_module = nullptr;

std::atomic<int32_t> g_state{VISE_CORE_STOPPED};
std::atomic<uint32_t> g_loaded_plugins{0u};
std::atomic<uint32_t> g_failed_plugins{0u};
std::atomic<uint64_t> g_matched_image_base{0u};
std::atomic<uint64_t> g_tick_count{0u};
std::atomic<uint32_t> g_luau_watch_active{0u};

struct Gta6NativeCallCtx {
    uint64_t* args;
    uint64_t* result;
    int32_t arg_count;
    int32_t reserved;
};

using Gta6NativeHandlerFn = void (*)(Gta6NativeCallCtx*);
using Gta6ScriptInterpFn = void (*)(void*);

std::mutex g_core_dispatch_mutex{};

struct ScriptReadableRegionEntry {
    uintptr_t base = 0u;
    uintptr_t end = 0u;
};

struct LiveScriptBridge {
    std::atomic<bool> active{false};
    std::atomic<uint32_t> in_dispatch{0u};
    std::atomic_flag dispatch_lock = ATOMIC_FLAG_INIT;
    std::atomic<void*> original_interp{nullptr};
    vise::offline::Core* core = nullptr;
    // VISE::_SET_TEXT_LABEL's state when it is offered: its words are put back
    // after each tick. Set and cleared with `core`, under g_core_dispatch_mutex.
    vise::core::TextLabelsNative* text_labels = nullptr;
    uint64_t image_base = 0u;
    uint32_t image_size = 0u;
    vise::core::ScriptTickScheduler scheduler{};
    std::atomic<uint64_t> total_ticks{0u};
    std::atomic<bool> logged_rich_program{false};
    vise::core::ProgramTaskFlagsCache<256u> program_cache{};
    std::array<ScriptReadableRegionEntry, 8> region_cache{};
    std::size_t region_cache_cursor = 0u;
    uintptr_t cached_vtbl = 0u;
    uintptr_t cached_get_program_fn = 0u;

    // The game's "resource container of the running script" function, set when
    // the profile names one and its bytes matched. A due tick then waits for a
    // script context where it returns non-null, so natives that need the
    // container (itemsets) find one instead of faulting on null.
    std::atomic<void*> context_probe{nullptr};
    // The check itself faulted: no more ticks, rather than ticks that may fault.
    std::atomic<bool> context_probe_faulted{false};

    // Diagnostics for the check; touched only while dispatch_lock is held.
    uint64_t window_ticks = 0u;
    uint64_t window_passed = 0u; // script contexts passed over while a tick was due
    std::chrono::steady_clock::time_point window_start{};
    uint32_t reports = 0u;
    bool waiting = false;
    bool warned_waiting = false;
    std::chrono::steady_clock::time_point waiting_since{};
};

LiveScriptBridge g_script_bridge{};

using Gta6ScriptContainerFn = void* (*)();

struct ScriptContextProbeCall {
    Gta6ScriptContainerFn fn = nullptr;
    void* container = nullptr;
};

void script_context_probe_thunk(void* user)
{
    auto& call = *static_cast<ScriptContextProbeCall*>(user);
    call.container = call.fn();
}

struct GuardedCompare {
    const void* address = nullptr;
    const uint8_t* expected = nullptr;
    std::size_t length = 0u;
    bool equal = false;
};

void guarded_compare_thunk(void* user)
{
    auto& cmp = *static_cast<GuardedCompare*>(user);
    cmp.equal = std::memcmp(cmp.address, cmp.expected, cmp.length) == 0;
}

// True when the code at `address` holds exactly `expected`; a fault reads as no match.
bool code_bytes_match(const void* address, const std::vector<uint8_t>& expected) noexcept
{
    if (!address || expected.empty())
        return false;
    GuardedCompare cmp{address, expected.data(), expected.size(), false};
    const auto report = vise::core::invoke_guarded(guarded_compare_thunk, &cmp);
    return !report.faulted && cmp.equal;
}

struct ReadTitleTlsContext {
    uint32_t thread_id = 0xFFFFFFFFu;
};

bool is_readable_addr(uintptr_t addr, std::size_t bytes) noexcept;

#if defined(_WIN64) && !defined(_MSC_VER)
static inline uintptr_t vise_read_gs_qword58() noexcept
{
    uintptr_t value = 0u;
    __asm__ __volatile__("movq %%gs:0x58, %0" : "=r"(value));
    return value;
}
#  define VISE_READ_GS_QWORD(offset) vise_read_gs_qword58()
#elif defined(_MSC_VER)
#  define VISE_READ_GS_QWORD(offset) __readgsqword(offset)
#endif

void read_title_tls_thunk(void* user)
{
    auto& ctx = *static_cast<ReadTitleTlsContext*>(user);
#if defined(_WIN64)
    const auto* tls_array = reinterpret_cast<const uintptr_t*>(VISE_READ_GS_QWORD(0x58u));
    if (!tls_array || !is_readable_addr(reinterpret_cast<uintptr_t>(tls_array), sizeof(uintptr_t)))
        return;
    const uintptr_t slot0 = tls_array[0];
    if (slot0 == 0u)
        return;
    // On some threads that run game scripts, TLS slot 0 holds a smaller block with no
    // readable memory at +0x1454. Check before reading instead of letting the guard
    // catch a fault: a fault costs far more than the check (a host may log a report for
    // each one), and this runs on every due script tick. A block that passed once is
    // remembered for its thread; the guard still covers a block freed after that.
    thread_local uintptr_t readable_slot0 = 0u;
    if (slot0 != readable_slot0) {
        if (!is_readable_addr(slot0 + 0x1454u, sizeof(uint32_t)))
            return;
        readable_slot0 = slot0;
    }
    uint32_t tid = 0xFFFFFFFFu;
    std::memcpy(&tid, reinterpret_cast<const void*>(slot0 + 0x1454u), sizeof(tid));
    ctx.thread_id = tid;
#else
    (void)ctx;
#endif
}

bool has_valid_title_thread_tls() noexcept
{
    ReadTitleTlsContext ctx{};
    const auto report = vise::core::invoke_guarded(read_title_tls_thunk, &ctx);
    return !report.faulted && ctx.thread_id != 0xFFFFFFFFu;
}

bool extract_gta6_native_hash_from_stub(const uint8_t* entry,
                                        const uint8_t* image_begin,
                                        const uint8_t* image_end,
                                        uint64_t expected_hash,
                                        uint64_t& out_hash) noexcept
{
    if (!entry || !image_begin || !image_end || entry < image_begin || entry >= image_end)
        return false;

    const auto avail = static_cast<std::size_t>(image_end - entry);
    if (avail < 6u)
        return false;

    // Locate `cmp dword ptr [rcx+10h], 0` (83 79 10 00) within the handler prologue.
    const std::size_t cmp_limit = std::min<std::size_t>(avail, 32u);
    std::size_t cmp_pos = 0u;
    bool found_cmp = false;
    for (std::size_t i = 0u; i + 4u <= cmp_limit; ++i) {
        if (entry[i] == 0x83u && entry[i + 1u] == 0x79u &&
            entry[i + 2u] == 0x10u && entry[i + 3u] == 0x00u) {
            cmp_pos = i + 4u;
            found_cmp = true;
            break;
        }
    }
    if (!found_cmp)
        return false;

    // Follow `js short` (78 rel8) or `js near` (0F 88 rel32) to the embedded hash block.
    const std::size_t jmp_limit = std::min<std::size_t>(avail, 48u);
    const auto entry_addr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(entry));
    uint64_t target_addr = 0u;
    bool found_jmp = false;
    for (std::size_t i = cmp_pos; i < cmp_pos + 12u && i + 2u <= jmp_limit; ++i) {
        if (entry[i] == 0x78u) {
            const auto rel8 = static_cast<int8_t>(entry[i + 1u]);
            target_addr = entry_addr + static_cast<uint64_t>(i + 2u) +
                          static_cast<uint64_t>(static_cast<int64_t>(rel8));
            found_jmp = true;
            break;
        }
        if (i + 6u <= jmp_limit && entry[i] == 0x0Fu && entry[i + 1u] == 0x88u) {
            int32_t rel32 = 0;
            std::memcpy(&rel32, entry + i + 2u, sizeof(rel32));
            target_addr = entry_addr + static_cast<uint64_t>(i + 6u) +
                          static_cast<uint64_t>(static_cast<int64_t>(rel32));
            found_jmp = true;
            break;
        }
    }
    if (!found_jmp)
        return false;

    const auto img_lo = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(image_begin));
    const auto img_hi = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(image_end));
    if (target_addr < img_lo || target_addr >= img_hi)
        return false;

    const std::size_t hash_block_avail =
        std::min<std::size_t>(static_cast<std::size_t>(img_hi - target_addr), 24u);
    if (hash_block_avail < 10u)
        return false;

    const auto* hash_block =
        reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(target_addr));

    // Match `mov r64, imm64` (48 B8..BF <u64> or 49 B8..BF <u64>).
    for (std::size_t i = 0u; i + 10u <= hash_block_avail; ++i) {
        if ((hash_block[i] == 0x48u || hash_block[i] == 0x49u) &&
            hash_block[i + 1u] >= 0xB8u && hash_block[i + 1u] <= 0xBFu) {
            uint64_t imm = 0u;
            std::memcpy(&imm, hash_block + i + 2u, sizeof(imm));
            if (expected_hash != 0u) {
                if (imm == expected_hash) {
                    out_hash = imm;
                    return true;
                }
            } else if (imm != 0u) {
                out_hash = imm;
                return true;
            }
        }
    }
    return false;
}

struct VerifyNativeHandlerContext {
    const uint8_t* entry = nullptr;
    const uint8_t* image_begin = nullptr;
    const uint8_t* image_end = nullptr;
    uint64_t expected_hash = 0u;
    bool matched = false;
};

void verify_native_handler_thunk(void* user)
{
    auto& ctx = *static_cast<VerifyNativeHandlerContext*>(user);
    uint64_t extracted = 0u;
    ctx.matched = extract_gta6_native_hash_from_stub(
        ctx.entry, ctx.image_begin, ctx.image_end, ctx.expected_hash, extracted);
}

bool verify_gta6_native_handler(const void* handler_addr,
                                uint64_t image_base,
                                uint32_t image_size,
                                uint64_t expected_hash) noexcept
{
    if (!handler_addr || image_base == 0u || image_size == 0u || expected_hash == 0u)
        return false;
    const auto* image_begin =
        reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(image_base));
    VerifyNativeHandlerContext ctx{
        static_cast<const uint8_t*>(handler_addr),
        image_begin,
        image_begin + image_size,
        expected_hash,
        false,
    };
    const auto report = vise::core::invoke_guarded(verify_native_handler_thunk, &ctx);
    return !report.faulted && ctx.matched;
}

struct DiscoveredNativeHandler {
    uint64_t hash = 0u;
    void* handler_addr = nullptr;
};

struct PdataDirectoryContext {
    const uint8_t* image_begin = nullptr;
    uint32_t image_size = 0u;
    uint32_t exception_rva = 0u;
    uint32_t exception_size = 0u;
    bool valid = false;
};

void read_pdata_directory_thunk(void* user)
{
    auto& ctx = *static_cast<PdataDirectoryContext*>(user);
    if (!ctx.image_begin || ctx.image_size < sizeof(IMAGE_DOS_HEADER))
        return;

    IMAGE_DOS_HEADER dos{};
    std::memcpy(&dos, ctx.image_begin, sizeof(dos));
    if (dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < 0)
        return;

    const auto nt_off = static_cast<uint64_t>(dos.e_lfanew);
    if (nt_off > ctx.image_size || (ctx.image_size - nt_off) < sizeof(IMAGE_NT_HEADERS64))
        return;

    IMAGE_NT_HEADERS64 nt{};
    std::memcpy(&nt, ctx.image_begin + nt_off, sizeof(nt));
    if (nt.Signature != IMAGE_NT_SIGNATURE ||
        nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return;
    }

    constexpr uint32_t min_opt_size =
        static_cast<uint32_t>(offsetof(IMAGE_OPTIONAL_HEADER64, DataDirectory) +
                              (IMAGE_DIRECTORY_ENTRY_EXCEPTION + 1u) *
                                  sizeof(IMAGE_DATA_DIRECTORY));
    if (nt.FileHeader.SizeOfOptionalHeader < min_opt_size ||
        nt.OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_EXCEPTION) {
        return;
    }

    const IMAGE_DATA_DIRECTORY exc_dir =
        nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    if (exc_dir.VirtualAddress == 0u ||
        exc_dir.Size < sizeof(IMAGE_RUNTIME_FUNCTION_ENTRY) ||
        exc_dir.VirtualAddress >= ctx.image_size ||
        exc_dir.Size > (ctx.image_size - exc_dir.VirtualAddress)) {
        return;
    }

    ctx.exception_rva = exc_dir.VirtualAddress;
    ctx.exception_size = exc_dir.Size;
    ctx.valid = true;
}

struct PdataScanBatchContext {
    const uint8_t* image_begin = nullptr;
    const uint8_t* image_end = nullptr;
    const IMAGE_RUNTIME_FUNCTION_ENTRY* table = nullptr;
    std::size_t entry_count = 0u;
    std::atomic<std::size_t> cursor{0u};
    DiscoveredNativeHandler* out_buffer = nullptr;
    std::size_t out_capacity = 0u;
    std::atomic<std::size_t> out_count{0u};
};

static_assert(std::is_trivially_destructible_v<PdataScanBatchContext>);

void scan_pdata_batch_thunk(void* user)
{
    auto& ctx = *static_cast<PdataScanBatchContext*>(user);
    const auto image_size = static_cast<std::size_t>(ctx.image_end - ctx.image_begin);
    std::size_t cursor = ctx.cursor.load(std::memory_order_relaxed);
    std::size_t out_count = ctx.out_count.load(std::memory_order_relaxed);

    while (cursor < ctx.entry_count && out_count < ctx.out_capacity) {
        const std::size_t idx = cursor++;
        ctx.cursor.store(cursor, std::memory_order_relaxed);

        IMAGE_RUNTIME_FUNCTION_ENTRY rf{};
        std::memcpy(&rf, ctx.table + idx, sizeof(rf));
        if (rf.BeginAddress == 0u || rf.BeginAddress >= image_size)
            continue;

        const uint8_t* entry_ptr = ctx.image_begin + rf.BeginAddress;
        uint64_t hash = 0u;
        if (extract_gta6_native_hash_from_stub(entry_ptr, ctx.image_begin, ctx.image_end, 0u,
                                               hash)) {
            ctx.out_buffer[out_count++] = DiscoveredNativeHandler{
                hash,
                const_cast<uint8_t*>(entry_ptr),
            };
            ctx.out_count.store(out_count, std::memory_order_relaxed);
        }
    }
}

std::vector<DiscoveredNativeHandler> discover_pdata_native_handlers(uint64_t image_base,
                                                                    uint32_t image_size)
{
    std::vector<DiscoveredNativeHandler> discovered;
    if (image_base == 0u || image_size < sizeof(IMAGE_DOS_HEADER))
        return discovered;

    const auto* image_begin =
        reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(image_base));
    const uint8_t* image_end = image_begin + image_size;

    PdataDirectoryContext dir_ctx{};
    dir_ctx.image_begin = image_begin;
    dir_ctx.image_size = image_size;
    const auto dir_report = vise::core::invoke_guarded(read_pdata_directory_thunk, &dir_ctx);
    if (dir_report.faulted || !dir_ctx.valid)
        return discovered;

    const auto* table = reinterpret_cast<const IMAGE_RUNTIME_FUNCTION_ENTRY*>(
        image_begin + dir_ctx.exception_rva);
    const std::size_t entry_count =
        static_cast<std::size_t>(dir_ctx.exception_size) / sizeof(IMAGE_RUNTIME_FUNCTION_ENTRY);

    constexpr std::size_t max_faults = 64u;
    std::size_t faults = 0u;
    std::size_t cursor = 0u;
    std::array<DiscoveredNativeHandler, 256> batch{};

    while (cursor < entry_count && faults < max_faults) {
        PdataScanBatchContext scan_ctx{};
        scan_ctx.image_begin = image_begin;
        scan_ctx.image_end = image_end;
        scan_ctx.table = table;
        scan_ctx.entry_count = entry_count;
        scan_ctx.cursor.store(cursor, std::memory_order_relaxed);
        scan_ctx.out_buffer = batch.data();
        scan_ctx.out_capacity = batch.size();
        scan_ctx.out_count.store(0u, std::memory_order_relaxed);

        const auto report = vise::core::invoke_guarded(scan_pdata_batch_thunk, &scan_ctx);
        const std::size_t produced =
            std::min<std::size_t>(scan_ctx.out_count.load(std::memory_order_relaxed),
                                  batch.size());
        for (std::size_t i = 0u; i < produced; ++i)
            discovered.push_back(batch[i]);

        const std::size_t next_cursor = scan_ctx.cursor.load(std::memory_order_relaxed);
        if (report.faulted) {
            ++faults;
            cursor = (next_cursor > cursor) ? next_cursor : (cursor + 1u);
        } else {
            cursor = next_cursor;
            if (produced == 0u && cursor < entry_count)
                break;
        }
    }

    return discovered;
}

struct LiveNativeInvokeContext {
    Gta6NativeHandlerFn handler = nullptr;
    Gta6NativeCallCtx* call_ctx = nullptr;
};

void invoke_gta6_native_thunk(void* user)
{
    const auto& ctx = *static_cast<const LiveNativeInvokeContext*>(user);
    ctx.handler(ctx.call_ctx);
}

void log_runtime_fault(std::string_view prefix,
                       const void* target,
                       const vise::core::FaultReport& report) noexcept;
void log_runtime_info(std::string_view message) noexcept;
void log_runtime_message(vise_log_level_t level, std::string_view message) noexcept;
std::string format_hex_u32(uint32_t value);
std::string format_hex_u64(uint64_t value);
bool is_exec_in_image_bounds(uintptr_t addr, uint64_t img_base, uint32_t img_size) noexcept;

// VISE::_SHOW_HINT turns itself off after a fault; this says where.
void log_hud_hint_fault(const char* step,
                        const void* target,
                        const vise::core::FaultReport& report) noexcept
{
    try {
        log_runtime_fault(std::string(vise::core::hud_hint_native_name) + ": game " + step +
                              " faulted; hints are off until the game restarts",
                          target, report);
    } catch (...) {
    }
}

// Checks the game code `hook` pins, resolves its addresses into `state` and
// registers VISE::_SHOW_HINT. Returns why the native is not offered, or ""
// when it is. The eight functions it calls must lie in executable game code;
// the lock and the two vtables are data.
std::string offer_hud_hint(const vise::core::HudHintHook& hook,
                           uint64_t image_base,
                           uint32_t image_size,
                           vise::core::HudHintNative& state,
                           vise::core::NativeRegistry& registry)
{
    for (const auto& check : hook.code_checks) {
        const bool inside = static_cast<uint64_t>(check.rva) + check.bytes.size() <=
                            static_cast<uint64_t>(image_size);
        if (!inside || !code_bytes_match(reinterpret_cast<const void*>(
                                             static_cast<uintptr_t>(image_base + check.rva)),
                                         check.bytes)) {
            return "the game code at " + format_hex_u32(check.rva) +
                   " is not what the profile expects";
        }
    }
    if (!vise::core::resolve_hud_hint(hook, image_base, image_size, state.game))
        return "an address lies outside the game";
    const std::pair<const char*, const void*> functions[] = {
        {"lock", reinterpret_cast<const void*>(state.game.lock)},
        {"unlock", reinterpret_cast<const void*>(state.game.unlock)},
        {"message_manager", reinterpret_cast<const void*>(state.game.message_manager)},
        {"allocate", reinterpret_cast<const void*>(state.game.allocate)},
        {"base_init", reinterpret_cast<const void*>(state.game.base_init)},
        {"part_init", reinterpret_cast<const void*>(state.game.part_init)},
        {"set_string", reinterpret_cast<const void*>(state.game.set_string)},
        {"post", reinterpret_cast<const void*>(state.game.post)},
    };
    for (const auto& [name, address] : functions) {
        if (!is_exec_in_image_bounds(reinterpret_cast<uintptr_t>(address), image_base,
                                     image_size)) {
            state.game = {};
            return std::string("its ") + name + " address is not executable game code";
        }
    }
    state.thread_ready = &has_valid_title_thread_tls;
    state.on_fault = &log_hud_hint_fault;
    if (registry.contains(vise::core::hud_hint_native_hash) ||
        registry.register_native(vise::core::hud_hint_native_hash, &vise::core::hud_hint_native,
                                 &state, vise::core::hud_hint_native_name) != VISE_OK) {
        return "it could not be registered";
    }
    return {};
}

// VISE::_SET_INTERACTION_PROMPT_TEXT turns itself off after a fault; this says
// where.
void log_interaction_text_fault(const char* step,
                                const void* target,
                                const vise::core::FaultReport& report) noexcept
{
    try {
        log_runtime_fault(std::string(vise::core::interaction_text_native_name) + ": game " +
                              step + " faulted; prompt text is off until the game restarts",
                          target, report);
    } catch (...) {
    }
}

// Resolves the addresses `hook` holds (found by its code patterns) into
// `state` and registers VISE::_SET_INTERACTION_PROMPT_TEXT. Returns why the
// native is not offered, or "" when it is. The three functions it calls must
// lie in executable game code; the lock is data.
std::string offer_interaction_text(const vise::core::InteractionTextHook& hook,
                                   uint64_t image_base,
                                   uint32_t image_size,
                                   vise::core::InteractionTextNative& state,
                                   vise::core::NativeRegistry& registry)
{
    if (!vise::core::resolve_interaction_text(hook, image_base, image_size, state.game))
        return "an address lies outside the game";
    const std::pair<const char*, const void*> functions[] = {
        {"lock", reinterpret_cast<const void*>(state.game.lock)},
        {"unlock", reinterpret_cast<const void*>(state.game.unlock)},
        {"set_text", reinterpret_cast<const void*>(state.game.set_text)},
    };
    for (const auto& [name, address] : functions) {
        if (!is_exec_in_image_bounds(reinterpret_cast<uintptr_t>(address), image_base,
                                     image_size)) {
            state.game = {};
            return std::string("its ") + name + " address is not executable game code";
        }
    }
    state.thread_ready = &has_valid_title_thread_tls;
    state.on_fault = &log_interaction_text_fault;
    if (registry.contains(vise::core::interaction_text_native_hash) ||
        registry.register_native(vise::core::interaction_text_native_hash,
                                 &vise::core::interaction_text_native, &state,
                                 vise::core::interaction_text_native_name) != VISE_OK) {
        return "it could not be registered";
    }
    return {};
}

// VISE::_SET_TEXT_LABEL and VISE::_CLEAR_TEXT_LABEL turn themselves off after
// a fault; this says where.
void log_text_labels_fault(const char* step,
                           const void* target,
                           const vise::core::FaultReport& report) noexcept
{
    try {
        log_runtime_fault(std::string(vise::core::text_label_set_native_name) + ": game " + step +
                              " faulted; text labels are off until the game restarts",
                          target, report);
    } catch (...) {
    }
}

// Resolves the addresses `hook` holds (found by its code patterns) into
// `state` and registers VISE::_SET_TEXT_LABEL and VISE::_CLEAR_TEXT_LABEL.
// Returns why they are not offered, or "" when they are. The functions they
// call must lie in executable game code; the lock is data.
std::string offer_text_labels(const vise::core::TextLabelsHook& hook,
                              uint64_t image_base,
                              uint32_t image_size,
                              vise::core::TextLabelsNative& state,
                              vise::core::NativeRegistry& registry)
{
    if (!vise::core::resolve_text_labels(hook, image_base, image_size, state.game))
        return "an address lies outside the game";
    const std::pair<const char*, const void*> functions[] = {
        {"lock", reinterpret_cast<const void*>(state.game.lock)},
        {"unlock", reinterpret_cast<const void*>(state.game.unlock)},
        {"find_entry", reinterpret_cast<const void*>(state.game.find_entry)},
        {"get_words", state.game.get_words},
    };
    for (const auto& [name, address] : functions) {
        if (!is_exec_in_image_bounds(reinterpret_cast<uintptr_t>(address), image_base,
                                     image_size)) {
            state.game = {};
            return std::string("its ") + name + " address is not executable game code";
        }
    }
    state.thread_ready = &has_valid_title_thread_tls;
    state.on_fault = &log_text_labels_fault;
    if (registry.contains(vise::core::text_label_set_native_hash) ||
        registry.contains(vise::core::text_label_clear_native_hash) ||
        registry.register_native(vise::core::text_label_set_native_hash,
                                 &vise::core::text_label_set_native, &state,
                                 vise::core::text_label_set_native_name) != VISE_OK) {
        state.game = {};
        return "it could not be registered";
    }
    if (registry.register_native(vise::core::text_label_clear_native_hash,
                                 &vise::core::text_label_clear_native, &state,
                                 vise::core::text_label_clear_native_name) != VISE_OK) {
        // Set without clear would leave words no script can take back.
        (void)registry.unregister_native(vise::core::text_label_set_native_hash);
        state.game = {};
        return "it could not be registered";
    }
    return {};
}

vise_status_t live_gta6_native_trampoline(void* user,
                                          vise::core::NativeCallContext& ctx) noexcept
{
    const auto handler = reinterpret_cast<Gta6NativeHandlerFn>(user);
    if (!handler)
        return VISE_ERR_INTERNAL;
    if (!has_valid_title_thread_tls())
        return VISE_ERR_UNAVAILABLE;

    // 32-byte alignment satisfies AVX2 vmovaps/vmovups instructions emitted by GTA VI 1.0.2.1
    // native handlers. Some struct-returning natives (e.g. OBJECT::_COMPUTE_OBJECT_PATH_POINT
    // 0xFCE6DF4CC56FA9C8) write up to 80 bytes (10 qwords) via AVX2 vmovups ymm into
    // Gta6NativeCallCtx::result; a 128-byte (16-qword) zeroed scratch buffer prevents any
    // stack overflow while preserving ABI 1.1's 4-qword return copy into ctx.returns.
    constexpr std::size_t kGta6ResultScratchQwords = 16u;
    static_assert(kGta6ResultScratchQwords * sizeof(uint64_t) >= 128u);
    static_assert(kGta6ResultScratchQwords >= vise::core::NativeCallContext::max_native_returns);

    alignas(32) uint64_t args_buf[vise::core::NativeCallContext::max_native_args]{};
    alignas(32) uint64_t res_buf[kGta6ResultScratchQwords]{};

    const uint32_t count =
        ctx.arg_count <= vise::core::NativeCallContext::max_native_args
            ? ctx.arg_count
            : static_cast<uint32_t>(vise::core::NativeCallContext::max_native_args);
    for (uint32_t i = 0u; i < count; ++i)
        args_buf[i] = ctx.args[i];

    Gta6NativeCallCtx native_ctx{
        args_buf,
        res_buf,
        static_cast<int32_t>(count),
        0,
    };
    LiveNativeInvokeContext invoke_ctx{handler, &native_ctx};
    const auto report = vise::core::invoke_guarded(invoke_gta6_native_thunk, &invoke_ctx);
    if (report.faulted) {
        log_runtime_fault("live native trampoline faulted", user, report);
        return VISE_ERR_INTERNAL;
    }

    ctx.return_count = static_cast<uint32_t>(vise::core::NativeCallContext::max_native_returns);
    for (uint32_t i = 0u; i < ctx.return_count; ++i)
        ctx.returns[i] = res_buf[i];
    return VISE_OK;
}

constexpr uint64_t kScriptPedTaskTypeHash     = 0x50C400F33D4A0D55ULL;
constexpr uint64_t kScriptObjectTaskTypeHash  = 0x5A67CA801EB43EC7ULL;
constexpr uint64_t kScriptVehicleTaskTypeHash = 0xB160382E3F59FF92ULL;

constexpr uint8_t kScriptTaskFlagPed     = 0x01u;
constexpr uint8_t kScriptTaskFlagObject  = 0x02u;
constexpr uint8_t kScriptTaskFlagVehicle = 0x04u;
constexpr uint8_t kScriptTaskFlagAll     = kScriptTaskFlagPed | kScriptTaskFlagObject | kScriptTaskFlagVehicle;

constexpr uintptr_t kMaxUserAddress = 0x00007FFFFFFEFFFFull;
constexpr DWORD kReadProtectMask =
    PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
    PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;

bool is_readable_addr(uintptr_t addr, std::size_t bytes) noexcept
{
    if (addr < 0x10000u || addr > kMaxUserAddress || bytes == 0u)
        return false;
    if (addr > (std::numeric_limits<uintptr_t>::max)() - bytes ||
        (addr + bytes) > (kMaxUserAddress + 1u))
        return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)))
        return false;
    if (mbi.State != MEM_COMMIT)
        return false;
    if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u ||
        (mbi.Protect & kReadProtectMask) == 0u)
        return false;
    const uintptr_t region_end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return (addr + bytes) <= region_end;
}

bool is_readable_addr_cached_locked(uintptr_t addr, std::size_t bytes) noexcept
{
    if (addr < 0x10000u || addr > kMaxUserAddress || bytes == 0u ||
        addr > (std::numeric_limits<uintptr_t>::max)() - bytes ||
        (addr + bytes) > (kMaxUserAddress + 1u)) {
        return false;
    }
    const uintptr_t end = addr + bytes;
    for (const auto& entry : g_script_bridge.region_cache) {
        if (addr >= entry.base && end <= entry.end)
            return true;
    }
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)))
        return false;
    if (mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u ||
        (mbi.Protect & kReadProtectMask) == 0u) {
        return false;
    }
    const uintptr_t region_base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    const uintptr_t region_end = region_base + mbi.RegionSize;
    if (end > region_end)
        return false;
    g_script_bridge.region_cache[g_script_bridge.region_cache_cursor] =
        ScriptReadableRegionEntry{region_base, region_end};
    g_script_bridge.region_cache_cursor =
        (g_script_bridge.region_cache_cursor + 1u) % g_script_bridge.region_cache.size();
    return true;
}

bool is_exec_in_image_bounds(uintptr_t addr, uint64_t img_base, uint32_t img_size) noexcept
{
    if (img_base == 0u || img_size == 0u || addr < img_base || addr >= img_base + img_size)
        return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)))
        return false;
    constexpr DWORD kExecMask =
        PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return mbi.State == MEM_COMMIT &&
           (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) == 0u &&
           (mbi.Protect & kExecMask) != 0u;
}

struct ScriptThreadProbeContext {
    void* script_thread = nullptr;
    uint64_t img_base = 0u;
    uint32_t img_size = 0u;
    bool want_script_hash = false;
    uint8_t vm_state = 0u;
    uintptr_t program = 0u;
    uint32_t range_count = 0u;
    uint32_t script_hash = 0u;
};

void probe_script_thread_thunk(void* user)
{
    auto& ctx = *static_cast<ScriptThreadProbeContext*>(user);
    const auto thread_addr = reinterpret_cast<uintptr_t>(ctx.script_thread);
    if (!is_readable_addr_cached_locked(thread_addr, 0x58u))
        return;

    std::memcpy(&ctx.vm_state, reinterpret_cast<const void*>(thread_addr + 0x10u), sizeof(ctx.vm_state));

    if (ctx.want_script_hash) {
        uintptr_t owner_thread = 0u;
        std::memcpy(&owner_thread, reinterpret_cast<const void*>(thread_addr + 0x08u), sizeof(owner_thread));
        if (owner_thread >= 0x10000u &&
            owner_thread <= (std::numeric_limits<uintptr_t>::max)() - 0x2BCu &&
            is_readable_addr_cached_locked(owner_thread + 0x2B8u, sizeof(ctx.script_hash))) {
            std::memcpy(&ctx.script_hash, reinterpret_cast<const void*>(owner_thread + 0x2B8u), sizeof(ctx.script_hash));
        }
    }

    if (ctx.vm_state != 1u)
        return;

    // Verify frame stack is non-empty (m_pCurrentFrame >= m_pFrameStackBase) before calling
    // vtable[4] (scrVmContext::GetProgram @ 0x003DD2E0), which walks backwards from +0x48.
    uintptr_t frame_base = 0u;
    uintptr_t cur_frame = 0u;
    std::memcpy(&frame_base, reinterpret_cast<const void*>(thread_addr + 0x40u), sizeof(frame_base));
    std::memcpy(&cur_frame, reinterpret_cast<const void*>(thread_addr + 0x48u), sizeof(cur_frame));
    if (frame_base < 0x10000u || cur_frame < frame_base)
        return;

    uintptr_t vtbl = 0u;
    std::memcpy(&vtbl, reinterpret_cast<const void*>(thread_addr), sizeof(vtbl));
    uintptr_t fn4 = 0u;
    if (vtbl != 0u && vtbl == g_script_bridge.cached_vtbl && g_script_bridge.cached_get_program_fn != 0u) {
        fn4 = g_script_bridge.cached_get_program_fn;
    } else {
        if (ctx.img_base == 0u || ctx.img_size == 0u ||
            vtbl < ctx.img_base || vtbl >= ctx.img_base + ctx.img_size ||
            !is_readable_addr_cached_locked(vtbl + 0x20u, sizeof(uintptr_t))) {
            return;
        }
        std::memcpy(&fn4, reinterpret_cast<const void*>(vtbl + 0x20u), sizeof(fn4));
        if (!is_exec_in_image_bounds(fn4, ctx.img_base, ctx.img_size))
            return;
        g_script_bridge.cached_vtbl = vtbl;
        g_script_bridge.cached_get_program_fn = fn4;
    }

    using GetProgramFn = uintptr_t (*)(void*);
    const uintptr_t prog = reinterpret_cast<GetProgramFn>(fn4)(ctx.script_thread);
    if (!is_readable_addr_cached_locked(prog, 0x150u))
        return;

    uint32_t count = 0u;
    uintptr_t tab = 0u;
    std::memcpy(&count, reinterpret_cast<const void*>(prog + 0x144u), sizeof(count));
    std::memcpy(&tab, reinterpret_cast<const void*>(prog + 0x148u), sizeof(tab));
    if (count == 0u || count > 64u || !is_readable_addr_cached_locked(tab, 24u))
        return;

    ctx.program = prog;
    ctx.range_count = count;
}

struct ScanProgramTaskFlagsContext {
    uintptr_t program = 0u;
    uint32_t range_count = 0u;
    uint8_t flags = 0u;
};

void scan_program_task_flags_thunk(void* user)
{
    auto& ctx = *static_cast<ScanProgramTaskFlagsContext*>(user);
    if (!is_readable_addr(ctx.program + 0x144u, 12u))
        return;

    uintptr_t tab = 0u;
    std::memcpy(&tab, reinterpret_cast<const void*>(ctx.program + 0x148u), sizeof(tab));
    const uint32_t count = std::min<uint32_t>(ctx.range_count, 64u);
    if (count == 0u || !is_readable_addr(tab, static_cast<std::size_t>(count) * 24u))
        return;

    struct TypeRangeEntry {
        uintptr_t mod;
        uint64_t reserved;
        uint32_t base_token;
        uint32_t end_token;
    };
    static_assert(sizeof(TypeRangeEntry) == 24u);

    constexpr uint32_t kRecStride = 136u;
    constexpr uint32_t kBatchCount = 64u;
    uint8_t flags = 0u;

    for (uint32_t i = 0u; i < count && flags != kScriptTaskFlagAll; ++i) {
        TypeRangeEntry e{};
        std::memcpy(&e, reinterpret_cast<const void*>(tab + static_cast<uintptr_t>(i) * sizeof(e)), sizeof(e));
        if (e.mod < 0x10000u || e.end_token <= e.base_token || (e.end_token - e.base_token) > 200000u)
            continue;
        if (!is_readable_addr(e.mod + 0x30u, sizeof(uintptr_t)))
            continue;
        uintptr_t recs = 0u;
        std::memcpy(&recs, reinterpret_cast<const void*>(e.mod + 0x30u), sizeof(recs));
        if (recs < 0x10000u)
            continue;

        for (uint32_t first = e.base_token; first < e.end_token && flags != kScriptTaskFlagAll; first += kBatchCount) {
            const uint32_t n = std::min<uint32_t>(kBatchCount, e.end_token - first);
            const uintptr_t blk =
                recs + static_cast<uintptr_t>(first - e.base_token) * static_cast<uintptr_t>(kRecStride);
            const std::size_t bytes = static_cast<std::size_t>(n) * kRecStride;
            if (!is_readable_addr(blk, bytes))
                break;
            for (uint32_t t = 0u; t < n; ++t) {
                uint64_t h = 0u;
                std::memcpy(&h,
                            reinterpret_cast<const void*>(blk + static_cast<uintptr_t>(t) * kRecStride + 0x10u),
                            sizeof(h));
                if (h == kScriptPedTaskTypeHash) {
                    flags |= kScriptTaskFlagPed;
                } else if (h == kScriptObjectTaskTypeHash) {
                    flags |= kScriptTaskFlagObject;
                } else if (h == kScriptVehicleTaskTypeHash) {
                    flags |= kScriptTaskFlagVehicle;
                }
                if (flags == kScriptTaskFlagAll)
                    break;
            }
        }
    }

    ctx.flags = flags;
}

uint8_t lookup_program_task_flags_locked(uintptr_t prog, uint32_t range_count) noexcept
{
    return g_script_bridge.program_cache.lookup_or_scan(
        prog,
        range_count,
        [](uintptr_t program, uint32_t ranges) noexcept -> std::optional<uint8_t> {
            ScanProgramTaskFlagsContext scan_ctx{program, ranges, 0u};
            const auto report = vise::core::invoke_guarded(scan_program_task_flags_thunk, &scan_ctx);
            if (report.faulted)
                return std::nullopt;
            return scan_ctx.flags;
        });
}

// Waits for any in-flight script_tick_detour() dispatch to exit and acquires
// dispatch_lock before resetting scheduler.rich_pin. script_tick_detour()
// mutates rich_pin under dispatch_lock (not g_core_dispatch_mutex); acquiring
// dispatch_lock outside g_core_dispatch_mutex preserves the lock order used by
// script_tick_detour().
void drain_and_reset_script_bridge_rich_pin(std::chrono::milliseconds timeout) noexcept
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (true) {
        if (g_script_bridge.in_dispatch.load(std::memory_order_acquire) == 0u &&
            !g_script_bridge.dispatch_lock.test_and_set(std::memory_order_acquire)) {
            g_script_bridge.scheduler.rich_pin.reset();
            g_script_bridge.dispatch_lock.clear(std::memory_order_release);
            return;
        }
        if (std::chrono::steady_clock::now() >= deadline)
            return;
        std::this_thread::yield();
    }
}

// Called on the script thread while a tick is due. True when the game script
// running now has a resource container (or when the profile names no check).
bool script_context_ready(std::chrono::steady_clock::time_point now) noexcept
{
    if (g_script_bridge.context_probe_faulted.load(std::memory_order_acquire))
        return false;
    void* const probe = g_script_bridge.context_probe.load(std::memory_order_acquire);
    if (!probe)
        return true;

    ScriptContextProbeCall call{reinterpret_cast<Gta6ScriptContainerFn>(probe), nullptr};
    const auto report = vise::core::invoke_guarded(script_context_probe_thunk, &call);
    if (report.faulted) {
        g_script_bridge.context_probe_faulted.store(true, std::memory_order_release);
        log_runtime_fault("script-context check faulted; script ticks stopped", probe, report);
        return false;
    }

    if (call.container != nullptr) {
        if (g_script_bridge.warned_waiting) {
            const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                now - g_script_bridge.waiting_since);
            try {
                log_runtime_message(VISE_LOG_INFO,
                                    "script ticks resumed: a game script with a resource container ran after " +
                                        std::to_string(waited.count()) + " ms");
            } catch (...) {
            }
        }
        g_script_bridge.waiting = false;
        g_script_bridge.warned_waiting = false;
        return true;
    }

    ++g_script_bridge.window_passed;
    if (!g_script_bridge.waiting) {
        g_script_bridge.waiting = true;
        g_script_bridge.waiting_since = now;
    } else if (!g_script_bridge.warned_waiting &&
               now - g_script_bridge.waiting_since >= std::chrono::seconds(5)) {
        g_script_bridge.warned_waiting = true;
        log_runtime_message(VISE_LOG_WARN,
                            "script ticks paused: no game script with a resource container has run for 5 s");
    }
    return false;
}

// For the first minute with the check on: how many ticks ran and how many
// script contexts were passed over, every 10 s.
void report_script_context_window(std::chrono::steady_clock::time_point now) noexcept
{
    if (!g_script_bridge.context_probe.load(std::memory_order_acquire))
        return;
    ++g_script_bridge.window_ticks;
    if (g_script_bridge.window_start == std::chrono::steady_clock::time_point{}) {
        g_script_bridge.window_start = now;
        return;
    }
    if (now - g_script_bridge.window_start < std::chrono::seconds(10))
        return;
    if (g_script_bridge.reports < 6u) {
        ++g_script_bridge.reports;
        try {
            log_runtime_message(VISE_LOG_INFO,
                                "script ticks: " + std::to_string(g_script_bridge.window_ticks) +
                                    " in the last 10 s; " + std::to_string(g_script_bridge.window_passed) +
                                    " game script contexts passed over (no resource container)");
        } catch (...) {
        }
    }
    g_script_bridge.window_start = now;
    g_script_bridge.window_ticks = 0u;
    g_script_bridge.window_passed = 0u;
}

void script_tick_detour(void* script_thread)
{
    auto* orig = reinterpret_cast<Gta6ScriptInterpFn>(g_script_bridge.original_interp.load(std::memory_order_acquire));

    // Dispatch VISE plugins BEFORE orig(script_thread) executes.
    // At entry to scrThread_interp (0x03DE2550), tls[0]+0x1478 == script_thread, m_vmState == 1,
    // and m_pCurrentFrame (+0x48) holds the live scrCodeFrame with a valid scrProgram*.
    // After orig(script_thread) returns, a finished frame has already popped +0x48 below
    // m_pFrameStackBase (+0x40), causing vtable[4]() (GetProgram) to walk off the frame stack.
    if (g_script_bridge.active.load(std::memory_order_acquire)) {
        thread_local bool in_vise_tick = false;
        if (!in_vise_tick && !g_script_bridge.dispatch_lock.test_and_set(std::memory_order_acquire)) {
            g_script_bridge.in_dispatch.fetch_add(1u, std::memory_order_acq_rel);
            struct DispatchScopeGuard {
                bool& reentrancy_flag;
                ~DispatchScopeGuard() noexcept
                {
                    reentrancy_flag = false;
                    g_script_bridge.in_dispatch.fetch_sub(1u, std::memory_order_acq_rel);
                    g_script_bridge.dispatch_lock.clear(std::memory_order_release);
                }
            } guard{in_vise_tick};

            if (g_script_bridge.active.load(std::memory_order_acquire) && g_script_bridge.core) {
                const auto now = std::chrono::steady_clock::now();
                const bool due =
                    !g_script_bridge.scheduler.initialized_clock ||
                    now >= g_script_bridge.scheduler.next_tick;
                // While a full rich thread is pinned and still inside the fallback
                // window, every other thread is one pointer compare and nothing else.
                const auto thread_key = reinterpret_cast<uintptr_t>(script_thread);
                const auto pin_gate = g_script_bridge.scheduler.rich_pin.observe(
                    now, g_script_bridge.scheduler.tick_interval, thread_key, due);
                // A due tick also waits for a game script that has a resource container
                // (see script_context_ready). The interpreter's caller (0x03DE1F10) has
                // already made this script the current one, so the check holds before
                // orig() runs. Only such scripts reach the scheduler, which still prefers
                // the rich gameplay script among them. The pinned thread is always
                // among those that get checked, so a reused scrThread* cannot stay pinned.
                if (pin_gate == vise::core::RichThreadPin::Gate::proceed && due) {
                    if (!has_valid_title_thread_tls() || !script_context_ready(now)) {
                        g_script_bridge.scheduler.rich_pin.note_context_blocked(
                            now, g_script_bridge.scheduler.tick_interval, thread_key);
                    } else {
                        ScriptThreadProbeContext probe{};
                        probe.script_thread = script_thread;
                        probe.img_base = g_script_bridge.image_base;
                        probe.img_size = g_script_bridge.image_size;
                        probe.want_script_hash = !g_script_bridge.logged_rich_program.load(std::memory_order_relaxed);
                        const auto probe_report = vise::core::invoke_guarded(probe_script_thread_thunk, &probe);
                        if (probe_report.faulted) {
                            g_script_bridge.region_cache.fill(ScriptReadableRegionEntry{});
                            g_script_bridge.region_cache_cursor = 0u;
                            g_script_bridge.cached_vtbl = 0u;
                            g_script_bridge.cached_get_program_fn = 0u;
                        }
                        const uint8_t task_flags =
                            (!probe_report.faulted && probe.vm_state == 1u && probe.program != 0u)
                                ? lookup_program_task_flags_locked(probe.program, probe.range_count)
                                : 0u;

                        const bool vm_running = (!probe_report.faulted && probe.vm_state == 1u);
                        const bool has_ped = (task_flags & kScriptTaskFlagPed) != 0u;
                        const bool has_obj = (task_flags & kScriptTaskFlagObject) != 0u;
                        const bool has_veh = (task_flags & kScriptTaskFlagVehicle) != 0u;

                        const auto decision = g_script_bridge.scheduler.evaluate(
                            now, vm_running, has_ped, has_obj, has_veh);
                        const bool full_rich =
                            (decision == vise::core::ScriptTickDecision::dispatch_rich) &&
                            vm_running && has_ped && has_obj && has_veh;
                        g_script_bridge.scheduler.rich_pin.note_probed(
                            now, thread_key, full_rich);

                        if (vise::core::is_dispatch_decision(decision)) {
                            if (vm_running && has_ped && has_veh &&
                                !g_script_bridge.logged_rich_program.exchange(true, std::memory_order_acq_rel)) {
                                try {
                                    log_runtime_info(
                                        "script-thread bridge locked onto rich scrProgram=" +
                                        format_hex_u64(static_cast<uint64_t>(probe.program)) +
                                        " (script_hash=" + format_hex_u32(probe.script_hash) +
                                        ", ped_task=" + std::string(has_ped ? "true" : "false") +
                                        ", obj_task=" + std::string(has_obj ? "true" : "false") +
                                        ", veh_task=" + std::string(has_veh ? "true" : "false") +
                                        ", ranges=" + std::to_string(probe.range_count) + ")");
                                } catch (...) {
                                }
                            }

                            const double dt_seconds = g_script_bridge.scheduler.commit_dispatch(now);

                            in_vise_tick = true;
                            try {
                                std::lock_guard<std::mutex> core_lock(g_core_dispatch_mutex);
                                if (g_script_bridge.active.load(std::memory_order_acquire) && g_script_bridge.core) {
                                    (void)g_script_bridge.core->dispatch(dt_seconds);
                                    // Game text labels a script gave words: point them
                                    // at those words again if the game reloaded its
                                    // tables (at most once a second).
                                    if (g_script_bridge.text_labels)
                                        vise::core::keep_text_labels(*g_script_bridge.text_labels, now);
                                }
                            } catch (...) {
                            }
                            in_vise_tick = false;

                            const uint64_t ticks =
                                g_script_bridge.total_ticks.fetch_add(1u, std::memory_order_relaxed) + 1u;
                            g_tick_count.store(ticks, std::memory_order_relaxed);
                            report_script_context_window(now);
                        }
                    }
                }
            }
        }
    }

    if (orig)
        orig(script_thread);
}

std::string path_to_utf8(const std::filesystem::path& path)
{
    const auto utf8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(utf8.data()), utf8.size());
}

std::filesystem::path utf8_to_path(std::string_view utf8)
{
    std::u8string u8;
    u8.reserve(utf8.size());
    for (char ch : utf8)
        u8.push_back(static_cast<char8_t>(static_cast<unsigned char>(ch)));
    return std::filesystem::path(u8);
}

std::string format_hex_u32(uint32_t value)
{
    static constexpr char digits[] = "0123456789ABCDEF";
    std::string out = "0x00000000";
    for (std::size_t i = 0; i < 8u; ++i) {
        const unsigned shift = static_cast<unsigned>((7u - i) * 4u);
        out[2u + i] = digits[(value >> shift) & 0x0Fu];
    }
    return out;
}

std::string format_hex_u64(uint64_t value)
{
    static constexpr char digits[] = "0123456789ABCDEF";
    std::string out = "0x0000000000000000";
    for (std::size_t i = 0; i < 16u; ++i) {
        const unsigned shift = static_cast<unsigned>((15u - i) * 4u);
        out[2u + i] = digits[(value >> shift) & 0x0Fu];
    }
    return out;
}

struct CodeHeaderCopy {
    const void* src = nullptr;
    void* dst = nullptr;
    std::size_t length = 0u;
};

void copy_code_headers_thunk(void* user)
{
    auto& copy = *static_cast<CodeHeaderCopy*>(user);
    std::memcpy(copy.dst, copy.src, copy.length);
}

// Appends the readable runs of [rva, rva + size): committed, readable, no
// guard page. Neighbouring readable regions are one run even when their
// protections differ (a hooked page), so a pattern isn't cut in two.
void append_readable_runs(uint64_t image_base, uint32_t rva, uint32_t size,
                          std::vector<vise::core::CodeRange>& out)
{
    constexpr DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                               PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                               PAGE_EXECUTE_WRITECOPY;
    const uint64_t end = image_base + rva + size;
    uint64_t cursor = image_base + rva;
    uint64_t run_start = 0u;
    bool in_run = false;
    const auto close_run = [&](uint64_t run_end) {
        if (in_run && run_end > run_start) {
            out.push_back(vise::core::CodeRange{static_cast<uint32_t>(run_start - image_base),
                                                static_cast<uint32_t>(run_end - run_start)});
        }
        in_run = false;
    };
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<const void*>(static_cast<uintptr_t>(cursor)), &mbi,
                         sizeof(mbi)) == 0)
            break;
        const uint64_t region_end = std::min<uint64_t>(
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mbi.BaseAddress)) + mbi.RegionSize,
            end);
        if (region_end <= cursor)
            break;
        const bool ok = mbi.State == MEM_COMMIT &&
                        (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) == 0u &&
                        (mbi.Protect & readable) != 0u;
        if (ok && !in_run) {
            run_start = cursor;
            in_run = true;
        } else if (!ok) {
            close_run(cursor);
        }
        cursor = region_end;
    }
    close_run(cursor);
}

// The game's executable code, for the profile's code patterns: the readable
// parts of the executable sections its headers list. Empty, with `problem`
// set, when the headers can't be read or no code can.
std::vector<vise::core::CodeRange> game_code_ranges(uint64_t image_base, uint32_t image_size,
                                                    std::string& problem)
{
    constexpr std::size_t header_bytes = 0x1000u;
    std::array<std::byte, header_bytes> headers{};
    CodeHeaderCopy copy{reinterpret_cast<const void*>(static_cast<uintptr_t>(image_base)),
                        headers.data(), header_bytes};
    if (image_size < header_bytes ||
        !is_readable_addr(static_cast<uintptr_t>(image_base), header_bytes) ||
        vise::core::invoke_guarded(copy_code_headers_thunk, &copy).faulted) {
        problem = "the game's headers can't be read";
        return {};
    }
    const auto sections = vise::core::executable_code_ranges(headers, image_size);
    std::vector<vise::core::CodeRange> runs;
    for (const auto& section : sections)
        append_readable_runs(image_base, section.rva, section.size, runs);
    if (runs.empty())
        problem = sections.empty() ? "the game's headers list no executable code"
                                   : "none of the game's code can be read";
    return runs;
}

struct LocateCall {
    std::span<const vise::core::LocatorStep> steps;
    const vise::core::LocatorImage* image = nullptr;
    vise::core::LocatorResult result{};
};

void locate_thunk(void* user)
{
    auto& call = *static_cast<LocateCall*>(user);
    call.result = vise::core::locate_code(call.steps, *call.image);
}

// Runs a locator on the game's code, under the fault guard.
vise::core::LocatorResult locate_in_game(std::span<const vise::core::LocatorStep> steps,
                                         uint64_t image_base, uint32_t image_size,
                                         std::span<const vise::core::CodeRange> code)
{
    const vise::core::LocatorImage image{
        std::span<const std::byte>(
            reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(image_base)), image_size),
        code};
    LocateCall call{steps, &image, {}};
    const auto report = vise::core::invoke_guarded(locate_thunk, &call);
    if (report.faulted) {
        vise::core::LocatorResult failed{};
        failed.error = "reading the game's code faulted (" +
                       vise::core::format_fault_report(report) + ")";
        return failed;
    }
    return std::move(call.result);
}

// ---------------------------------------------------------------------------
// Native watch: read-only logging of selected game natives.
//
// Each profile "native_watch" entry hooks one native handler with a NearHook.
// When the game calls it, the detour logs the call's argument slots and a few
// levels of memory behind each pointer argument, then runs the original
// handler unchanged. It only reads, through guarded copies of committed,
// readable pages, and changes nothing the game sees.
// ---------------------------------------------------------------------------

struct NativeWatchState {
    std::string name;
    uint64_t image_base = 0u;
    uint64_t image_size = 0u;
    vise::core::NearHook hook;
    std::atomic<void*> original{nullptr};
    std::atomic<uint32_t> calls{0u};
    std::atomic<uint32_t> dumps{0u};
    std::atomic<uint64_t> last_fingerprint{0u};
};

std::atomic<uint32_t> g_native_watch_in_flight{0u};

// Full dumps per native; later calls are only counted, as are repeats of the
// call dumped last.
constexpr uint32_t kNativeWatchMaxDumps = 24u;
constexpr std::size_t kNativeWatchMaxLines = 80u;
constexpr int kNativeWatchMaxDepth = 3;

struct GuardedCopy {
    const void* src = nullptr;
    void* dst = nullptr;
    std::size_t length = 0u;
};

void guarded_copy_thunk(void* user)
{
    auto& copy = *static_cast<GuardedCopy*>(user);
    std::memcpy(copy.dst, copy.src, copy.length);
}

bool watch_address_plausible(uint64_t address) noexcept
{
    return address >= 0x10000u && address <= 0x00007FFFFFFEFFFFull;
}

// Committed and readable, with no guard page (touching one would take the
// guard away from the thread that owns it).
bool watch_range_readable(uint64_t address, std::size_t length) noexcept
{
    constexpr DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                               PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                               PAGE_EXECUTE_WRITECOPY;
    const uint64_t end = address + length;
    if (end < address)
        return false;
    uint64_t cursor = address;
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<const void*>(static_cast<uintptr_t>(cursor)), &mbi,
                         sizeof(mbi)) == 0)
            return false;
        if (mbi.State != MEM_COMMIT)
            return false;
        if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u || (mbi.Protect & readable) == 0u)
            return false;
        const uint64_t region_end =
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mbi.BaseAddress)) + mbi.RegionSize;
        if (region_end <= cursor)
            return false;
        cursor = region_end;
    }
    return true;
}

// Copies up to `length` bytes from `address`; when the whole range isn't
// readable, falls back to the bytes before the next page boundary. Returns the
// number of bytes copied (0 when nothing could be read).
std::size_t watch_read(uint64_t address, void* out, std::size_t length) noexcept
{
    if (length == 0u || !watch_address_plausible(address))
        return 0u;
    std::size_t want = length;
    if (!watch_range_readable(address, want)) {
        const uint64_t to_page_end = 0x1000u - (address & 0xFFFu);
        if (to_page_end >= want || !watch_range_readable(address, to_page_end))
            return 0u;
        want = static_cast<std::size_t>(to_page_end);
    }
    GuardedCopy copy{reinterpret_cast<const void*>(static_cast<uintptr_t>(address)), out, want};
    return vise::core::invoke_guarded(guarded_copy_thunk, &copy).faulted ? 0u : want;
}

std::string format_hex_compact(uint64_t value)
{
    static constexpr char digits[] = "0123456789ABCDEF";
    if (value == 0u)
        return "0";
    char buf[16];
    std::size_t n = 0u;
    while (value != 0u) {
        buf[n++] = digits[value & 0x0Fu];
        value >>= 4u;
    }
    std::string out = "0x";
    while (n > 0u)
        out.push_back(buf[--n]);
    return out;
}

bool watch_in_image(const NativeWatchState& w, uint64_t value) noexcept
{
    return w.image_size != 0u && value >= w.image_base && value < w.image_base + w.image_size;
}

std::string format_watch_qword(const NativeWatchState& w, uint64_t value)
{
    if (watch_in_image(w, value))
        return "M+" + format_hex_compact(value - w.image_base);
    return format_hex_compact(value);
}

bool watch_text_byte(unsigned char c) noexcept
{
    return c >= 0x20u && c < 0x7Fu;
}

// A run of printable ASCII (one byte or one UTF-16 unit per char) that ends in
// a terminator or the buffer, at least 4 chars, at least 3 of them letters.
std::string watch_text_run(const unsigned char* bytes, std::size_t size, std::size_t stride)
{
    std::string text;
    std::size_t letters = 0u;
    std::size_t i = 0u;
    for (; i + stride <= size; i += stride) {
        const unsigned char c = bytes[i];
        if (!watch_text_byte(c) || (stride == 2u && bytes[i + 1u] != 0u))
            break;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))
            ++letters;
        text.push_back(static_cast<char>(c));
    }
    const bool terminated =
        i + stride > size || (bytes[i] == 0u && (stride == 1u || bytes[i + 1u] == 0u));
    if (text.size() < 4u || letters < 3u || !terminated)
        return {};
    if (text.size() > 96u) {
        text.resize(96u);
        text += "...";
    }
    return text;
}

// Text found at `address`: a C string, a UTF-16 string, or a script string
// with its chars after a 0x28-byte header (count at +8, stride at +0x10).
std::string describe_watch_text(uint64_t address)
{
    unsigned char bytes[0x28u + 0xC0u]{};
    const std::size_t got = watch_read(address, bytes, sizeof(bytes));
    if (got == 0u)
        return {};
    std::string text = watch_text_run(bytes, std::min<std::size_t>(got, 0xC0u), 1u);
    if (!text.empty())
        return "\"" + text + "\"";
    text = watch_text_run(bytes, std::min<std::size_t>(got, 0xC0u), 2u);
    if (!text.empty())
        return "u\"" + text + "\"";
    if (got > 0x28u) {
        uint32_t count = 0u;
        uint32_t stride = 0u;
        std::memcpy(&count, bytes + 8u, sizeof(count));
        std::memcpy(&stride, bytes + 0x10u, sizeof(stride));
        const std::size_t body = got - 0x28u;
        if (stride == 1u || stride == 2u) {
            text = watch_text_run(bytes + 0x28u, body, stride);
            if (!text.empty())
                return "str(count=" + std::to_string(count) + ",stride=" +
                       std::to_string(stride) + ")\"" + text + "\"";
        }
        text = watch_text_run(bytes + 0x28u, body, 1u);
        if (!text.empty())
            return "+0x28\"" + text + "\"";
    }
    return {};
}

struct WatchDump {
    const NativeWatchState* w = nullptr;
    std::string out;
    std::size_t lines = 0u;
    bool truncated = false;
};

void watch_emit(WatchDump& d, int depth, const std::string& line)
{
    if (d.lines >= kNativeWatchMaxLines) {
        d.truncated = true;
        return;
    }
    d.out += "\n  ";
    d.out.append(static_cast<std::size_t>(depth) * 2u, ' ');
    d.out += line;
    ++d.lines;
}

struct WatchNode {
    uint64_t address = 0u;
    int depth = 0;
    std::string path;
};

// Level by level from `root`, so every field of the object shows before the
// line budget runs out: one line of qwords per object (16, 8, then 6), with
// any text found there. Heap pointers are followed down to
// kNativeWatchMaxDepth; pointers into the game image (type descriptors,
// vtables) only from the root, and nothing behind them. The deepest level is
// printed only when it holds text. Paths read as arg0+0x18+0x10: the qword at
// offset 0x18 of arg0, then offset 0x10 of what it points to.
void watch_dump_tree(WatchDump& d, uint64_t root, const std::string& root_path)
{
    static constexpr std::size_t qwords_at_depth[] = {16u, 8u, 6u};
    static_assert(sizeof(qwords_at_depth) / sizeof(qwords_at_depth[0]) ==
                  static_cast<std::size_t>(kNativeWatchMaxDepth));

    std::vector<WatchNode> queue;
    std::vector<uint64_t> seen;
    queue.push_back(WatchNode{root, 0, root_path});
    for (std::size_t head = 0u; head < queue.size(); ++head) {
        if (d.lines >= kNativeWatchMaxLines) {
            d.truncated = true;
            return;
        }
        const WatchNode node = queue[head];
        if (std::find(seen.begin(), seen.end(), node.address) != seen.end())
            continue;
        seen.push_back(node.address);

        const std::string text = describe_watch_text(node.address);
        if (node.depth >= kNativeWatchMaxDepth) {
            if (!text.empty())
                watch_emit(d, node.depth,
                           node.path + " -> " + format_hex_compact(node.address) + " text " + text);
            continue;
        }

        const std::size_t want = qwords_at_depth[node.depth];
        uint64_t q[16]{};
        const std::size_t got =
            watch_read(node.address, q, want * sizeof(uint64_t)) / sizeof(uint64_t);
        std::string line = node.path + " -> " + format_watch_qword(*d.w, node.address) + ":";
        if (got == 0u) {
            watch_emit(d, node.depth, line + " unreadable");
            continue;
        }
        for (std::size_t i = 0u; i < got; ++i)
            line += " " + format_watch_qword(*d.w, q[i]);
        if (!text.empty())
            line += "  text " + text;
        watch_emit(d, node.depth, line);

        if (watch_in_image(*d.w, node.address))
            continue; // what an image pointer leads to is the game's own data
        for (std::size_t i = 0u; i < got; ++i) {
            const uint64_t v = q[i];
            if (!watch_address_plausible(v) || (v & 7u) != 0u)
                continue;
            if (watch_in_image(*d.w, v) && node.depth != 0)
                continue;
            if (queue.size() >= 512u)
                break;
            queue.push_back(
                WatchNode{v, node.depth + 1, node.path + "+" + format_hex_compact(i * 8u)});
        }
    }
}

uint64_t watch_fingerprint(const uint64_t* words, std::size_t count) noexcept
{
    uint64_t h = 0xCBF29CE484222325ull;
    for (std::size_t i = 0u; i < count; ++i) {
        h ^= words[i];
        h *= 0x100000001B3ull;
    }
    return h;
}

// Logs one call before the original runs. Returns true when it was dumped (so
// the result is logged too).
bool native_watch_log_call(NativeWatchState& w, Gta6NativeCallCtx* ctx, uint32_t call_no)
{
    if (w.dumps.load(std::memory_order_relaxed) >= kNativeWatchMaxDumps)
        return false;

    Gta6NativeCallCtx frame{};
    if (watch_read(reinterpret_cast<uintptr_t>(ctx), &frame, sizeof(frame)) != sizeof(frame))
        return false;
    const auto argc = static_cast<std::size_t>(
        std::clamp<int32_t>(frame.arg_count, 0, static_cast<int32_t>(VISE_NATIVE_MAX_ARGS)));
    uint64_t args[VISE_NATIVE_MAX_ARGS]{};
    const std::size_t args_read =
        argc == 0u ? 0u
                   : watch_read(reinterpret_cast<uintptr_t>(frame.args), args,
                                argc * sizeof(uint64_t)) / sizeof(uint64_t);

    // Fingerprint: the argument slots plus the first 0x60 bytes behind the first one.
    uint64_t print_words[VISE_NATIVE_MAX_ARGS + 12u]{};
    std::memcpy(print_words, args, args_read * sizeof(uint64_t));
    if (args_read > 0u)
        (void)watch_read(args[0], print_words + args_read, 12u * sizeof(uint64_t));
    const uint64_t print = watch_fingerprint(print_words, args_read + 12u);
    if (w.last_fingerprint.exchange(print, std::memory_order_relaxed) == print &&
        w.dumps.load(std::memory_order_relaxed) > 0u)
        return false;
    // Take a dump slot only while one is left, so calls on several threads at
    // once can't go past the limit.
    uint32_t taken = w.dumps.load(std::memory_order_relaxed);
    do {
        if (taken >= kNativeWatchMaxDumps)
            return false;
    } while (!w.dumps.compare_exchange_weak(taken, taken + 1u, std::memory_order_relaxed));
    const uint32_t dump_no = taken + 1u;

    WatchDump d{};
    d.w = &w;
    d.out = "native watch: " + w.name + " call #" + std::to_string(call_no) + " (dump " +
            std::to_string(dump_no) + "/" + std::to_string(kNativeWatchMaxDumps) + ") thread=" +
            std::to_string(GetCurrentThreadId()) + " argc=" + std::to_string(frame.arg_count) +
            " args=[";
    for (std::size_t i = 0u; i < args_read; ++i) {
        if (i != 0u)
            d.out += " ";
        d.out += format_watch_qword(w, args[i]);
    }
    d.out += "]";
    for (std::size_t i = 0u; i < args_read; ++i) {
        if (!watch_address_plausible(args[i]))
            continue;
        watch_dump_tree(d, args[i], "arg" + std::to_string(i));
    }
    if (d.truncated)
        d.out += "\n  (more lines left out)";
    log_runtime_message(VISE_LOG_INFO, d.out);
    return true;
}

void native_watch_log_result(NativeWatchState& w,
                             Gta6NativeCallCtx* ctx,
                             uint32_t call_no,
                             uint64_t rax)
{
    Gta6NativeCallCtx frame{};
    std::string line = "native watch: " + w.name + " call #" + std::to_string(call_no) +
                       " returned rax=" + format_watch_qword(w, rax);
    if (watch_read(reinterpret_cast<uintptr_t>(ctx), &frame, sizeof(frame)) == sizeof(frame)) {
        uint64_t result[2]{};
        const std::size_t got =
            watch_read(reinterpret_cast<uintptr_t>(frame.result), result, sizeof(result)) /
            sizeof(uint64_t);
        line += " result=[";
        for (std::size_t i = 0u; i < got; ++i) {
            if (i != 0u)
                line += " ";
            line += format_watch_qword(w, result[i]);
        }
        line += "]";
    }
    log_runtime_message(VISE_LOG_INFO, line);
}

// Entered from the NearHook stub as detour(ctx, state). Runs the original
// handler exactly once whatever the logging does.
uint64_t native_watch_detour(Gta6NativeCallCtx* ctx, NativeWatchState* w)
{
    using HandlerWithRax = uint64_t (*)(Gta6NativeCallCtx*);
    g_native_watch_in_flight.fetch_add(1u, std::memory_order_acq_rel);
    const auto original =
        reinterpret_cast<HandlerWithRax>(w->original.load(std::memory_order_acquire));
    const uint32_t call_no = w->calls.fetch_add(1u, std::memory_order_relaxed) + 1u;

    bool dumped = false;
    try {
        dumped = native_watch_log_call(*w, ctx, call_no);
    } catch (...) {
        dumped = false;
    }

    const uint64_t rax = original != nullptr ? original(ctx) : 0u;

    if (dumped) {
        try {
            native_watch_log_result(*w, ctx, call_no, rax);
        } catch (...) {
        }
    }
    g_native_watch_in_flight.fetch_sub(1u, std::memory_order_acq_rel);
    return rax;
}

// Keeps vise_core loaded until the game exits. Taken before the first watch
// goes live: a game thread can be inside a hook's stub or detour at any time,
// even outside the in-flight count, so the module must never unload after.
bool pin_vise_core() noexcept
{
    HMODULE self = nullptr;
    return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                              reinterpret_cast<LPCWSTR>(&native_watch_detour), &self) != 0;
}

// Removes the watches and waits briefly for calls still inside a detour, so
// their logging is done before shutdown goes on. vise_core is already pinned
// (see pin_vise_core), so a thread still on its way through never runs
// unloaded code.
void remove_native_watches(std::vector<NativeWatchState*>& watches) noexcept
{
    if (watches.empty())
        return;
    bool all_removed = true;
    for (auto* state : watches) {
        const bool removed = state->hook.uninstall();
        all_removed = all_removed && removed;
        try {
            log_runtime_message(VISE_LOG_INFO,
                                "native watch: " + state->name + " called " +
                                    std::to_string(state->calls.load(std::memory_order_relaxed)) +
                                    " times, " +
                                    std::to_string(state->dumps.load(std::memory_order_relaxed)) +
                                    " logged" + (removed ? "" : " (hook could not be removed)"));
        } catch (...) {
        }
    }
    watches.clear();

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    while (g_native_watch_in_flight.load(std::memory_order_acquire) != 0u &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    const bool drained = g_native_watch_in_flight.load(std::memory_order_acquire) == 0u;
    if (all_removed && drained)
        return;
    log_runtime_message(VISE_LOG_WARN,
                        std::string_view("native watch: a hook or a call is still in place; "
                                         "vise_core stays loaded until the game exits"));
}

// Removes the watches when the worker leaves their scope by any path.
struct NativeWatchRemoval {
    std::vector<NativeWatchState*>& watches;
    ~NativeWatchRemoval() noexcept { remove_native_watches(watches); }
};

std::string_view log_level_label(vise_log_level_t level) noexcept
{
    switch (level) {
    case VISE_LOG_TRACE: return "TRACE";
    case VISE_LOG_DEBUG: return "DEBUG";
    case VISE_LOG_INFO:  return "INFO";
    case VISE_LOG_WARN:  return "WARN";
    case VISE_LOG_ERROR: return "ERROR";
    default:             return "INFO";
    }
}

std::string format_config_summary(const vise::core::CoreConfig& config)
{
    return "tick_hz=" + std::to_string(config.tick_hz) +
           " poll_interval_ms=" + std::to_string(config.poll_interval_ms) +
           " log_level=" + std::string(log_level_label(config.min_log_level)) +
           " enable_luau_watch=" + std::string(config.enable_luau_watch ? "true" : "false") +
           " enable_overlay=" + std::string(config.enable_overlay ? "true" : "false") +
           " profiles_dir='" + config.profiles_dir +
           "' plugins_dir='" + config.plugins_dir +
           "' scripts_dir='" + config.scripts_dir + "'";
}

bool read_native_map_file(const std::filesystem::path& path,
                          std::string& out_contents,
                          std::string& out_error)
{
    constexpr std::size_t max_native_map_bytes = 16u * 1024u * 1024u;

    std::error_code ec;
    if (std::filesystem::is_directory(path, ec)) {
        out_error = "native map path is a directory";
        return false;
    }

    std::ifstream stream(path, std::ios::in | std::ios::binary);
    if (!stream.is_open()) {
        out_error = "failed to open native map file";
        return false;
    }

    out_contents.clear();
    std::array<char, 4096> buffer{};
    while (stream) {
        stream.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize count = stream.gcount();
        if (count > 0) {
            const auto chunk_size = static_cast<std::size_t>(count);
            if (out_contents.size() > max_native_map_bytes - chunk_size) {
                out_error = "native map file exceeds maximum supported size";
                return false;
            }
            out_contents.append(buffer.data(), chunk_size);
        }
    }

    if (stream.bad()) {
        out_error = "failed to read native map file";
        return false;
    }

    return true;
}

std::optional<std::filesystem::path> module_directory(HMODULE module)
{
    if (!module)
        return std::nullopt;

    std::size_t capacity = 512u;
    while (capacity <= 32768u) {
        std::wstring buffer(capacity, L'\0');
        const DWORD written = GetModuleFileNameW(
            module, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (written == 0u)
            return std::nullopt;
        if (static_cast<std::size_t>(written) < buffer.size()) {
            buffer.resize(static_cast<std::size_t>(written));
            return std::filesystem::path(buffer).parent_path();
        }
        capacity *= 2u;
    }

    return std::nullopt;
}

class CoreRuntime {
public:
    CoreRuntime() = default;

    ~CoreRuntime()
    {
        // During abnormal process termination without an explicit shutdown,
        // avoid std::terminate from a joinable thread handle.
        if (worker_.joinable())
            worker_.detach();
    }

    CoreRuntime(const CoreRuntime&) = delete;
    CoreRuntime& operator=(const CoreRuntime&) = delete;

    int bootstrap(const wchar_t* root_dir)
    {
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        if (active_)
            return 1;

        std::filesystem::path root_path;
        if (root_dir != nullptr && root_dir[0] != L'\0') {
            root_path = std::filesystem::path(root_dir);
        } else {
            const auto dir = module_directory(g_core_module);
            if (!dir.has_value() || dir->empty()) {
                g_state.store(VISE_CORE_FAILED, std::memory_order_release);
                return 0;
            }
            root_path = *dir;
        }

        if (!root_path.is_absolute()) {
            std::error_code abs_ec;
            const auto abs_root = std::filesystem::absolute(root_path, abs_ec);
            if (!abs_ec && !abs_root.empty())
                root_path = abs_root;
        }

        std::error_code dir_ec;
        if (!std::filesystem::is_directory(root_path, dir_ec) || dir_ec) {
            g_state.store(VISE_CORE_FAILED, std::memory_order_release);
            return 0;
        }

        if (!open_log(root_path / L"vise.log")) {
            g_state.store(VISE_CORE_FAILED, std::memory_order_release);
            return 0;
        }

        log(VISE_LOG_INFO, "vise_core bootstrap started; root=" + path_to_utf8(root_path));

        const auto config_result = vise::core::load_core_config_file(root_path / L"vise.ini");
        vise::core::CoreConfig config{};
        if (config_result.ok) {
            config = config_result.config;
            if (config_result.file_found) {
                log(VISE_LOG_INFO,
                    "loaded config from 'vise.ini': " + format_config_summary(config));
            } else {
                log(VISE_LOG_INFO,
                    "vise.ini not found; using defaults: " + format_config_summary(config));
            }
        } else {
            log(VISE_LOG_WARN,
                "failed to parse 'vise.ini' (" + config_result.error +
                    "); falling back to defaults: " + format_config_summary(config));
        }
        min_log_level_.store(static_cast<int32_t>(config.min_log_level),
                             std::memory_order_relaxed);

        auto loaded = load_profiles_and_maps(root_path / utf8_to_path(config.profiles_dir));

        g_loaded_plugins.store(0u, std::memory_order_relaxed);
        g_failed_plugins.store(0u, std::memory_order_relaxed);
        g_matched_image_base.store(0u, std::memory_order_relaxed);
        g_tick_count.store(0u, std::memory_order_relaxed);
        g_luau_watch_active.store(0u, std::memory_order_relaxed);
        g_state.store(VISE_CORE_WAITING_FOR_IMAGE, std::memory_order_release);

        {
            std::lock_guard<std::mutex> wait_lock(wait_mutex_);
            stop_requested_ = false;
        }

        try {
            worker_ = std::thread(&CoreRuntime::worker_main,
                                  this,
                                  root_path,
                                  config,
                                  std::move(loaded.profiles),
                                  std::move(loaded.native_maps));
        } catch (...) {
            log(VISE_LOG_ERROR, "failed to spawn vise_core worker thread");
            g_state.store(VISE_CORE_FAILED, std::memory_order_release);
            close_log();
            return 0;
        }

        active_ = true;
        return 1;
    }

    void shutdown()
    {
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        if (!active_) {
            g_state.store(VISE_CORE_STOPPED, std::memory_order_release);
            return;
        }

        {
            std::lock_guard<std::mutex> wait_lock(wait_mutex_);
            stop_requested_ = true;
        }
        wait_cv_.notify_all();

        if (worker_.joinable()) {
            if (worker_.get_id() == std::this_thread::get_id()) {
                worker_.detach();
            } else {
                worker_.join();
            }
        }

        g_loaded_plugins.store(0u, std::memory_order_relaxed);
        g_failed_plugins.store(0u, std::memory_order_relaxed);
        g_matched_image_base.store(0u, std::memory_order_relaxed);
        g_tick_count.store(0u, std::memory_order_relaxed);
        g_luau_watch_active.store(0u, std::memory_order_relaxed);
        g_state.store(VISE_CORE_STOPPED, std::memory_order_release);
        active_ = false;

        log(VISE_LOG_INFO, "vise_core shutdown complete");
        close_log();
    }

    void log_error(std::string_view message) noexcept
    {
        try {
            log(VISE_LOG_ERROR, message);
        } catch (...) {
        }
    }

    void log_info(std::string_view message) noexcept
    {
        try {
            log(VISE_LOG_INFO, message);
        } catch (...) {
        }
    }

    void log_message(vise_log_level_t level, std::string_view message) noexcept
    {
        try {
            log(level, message);
        } catch (...) {
        }
    }

private:
    bool open_log(const std::filesystem::path& path)
    {
        std::lock_guard<std::mutex> lock(log_mutex_);
        if (log_stream_.is_open())
            log_stream_.close();
        log_stream_.open(path, std::ios::out | std::ios::trunc | std::ios::binary);
        return log_stream_.is_open();
    }

    void close_log()
    {
        std::lock_guard<std::mutex> lock(log_mutex_);
        if (log_stream_.is_open()) {
            log_stream_.flush();
            log_stream_.close();
        }
    }

    void log(vise_log_level_t level, std::string_view message)
    {
        std::lock_guard<std::mutex> lock(log_mutex_);
        if (!log_stream_.is_open())
            return;

        const std::string_view label = log_level_label(level);
        log_stream_.write("[", 1);
        log_stream_.write(label.data(), static_cast<std::streamsize>(label.size()));
        log_stream_.write("] ", 2);
        if (!message.empty())
            log_stream_.write(message.data(), static_cast<std::streamsize>(message.size()));
        log_stream_.write("\n", 1);
        log_stream_.flush();
    }

    static void plugin_log_sink(void* context,
                                vise_log_level_t level,
                                vise_str_view_t message) noexcept
    {
        if (!context)
            return;
        try {
            auto* self = static_cast<CoreRuntime*>(context);
            const int32_t threshold = self->min_log_level_.load(std::memory_order_relaxed);
            if (static_cast<int32_t>(level) < threshold)
                return;
            std::string_view view;
            if (message.data != nullptr && message.len > 0u)
                view = std::string_view(message.data, message.len);
            self->log(level, view);
        } catch (...) {
        }
    }

    struct ProfileCatalog {
        std::vector<vise::core::Profile> profiles;
        std::vector<vise::core::NativeMapParseResult> native_maps;
    };

    ProfileCatalog load_profiles_and_maps(const std::filesystem::path& profiles_dir)
    {
        ProfileCatalog catalog{};

        auto dir_result = vise::core::load_profiles_from_directory(profiles_dir);
        if (!dir_result.directory_available) {
            log(VISE_LOG_WARN,
                "profiles directory unavailable: '" + path_to_utf8(profiles_dir) + "'");
            return catalog;
        }

        if (min_log_level_.load(std::memory_order_relaxed) <= static_cast<int32_t>(VISE_LOG_DEBUG)) {
            for (const auto& schema_path : dir_result.skipped_schema_paths) {
                log(VISE_LOG_DEBUG,
                    "skipped JSON schema file '" + path_to_utf8(schema_path.filename()) + "'");
            }
        }

        std::size_t native_map_files_loaded = 0u;
        std::size_t native_map_entries_loaded = 0u;

        for (const auto& map_path : dir_result.native_map_paths) {
            const std::string filename = path_to_utf8(map_path.filename());
            std::string raw_json;
            std::string io_error;
            if (!read_native_map_file(map_path, raw_json, io_error)) {
                log(VISE_LOG_WARN,
                    "failed to load native map '" + filename + "': " + io_error);
                continue;
            }

            auto map_result = vise::core::parse_native_map_json(raw_json);
            if (map_result.error == vise::core::NativeMapError::none) {
                ++native_map_files_loaded;
                native_map_entries_loaded += map_result.entries.size();
                std::string details = "loaded native map";
                if (!map_result.build.empty())
                    details += " build='" + map_result.build + "'";
                details += " entries=" + std::to_string(map_result.entries.size()) +
                           " from '" + filename + "'";
                log(VISE_LOG_INFO, details);
                catalog.native_maps.push_back(std::move(map_result));
            } else {
                log(VISE_LOG_WARN,
                    "failed to parse native map '" + filename + "': " + map_result.message);
            }
        }

        for (auto& entry : dir_result.profiles) {
            const std::string filename = path_to_utf8(entry.path.filename());
            log(VISE_LOG_INFO,
                "loaded profile build='" + entry.profile.build +
                    "' executable='" + entry.profile.executable +
                    "' image_size=" + std::to_string(entry.profile.pe_image_size) +
                    " coff_timestamp=" + format_hex_u32(entry.profile.coff_timestamp) +
                    " from '" + filename + "'");
            catalog.profiles.push_back(std::move(entry.profile));
        }

        for (const auto& failure : dir_result.failures) {
            const std::string filename = path_to_utf8(failure.path.filename());
            log(VISE_LOG_WARN,
                "failed to load profile '" + filename + "': " + failure.message);
        }

        if (native_map_files_loaded > 0u) {
            log(VISE_LOG_INFO,
                "native map catalog load complete: files=" +
                    std::to_string(native_map_files_loaded) +
                    ", entries=" + std::to_string(native_map_entries_loaded));
        }

        if (catalog.profiles.empty()) {
            log(VISE_LOG_WARN,
                "no valid profiles loaded from '" + path_to_utf8(profiles_dir) + "'");
        }

        return catalog;
    }

    void worker_main(std::filesystem::path root_path,
                     vise::core::CoreConfig config,
                     std::vector<vise::core::Profile> profiles,
                     std::vector<vise::core::NativeMapParseResult> native_maps)
    {
        try {
            std::optional<vise::core::MappedImageMatch> match;
            const vise::core::Profile* matched_profile = nullptr;
            const auto poll_interval = std::chrono::milliseconds(config.poll_interval_ms);

            while (true) {
                for (const auto& profile : profiles) {
                    auto candidate = vise::core::find_mapped_pe_for_profile(profile);
                    if (candidate.has_value()) {
                        match = std::move(candidate);
                        matched_profile = &profile;
                        break;
                    }
                }

                if (match.has_value())
                    break;

                std::unique_lock<std::mutex> lock(wait_mutex_);
                if (wait_cv_.wait_for(lock, poll_interval,
                                      [this]() { return stop_requested_; })) {
                    log(VISE_LOG_INFO, "shutdown requested before target image match");
                    return;
                }
            }

            const auto matched_base = static_cast<uint64_t>(match->base_address);
            log(VISE_LOG_INFO,
                "matched target image: build='" + matched_profile->build +
                    "' executable='" + matched_profile->executable +
                    "' base=" + format_hex_u64(matched_base) +
                    " image_size=" + std::to_string(match->identity.image_size) +
                    " coff_timestamp=" + format_hex_u32(match->identity.coff_timestamp));

            // Declared before the registry so they outlive it: VISE::_SHOW_HINT's,
            // VISE::_SET_INTERACTION_PROMPT_TEXT's and VISE::_SET_TEXT_LABEL's
            // registrations point here.
            vise::core::HudHintNative hud_hint_state{};
            vise::core::InteractionTextNative interaction_text_state{};
            vise::core::TextLabelsNative text_labels_state{};
            bool text_labels_offered = false;
            vise::core::NativeRegistry native_registry{};
            std::unordered_map<uint64_t, std::string_view> known_native_names;
            std::size_t named_natives = 0u;
            std::size_t unverified_natives = 0u;
            for (const auto& map : native_maps) {
                if (!map.build.empty() && map.build != matched_profile->build)
                    continue;
                for (const auto& entry : map.entries) {
                    if (entry.hash == 0u)
                        continue;
                    if (!entry.name.empty())
                        known_native_names.emplace(entry.hash, std::string_view(entry.name));
                    if (!entry.rva.has_value())
                        continue;
                    if (*entry.rva >= match->identity.image_size) {
                        ++unverified_natives;
                        continue;
                    }
                    void* handler_addr =
                        reinterpret_cast<void*>(static_cast<uintptr_t>(matched_base + *entry.rva));
                    if (!verify_gta6_native_handler(handler_addr,
                                                    matched_base,
                                                    match->identity.image_size,
                                                    entry.hash)) {
                        ++unverified_natives;
                        continue;
                    }
                    if (native_registry.register_native(
                            entry.hash, &live_gta6_native_trampoline, handler_addr, entry.name) ==
                        VISE_OK) {
                        if (!entry.name.empty())
                            ++named_natives;
                    }
                }
            }
            if (named_natives > 0u || unverified_natives > 0u) {
                log(VISE_LOG_INFO,
                    "live native handler verification: verified=" +
                        std::to_string(named_natives) +
                        ", skipped=" + std::to_string(unverified_natives));
            }

            const auto pdata_discovered =
                discover_pdata_native_handlers(matched_base, match->identity.image_size);
            for (const auto& item : pdata_discovered) {
                if (native_registry.contains(item.hash))
                    continue;
                std::string_view canonical_name{};
                if (const auto it = known_native_names.find(item.hash);
                    it != known_native_names.end()) {
                    canonical_name = it->second;
                }
                if (native_registry.register_native(
                        item.hash, &live_gta6_native_trampoline, item.handler_addr,
                        canonical_name) == VISE_OK) {
                    if (!canonical_name.empty())
                        ++named_natives;
                }
            }

            // Profile entries given as code patterns (`locate`, see
            // vise/code_locator.hpp) are found here, before any hook changes the
            // game's code, and become the same entries with fixed addresses.
            std::optional<vise::core::ScriptContextProbe> script_context_cfg =
                matched_profile->script_context;
            std::optional<vise::core::HudHintHook> hud_hint_cfg = matched_profile->hud_hint;
            std::optional<vise::core::InteractionTextHook> interaction_text_cfg =
                matched_profile->interaction_text;
            std::optional<vise::core::TextLabelsHook> text_labels_cfg = matched_profile->text_labels;
            const bool locate_context = matched_profile->script_tick.has_value() &&
                                        script_context_cfg.has_value() &&
                                        !script_context_cfg->locate.empty();
            const bool locate_hint = hud_hint_cfg.has_value() && !hud_hint_cfg->locate.empty();
            const bool locate_text = interaction_text_cfg.has_value();
            const bool locate_labels = text_labels_cfg.has_value();
            if (locate_context || locate_hint || locate_text || locate_labels) {
                const auto search_start = std::chrono::steady_clock::now();
                std::string code_problem;
                const auto code_ranges =
                    game_code_ranges(matched_base, match->identity.image_size, code_problem);
                vise::core::LocatorResult context_located{};
                vise::core::LocatorResult hint_located{};
                vise::core::LocatorResult text_located{};
                vise::core::LocatorResult labels_located{};
                if (code_ranges.empty()) {
                    context_located.error = code_problem;
                    hint_located.error = code_problem;
                    text_located.error = code_problem;
                    labels_located.error = code_problem;
                } else {
                    if (locate_context) {
                        context_located = locate_in_game(script_context_cfg->locate, matched_base,
                                                         match->identity.image_size, code_ranges);
                    }
                    if (locate_hint) {
                        hint_located = locate_in_game(hud_hint_cfg->locate, matched_base,
                                                      match->identity.image_size, code_ranges);
                    }
                    if (locate_text) {
                        text_located = locate_in_game(interaction_text_cfg->locate, matched_base,
                                                      match->identity.image_size, code_ranges);
                    }
                    if (locate_labels) {
                        labels_located = locate_in_game(text_labels_cfg->locate, matched_base,
                                                        match->identity.image_size, code_ranges);
                    }
                }
                const auto search_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                           std::chrono::steady_clock::now() - search_start)
                                           .count();
                uint64_t code_bytes = 0u;
                for (const auto& range : code_ranges)
                    code_bytes += range.size;
                log(VISE_LOG_INFO, "profile code patterns searched " +
                                       std::to_string(code_bytes / (1024u * 1024u)) +
                                       " MiB of code (" + std::to_string(code_ranges.size()) +
                                       " readable runs) in " + std::to_string(search_ms) + " ms");
                if (locate_context) {
                    const auto rva = context_located.rva(vise::core::script_context_locate_step);
                    if (!context_located.ok || !rva.has_value()) {
                        log(VISE_LOG_WARN,
                            "script-context check off: its code pattern was not found (" +
                                context_located.error + "); ticks run in any script context");
                        script_context_cfg.reset();
                    } else if (!is_exec_in_image_bounds(
                                   static_cast<uintptr_t>(matched_base + *rva), matched_base,
                                   match->identity.image_size)) {
                        // A step reached through rel32 or offset, with no expect,
                        // can land anywhere in the image; the probe is called.
                        log(VISE_LOG_WARN,
                            "script-context check off: its code pattern led to rva=" +
                                format_hex_u32(*rva) +
                                ", which is not executable game code; ticks run in any script context");
                        script_context_cfg.reset();
                    } else {
                        script_context_cfg->rva = *rva;
                    }
                }
                if (locate_hint) {
                    vise::core::HudHintHook located_hint{};
                    if (hint_located.ok &&
                        vise::core::hud_hint_from_located(hint_located, located_hint)) {
                        hud_hint_cfg = std::move(located_hint);
                    } else {
                        log(VISE_LOG_WARN, std::string(vise::core::hud_hint_native_name) +
                                               " not offered: its game code was not found (" +
                                               (hint_located.ok
                                                    ? std::string("an address has no step")
                                                    : hint_located.error) +
                                               ")");
                        hud_hint_cfg.reset();
                    }
                }
                if (locate_text) {
                    vise::core::InteractionTextHook located_text{};
                    if (text_located.ok &&
                        vise::core::interaction_text_from_located(text_located, located_text)) {
                        interaction_text_cfg = std::move(located_text);
                    } else {
                        log(VISE_LOG_WARN, std::string(vise::core::interaction_text_native_name) +
                                               " not offered: its game code was not found (" +
                                               (text_located.ok
                                                    ? std::string("an address has no step")
                                                    : text_located.error) +
                                               ")");
                        interaction_text_cfg.reset();
                    }
                }
                if (locate_labels) {
                    vise::core::TextLabelsHook located_labels{};
                    if (labels_located.ok &&
                        vise::core::text_labels_from_located(labels_located, located_labels)) {
                        text_labels_cfg = std::move(located_labels);
                    } else {
                        log(VISE_LOG_WARN, std::string(vise::core::text_label_set_native_name) +
                                               " not offered: its game code was not found (" +
                                               (labels_located.ok
                                                    ? std::string("an address has no step")
                                                    : labels_located.error) +
                                               ")");
                        text_labels_cfg.reset();
                    }
                }
            }

            // VISE::_SHOW_HINT, the game's own hint box: offered only when the
            // profile's hooks.hud_hint names its game code and every code check
            // there matches, or its code patterns found it.
            if (hud_hint_cfg.has_value()) {
                const std::string refused =
                    offer_hud_hint(*hud_hint_cfg, matched_base,
                                   match->identity.image_size, hud_hint_state, native_registry);
                if (refused.empty()) {
                    log(VISE_LOG_INFO,
                        std::string(vise::core::hud_hint_native_name) +
                            " ready (the game's hint box; " +
                            (hud_hint_cfg->code_checks.empty()
                                 ? std::string("found by the profile's code patterns")
                                 : std::to_string(hud_hint_cfg->code_checks.size()) +
                                       " profile code checks passed") +
                            ")");
                } else {
                    log(VISE_LOG_WARN, std::string(vise::core::hud_hint_native_name) +
                                           " not offered: " + refused);
                }
            }

            // VISE::_SET_INTERACTION_PROMPT_TEXT, an interaction prompt with a
            // mod's own words: offered only when the profile's
            // hooks.interaction_text code patterns found its game code.
            if (interaction_text_cfg.has_value()) {
                const std::string refused =
                    offer_interaction_text(*interaction_text_cfg, matched_base,
                                           match->identity.image_size, interaction_text_state,
                                           native_registry);
                if (refused.empty()) {
                    log(VISE_LOG_INFO, std::string(vise::core::interaction_text_native_name) +
                                           " ready (found by the profile's code patterns)");
                } else {
                    log(VISE_LOG_WARN, std::string(vise::core::interaction_text_native_name) +
                                           " not offered: " + refused);
                }
            }

            // VISE::_SET_TEXT_LABEL and VISE::_CLEAR_TEXT_LABEL, a game text
            // label with a mod's own words: offered only when the profile's
            // hooks.text_labels code patterns found the game's text lookup.
            if (text_labels_cfg.has_value()) {
                const std::string refused =
                    offer_text_labels(*text_labels_cfg, matched_base, match->identity.image_size,
                                      text_labels_state, native_registry);
                if (refused.empty()) {
                    text_labels_offered = true;
                    log(VISE_LOG_INFO, std::string(vise::core::text_label_set_native_name) + " and " +
                                           vise::core::text_label_clear_native_name +
                                           " ready (found by the profile's code patterns)");
                } else {
                    log(VISE_LOG_WARN, std::string(vise::core::text_label_set_native_name) +
                                           " not offered: " + refused);
                }
            }

            log(VISE_LOG_INFO,
                "live native discovery complete: named=" + std::to_string(named_natives) +
                    ", pdata_total=" + std::to_string(pdata_discovered.size()) +
                    ", total_registered=" + std::to_string(native_registry.count()));

            vise::offline::Core core(&CoreRuntime::plugin_log_sink, this, config.enable_overlay);
            if (native_registry.count() > 0u) {
                core.set_native_registry(&native_registry);
                log(VISE_LOG_INFO,
                    "native registry attached to core (count=" +
                        std::to_string(native_registry.count()) + ")");
            }
            vise::offline::PluginManager manager(core);

            const std::filesystem::path plugins_dir =
                root_path / utf8_to_path(config.plugins_dir);
            std::error_code plugins_ec;
            if (!std::filesystem::is_directory(plugins_dir, plugins_ec) || plugins_ec) {
                log(VISE_LOG_WARN,
                    "plugins directory unavailable: '" + path_to_utf8(plugins_dir) + "'");
            }

            const auto report = manager.load_directory(plugins_dir);
            for (const auto& plugin_name : manager.loaded_names()) {
                log(VISE_LOG_INFO, "loaded plugin '" + plugin_name + "'");
            }
            for (const auto& failure : report.failures) {
                log(VISE_LOG_ERROR, failure.message);
            }
            log(VISE_LOG_INFO,
                "plugin directory load complete: loaded=" + std::to_string(report.loaded) +
                    ", failed=" + std::to_string(report.failures.size()));

            std::filesystem::path scripts_dir =
                root_path / utf8_to_path(config.scripts_dir);
            if (!scripts_dir.is_absolute()) {
                std::error_code abs_ec;
                const auto abs_scripts = std::filesystem::absolute(scripts_dir, abs_ec);
                if (!abs_ec && !abs_scripts.empty())
                    scripts_dir = abs_scripts;
            }

            if (config.enable_luau_watch) {
                const auto watch_dir =
                    manager.find_loaded_symbol<vise_luau_watch_directory_fn>(
                        "vise_luau_watch_directory");
                if (watch_dir != nullptr) {
                    std::error_code scripts_ec;
                    if (std::filesystem::is_directory(scripts_dir, scripts_ec) && !scripts_ec) {
                        const std::string utf8_scripts_dir = path_to_utf8(scripts_dir);
                        const vise_status_t watch_status = watch_dir(vise::view(utf8_scripts_dir));
                        if (watch_status == VISE_OK) {
                            g_luau_watch_active.store(1u, std::memory_order_relaxed);
                            log(VISE_LOG_INFO,
                                "luau directory watch active: '" + utf8_scripts_dir + "'");
                        } else {
                            log(VISE_LOG_WARN,
                                "vise_luau_watch_directory failed for '" + utf8_scripts_dir +
                                    "' (status=" + std::string(vise_status_name(watch_status)) +
                                    ")");
                        }
                    } else {
                        log(VISE_LOG_INFO,
                            "luau directory watch skipped; directory unavailable: '" +
                                path_to_utf8(scripts_dir) + "'");
                    }
                }
            }

            const auto loaded_count = static_cast<uint32_t>(
                std::min<std::size_t>(report.loaded, std::numeric_limits<uint32_t>::max()));
            const auto failed_count = static_cast<uint32_t>(
                std::min<std::size_t>(report.failures.size(),
                                      std::numeric_limits<uint32_t>::max()));

            g_loaded_plugins.store(loaded_count, std::memory_order_relaxed);
            g_failed_plugins.store(failed_count, std::memory_order_relaxed);
            g_matched_image_base.store(matched_base, std::memory_order_relaxed);
            g_tick_count.store(0u, std::memory_order_relaxed);
            g_state.store(VISE_CORE_ACTIVE, std::memory_order_release);

#if defined(VISE_CORE_HAS_DX12_OVERLAY) && VISE_CORE_HAS_DX12_OVERLAY
            vise::core::Dx12ImGuiOverlay overlay{};
            bool overlay_installed = false;
            vise_luau_set_ui_bridge_fn luau_set_ui_bridge = nullptr;
            vise_luau_ui_bridge_v1 luau_ui_bridge{};
            bool luau_ui_bound = false;
            if (config.enable_overlay) {
                luau_set_ui_bridge = manager.find_loaded_symbol<vise_luau_set_ui_bridge_fn>(
                    "vise_luau_set_ui_bridge");
                const auto luau_dispatch_ui =
                    manager.find_loaded_symbol<vise_luau_dispatch_ui_fn>(
                        "vise_luau_dispatch_ui");

                vise::core::Dx12ImGuiOverlay::Config overlay_cfg{};
                overlay_cfg.prefer_warp = false;
                overlay_cfg.enable_f2_toggle = false;
                overlay_cfg.use_default_window = false;
                overlay.set_render_fn([&core]() {
                    std::unique_lock<std::mutex> core_lock(g_core_dispatch_mutex, std::try_to_lock);
                    if (core_lock.owns_lock()) {
                        (void)core.dispatch_ui();
                    }
                });
                if (luau_set_ui_bridge != nullptr && luau_dispatch_ui != nullptr) {
                    overlay.set_asset_root(scripts_dir);
                    const auto imgui_bridge = vise::core::make_imgui_ui_draw_bridge();
                    luau_ui_bridge.size = sizeof(vise_luau_ui_bridge_v1);
                    luau_ui_bridge.ctx = imgui_bridge.ctx;
                    luau_ui_bridge.begin_window = imgui_bridge.begin_window;
                    luau_ui_bridge.end_window = imgui_bridge.end_window;
                    luau_ui_bridge.text = imgui_bridge.text;
                    luau_ui_bridge.button = imgui_bridge.button;
                    luau_ui_bridge.checkbox = imgui_bridge.checkbox;
                    luau_ui_bridge.slider_float = imgui_bridge.slider_float;
                    luau_ui_bridge.slider_int = imgui_bridge.slider_int;
                    luau_ui_bridge.separator = imgui_bridge.separator;
                    luau_ui_bridge.same_line = imgui_bridge.same_line;
                    luau_ui_bridge.push_color = imgui_bridge.push_style_color;
                    luau_ui_bridge.pop_color = imgui_bridge.pop_style_color;
                    luau_ui_bridge.draw_rect = imgui_bridge.draw_rect;
                    luau_ui_bridge.draw_text = imgui_bridge.draw_text;
                    luau_ui_bridge.draw_line = imgui_bridge.draw_line;
                    luau_ui_bridge.draw_image = imgui_bridge.draw_image;
                    luau_ui_bridge.load_font = imgui_bridge.load_font;
                    luau_ui_bridge.push_font = imgui_bridge.push_font;
                    luau_ui_bridge.pop_font = imgui_bridge.pop_font;
                    luau_ui_bridge.measure_text = imgui_bridge.measure_text;
                    luau_ui_bridge.draw_text_ex = imgui_bridge.draw_text_ex;
                    if (luau_set_ui_bridge(&luau_ui_bridge) == VISE_OK) {
                        luau_ui_bound = true;
                        overlay.set_hud_fn([&overlay, luau_dispatch_ui]() {
                            (void)luau_dispatch_ui(overlay.visible() ? 1 : 0);
                        });
                        log(VISE_LOG_INFO, "Luau custom UI/HUD bridge bound to DX12 ImGui overlay");
                    }
                }
                const HRESULT overlay_hr = overlay.install_auto_hook(overlay_cfg);
                if (SUCCEEDED(overlay_hr)) {
                    overlay_installed = true;
                    log(VISE_LOG_INFO, "DX12 ImGui overlay installed (toggle: Insert)");
                } else {
                    if (luau_ui_bound) {
                        (void)luau_set_ui_bridge(nullptr);
                        luau_ui_bound = false;
                    }
                    overlay.set_hud_fn({});
                    overlay.set_render_fn({});
                    log(VISE_LOG_WARN,
                        "DX12 ImGui overlay installation failed (hr=" +
                            format_hex_u32(static_cast<uint32_t>(overlay_hr)) +
                            "); continuing without overlay");
                }
            } else {
                log(VISE_LOG_INFO, "DX12 ImGui overlay disabled by config (enable_overlay=false)");
            }
#endif

            const uint32_t safe_tick_hz = std::max<uint32_t>(config.tick_hz, 1u);
            const auto tick_interval =
                std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                    std::chrono::duration<double>(1.0 / static_cast<double>(safe_tick_hz)));

            vise::core::InlineHook script_hook{};
            bool using_script_thread_hook = false;
            if (matched_profile->script_tick.has_value() &&
                matched_profile->script_tick->rva < match->identity.image_size) {
                const auto& hook_cfg = *matched_profile->script_tick;
                void* target_addr = reinterpret_cast<void*>(
                    static_cast<uintptr_t>(matched_base + hook_cfg.rva));
                std::string hook_error;

                g_script_bridge.active.store(false, std::memory_order_relaxed);
                g_script_bridge.core = &core;
                g_script_bridge.text_labels = text_labels_offered ? &text_labels_state : nullptr;
                g_script_bridge.image_base = matched_base;
                g_script_bridge.image_size = match->identity.image_size;
                g_script_bridge.scheduler.reset(tick_interval);
                g_script_bridge.total_ticks.store(0u, std::memory_order_relaxed);
                g_script_bridge.logged_rich_program.store(false, std::memory_order_relaxed);
                g_script_bridge.program_cache.clear();
                g_script_bridge.region_cache.fill(ScriptReadableRegionEntry{});
                g_script_bridge.region_cache_cursor = 0u;
                g_script_bridge.cached_vtbl = 0u;
                g_script_bridge.cached_get_program_fn = 0u;
                g_script_bridge.original_interp.store(nullptr, std::memory_order_release);

                g_script_bridge.context_probe.store(nullptr, std::memory_order_relaxed);
                g_script_bridge.context_probe_faulted.store(false, std::memory_order_relaxed);
                g_script_bridge.window_ticks = 0u;
                g_script_bridge.window_passed = 0u;
                g_script_bridge.window_start = {};
                g_script_bridge.reports = 0u;
                g_script_bridge.waiting = false;
                g_script_bridge.warned_waiting = false;
                if (script_context_cfg.has_value()) {
                    const auto& probe_cfg = *script_context_cfg;
                    void* probe_addr = nullptr;
                    if (probe_cfg.rva < match->identity.image_size &&
                        probe_cfg.prologue.size() <=
                            static_cast<std::size_t>(match->identity.image_size - probe_cfg.rva)) {
                        probe_addr = reinterpret_cast<void*>(
                            static_cast<uintptr_t>(matched_base + probe_cfg.rva));
                    }
                    // A located function was matched by its code pattern instead.
                    const bool located = !probe_cfg.locate.empty();
                    if (probe_addr && (located || code_bytes_match(probe_addr, probe_cfg.prologue))) {
                        g_script_bridge.context_probe.store(probe_addr, std::memory_order_relaxed);
                        log(VISE_LOG_INFO,
                            "script ticks wait for a game script with a resource container (check at " +
                                format_hex_u64(matched_base + probe_cfg.rva) +
                                ", rva=" + format_hex_u32(probe_cfg.rva) +
                                (located ? ", found by the profile's code pattern)" : ")"));
                    } else {
                        log(VISE_LOG_WARN,
                            "script-context check skipped: the code at rva=" +
                                format_hex_u32(probe_cfg.rva) +
                                " does not match the profile; ticks run in any script context");
                    }
                }

                if (script_hook.install(target_addr,
                                        reinterpret_cast<void*>(&script_tick_detour),
                                        hook_cfg.prologue,
                                        hook_cfg.patch_len,
                                        &hook_error,
                                        &g_script_bridge.original_interp)) {
                    g_script_bridge.active.store(true, std::memory_order_release);
                    using_script_thread_hook = true;
                    log(VISE_LOG_INFO,
                        "script-thread inline hook installed at " +
                            format_hex_u64(matched_base + hook_cfg.rva) +
                            " (rva=" + format_hex_u32(hook_cfg.rva) +
                            ", patch_len=" + std::to_string(hook_cfg.patch_len) + ")");
                } else {
                    g_script_bridge.core = nullptr;
                    g_script_bridge.text_labels = nullptr;
                    log(VISE_LOG_WARN,
                        "script-thread inline hook skipped (" + hook_error +
                            "); using worker tick loop");
                }
            }

            // Read-only watches on game natives the profile names. Each state
            // is immortal once its hook went live: a game thread may still be
            // inside the detour after uninstall.
            std::vector<NativeWatchState*> native_watches;
            // Reserved first, so recording a live watch never allocates; the
            // guard removes them if the worker leaves by an exception.
            native_watches.reserve(matched_profile->native_watch.size());
            NativeWatchRemoval native_watch_removal{native_watches};
            bool vise_core_pinned = false;
            for (const auto& entry : matched_profile->native_watch) {
                const std::string where = entry.name + " (rva=" + format_hex_u32(entry.rva) + ")";
                if (entry.rva >= match->identity.image_size ||
                    entry.prologue.size() >
                        static_cast<std::size_t>(match->identity.image_size - entry.rva)) {
                    log(VISE_LOG_WARN, "native watch skipped: " + where + " is outside the image");
                    continue;
                }
                void* watch_target =
                    reinterpret_cast<void*>(static_cast<uintptr_t>(matched_base + entry.rva));
                if (!code_bytes_match(watch_target, entry.prologue)) {
                    log(VISE_LOG_WARN, "native watch skipped: the code of " + where +
                                           " does not match the profile");
                    continue;
                }
                if (!vise_core_pinned) {
                    vise_core_pinned = pin_vise_core();
                    if (!vise_core_pinned) {
                        log(VISE_LOG_WARN,
                            "native watches skipped: vise_core could not keep itself loaded "
                            "until the game exits, which a live hook needs");
                        break;
                    }
                }
                auto* state = new NativeWatchState();
                state->name = entry.name;
                state->image_base = matched_base;
                state->image_size = match->identity.image_size;
                std::string watch_error;
                if (!state->hook.install(watch_target,
                                         reinterpret_cast<void*>(&native_watch_detour),
                                         state,
                                         entry.prologue,
                                         entry.move_len,
                                         &watch_error,
                                         &state->original)) {
                    log(VISE_LOG_WARN,
                        "native watch skipped: " + where + " (" + watch_error + ")");
                    delete state; // never went live, so nothing can reach it
                    continue;
                }
                native_watches.push_back(state);
            }
            if (!matched_profile->native_watch.empty()) {
                log(VISE_LOG_INFO,
                    "native watch: " + std::to_string(native_watches.size()) + " of " +
                        std::to_string(matched_profile->native_watch.size()) +
                        " natives hooked (read-only logging, up to " +
                        std::to_string(kNativeWatchMaxDumps) + " calls each)");
            }

            uint64_t total_ticks = 0u;
            if (using_script_thread_hook) {
                std::unique_lock<std::mutex> lock(wait_mutex_);
                wait_cv_.wait(lock, [this]() { return stop_requested_; });

                g_script_bridge.active.store(false, std::memory_order_release);
                drain_and_reset_script_bridge_rich_pin(std::chrono::milliseconds(500));
                (void)script_hook.uninstall();
                {
                    std::lock_guard<std::mutex> core_lock(g_core_dispatch_mutex);
                    g_script_bridge.core = nullptr;
                    g_script_bridge.text_labels = nullptr;
                }
                g_script_bridge.original_interp.store(nullptr, std::memory_order_release);
                total_ticks = g_script_bridge.total_ticks.load(std::memory_order_relaxed);
                log(VISE_LOG_INFO, "script-thread inline hook uninstalled");
            } else {
                auto last_tick = std::chrono::steady_clock::now();
                auto next_tick = last_tick + tick_interval;

                while (true) {
                    {
                        std::unique_lock<std::mutex> lock(wait_mutex_);
                        const auto wait_now = std::chrono::steady_clock::now();
                        const auto remaining = (next_tick > wait_now)
                                                   ? (next_tick - wait_now)
                                                   : std::chrono::steady_clock::duration::zero();
                        if (wait_cv_.wait_for(lock, remaining,
                                              [this]() { return stop_requested_; }))
                            break;
                    }

                    const auto now = std::chrono::steady_clock::now();
                    const double raw_dt = std::chrono::duration<double>(now - last_tick).count();
                    last_tick = now;

                    const double dt_seconds = std::clamp(raw_dt, 0.001, 0.25);
                    {
                        std::lock_guard<std::mutex> core_lock(g_core_dispatch_mutex);
                        (void)core.dispatch(dt_seconds);
                    }
                    ++total_ticks;
                    g_tick_count.store(total_ticks, std::memory_order_relaxed);

                    next_tick += tick_interval;
                    if (next_tick < now)
                        next_tick = now + tick_interval;
                }
            }

            remove_native_watches(native_watches);

#if defined(VISE_CORE_HAS_DX12_OVERLAY) && VISE_CORE_HAS_DX12_OVERLAY
            if (overlay_installed) {
                overlay.uninstall();
                overlay.set_hud_fn({});
                overlay.set_render_fn({});
                overlay_installed = false;
                log(VISE_LOG_INFO, "DX12 ImGui overlay uninstalled");
            }
            if (luau_ui_bound && luau_set_ui_bridge != nullptr) {
                (void)luau_set_ui_bridge(nullptr);
                luau_ui_bound = false;
            }
#endif

            core.set_native_registry(nullptr);
            log(VISE_LOG_INFO, "tick loop stopped; total_ticks=" + std::to_string(total_ticks));
            log(VISE_LOG_INFO, "unloading plugins");
            manager.unload_all();
            g_luau_watch_active.store(0u, std::memory_order_relaxed);
            log(VISE_LOG_INFO, "vise_core worker stopped");
        } catch (...) {
            g_script_bridge.active.store(false, std::memory_order_release);
            drain_and_reset_script_bridge_rich_pin(std::chrono::milliseconds(500));
            {
                std::lock_guard<std::mutex> core_lock(g_core_dispatch_mutex);
                g_script_bridge.core = nullptr;
                g_script_bridge.text_labels = nullptr;
            }
            g_script_bridge.original_interp.store(nullptr, std::memory_order_release);
            log(VISE_LOG_ERROR, "unexpected exception in vise_core worker thread");
            g_luau_watch_active.store(0u, std::memory_order_relaxed);
            g_state.store(VISE_CORE_FAILED, std::memory_order_release);
        }
    }

    std::mutex lifecycle_mutex_;
    std::mutex log_mutex_;
    std::ofstream log_stream_;
    std::atomic<int32_t> min_log_level_{static_cast<int32_t>(VISE_LOG_INFO)};
    std::mutex wait_mutex_;
    std::condition_variable wait_cv_;
    bool active_ = false;
    bool stop_requested_ = false;
    std::thread worker_;
};

CoreRuntime& runtime()
{
    // Intentionally immortal on process exit: destroying a joinable std::thread
    // during DLL_PROCESS_DETACH (lpvReserved != nullptr) calls std::terminate()
    // (0xC0000409) or deadlocks the loader lock. Explicit teardown uses
    // vise_core_shutdown().
    static CoreRuntime* instance = new CoreRuntime();
    return *instance;
}

void log_runtime_info(std::string_view message) noexcept
{
    try {
        runtime().log_info(message);
    } catch (...) {
    }
}

void log_runtime_fault(std::string_view prefix,
                       const void* target,
                       const vise::core::FaultReport& report) noexcept
{
    try {
        std::string message(prefix);
        if (target != nullptr) {
            message += " (handler=";
            message += format_hex_u64(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(target)));
            message += ")";
        }
        message += ": ";
        message += vise::core::format_fault_report(report);
        runtime().log_error(message);
    } catch (...) {
    }
}

void log_runtime_message(vise_log_level_t level, std::string_view message) noexcept
{
    runtime().log_message(level, message);
}

} // namespace

extern "C" {

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        g_core_module = hinst;
        DisableThreadLibraryCalls(hinst);
    }
    return TRUE;
}

VISE_CORE_API int VISE_CALL vise_core_bootstrap(const wchar_t* root_dir)
{
    try {
        return runtime().bootstrap(root_dir);
    } catch (...) {
        return 0;
    }
}

VISE_CORE_API int VISE_CALL vise_core_bootstrap_utf8(const char* root_dir)
{
    try {
        if (!root_dir || root_dir[0] == '\0')
            return runtime().bootstrap(nullptr);
        const std::wstring wide_root = utf8_to_path(root_dir).wstring();
        return runtime().bootstrap(wide_root.c_str());
    } catch (...) {
        return 0;
    }
}

VISE_CORE_API void VISE_CALL vise_core_shutdown(void)
{
    try {
        runtime().shutdown();
    } catch (...) {
    }
}

VISE_CORE_API int VISE_CALL vise_core_get_status(vise_core_status_info_t* out_status)
{
    if (!out_status || out_status->size < VISE_CORE_STATUS_INFO_V1_SIZE)
        return 0;

    const uint32_t requested_size = out_status->size;
    const uint32_t full_size = static_cast<uint32_t>(sizeof(vise_core_status_info_t));
    const uint32_t copy_size = (requested_size < full_size) ? requested_size : full_size;

    vise_core_status_info_t snapshot{};
    snapshot.size = copy_size;
    snapshot.state = g_state.load(std::memory_order_acquire);
    snapshot.loaded_plugins = g_loaded_plugins.load(std::memory_order_relaxed);
    snapshot.failed_plugins = g_failed_plugins.load(std::memory_order_relaxed);
    snapshot.matched_image_base = g_matched_image_base.load(std::memory_order_relaxed);
    snapshot.tick_count = g_tick_count.load(std::memory_order_relaxed);
    snapshot.luau_watch_active = g_luau_watch_active.load(std::memory_order_relaxed);
    snapshot.reserved = 0u;

    std::memcpy(out_status, &snapshot, copy_size);
    return 1;
}

} // extern "C"
