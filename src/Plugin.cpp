#include "CommunityShadersCompatibility.h"
#include "CpuStageProfiler.h"
#include "PCH.h"
#include "RendererLifetime.h"
#include "AcceptanceRunner.h"
#include "CloudShadows.h"
#include "CloudShadowsMenuBridge.h"
#include "EnbCompat.h"
#include "GraphicsProxyCompat.h"
#include "GodraysIntegration.h"
#include "ManualFpsLog.h"
#include "CloudComparison.h"
#include "PrivateProfile.h"
#include "McmSettings.h"
#include "MenuFrameworkPage.h"
#include "Overlay.h"
#include "RuntimeAPI.h"
#include "RuntimeLayout.h"
#include "ShaderTools/DFLightDescriptor.h"
#include "WaterReflectionGuard.h"
#include "DetourTransaction.h"
#include "PresentDetours.h"
#include "WideFileSink.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <mutex>
#include <ShlObj.h>
#include <string_view>
#include <TlHelp32.h>
#include <intrin.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#pragma comment(lib, "Ole32.lib")
#pragma comment(lib, "Shell32.lib")

// The vcpkg-built detours release static library contains an unexpected
// reference to _CrtDbgReport (debug CRT). Provide a no-op stub so Release
// links without pulling ucrtd.lib.
extern "C" int __cdecl _CrtDbgReport(
    int /*reportType*/, const char* /*filename*/, int /*linenumber*/,
    const char* /*moduleName*/, const char* /*format*/, ...)
{
    return 0;
}

namespace
{
    [[nodiscard]] const char* RuntimeName(
        FO4CS::F4SECompat::RuntimeTarget target) noexcept
    {
        using FO4CS::F4SECompat::RuntimeTarget;
        switch (target) {
        case RuntimeTarget::kLegacy:
            return "OG 1.10.163";
        case RuntimeTarget::kNG:
            return "NG 1.10.984";
        case RuntimeTarget::kAE221:
            return "AE 1.11.221";
        case RuntimeTarget::kAE:
            return "AE 1.11.240";
        case RuntimeTarget::kVR:
            return "VR 1.2.72";
        default:
            return "unsupported";
        }
    }

    [[nodiscard]] bool InitializePluginLogger(
        FO4CS::F4SECompat::RuntimeTarget target) noexcept
    {
        try {
            std::filesystem::path logDirectory;
            PWSTR documents = nullptr;
            if (SUCCEEDED(SHGetKnownFolderPath(
                    FOLDERID_Documents, 0, nullptr, &documents)) &&
                documents) {
                logDirectory = documents;
                CoTaskMemFree(documents);
                logDirectory /= L"My Games";
                logDirectory /=
                    target == FO4CS::F4SECompat::RuntimeTarget::kVR ?
                        L"Fallout4VR" : L"Fallout4";
                logDirectory /= L"F4SE";
            } else {
                if (documents)
                    CoTaskMemFree(documents);
                const auto host =
                    FO4CS::RuntimeAPI::GetSingleton().Host();
                logDirectory = host.executablePath.parent_path() /
                    L"Data" / L"F4SE" / L"Plugins";
            }
            std::filesystem::create_directories(logDirectory);
            // UTF-16 open: a non-ANSI Documents path must not disable logging.
            auto pluginLogger = std::make_shared<spdlog::logger>(
                "FO4CloudShadowsStandalone",
                std::make_shared<FO4CS::WideFileSink>(
                    logDirectory / L"FO4CloudShadows.log"));
            spdlog::register_logger(pluginLogger);
            pluginLogger->set_level(spdlog::level::info);
            pluginLogger->set_pattern("[%T.%e] [%L] %v");
            spdlog::set_default_logger(std::move(pluginLogger));
            spdlog::flush_on(spdlog::level::warn);
            return true;
        } catch (...) {
            return false;
        }
    }

    enum class SlotWrite { kWritten, kChanged, kFailed };

    // Replaces a shared COM method-table slot only if it still holds
    // `expected`. A concurrent hook installed between the caller's read and
    // this write is therefore never overwritten.
    [[nodiscard]] SlotWrite CompareExchangeProtectedPointer(
        std::uintptr_t* destination,
        std::uintptr_t expected,
        std::uintptr_t value) noexcept
    {
        if (!destination ||
            reinterpret_cast<std::uintptr_t>(destination) %
                alignof(std::uintptr_t) != 0) {
            return SlotWrite::kFailed;
        }
        DWORD oldProtection = 0;
        if (!VirtualProtect(
                destination, sizeof(*destination), PAGE_READWRITE,
                &oldProtection)) {
            return SlotWrite::kFailed;
        }
        const bool written =
            std::atomic_ref<std::uintptr_t>(*destination).compare_exchange_strong(
                expected, value, std::memory_order_acq_rel,
                std::memory_order_acquire);
        DWORD discarded = 0;
        const bool restored = VirtualProtect(
            destination, sizeof(*destination), oldProtection,
            &discarded) != FALSE;
        if (!written)
            return SlotWrite::kChanged;
        return restored ? SlotWrite::kWritten : SlotWrite::kFailed;
    }

    bool IsExecutableMainModuleAddress(uintptr_t address) noexcept
    {
        auto* module = reinterpret_cast<uint8_t*>(GetModuleHandleA(nullptr));
        if (!module || !address)
            return false;
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(module);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE)
            return false;
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(module + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE)
            return false;
        const auto* section = IMAGE_FIRST_SECTION(nt);
        const uintptr_t base = reinterpret_cast<uintptr_t>(module);
        for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
            const uintptr_t begin = base + section->VirtualAddress;
            const uintptr_t end = begin + (std::max)(section->Misc.VirtualSize, section->SizeOfRawData);
            if (address >= begin && address < end)
                return (section->Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0;
        }
        return false;
    }

    // Detours suspends every thread passed to DetourUpdateThread until the
    // transaction commits or aborts.  Keep the real thread handles alive for
    // that entire interval; closing one while Detours still owns its suspended
    // context is invalid.  Runtime driver-entry rebinding can happen after
    // worker/overlay threads exist, so enlisting only the render thread is not
    // safe when an old prologue may be executing elsewhere.
    using FO4CS::DetourThreadEnlistment;

    struct IDXGISwapChain_Present;
    struct ID3D11Device_CreateVertexShader;
    struct ID3D11Device_CreatePixelShader;

    // Aliases — all capture goes through CloudShadows:: so CloudShadows.h
    // inlines (GetD3DDevice/GetD3DContext) see the same pointers without
    // cross-TU coupling.
    auto& g_d3dDevice  = CloudShadows::g_capturedDevice;
    auto& g_d3dContext = CloudShadows::g_capturedContext;
    auto& g_swapChain  = CloudShadows::g_capturedSwapChain;

    using PresentFn = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, UINT);
    using CreateVertexShaderFn = HRESULT(WINAPI*)(
        ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*,
        ID3D11VertexShader**);
    using CreatePixelShaderFn = HRESULT(WINAPI*)(
        ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*,
        ID3D11PixelShader**);
    std::mutex g_comHookMutex;
    std::unordered_map<std::uintptr_t*, CreateVertexShaderFn> g_createVSOriginals;
    std::unordered_map<std::uintptr_t*, CreatePixelShaderFn> g_createPSOriginals;
    std::unordered_set<std::uintptr_t*> g_createVSOuterHooksObserved;
    std::unordered_set<std::uintptr_t*> g_createPSOuterHooksObserved;
    // System32 d3d11.dll once the game-facing device shows that a game-folder
    // d3d11.dll proxy returns it unwrapped (NoteGameFacingD3D11Device).
    std::atomic<HMODULE> g_passThroughNativeD3D11{ nullptr };

    constexpr GUID kCreatePSRouteMarker{
        0xd10c70a4, 0x6b45, 0x4bf1,
        { 0x8c, 0x14, 0xe9, 0xa4, 0x3f, 0x72, 0x90, 0x63 }
    };
    constexpr GUID kCreateVSRouteMarker{
        0x225179e7, 0xdf65, 0x4bbf,
        { 0xa6, 0xe4, 0x42, 0xe6, 0x95, 0x96, 0x93, 0x6b }
    };
    using ComRouteData = FO4CS::GraphicsProxyCompat::ComRouteData;

    // True for a d3d11.dll/dxgi.dll proxy loaded from the game folder (ENB and
    // similar wrappers). Such a proxy owns the game-visible swap chain and calls
    // the real Present itself, so its Present is the per-frame boundary.
    [[nodiscard]] bool ClassifyGameDirectoryGraphicsProxy(HMODULE module) noexcept
    {
        if (!module)
            return false;
        std::wstring modulePath(1024, L'\0');
        std::wstring gamePath(1024, L'\0');
        const DWORD moduleLength = GetModuleFileNameW(
            module, modulePath.data(), static_cast<DWORD>(modulePath.size()));
        const DWORD gameLength = GetModuleFileNameW(
            nullptr, gamePath.data(), static_cast<DWORD>(gamePath.size()));
        if (!moduleLength || moduleLength >= modulePath.size() ||
            !gameLength || gameLength >= gamePath.size())
            return false;
        modulePath.resize(moduleLength);
        gamePath.resize(gameLength);
        try {
            const fs::path proxy(modulePath);
            const auto name = proxy.filename().wstring();
            if (_wcsicmp(name.c_str(), L"d3d11.dll") != 0 &&
                _wcsicmp(name.c_str(), L"dxgi.dll") != 0)
                return false;
            std::error_code error;
            const bool sameDirectory = fs::equivalent(
                proxy.parent_path(), fs::path(gamePath).parent_path(), error);
            return !error && sameDirectory;
        } catch (...) {
            return false;
        }
    }

    // Classified once per module: this check runs on the render thread from
    // every RendererData maintenance tick (through ReadComRoute), and the
    // file-system work in ClassifyGameDirectoryGraphicsProxy must not repeat.
    [[nodiscard]] bool IsGameDirectoryGraphicsProxy(HMODULE module) noexcept
    {
        if (!module)
            return false;
        static std::mutex cacheMutex;
        static std::array<std::pair<HMODULE, bool>, 8> cache{};
        static std::size_t cacheCount = 0;
        {
            std::lock_guard lock(cacheMutex);
            for (std::size_t index = 0; index < cacheCount; ++index) {
                if (cache[index].first == module)
                    return cache[index].second;
            }
        }
        const bool proxy = ClassifyGameDirectoryGraphicsProxy(module);
        std::lock_guard lock(cacheMutex);
        if (cacheCount < cache.size())
            cache[cacheCount++] = { module, proxy };
        return proxy;
    }

    // Behind a graphics proxy (ENB) the device created inside the proxy is
    // expected to be refused while the game-visible device is hooked; report
    // that case at INFO so logs do not show a false error.
    [[nodiscard]] spdlog::level::level_enum ShaderInterceptorLogLevel() noexcept
    {
        return IsGameDirectoryGraphicsProxy(GetModuleHandleW(L"d3d11.dll"))
            ? spdlog::level::info
            : spdlog::level::err;
    }

    [[nodiscard]] bool IsReShadeProxy(HMODULE module) noexcept
    {
        return IsGameDirectoryGraphicsProxy(module) &&
            GetProcAddress(module, "ReShadeRegisterAddon") &&
            GetProcAddress(module, "ReShadeVersion");
    }

    [[nodiscard]] bool IsUpscalingPresentModule(HMODULE module) noexcept
    {
        // The upscaler owns the game-facing D3D11 swap-chain proxy, even when
        // the final presentation uses D3D12. Hook this frame boundary, keeping
        // its trampoline and proxy receiver; never call system DXGI on it.
        if (!module || module != GetModuleHandleW(L"Upscaling.dll") ||
            !GetProcAddress(module, "F4SEPlugin_Load"))
            return false;
        static const HMODULE verified = [module]() noexcept -> HMODULE {
            wchar_t modulePath[32768]{}, gamePath[32768]{};
            const DWORD moduleLength = GetModuleFileNameW(module, modulePath, 32768);
            const DWORD gameLength = GetModuleFileNameW(nullptr, gamePath, 32768);
            if (!moduleLength || moduleLength >= 32768 || !gameLength || gameLength >= 32768)
                return nullptr;
            try {
                std::error_code error;
                const auto expected = fs::path(gamePath).parent_path() /
                    L"Data" / L"F4SE" / L"Plugins" / L"Upscaling.dll";
                return fs::equivalent(modulePath, expected, error) && !error
                    ? module : nullptr;
            } catch (...) {
                return nullptr;
            }
        }();
        return verified == module;
    }

    [[nodiscard]] bool IsCommunityShadersModule(HMODULE module) noexcept
    {
        if (!module || module != GetModuleHandleW(L"FO4CommunityShaders.dll") ||
            !GetProcAddress(module, "F4SEPlugin_Load") ||
            !GetProcAddress(module, "F4SEPlugin_Version"))
            return false;
        static const HMODULE verified = [module]() noexcept -> HMODULE {
            wchar_t modulePath[32768]{}, gamePath[32768]{};
            const DWORD moduleLength = GetModuleFileNameW(module, modulePath, 32768);
            const DWORD gameLength = GetModuleFileNameW(nullptr, gamePath, 32768);
            if (!moduleLength || moduleLength >= 32768 || !gameLength || gameLength >= 32768)
                return nullptr;
            try {
                std::error_code error;
                const auto expected = fs::path(gamePath).parent_path() /
                    L"Data" / L"F4SE" / L"Plugins" / L"FO4CommunityShaders.dll";
                return fs::equivalent(modulePath, expected, error) && !error ? module : nullptr;
            } catch (...) { return nullptr; }
        }();
        return module == verified;
    }

    using FO4CS::GraphicsProxyCompat::NativeSystemD3D11Module;

    [[nodiscard]] std::string ModulePathUtf8(HMODULE module) noexcept
    {
        wchar_t path[1024]{};
        if (!module || !GetModuleFileNameW(module, path, 1024))
            return "<unknown module>";
        try {
            return FO4CS::EnbCompat::ToUtf8(path);
        } catch (...) {
            return {};
        }
    }

    bool IsExecutableAddressInModule(
        std::uintptr_t address,
        const wchar_t* moduleName,
        HMODULE* owner = nullptr) noexcept
    {
        if (!address || !moduleName)
            return false;

        MEMORY_BASIC_INFORMATION memory{};
        if (VirtualQuery(reinterpret_cast<const void*>(address),
                &memory, sizeof(memory)) != sizeof(memory) ||
            memory.State != MEM_COMMIT) {
            return false;
        }

        const DWORD protection = memory.Protect & 0xffu;
        const bool executable =
            protection == PAGE_EXECUTE ||
            protection == PAGE_EXECUTE_READ ||
            protection == PAGE_EXECUTE_READWRITE ||
            protection == PAGE_EXECUTE_WRITECOPY;
        if (!executable)
            return false;

        const auto allocationModule =
            static_cast<HMODULE>(memory.AllocationBase);
        if (owner)
            *owner = allocationModule;
        const HMODULE expectedModule = GetModuleHandleW(moduleName);
        if (expectedModule && allocationModule == expectedModule)
            return true;
        // Behind a pass-through proxy the native runtime is the implementation
        // the game calls (NoteGameFacingD3D11Device).
        if (const HMODULE passThrough =
                g_passThroughNativeD3D11.load(std::memory_order_acquire);
            passThrough && allocationModule == passThrough &&
            std::wstring_view(moduleName) == L"d3d11.dll")
            return true;
        // CS also hooks CreateVertexShader/CreatePixelShader. If it installed
        // first, keep its entry as our downstream; if it installed later, the
        // existing route remains untouched. Both orders call each owner once.
        if (std::wstring_view(moduleName) == L"d3d11.dll" &&
            IsCommunityShadersModule(allocationModule))
            return true;
        // A ReShade DLL named d3d11.dll can wrap the real runtime. Shader
        // capture explicitly unwraps only ReShade, never an unknown/ENB device.
        if (std::wstring_view(moduleName) == L"d3d11.dll" &&
            IsReShadeProxy(expectedModule) &&
            allocationModule == NativeSystemD3D11Module())
            return true;
        // No generic system-directory fallback: ENB wraps the device and
        // forwards Set/GetPrivateData to the wrapped device. Hooking the wrapped
        // device's shared system vtable as well made both routes point at ENB's
        // wrapper and recurse (access violation in ENB's CreateVertexShader,
        // 10 Sep 2026). The game-visible (outermost) device vtable is the hook.
        // A supported proxy that owns the swap chain's Present (ENB/ReShade
        // or Upscaling)
        // is the frame boundary the game actually calls; accept it as the
        // Present implementation to detour. Release generalisation of the
        // private-profile pinned-ENB exception below.
        if (std::wstring_view(moduleName) == L"dxgi.dll" &&
            (IsGameDirectoryGraphicsProxy(allocationModule) ||
                IsUpscalingPresentModule(allocationModule)))
            return true;
        return std::wstring_view(moduleName) == L"dxgi.dll" &&
            FO4CS::PrivateProfile::IsPinnedEnbPresent(address, allocationModule);
    }

    [[nodiscard]] bool IsExecutableAddress(
        std::uintptr_t address) noexcept
    {
        if (!address)
            return false;
        MEMORY_BASIC_INFORMATION memory{};
        if (VirtualQuery(reinterpret_cast<const void*>(address),
                &memory, sizeof(memory)) != sizeof(memory) ||
            memory.State != MEM_COMMIT ||
            (memory.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) {
            return false;
        }
        const DWORD protection = memory.Protect & 0xffu;
        return protection == PAGE_EXECUTE ||
            protection == PAGE_EXECUTE_READ ||
            protection == PAGE_EXECUTE_READWRITE ||
            protection == PAGE_EXECUTE_WRITECOPY;
    }

    template <class TObject>
    [[nodiscard]] bool ReadValidatedComVTable(
        TObject* object,
        std::size_t lastRequiredSlot,
        std::uintptr_t** output) noexcept
    {
        if (output)
            *output = nullptr;
        if (!object || !output)
            return false;
        auto& runtime = FO4CS::RuntimeAPI::GetSingleton();
        const auto objectAddress = reinterpret_cast<std::uintptr_t>(object);
        if (!runtime.ValidateMemory(
                objectAddress, sizeof(std::uintptr_t),
                FO4CS::AddressKind::kReadable)) {
            return false;
        }
        std::uintptr_t* vtable = nullptr;
        std::memcpy(&vtable, object, sizeof(vtable));
        if (!vtable || lastRequiredSlot >=
                (std::numeric_limits<std::size_t>::max)() /
                    sizeof(std::uintptr_t) ||
            !runtime.ValidateMemory(
                reinterpret_cast<std::uintptr_t>(vtable),
                (lastRequiredSlot + 1u) * sizeof(std::uintptr_t),
                FO4CS::AddressKind::kReadable)) {
            return false;
        }
        // IUnknown::QueryInterface/AddRef/Release and the requested method must
        // all be callable before we retain or patch this engine-supplied COM
        // pointer. Intermediate D3D slots are not consumed here.
        for (const std::size_t slot : {
                 std::size_t{ 0 }, std::size_t{ 1 }, std::size_t{ 2 },
                 lastRequiredSlot }) {
            if (!IsExecutableAddress(vtable[slot]))
                return false;
        }
        *output = vtable;
        return true;
    }

    template <class TFunction, class TObject>
    TFunction ReadComRoute(
        TObject* object,
        const GUID& key,
        std::uintptr_t thunk,
        const wchar_t* moduleName) noexcept
    {
        if (!object)
            return nullptr;

        ComRouteData route{};
        UINT size = sizeof(route);
        if (FAILED(object->GetPrivateData(key, &size, &route)) ||
            size != sizeof(route) ||
            !route.Matches(reinterpret_cast<std::uintptr_t>(object), thunk) ||
            !IsExecutableAddressInModule(route.downstream, moduleName)) {
            return nullptr;
        }
        return reinterpret_cast<TFunction>(route.downstream);
    }

    template <class TObject, class TFunction>
    bool SetComRoute(
        TObject* object,
        const GUID& key,
        TFunction downstream,
        std::uintptr_t thunk,
        const wchar_t* moduleName) noexcept
    {
        const auto address = reinterpret_cast<std::uintptr_t>(downstream);
        if (!object || !address || address == thunk ||
            !IsExecutableAddressInModule(address, moduleName)) {
            return false;
        }
        const ComRouteData route{ ComRouteData::kMagic, ComRouteData::kVersion,
            address, reinterpret_cast<std::uintptr_t>(object) };
        return SUCCEEDED(object->SetPrivateData(key, sizeof(route), &route));
    }

    [[nodiscard]] ComPtr<ID3D11Device> ShaderCaptureDevice(ID3D11Device* device) noexcept
    {
        std::uintptr_t* vtable = nullptr;
        if (!ReadValidatedComVTable(device, 15, &vtable))
            return {};
        HMODULE owner = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(vtable[0]), &owner);
        const bool reShade = IsReShadeProxy(owner);
        auto native = FO4CS::GraphicsProxyCompat::ShaderCaptureDevice(device, reShade);
        if (reShade) {
            static std::atomic<ID3D11Device*> loggedDevice{ nullptr };
            if (loggedDevice.exchange(device) != device) {
                if (native) {
                    SPDLOG_INFO("[CloudShadows] ReShade shader capture uses native device {} behind proxy {}",
                        static_cast<void*>(native.Get()), static_cast<void*>(device));
                } else {
                    SPDLOG_ERROR("[CloudShadows] ReShade device does not expose its native shader interface; capture left unchanged");
                }
            }
        }
        return native;
    }

    // A game-folder d3d11.dll that returns the native device unwrapped leaves
    // System32 d3d11.dll as the shader-creation implementation the game calls.
    // Without this, the name-based check refused it as a foreign interceptor
    // and no shader identity was captured (user report, 29 Sep 2026).
    void NoteGameFacingD3D11Device(
        ID3D11Device* device, bool gameFacing, const char* source) noexcept
    {
        if (!gameFacing || g_passThroughNativeD3D11.load(std::memory_order_acquire))
            return;
        const HMODULE proxy = GetModuleHandleW(L"d3d11.dll");
        const HMODULE native = NativeSystemD3D11Module();
        std::uintptr_t* vtable = nullptr;
        if (!proxy || !native || !ReadValidatedComVTable(device, 15, &vtable))
            return;
        HMODULE owner = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(vtable[0]), &owner);
        const FO4CS::GraphicsProxyCompat::NativeDeviceEvidence evidence{
            .foreignD3D11Module = proxy != native,
            .enbModule = FO4CS::EnbCompat::IsEnbModule(proxy),
            .reShadeModule = IsReShadeProxy(proxy),
            .gameFacingDevice = gameFacing,
            .nativeDeviceObject = owner == native,
        };
        if (!FO4CS::GraphicsProxyCompat::AcceptNativeD3D11BehindProxy(evidence))
            return;
        if (!g_passThroughNativeD3D11.exchange(native, std::memory_order_acq_rel)) {
            SPDLOG_INFO(
                "[CloudShadows] d3d11.dll proxy {} returned the native device {} "
                "via {}; shader capture uses {}",
                ModulePathUtf8(proxy), static_cast<void*>(device), source,
                ModulePathUtf8(native));
        }
    }

    inline std::atomic<bool> g_createVSHookInstalled{ false };
    inline std::atomic<bool> g_createPSHookInstalled{ false };
    inline std::atomic<std::uint32_t> g_hookUnavailableMask{
        FO4CloudShadowsMenuBridge::kCreateDeviceHookUnavailable |
        FO4CloudShadowsMenuBridge::kPresentHookUnavailable |
        FO4CloudShadowsMenuBridge::kCreateVertexShaderHookUnavailable |
        FO4CloudShadowsMenuBridge::kCreatePixelShaderHookUnavailable |
        FO4CloudShadowsMenuBridge::kDrawHookUnavailable |
        FO4CloudShadowsMenuBridge::kBeginTechniqueHookUnavailable
    };

    void SetHookAvailable(std::uint32_t bit, bool available) noexcept
    {
        if (available)
            g_hookUnavailableMask.fetch_and(~bit, std::memory_order_release);
        else
            g_hookUnavailableMask.fetch_or(bit, std::memory_order_release);
    }

    // Strong ownership is retained for every raw renderer pointer published
    // through CloudShadows.h. Publication/replacement happens on the render
    // thread; auxiliary device-creation callbacks never replace this trio.
    // The owners are intentionally never destroyed: releasing D3D objects
    // from DLL static destructors would run under the loader lock at process
    // exit, after the driver's worker threads are already gone.
    std::mutex g_rendererBindingMutex;
    ComPtr<ID3D11Device>& g_ownedRendererDevice = *new ComPtr<ID3D11Device>();
    ComPtr<ID3D11DeviceContext>& g_ownedRendererContext =
        *new ComPtr<ID3D11DeviceContext>();
    ComPtr<IDXGISwapChain>& g_ownedRendererSwapChain =
        *new ComPtr<IDXGISwapChain>();
    std::atomic<ID3D11Device*> g_publishedRendererDevice{ nullptr };
    std::atomic<ID3D11DeviceContext*> g_publishedRendererContext{ nullptr };
    std::atomic<IDXGISwapChain*> g_publishedRendererSwapChain{ nullptr };
    // Loading screens and gameplay can Present on different threads. A worker
    // BeginTechnique must never permanently claim ownership of menu/settings
    // mutations. Only the authenticated main-chain Present scope owns them.
    thread_local uint32_t g_presentBoundaryDepth = 0;
    struct ScopedPresentBoundary
    {
        ScopedPresentBoundary() noexcept { ++g_presentBoundaryDepth; }
        ~ScopedPresentBoundary() { --g_presentBoundaryDepth; }
    };

    [[nodiscard]] bool IsRenderThread() noexcept
    {
        return g_presentBoundaryDepth != 0;
    }

    struct BridgeSettingsState
    {
        std::mutex mutex;
        CloudShadows::Settings pending{};
        bool pendingEnabled{ true };
        bool pendingResetGodrayOcclusion{ false };
        bool hasPending{ false };
        // Host menus call Load/Save from their own threads; both are queued
        // for the next authoritative Present like ApplySettings.
        bool pendingLoad{ false };
        bool pendingSave{ false };
        FO4CloudShadowsMenuBridge::SettingsV1 snapshot{};
        bool snapshotInitialized{ false };
    };
    BridgeSettingsState g_bridgeSettings;

    [[nodiscard]] FO4CloudShadowsMenuBridge::SettingsV1 MakeBridgeSettingsSnapshot(
        const CloudShadows::Settings& source,
        bool enabled) noexcept
    {
        using FO4CloudShadowsMenuBridge::SettingsV1;
        return SettingsV1{
            .structSize = sizeof(SettingsV1),
            .abiVersion = FO4CloudShadowsMenuBridge::kAbiVersion,
            .enabled = enabled ? 1u : 0u,
            .reserved = 0u,
            .opacity = source.Opacity,
            .cloudHeight = source.CloudHeight,
            .layerHeightStep = source.LayerHeightStep,
            .worldTileSize = source.WorldTileSize,
            .layerScaleMultiplier = source.LayerScaleMultiplier,
            .verticalOpticalDepth = source.VerticalOpticalDepth,
            .sunAngularRadius = source.SunAngularRadius,
            .maxOpticalSlant = source.MaxOpticalSlant,
            .baseMipBias = source.BaseMipBias,
            .sunFadeStart = source.SunFadeStart,
            .sunFadeEnd = source.SunFadeEnd,
            .debugMode = source.DebugMode,
            .maxLayers = source.MaxLayers,
        };
    }

    void RefreshBridgeSettingsSnapshotOnRenderThread() noexcept
    {
        if (!IsRenderThread())
            return;
        const auto snapshot = MakeBridgeSettingsSnapshot(
            CloudShadows::g_settings,
            CloudShadows::g_shadowsEnabled.load(std::memory_order_acquire));
        std::lock_guard lock(g_bridgeSettings.mutex);
        g_bridgeSettings.snapshot = snapshot;
        g_bridgeSettings.snapshotInitialized = true;
    }

    void ApplyPendingBridgeSettingsOnRenderThread() noexcept
    {
        if (!IsRenderThread())
            return;
        CloudShadows::Settings pending{};
        bool enabled = true;
        bool apply = false;
        bool resetGodrayOcclusion = false;
        bool load = false;
        bool save = false;
        {
            std::lock_guard lock(g_bridgeSettings.mutex);
            if (g_bridgeSettings.hasPending) {
                pending = g_bridgeSettings.pending;
                enabled = g_bridgeSettings.pendingEnabled;
                resetGodrayOcclusion = g_bridgeSettings.pendingResetGodrayOcclusion;
                g_bridgeSettings.pendingResetGodrayOcclusion = false;
                g_bridgeSettings.hasPending = false;
                apply = true;
            }
            load = std::exchange(g_bridgeSettings.pendingLoad, false);
            save = std::exchange(g_bridgeSettings.pendingSave, false);
        }
        if (apply) {
            if (resetGodrayOcclusion)
                FO4CS::GodraysIntegration::SetCloudOcclusionEnabled(false);
            const bool wasEnabled = CloudShadows::g_shadowsEnabled.load(
                std::memory_order_acquire);
            CloudShadows::g_settings = pending;
            CloudShadows::g_shadowsEnabled.store(
                enabled, std::memory_order_release);
            if (wasEnabled != enabled)
                CloudShadows::InvalidateWorldCloudCaptureForToggle();
        }
        // Apply precedes the queued load/save, matching the host's call order.
        if (load)
            (void)CloudShadows::LoadSettings();
        if (save)
            CloudShadows::SaveSettings();
        RefreshBridgeSettingsSnapshotOnRenderThread();
    }

    // A direct render-thread change supersedes any older queued request.
    void DiscardQueuedBridgeSettings() noexcept
    {
        std::lock_guard lock(g_bridgeSettings.mutex);
        g_bridgeSettings.hasPending = false;
        g_bridgeSettings.pendingResetGodrayOcclusion = false;
    }

    enum class TechniqueKind : uint8_t {
        kOther,
        kDFLight,
        kDFPrepass,
        kDFComposite,
        kSky,
        kWater
    };

    // BeginTechnique and immediate-context draws execute serially on the
    // render thread. Keeping phase state TLS prevents deferred worker draws
    // from observing a process-global DFLight/Sky classification.
    struct TechniqueState {
        TechniqueKind kind{ TechniqueKind::kOther };
        uint32_t skyTechnique{ 0 };
        uint32_t dfLightPixelDescriptor{ 0 };
        bool sunShaderValidated{ false };
        bool skyShadersAuthenticated{ false };
        ComPtr<ID3D11PixelShader> dfLightVanillaPS;
        ComPtr<ID3D11PixelShader> dfLightPatchedPS;
        ComPtr<ID3D11PixelShader> waterVanillaPS;
        ComPtr<ID3D11PixelShader> waterPatchedPS;
        ComPtr<ID3D11VertexShader> skyVertexShader;
        ComPtr<ID3D11PixelShader> skyPixelShader;
    };
    thread_local TechniqueState g_techniqueState;
    thread_local bool g_worldRenderPhaseActive = false;
    thread_local uint32_t g_internalDrawDepth = 0;
    thread_local uint32_t g_nativeBeginTechniqueDepth = 0;
    std::mutex g_beginTechniqueHookMutex;
    std::atomic_bool g_beginTechniqueHookInstalled{ false };
    std::atomic<std::uint32_t> g_acceptedHostCapabilities{ 0u };

    [[nodiscard]] constexpr bool IsDirectionalSunDescriptor(
        uint32_t pixelDescriptor) noexcept
    {
        return SIE::IsPotentialDirectionalSunDescriptor(pixelDescriptor);
    }

    struct ScopedInternalDraw {
        ScopedInternalDraw() { ++g_internalDrawDepth; }
        ~ScopedInternalDraw() { --g_internalDrawDepth; }
        ScopedInternalDraw(const ScopedInternalDraw&) = delete;
        ScopedInternalDraw& operator=(const ScopedInternalDraw&) = delete;
    };

    inline std::atomic<uint32_t> g_dfLightSwapHits{0};
    inline std::atomic<uint32_t> g_dfLightMissDuringPhase{0};
	inline std::atomic<uint64_t> g_actualDfLightSwapHits{ 0 };
	inline std::atomic<uint64_t> g_lastActualDfLightShaderHash{ 0 };
	inline std::atomic<uint32_t> g_lastActualDfLightPixelDescriptor{ 0 };

    bool IsCapturedImmediateContext(ID3D11DeviceContext* ctx) noexcept
    {
        // RendererData::context is the reviewed immediate-context field on all
        // three supported runtimes. Pointer identity avoids a virtual GetType
        // call on a stale/non-authoritative worker context in this hot path.
        return ctx && ctx == g_publishedRendererContext.load(
                                  std::memory_order_acquire);
    }

    // The thread that most recently used the authoritative immediate context.
    // Fallout renders and presents on one thread at a time, but loading
    // screens hand the renderer to another thread. D3D11 contexts are not
    // thread-safe, so state queries and lifecycle work run only on this thread.
    std::atomic<DWORD> g_immediateContextThread{ 0 };

    void NoteImmediateContextThread() noexcept
    {
        const DWORD thread = GetCurrentThreadId();
        if (g_immediateContextThread.load(std::memory_order_relaxed) != thread)
            g_immediateContextThread.store(thread, std::memory_order_relaxed);
    }

    [[nodiscard]] bool OwnsImmediateContext() noexcept
    {
        const DWORD owner =
            g_immediateContextThread.load(std::memory_order_relaxed);
        return owner == 0 || owner == GetCurrentThreadId();
    }

    // Initialization and device-change teardown create and release every
    // object that Present, Prepass and capture use. Exactly one thread runs
    // them at a time; a concurrent caller skips instead of waiting.
    std::mutex g_lifecycleMutex;

    void LogHookException(const char* site) noexcept
    {
        static std::atomic<uint32_t> failures{ 0 };
        const uint32_t count = failures.fetch_add(1, std::memory_order_relaxed) + 1;
        if (count <= 4 || (count & (count - 1)) == 0) {
            SPDLOG_ERROR("[CloudShadows] {} failed with an exception (#{}); "
                "the frame is left vanilla", site, count);
        }
    }

    void RetryBeginTechniqueHookIfDue() noexcept;

    void TryInitialize() noexcept
    {
        if (CloudShadows::g_initialized.load(std::memory_order_acquire) ||
            !OwnsImmediateContext())
            return;
        std::unique_lock lock(g_lifecycleMutex, std::try_to_lock);
        if (!lock.owns_lock())
            return;
        CloudShadows::Initialize();
    }
    void FinalizeFrameAtPresent() noexcept
    {
        auto& phase = g_techniqueState;
        // DFLight normally commits and closes the Sky epoch. Clear-sky,
        // menu, and unusual renderer paths may omit DFLight, so Present is
        // the authoritative frame boundary and must publish that epoch too.
        // A lighting technique closes the Sky phase even when its shader is
        // unsupported or the feature is disabled. Commit by advertised epoch,
        // not by the open-phase bit, so clear-sky/weather changes cannot stall.
        auto* publishedContext = g_publishedRendererContext.load(
            std::memory_order_acquire);
        if (IsCapturedImmediateContext(publishedContext))
            CloudShadows::CommitWorldCloudFrameAtPresent(publishedContext);
        phase = {};
        g_worldRenderPhaseActive = false;
        const uint64_t completedDispatchStamp =
            CloudShadows::g_shadowMaskSuccessStamp.exchange(
                0, std::memory_order_acq_rel);
        CloudShadows::g_shadowMaskValid.store(
            false, std::memory_order_release);
        auto* publishedDevice = g_publishedRendererDevice.load(
            std::memory_order_acquire);
        const bool deviceHealthy = publishedDevice &&
            SUCCEEDED(publishedDevice->GetDeviceRemovedReason());
        if (!deviceHealthy) {
            CloudShadows::InvalidateShadowMaskState();
            return;
        }
        // Do not compare the dispatch stamp with the epoch published above:
        // a valid ordering is DFLight(E), Sky capture(E+1), Present commit(E+1).
        CloudShadows::g_lastCompletedShadowMaskValid.store(
            completedDispatchStamp != 0, std::memory_order_release);
    }

    struct IDXGISwapChain_Present
    {
        struct FrameReport
        {
            bool enabled{};
            bool maskValid{};
            bool lightingApplied{};
        };

        // All plugin work at the frame boundary. Any failure leaves this one
        // frame vanilla; an exception must never unwind into DXGI or the game.
        static FrameReport BeginFrameBoundary(IDXGISwapChain* swapChain) noexcept
        {
            FrameReport report{};
            try {
                NoteImmediateContextThread();
                FO4CS::RuntimeAPI::AdvanceValidationEpoch();
                // Attribute this already-rendered frame before F10 or a
                // settings reload changes the state for the NEXT frame.
                report.enabled = CloudShadows::g_shadowsEnabled.load(
                    std::memory_order_acquire);
                // A later rejected secondary-view attempt does not undo a mask
                // already dispatched for this main frame. Use the frame latch.
                report.maskValid = CloudShadows::g_shadowMaskSuccessStamp.load(
                    std::memory_order_acquire) != 0;
                static thread_local uint64_t previousSwapHits = 0;
                const auto swapHits = g_actualDfLightSwapHits.load(
                    std::memory_order_acquire);
                report.lightingApplied = swapHits != previousSwapHits;
                previousSwapHits = swapHits;
                FO4CS::CloudComparison::EndGpuFrame(CloudShadows::GetD3DContext(),
                    report.maskValid && report.lightingApplied &&
                        CloudShadows::g_settings.DebugMode == 0.0f);
                ApplyPendingBridgeSettingsOnRenderThread();
                CloudShadows::PollShadowToggle();
                TryInitialize();
                RetryBeginTechniqueHookIfDue();
                FO4CS::CloudComparison::MaintainShaders(
                    CloudShadows::GetD3DDevice());
                if constexpr (FO4CS::BuildFeatures::kDeveloperTools) {
                    static uint32_t presentCount = 0;
                    if ((++presentCount % 600) == 0) {
                        SPDLOG_INFO(
                            "[CloudShadows] Present #{} init={} "
                            "frameDispatchStamp={} geometryCapture={}/{}/{} draws={}",
                            presentCount,
                            CloudShadows::g_initialized.load(std::memory_order_relaxed),
                            CloudShadows::g_shadowMaskSuccessStamp.load(
                                std::memory_order_acquire),
                            CloudShadows::g_geometryCaptureAttempts.load(std::memory_order_relaxed),
                            CloudShadows::g_geometryCapturePublished.load(std::memory_order_relaxed),
                            CloudShadows::g_geometryCaptureRejected.load(std::memory_order_relaxed),
                            CloudShadows::g_geometryCaptureDraws.load(std::memory_order_relaxed));
                    }
                }
                {
                    FO4CS::CpuProfile::Scope cpuTiming(FO4CS::CpuProfile::Stage::FrameCommit);
                    FinalizeFrameAtPresent();
                }
                CloudShadows::AcceptanceRunner::TickAtPresent({
                    .actualDfLightSwapHits =
                        g_actualDfLightSwapHits.load(std::memory_order_acquire),
                    .lastVanillaShaderHash =
                        g_lastActualDfLightShaderHash.load(std::memory_order_acquire),
                    .lastPixelDescriptor =
                        g_lastActualDfLightPixelDescriptor.load(std::memory_order_acquire)
                });
                // F11 menu: draw last so ImGui composites on top of the
                // finished frame, just before the flip.
                Overlay::Draw(swapChain);
                FO4CS::CloudComparison::RetirePreview();
            } catch (...) {
                LogHookException("Present frame boundary");
            }
            return report;
        }

        static void EndFrameBoundary(IDXGISwapChain* swapChain, HRESULT result,
            UINT syncInterval, const FrameReport& report) noexcept
        {
            try {
                CloudShadows::AcceptanceRunner::CompletePresent(SUCCEEDED(result));
                FO4CS::ManualFpsLog::AfterPresent(
                    swapChain, report.enabled, result == S_OK, report.maskValid,
                    report.lightingApplied, syncInterval != 0);
                FO4CS::PrivateProfile::AfterPresent(
                    swapChain, result, report.maskValid, report.lightingApplied);
            } catch (...) {
                LogHookException("Present completion");
            }
            if (result == DXGI_ERROR_DEVICE_REMOVED ||
                result == DXGI_ERROR_DEVICE_RESET) {
                CloudShadows::InvalidateShadowMaskState();
            }
        }

        static HRESULT Invoke(PresentFn original, IDXGISwapChain* This,
            UINT SyncInterval, UINT Flags)
        {
            FO4CS::RendererLifetime::Scope rendererLifetime;
            if (!original)
                return DXGI_ERROR_INVALID_CALL;
            FO4CS::PresentDetours::CallScope call(This,
                g_publishedRendererSwapChain.load(std::memory_order_acquire), Flags);
            if (!call.Accepted())
                return original(This, SyncInterval, Flags);

            ScopedPresentBoundary boundary;
            const auto report = BeginFrameBoundary(This);
            HRESULT result;
            {
                FO4CS::CpuProfile::Scope cpuTiming(FO4CS::CpuProfile::Stage::Present);
                result = original(This, SyncInterval, Flags);
            }
            EndFrameBoundary(This, result, SyncInterval, report);
            return result;
        }
    };
    bool InstallPresentHook(
        IDXGISwapChain* swapChain,
        const char* source,
        bool authoritativeRendererChain)
    {
        FO4CS::RendererLifetime::Scope rendererLifetime;
        bool selectChain = authoritativeRendererChain;
        {
            std::lock_guard bindingLock(g_rendererBindingMutex);
            selectChain = selectChain || !g_ownedRendererSwapChain;
        }
        const auto unavailable = [&] {
            if (selectChain) {
                SetHookAvailable(
                    FO4CloudShadowsMenuBridge::kPresentHookUnavailable, false);
                // A replaced renderer must not keep using the old chain as a
                // substitute boundary while its actual Present is unavailable.
                if (authoritativeRendererChain)
                    g_publishedRendererSwapChain.store(nullptr, std::memory_order_release);
            }
            return false;
        };
        std::uintptr_t* vtable = nullptr;
        if (!ReadValidatedComVTable(swapChain, 8, &vtable))
            return unavailable();
        const auto entry = vtable[8];
        // RendererData supplies the authoritative COM object's actual Present
        // method, including graphics wrappers/overlays. During provisional
        // creation retain the narrower native/known-proxy module check.
        if (!authoritativeRendererChain &&
            !IsExecutableAddressInModule(entry, L"dxgi.dll"))
            return unavailable();

        // Inline detours retain private, per-method trampolines. Never write a
        // vtable slot: Steam may replace that slot and chain to its previous
        // value while also patching DXGI, which caused a recursion in the old
        // vtable implementation. A wrapper needs its own route even when a
        // native DXGI detour is already installed.
        const auto route = FO4CS::PresentDetours::Ensure(
            entry, &IDXGISwapChain_Present::Invoke);
        if (!route.ready) {
            if (route.attempted || route.error != ERROR_RETRY) {
                static std::atomic<std::uintptr_t> lastFailedEntry{};
                if (route.attempted || lastFailedEntry.exchange(entry) != entry)
                    SPDLOG_ERROR("[CloudShadows] Present route unavailable: "
                        "error={} entry={} swap={}; renderer maintenance will retry",
                        route.error, reinterpret_cast<void*>(entry), (void*)swapChain);
            }
            return unavailable();
        }
        if (route.installed) {
            HMODULE module = nullptr;
            wchar_t path[512]{};
            char utf8[1536]{};
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                    GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                    reinterpret_cast<LPCWSTR>(entry), &module)) {
                GetModuleFileNameW(module, path, 512);
                WideCharToMultiByte(CP_UTF8, 0, path, -1, utf8,
                    static_cast<int>(sizeof(utf8)), nullptr, nullptr);
            }
            SPDLOG_INFO("[CloudShadows] Present inline detour installed via {} "
                "on Present {} in {} (route={} trampoline={}) for swap={}; vtable slot untouched",
                source, reinterpret_cast<void*>(entry), utf8, route.route,
                reinterpret_cast<void*>(route.original), (void*)swapChain);
        }
        if (selectChain) {
            std::lock_guard bindingLock(g_rendererBindingMutex);
            if (g_ownedRendererSwapChain.Get() != swapChain) {
                SPDLOG_INFO("[CloudShadows] {} Present chain selected via {}: {} (route={})",
                    authoritativeRendererChain ? "Authoritative" : "Provisional",
                    source, (void*)swapChain, route.route);
                if (g_ownedRendererSwapChain)
                    FO4CS::RendererLifetime::Retire(g_ownedRendererSwapChain);
                g_ownedRendererSwapChain = swapChain;
            }
            g_swapChain = g_ownedRendererSwapChain.Get();
            // Republish even if a failed install temporarily withdrew this
            // same receiver. Hook readiness is established for its own route.
            g_publishedRendererSwapChain.store(g_swapChain, std::memory_order_release);
            SetHookAvailable(FO4CloudShadowsMenuBridge::kPresentHookUnavailable, true);
        }
        return true;
    }

    struct ID3D11Device_CreateVertexShader
    {
        static HRESULT WINAPI thunk(
            ID3D11Device* This,
            const void* pShaderBytecode,
            SIZE_T BytecodeLength,
            ID3D11ClassLinkage* pClassLinkage,
            ID3D11VertexShader** ppVertexShader)
        {
            CreateVertexShaderFn original = nullptr;
            if (This) {
                auto* vtable = *reinterpret_cast<std::uintptr_t**>(This);
                original = ReadComRoute<CreateVertexShaderFn>(
                    This, kCreateVSRouteMarker,
                    reinterpret_cast<std::uintptr_t>(&thunk), L"d3d11.dll");
                if (!original) {
                    std::lock_guard lock(g_comHookMutex);
                    if (const auto it = g_createVSOriginals.find(vtable);
                        it != g_createVSOriginals.end() &&
                        IsExecutableAddressInModule(
                            reinterpret_cast<std::uintptr_t>(it->second),
                            L"d3d11.dll")) {
                        original = it->second;
                    }
                }
            }
            if (!original)
                return E_UNEXPECTED;

            const HRESULT hr = original(
                This, pShaderBytecode, BytecodeLength, pClassLinkage,
                ppVertexShader);
            if (SUCCEEDED(hr) && ppVertexShader && *ppVertexShader &&
                pShaderBytecode && BytecodeLength > 0) {
                // Capture identity only for the static-linkage ABI replayed by
                // the world-cloud path. A bytecode match does not authenticate
                // class-instance bindings.
                if (pClassLinkage) {
                    static std::atomic<bool> loggedLinkedShader{ false };
                    if (!loggedLinkedShader.exchange(true)) {
                        SPDLOG_WARN(
                            "[CloudShadows] Dynamic-linkage vertex shader "
                            "observed; excluded from cloud capture");
                    }
                    return hr;
                }

                const uint64_t hash = SIE::DFLightPatcher::HashDXBC(
                    pShaderBytecode, static_cast<size_t>(BytecodeLength));
                bool recorded = false;
                try {
                    recorded = SIE::DFLightPatcher::RecordShaderHash(
                        *ppVertexShader, hash);
                } catch (...) {
                    recorded = false;
                }
                if (!recorded) {
                    static std::atomic<uint32_t> failures{ 0 };
                    const uint32_t n = ++failures;
                    if (n <= 5) {
                        SPDLOG_ERROR(
                            "[CloudShadows] Failed to attach immutable VS "
                            "identity #{} vs={} hash=0x{:016X}",
                            n, static_cast<void*>(*ppVertexShader), hash);
                    }
                }
            }
            return hr;
        }
    };

    // A refused interceptor on an auxiliary or wrapped inner device is expected
    // (ENB). On the game's renderer device it means no shader identity and so
    // no cloud shadows; the per-vtable INFO line hides that behind a proxy.
    void ReportRendererShaderCaptureRefused(
        ID3D11Device* requestedDevice, const char* method,
        std::uintptr_t current, HMODULE owner) noexcept
    {
        if (!requestedDevice || requestedDevice !=
                g_publishedRendererDevice.load(std::memory_order_acquire))
            return;
        static std::atomic<bool> logged{ false };
        if (logged.exchange(true))
            return;
        SPDLOG_ERROR(
            "[CloudShadows] Renderer device {} routes {} to {} in {}, which is not a "
            "supported d3d11.dll implementation (d3d11.dll is {}); shader capture is "
            "unavailable, so cloud shadows cannot be drawn",
            static_cast<void*>(requestedDevice), method,
            reinterpret_cast<const void*>(current), ModulePathUtf8(owner),
            ModulePathUtf8(GetModuleHandleW(L"d3d11.dll")));
    }

    bool InstallCreateVertexShaderHook(ID3D11Device* device, bool authoritative = true) noexcept
    {
        ID3D11Device* const requestedDevice = device;
        const auto captureDevice = ShaderCaptureDevice(device);
        device = captureDevice.Get();
        // Auxiliary devices (created by overlays or the loader) must not
        // overwrite the renderer device's hook diagnostics.
        const auto reportAvailability = [authoritative](bool available) noexcept {
            if (authoritative)
                SetHookAvailable(FO4CloudShadowsMenuBridge::kCreateVertexShaderHookUnavailable, available);
        };
        if (!device) {
            reportAvailability(false);
            return false;
        }
        std::uintptr_t* vtable = nullptr;
        if (!ReadValidatedComVTable(device, 12, &vtable)) {
            reportAvailability(false);
            return false;
        }
        const auto thunk = reinterpret_cast<std::uintptr_t>(
            &ID3D11Device_CreateVertexShader::thunk);
        constexpr size_t kCreateVertexShaderSlot = 12;
        const std::uintptr_t current = vtable[kCreateVertexShaderSlot];
        CreateVertexShaderFn downstream = ReadComRoute<CreateVertexShaderFn>(
            device, kCreateVSRouteMarker, thunk, L"d3d11.dll");
        bool objectRouteReady = downstream != nullptr;
        bool routeDataFailed = false;
        bool installThunk = false;
        bool newerOuterHook = false;
        bool refusedInterceptor = false;
        bool unsupportedInterceptor = false;
        bool hookReady = false;
        std::uintptr_t expectedCurrent = 0;
        HMODULE unsupportedOwner = nullptr;
        {
            std::lock_guard lock(g_comHookMutex);
            if (!downstream) {
                if (current == thunk) {
                    if (const auto vtableRoute = g_createVSOriginals.find(vtable);
                        vtableRoute != g_createVSOriginals.end() &&
                        IsExecutableAddressInModule(
                            reinterpret_cast<std::uintptr_t>(vtableRoute->second),
                            L"d3d11.dll")) {
                        downstream = vtableRoute->second;
                    }
                } else if (current && IsExecutableAddressInModule(
                               current, L"d3d11.dll", &unsupportedOwner)) {
                    downstream = reinterpret_cast<CreateVertexShaderFn>(current);
                    g_createVSOriginals.erase(vtable);
                    g_createVSOriginals.emplace(vtable, downstream);
                } else {
                    refusedInterceptor = true;
                    unsupportedInterceptor =
                        g_createVSOuterHooksObserved.insert(vtable).second;
                }
            }

            if (downstream) {
                g_createVSOriginals.insert_or_assign(vtable, downstream);
                if (!objectRouteReady) {
                    objectRouteReady = SetComRoute(
                        device, kCreateVSRouteMarker, downstream,
                        thunk, L"d3d11.dll");
                    routeDataFailed = !objectRouteReady;
                }
                if (objectRouteReady && current != thunk) {
                    const auto permanentDownstream =
                        reinterpret_cast<std::uintptr_t>(downstream);
                    if (current == permanentDownstream) {
                        installThunk = true;
                        expectedCurrent = current;
                    } else {
                        newerOuterHook =
                            g_createVSOuterHooksObserved.insert(vtable).second;
                    }
                }
                hookReady = objectRouteReady && current == thunk;
            }
        }
        if (installThunk) {
            std::lock_guard lock(g_comHookMutex);
            switch (CompareExchangeProtectedPointer(
                    std::addressof(vtable[kCreateVertexShaderSlot]),
                    expectedCurrent, thunk)) {
            case SlotWrite::kWritten:
                hookReady = true;
                SPDLOG_INFO(
                    "[CloudShadows] CreateVertexShader hook "
                    "installed/repaired on device={}",
                    static_cast<void*>(device));
                break;
            case SlotWrite::kChanged:
                hookReady = std::atomic_ref<std::uintptr_t>(
                    vtable[kCreateVertexShaderSlot]).load(
                        std::memory_order_acquire) == thunk;
                SPDLOG_INFO(
                    "[CloudShadows] Concurrent CreateVertexShader hook retained "
                    "outermost on device={}", static_cast<void*>(device));
                break;
            case SlotWrite::kFailed:
                hookReady = false;
                SPDLOG_ERROR(
                    "[CloudShadows] CreateVertexShader vtable write failed "
                    "on device={}", static_cast<void*>(device));
                break;
            }
        } else if (newerOuterHook) {
            hookReady = false;
            SPDLOG_INFO(
                "[CloudShadows] Later CreateVertexShader hook retained "
                "outermost on device={}", static_cast<void*>(device));
        }
        if (routeDataFailed) {
            hookReady = false;
            static std::atomic<bool> loggedMarkerFailure{ false };
            if (!loggedMarkerFailure.exchange(true)) {
                SPDLOG_ERROR(
                    "[CloudShadows] D3D-device route data rejected; "
                    "CreateVertexShader hook left unchanged");
            }
        }
        if (unsupportedInterceptor) {
            hookReady = false;
            SPDLOG_LOGGER_CALL(spdlog::default_logger_raw(), ShaderInterceptorLogLevel(),
                "[CloudShadows] Unsupported pre-existing CreateVertexShader "
                "interceptor at {} (owner={} {}); expected executable code in "
                "d3d11.dll; hook left unchanged",
                reinterpret_cast<const void*>(current),
                static_cast<void*>(unsupportedOwner),
                ModulePathUtf8(unsupportedOwner));
        }
        if (refusedInterceptor) {
            ReportRendererShaderCaptureRefused(
                requestedDevice, "CreateVertexShader", current, unsupportedOwner);
        }
        reportAvailability(hookReady);
        return hookReady;
    }

    struct ID3D11Device_CreatePixelShader
    {
        static HRESULT WINAPI thunk(
            ID3D11Device* This,
            const void* pShaderBytecode,
            SIZE_T BytecodeLength,
            ID3D11ClassLinkage* pClassLinkage,
            ID3D11PixelShader** ppPixelShader)
        {
            CreatePixelShaderFn original = nullptr;
            if (This) {
                auto* vtable = *reinterpret_cast<std::uintptr_t**>(This);
                original = ReadComRoute<CreatePixelShaderFn>(
                    This, kCreatePSRouteMarker,
                    reinterpret_cast<std::uintptr_t>(&thunk), L"d3d11.dll");
                if (!original) {
                    std::lock_guard lock(g_comHookMutex);
                    if (const auto it = g_createPSOriginals.find(vtable);
                        it != g_createPSOriginals.end() &&
                        IsExecutableAddressInModule(
                            reinterpret_cast<std::uintptr_t>(it->second),
                            L"d3d11.dll")) {
                        original = it->second;
                    }
                }
            }
            if (!original)
                return E_UNEXPECTED;
            HRESULT hr = original(
                This, pShaderBytecode, BytecodeLength, pClassLinkage,
                ppPixelShader);
            if (SUCCEEDED(hr) && ppPixelShader && *ppPixelShader &&
                pShaderBytecode && BytecodeLength > 0)
            {
                // Patched shaders are compiled without dynamic linkage. Never
                // classify a linked live shader as interchangeable with one;
                // an exact bytecode hash alone does not prove linkage ABI.
                if (pClassLinkage) {
                    static std::atomic<bool> loggedLinkedShader{ false };
                    if (!loggedLinkedShader.exchange(true)) {
                        SPDLOG_WARN("[CloudShadows] Dynamic-linkage pixel shader observed; excluded from cloud-shadow replacement");
                    }
                    return hr;
                }
                uint64_t h = 0;
                // Classification allocates; the game's shader is already
                // created, so a failure here must never reach its caller.
                try {
                    FO4CS::GodraysIntegration::ObservePixelShaderCreated(
                        This, original, pShaderBytecode,
                        static_cast<size_t>(BytecodeLength), *ppPixelShader);
                    h = SIE::DFLightPatcher::HashDXBC(pShaderBytecode, static_cast<size_t>(BytecodeLength));
                    // Record every PS identity: shaders created before the
                    // patcher initializes are rematched by hash afterwards.
                    CloudShadows::g_dfLightPatcher.RecordPSHash(*ppPixelShader, h);
                    // Retain candidate DFLight bytecode so strict sunlight
                    // variants can be patched without a loose corpus.
                    CloudShadows::g_dfLightPatcher.StoreBytecode(h, pShaderBytecode, static_cast<size_t>(BytecodeLength));
                    // Once the strict payload exists, classify immediately.
                    // Readiness rises only after a sunlight signature succeeds.
                    if (CloudShadows::g_dfLightPatcher.IsInitialized())
                        CloudShadows::g_dfLightPatcher.RegisterVanillaPS(h, *ppPixelShader);
                } catch (...) {
                    LogHookException("CreatePixelShader classification");
                }
                static std::atomic<uint32_t> psCreateCount = 0;
                uint32_t n = ++psCreateCount;
                if (n <= 10 || n == 50 || n == 100 || n == 500 || n == 1000 || (n % 2000) == 0) {
                    SPDLOG_INFO("[CloudShadows] CreatePS #{} hash=0x{:016x} ps={} bytes={} patcherReady={}",
                        n, h, (void*)*ppPixelShader, (uint64_t)BytecodeLength,
                        CloudShadows::g_dfLightPatcher.IsReady());
                }
            }
            return hr;
        }
    };

    bool InstallCreatePixelShaderHook(ID3D11Device* device, bool authoritative = true) noexcept
    {
        ID3D11Device* const requestedDevice = device;
        const auto captureDevice = ShaderCaptureDevice(device);
        device = captureDevice.Get();
        // Auxiliary devices (created by overlays or the loader) must not
        // overwrite the renderer device's hook diagnostics.
        const auto reportAvailability = [authoritative](bool available) noexcept {
            if (authoritative)
                SetHookAvailable(FO4CloudShadowsMenuBridge::kCreatePixelShaderHookUnavailable, available);
        };
        if (!device) {
            reportAvailability(false);
            return false;
        }
        std::uintptr_t* vtable = nullptr;
        if (!ReadValidatedComVTable(device, 15, &vtable)) {
            reportAvailability(false);
            return false;
        }
        const auto thunk = reinterpret_cast<std::uintptr_t>(
            &ID3D11Device_CreatePixelShader::thunk);
        const std::uintptr_t current = vtable[15];
        CreatePixelShaderFn downstream = ReadComRoute<CreatePixelShaderFn>(
            device, kCreatePSRouteMarker, thunk, L"d3d11.dll");
        bool objectRouteReady = downstream != nullptr;
        bool routeDataFailed = false;
        bool installThunk = false;
        bool newerOuterHook = false;
        bool refusedInterceptor = false;
        bool unsupportedInterceptor = false;
        bool hookReady = false;
        std::uintptr_t expectedCurrent = 0;
        HMODULE unsupportedOwner = nullptr;
        {
            std::lock_guard lock(g_comHookMutex);
            if (!downstream) {
                if (current == thunk) {
                    if (const auto vtableRoute = g_createPSOriginals.find(vtable);
                        vtableRoute != g_createPSOriginals.end() &&
                        IsExecutableAddressInModule(
                            reinterpret_cast<std::uintptr_t>(vtableRoute->second),
                            L"d3d11.dll")) {
                        downstream = vtableRoute->second;
                    }
                } else if (current && IsExecutableAddressInModule(
                               current, L"d3d11.dll", &unsupportedOwner)) {
                    downstream = reinterpret_cast<CreatePixelShaderFn>(current);
                    g_createPSOriginals.erase(vtable);
                    g_createPSOriginals.emplace(vtable, downstream);
                } else {
                    refusedInterceptor = true;
                    unsupportedInterceptor =
                        g_createPSOuterHooksObserved.insert(vtable).second;
                }
            }

            if (downstream) {
                g_createPSOriginals.insert_or_assign(vtable, downstream);

                if (!objectRouteReady) {
                    objectRouteReady = SetComRoute(
                        device, kCreatePSRouteMarker, downstream,
                        thunk, L"d3d11.dll");
                    routeDataFailed = !objectRouteReady;
                }

                if (objectRouteReady && current != thunk) {
                    const auto permanentDownstream =
                        reinterpret_cast<std::uintptr_t>(downstream);
                    if (current == permanentDownstream) {
                        installThunk = true;
                        expectedCurrent = current;
                    } else {
                        newerOuterHook =
                            g_createPSOuterHooksObserved.insert(vtable).second;
                    }
                }
                hookReady = objectRouteReady && current == thunk;
            }
        }
        if (installThunk) {
            std::lock_guard lock(g_comHookMutex);
            switch (CompareExchangeProtectedPointer(
                    std::addressof(vtable[15]), expectedCurrent, thunk)) {
            case SlotWrite::kWritten:
                hookReady = true;
                SPDLOG_INFO(
                    "[CloudShadows] CreatePixelShader hook installed/repaired on device={}",
                    (void*)device);
                break;
            case SlotWrite::kChanged:
                hookReady = std::atomic_ref<std::uintptr_t>(vtable[15]).load(
                    std::memory_order_acquire) == thunk;
                SPDLOG_INFO(
                    "[CloudShadows] Concurrent CreatePixelShader hook retained outermost on device={}",
                    (void*)device);
                break;
            case SlotWrite::kFailed:
                hookReady = false;
                SPDLOG_ERROR(
                    "[CloudShadows] CreatePixelShader vtable write failed on device={}",
                    (void*)device);
                break;
            }
        } else if (newerOuterHook) {
            hookReady = false;
            SPDLOG_INFO(
                "[CloudShadows] Later CreatePixelShader hook retained outermost on device={}",
                (void*)device);
        }
        if (routeDataFailed) {
            hookReady = false;
            static std::atomic<bool> loggedMarkerFailure{ false };
            if (!loggedMarkerFailure.exchange(true)) {
                SPDLOG_ERROR(
                    "[CloudShadows] D3D-device route data rejected; CreatePixelShader hook left unchanged");
            }
        }
        if (unsupportedInterceptor) {
            hookReady = false;
            SPDLOG_LOGGER_CALL(spdlog::default_logger_raw(), ShaderInterceptorLogLevel(),
                "[CloudShadows] Unsupported pre-existing CreatePixelShader interceptor at {} "
                "(owner={} {}); expected executable code in d3d11.dll; hook left unchanged",
                reinterpret_cast<const void*>(current),
                static_cast<void*>(unsupportedOwner),
                ModulePathUtf8(unsupportedOwner));
        }
        if (refusedInterceptor) {
            ReportRendererShaderCaptureRefused(
                requestedDevice, "CreatePixelShader", current, unsupportedOwner);
        }
        reportAvailability(hookReady);
        return hookReady;
    }

    struct SwapState {
        ID3D11PixelShader* vanillaPS = nullptr;
        ID3D11ShaderResourceView* prevT47 = nullptr;
        ComPtr<ID3D11PixelShader> patchedPS;
        uint64_t shaderHash = 0;
        uint32_t pixelDescriptor = 0;
        bool swapped = false;
    };

    bool GetStaticBoundPixelShader(
        ID3D11DeviceContext* context,
        ID3D11PixelShader** shader) noexcept
    {
        if (!context || !shader)
            return false;
        *shader = nullptr;
        // A null instance array reports only the bound class-instance count.
        UINT instanceCount = 0;
        context->PSGetShader(shader, nullptr, &instanceCount);
        if (instanceCount != 0) {
            if (*shader) {
                (*shader)->Release();
                *shader = nullptr;
            }
            static std::atomic<bool> loggedLinkedBinding{ false };
            if (!loggedLinkedBinding.exchange(true)) {
                SPDLOG_WARN("[CloudShadows] Bound DFLight shader uses class instances; replacement disabled for that binding");
            }
            return false;
        }
        return *shader != nullptr;
    }

    bool GetStaticBoundSkyShaders(
        ID3D11DeviceContext* context,
        ID3D11VertexShader** vertexShader,
        ID3D11PixelShader** pixelShader) noexcept
    {
        if (!context || !vertexShader || !pixelShader)
            return false;
        *vertexShader = nullptr;
        *pixelShader = nullptr;

        UINT vertexClassCount = 0;
        context->VSGetShader(vertexShader, nullptr, &vertexClassCount);
        UINT pixelClassCount = 0;
        context->PSGetShader(pixelShader, nullptr, &pixelClassCount);

        if (!*vertexShader || !*pixelShader || vertexClassCount != 0 ||
            pixelClassCount != 0) {
            if (*vertexShader) {
                (*vertexShader)->Release();
                *vertexShader = nullptr;
            }
            if (*pixelShader) {
                (*pixelShader)->Release();
                *pixelShader = nullptr;
            }
            return false;
        }
        return true;
    }

    struct StockSkyShaderHashes
    {
        uint64_t vertex{};
        uint64_t pixel{};
        uint64_t compatiblePixel{};
    };

    [[nodiscard]] StockSkyShaderHashes ExpectedStockSkyShaderHashes(
        FO4CS::F4SECompat::RuntimeTarget target,
        uint32_t skyTechnique) noexcept
    {
        using FO4CS::F4SECompat::RuntimeTarget;
        const bool flat = FO4CS::F4SECompat::IsFlatRuntime(target);
        const bool vr = target == RuntimeTarget::kVR;
        if (!flat && !vr)
            return {};

        switch (skyTechnique) {
        case CloudShadows::kSkyTechniqueClouds:
            return flat
                ? StockSkyShaderHashes{
                      0x86C6EA0FF7F00137ULL, 0x8E88AA0367139E3DULL }
                : StockSkyShaderHashes{
                      0xE0DCCF1AA3930CDBULL, 0x0219856733164CB0ULL,
                      0x6D2B9D973AF2EC0DULL };
        case CloudShadows::kSkyTechniqueCloudsLerp:
            return flat
                ? StockSkyShaderHashes{
                      0x65B9ECF2BD55648AULL, 0xD2C1A25885A8C5D8ULL }
                : StockSkyShaderHashes{
                      0x4D3AEFC3CC2C5351ULL, 0x7C98FE0C571E1916ULL,
                      0x9D6DBBA74E764A0CULL };
        case CloudShadows::kSkyTechniqueCloudsFade:
            // CloudsFade deliberately aliases the Clouds vertex shader in all
            // three audited stock packages; its pixel formula is distinct.
            return flat
                ? StockSkyShaderHashes{
                      0x86C6EA0FF7F00137ULL, 0xA4C32FA7398E1DDBULL }
                : StockSkyShaderHashes{
                      0xE0DCCF1AA3930CDBULL, 0x9672C2620203FD20ULL,
                      0x585F89F70474752CULL };
        default:
            return {};
        }
    }

    [[nodiscard]] bool AuthenticateSkyShaders(
        uint32_t skyTechnique,
        ID3D11VertexShader* vertexShader,
        ID3D11PixelShader* pixelShader,
        uint64_t* observedVertexHash = nullptr,
        uint64_t* observedPixelHash = nullptr) noexcept
    {
        const uint64_t vertexHash =
            SIE::DFLightPatcher::LookupShaderHash(vertexShader);
        const uint64_t pixelHash =
            SIE::DFLightPatcher::LookupShaderHash(pixelShader);
        if (observedVertexHash)
            *observedVertexHash = vertexHash;
        if (observedPixelHash)
            *observedPixelHash = pixelHash;

        const auto expected = ExpectedStockSkyShaderHashes(
            FO4CS::RuntimeAPI::GetSingleton().Target(), skyTechnique);
        // These exact FO4VR Deferred 0.5.0-dev cache variants preserve native
        // cloud UV/alpha and both outputs. Their only executable difference
        // is equivalent CB12 motion-vector indexing (see compatibility tests).
        const bool stock = expected.vertex != 0 && expected.pixel != 0 &&
            vertexHash == expected.vertex && (pixelHash == expected.pixel ||
                (expected.compatiblePixel != 0 && pixelHash == expected.compatiblePixel));
        if (stock)
            return true;
        const bool community = FO4CS::F4SECompat::IsFlatRuntime(
            FO4CS::RuntimeAPI::GetSingleton().Target()) &&
            FO4CS::CommunityShadersCompatibility::IsCloudPair(skyTechnique, vertexHash, pixelHash) &&
            IsCommunityShadersModule(GetModuleHandleW(L"FO4CommunityShaders.dll"));
        if (community) {
            static std::atomic<bool> logged{ false };
            if (!logged.exchange(true))
                SPDLOG_INFO("[Compatibility] FO4 Community Shaders cloud capture authenticated; preserving CS shaders and lighting features");
        }
        return community;
    }

    static SwapState BeginSwapUnchecked(ID3D11DeviceContext* ctx, SwapState& s);

    // Never lets an exception reach the driver entry. A failure before the
    // swap leaves the draw vanilla; EndSwap releases whatever was acquired.
    static SwapState BeginSwap(ID3D11DeviceContext* ctx) noexcept
    {
        SwapState s;
        try {
            return BeginSwapUnchecked(ctx, s);
        } catch (...) {
            LogHookException("DFLight shader swap");
            return s;
        }
    }

    static SwapState BeginSwapUnchecked(ID3D11DeviceContext* ctx, SwapState& s)
    {
        // Code detours can see driver entry points shared by deferred
        // contexts. All cloud work is intentionally restricted to the one
        // captured immediate context whose BeginTechnique state we own.
        if (g_internalDrawDepth != 0 || !IsCapturedImmediateContext(ctx))
            return s;

        // A native opacity cube must have been published before any DFLight
        // state inspection or full-screen compute work is useful.  This is a
        // deliberately cheap hot-path gate: startup, interiors and rejected
        // native captures remain identical to vanilla lighting.
        if (CloudShadows::g_worldCloudActiveLayers.load(
                std::memory_order_acquire) == 0 ||
            CloudShadows::g_worldCloudCommittedEpoch.load(
                std::memory_order_acquire) == 0) {
            return s;
        }

        if (!CloudShadows::g_dfLightPatcher.IsReady() ||
            !CloudShadows::g_cloudShadowSRV) {
            return s;
        }
        // Gate on the active DFLight technique AND the swap-map lookup. Both
        // are required: the game SHARES PixelShader objects between FXPs
        // (observed live: a swap-map PS bound during DFPrepass/kind=0 draws —
        // 2.6M mis-hits in 20s when the gate was removed, silently swapping
        // patched DFLight shaders into G-buffer passes). The kind global IS
        // coherent here: draw telemetry shows every draw flows through the
        // single immediate context, same thread as BeginTechnique.
        auto& phase = g_techniqueState;
        if (phase.kind != TechniqueKind::kDFLight || !phase.sunShaderValidated)
            return s;

        if (!GetStaticBoundPixelShader(ctx, &s.vanillaPS))
            return s;

        // BeginTechnique already authenticated and retained this exact pair.
        // Verify the live binding, then reuse it without another private-data
        // lookup/lifecycle mutex on each participating draw.
        if (s.vanillaPS != phase.dfLightVanillaPS.Get() ||
            !phase.dfLightPatchedPS) {
            // Only log misses that occur during an active DFLight technique —
            // a DFLight miss is a real bug (unregistered PS); misses outside
            // DFLight are expected (other shaders, UI, sky).
            if (phase.kind == TechniqueKind::kDFLight) {
                uint32_t m = ++g_dfLightMissDuringPhase;
                static std::mutex dfUniqueMu;
                static std::unordered_set<ID3D11PixelShader*> dfUnique;
                bool newUnique = false;
                {
                    std::lock_guard<std::mutex> lk(dfUniqueMu);
                    newUnique = dfUnique.insert(s.vanillaPS).second;
                }
                if (newUnique || m <= 5 || (m % 500) == 0) {
                    SPDLOG_INFO("[CloudShadows] DFLight miss #{} ps={} newUnique={}",
                        m, (void*)s.vanillaPS, newUnique);
                }
            }
            return s;
        }
        s.patchedPS = phase.dfLightPatchedPS;

        // HIT — got a DFLight PS that matches one we registered.
        {
            uint32_t h = ++g_dfLightSwapHits;
            if (h <= 5 || (h % 500) == 0) {
                SPDLOG_INFO("[CloudShadows] DFLight swap HIT #{} ps={} kind={}",
                    h, (void*)s.vanillaPS, static_cast<int>(phase.kind));
            }
        }

        // Reconstruct for this exact draw. DFLight can reuse a shader object
        // across techniques/views while changing RTV, viewport, t3/s3, or the
        // contents/ranges of b2 and b12. Pointer identity cannot detect a
        // dynamic-buffer update, so reusing an earlier mask is not a valid
        // optimization. Prepass validates the complete current binding set
        // and secondary/reflection draws therefore fail neutral.
        if (!CloudShadows::Prepass() ||
            !CloudShadows::g_shadowMaskValid.load(std::memory_order_acquire))
            return s;

        ctx->PSGetShaderResources(47, 1, &s.prevT47);
        ID3D11ShaderResourceView* cloudSRV = CloudShadows::g_cloudShadowSRV;
        ctx->PSSetShader(s.patchedPS.Get(), nullptr, 0);
        ctx->PSSetShaderResources(47, 1, &cloudSRV);
        s.swapped = true;
        // Evidence is not published here: binding a replacement does not prove
        // the game draw was submitted. Each detour records it only after the
        // original driver entry returns.
        s.shaderHash = CloudShadows::g_dfLightPatcher.LookupPSHash(s.vanillaPS);
        s.pixelDescriptor = phase.dfLightPixelDescriptor;
        return s;
    }

    static SwapState BeginWaterSwapUnchecked(ID3D11DeviceContext* ctx, SwapState& s)
    {
        // Water reuses the mask this frame's sunlight built, so it costs no
        // extra pass. The mask holds the first opaque surface behind the water:
        // cloud shadows are far larger than that distance. It is withdrawn at
        // Present and whenever sunlight rejects it, so water fails to vanilla.
        if (!CloudShadows::g_waterShadowsEnabled.load(std::memory_order_acquire) ||
            g_internalDrawDepth != 0 || !IsCapturedImmediateContext(ctx) ||
            !CloudShadows::g_shadowMaskValid.load(std::memory_order_acquire) ||
            !CloudShadows::g_cloudShadowSRV)
            return s;
        if (!GetStaticBoundPixelShader(ctx, &s.vanillaPS))
            return s;
        auto& phase = g_techniqueState;
        if (s.vanillaPS != phase.waterVanillaPS.Get()) {
            phase.waterVanillaPS = s.vanillaPS;
            phase.waterPatchedPS.Attach(
                CloudShadows::g_dfLightPatcher.AcquireWater(s.vanillaPS));
        }
        if (!phase.waterPatchedPS || !CloudShadows::ShadowMaskMatchesBoundTarget(ctx))
            return s;
        s.patchedPS = phase.waterPatchedPS;
        ctx->PSGetShaderResources(47, 1, &s.prevT47);
        ID3D11ShaderResourceView* cloudSRV = CloudShadows::g_cloudShadowSRV;
        ctx->PSSetShader(s.patchedPS.Get(), nullptr, 0);
        ctx->PSSetShaderResources(47, 1, &cloudSRV);
        s.swapped = true;
        return s;
    }

    // As BeginSwap: an exception never reaches the driver entry, and a failure
    // before the swap leaves the draw vanilla.
    static SwapState BeginWaterSwap(ID3D11DeviceContext* ctx) noexcept
    {
        SwapState s;
        try {
            return BeginWaterSwapUnchecked(ctx, s);
        } catch (...) {
            LogHookException("Water shader swap");
            return s;
        }
    }

    static void RecordSubmittedWaterSwap(const SwapState& s) noexcept
    {
        if (!s.swapped)
            return;
        static std::atomic<uint64_t> submitted{ 0 };
        const uint64_t n = submitted.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n == 1 || n == 100 || (n % 5000) == 0) {
            SPDLOG_INFO("[CloudShadows] SUBMITTED water swap #{} vanillaPS={} patchedPS={}",
                n, static_cast<void*>(s.vanillaPS), static_cast<void*>(s.patchedPS.Get()));
        }
    }

    static void RecordSubmittedSwap(const SwapState& s) noexcept
    {
        if (!s.swapped)
            return;
        g_lastActualDfLightShaderHash.store(
            s.shaderHash, std::memory_order_relaxed);
        g_lastActualDfLightPixelDescriptor.store(
            s.pixelDescriptor, std::memory_order_relaxed);
        const uint64_t submitted = g_actualDfLightSwapHits.fetch_add(
            1, std::memory_order_release) + 1;
        if (submitted == 1 || submitted == 100 ||
            (submitted % 5000) == 0) {
            SPDLOG_INFO(
                "[CloudShadows] SUBMITTED DFLight swap #{} vanillaPS={} "
                "patchedPS={} hash=0x{:016X} descriptor=0x{:08X}",
                submitted, static_cast<void*>(s.vanillaPS),
                static_cast<void*>(s.patchedPS.Get()), s.shaderHash,
                s.pixelDescriptor);
        }
    }

    static void EndSwap(ID3D11DeviceContext* ctx, SwapState& s)
    {
        if (s.swapped) {
            ctx->PSSetShader(s.vanillaPS, nullptr, 0);
            ctx->PSSetShaderResources(47, 1, &s.prevT47);
        }
        if (s.prevT47) s.prevT47->Release();
        if (s.vanillaPS) s.vanillaPS->Release();
    }

    // Engine technique classification anchors live Sky capture and the exact
    // DFLight draw phase used by the driver-entry detours below.
    // Verified flat ABI: this + VS/HS/DS/PS descriptors.  Fallout 4 VR adds a
    // sixth shader-selection output pointer.  The pointer is not used by our
    // observer, but VR's original function requires it; dropping it leaves the
    // original reading an uninitialised argument in its prologue.  Keep distinct
    // detours so OG/AE and VR both retain their exact native ABI.
    //
    // The only object fields observed here are the
    // BSShader type/name slots at 0x18 and 0x110 (0x188 on NG/AE), read through an opaque
    // pointer so no CommonLib engine type enters this translation unit.
    using BeginTechniqueFlat_t = bool(WINAPI*)(
        void*, uint32_t, uint32_t, uint32_t, uint32_t);
    using BeginTechniqueVR_t = bool(WINAPI*)(
        void*, uint32_t, uint32_t, uint32_t, uint32_t, void*);
    static BeginTechniqueFlat_t s_original_BeginTechniqueFlat = nullptr;
    static BeginTechniqueVR_t s_original_BeginTechniqueVR = nullptr;
    // Reviewed VR ABI: graphics, VS, HS, DS, PS engine wrappers. The wrapper
    // descriptor is at +0 and the native D3D shader is at +8. The engine has
    // already consumed these live arguments when the observer runs.
    using SetShadersVR_t = void(WINAPI*)(void*, void*, void*, void*, void*);
    static SetShadersVR_t s_original_SetShadersVR = nullptr;

    struct ShaderIdentity
    {
        std::int32_t type{ -1 };
        std::array<char, 64> fxpFilename{};
        std::uint8_t fxpFilenameLength{ 0 };

        [[nodiscard]] bool HasFilename() const noexcept
        {
            return fxpFilenameLength != 0;
        }

        [[nodiscard]] std::string_view Filename() const noexcept
        {
            return { fxpFilename.data(), fxpFilenameLength };
        }
    };

    struct ShaderIdentityCacheEntry
    {
        void* shader{};
        std::uintptr_t vtable{};
        ShaderIdentity identity{};
    };

    [[nodiscard]] std::uintptr_t ReadShaderVtable(void* shader) noexcept
    {
        if (!shader)
            return 0;
#if defined(_MSC_VER)
        __try {
            return *reinterpret_cast<const std::uintptr_t*>(shader);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0;
        }
#else
        return *reinterpret_cast<const std::uintptr_t*>(shader);
#endif
    }

    // BSShader::type at +0x18. Hundreds of techniques per frame: this comparison
    // keeps every other shader away from the identity cache below.
    constexpr std::int32_t kWaterShaderType = 10;

    [[nodiscard]] std::int32_t ReadShaderType(void* shader) noexcept
    {
        if (!shader)
            return -1;
#if defined(_MSC_VER)
        __try {
            return *reinterpret_cast<const std::int32_t*>(static_cast<const std::byte*>(shader) + 0x18);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return -1;
        }
#else
        return *reinterpret_cast<const std::int32_t*>(static_cast<const std::byte*>(shader) + 0x18);
#endif
    }

    [[nodiscard]] ShaderIdentity ReadShaderIdentity(void* shader) noexcept
    {
        ShaderIdentity result{};
        if (!shader)
            return result;
        // BeginTechnique repeatedly visits a process-lifetime set of BSShader
        // objects. Cache their immutable class/name identity, including
        // unreadable ones, so no technique repeats memory validation. Matching
        // the vtable as well as the object address prevents a recycled
        // allocation from inheriting a stale identity.
        static thread_local std::unordered_map<void*, ShaderIdentityCacheEntry> cache;
        const auto vtable = ReadShaderVtable(shader);
        if (vtable != 0) {
            if (const auto found = cache.find(shader);
                found != cache.end() && found->second.vtable == vtable)
                return found->second.identity;
        }
        const auto remember = [&](const ShaderIdentity& identity) {
            if (vtable == 0)
                return;
            // The engine owns a few hundred shader objects; a runaway map
            // means objects are being recycled, so start over.
            if (cache.size() >= 4096)
                cache.clear();
            cache.insert_or_assign(shader,
                ShaderIdentityCacheEntry{ shader, vtable, identity });
        };
        auto& runtime = FO4CS::RuntimeAPI::GetSingleton();
        const auto address = reinterpret_cast<std::uintptr_t>(shader);
        // BSShader layout (Combined Ghidra project, BSShader::BSShader):
        //   OG 1.10.163 / VR: shaderType at 0x18, fxpFilename at 0x110.
        //   NG 1.10.984 / AE 1.11.221 / AE 1.11.240: three CRITICAL_SECTIONs
        //   were added after the vtables,
        //   moving fxpFilename to 0x188 (shaderType stays at 0x18). Reading
        //   0x110 there returns the 0xDEADBEEF scatter-table sentinel.
        const auto filenameOffset = FO4CS::LayoutFor(runtime.Target()).shaderFilenameOffset;
        if (filenameOffset == 0 || !runtime.ValidateMemory(
                address, filenameOffset + sizeof(const char*),
                FO4CS::AddressKind::kReadable)) {
            remember(result);
            return result;
        }
        std::memcpy(&result.type,
            reinterpret_cast<const std::byte*>(shader) + 0x18,
            sizeof(result.type));
        const char* filename = nullptr;
        std::memcpy(&filename,
            reinterpret_cast<const std::byte*>(shader) + filenameOffset,
            sizeof(filename));
        const auto filenameAddress = reinterpret_cast<std::uintptr_t>(filename);
        if (!filename || !runtime.ValidateMemory(
                filenameAddress, result.fxpFilename.size(),
                FO4CS::AddressKind::kReadable)) {
            remember(result);
            return result;
        }
        std::memcpy(
            result.fxpFilename.data(), filename,
            result.fxpFilename.size());
        const auto* terminator = static_cast<const char*>(std::memchr(
            result.fxpFilename.data(), '\0', result.fxpFilename.size()));
        if (!terminator || terminator == result.fxpFilename.data()) {
            result.fxpFilename.fill('\0');
            remember(result);
            return result;
        }
        result.fxpFilenameLength = static_cast<std::uint8_t>(
            terminator - result.fxpFilename.data());
        remember(result);
        return result;
    }

    // Identity of the last fully verified renderer binding. While the engine
    // keeps publishing the same objects and every hooked entry still routes
    // through this plugin, maintenance needs no VirtualQuery, private-data or
    // Detours work. Guarded by g_lifecycleMutex.
    struct RendererBindingSnapshot
    {
        ID3D11Device* device{};
        ID3D11DeviceContext* context{};
        IDXGISwapChain* swapChain{};
        std::uintptr_t createVertexShader{};
        std::uintptr_t createPixelShader{};
        std::uintptr_t presentEntry{};
        std::array<std::uintptr_t, 4> drawEntries{};

        bool operator==(const RendererBindingSnapshot&) const = default;
    };
    RendererBindingSnapshot g_verifiedRendererBindings{};
    bool g_rendererBindingsVerified = false;
    bool g_invalidRendererSpanLogged = false;
    std::atomic<ULONGLONG> g_nextRendererMaintenance{ 0 };

    // Only for objects this plugin already holds references to, so their COM
    // method tables are known-valid memory. Slots are read atomically because
    // drivers may republish entries concurrently.
    [[nodiscard]] RendererBindingSnapshot ReadOwnedBindingSnapshot(
        ID3D11Device* device,
        ID3D11DeviceContext* context,
        IDXGISwapChain* swapChain) noexcept
    {
        RendererBindingSnapshot snapshot{ device, context, swapChain };
        auto* deviceVTable = *reinterpret_cast<std::uintptr_t**>(device);
        auto* contextVTable = *reinterpret_cast<std::uintptr_t**>(context);
        const auto slot = [](std::uintptr_t* table, std::size_t index) noexcept {
            return std::atomic_ref<std::uintptr_t>(table[index]).load(
                std::memory_order_acquire);
        };
        snapshot.createVertexShader = slot(deviceVTable, 12);
        snapshot.createPixelShader = slot(deviceVTable, 15);
        if (swapChain && swapChain == g_ownedRendererSwapChain.Get()) {
            auto* swapVTable = *reinterpret_cast<std::uintptr_t**>(swapChain);
            snapshot.presentEntry = slot(swapVTable, 8);
        }
        snapshot.drawEntries = {
            slot(contextVTable, 12), slot(contextVTable, 13),
            slot(contextVTable, 20), slot(contextVTable, 21)
        };
        return snapshot;
    }

    [[nodiscard]] bool RendererMaintenanceDue() noexcept
    {
        return GetTickCount64() >=
            g_nextRendererMaintenance.load(std::memory_order_relaxed);
    }

    void MaintainRendererBindingsLocked()
    {
        FO4CS::RendererLifetime::Scope rendererLifetime;
        auto* rd = CloudShadows::GetRendererData();
        if (!rd || !rd->device || !rd->context)
            return;

        auto* device = reinterpret_cast<ID3D11Device*>(rd->device);
        auto* context = reinterpret_cast<ID3D11DeviceContext*>(rd->context);
        auto* swapChain = reinterpret_cast<IDXGISwapChain*>(
            rd->renderWindow[0].swapChain);
        if (g_rendererBindingsVerified &&
            CloudShadows::g_initialized.load(std::memory_order_acquire) &&
            device == g_ownedRendererDevice.Get() &&
            context == g_ownedRendererContext.Get() &&
            swapChain == g_publishedRendererSwapChain.load(std::memory_order_acquire) &&
            ReadOwnedBindingSnapshot(device, context, swapChain) ==
                g_verifiedRendererBindings) {
            return;
        }
        g_rendererBindingsVerified = false;

        std::uintptr_t* deviceVTable = nullptr;
        std::uintptr_t* contextVTable = nullptr;
        if (!ReadValidatedComVTable(device, 15, &deviceVTable) ||
            !ReadValidatedComVTable(context, 21, &contextVTable)) {
            SetHookAvailable(
                FO4CloudShadowsMenuBridge::kCreateVertexShaderHookUnavailable,
                false);
            SetHookAvailable(
                FO4CloudShadowsMenuBridge::kCreatePixelShaderHookUnavailable,
                false);
            SetHookAvailable(
                FO4CloudShadowsMenuBridge::kDrawHookUnavailable, false);
            if (!g_invalidRendererSpanLogged) {
                g_invalidRendererSpanLogged = true;
                SPDLOG_ERROR(
                    "[CloudShadows] RendererData published an invalid D3D11 "
                    "device/context COM span; bindings rejected until it changes");
            }
            return;
        }
        if (g_invalidRendererSpanLogged) {
            g_invalidRendererSpanLogged = false;
            SPDLOG_INFO("[CloudShadows] RendererData device/context span is valid again");
        }
        const bool deviceChanged = g_d3dDevice && g_d3dDevice != device;
        if (deviceChanged) {
            SPDLOG_WARN("[CloudShadows] Renderer device changed (old={} new={}); rebuilding device-owned state",
                (void*)g_d3dDevice, (void*)device);
            Overlay::Shutdown();
            CloudShadows::ReleaseDeviceResources();
            g_createVSHookInstalled.store(false, std::memory_order_release);
            g_createPSHookInstalled.store(false, std::memory_order_release);
            g_techniqueState = {};
        }

        const bool contextChanged = g_d3dContext != context;
        {
            std::lock_guard bindingLock(g_rendererBindingMutex);
            if (deviceChanged) {
                if (g_ownedRendererSwapChain)
                    FO4CS::RendererLifetime::Retire(
                        g_ownedRendererSwapChain);
                g_ownedRendererSwapChain.Reset();
                g_swapChain = nullptr;
                g_publishedRendererSwapChain.store(
                    nullptr, std::memory_order_release);
            }
            if (g_ownedRendererDevice.Get() != device) {
                if (g_ownedRendererDevice)
                    FO4CS::RendererLifetime::Retire(g_ownedRendererDevice);
                g_ownedRendererDevice = device;
            }
            if (g_ownedRendererContext.Get() != context) {
                if (g_ownedRendererContext)
                    FO4CS::RendererLifetime::Retire(
                        g_ownedRendererContext);
                g_ownedRendererContext = context;
            }
            g_d3dDevice = g_ownedRendererDevice.Get();
            g_d3dContext = g_ownedRendererContext.Get();
            g_publishedRendererDevice.store(
                g_d3dDevice, std::memory_order_release);
            g_publishedRendererContext.store(
                g_d3dContext, std::memory_order_release);
        }
        if (contextChanged) {
            CloudShadows::InvalidateShadowMaskState();
            SPDLOG_INFO("[CloudShadows] Main immediate context captured/updated: {}", (void*)context);
            if (context && !FO4CS::GraphicsProxyCompat::IsNativeD3D11Object(context)) {
                HMODULE owner = nullptr;
                const auto* vtable = *reinterpret_cast<const std::uintptr_t* const*>(context);
                GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                    reinterpret_cast<LPCWSTR>(vtable[0]), &owner);
                SPDLOG_INFO("[Compatibility] Immediate context {} is a graphics wrapper ({}); "
                    "D3D11.1 constant-buffer range calls are not used on it",
                    (void*)context, ModulePathUtf8(owner));
            }
        }

        const bool presentReady = swapChain && InstallPresentHook(
            swapChain, "RendererData maintenance", true);

        NoteGameFacingD3D11Device(device, true, "RendererData");
        const bool createVertexShaderReady = InstallCreateVertexShaderHook(device);
        const bool createPixelShaderReady = InstallCreatePixelShaderHook(device);
        g_createVSHookInstalled.store(createVertexShaderReady, std::memory_order_release);
        g_createPSHookInstalled.store(createPixelShaderReady, std::memory_order_release);

        if (!CloudShadows::g_initialized.load(std::memory_order_acquire))
            CloudShadows::Initialize();
        const bool drawsReady = CloudShadows::VerifyDrawHookIntegrity();

        if (presentReady && createVertexShaderReady && createPixelShaderReady &&
            drawsReady && CloudShadows::g_initialized.load(std::memory_order_acquire)) {
            g_verifiedRendererBindings =
                ReadOwnedBindingSnapshot(device, context, swapChain);
            g_rendererBindingsVerified = true;
        }
    }

    // BeginTechnique drives renderer ownership, hook repair and initialization
    // at about 1 Hz, and only on the thread that owns the immediate context.
    void MaintainRendererBindings() noexcept
    {
        if (!OwnsImmediateContext())
            return;
        std::unique_lock lifecycle(g_lifecycleMutex, std::try_to_lock);
        if (!lifecycle.owns_lock())
            return;
        g_nextRendererMaintenance.store(
            GetTickCount64() + 1000, std::memory_order_relaxed);
        try {
            MaintainRendererBindingsLocked();
        } catch (...) {
            g_rendererBindingsVerified = false;
            LogHookException("Renderer maintenance");
        }
    }

    void ObserveBeginTechniqueResult(
        void* shader, uint32_t vertexDescriptor, uint32_t hullDescriptor,
        uint32_t domainDescriptor, uint32_t pixelDescriptor,
        bool result)
    {
        FO4CS::CpuProfile::Scope cpuTiming(FO4CS::CpuProfile::Stage::Technique);
        FO4CS::RendererLifetime::Scope rendererLifetime(CloudShadows::g_shadowsEnabled.load(std::memory_order_acquire));
        (void)hullDescriptor;
        (void)domainDescriptor;

        // Opt-in FPS tests need a world-render heartbeat in both ON and OFF.
        // Observe one native sunlight technique per frame without touching D3D
        // state or enabling cloud capture in the OFF sample.
        if (result && FO4CS::ManualFpsLog::NeedsWorldObservation() &&
            IsDirectionalSunDescriptor(pixelDescriptor) && OwnsImmediateContext() &&
            !FO4CS::WaterReflectionGuard::IsReflectionUpdateActive() &&
            ReadShaderIdentity(shader).Filename() == "DFLight")
            FO4CS::ManualFpsLog::ObserveWorldPass();

        // F10 OFF is a true master bypass. Avoid shader-identity VirtualQuery,
        // D3D state inspection, hook maintenance and phase tracking until the
        // Present-boundary key poll enables Cloud Shadows again.
        if (!CloudShadows::g_shadowsEnabled.load(std::memory_order_acquire)) {
            g_techniqueState = {};
            g_worldRenderPhaseActive = false;
            return;
        }

        static std::atomic<uint32_t> btTotal = 0;
        const uint32_t total = ++btTotal;
        auto& phase = g_techniqueState;
        phase = {};

        // Bootstrap immediately, then re-verify renderer ownership about once
        // per second. GetRendererData validates relocated memory, so doing it
        // for every one of Fallout's hundreds of techniques per frame caused
        // thousands of VirtualQuery calls per second while the feature was ON.
        if (total <= 10 || !g_d3dContext || RendererMaintenanceDue())
            MaintainRendererBindings();

        const bool vrTarget =
            FO4CS::RuntimeAPI::GetSingleton().Target() ==
            FO4CS::F4SECompat::RuntimeTarget::kVR;
        if (!result) {
            // Failed selections used to disappear from the VR diagnosis. Keep
            // a bounded record without accepting any failed native binding.
            if (vrTarget && ReadShaderIdentity(shader).Filename() == "Sky") {
                static std::array<std::atomic_uint32_t, 9> failedSky{};
                const auto technique = vertexDescriptor & 0xFFu;
                if (technique < failedSky.size()) {
                    const auto count = failedSky[technique].fetch_add(
                        1, std::memory_order_relaxed) + 1;
                    if (count <= 2) {
                        SPDLOG_INFO("[CloudShadows] VR Sky native selection failed: "
                            "technique={} vDesc=0x{:08X} pDesc=0x{:08X} thread={}",
                            technique, vertexDescriptor, pixelDescriptor,
                            GetCurrentThreadId());
                    }
                }
            }
            return;
        }
        const bool coarseDirectionalSun =
            IsDirectionalSunDescriptor(pixelDescriptor);
        const bool committedCloudField =
            CloudShadows::g_worldCloudActiveLayers.load(
                std::memory_order_acquire) != 0 &&
            CloudShadows::g_worldCloudCommittedEpoch.load(
                std::memory_order_acquire) != 0;
        const uint32_t possibleSkyTechnique = vertexDescriptor & 0xFFu;
        const bool possibleSkyDescriptor =
            possibleSkyTechnique >= CloudShadows::kSkyTechniqueTexture &&
            possibleSkyTechnique <= CloudShadows::kSkyTechniqueCloudsFade;

        // Both reviewed runtimes share the coarse direct-sun descriptor bits,
        // but that gate cannot identify VR's DFPrepass/DFComposite world-phase
        // boundaries. Classify exact VR FXP names broadly; shader identities
        // are cached so this does not reintroduce VirtualQuery per technique.
        // VR binds cached shaders through its own path and is not patched for water.
        const bool possibleWater = !vrTarget && ReadShaderType(shader) == kWaterShaderType;
        if (!vrTarget && !coarseDirectionalSun &&
            !possibleSkyDescriptor && !possibleWater) {
            return;
        }

        const auto shaderIdentity = ReadShaderIdentity(shader);
        if (total == 1 || total == 100 || (total % 10000) == 0) {
            const char* fxp = shaderIdentity.HasFilename() ?
                shaderIdentity.fxpFilename.data() : "<invalid>";
            SPDLOG_INFO("[CloudShadows] BeginTechnique #{} fxp={} type={}",
                total, fxp, shaderIdentity.type);
        }

        if (!shaderIdentity.HasFilename())
            return;

        const std::string_view fxp = shaderIdentity.Filename();
        const bool isDFPrepass = fxp == "DFPrepass";
        const bool isDFLight = fxp == "DFLight" ||
            (vrTarget && fxp == "DFLightVR");
        const bool isDFComposite = fxp == "DFComposite";
        // Fallout replaces the camera during a water-reflection update; its
        // lighting and Sky passes must never be classified as the main view.
        const bool privateCapture =
            FO4CS::WaterReflectionGuard::IsReflectionUpdateActive();
        // D3D11 contexts are not thread-safe: inspect the immediate context
        // only from the thread that is currently rendering with it.
        const bool ownsImmediateContext =
            IsCapturedImmediateContext(g_d3dContext) && OwnsImmediateContext();

        // All three deferred passes share the generic Lighting shader type.
        // Exact FXP identity is the reviewed world-phase contract used by the
        // working VR renderer: DFPrepass opens the phase, DFComposite closes
        // it, and Present provides a fail-safe frame boundary.
        if (vrTarget && !privateCapture) {
            if (isDFPrepass)
                g_worldRenderPhaseActive = true;
            else if (isDFComposite)
                g_worldRenderPhaseActive = false;
        }
        if (vrTarget &&
            !isDFPrepass && !isDFLight && !isDFComposite && fxp != "Sky") {
            return;
        }

        if (isDFPrepass) {
            phase.kind = TechniqueKind::kDFPrepass;
        } else if (isDFLight) {
            phase.kind = TechniqueKind::kDFLight;
			phase.dfLightPixelDescriptor = pixelDescriptor;

            ID3D11PixelShader* boundPS = nullptr;
            // Flat retains its descriptor gate. VR admits the exact DFLight
            // phase here; AcquireDescriptor then requires an attested full-DXBC
            // sunlight signature before returning any replacement shader.
            const bool possibleDirectionalSun =
                IsDirectionalSunDescriptor(pixelDescriptor);
            const bool mainWorldPhase =
                !vrTarget || g_worldRenderPhaseActive;
            // Geometry bootstrap observes its origin at the authenticated
            // main-Sky draw. BeginTechnique is too early: reflection hosts
            // can advertise a directional technique while posAdjust is zero,
            // repeatedly invalidating the field before any main draw occurs.
            const bool onMainImmediateContext =
                possibleDirectionalSun && mainWorldPhase &&
                committedCloudField && !privateCapture &&
                ownsImmediateContext;
            if (onMainImmediateContext)
                GetStaticBoundPixelShader(g_d3dContext, &boundPS);
            ComPtr<ID3D11PixelShader> patched;
            if (onMainImmediateContext && boundPS) {
                patched.Attach(
                    CloudShadows::g_dfLightPatcher.AcquireDescriptor(
                        pixelDescriptor, boundPS));
            }
            phase.sunShaderValidated = patched != nullptr;
            if (phase.sunShaderValidated) {
                phase.dfLightVanillaPS.Attach(boundPS);
                boundPS = nullptr;
                phase.dfLightPatchedPS = std::move(patched);
            }

            static std::atomic<uint32_t> dfLight{ 0 };
            const uint32_t n = ++dfLight;
            if (n <= 10 || (n % 500) == 0) {
                SPDLOG_INFO("[CloudShadows] BeginTechnique DFLight #{} pxlDesc=0x{:08X} boundPS={} strictSun={}",
                    n, pixelDescriptor,
                    static_cast<void*>(phase.sunShaderValidated
                        ? phase.dfLightVanillaPS.Get()
                        : boundPS),
                    phase.sunShaderValidated);
            }

            if (boundPS)
                boundPS->Release();
        } else if (isDFComposite) {
            phase.kind = TechniqueKind::kDFComposite;
        } else if (possibleWater && fxp == "Water") {
            if (!privateCapture && ownsImmediateContext)
                phase.kind = TechniqueKind::kWater;
        } else if (fxp == "Sky") {
            // DFComposite can be absent on menu/weather paths. The first Sky
            // draw then opens exactly one capture epoch; later cloud layers
            // accumulate into that same pending world-tile set. Main-view
            // ownership is decided at Draw time because FO4 has not reliably
            // installed the final Sky render target at BeginTechnique time.
            // The native reflection pass records each cloud layer's dome-to-UV
            // mapping. The ordinary player Sky pass is also authenticated so
            // that the resolver can apply that same layer's live TexCoordOff
            // every frame without replaying its geometry.
            const bool mainSkyViewAtBegin = false;
            // Fallout 4 encodes BSSky's technique selector in the vertex
            // descriptor. The pixel descriptor is not the authoritative Sky
            // technique ID (unlike DFLight's pixel-shader classification).
            const uint32_t skyTechnique = vertexDescriptor & 0xFFu;
            // Exact Fallout 4 1.10.163 Sky map: 4 is the generic Texture
            // permutation; the cloud field is 5 Clouds, 6 CloudsLerp, and
            // 7 CloudsFade. Texture must never advertise or capture a layer.
            const bool cloudTechnique =
                CloudShadows::IsCloudTechnique(skyTechnique);
            phase.kind = TechniqueKind::kSky;
            phase.skyTechnique = skyTechnique;
            ID3D11VertexShader* boundVertexShader = nullptr;
            ID3D11PixelShader* boundPixelShader = nullptr;
            const bool staticShaders =
                cloudTechnique && !privateCapture &&
                ownsImmediateContext &&
                GetStaticBoundSkyShaders(
                    g_d3dContext, &boundVertexShader, &boundPixelShader);
            uint64_t observedVertexHash = 0;
            uint64_t observedPixelHash = 0;
            if (staticShaders) {
                phase.skyShadersAuthenticated = AuthenticateSkyShaders(
                    skyTechnique, boundVertexShader, boundPixelShader,
                    &observedVertexHash, &observedPixelHash);
                phase.skyVertexShader.Attach(boundVertexShader);
                phase.skyPixelShader.Attach(boundPixelShader);
            }
            if (cloudTechnique) {
                CloudShadows::g_lastSkyTechnique.store(
                    skyTechnique, std::memory_order_relaxed);
            }
            const uint32_t skyBegin =
                CloudShadows::g_skyDrawsSeen.fetch_add(
                    1, std::memory_order_relaxed) + 1;
            // Loading-screen sky can consume all of the initial samples.
            // Record each real cloud technique independently as it first
            // appears, so periodic background draws cannot hide its state.
            static std::array<std::atomic_uint32_t, 9> skyTechniques{};
            const auto techniqueCount = skyTechnique < skyTechniques.size()
                ? skyTechniques[skyTechnique].fetch_add(1, std::memory_order_relaxed) + 1
                : 0;
            if (skyBegin <= 24 || (skyBegin % 2000) == 0 ||
                (techniqueCount != 0 && techniqueCount <= 2)) {
                SPDLOG_INFO(
                    "[CloudShadows] Sky BeginTechnique #{} technique={} "
                    "vDesc=0x{:08X} pDesc=0x{:08X} mainViewAtBegin={} "
                    "staticShaders={} authenticated={} vsHash=0x{:016X} "
                    "psHash=0x{:016X} tracked={} cloudTechnique={} thread={}",
                    skyBegin, skyTechnique, vertexDescriptor, pixelDescriptor,
                    mainSkyViewAtBegin, staticShaders,
                    phase.skyShadersAuthenticated, observedVertexHash,
                    observedPixelHash,
                    phase.kind == TechniqueKind::kSky,
                    cloudTechnique, GetCurrentThreadId());
            }
        }

    }

    // The observer allocates (logging, shader identity, patcher lookups).
    // An exception must never unwind into the engine's BeginTechnique.
    void ObserveBeginTechniqueSafely(
        void* shader, uint32_t vertexDescriptor, uint32_t hullDescriptor,
        uint32_t domainDescriptor, uint32_t pixelDescriptor,
        bool result) noexcept
    {
        try {
            ObserveBeginTechniqueResult(
                shader, vertexDescriptor, hullDescriptor, domainDescriptor,
                pixelDescriptor, result);
        } catch (...) {
            g_techniqueState = {};
            LogHookException("BeginTechnique observer");
        }
    }

    bool WINAPI Detour_BeginTechniqueFlat(
        void* shader, uint32_t vertexDescriptor, uint32_t hullDescriptor,
        uint32_t domainDescriptor, uint32_t pixelDescriptor)
    {
        const bool result = s_original_BeginTechniqueFlat(
            shader, vertexDescriptor, hullDescriptor,
            domainDescriptor, pixelDescriptor);
        ObserveBeginTechniqueSafely(
            shader, vertexDescriptor, hullDescriptor, domainDescriptor,
            pixelDescriptor, result);
        return result;
    }

    bool WINAPI Detour_BeginTechniqueVR(
        void* shader, uint32_t vertexDescriptor, uint32_t hullDescriptor,
        uint32_t domainDescriptor, uint32_t pixelDescriptor,
        void* outputStruct)
    {
        ++g_nativeBeginTechniqueDepth;
        const bool result = s_original_BeginTechniqueVR(
            shader, vertexDescriptor, hullDescriptor,
            domainDescriptor, pixelDescriptor, outputStruct);
        --g_nativeBeginTechniqueDepth;
        ObserveBeginTechniqueSafely(
            shader, vertexDescriptor, hullDescriptor, domainDescriptor,
            pixelDescriptor, result);
        return result;
    }

    // Fallout4VR 1.2.72 has exactly three BSGraphics::SetShaders callers
    // (Combined Ghidra project): BSShader::BeginTechnique at RVA 0x2814BE0 and
    // the two cached-batch submitters at 0x28AA8D0/0x28AAF00. When a host
    // forwards BeginTechnique instead of this plugin's detour, the depth
    // counter above never rises, so the call site identifies a cached batch.
    [[nodiscard]] bool IsCachedBatchSetShadersCaller(const void* returnAddress) noexcept
    {
        const auto moduleBase = reinterpret_cast<std::uintptr_t>(
            GetModuleHandleW(nullptr));
        const auto address = reinterpret_cast<std::uintptr_t>(returnAddress);
        if (!moduleBase || address < moduleBase)
            return true;
        const auto rva = address - moduleBase;
        constexpr std::uintptr_t kCachedBatchFirst = 0x28AA8D0;
        constexpr std::uintptr_t kCachedBatchWindow = 0x2000;
        return rva >= kCachedBatchFirst &&
            rva < kCachedBatchFirst + kCachedBatchWindow;
    }

    void ObserveSetShadersVR(void* vertex, void* hull, void* domain, void* pixel);

    void WINAPI Detour_SetShadersVR(
        void* graphics, void* vertex, void* hull, void* domain, void* pixel)
    {
        s_original_SetShadersVR(graphics, vertex, hull, domain, pixel);
        // BeginTechnique's post-observer already handles ordinary bindings.
        // Cached batches bypass it entirely, so their actual bindings must
        // replace (including clear) the previous draw classification here.
        if (g_nativeBeginTechniqueDepth != 0 || g_internalDrawDepth != 0)
            return;
        if (!g_beginTechniqueHookInstalled.load(std::memory_order_acquire) &&
            !IsCachedBatchSetShadersCaller(_ReturnAddress()))
            return;
        try {
            ObserveSetShadersVR(vertex, hull, domain, pixel);
        } catch (...) {
            g_techniqueState = {};
            LogHookException("VR SetShaders observer");
        }
    }

    void ObserveSetShadersVR(void* vertex, void* hull, void* domain, void* pixel)
    {
        const bool enabled = CloudShadows::g_shadowsEnabled.load(
            std::memory_order_acquire);
        auto& phase = g_techniqueState;
        phase = {};
        if (!enabled) {
            g_worldRenderPhaseActive = false;
            return;
        }
        if (!vertex || !pixel || !IsCapturedImmediateContext(g_d3dContext) ||
            !OwnsImmediateContext() ||
            FO4CS::WaterReflectionGuard::IsReflectionUpdateActive())
            return;

        const auto pixelDescriptor =
            FO4CS::EngineAPI::detail::ReadField<uint32_t>(pixel);
        // Cached CloudsFade can reuse the Clouds VS wrapper. Its PS descriptor
        // and exact VS/PS bytecode pair identify the actual cloud formula.
        const auto skyTechnique = pixelDescriptor;
        const bool cloudCandidate = CloudShadows::IsCloudTechnique(skyTechnique);
        // Most cached batches are neither: leave before the lifetime lock and
        // any D3D or private-data call.
        if (!cloudCandidate &&
            (!IsDirectionalSunDescriptor(pixelDescriptor) ||
             CloudShadows::g_worldCloudActiveLayers.load(std::memory_order_acquire) == 0 ||
             CloudShadows::g_worldCloudCommittedEpoch.load(std::memory_order_acquire) == 0))
            return;
        FO4CS::RendererLifetime::Scope rendererLifetime;
        if (cloudCandidate) {
            ComPtr<ID3D11VertexShader> boundVS;
            ComPtr<ID3D11PixelShader> boundPS;
            const auto expected = ExpectedStockSkyShaderHashes(
                FO4CS::F4SECompat::RuntimeTarget::kVR, skyTechnique);
            // Descriptor numbers alone also occur in unrelated FXPs. A known
            // cloud VS establishes the candidate; a replaced/unknown cloud PS
            // must then reject the frame rather than publish partial coverage.
            const auto nativeVS = FO4CS::EngineAPI::detail::ReadField<
                ID3D11VertexShader*>(vertex, 8);
            if (SIE::DFLightPatcher::LookupShaderHash(nativeVS) != expected.vertex) {
                return;
            }
            phase.kind = TechniqueKind::kSky;
            phase.skyTechnique = skyTechnique;
            phase.skyShadersAuthenticated = !hull && !domain &&
                GetStaticBoundSkyShaders(g_d3dContext,
                    boundVS.GetAddressOf(), boundPS.GetAddressOf()) &&
                AuthenticateSkyShaders(
                    skyTechnique, boundVS.Get(), boundPS.Get());
            phase.skyVertexShader = std::move(boundVS);
            phase.skyPixelShader = std::move(boundPS);
            CloudShadows::g_lastSkyTechnique.store(
                skyTechnique, std::memory_order_relaxed);
            const auto count = CloudShadows::g_skyDrawsSeen.fetch_add(
                1, std::memory_order_relaxed) + 1;
            static std::array<std::atomic_uint32_t, 3> firstCloudBindings{};
            if (firstCloudBindings[skyTechnique - 5].fetch_add(
                    1, std::memory_order_relaxed) < 2) {
                SPDLOG_INFO("[CloudShadows] VR cached Sky binding #{} "
                    "technique={} authenticated={}", count, skyTechnique,
                    phase.skyShadersAuthenticated);
            }
            return;
        }
        // DFPrepass setup can run on a different thread from cached sunlight
        // submission. Its TLS phase is therefore not an authority here. The
        // exact bound sun shader identifies the candidate; Prepass at Draw
        // still requires the actual main sunlight targets, full stereo viewport,
        // main depth and native sun/camera buffers before changing lighting.
        // The engine just bound the wrapper's native shader (+8); use it
        // instead of querying the context. BeginSwap still verifies the live
        // binding before the draw.
        ComPtr<ID3D11PixelShader> boundPS =
            FO4CS::EngineAPI::detail::ReadField<ID3D11PixelShader*>(pixel, 8);
        if (!boundPS)
            return;
        ComPtr<ID3D11PixelShader> patched;
        patched.Attach(CloudShadows::g_dfLightPatcher.AcquireDescriptor(
            pixelDescriptor, boundPS.Get()));
        if (!patched)
            return;
        phase.kind = TechniqueKind::kDFLight;
        phase.dfLightPixelDescriptor = pixelDescriptor;
        phase.sunShaderValidated = true;
        phase.dfLightVanillaPS = std::move(boundPS);
        phase.dfLightPatchedPS = std::move(patched);
        static std::atomic_uint32_t firstSunBindings{};
        if (firstSunBindings.fetch_add(1, std::memory_order_relaxed) < 2) {
            SPDLOG_INFO("[CloudShadows] VR cached sunlight binding "
                "pxlDesc=0x{:08X} strictSun=true setupWorldPhase={}",
                pixelDescriptor, g_worldRenderPhaseActive);
        }
    }


	std::uint32_t BridgeSetHostActive(
		std::uint32_t hostCapabilities) noexcept
	{
		using namespace FO4CloudShadowsMenuBridge;
		std::scoped_lock lock(g_beginTechniqueHookMutex);

		const std::uint32_t existing =
			g_acceptedHostCapabilities.load(std::memory_order_acquire);
		std::uint32_t accepted = existing;
		if ((hostCapabilities & kHostForwardsBeginTechnique) != 0u &&
			!g_beginTechniqueHookInstalled.load(std::memory_order_acquire)) {
			accepted |= kHostForwardsBeginTechnique;
		}
		if ((hostCapabilities & kHostOwnsMenu) != 0u)
			accepted |= kHostOwnsMenu;

		// Both capabilities are one-way process-lifetime claims. In particular,
		// never detach a live engine detour underneath another plugin's chain.
		if ((accepted & kHostOwnsMenu) != 0u)
			Overlay::SetExternalHostActive(true);
		g_acceptedHostCapabilities.store(accepted, std::memory_order_release);
		const std::uint32_t newlyAccepted = accepted & ~existing;
		if (newlyAccepted != 0u) {
			SPDLOG_INFO(
				"[CloudShadows][MenuBridge] accepted host capabilities 0x{:X} "
				"(cumulative=0x{:X})",
				newlyAccepted, accepted);
		}
		if ((hostCapabilities & kHostForwardsBeginTechnique) != 0u &&
			(accepted & kHostForwardsBeginTechnique) == 0u) {
			SPDLOG_WARN(
				"[CloudShadows][MenuBridge] host BeginTechnique forwarding arrived "
				"after the standalone detour; keeping the standalone observer");
		}
		return accepted;
	}

	bool BridgeGetSettings(
		FO4CloudShadowsMenuBridge::SettingsV1* output,
		std::uint32_t outputSize) noexcept
	{
		using FO4CloudShadowsMenuBridge::SettingsV1;
		if (!output || outputSize < sizeof(SettingsV1) ||
			!FO4CS::RuntimeAPI::GetSingleton().ValidateMemory(
				reinterpret_cast<std::uintptr_t>(output), sizeof(SettingsV1),
				FO4CS::AddressKind::kWritable)) {
			return false;
		}

		if (IsRenderThread())
			RefreshBridgeSettingsSnapshotOnRenderThread();
		std::lock_guard lock(g_bridgeSettings.mutex);
		if (!g_bridgeSettings.snapshotInitialized) {
			g_bridgeSettings.snapshot = MakeBridgeSettingsSnapshot(
				CloudShadows::Settings{}, true);
			g_bridgeSettings.snapshotInitialized = true;
		}
		std::memcpy(output, &g_bridgeSettings.snapshot, sizeof(SettingsV1));
		return true;
	}

	bool BridgeApplySettings(
		const FO4CloudShadowsMenuBridge::SettingsV1* input,
		std::uint32_t inputSize) noexcept
	{
		using FO4CloudShadowsMenuBridge::SettingsV1;
		if (!input || inputSize < sizeof(SettingsV1) ||
			!FO4CS::RuntimeAPI::GetSingleton().ValidateMemory(
				reinterpret_cast<std::uintptr_t>(input), sizeof(SettingsV1),
				FO4CS::AddressKind::kReadable)) {
			return false;
		}
		SettingsV1 request{};
		std::memcpy(&request, input, sizeof(request));
		if (request.structSize < sizeof(SettingsV1) ||
			request.abiVersion != FO4CloudShadowsMenuBridge::kAbiVersion)
			return false;

		CloudShadows::Settings next{
			.Opacity = request.opacity,
			.LayerHeightStep = request.layerHeightStep,
			.LayerScaleMultiplier = request.layerScaleMultiplier,
			.VerticalOpticalDepth = request.verticalOpticalDepth,
			.SunAngularRadius = request.sunAngularRadius,
			.MaxOpticalSlant = request.maxOpticalSlant,
			.BaseMipBias = request.baseMipBias,
			.SunFadeStart = request.sunFadeStart,
			.SunFadeEnd = request.sunFadeEnd,
			.CloudHeight = request.cloudHeight,
			.WorldTileSize = request.worldTileSize,
			.DebugMode = request.debugMode,
			.MaxLayers = request.maxLayers,
		};
		CloudShadows::ValidateSettings(next);
		const bool enabled = request.enabled != 0u;
		if (IsRenderThread()) {
			DiscardQueuedBridgeSettings();
			const bool wasEnabled = CloudShadows::g_shadowsEnabled.load(
				std::memory_order_acquire);
			CloudShadows::g_settings = next;
			CloudShadows::g_shadowsEnabled.store(
				enabled, std::memory_order_release);
			if (wasEnabled != enabled)
				CloudShadows::InvalidateWorldCloudCaptureForToggle();
			RefreshBridgeSettingsSnapshotOnRenderThread();
		} else {
			std::lock_guard lock(g_bridgeSettings.mutex);
			g_bridgeSettings.pending = next;
			g_bridgeSettings.pendingEnabled = enabled;
			g_bridgeSettings.hasPending = true;
			g_bridgeSettings.snapshot = MakeBridgeSettingsSnapshot(next, enabled);
			g_bridgeSettings.snapshotInitialized = true;
		}
		return true;
	}

	void BridgeRestoreDefaults() noexcept
	{
		const CloudShadows::Settings defaults{};
		if (IsRenderThread()) {
			DiscardQueuedBridgeSettings();
			FO4CS::GodraysIntegration::SetCloudOcclusionEnabled(false);
			const bool wasEnabled = CloudShadows::g_shadowsEnabled.load(
				std::memory_order_acquire);
			CloudShadows::g_settings = defaults;
			CloudShadows::g_shadowsEnabled.store(true, std::memory_order_release);
			if (!wasEnabled)
				CloudShadows::InvalidateWorldCloudCaptureForToggle();
			RefreshBridgeSettingsSnapshotOnRenderThread();
		} else {
			std::lock_guard lock(g_bridgeSettings.mutex);
			g_bridgeSettings.pending = defaults;
			g_bridgeSettings.pendingEnabled = true;
			g_bridgeSettings.pendingResetGodrayOcclusion = true;
			g_bridgeSettings.hasPending = true;
			g_bridgeSettings.snapshot = MakeBridgeSettingsSnapshot(defaults, true);
			g_bridgeSettings.snapshotInitialized = true;
		}
		CloudShadows::g_singleCloudIsolationEnabled.store(
			false, std::memory_order_release);
		CloudShadows::g_singleCloudRadiusDegrees.store(
			12.0f, std::memory_order_relaxed);
	}

	bool BridgeLoadSettings() noexcept
	{
		if (!IsRenderThread()) {
			// Queued: the render thread reloads at its next Present.
			std::lock_guard lock(g_bridgeSettings.mutex);
			g_bridgeSettings.pendingLoad = true;
			return true;
		}
		const bool loaded = CloudShadows::LoadSettings();
		RefreshBridgeSettingsSnapshotOnRenderThread();
		return loaded;
	}

	void BridgeSaveSettings() noexcept
	{
		if (!IsRenderThread()) {
			std::lock_guard lock(g_bridgeSettings.mutex);
			g_bridgeSettings.pendingSave = true;
			return;
		}
		CloudShadows::SaveSettings();
	}

	bool BridgeGetDiagnostics(
		FO4CloudShadowsMenuBridge::DiagnosticsV1* output,
		std::uint32_t outputSize) noexcept
	{
		using FO4CloudShadowsMenuBridge::DiagnosticsV1;
		if (!output || outputSize < sizeof(DiagnosticsV1) ||
			!FO4CS::RuntimeAPI::GetSingleton().ValidateMemory(
				reinterpret_cast<std::uintptr_t>(output), sizeof(DiagnosticsV1),
				FO4CS::AddressKind::kWritable)) {
			return false;
		}

		*output = DiagnosticsV1{
			.structSize = sizeof(DiagnosticsV1),
			.abiVersion = FO4CloudShadowsMenuBridge::kAbiVersion,
			.worldCloudReady = CloudShadows::g_worldCloudReady.load(std::memory_order_acquire) ? 1u : 0u,
			.shadowMaskValid = CloudShadows::g_lastCompletedShadowMaskValid.load(std::memory_order_acquire) ? 1u : 0u,
			.activeLayers = CloudShadows::g_worldCloudActiveLayers.load(std::memory_order_acquire),
			.skyDrawsSeen = CloudShadows::g_skyDrawsSeen.load(std::memory_order_relaxed),
			.cloudDrawCount = CloudShadows::g_cloudDrawCount.load(std::memory_order_relaxed),
			.lastSkyTechnique = CloudShadows::g_lastSkyTechnique.load(std::memory_order_relaxed),
			.tileCaptures = CloudShadows::g_reRenderCount.load(std::memory_order_relaxed),
			.replacementDraws = CloudShadows::g_worldCloudReplacementDraws.load(std::memory_order_relaxed),
			.captureOverflow = CloudShadows::g_worldCloudCaptureOverflow.load(std::memory_order_relaxed),
			.reserved = g_hookUnavailableMask.load(std::memory_order_acquire),
			.pendingEpoch = CloudShadows::g_worldCloudPendingEpoch.load(std::memory_order_relaxed),
			.committedEpoch = CloudShadows::g_worldCloudCommittedEpoch.load(std::memory_order_relaxed),
			.anchorX = CloudShadows::g_projectionAnchorX.load(std::memory_order_relaxed),
			.anchorY = CloudShadows::g_projectionAnchorY.load(std::memory_order_relaxed),
			.anchorZ = CloudShadows::g_projectionAnchorZ.load(std::memory_order_relaxed),
			.reservedFloat = 0.0f,
		};
		return true;
	}

	void BridgeObserveBeginTechnique(
		void* shader,
		std::uint32_t vertexDescriptor,
		std::uint32_t hullDescriptor,
		std::uint32_t domainDescriptor,
		std::uint32_t pixelDescriptor,
		void* outputStruct,
		std::uint32_t succeeded) noexcept
	{
		(void)outputStruct;
		if ((g_acceptedHostCapabilities.load(std::memory_order_acquire) &
			FO4CloudShadowsMenuBridge::kHostForwardsBeginTechnique) == 0u) {
			return;
		}
		ObserveBeginTechniqueSafely(
			shader, vertexDescriptor,
			hullDescriptor, domainDescriptor, pixelDescriptor,
			succeeded != 0u);
	}

	const FO4CloudShadowsMenuBridge::ApiV1 g_menuBridgeApi{
		.structSize = sizeof(FO4CloudShadowsMenuBridge::ApiV1),
		.abiVersion = FO4CloudShadowsMenuBridge::kAbiVersion,
		.pluginVersionMajor = 1u,
		.pluginVersionMinor = 1u,
		.pluginVersionPatch = 0u,
		.capabilities = FO4CloudShadowsMenuBridge::kApiCapabilities,
		.setHostActive = &BridgeSetHostActive,
		.getSettings = &BridgeGetSettings,
		.applySettings = &BridgeApplySettings,
		.restoreDefaults = &BridgeRestoreDefaults,
		.loadSettings = &BridgeLoadSettings,
		.saveSettings = &BridgeSaveSettings,
		.getDiagnostics = &BridgeGetDiagnostics,
		.observeBeginTechnique = &BridgeObserveBeginTechnique,
	};
}

namespace CloudShadows
{
    // Draw interception via Detours CODE patches, not vtable writes.
    //
    // Diagnosis 2026-06-11: the immediate context's vtable lives INSIDE the
    // context object (ctx+8, heap) and the D3D11 runtime/NVIDIA driver
    // continuously re-patches its entries to point at driver fast-path
    // functions (observed: our vtable writes overwritten within seconds,
    // every time, forever — no draw thunk ever fired in any session).
    // Patching the code of those driver entry points instead catches every
    // draw from every context and cannot be routed around.
    using PFN_DrawIndexed = void(WINAPI*)(ID3D11DeviceContext*, UINT, UINT, INT);
    using PFN_Draw = void(WINAPI*)(ID3D11DeviceContext*, UINT, UINT);
    using PFN_DrawIndexedInstanced = void(WINAPI*)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
    using PFN_DrawInstanced = void(WINAPI*)(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);

    // Driver entry points may change after device removal/recreation. Each
    // unique entry gets an immutable process-lifetime trampoline; no old
    // detour is ever retargeted while another context can still execute it.
    constexpr std::size_t kMaximumDrawDetourRoutes = 16;

    template <class TFunction>
    struct DrawDetourRoutes
    {
        std::array<TFunction, kMaximumDrawDetourRoutes> originals{};
        std::array<std::uintptr_t, kMaximumDrawDetourRoutes> targets{};
        std::size_t count{};
    };

    DrawDetourRoutes<PFN_DrawIndexed> s_drawIndexedRoutes;
    DrawDetourRoutes<PFN_Draw> s_drawRoutes;
    DrawDetourRoutes<PFN_DrawIndexedInstanced> s_drawIndexedInstancedRoutes;
    DrawDetourRoutes<PFN_DrawInstanced> s_drawInstancedRoutes;
    std::mutex s_drawHookMutex;
    // Deterministic attach/commit failures are retried with backoff instead
    // of suspending every thread on each maintenance pass. Guarded by
    // s_drawHookMutex.
    ULONGLONG s_drawHookRetryAfter = 0;
    uint32_t s_drawHookFailures = 0;

    thread_local PFN_DrawIndexed s_downstreamDrawIndexed = nullptr;
    thread_local PFN_Draw s_downstreamDraw = nullptr;
    thread_local PFN_DrawIndexedInstanced s_downstreamDrawIndexedInstanced = nullptr;
    thread_local PFN_DrawInstanced s_downstreamDrawInstanced = nullptr;

    template <class TFunction>
    class ScopedDownstreamRoute
    {
    public:
        ScopedDownstreamRoute(TFunction& slot, TFunction value) noexcept :
            slot_(slot), previous_(slot)
        {
            slot_ = value;
        }
        ~ScopedDownstreamRoute() { slot_ = previous_; }
        ScopedDownstreamRoute(const ScopedDownstreamRoute&) = delete;
        ScopedDownstreamRoute& operator=(const ScopedDownstreamRoute&) = delete;

    private:
        TFunction& slot_;
        TFunction previous_;
    };

    static void InvokeOriginalWorldCloudDraw(
        ID3D11DeviceContext* ctx,
        const CloudShadows::CloudDrawCommand& command)
    {
        ScopedInternalDraw guard;
        // This is the detour's downstream trampoline, not an additional draw.
        // Preserve every vanilla argument, including VR instance count.
        switch (command.kind) {
        case CloudShadows::CloudDrawKind::DrawIndexed:
            if (s_downstreamDrawIndexed)
                s_downstreamDrawIndexed(ctx, command.a, command.b, command.d);
            break;
        case CloudShadows::CloudDrawKind::Draw:
            if (s_downstreamDraw)
                s_downstreamDraw(ctx, command.a, command.b);
            break;
        case CloudShadows::CloudDrawKind::DrawIndexedInstanced:
            if (s_downstreamDrawIndexedInstanced) {
                s_downstreamDrawIndexedInstanced(ctx, command.a, command.b,
                    command.c, command.d, command.e);
            }
            break;
        case CloudShadows::CloudDrawKind::DrawInstanced:
            if (s_downstreamDrawInstanced) {
                s_downstreamDrawInstanced(ctx, command.a, command.b,
                    command.c, command.e);
            }
            break;
        }
    }

    bool ProcessCloudDraw(
        ID3D11DeviceContext* ctx,
        CloudShadows::CloudDrawCommand command) noexcept
    {
        FO4CS::CpuProfile::Scope cpuTiming(FO4CS::CpuProfile::Stage::CloudDrawValidation);
        if (g_internalDrawDepth != 0 || !IsCapturedImmediateContext(ctx))
            return false;
        auto& phase = g_techniqueState;
        if (phase.kind != TechniqueKind::kSky)
            return false;

        // F10/the menu is a true master bypass.
        if (!CloudShadows::g_shadowsEnabled.load(std::memory_order_acquire))
            return false;

        // One authoritative main-view check per Sky draw. The capture path
        // below trusts this result instead of repeating it. Every main Sky
        // technique opens the frame, so a cloudless sky publishes clear.
        if (!CloudShadows::IsMainSkyWorldView(ctx)) {
            if (CloudShadows::IsCloudTechnique(phase.skyTechnique)) {
                static std::atomic_uint32_t mainSkyRejections{};
                const auto count = mainSkyRejections.fetch_add(
                    1, std::memory_order_relaxed) + 1;
                if (count <= 4 || (count & (count - 1)) == 0) {
                    CloudShadows::LogMainSkyWorldViewRejection(
                        ctx, phase.skyTechnique, count);
                }
            }
            return false;
        }

        command.skyTechnique = phase.skyTechnique;
        command.authentication = phase.skyShadersAuthenticated
            ? CloudShadows::CloudDrawAuthentication::kAuditedVisibleCloudShaders
            : CloudShadows::CloudDrawAuthentication::kUnauthenticated;
        // BeginTechnique alone cannot attest a later draw: another hook may
        // have replaced either shader in between. Reject its cloud data while
        // still submitting the visible draw exactly once.
        if (command.authentication !=
                CloudShadows::CloudDrawAuthentication::kUnauthenticated) {
            ComPtr<ID3D11VertexShader> vertexShader;
            ComPtr<ID3D11PixelShader> pixelShader;
            if (!GetStaticBoundSkyShaders(ctx, vertexShader.GetAddressOf(),
                    pixelShader.GetAddressOf()) ||
                vertexShader.Get() != phase.skyVertexShader.Get() ||
                pixelShader.Get() != phase.skyPixelShader.Get()) {
                command.authentication =
                    CloudShadows::CloudDrawAuthentication::kUnauthenticated;
            }
        }

        // Submit the visible Sky once. Private low-resolution draws then blend
        // complete cloud opacity, including overlapping surfaces in one mesh.
        // Every rejection returns false so the caller submits the vanilla draw.
        cpuTiming.Stop();
        return CloudShadows::ProcessWorldCloudDraw(
            ctx, command, &InvokeOriginalWorldCloudDraw);
    }

    // Common per-draw classification. The immediate-context owner is noted on
    // every immediate draw so BeginTechnique/SetShaders observers never query
    // that context from another thread.
    struct DrawClassification
    {
        bool immediate{};
        bool enabled{};
    };

    [[nodiscard]] DrawClassification ClassifyDraw(ID3D11DeviceContext* context) noexcept
    {
        DrawClassification result{};
        result.immediate = context &&
            context == g_publishedRendererContext.load(std::memory_order_acquire);
        if (result.immediate)
            NoteImmediateContextThread();
        result.enabled = CloudShadows::g_shadowsEnabled.load(std::memory_order_acquire) &&
            g_internalDrawDepth == 0;
        return result;
    }

    [[nodiscard]] bool NeedsRendererLifetime(const DrawClassification& draw) noexcept
    {
        return draw.enabled && draw.immediate &&
            (g_techniqueState.kind == TechniqueKind::kSky ||
             g_techniqueState.kind == TechniqueKind::kDFLight ||
             g_techniqueState.kind == TechniqueKind::kWater ||
             FO4CS::GodraysIntegration::IsCloudOcclusionEnabled());
    }

    // Executes `submit` exactly once in every path. The DFLight sunlight draw
    // is bracketed by the patched-shader swap; every other draw is vanilla.
    template <class TSubmit>
    void SubmitWithSunlightSwap(ID3D11DeviceContext* context, TSubmit&& submit)
    {
        auto swap = BeginSwap(context);
        submit();
        RecordSubmittedSwap(swap);
        EndSwap(context, swap);
    }

    template <class TSubmit>
    void SubmitWithWaterSwap(ID3D11DeviceContext* context, TSubmit&& submit)
    {
        auto swap = BeginWaterSwap(context);
        submit();
        RecordSubmittedWaterSwap(swap);
        EndSwap(context, swap);
    }

    template <std::size_t Route>
    static void WINAPI Detour_DrawIndexed(
        ID3D11DeviceContext* This, UINT IndexCount,
        UINT StartIndexLocation, INT BaseVertexLocation)
    {
        FO4CS::CpuProfile::Scope cpuTiming(FO4CS::CpuProfile::Stage::DrawHook);
        const auto original = s_drawIndexedRoutes.originals[Route];
        if (!original)
            return;
        const auto draw = ClassifyDraw(This);
        FO4CS::RendererLifetime::Scope rendererLifetime(NeedsRendererLifetime(draw));
        const auto submit = [&] {
            original(This, IndexCount, StartIndexLocation, BaseVertexLocation);
        };
        if (!draw.enabled) {
            submit();
            return;
        }
        auto godraySwap = FO4CS::GodraysIntegration::BeginDraw(This);
        if (godraySwap.swapped) {
            submit();
            FO4CS::GodraysIntegration::EndDraw(This, godraySwap, true);
            return;
        }
        const auto& phase = g_techniqueState;
        if (draw.immediate && phase.kind == TechniqueKind::kSky) {
            ScopedDownstreamRoute route(s_downstreamDrawIndexed, original);
            if (!ProcessCloudDraw(This, {
                    CloudShadows::CloudDrawKind::DrawIndexed,
                    IndexCount, StartIndexLocation, 0,
                    BaseVertexLocation, 0 }))
                submit();
            return;
        }
        if (draw.immediate && phase.kind == TechniqueKind::kDFLight &&
            phase.sunShaderValidated) {
            SubmitWithSunlightSwap(This, submit);
            return;
        }
        if (draw.immediate && phase.kind == TechniqueKind::kWater) {
            SubmitWithWaterSwap(This, submit);
            return;
        }
        submit();
    }

    template <std::size_t Route>
    static void WINAPI Detour_Draw(
        ID3D11DeviceContext* This, UINT VertexCount, UINT StartVertexLocation)
    {
        FO4CS::CpuProfile::Scope cpuTiming(FO4CS::CpuProfile::Stage::DrawHook);
        const auto original = s_drawRoutes.originals[Route];
        if (!original)
            return;
        const auto draw = ClassifyDraw(This);
        FO4CS::RendererLifetime::Scope rendererLifetime(NeedsRendererLifetime(draw));
        const auto submit = [&] {
            original(This, VertexCount, StartVertexLocation);
        };
        if (!draw.enabled) {
            submit();
            return;
        }
        auto godraySwap = FO4CS::GodraysIntegration::BeginDraw(This);
        if (godraySwap.swapped) {
            submit();
            FO4CS::GodraysIntegration::EndDraw(This, godraySwap, true);
            return;
        }
        const auto& phase = g_techniqueState;
        if (draw.immediate && phase.kind == TechniqueKind::kSky) {
            ScopedDownstreamRoute route(s_downstreamDraw, original);
            if (!ProcessCloudDraw(This, {
                    CloudShadows::CloudDrawKind::Draw,
                    VertexCount, StartVertexLocation, 0, 0, 0 }))
                submit();
            return;
        }
        if (draw.immediate && phase.kind == TechniqueKind::kDFLight &&
            phase.sunShaderValidated) {
            SubmitWithSunlightSwap(This, submit);
            return;
        }
        if (draw.immediate && phase.kind == TechniqueKind::kWater) {
            SubmitWithWaterSwap(This, submit);
            return;
        }
        submit();
    }

    template <std::size_t Route>
    static void WINAPI Detour_DrawIndexedInstanced(
        ID3D11DeviceContext* This, UINT IndexCountPerInstance,
        UINT InstanceCount, UINT StartIndexLocation, INT BaseVertexLocation,
        UINT StartInstanceLocation)
    {
        FO4CS::CpuProfile::Scope cpuTiming(FO4CS::CpuProfile::Stage::DrawHook);
        const auto original = s_drawIndexedInstancedRoutes.originals[Route];
        if (!original)
            return;
        const auto draw = ClassifyDraw(This);
        FO4CS::RendererLifetime::Scope rendererLifetime(NeedsRendererLifetime(draw));
        const auto submit = [&] {
            original(This, IndexCountPerInstance, InstanceCount,
                StartIndexLocation, BaseVertexLocation, StartInstanceLocation);
        };
        if (!draw.enabled) {
            submit();
            return;
        }
        auto godraySwap = FO4CS::GodraysIntegration::BeginDraw(This);
        if (godraySwap.swapped) {
            submit();
            FO4CS::GodraysIntegration::EndDraw(This, godraySwap, true);
            return;
        }
        const auto& phase = g_techniqueState;
        if (draw.immediate && phase.kind == TechniqueKind::kSky) {
            ScopedDownstreamRoute route(
                s_downstreamDrawIndexedInstanced, original);
            if (!ProcessCloudDraw(This, {
                    CloudShadows::CloudDrawKind::DrawIndexedInstanced,
                    IndexCountPerInstance, InstanceCount,
                    StartIndexLocation, BaseVertexLocation,
                    StartInstanceLocation }))
                submit();
            return;
        }
        if (draw.immediate && phase.kind == TechniqueKind::kDFLight &&
            phase.sunShaderValidated) {
            SubmitWithSunlightSwap(This, submit);
            return;
        }
        if (draw.immediate && phase.kind == TechniqueKind::kWater) {
            SubmitWithWaterSwap(This, submit);
            return;
        }
        submit();
    }

    template <std::size_t Route>
    static void WINAPI Detour_DrawInstanced(
        ID3D11DeviceContext* This, UINT VertexCountPerInstance,
        UINT InstanceCount, UINT StartVertexLocation,
        UINT StartInstanceLocation)
    {
        FO4CS::CpuProfile::Scope cpuTiming(FO4CS::CpuProfile::Stage::DrawHook);
        const auto original = s_drawInstancedRoutes.originals[Route];
        if (!original)
            return;
        const auto draw = ClassifyDraw(This);
        FO4CS::RendererLifetime::Scope rendererLifetime(NeedsRendererLifetime(draw));
        const auto submit = [&] {
            original(This, VertexCountPerInstance, InstanceCount,
                StartVertexLocation, StartInstanceLocation);
        };
        if (!draw.enabled) {
            submit();
            return;
        }
        auto godraySwap = FO4CS::GodraysIntegration::BeginDraw(This);
        if (godraySwap.swapped) {
            submit();
            FO4CS::GodraysIntegration::EndDraw(This, godraySwap, true);
            return;
        }
        const auto& phase = g_techniqueState;
        if (draw.immediate && phase.kind == TechniqueKind::kSky) {
            ScopedDownstreamRoute route(s_downstreamDrawInstanced, original);
            if (!ProcessCloudDraw(This, {
                    CloudShadows::CloudDrawKind::DrawInstanced,
                    VertexCountPerInstance, InstanceCount,
                    StartVertexLocation, 0, StartInstanceLocation }))
                submit();
            return;
        }
        if (draw.immediate && phase.kind == TechniqueKind::kDFLight &&
            phase.sunShaderValidated) {
            SubmitWithSunlightSwap(This, submit);
            return;
        }
        if (draw.immediate && phase.kind == TechniqueKind::kWater) {
            SubmitWithWaterSwap(This, submit);
            return;
        }
        submit();
    }

    template <std::size_t... Routes>
    [[nodiscard]] constexpr auto MakeDrawIndexedDetours(
        std::index_sequence<Routes...>) noexcept
    {
        return std::array<PFN_DrawIndexed, sizeof...(Routes)>{
            &Detour_DrawIndexed<Routes>...
        };
    }

    template <std::size_t... Routes>
    [[nodiscard]] constexpr auto MakeDrawDetours(
        std::index_sequence<Routes...>) noexcept
    {
        return std::array<PFN_Draw, sizeof...(Routes)>{
            &Detour_Draw<Routes>...
        };
    }

    template <std::size_t... Routes>
    [[nodiscard]] constexpr auto MakeDrawIndexedInstancedDetours(
        std::index_sequence<Routes...>) noexcept
    {
        return std::array<PFN_DrawIndexedInstanced, sizeof...(Routes)>{
            &Detour_DrawIndexedInstanced<Routes>...
        };
    }

    template <std::size_t... Routes>
    [[nodiscard]] constexpr auto MakeDrawInstancedDetours(
        std::index_sequence<Routes...>) noexcept
    {
        return std::array<PFN_DrawInstanced, sizeof...(Routes)>{
            &Detour_DrawInstanced<Routes>...
        };
    }

    constexpr auto s_drawIndexedDetours = MakeDrawIndexedDetours(
        std::make_index_sequence<kMaximumDrawDetourRoutes>{});
    constexpr auto s_drawDetours = MakeDrawDetours(
        std::make_index_sequence<kMaximumDrawDetourRoutes>{});
    constexpr auto s_drawIndexedInstancedDetours =
        MakeDrawIndexedInstancedDetours(
            std::make_index_sequence<kMaximumDrawDetourRoutes>{});
    constexpr auto s_drawInstancedDetours = MakeDrawInstancedDetours(
        std::make_index_sequence<kMaximumDrawDetourRoutes>{});

    template <class TFunction>
    [[nodiscard]] bool ReserveDrawRoute(
        DrawDetourRoutes<TFunction>& routes,
        std::uintptr_t target,
        std::size_t& route,
        bool& added) noexcept
    {
        for (std::size_t index = 0; index < routes.count; ++index) {
            if (routes.targets[index] == target) {
                route = index;
                added = false;
                return true;
            }
        }
        if (routes.count >= routes.targets.size())
            return false;
        route = routes.count++;
        routes.targets[route] = target;
        routes.originals[route] = reinterpret_cast<TFunction>(target);
        added = true;
        return true;
    }

    template <class TFunction>
    void RollBackDrawRoute(
        DrawDetourRoutes<TFunction>& routes,
        std::size_t route,
        bool added) noexcept
    {
        if (!added)
            return;
        // A verification pass reserves at most one tail entry per method.
        if (routes.count == route + 1)
            --routes.count;
        routes.targets[route] = 0;
        routes.originals[route] = nullptr;
    }

    bool VerifyDrawHookIntegrity() noexcept
    {
        FO4CS::RendererLifetime::Scope rendererLifetime;
        std::lock_guard hookLock(s_drawHookMutex);

        auto* ctx = g_d3dContext;
        if (!IsCapturedImmediateContext(ctx))
            return false;
        std::uintptr_t* vtbl = nullptr;
        if (!ReadValidatedComVTable(ctx, 21, &vtbl)) {
            SetHookAvailable(
                FO4CloudShadowsMenuBridge::kDrawHookUnavailable, false);
            return false;
        }
        const std::array<std::uintptr_t, 4> targets{
            vtbl[12], vtbl[13], vtbl[20], vtbl[21]
        };

        // A driver or overlay may route distinct method tables through one
        // shared entry. Routes are keyed by the entry address itself, so two
        // tables that share a function share one immutable detour. Distinct
        // methods must never share an entry: a second detour on the same
        // code would chain both and process every draw twice.
        const auto routedAs = [](const auto& routes, std::uintptr_t target) noexcept {
            for (std::size_t index = 0; index < routes.count; ++index) {
                if (routes.targets[index] == target)
                    return true;
            }
            return false;
        };
        const std::array<bool, 4> crossRouted{
            routedAs(s_drawRoutes, targets[0]) ||
                routedAs(s_drawIndexedInstancedRoutes, targets[0]) ||
                routedAs(s_drawInstancedRoutes, targets[0]),
            routedAs(s_drawIndexedRoutes, targets[1]) ||
                routedAs(s_drawIndexedInstancedRoutes, targets[1]) ||
                routedAs(s_drawInstancedRoutes, targets[1]),
            routedAs(s_drawIndexedRoutes, targets[2]) ||
                routedAs(s_drawRoutes, targets[2]) ||
                routedAs(s_drawInstancedRoutes, targets[2]),
            routedAs(s_drawIndexedRoutes, targets[3]) ||
                routedAs(s_drawRoutes, targets[3]) ||
                routedAs(s_drawIndexedInstancedRoutes, targets[3])
        };
        bool sharedEntry = crossRouted[0] || crossRouted[1] ||
            crossRouted[2] || crossRouted[3];
        for (std::size_t i = 0; i < targets.size(); ++i) {
            for (std::size_t j = i + 1; j < targets.size(); ++j)
                sharedEntry = sharedEntry || targets[i] == targets[j];
        }
        if (sharedEntry) {
            SetHookAvailable(
                FO4CloudShadowsMenuBridge::kDrawHookUnavailable, false);
            static bool loggedSharedEntry = false;
            if (!loggedSharedEntry) {
                loggedSharedEntry = true;
                SPDLOG_ERROR("[CloudShadows] Refusing draw detours: distinct draw "
                    "methods share one entry point (0x{:016X} 0x{:016X} 0x{:016X} 0x{:016X})",
                    static_cast<uint64_t>(targets[0]), static_cast<uint64_t>(targets[1]),
                    static_cast<uint64_t>(targets[2]), static_cast<uint64_t>(targets[3]));
            }
            return false;
        }
        for (auto target : targets) {
            if (!IsExecutableAddress(target)) {
                SetHookAvailable(
                    FO4CloudShadowsMenuBridge::kDrawHookUnavailable, false);
                static std::uintptr_t loggedTarget = 0;
                if (loggedTarget != target) {
                    loggedTarget = target;
                    SPDLOG_ERROR("[CloudShadows] Refusing draw detour: non-executable vtable target 0x{:016X}",
                        static_cast<uint64_t>(target));
                }
                return false;
            }
        }

        std::size_t drawIndexedRoute = 0;
        std::size_t drawRoute = 0;
        std::size_t drawIndexedInstancedRoute = 0;
        std::size_t drawInstancedRoute = 0;
        bool addDrawIndexed = false;
        bool addDraw = false;
        bool addDrawIndexedInstanced = false;
        bool addDrawInstanced = false;
        const auto rollBack = [&]() noexcept {
            RollBackDrawRoute(
                s_drawIndexedRoutes, drawIndexedRoute, addDrawIndexed);
            RollBackDrawRoute(s_drawRoutes, drawRoute, addDraw);
            RollBackDrawRoute(s_drawIndexedInstancedRoutes,
                drawIndexedInstancedRoute, addDrawIndexedInstanced);
            RollBackDrawRoute(
                s_drawInstancedRoutes, drawInstancedRoute, addDrawInstanced);
        };
        const bool capacityReady =
            ReserveDrawRoute(s_drawIndexedRoutes, targets[0],
                drawIndexedRoute, addDrawIndexed) &&
            ReserveDrawRoute(s_drawRoutes, targets[1],
                drawRoute, addDraw) &&
            ReserveDrawRoute(s_drawIndexedInstancedRoutes, targets[2],
                drawIndexedInstancedRoute, addDrawIndexedInstanced) &&
            ReserveDrawRoute(s_drawInstancedRoutes, targets[3],
                drawInstancedRoute, addDrawInstanced);
        if (!capacityReady) {
            rollBack();
            SetHookAvailable(
                FO4CloudShadowsMenuBridge::kDrawHookUnavailable, false);
            static bool loggedCapacity = false;
            if (!loggedCapacity) {
                loggedCapacity = true;
                SPDLOG_CRITICAL(
                    "[CloudShadows] Draw-detour route capacity exhausted after {} "
                    "device generations",
                    kMaximumDrawDetourRoutes);
            }
            return false;
        }

        if (!addDrawIndexed && !addDraw && !addDrawIndexedInstanced &&
            !addDrawInstanced) {
            SetHookAvailable(
                FO4CloudShadowsMenuBridge::kDrawHookUnavailable, true);
            return true;
        }

        const ULONGLONG now = GetTickCount64();
        if (now < s_drawHookRetryAfter) {
            rollBack();
            return false;
        }

        // Attach first: Detours allocates its operations and trampolines
        // before any thread is suspended, which keeps the heap lock free.
        std::lock_guard transactionLock(FO4CS::DetourTransaction::Mutex());
        LONG err = DetourTransactionBegin();
        if (err == NO_ERROR && addDrawIndexed) {
            err = DetourAttach(
                reinterpret_cast<PVOID*>(
                    &s_drawIndexedRoutes.originals[drawIndexedRoute]),
                reinterpret_cast<PVOID>(
                    s_drawIndexedDetours[drawIndexedRoute]));
        }
        if (err == NO_ERROR && addDraw) {
            err = DetourAttach(
                reinterpret_cast<PVOID*>(
                    &s_drawRoutes.originals[drawRoute]),
                reinterpret_cast<PVOID>(s_drawDetours[drawRoute]));
        }
        if (err == NO_ERROR && addDrawIndexedInstanced) {
            err = DetourAttach(
                reinterpret_cast<PVOID*>(
                    &s_drawIndexedInstancedRoutes.originals[
                        drawIndexedInstancedRoute]),
                reinterpret_cast<PVOID>(
                    s_drawIndexedInstancedDetours[
                        drawIndexedInstancedRoute]));
        }
        if (err == NO_ERROR && addDrawInstanced) {
            err = DetourAttach(
                reinterpret_cast<PVOID*>(
                    &s_drawInstancedRoutes.originals[drawInstancedRoute]),
                reinterpret_cast<PVOID>(
                    s_drawInstancedDetours[drawInstancedRoute]));
        }
        DetourThreadEnlistment threads;
        if (err == NO_ERROR)
            err = threads.EnlistProcessThreads();
        const bool attached = err == NO_ERROR;
        if (attached)
            err = DetourTransactionCommit();
        else
            DetourTransactionAbort();
        if (err != NO_ERROR) {
            rollBack();
            SetHookAvailable(
                FO4CloudShadowsMenuBridge::kDrawHookUnavailable, false);
            ++s_drawHookFailures;
            const ULONGLONG backoff = (std::min)(
                60000ull, 1000ull << (std::min)(s_drawHookFailures, 6u));
            s_drawHookRetryAfter = now + backoff;
            if (s_drawHookFailures <= 3 ||
                (s_drawHookFailures & (s_drawHookFailures - 1)) == 0) {
                SPDLOG_ERROR(
                    "[CloudShadows] Draw-detour {} failed: {} (attempt {}, retry in {} ms)",
                    attached ? "commit" : "attach", err, s_drawHookFailures, backoff);
            }
            return false;
        }
        s_drawHookFailures = 0;
        s_drawHookRetryAfter = 0;
        SetHookAvailable(
            FO4CloudShadowsMenuBridge::kDrawHookUnavailable, true);
        SPDLOG_INFO(
            "[CloudShadows] Draw detour generation installed: "
            "DrawIndexed=0x{:016X}[{}] Draw=0x{:016X}[{}] "
            "DII=0x{:016X}[{}] DI=0x{:016X}[{}]",
            static_cast<uint64_t>(targets[0]), drawIndexedRoute,
            static_cast<uint64_t>(targets[1]), drawRoute,
            static_cast<uint64_t>(targets[2]), drawIndexedInstancedRoute,
            static_cast<uint64_t>(targets[3]), drawInstancedRoute);
        return true;
    }

}

namespace
{


    // Commits one Detours transaction. Every target is attached first, so
    // Detours allocates its operations and trampolines while the heap lock
    // is free; only then are the other threads enlisted (suspended).
    [[nodiscard]] LONG CommitDetourTransaction(
        std::initializer_list<std::pair<PVOID*, PVOID>> attachments,
        bool detach = false) noexcept
    {
        std::lock_guard transactionLock(FO4CS::DetourTransaction::Mutex());
        LONG error = DetourTransactionBegin();
        for (const auto& [original, detour] : attachments) {
            if (error != NO_ERROR)
                break;
            error = detach ? DetourDetach(original, detour) :
                DetourAttach(original, detour);
        }
        DetourThreadEnlistment threads;
        if (error == NO_ERROR)
            error = threads.EnlistProcessThreads();
        if (error != NO_ERROR) {
            DetourTransactionAbort();
            return error;
        }
        return DetourTransactionCommit();
    }

    // A transient failure (for example a concurrent transaction from another
    // plugin) must not leave BeginTechnique permanently unhooked. Present
    // retries with exponential backoff; the F4SE messages retry immediately.
    std::atomic<ULONGLONG> g_beginTechniqueRetryAfter{ 0 };
    std::atomic<uint32_t> g_beginTechniqueFailures{ 0 };

    void RecordBeginTechniqueFailure() noexcept
    {
        const uint32_t failures = g_beginTechniqueFailures.fetch_add(
            1, std::memory_order_relaxed) + 1;
        const ULONGLONG backoff = (std::min)(
            300000ull, 2000ull << (std::min)(failures, 8u));
        g_beginTechniqueRetryAfter.store(
            GetTickCount64() + backoff, std::memory_order_relaxed);
    }

    void TryInstallBeginTechniqueHook()
    {
		std::scoped_lock lock(g_beginTechniqueHookMutex);
        const bool vrAbi = FO4CS::RuntimeAPI::GetSingleton().Target() ==
            FO4CS::F4SECompat::RuntimeTarget::kVR;
        // A host may forward BeginTechnique, but that cannot forward VR's
        // cached batches. This observer is required in either integration.
        static bool vrBindingHookInstalled = false;
        if (vrAbi && !vrBindingHookInstalled) {
            const auto address = FO4CS::EngineAPI::GetVRSetShadersAddress();
            if (!address || !IsExecutableMainModuleAddress(address)) {
                SetHookAvailable(
                    FO4CloudShadowsMenuBridge::kBeginTechniqueHookUnavailable, false);
                static bool logged = false;
                if (!logged) {
                    logged = true;
                    SPDLOG_ERROR("[CloudShadows] VR shader-binding address unavailable");
                }
                return;
            }
            s_original_SetShadersVR = reinterpret_cast<SetShadersVR_t>(address);
            const LONG error = CommitDetourTransaction({
                { reinterpret_cast<PVOID*>(&s_original_SetShadersVR),
                  reinterpret_cast<PVOID>(&Detour_SetShadersVR) } });
            if (error != NO_ERROR) {
                s_original_SetShadersVR = reinterpret_cast<SetShadersVR_t>(address);
                SetHookAvailable(
                    FO4CloudShadowsMenuBridge::kBeginTechniqueHookUnavailable, false);
                RecordBeginTechniqueFailure();
                SPDLOG_ERROR("[CloudShadows] VR shader-binding detour failed: {}", error);
                return;
            }
            vrBindingHookInstalled = true;
            g_beginTechniqueFailures.store(0, std::memory_order_relaxed);
            SPDLOG_INFO("[CloudShadows] VR BSGraphics::SetShaders detour "
                "installed @ 0x{:X}", address);
        }
        if (g_beginTechniqueHookInstalled.load(std::memory_order_acquire)) {
            SetHookAvailable(
                FO4CloudShadowsMenuBridge::kBeginTechniqueHookUnavailable,
                true);
            return;
        }
		if ((g_acceptedHostCapabilities.load(std::memory_order_acquire) &
			FO4CloudShadowsMenuBridge::kHostForwardsBeginTechnique) != 0u) {
			SetHookAvailable(
				FO4CloudShadowsMenuBridge::kBeginTechniqueHookUnavailable,
				true);
			static bool logged = false;
			if (!logged) {
				logged = true;
				SPDLOG_INFO(
					"[CloudShadows][MenuBridge] compatible host forwards BeginTechnique; "
					"standalone engine detour skipped");
			}
			return;
		}
        // Exact-version built-in RVAs resolve through the project-owned
        // runtime bridge on OG, AE and VR.
        auto addr = FO4CS::EngineAPI::GetBeginTechniqueAddress();
        if (!addr) {
            SetHookAvailable(
                FO4CloudShadowsMenuBridge::kBeginTechniqueHookUnavailable,
                false);
            static bool logged = false;
            if (!logged) {
                logged = true;
                SPDLOG_WARN("[CloudShadows] BeginTechnique address unresolved — DFLight descriptor-swap disabled");
            }
            return;
        }
        if (!IsExecutableMainModuleAddress(addr)) {
            SetHookAvailable(
                FO4CloudShadowsMenuBridge::kBeginTechniqueHookUnavailable,
                false);
            static bool logged = false;
            if (!logged) {
                logged = true;
                SPDLOG_CRITICAL("[CloudShadows] Refusing BeginTechnique detour: 0x{:016X} is not in an executable Fallout4.exe section",
                    static_cast<uint64_t>(addr));
            }
            return;
        }
        LONG err = NO_ERROR;
        if (vrAbi) {
            s_original_BeginTechniqueVR =
                reinterpret_cast<BeginTechniqueVR_t>(addr);
            err = CommitDetourTransaction({
                { reinterpret_cast<PVOID*>(&s_original_BeginTechniqueVR),
                  reinterpret_cast<PVOID>(&Detour_BeginTechniqueVR) } });
        } else {
            s_original_BeginTechniqueFlat =
                reinterpret_cast<BeginTechniqueFlat_t>(addr);
            err = CommitDetourTransaction({
                { reinterpret_cast<PVOID*>(&s_original_BeginTechniqueFlat),
                  reinterpret_cast<PVOID>(&Detour_BeginTechniqueFlat) } });
        }
        if (err != NO_ERROR) {
            SetHookAvailable(
                FO4CloudShadowsMenuBridge::kBeginTechniqueHookUnavailable,
                false);
            RecordBeginTechniqueFailure();
            SPDLOG_ERROR("[CloudShadows] DetourAttach BeginTechnique failed: {}", err);
            return;
        }
		g_beginTechniqueHookInstalled.store(true, std::memory_order_release);
        g_beginTechniqueFailures.store(0, std::memory_order_relaxed);
        SetHookAvailable(
            FO4CloudShadowsMenuBridge::kBeginTechniqueHookUnavailable, true);
        SPDLOG_INFO(
            "[CloudShadows] BSShader::BeginTechnique detour installed @ 0x{:X} ABI={}",
            addr, vrAbi ? "VR-6" : "flat-5");
    }

    // Present-driven retry for a failed BeginTechnique/SetShaders install.
    void RetryBeginTechniqueHookIfDue() noexcept
    {
        if (g_beginTechniqueHookInstalled.load(std::memory_order_acquire) ||
            g_beginTechniqueFailures.load(std::memory_order_relaxed) == 0 ||
            GetTickCount64() < g_beginTechniqueRetryAfter.load(std::memory_order_relaxed))
            return;
        try {
            TryInstallBeginTechniqueHook();
        } catch (...) {
            LogHookException("BeginTechnique hook retry");
        }
    }

    // -----------------------------------------------------------------------
    // Prologue-patch hook on d3d11.dll!D3D11CreateDeviceAndSwapChain using MS
    // Detours. This intercepts the function in d3d11.dll itself, so ALL
    // callers go through our hook regardless of IAT / GetProcAddress path.
    //
    // We install both shader-creation vtable hooks the instant a device is
    // created. Patcher initialization stays on the renderer lifecycle thread;
    // shaders created before it are retained and rematched by immutable hash.
    // -----------------------------------------------------------------------
    using PFN_D3D11CreateDeviceAndSwapChain = HRESULT(WINAPI*)(
        IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*,
        UINT, UINT, const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**,
        ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);

    static PFN_D3D11CreateDeviceAndSwapChain s_origCreateDeviceAndSwapChain = nullptr;
    static std::atomic<bool> s_createDeviceHooksInstalled{ false };

    // ENB's D3D11CreateDeviceAndSwapChain creates its inner native device via
    // its own hooked D3D11CreateDevice export; only the outermost call on a
    // thread returns the device the caller actually receives.
    thread_local uint32_t g_deviceCreationDepth = 0;
    struct ScopedDeviceCreation
    {
        const bool outermost = g_deviceCreationDepth++ == 0;
        ScopedDeviceCreation() = default;
        ScopedDeviceCreation(const ScopedDeviceCreation&) = delete;
        ScopedDeviceCreation& operator=(const ScopedDeviceCreation&) = delete;
        ~ScopedDeviceCreation() { --g_deviceCreationDepth; }
    };

    void CaptureCreatedD3DObjects(
        ID3D11Device* device,
        ID3D11DeviceContext* immediateContext) noexcept
    {
        if (!device)
            return;

        // Install identity capture on every created device. RendererData later
        // chooses the actual game device; this also covers a device recreated
        // after removal before its first shader is created.
        auto* renderer = g_publishedRendererDevice.load(std::memory_order_acquire);
        const bool authoritative = !renderer || renderer == device;
        const bool vertexHooked = InstallCreateVertexShaderHook(device, authoritative);
        const bool pixelHooked = InstallCreatePixelShaderHook(device, authoritative);
        if (authoritative) {
            g_createVSHookInstalled.store(vertexHooked, std::memory_order_release);
            g_createPSHookInstalled.store(pixelHooked, std::memory_order_release);
        }

        // RendererData/Present publishes the authoritative device/context on
        // the render thread. This callback may run on an auxiliary device-
        // creation thread, so it deliberately never mutates the shared raw
        // renderer pointers.
        SPDLOG_INFO(
            "[CloudShadows] Shader capture armed on created D3D11 device {} "
            "(immediateContext={})",
            static_cast<void*>(device),
            static_cast<void*>(immediateContext));

        // Patching initializes from the render/F4SE lifecycle path. Keeping it
        // off detached threads makes device teardown and shader-map lifetime
        // deterministic; all pre-init bytecode remains available for rematch.
    }

    HRESULT WINAPI hk_D3D11CreateDeviceAndSwapChain(
        IDXGIAdapter* pAdapter, D3D_DRIVER_TYPE DriverType, HMODULE Software,
        UINT Flags, const D3D_FEATURE_LEVEL* pFeatureLevels, UINT FeatureLevels,
        UINT SDKVersion, const DXGI_SWAP_CHAIN_DESC* pSwapChainDesc,
        IDXGISwapChain** ppSwapChain, ID3D11Device** ppDevice,
        D3D_FEATURE_LEVEL* pFeatureLevel, ID3D11DeviceContext** ppImmediateContext)
    {
        SPDLOG_INFO("[CloudShadows] hk_D3D11CreateDeviceAndSwapChain ENTRY ppDevice={} vsInstalled={} psInstalled={}",
            (void*)ppDevice,
            g_createVSHookInstalled.load(std::memory_order_acquire),
            g_createPSHookInstalled.load(std::memory_order_acquire));

        const ScopedDeviceCreation creation;
        HRESULT ret = s_origCreateDeviceAndSwapChain(
            pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels,
            SDKVersion, pSwapChainDesc, ppSwapChain, ppDevice, pFeatureLevel,
            ppImmediateContext);

        SPDLOG_INFO("[CloudShadows] hk_D3D11CreateDeviceAndSwapChain RETURN hr=0x{:08X} device={} ctx={} swap={}",
            (uint32_t)ret,
            (void*)(ppDevice ? *ppDevice : nullptr),
            (void*)(ppImmediateContext ? *ppImmediateContext : nullptr),
            (void*)(ppSwapChain ? *ppSwapChain : nullptr));

        if (SUCCEEDED(ret)) {
            try {
                // Decided before arming capture: the game's shaders follow
                // immediately, before RendererData publishes the device.
                NoteGameFacingD3D11Device(
                    ppDevice ? *ppDevice : nullptr,
                    creation.outermost && ppSwapChain && *ppSwapChain,
                    "CreateDeviceAndSwapChain");
                CaptureCreatedD3DObjects(
                    ppDevice ? *ppDevice : nullptr,
                    ppImmediateContext ? *ppImmediateContext : nullptr);

                // Install Present on the *real* swap chain the game actually
                // renders through. F4SE-message-time installation would hook a
                // stale first swap chain; the game may create a second
                // swap chain (different vtable) and render through that.
                if (ppSwapChain && *ppSwapChain)
                    InstallPresentHook(
                        *ppSwapChain, "CreateDeviceAndSwapChain", false);
            } catch (...) {
                LogHookException("D3D11CreateDeviceAndSwapChain observer");
            }
        }
        return ret;
    }

    // Secondary hook on D3D11CreateDevice (no swapchain variant). Some code
    // paths call this overload instead.
    using PFN_D3D11CreateDevice = HRESULT(WINAPI*)(
        IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*,
        UINT, UINT, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);

    static PFN_D3D11CreateDevice s_origCreateDevice = nullptr;

    HRESULT WINAPI hk_D3D11CreateDevice(
        IDXGIAdapter* pAdapter, D3D_DRIVER_TYPE DriverType, HMODULE Software,
        UINT Flags, const D3D_FEATURE_LEVEL* pFeatureLevels, UINT FeatureLevels,
        UINT SDKVersion, ID3D11Device** ppDevice,
        D3D_FEATURE_LEVEL* pFeatureLevel, ID3D11DeviceContext** ppImmediateContext)
    {
        SPDLOG_INFO("[CloudShadows] hk_D3D11CreateDevice ENTRY ppDevice={} vsInstalled={} psInstalled={}",
            (void*)ppDevice,
            g_createVSHookInstalled.load(std::memory_order_acquire),
            g_createPSHookInstalled.load(std::memory_order_acquire));

        [[maybe_unused]] const ScopedDeviceCreation creation;
        HRESULT ret = s_origCreateDevice(
            pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels,
            SDKVersion, ppDevice, pFeatureLevel, ppImmediateContext);

        if (SUCCEEDED(ret)) {
            try {
                CaptureCreatedD3DObjects(
                    ppDevice ? *ppDevice : nullptr,
                    ppImmediateContext ? *ppImmediateContext : nullptr);
            } catch (...) {
                LogHookException("D3D11CreateDevice observer");
            }
        }
        return ret;
    }

    [[nodiscard]] bool InstallD3DCreateDeviceHook() noexcept
    {
        HMODULE d3d11 = GetModuleHandleA("d3d11.dll");
        if (!d3d11) {
            d3d11 = LoadLibraryA("d3d11.dll");
        }
        if (!d3d11) {
            SPDLOG_ERROR("[CloudShadows] Failed to load d3d11.dll");
            SetHookAvailable(
                FO4CloudShadowsMenuBridge::kCreateDeviceHookUnavailable,
                false);
            return false;
        }
        auto proc = reinterpret_cast<PFN_D3D11CreateDeviceAndSwapChain>(
            GetProcAddress(d3d11, "D3D11CreateDeviceAndSwapChain"));
        if (!proc) {
            SPDLOG_ERROR("[CloudShadows] GetProcAddress(D3D11CreateDeviceAndSwapChain) failed");
            SetHookAvailable(
                FO4CloudShadowsMenuBridge::kCreateDeviceHookUnavailable,
                false);
            return false;
        }
        s_origCreateDeviceAndSwapChain = proc;

        auto procCd = reinterpret_cast<PFN_D3D11CreateDevice>(
            GetProcAddress(d3d11, "D3D11CreateDevice"));
        if (!procCd) {
            SPDLOG_ERROR("[CloudShadows] GetProcAddress(D3D11CreateDevice) failed");
            SetHookAvailable(
                FO4CloudShadowsMenuBridge::kCreateDeviceHookUnavailable,
                false);
            return false;
        }
        s_origCreateDevice = procCd;

        const LONG err = CommitDetourTransaction({
            { reinterpret_cast<PVOID*>(&s_origCreateDeviceAndSwapChain),
              reinterpret_cast<PVOID>(&hk_D3D11CreateDeviceAndSwapChain) },
            { reinterpret_cast<PVOID*>(&s_origCreateDevice),
              reinterpret_cast<PVOID>(&hk_D3D11CreateDevice) } });
        if (err != NO_ERROR) {
            SPDLOG_ERROR("[CloudShadows] DetourAttach D3D11 create-device failed: {}", err);
            SetHookAvailable(
                FO4CloudShadowsMenuBridge::kCreateDeviceHookUnavailable,
                false);
            return false;
        }
        SetHookAvailable(
            FO4CloudShadowsMenuBridge::kCreateDeviceHookUnavailable, true);
        s_createDeviceHooksInstalled.store(true, std::memory_order_release);
        SPDLOG_INFO("[CloudShadows] D3D11CreateDevice[AndSwapChain] detours installed (swapchain={}, direct={})",
            (void*)proc, (void*)procCd);
        return true;
    }

    [[nodiscard]] bool UninstallD3DCreateDeviceHook() noexcept
    {
        if (!s_createDeviceHooksInstalled.load(std::memory_order_acquire))
            return true;
        const LONG err = CommitDetourTransaction({
            { reinterpret_cast<PVOID*>(&s_origCreateDeviceAndSwapChain),
              reinterpret_cast<PVOID>(&hk_D3D11CreateDeviceAndSwapChain) },
            { reinterpret_cast<PVOID*>(&s_origCreateDevice),
              reinterpret_cast<PVOID>(&hk_D3D11CreateDevice) } }, true);
        if (err != NO_ERROR) {
            SPDLOG_CRITICAL(
                "[CloudShadows] Unable to roll back D3D11 create-device "
                "detours after load failure: {}", err);
            return false;
        }
        s_createDeviceHooksInstalled.store(false, std::memory_order_release);
        SetHookAvailable(
            FO4CloudShadowsMenuBridge::kCreateDeviceHookUnavailable, false);
        return true;
    }

    // Drive DFLight patcher initialization from F4SE lifecycle messages.
    // Device-level hooks are installed from the intercepted D3D11 creation
    // exports before the target creates its stock pixel shaders.
    void TryInstallHooks()
    {
        (void)FO4CS::GodraysIntegration::TryInstall(
            FO4CS::RuntimeAPI::GetSingleton().Target());
        if (!CloudShadows::g_dfLightPatcher.IsInitialized()) {
            CloudShadows::InitializeDFLightPatcher();
        }
    }

    void TryInstallReflectionGuard() noexcept
    {
        std::lock_guard transactionLock(FO4CS::DetourTransaction::Mutex());
        (void)FO4CS::WaterReflectionGuard::Install();
    }

    void FO4CS_F4SEAPI OnMessage(FO4CS::F4SECompat::Message* a_msg)
    {
        if (!a_msg)
            return;
        SPDLOG_INFO("[CloudShadows] Message received: type={}", (int)a_msg->type);
        // The timed capture watcher needs the actual load boundary, not the
        // next periodic render-log flush. Only lifecycle events flush here.
        if (a_msg->type == FO4CS::F4SECompat::kPreLoadGame ||
            a_msg->type == FO4CS::F4SECompat::kPostLoadGame) {
            if (auto* logger = spdlog::default_logger_raw()) logger->flush();
        }

        switch (a_msg->type) {
        case FO4CS::F4SECompat::kPostPostLoad:
            SPDLOG_INFO("[CloudShadows] kPostPostLoad - trying hooks");
            if (IsCommunityShadersModule(GetModuleHandleW(L"FO4CommunityShaders.dll")))
                SPDLOG_INFO("[Compatibility] FO4CommunityShaders.dll detected; audited sky capture and reflected direct-sun adapter enabled");
			{
			FO4CS::MenuFrameworkPage::Install();
			TryInstallReflectionGuard();
			bool hostActivationPending = false;
			if (GetModuleHandleW(L"RealisticReflections.dll")) {
				using namespace FO4CloudShadowsMenuBridge;
				HandshakeV1 handshake{
					.structSize = sizeof(HandshakeV1),
					.magic = kHandshakeMagic,
					.requestedAbiVersion = kAbiVersion,
					.hostCapabilities = 0u,
					.api = &g_menuBridgeApi,
				};
				auto messaging =
					FO4CS::RuntimeAPI::GetSingleton().Messaging();
				const bool delivered = messaging && messaging.Dispatch(
					kHandshakeMessage, &handshake, sizeof(handshake),
					"RealisticReflections");
				const bool accepted = delivered &&
					(handshake.hostCapabilities & kRequiredHostCapabilities) ==
						kRequiredHostCapabilities &&
					Overlay::IsExternalHostActive();
				if (accepted) {
					SPDLOG_INFO(
						"[CloudShadows][MenuBridge] Realistic Reflections accepted ABI {} "
						"and owns the unified F11 menu",
						kAbiVersion);
				} else if (delivered &&
					(handshake.hostCapabilities & kHostActivationPending) != 0u) {
					hostActivationPending = true;
					SPDLOG_INFO(
						"[CloudShadows][MenuBridge] Realistic Reflections validated ABI {}; "
						"standalone ownership retained until its render-thread menu is ready",
						kAbiVersion);
				} else {
					SPDLOG_WARN(
						"[CloudShadows][MenuBridge] RealisticReflections.dll is present "
						"but did not accept ABI {}; retaining the standalone menu",
						kAbiVersion);
				}
			}
			if (hostActivationPending) {
				SPDLOG_INFO(
					"[CloudShadows][MenuBridge] deferring standalone BeginTechnique "
					"until kInputLoaded while the compatible host finishes hook setup");
			} else {
				TryInstallBeginTechniqueHook();
			}
            // The world-tile path captures live t0/t1/b2 directly from the
            // successful Sky draw. The old raw-address weather/texture hooks
            // are intentionally not installed; they are unnecessary and were
            // a source of unsafe cross-thread raw-SRV publication.
            TryInstallHooks();
			}
            break;
        case FO4CS::F4SECompat::kInputLoaded:
        case FO4CS::F4SECompat::kGameDataReady:
			TryInstallBeginTechniqueHook();
            TryInstallHooks();
            break;
        case FO4CS::F4SECompat::kPreLoadGame:
            CloudShadows::RequestWorldCloudReset();
            TryInstallHooks();
            break;
        case FO4CS::F4SECompat::kPostLoadGame:
        case FO4CS::F4SECompat::kNewGame:
            CloudShadows::RequestWorldCloudReset();
            TryInstallHooks();
            break;
        default:
            break;
        }
	}
}

extern "C" DLLEXPORT bool FO4CS_F4SEAPI F4SEPlugin_Load(
    const void* rawF4SEInterface)
{
    auto& runtime = FO4CS::RuntimeAPI::GetSingleton();
    if (!runtime.Initialize(rawF4SEInterface)) {
        const auto detail = runtime.LastError();
        OutputDebugStringA("FO4CloudShadows: runtime initialization rejected: ");
        OutputDebugStringA(detail.c_str());
        OutputDebugStringA("\n");
        return false;
    }

    const auto host = runtime.Host();
    const bool loggerReady = InitializePluginLogger(host.target);
    if (!loggerReady) {
        OutputDebugStringA(
            "FO4CloudShadows: file logger initialization failed\n");
    }
    SPDLOG_INFO(
        "FO4CloudShadows v{} build={} loading universal target {} "
        "(actual={}.{}.{}.{}, reported={}.{}.{}.{}, F4SE={}.{}.{}.{})",
        FO4CLOUDSHADOWS_VERSION_STR, FO4CS_BUILD_ID, RuntimeName(host.target),
        host.executableVersion.major, host.executableVersion.minor,
        host.executableVersion.patch, host.executableVersion.build,
        host.reportedRuntimeVersion.major, host.reportedRuntimeVersion.minor,
        host.reportedRuntimeVersion.patch, host.reportedRuntimeVersion.build,
        host.f4seVersion.major, host.f4seVersion.minor,
        host.f4seVersion.patch, host.f4seVersion.build);

    SPDLOG_INFO("[CloudShadows] {}", FO4CS::BuildFeatures::kMarker);
    SPDLOG_INFO("[CloudShadows] Built-in runtime addresses selected; Address Library is not required");
    FO4CS::McmSettings::Initialize();

    // MUTUAL EXCLUSION: CommunityShaders.dll and DynamicReflections.dll are
    // sibling CS-derived plugins that hook the SAME pipeline (DFLight/DFComposite
    // PS patching, BeginTechnique, D3D vtables). Running two at once corrupts
    // rendering (proven in-world 2026-06-20: whole scene darkened). F4SE loads
    // plugins alphabetically, so both sort before us and are already mapped if
    // active — self-disable loudly rather than fight them.
    for (const wchar_t* rival : { L"CommunityShaders.dll", L"DynamicReflections.dll" }) {
        if (GetModuleHandleW(rival)) {
            SPDLOG_ERROR("FO4CloudShadows: {} is loaded — two CS-derived plugins "
                         "corrupt the deferred pipeline. SELF-DISABLING (no hooks installed). "
                         "Deactivate the other plugin to use FO4CloudShadows.",
                std::filesystem::path(rival).string());
            return true;  // stay resident but inert
        }
    }

    // ENB draws its own cloud shadows. With them active at startup this plugin
    // stays resident but inert (no hooks, no per-frame cost) so ENB provides the
    // effect; with them disabled it runs normally and hooks ENB's Present (see
    // IsGameDirectoryGraphicsProxy). Decided once per launch from the
    // enbseries.ini ENB reads at startup (EnbCompat.h).
    if (const auto enb = FO4CS::EnbCompat::Detect(); enb.present) {
        const auto enbVersion = FO4CS::EnbCompat::VersionText(enb.version);
        auto enbConfig = FO4CS::EnbCompat::ToUtf8(enb.configPath.wstring());
        if (enbConfig.empty())
            enbConfig = "enbseries.ini";
        if (enb.cloudShadowsActive) {
            SPDLOG_INFO(
                "[CloudShadows] ENB {} detected with its cloud shadows active ({}: "
                "[GLOBAL] UseEffect and [EFFECT] EnableCloudShadows are not false). "
                "Cloud Shadows stays inactive (no hooks installed) so ENB renders the "
                "cloud shadows. Set EnableCloudShadows=false in ENB and restart the "
                "game to use this mod instead.",
                enbVersion, enbConfig);
            if (auto* logger = spdlog::default_logger_raw())
                logger->flush();
            return true;  // stay resident but inert
        }
        if (enb.cloudShadowsSettingPresent) {
            SPDLOG_INFO(
                "[CloudShadows] ENB {} detected with its cloud shadows disabled ({}); "
                "Cloud Shadows runs normally",
                enbVersion, enbConfig);
        } else {
            SPDLOG_WARN(
                "[CloudShadows] ENB {} detected, but {} does not set [EFFECT] "
                "EnableCloudShadows; Cloud Shadows runs. If ENB's own cloud shadows "
                "are also visible, set EnableCloudShadows=false there.",
                enbVersion, enbConfig);
        }
    }

    auto messaging = runtime.Messaging();
    if (!messaging) {
        SPDLOG_CRITICAL(
            "[CloudShadows] F4SE messaging interface unavailable; "
            "refusing partial hook initialization");
        return false;
    }

    // Detour d3d11.dll!D3D11CreateDeviceAndSwapChain at the function prologue
    // so the shader-creation vtable hooks are installed the instant the device
    // is created — before the game issues CreateVertexShader/CreatePixelShader.
    // We use MS Detours (prologue patch) rather than IAT patching because
    // FO4 appears to resolve this symbol in a way that bypasses Fallout4.exe's
    // IAT (GetProcAddress or a wrapper DLL).
    if (!InstallD3DCreateDeviceHook()) {
        SPDLOG_CRITICAL(
            "[CloudShadows] Required D3D11 device-creation interception is unavailable; "
            "refusing to load an inert partial plugin");
        return false;
    }

    if (!messaging.RegisterListener(&OnMessage)) {
        SPDLOG_CRITICAL(
            "[CloudShadows] F4SE messaging listener registration failed; "
            "rolling back D3D11 interception");
        if (UninstallD3DCreateDeviceHook())
            return false;
        // A failed detour rollback makes unloading unsafe because patched
        // d3d11 entry points still reference this module. Stay resident and
        // explicitly unavailable rather than returning a dangling callback.
        SPDLOG_CRITICAL(
            "[CloudShadows] Detour rollback also failed; remaining resident "
            "in hard-unavailable fail-safe state");
        SetHookAvailable(
            FO4CloudShadowsMenuBridge::kCreateDeviceHookUnavailable, false);
        return true;
    }

    // The device-creation detour precedes BSShader::LoadShaders on the exact
    // supported runtime, so no separate polling fallback is needed.

    (void)FO4CS::GodraysIntegration::TryInstall(host.target);

#if FO4CS_ENABLE_DEVELOPER_TOOLS
    SPDLOG_INFO("[CloudShadows][FPS] Manual FPS logger v1 available in flat: "
                "F10 toggles shadows and arms 10s ON/OFF averages after 3s settling");
#endif
    SPDLOG_INFO("[CloudShadows] Plugin load complete");
    return true;
}

extern "C" DLLEXPORT constinit FO4CS::F4SECompat::PluginVersionData
F4SEPlugin_Version = []() constexpr {
    FO4CS::F4SECompat::PluginVersionData v{};
    v.SetPluginName("FO4CloudShadows");
    v.SetPluginVersion({ 1, 3, 1, 0 });
    v.UsesSignatureScanning(false);
    // F4SE checks for an installed database when these bits are set, before
    // calling Load. Built-in addresses use the explicit version list below.
    v.UsesAddressLibraryNG(false);
    v.UsesAddressLibraryAE(false);
    v.HasNoStructureUse(false);
    v.IsLayoutDependentNG(true);
    v.IsLayoutDependentAE(true);
    v.SetCompatibleVersions({
        FO4CS::F4SECompat::kLegacyRuntime,
        FO4CS::F4SECompat::kNGRuntime,
        FO4CS::F4SECompat::kAE221Runtime,
        FO4CS::F4SECompat::kAERuntime,
        FO4CS::F4SECompat::kVRRuntime,
        // Official F4SEVR 0.6.21 reports this proxy. Query/Load still prove
        // the actual main image is exactly Fallout4VR.exe 1.2.72.
        FO4CS::F4SECompat::kF4SEVRProxyRuntime
    });
    v.SetMinimumF4SEVersion(FO4CS::F4SECompat::kF4SEVR0621);
    return v;
}();

extern "C" DLLEXPORT bool FO4CS_F4SEAPI F4SEPlugin_Query(
    const void* rawF4SEInterface,
    FO4CS::F4SECompat::PluginInfo* pluginInfo)
{
    if (!rawF4SEInterface || !pluginInfo)
        return false;
    pluginInfo->infoVersion = FO4CS::F4SECompat::PluginInfo::kVersion;
    pluginInfo->name = F4SEPlugin_Version.pluginName;
    pluginInfo->version = F4SEPlugin_Version.pluginVersion;
    FO4CS::RuntimeHost host;
    std::string error;
    return FO4CS::RuntimeAPI::ProbeHost(
        rawF4SEInterface, host, error);
}
