#include <windows.h>

#include <array>
#include <atomic>
#include <bit>
#include <iterator>
#include <string_view>

namespace {
constexpr const char* kNames[] = {
#include "dxgi_exports.inc"
};
constinit std::array<std::atomic<FARPROC>, std::size(kNames)> functions{};
constinit std::atomic<HMODULE> systemDxgi{};

HMODULE loadSystemDxgi() {
    if (const auto cached = systemDxgi.load(std::memory_order_acquire)) return cached;
    wchar_t path[MAX_PATH]{};
    constexpr std::wstring_view suffix = L"\\dxgi.dll";
    const auto length = GetSystemDirectoryW(path, static_cast<UINT>(std::size(path)));
    if (!length || length + suffix.size() >= std::size(path)) return nullptr;
    suffix.copy(path + length, suffix.size());
    const auto loaded = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!loaded) return nullptr;

    HMODULE expected{};
    if (systemDxgi.compare_exchange_strong(expected, loaded, std::memory_order_acq_rel)) return loaded;
    FreeLibrary(loaded);
    return expected;
}

std::uintptr_t WINAPI unsupportedExport() noexcept { return static_cast<unsigned long>(E_NOTIMPL); }

DWORD WINAPI loadCoop(void* context) {
    wchar_t path[32768]{};
    const auto length = GetModuleFileNameW(static_cast<HMODULE>(context), path, static_cast<DWORD>(std::size(path)));
    if (!length || length == std::size(path)) return 0;
    const auto separator = std::wstring_view(path, length).find_last_of(L"\\/");
    constexpr std::wstring_view name = L"df_coop.dll";
    if (separator == std::wstring_view::npos || separator + name.size() + 1 >= std::size(path)) return 0;
    name.copy(path + separator + 1, name.size());
    path[separator + 1 + name.size()] = L'\0';
    const auto module = LoadLibraryExW(path, nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!module) return 0;
    using Init = BOOL (WINAPI*)();
    const auto proc = GetProcAddress(module, "DfCoopInitialize");
    if (!proc || !std::bit_cast<Init>(proc)()) FreeLibrary(module);
    return 0;
}
} // namespace

extern "C" FARPROC ResolveDxgiExport(unsigned index) {
    if (!index || index > std::size(kNames)) return std::bit_cast<FARPROC>(&unsupportedExport);
    auto& slot = functions[index - 1];
    if (const auto cached = slot.load(std::memory_order_acquire)) return cached;
    const auto module = loadSystemDxgi();
    if (!module) return std::bit_cast<FARPROC>(&unsupportedExport);
    const auto* name = kNames[index - 1];
    auto function = GetProcAddress(module, name ? name : MAKEINTRESOURCEA(index));
    if (!function) function = std::bit_cast<FARPROC>(&unsupportedExport);
    slot.store(function, std::memory_order_release);
    return function;
}

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        HMODULE pinned{};
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(module), &pinned);
        const auto thread = CreateThread(nullptr, 0, loadCoop, module, 0, nullptr);
        if (thread) CloseHandle(thread);
    }
    return TRUE;
}
