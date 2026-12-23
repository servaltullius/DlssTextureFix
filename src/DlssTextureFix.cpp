// DlssTextureFix: stops GPU freezes caused by DLSS reading the wrong texture in D3D11.
//
// DLSS runs CUDA programs inside the game's D3D11 device. It gets textures as numbers: it
// asks NVAPI once for the number of a view and keeps it. The NVIDIA driver can give a
// living view another number (seen after ID3D11DeviceContext::CopyResource), and hands the
// old number to the next texture the game makes. From then on DLSS reads that other texture
// every frame, and the GPU faults as soon as the game destroys it (nvlddmkm 153, DXGI
// device removed, endless loading screen).
//
// The fix: before each CUDA program starts, every texture number DLSS passes is compared
// with the number its view has now, and replaced when it differs.
//
// Where the driver keeps the number inside a view is not documented. It is therefore not
// built in: it is learned in each session from the numbers NVAPI tells, and checked against
// every further one. When it cannot be learned, nothing is changed. Asking NVAPI again does
// not help: it makes a new view with a number of its own, also when it is given the old one.
#define NOMINMAX
#include <Windows.h>
#include <MinHook.h>
#include <ShlObj.h>
#include <d3d11.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

// ---------------------------------------------------------------- log

FILE* g_log = nullptr;
std::mutex g_logMutex;

void Log(const char* format, ...) {
  std::lock_guard lock(g_logMutex);
  if (!g_log) {
    return;
  }
  SYSTEMTIME t;
  GetLocalTime(&t);
  fprintf(g_log, "[%02u:%02u:%02u.%03u] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
  va_list args;
  va_start(args, format);
  vfprintf(g_log, format, args);
  va_end(args);
  fputc('\n', g_log);
  fflush(g_log);
}

// "a.b.c.d" of a loaded file, for the log. The last five digits of nvapi64.dll are the driver version.
std::string FileVersion(HMODULE module) {
  wchar_t path[MAX_PATH];
  const DWORD length = module ? GetModuleFileNameW(module, path, MAX_PATH) : 0;
  const DWORD size = length && length < MAX_PATH ? GetFileVersionInfoSizeW(path, nullptr) : 0;
  std::vector<char> data(size);
  VS_FIXEDFILEINFO* info = nullptr;
  UINT got = 0;
  if (!size || !GetFileVersionInfoW(path, 0, size, data.data()) ||
      !VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &got) || got < sizeof(*info)) {
    return "of unknown version";
  }
  char text[48];
  snprintf(text, sizeof(text), "%u.%u.%u.%u", HIWORD(info->dwFileVersionMS), LOWORD(info->dwFileVersionMS),
           HIWORD(info->dwFileVersionLS), LOWORD(info->dwFileVersionLS));
  return text;
}

// ---------------------------------------------------------------- NVAPI (nvapi.h, D3D11 CUDA functions)

struct ViewObject {
  const void* desc;
  ID3D11DeviceChild* object;
};
struct IndependentParams {
  size_t sizeIn, sizeOut;  // sizeIn is the size of the structure the caller knows
  ID3D11Device* device;
  ID3D11Resource* resource;
  int type;  // 0 surface, 1 texture, 2 sampler
  ViewObject desc;
  uint64_t handle;
};
struct MergedParams {
  size_t sizeIn, sizeOut;
  ID3D11Device* device;
  ID3D11Resource* resource;
  ViewObject texture, sampler;
  uint64_t handle;
};
using IndependentFn = int(__cdecl*)(IndependentParams*);
using MergedFn = int(__cdecl*)(MergedParams*);
using LaunchFn = int(__cdecl*)(ID3D11DeviceContext*, void*, uint32_t, uint32_t, uint32_t, const void*, uint32_t, void* const*,
                               uint32_t, void* const*, uint32_t);
constexpr uint32_t kIndependentId = 0x34D2AFA8;  // NvAPI_D3D11_GetCudaIndependentViewObject
constexpr uint32_t kMergedId = 0x5D637D8F;       // NvAPI_D3D11_GetCudaMergedTextureSamplerObject
constexpr uint32_t kLaunchId = 0x427E236D;       // NvAPI_D3D11_LaunchCubinShader

IndependentFn g_independent = nullptr;
MergedFn g_merged = nullptr;
LaunchFn g_launch = nullptr;

// A handle is the texture number in the low 20 bits, and the sampler number above it.
constexpr uint64_t kNumberMask = 0xFFFFF;

// ---------------------------------------------------------------- the number inside a view

// For memory that may be anything. Guard pages belong to somebody, so they are left alone.
bool Peek(uint64_t address, void* out, size_t size) {
  MEMORY_BASIC_INFORMATION region;
  if (!VirtualQuery(reinterpret_cast<const void*>(address), &region, sizeof(region)) || region.State != MEM_COMMIT ||
      (region.Protect & (PAGE_GUARD | PAGE_NOACCESS)) ||
      address + size > reinterpret_cast<uint64_t>(region.BaseAddress) + region.RegionSize) {
    return false;
  }
  SIZE_T got = 0;
  return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address), out, size, &got) && got == size;
}

// The driver's object behind a view, as it was when NVAPI told the number of the view. It stays the same when the number changes.
struct Anchor {
  uint32_t outer;  // where the view points to it
  uint64_t object;
  uint64_t begin;  // its first 8 bytes
};

// Reads only from the object that was there when NVAPI told the number. The view is alive.
bool ReadAnchored(const void* view, const Anchor& anchor, uint32_t inner, uint32_t& number) {
  __try {
    if (*reinterpret_cast<const uint64_t*>(static_cast<const char*>(view) + anchor.outer) != anchor.object ||
        *reinterpret_cast<const uint64_t*>(anchor.object) != anchor.begin) {
      return false;
    }
    number = *reinterpret_cast<const uint32_t*>(anchor.object + inner);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

class NumberPlace {
 public:
  explicit NumberPlace(const char* kind) : kind_(kind) {}

  // view has just got this number, and NVAPI said so. Returns what Read needs for this view later.
  std::vector<Anchor> Learn(const void* view, uint32_t number) {
    if (state_ == State::kGivenUp) {
      return {};
    }
    if (places_.empty()) {
      Search(view, number);
    }
    std::vector<Anchor> anchors;
    const size_t before = places_.size();
    std::erase_if(places_, [&](const Place& p) {
      auto anchor = std::find_if(anchors.begin(), anchors.end(), [&p](const Anchor& a) { return a.outer == p.outer; });
      if (anchor == anchors.end()) {
        Anchor a{p.outer, 0, 0};
        if (!Peek(reinterpret_cast<uint64_t>(view) + p.outer, &a.object, sizeof(a.object)) || !Peek(a.object, &a.begin, sizeof(a.begin))) {
          return true;
        }
        anchor = anchors.insert(anchors.end(), a);
      }
      uint32_t value;
      return !Peek(anchor->object + p.inner, &value, sizeof(value)) || value != number;
    });
    if (places_.empty()) {
      state_ = State::kGivenUp;
      Log("%s: the driver keeps the numbers in an unknown way; nothing will be changed", kind_);
      return {};
    }
    if (state_ == State::kReady && places_.size() != before) {
      // One of the places was wrong all the time. The others have to prove themselves again.
      state_ = State::kLearning;
      known_.clear();
      Log("%s: a possible place of the numbers was wrong; nothing is changed until the others are checked again", kind_);
    }
    known_.insert(number);
    if (state_ == State::kLearning && known_.size() >= kEnough) {
      state_ = State::kReady;
      Log("%s: checked, the number is kept at +0x%X -> +0x%X (%zu numbers agree, %zu possible places)", kind_, places_[0].outer,
          places_[0].inner, known_.size(), places_.size());
    }
    return anchors;
  }

  // More than one place can be left. Then they all have to say the same, or the number is unknown.
  bool Read(const void* view, const std::vector<Anchor>& anchors, uint32_t& number) {
    if (state_ != State::kReady) {
      return false;
    }
    number = 0;
    for (const Place& p : places_) {
      const auto anchor = std::find_if(anchors.begin(), anchors.end(), [&p](const Anchor& a) { return a.outer == p.outer; });
      uint32_t value;
      if (anchor == anchors.end() || !ReadAnchored(view, *anchor, p.inner, value) || (number && value != number)) {
        if (!unsure_) {
          unsure_ = true;
          Log("%s: the number of a view cannot be told for sure; it is not changed", kind_);
        }
        return false;
      }
      number = value;
    }
    return number && number < kNumberMask;
  }

  // For the log, once DLSS has been running for a while.
  std::string Describe() const {
    switch (state_) {
      case State::kReady:
        return "checked";
      case State::kGivenUp:
        return "not checked, this driver keeps the numbers in an unknown way";
      default:
        return "not checked yet, " + std::to_string(known_.size()) + " of " + std::to_string(kEnough) + " numbers seen";
    }
  }

 private:
  enum class State { kLearning, kReady, kGivenUp };
  struct Place {
    uint32_t outer, inner;
  };
  static constexpr uint32_t kObjectSize = 0x400, kInnerSize = 0x200, kStep = 0x40;
  static constexpr size_t kEnough = 6;  // different numbers that all have to match

  void Search(const void* view, uint32_t number) {
    const uint64_t base = reinterpret_cast<uint64_t>(view);
    for (uint32_t outer = 0; outer < kObjectSize; outer += 8) {
      uint64_t object;
      if (!Peek(base + outer, &object, sizeof(object)) || object < 0x10000 || object % 8 || object >> 47) {
        continue;
      }
      for (uint32_t part = 0; part < kInnerSize; part += kStep) {
        uint32_t words[kStep / 4];
        if (!Peek(object + part, words, sizeof(words))) {
          break;
        }
        for (uint32_t i = 0; i < std::size(words); ++i) {
          if (words[i] == number) {
            places_.push_back({outer, part + i * 4});
          }
        }
      }
    }
  }

  const char* kind_;
  State state_ = State::kLearning;
  bool unsure_ = false;
  std::vector<Place> places_;
  std::unordered_set<uint32_t> known_;
};

// ---------------------------------------------------------------- the numbers DLSS holds

struct Held {
  ID3D11DeviceChild* view;
  uint32_t device;  // its mark
  bool surface;
  std::vector<Anchor> anchors;
  uint32_t reported;  // the last number written to the log
  int reports;
};
constexpr int kMaxReports = 5, kMaxReportsInAll = 200;  // per handle and in all, so that the log stays small
std::mutex g_mutex;
std::atomic<bool> g_active = false;  // until then, and when a hook is missing, every call just passes
std::atomic<bool> g_ending = false;  // the process ends
// These three are never destroyed: views can die after this DLL has said goodbye.
// By handle, as DLSS passes it. Two living views can only share a handle when one has an old
// number. That was never seen, because NVAPI gives every merged handle a sampler number of its
// own. Which of the two DLSS means is unknown then, so such a handle is not changed.
auto& g_held = *new std::unordered_multimap<uint64_t, Held>;
auto& g_noted = *new std::unordered_set<const void*>;   // the views that will tell when they die
auto& g_untracked = *new std::unordered_set<uint64_t>;  // handles of views that will not: never changed
bool g_ambiguous = false;
NumberPlace g_texturePlace("textures"), g_surfacePlace("surfaces");
uint64_t g_corrected = 0;
uint32_t g_launches = 0;
int g_reports = 0;
constexpr uint32_t kReportAt = 1000;  // launches; about a second of play

// One line that says whether the fix can work here. caller is an address in the DLL that runs the programs.
void ReportState(const void* caller, uint32_t device) {
  HMODULE module = nullptr;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                     static_cast<const wchar_t*>(caller), &module);
  if (g_held.empty()) {
    Log("DLSS %s is running, but asks for its textures in a way this version does not know: nothing will be changed",
        FileVersion(module).c_str());
  } else if (!device) {
    Log("DLSS %s is running on another device than its textures: nothing will be changed", FileVersion(module).c_str());
  } else {
    Log("DLSS %s is running with %zu textures and surfaces; textures: %s", FileVersion(module).c_str(), g_held.size(),
        g_texturePlace.Describe().c_str());
  }
}

void ForgetView(const void* view) {
  if (g_ending) {
    return;  // a thread that was ended can still hold the lock
  }
  std::lock_guard lock(g_mutex);
  g_noted.erase(view);
  std::erase_if(g_held, [view](const auto& entry) { return entry.second.view == view; });
}

// {C5B8A3F6-0B0E-4B57-9B9C-5D1C6C0A7E41}
constexpr GUID kNoteGuid = {0xC5B8A3F6, 0x0B0E, 0x4B57, {0x9B, 0x9C, 0x5D, 0x1C, 0x6C, 0x0A, 0x7E, 0x41}};

// D3D11 releases this together with the view it is attached to.
class DeathNote final : public IUnknown {
 public:
  explicit DeathNote(const void* view) : view_(view) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
    if (!out) {
      return E_POINTER;
    }
    *out = iid == __uuidof(IUnknown) ? this : nullptr;
    return *out ? (AddRef(), S_OK) : E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG left = --references_;
    if (!left) {
      ForgetView(view_);
      delete this;
    }
    return left;
  }

 private:
  ~DeathNote() = default;
  std::atomic<ULONG> references_{1};
  const void* view_;
};

// Without a note the view could die unseen. Not called under the lock: a note that is replaced asks for it.
bool AttachNote(ID3D11DeviceChild* view) {
  {
    std::lock_guard lock(g_mutex);
    if (g_noted.contains(view)) {
      return true;
    }
  }
  auto* const note = new DeathNote(view);
  const bool attached = SUCCEEDED(view->SetPrivateDataInterface(kNoteGuid, note));
  if (attached) {
    std::lock_guard lock(g_mutex);
    g_noted.insert(view);
  }
  note->Release();
  return attached;
}

// {0E6C2B57-6E0B-4C0C-8B59-3B7F3B1C9A02}
constexpr GUID kMarkGuid = {0x0E6C2B57, 0x6E0B, 0x4C0C, {0x8B, 0x59, 0x3B, 0x7F, 0x3B, 0x1C, 0x9A, 0x02}};

// The mark of the device that made child, 0 when it has none. Mods can put an object of their own
// in front of the device, so its address does not tell which one it is, but such objects pass the
// private data on.
uint32_t DeviceOf(ID3D11DeviceChild* child, bool leaveMark) {
  static std::atomic<uint32_t> last = 0;
  ID3D11Device* device = nullptr;
  child->GetDevice(&device);
  if (!device) {
    return 0;
  }
  uint32_t mark = 0;
  UINT size = sizeof(mark);
  if (FAILED(device->GetPrivateData(kMarkGuid, &size, &mark)) || size != sizeof(mark)) {
    mark = leaveMark ? ++last : 0;
    if (mark && FAILED(device->SetPrivateData(kMarkGuid, sizeof(mark), &mark))) {
      mark = 0;
    }
  }
  device->Release();
  return mark;
}

void Hold(ID3D11DeviceChild* view, uint64_t handle, bool surface) {
  const uint32_t number = static_cast<uint32_t>(handle & kNumberMask);
  if (!number || number == kNumberMask) {
    return;  // not the number of a texture
  }
  const uint32_t device = view ? DeviceOf(view, true) : 0;
  const bool tracked = device && AttachNote(view);
  std::lock_guard lock(g_mutex);
  if (!tracked) {
    g_untracked.insert(handle);
    return;
  }
  Held held{view, device, surface, (surface ? g_surfacePlace : g_texturePlace).Learn(view, number), number, 0};
  const auto [first, last] = g_held.equal_range(handle);
  const auto same = std::find_if(first, last, [view](const auto& entry) { return entry.second.view == view; });
  if (same != last) {
    same->second = std::move(held);
  } else {
    g_held.emplace(handle, std::move(held));
  }
}

int __cdecl IndependentDetour(IndependentParams* params) {
  const bool known = g_active && params && params->sizeIn == sizeof(*params);
  const int status = g_independent(params);
  if (!status && known && (params->type == 0 || params->type == 1)) {
    Hold(params->desc.object, params->handle, params->type == 0);
  }
  return status;
}

int __cdecl MergedDetour(MergedParams* params) {
  const bool known = g_active && params && params->sizeIn == sizeof(*params);
  const int status = g_merged(params);
  if (!status && known) {
    Hold(params->texture.object, params->handle, false);
  }
  return status;
}

int __cdecl LaunchDetour(ID3D11DeviceContext* context, void* shader, uint32_t x, uint32_t y, uint32_t z, const void* params,
                         uint32_t size, void* const* reads, uint32_t readCount, void* const* writes, uint32_t writeCount) {
  std::vector<uint64_t> corrected;
  if (g_active && context && params) {
    const uint32_t device = DeviceOf(context, false);
    std::lock_guard lock(g_mutex);
    if (g_launches < kReportAt && ++g_launches == kReportAt) {
      ReportState(_ReturnAddress(), device);
    }
    for (uint32_t at = 0; device && at + 8 <= size; at += 8) {
      uint64_t handle;
      memcpy(&handle, static_cast<const char*>(params) + at, sizeof(handle));
      // The numbers of another device mean something else here.
      const auto here = [device](const auto& entry) { return entry.second.device == device; };
      const auto [first, last] = g_held.equal_range(handle);
      const auto found = std::find_if(first, last, here);
      if (found == last) {
        continue;
      }
      Held& held = found->second;
      uint32_t number;
      if (!(held.surface ? g_surfacePlace : g_texturePlace).Read(held.view, held.anchors, number) || number == (handle & kNumberMask)) {
        continue;
      }
      if (std::find_if(std::next(found), last, here) != last || g_untracked.contains(handle)) {
        if (!g_ambiguous) {
          g_ambiguous = true;
          Log("0x%llX may belong to more than one view: NOT corrected", handle);
        }
        continue;
      }
      // Without a sampler it is a plain number, which can also be a size: only watched.
      const bool plain = handle <= kNumberMask;
      if (held.reported != number && held.reports < kMaxReports && g_reports < kMaxReportsInAll) {
        held.reported = number;
        ++held.reports;
        Log("%s 0x%llX is number 0x%X now, not 0x%llX: %s", held.surface ? "surface" : "texture", handle, number,
            handle & kNumberMask, plain ? "NOT corrected" : "corrected from here on");
        if (++g_reports == kMaxReportsInAll) {
          Log("further numbers are handled in the same way, without a line here");
        }
      }
      if (plain) {
        continue;
      }
      if (corrected.empty()) {
        corrected.resize((size + 7) / 8);
        memcpy(corrected.data(), params, size);
      }
      corrected[at / 8] = (handle & ~kNumberMask) | number;
      ++g_corrected;
    }
  }
  return g_launch(context, shader, x, y, z, corrected.empty() ? params : corrected.data(), size, reads, readCount, writes,
                  writeCount);
}

template <class Fn>
bool Hook(void* target, Fn detour, Fn& original, const char* name) {
  MH_STATUS status = target ? MH_CreateHook(target, reinterpret_cast<void*>(detour), reinterpret_cast<void**>(&original))
                            : MH_ERROR_FUNCTION_NOT_FOUND;
  if (status == MH_OK) {
    status = MH_QueueEnableHook(target);
  }
  if (status != MH_OK) {
    Log("%s cannot be hooked: %s", name, MH_StatusToString(status));
  }
  return status == MH_OK;
}

}  // namespace

// query is nvapi_QueryInterface; the test passes its own. Must run before DLSS starts.
extern "C" __declspec(dllexport) bool DlssTextureFix_Start(const wchar_t* logFile, void*(__cdecl* query)(uint32_t)) {
  g_log = *logFile ? _wfsopen(logFile, L"w", _SH_DENYWR) : nullptr;
  Log("DlssTextureFix 1.0.0");
  if (!query) {
    const HMODULE nvapi = LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    query = nvapi ? reinterpret_cast<void*(__cdecl*)(uint32_t)>(GetProcAddress(nvapi, "nvapi_QueryInterface")) : nullptr;
    if (!query) {
      Log("no NVIDIA driver here: nothing to do");
      return false;
    }
    Log("NVIDIA driver files %s", FileVersion(nvapi).c_str());
  }
  if (const MH_STATUS status = MH_Initialize(); status != MH_OK) {
    Log("MinHook cannot start: %s", MH_StatusToString(status));
    return false;
  }
  // All or nothing: half of the hooks would correct nothing. A hook that is already in place then
  // stays and passes every call on. Taking it out could pull the code away under another thread.
  if (!Hook(query(kIndependentId), &IndependentDetour, g_independent, "GetCudaIndependentViewObject") ||
      !Hook(query(kMergedId), &MergedDetour, g_merged, "GetCudaMergedTextureSamplerObject") ||
      !Hook(query(kLaunchId), &LaunchDetour, g_launch, "LaunchCubinShader") || MH_ApplyQueued() != MH_OK) {
    Log("not active");
    return false;
  }
  g_active = true;
  Log("active");
  return true;
}

extern "C" __declspec(dllexport) uint64_t DlssTextureFix_Corrected() {
  std::lock_guard lock(g_mutex);
  return g_corrected;
}

// ---------------------------------------------------------------- SKSE

// Layouts from skse64/PluginAPI.h.
constexpr uint32_t kPluginVersion = 0x01000000;
struct PluginVersionData {
  uint32_t dataVersion;
  uint32_t pluginVersion;
  char pluginName[256];
  char author[256];
  char supportEmail[252];
  uint32_t versionIndependenceEx;
  uint32_t versionIndependence;
  uint32_t compatibleVersions[16];
  uint32_t seVersionRequired;
};

// No code, address or structure of the game is used, so every game version is fine:
// kVersionIndependentEx_NoStructUse, and kVersionIndependent_Signatures ("no hardcoded addresses").
extern "C" __declspec(dllexport) constinit PluginVersionData SKSEPlugin_Version = {
    1, kPluginVersion, "DlssTextureFix", "serval", "", 1 << 0, 1 << 1, {}, 0};

struct SkseInterface {
  uint32_t skseVersion;
  uint32_t runtimeVersion;
  uint32_t editorVersion;
  uint32_t isEditor;
};

struct PluginInfo {
  uint32_t infoVersion;
  const char* name;
  uint32_t version;
};

// SKSE for Skyrim 1.5.97 and SKSEVR ask this instead of reading SKSEPlugin_Version.
extern "C" __declspec(dllexport) bool SKSEPlugin_Query(const SkseInterface* skse, PluginInfo* info) {
  info->infoVersion = 1;
  info->name = SKSEPlugin_Version.pluginName;
  info->version = kPluginVersion;
  return !skse->isEditor;
}

// The folder under "My Games" where SKSE itself keeps its log (skse64_common/skse_version.h).
extern "C" __declspec(dllexport) const wchar_t* DlssTextureFix_GameFolder(uint32_t runtimeVersion) {
  if (runtimeVersion >> 4 == 0x010400F) {  // 1.4.15
    return L"Skyrim VR";
  }
  switch (runtimeVersion & 0xF) {
    case 1:
      return L"Skyrim Special Edition GOG";
    case 2:
      return L"Skyrim Special Edition EPIC";
    default:
      return L"Skyrim Special Edition";
  }
}

extern "C" __declspec(dllexport) bool SKSEPlugin_Load(const SkseInterface* skse) {
  if (skse->isEditor) {
    return false;
  }
  std::wstring file;
  PWSTR documents = nullptr;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &documents))) {
    file = std::wstring(documents) + L"\\My Games\\" + DlssTextureFix_GameFolder(skse->runtimeVersion) + L"\\SKSE";
    SHCreateDirectoryExW(nullptr, file.c_str(), nullptr);
    file += L"\\DlssTextureFix.log";
  }
  CoTaskMemFree(documents);
  // Without a log, without an NVIDIA driver, or with an unknown one, the game simply goes on.
  DlssTextureFix_Start(file.c_str(), nullptr);
  return true;
}

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, void*) {
  if (reason == DLL_PROCESS_DETACH) {
    g_ending = true;
    g_active = false;
  }
  return TRUE;
}
