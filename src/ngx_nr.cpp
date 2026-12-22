#include "ngx_nr.hpp"

#include <Windows.h>
#include <cstring>
#include <cwctype>
#include <algorithm>
#include <filesystem>
#include <format>
#include <mutex>
#include <vector>

#include "dx12_util.hpp"
#include "log.hpp"

namespace qcn::ngx {
namespace {

using InitExtFn = NVSDK_NGX_Result(NVSDK_CONV*)(unsigned long long, const wchar_t*, ID3D12Device*,
                                                NVSDK_NGX_Version, const NVSDK_NGX_Parameter*);
using CreateFn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature,
                                               NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
using EvaluateFn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*,
                                                 const NVSDK_NGX_Parameter*, PFN_NVSDK_NGX_ProgressCallback);
using ReleaseFn = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Handle*);
using AllocateFn = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter**);
using DestroyFn = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter*);
using GetModuleFileNameWFn = DWORD(WINAPI*)(HMODULE, LPWSTR, DWORD);

// Matches RenoDX FUN_1800eb580 / nvngx_dlssnr.dll 310.9.16.0 init contract.
constexpr unsigned long long kAppId = 0x876232cULL;
constexpr NVSDK_NGX_Version kInitApiVersion = static_cast<NVSDK_NGX_Version>(0x15);

std::mutex g_mutex;
State g_state = State::Unloaded;
std::string g_failure;
HMODULE g_self = nullptr;
HMODULE g_runtime = nullptr;
ID3D12Device* g_bound_device = nullptr;

InitExtFn g_init_ext = nullptr;
CreateFn g_create = nullptr;
EvaluateFn g_evaluate = nullptr;
ReleaseFn g_release = nullptr;
AllocateFn g_allocate = nullptr;
DestroyFn g_destroy = nullptr;
GetModuleFileNameWFn g_real_get_module_filename = nullptr;

DWORD WINAPI IdentityGetModuleFileNameW(HMODULE module, LPWSTR filename, DWORD size) {
  if (module == g_self && filename != nullptr && size > 9) {
    wcscpy_s(filename, size, L"nvngx.dll");
    return 9;
  }
  return (g_real_get_module_filename ? g_real_get_module_filename : &GetModuleFileNameW)(module, filename, size);
}

void** FindImport(HMODULE module, const char* function) {
  auto* base = reinterpret_cast<BYTE*>(module);
  auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
  auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
  const IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
  if (dir.VirtualAddress == 0) return nullptr;
  for (auto* desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); desc->Name != 0; ++desc) {
    auto* names = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + (desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk));
    auto* slots = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + desc->FirstThunk);
    for (; names->u1.AddressOfData != 0; ++names, ++slots) {
      if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) continue;
      auto* by_name = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
      if (std::strcmp(reinterpret_cast<const char*>(by_name->Name), function) == 0) {
        return reinterpret_cast<void**>(&slots->u1.Function);
      }
    }
  }
  return nullptr;
}

bool WriteSlot(void** slot, void* value) {
  DWORD old = 0;
  if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) return false;
  *slot = value;
  VirtualProtect(slot, sizeof(void*), old, &old);
  return true;
}

std::wstring LowerW(std::wstring w) {
  std::transform(w.begin(), w.end(), w.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
  return w;
}

bool IsDriverCorePath(const std::wstring& path) {
  const std::wstring l = LowerW(path);
  return l.find(L"\\driverstore\\") != std::wstring::npos || l.find(L"\\system32\\") != std::wstring::npos;
}

std::filesystem::path ModuleDir(HMODULE m) {
  wchar_t p[MAX_PATH] = {};
  GetModuleFileNameW(m, p, MAX_PATH);
  return std::filesystem::path(p).parent_path();
}

std::string Narrow(const std::wstring& w) {
  if (w.empty()) return {};
  std::string s(w.size() * 3 + 1, '\0');
  const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), static_cast<int>(s.size()), nullptr, nullptr);
  s.resize(n > 0 ? n - 1 : 0);
  return s;
}

HMODULE LoadLibrarySeh(const wchar_t* path, DWORD* out_code) {
  HMODULE mod = nullptr;
  *out_code = 0;
  __try {
    mod = LoadLibraryW(path);
  } __except ((*out_code = GetExceptionCode()), EXCEPTION_EXECUTE_HANDLER) {
    mod = nullptr;
  }
  return mod;
}

void Fail(std::string why) {
  g_failure = std::move(why);
  g_state = State::Failed;
  log::Errorf("NGX NR unavailable: {}", g_failure);
}

bool LoadLocked() {
  if (g_state == State::Loaded || g_state == State::Bound) return true;
  if (g_state == State::Failed) return false;

  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                     reinterpret_cast<LPCWSTR>(&IdentityGetModuleFileNameW), &g_self);

  std::filesystem::path dll_path;
  for (const auto& dir : {ModuleDir(nullptr), ModuleDir(g_self)}) {
    if (std::filesystem::exists(dir / L"nvngx_dlssnr.dll")) {
      dll_path = dir / L"nvngx_dlssnr.dll";
      break;
    }
  }
  if (dll_path.empty()) {
    Fail("nvngx_dlssnr.dll not found beside executable or addon");
    return false;
  }

  DWORD seh = 0;
  g_runtime = LoadLibrarySeh(dll_path.c_str(), &seh);
  if (seh != 0 || g_runtime == nullptr) {
    Fail(std::format("failed to load {} (seh={:#x}, err={})", Narrow(dll_path.wstring()), seh, GetLastError()));
    return false;
  }

  g_init_ext = reinterpret_cast<InitExtFn>(GetProcAddress(g_runtime, "NVSDK_NGX_D3D12_Init_Ext"));
  g_create = reinterpret_cast<CreateFn>(GetProcAddress(g_runtime, "NVSDK_NGX_D3D12_CreateFeature"));
  g_evaluate = reinterpret_cast<EvaluateFn>(GetProcAddress(g_runtime, "NVSDK_NGX_D3D12_EvaluateFeature"));
  g_release = reinterpret_cast<ReleaseFn>(GetProcAddress(g_runtime, "NVSDK_NGX_D3D12_ReleaseFeature"));
  if (!g_init_ext || !g_create || !g_evaluate || !g_release) {
    Fail("nvngx_dlssnr.dll missing required D3D12 exports");
    return false;
  }

  void** slot = FindImport(g_runtime, "GetModuleFileNameW");
  if (!slot) {
    Fail("nvngx_dlssnr.dll missing GetModuleFileNameW import slot");
    return false;
  }
  g_real_get_module_filename = reinterpret_cast<GetModuleFileNameWFn>(*slot);
  if (!WriteSlot(slot, reinterpret_cast<void*>(&IdentityGetModuleFileNameW))) {
    Fail("failed to patch nvngx_dlssnr.dll caller identity slot");
    return false;
  }

  for (const wchar_t* name : {L"_nvngx.dll", L"nvngx.dll"}) {
    HMODULE m = GetModuleHandleW(name);
    if (!m) continue;
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(m, path, MAX_PATH);
    if (!IsDriverCorePath(path)) continue;
    auto a = reinterpret_cast<AllocateFn>(GetProcAddress(m, "NVSDK_NGX_D3D12_AllocateParameters"));
    auto d = reinterpret_cast<DestroyFn>(GetProcAddress(m, "NVSDK_NGX_D3D12_DestroyParameters"));
    if (a && d) {
      g_allocate = a;
      g_destroy = d;
      log::Infof("using driver NGX parameter provider: {}", Narrow(path));
      break;
    }
  }
  if (!g_allocate || !g_destroy) {
    wchar_t windir[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"WINDIR", windir, MAX_PATH) > 0) {
      struct Cand { std::filesystem::path p; std::filesystem::file_time_type t{}; };
      std::vector<Cand> cands;
      std::error_code ec;
      const auto base = std::filesystem::path(windir) / L"System32" / L"DriverStore" / L"FileRepository";
      for (const auto& e : std::filesystem::directory_iterator(base, ec)) {
        if (ec || !e.is_directory()) continue;
        if (LowerW(e.path().filename().wstring()).rfind(L"nv_dispi.inf_amd64_", 0) != 0) continue;
        for (const wchar_t* dll : {L"_nvngx.dll", L"nvngx.dll"}) {
          const auto f = e.path() / dll;
          std::error_code fec;
          if (!std::filesystem::exists(f, fec) || fec) continue;
          cands.push_back({f, std::filesystem::last_write_time(f, fec)});
        }
      }
      std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) { return a.t > b.t; });
      for (const auto& c : cands) {
        HMODULE core = LoadLibraryW(c.p.c_str());
        if (!core) continue;
        auto a = reinterpret_cast<AllocateFn>(GetProcAddress(core, "NVSDK_NGX_D3D12_AllocateParameters"));
        auto d = reinterpret_cast<DestroyFn>(GetProcAddress(core, "NVSDK_NGX_D3D12_DestroyParameters"));
        if (a && d) {
          g_allocate = a;
          g_destroy = d;
          log::Infof("force-loaded driver NGX parameter provider: {}", Narrow(c.p.wstring()));
          break;
        }
      }
    }
  }
  if (!g_allocate || !g_destroy) {
    Fail("no driver NGX parameter provider available");
    return false;
  }

  g_state = State::Loaded;
  log::Infof("loaded {}", Narrow(dll_path.wstring()));
  return true;
}

}  // namespace

bool EnsureLoadedAndBound(ID3D12Device* device) {
  if (device == nullptr) return false;
  std::scoped_lock lock(g_mutex);
  if (!LoadLocked()) return false;
  if (g_state == State::Bound && g_bound_device != nullptr) {
    return device == g_bound_device;
  }
  const std::wstring dir = ModuleDir(g_runtime).wstring();
  const NVSDK_NGX_Result r = g_init_ext(kAppId, dir.c_str(), device, kInitApiVersion, nullptr);
  if (NVSDK_NGX_FAILED(r)) {
    Fail(std::format("NVSDK_NGX_D3D12_Init_Ext failed ({:#x})", static_cast<uint32_t>(r)));
    return false;
  }
  device->AddRef();
  g_bound_device = device;
  g_state = State::Bound;
  log::Infof("NGX NR bound to device {}", log::Ptr(device));
  return true;
}

void ResetDevice(ID3D12Device* device) {
  std::scoped_lock lock(g_mutex);
  if (g_state != State::Bound || g_bound_device == nullptr) return;
  if (device != nullptr && device != g_bound_device && !dx12::VerifySameUnderlying(device, g_bound_device)) return;
  g_bound_device->Release();
  g_bound_device = nullptr;
  g_state = State::Loaded;
}

State GetState() {
  std::scoped_lock lock(g_mutex);
  return g_state;
}

const std::string& FailureReason() {
  std::scoped_lock lock(g_mutex);
  return g_failure;
}

ID3D12Device* BoundDevice() {
  std::scoped_lock lock(g_mutex);
  return g_bound_device;
}

NVSDK_NGX_Parameter* AllocateParameters() {
  NVSDK_NGX_Parameter* p = nullptr;
  if (!g_allocate || NVSDK_NGX_FAILED(g_allocate(&p))) return nullptr;
  return p;
}

void DestroyParameters(NVSDK_NGX_Parameter* params) {
  if (params && g_destroy) g_destroy(params);
}

NVSDK_NGX_Result CreateNrFeature(ID3D12GraphicsCommandList* list, NVSDK_NGX_Parameter* params, NVSDK_NGX_Handle** out_handle) {
  if (g_state != State::Bound) return NVSDK_NGX_Result_FAIL_NotInitialized;
  return g_create(list, NVSDK_NGX_Feature_Reserved18, params, out_handle);
}

NVSDK_NGX_Result EvaluateNrFeature(ID3D12GraphicsCommandList* list, const NVSDK_NGX_Handle* handle, const NVSDK_NGX_Parameter* params) {
  if (g_state != State::Bound) return NVSDK_NGX_Result_FAIL_NotInitialized;
  return g_evaluate(list, handle, params, nullptr);
}

NVSDK_NGX_Result ReleaseNrFeature(NVSDK_NGX_Handle* handle) {
  if (!handle || !g_release) return NVSDK_NGX_Result_Success;
  return g_release(handle);
}

}  // namespace qcn::ngx
