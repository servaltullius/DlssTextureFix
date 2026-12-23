// Known-answer test for DlssTextureFix, on the real NVIDIA driver.
//   fix_test renumber  the driver changes a number: the launch gets the new one, all else stays
//   fix_test unknown   the numbers cannot be found in the views: nothing is changed
//   fix_test rules     made-up views: everything that must not be changed, and what must
//   fix_test threads   many threads that come and go, with views that are born and die
//   fix_test half      a hook that cannot be set while other threads are inside the others
//   fix_test legacy    DLSS never asks for a number the fix knows: said in the log, nothing changed
//   fix_test skse      what SKSE reads: every game version is allowed, and where the log goes
//   fix_test real      the real NVAPI and the real defect: a texture that was copied into before
//                      its number was asked for gets another one at the next copy
#define NOMINMAX
#include <Windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

struct ViewObject {
  const void* desc;
  ID3D11DeviceChild* object;
};
struct IndependentParams {
  size_t sizeIn, sizeOut;
  ID3D11Device* device;
  ID3D11Resource* resource;
  int type;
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

namespace {
ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_context = nullptr;
bool g_unknown = false;
void*(__cdecl* g_nvapi)(uint32_t) = nullptr;
thread_local std::vector<uint8_t> g_received;
int g_failed = 0;

void Check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "PASS" : "FAIL", what);
  g_failed += !ok;
}

// The place on driver 621.40, for which this test was written. The fix does not know it.
uint32_t Kept(ID3D11DeviceChild* view) {
  uint64_t object = 0;
  uint32_t number = 0;
  SIZE_T got;
  ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<char*>(view) + 0x100, &object, 8, &got);
  ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<char*>(object) + 0xEC, &number, 4, &got);
  return number;
}

// Like NVAPI, but without the protection that keeps the number: so the driver changes it.
__declspec(noinline) int __cdecl FakeMerged(MergedParams* p) {
  static uint64_t sampler = 0xA0;
  ID3D11ShaderResourceView* view = nullptr;
  if (FAILED(p->device->CreateShaderResourceView(p->resource, static_cast<const D3D11_SHADER_RESOURCE_VIEW_DESC*>(p->texture.desc), &view))) {
    return -1;
  }
  p->texture.object = view;
  ++sampler;
  p->handle = sampler << 20 | (g_unknown ? (0x5A5A5 ^ static_cast<uint32_t>(sampler * 7919)) & 0xFFFFF : Kept(view));
  return 0;
}
__declspec(noinline) int __cdecl FakeIndependent(IndependentParams* p) {
  p->handle = 0x438;
  return p->type == 0 ? 0 : -1;
}
__declspec(noinline) int __cdecl FakeLaunch(ID3D11DeviceContext*, void*, uint32_t x, uint32_t y, uint32_t z, const void* params, uint32_t size,
                                            void* const*, uint32_t, void* const*, uint32_t) {
  g_received.assign(static_cast<const uint8_t*>(params), static_cast<const uint8_t*>(params) + size);
  return static_cast<int>(x + y + z);
}
void* __cdecl FakeQuery(uint32_t id) {
  switch (id) {
    case 0x34D2AFA8: return reinterpret_cast<void*>(&FakeIndependent);
    case 0x5D637D8F: return reinterpret_cast<void*>(&FakeMerged);
    case 0x427E236D: return reinterpret_cast<void*>(&FakeLaunch);
  }
  return nullptr;
}

// The real NVAPI, except that nothing is started on the GPU.
void* __cdecl RealQueryFakeLaunch(uint32_t id) { return id == 0x427E236D ? FakeQuery(id) : g_nvapi(id); }

void WaitForGpu() {
  const D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT, 0};
  ID3D11Query* query;
  g_device->CreateQuery(&qd, &query);
  g_context->End(query);
  while (g_context->GetData(query, nullptr, 0, 0) == S_FALSE) {
  }
  query->Release();
}

// Draws over the whole target; with a view, from what it shows.
void Draw(ID3D11RenderTargetView* target, ID3D11ShaderResourceView* view) {
  static ID3D11VertexShader* vs = nullptr;
  static ID3D11PixelShader *write = nullptr, *read = nullptr;
  if (!vs) {
    const char* const source =
        "Texture2D<float4> t : register(t0);\n"
        "float4 vs(uint i : SV_VertexID) : SV_Position { return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0.5, 1); }\n"
        "float4 write() : SV_Target { return 1; }\n"
        "float4 read(float4 p : SV_Position) : SV_Target { return t.Load(int3(p.xy, 0)); }\n";
    const auto compile = [&](const char* entry, const char* profile) {
      ID3DBlob* code = nullptr;
      D3DCompile(source, strlen(source), nullptr, nullptr, nullptr, entry, profile, 0, 0, &code, nullptr);
      return code;
    };
    ID3DBlob* code = compile("vs", "vs_5_0");
    g_device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &vs);
    code = compile("write", "ps_5_0");
    g_device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &write);
    code = compile("read", "ps_5_0");
    g_device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &read);
  }
  const D3D11_VIEWPORT viewport{0, 0, 1920, 1080, 0, 1};
  g_context->RSSetViewports(1, &viewport);
  g_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  g_context->VSSetShader(vs, nullptr, 0);
  g_context->PSSetShader(view ? read : write, nullptr, 0);
  g_context->PSSetShaderResources(0, 1, &view);
  g_context->OMSetRenderTargets(1, &target, nullptr);
  g_context->Draw(3, 0);
  view = nullptr;
  target = nullptr;
  g_context->PSSetShaderResources(0, 1, &view);
  g_context->OMSetRenderTargets(1, &target, nullptr);
}

ID3D11Texture2D* MakeTexture(UINT width, UINT height, UINT bind = 0) {
  const D3D11_TEXTURE2D_DESC td{width, height, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                                D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | bind, 0, 0};
  ID3D11Texture2D* texture = nullptr;
  g_device->CreateTexture2D(&td, nullptr, &texture);
  return texture;
}
// A device as the fix sees it: only its private data. With inner, it is an object that a mod put in front of a device.
struct FakeDevice {
  explicit FakeDevice(FakeDevice* realOne = nullptr) : inner(realOne) {
    std::fill(std::begin(functions), std::end(functions), reinterpret_cast<void*>(&Unexpected));
    functions[1] = functions[2] = reinterpret_cast<void*>(&Count);
    functions[34] = reinterpret_cast<void*>(&Get);
    functions[35] = reinterpret_cast<void*>(&Set);
  }
  static void Unexpected() {
    puts("FAIL an unexpected call of the device");
    ExitProcess(1);
  }
  static ULONG STDMETHODCALLTYPE Count(FakeDevice*) { return 1; }
  static HRESULT STDMETHODCALLTYPE Get(FakeDevice* self, REFGUID guid, UINT* size, void* data) {
    if (self->inner) {
      return Get(self->inner, guid, size, data);
    }
    const uint32_t value = self->mark;
    *size = value ? sizeof(value) : 0;
    memcpy(data, &value, *size);
    return value ? S_OK : DXGI_ERROR_NOT_FOUND;
  }
  static HRESULT STDMETHODCALLTYPE Set(FakeDevice* self, REFGUID, UINT, const void* data) {
    uint32_t value;
    memcpy(&value, data, sizeof(value));
    self->mark = value;
    return S_OK;
  }
  void** vtable = functions;
  FakeDevice* inner;
  std::atomic<uint32_t> mark = 0;
  void* functions[43];
};

// A view or a context as the fix sees it: an object that leads to its number, here in two places.
struct FakeView : ID3D11DeviceChild {
  FakeView(FakeDevice* owner, uint32_t number) : device(owner) { SetNumber(number); }
  void SetNumber(uint32_t number) { places[0][0x3B] = places[1][0x36] = number; }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void**) override { return E_NOINTERFACE; }
  ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
  ULONG STDMETHODCALLTYPE Release() override {  // the view dies, but its memory stays for the test
    if (IUnknown* const old = note) {
      note = nullptr;
      old->Release();
    }
    return 0;
  }
  void STDMETHODCALLTYPE GetDevice(ID3D11Device** out) override { *out = reinterpret_cast<ID3D11Device*>(device); }
  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT* size, void*) override {
    *size = note || foreign ? 8 : 0;
    return *size ? S_OK : DXGI_ERROR_NOT_FOUND;
  }
  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown* data) override {
    if (refuses) {
      return E_OUTOFMEMORY;
    }
    foreign = false;
    IUnknown* const old = note;
    note = const_cast<IUnknown*>(data);
    note->AddRef();
    if (old) {
      old->Release();
    }
    return S_OK;
  }
  ID3D11DeviceContext* AsContext() { return reinterpret_cast<ID3D11DeviceContext*>(static_cast<ID3D11DeviceChild*>(this)); }
  FakeDevice* device;
  IUnknown* note = nullptr;
  bool refuses = false, foreign = false;  // foreign: somebody else's data is there
  uint32_t (*first)[0x80] = &places[0];
  uint32_t (*second)[0x80] = &places[1];
  void* rest[0x80]{};
  uint32_t places[2][0x80]{};
};

struct Answer {  // what NVAPI will say; given to it in place of the description
  FakeView* view;
  uint64_t handle;
};
__declspec(noinline) int __cdecl RulesMerged(MergedParams* p) {
  const auto* const answer = static_cast<const Answer*>(p->texture.desc);
  p->texture.object = answer->view;
  p->handle = answer->handle;
  return 0;
}
__declspec(noinline) int __cdecl RulesIndependent(IndependentParams* p) {
  const auto* const answer = static_cast<const Answer*>(p->desc.desc);
  p->desc.object = answer->view;
  p->handle = answer->handle;
  return 0;
}
void* __cdecl RulesQuery(uint32_t id) {
  return id == 0x5D637D8F   ? reinterpret_cast<void*>(&RulesMerged)
         : id == 0x34D2AFA8 ? reinterpret_cast<void*>(&RulesIndependent)
                            : FakeQuery(id);
}
// The calls go through a table, as in DLSS, so that the compiler cannot look into them.
void Tell(FakeView* view, uint64_t handle, int type, size_t wrongBy = 0) {  // type as NVAPI has it, -1 with a sampler
  const Answer answer{view, handle};
  if (type < 0) {
    MergedParams p{};
    p.sizeIn = sizeof(p) + wrongBy;
    p.texture.desc = &answer;
    reinterpret_cast<int(__cdecl*)(MergedParams*)>(RulesQuery(0x5D637D8F))(&p);
  } else {
    IndependentParams p{};
    p.sizeIn = sizeof(p) + wrongBy;
    p.type = type;
    p.desc.desc = &answer;
    reinterpret_cast<int(__cdecl*)(IndependentParams*)>(RulesQuery(0x34D2AFA8))(&p);
  }
}
// What arrives when DLSS passes handle, among other values that have to stay.
uint64_t Passed(FakeView& context, uint64_t handle) {
  const uint64_t params[3] = {0x438, handle, 0x780};
  reinterpret_cast<decltype(&FakeLaunch)>(RulesQuery(0x427E236D))(context.AsContext(), nullptr, 1, 1, 1, params, sizeof(params), nullptr, 0, nullptr, 0);
  uint64_t got[3]{};
  memcpy(got, g_received.data(), std::min(sizeof(got), g_received.size()));
  return got[0] == 0x438 && got[2] == 0x780 ? got[1] : ~0ull;
}

int TestRules(uint64_t (*corrected)()) {
  FakeDevice device, otherDevice, wrapper(&device);
  FakeView context(&device, 0), otherContext(&otherDevice, 0), wrapped(&wrapper, 0);
  const auto ask = [&device](uint32_t number, uint64_t handle, int type = -1) {
    auto* const view = new FakeView(&device, number);
    Tell(view, handle, type);
    return view;
  };
  const auto passed = [&context](uint64_t handle) { return Passed(context, handle); };

  auto* const guarded = static_cast<char*>(VirtualAlloc(nullptr, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE | PAGE_GUARD));
  std::vector<FakeView*> views;
  for (uint32_t i = 0; i < 6; ++i) {
    const uint64_t handle = 0xA000500 + i * 0x100001ull;
    Check(i == 0 || passed(0xA000500) == 0xA000500, "nothing is changed while there are too few numbers");
    auto* const view = new FakeView(&device, 0x500 + i);
    view->rest[0] = guarded;
    Tell(view, handle, -1);
    views.push_back(view);
  }
  MEMORY_BASIC_INFORMATION region{};
  VirtualQuery(guarded, &region, sizeof(region));
  Check(region.Protect & PAGE_GUARD, "the search leaves guard pages alone");

  FakeView& view = *views[2];
  const uint64_t handle = 0xA200502;
  Check(passed(handle) == handle, "a right number stays");
  view.SetNumber(0x612);
  Check(passed(handle) == 0xA200612, "both places say the same new number: corrected");
  view.places[0][0x3B] = 0x613;
  Check(passed(handle) == handle, "the possible places disagree: not changed");
  view.SetNumber(0x612);

  Check(Passed(otherContext, handle) == handle, "the same value on another device: not changed");
  Check(Passed(wrapped, handle) == 0xA200612, "an object of a mod in front of the device: corrected");
  FakeView distant(&otherDevice, 0x502);
  Tell(&distant, handle, -1);
  distant.SetNumber(0x777);
  Check(passed(handle) == 0xA200612 && Passed(otherContext, handle) == 0xA200777, "each device has its own handles");
  distant.Release();

  uint32_t elsewhere[0x80]{};
  elsewhere[0] = 1;
  elsewhere[0x3B] = 0x612;
  view.first = &elsewhere;
  Check(passed(handle) == handle, "the view leads to another object now: not changed");
  view.first = &view.places[0];
  view.places[0][0] = 1;
  Check(passed(handle) == handle, "another object is at the old address: not changed");
  view.places[0][0] = 0;

  FakeView* const other = ask(0x502, handle);  // the old number went to another view of DLSS
  Check(passed(handle) == handle, "two living views share a handle: not changed");
  other->Release();
  Check(passed(handle) == 0xA200612, "the other view is gone: the first is corrected again");
  FakeView taken(&device, 0x502);
  taken.foreign = true;  // data of somebody else must not be taken for the note
  Tell(&taken, handle, -1);
  Check(taken.note && passed(handle) == handle, "the same with a view that has foreign data");
  taken.Release();
  view.Release();
  Check(passed(handle) == handle, "the view itself is gone: not changed");
  Check(corrected() == 5, "the count of corrections");

  FakeView& third = *views[3];
  third.SetNumber(0x633);
  Check(passed(0xA300503) == 0xA300633, "another view: corrected");
  FakeView refusing(&device, 0x503);
  refusing.refuses = true;
  Tell(&refusing, 0xA300503, -1);
  Check(passed(0xA300503) == 0xA300503, "the handle also belongs to a view that cannot tell when it dies: not changed");

  FakeView* plain = ask(0x520, 0x520, 1);
  plain->SetNumber(0x620);
  Check(passed(0x520) == 0x520, "a texture without a sampler: only watched");
  for (uint32_t i = 0; i < 6; ++i) {
    plain = ask(0x540 + i, 0x540 + i, 0);
  }
  plain->SetNumber(0x640);
  Check(passed(0x545) == 0x545, "a surface: only watched");
  FakeView* const empty = ask(0, 0xA600000);
  empty->SetNumber(0x650);
  Check(passed(0xA600000) == 0xA600000, "a handle without a number: not changed");
  FakeView strange(&device, 0x551);
  Tell(&strange, 0xA700551, -1, 8);
  strange.SetNumber(0x651);
  Check(passed(0xA700551) == 0xA700551, "a structure of another size: not touched");
  Check(corrected() == 6, "watching counts nothing");

  // One of the two places turns out to be wrong after both were trusted.
  FakeView& fourth = *views[4];
  fourth.SetNumber(0x644);
  Check(passed(0xA400504) == 0xA400644, "a third view: corrected");
  FakeView doubtful(&device, 0x560);
  doubtful.places[1][0x36] = 0x12345;
  Tell(&doubtful, 0xA800560, -1);
  Check(passed(0xA400504) == 0xA400504, "a possible place was wrong: nothing is changed any more");
  for (uint32_t i = 1; i < 6; ++i) {
    Check(passed(0xA400504) == 0xA400504, "still not");
    ask(0x560 + i, 0xA800560 + i * 0x100001ull);
  }
  fourth.places[1][0x36] = 0x12345;  // this place does not count any more
  Check(passed(0xA400504) == 0xA400644, "the place that is left was checked again: corrected");
  FakeView hopeless(&device, 0);
  Tell(&hopeless, 0xAF00570, -1);
  Check(passed(0xA400504) == 0xA400504, "no place is left: nothing is changed");
  for (uint32_t i = 1; i < 8; ++i) {
    ask(0x570 + i, 0xAF00570 + i * 0x100001ull);
  }
  Check(passed(0xA400504) == 0xA400504, "and it stays like that");
  Check(corrected() == 8, "the count at the end");
  return g_failed;
}

std::string LogText(const wchar_t* name) {
  std::string all;
  if (FILE* const file = _wfsopen(name, L"r", _SH_DENYNO)) {
    char line[512];
    while (fgets(line, sizeof(line), file)) {
      all += line;
    }
    fclose(file);
  }
  return all;
}

// Every thread makes views, uses them and lets them die, and ends itself after a while.
int TestThreads(uint64_t (*corrected)()) {
  FakeDevice device;
  FakeView context(&device, 0);
  std::vector<std::unique_ptr<FakeView>> first;
  for (uint32_t i = 0; i < 6; ++i) {
    first.push_back(std::make_unique<FakeView>(&device, 0x500 + i));
    Tell(first.back().get(), 0xA000500 + i * 0x100001ull, -1);
  }
  std::atomic<uint32_t> next = 0x1000, wrong = 0;
  std::atomic<uint64_t> expected = 0;
  constexpr int kRounds = 40, kThreads = 8, kViews = 200;
  for (int round = 0; round < kRounds; ++round) {
    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
      threads.emplace_back([&] {
        for (int k = 0; k < kViews; ++k) {
          const uint32_t number = next++;
          const uint64_t handle = static_cast<uint64_t>(number) << 20 | number;
          FakeView view(&device, number);
          Tell(&view, handle, -1);
          wrong += Passed(context, handle) != handle;
          view.SetNumber(number ^ 0x80000);
          wrong += Passed(context, handle) != (handle ^ 0x80000);
          ++expected;
          view.Release();
          wrong += Passed(context, handle) != handle;
        }
      });
    }
    for (auto& thread : threads) {
      thread.join();
    }
  }
  printf("%d threads, %llu views\n", kRounds * kThreads, expected.load());
  Check(!wrong, "every launch of every thread gets the right numbers");
  Check(corrected() == expected, "the count of corrections");
  const std::string log = LogText(L"fix_test-threads.log");
  Check(std::count(log.begin(), log.end(), '\n') < 250, "the log stays small");
  return g_failed;
}

// A function whose memory cannot be made writable: MinHook sets the first hooks, then fails.
void* UnhookableFunction() {
  const HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_EXECUTE_READWRITE, 0, 0x1000, nullptr);
  void* const writable = MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, 0);
  const uint8_t code[] = {0xB8, 7, 0, 0, 0, 0xC3};  // mov eax, 7; ret
  memset(writable, 0xCC, 0x100);
  memcpy(writable, code, sizeof(code));
  return MapViewOfFile(section, FILE_MAP_READ | FILE_MAP_EXECUTE, 0, 0, 0);
}
void* g_unhookable = nullptr;
void* __cdecl HalfQuery(uint32_t id) { return id == 0x427E236D ? g_unhookable : RulesQuery(id); }

int TestHalf(bool (*start)(const wchar_t*, void*(__cdecl*)(uint32_t)), uint64_t (*corrected)()) {
  g_unhookable = UnhookableFunction();
  FakeDevice device;
  std::atomic<bool> stop = false;
  std::atomic<uint64_t> calls = 0, wrong = 0;
  std::vector<std::thread> threads;
  for (int i = 0; i < 6; ++i) {
    threads.emplace_back([&, i] {
      FakeView view(&device, 0x500 + i);
      while (!stop) {
        const Answer answer{&view, 0xA000500ull + i};
        MergedParams p{};
        p.sizeIn = sizeof(p);
        p.texture.desc = &answer;
        const int status = reinterpret_cast<int(__cdecl*)(MergedParams*)>(RulesQuery(0x5D637D8F))(&p);
        wrong += status || p.handle != answer.handle || p.texture.object != &view;
        ++calls;
      }
    });
  }
  while (calls < 100000) {
    std::this_thread::yield();
  }
  Check(!start(L"fix_test-half.log", &HalfQuery), "the fix does not start when a hook is missing");
  const auto* const code = static_cast<const uint8_t*>(reinterpret_cast<void*>(&RulesMerged));
  Check(code[0] == 0xE9, "another hook is in place by then (precondition)");
  const uint64_t before = calls;
  while (calls < before + 5000000) {
    std::this_thread::yield();
  }
  stop = true;
  for (auto& thread : threads) {
    thread.join();
  }
  Check(!wrong, "the hook that is in place passes every call on");
  Check(reinterpret_cast<int(__cdecl*)()>(g_unhookable)() == 7 && !corrected(), "the other function is as it was");
  return g_failed;
}
}  // namespace

bool LogSays(const char* text) { return LogText(L"fix_test-legacy.log").find(text) != std::string::npos; }

int TestLegacy() {
  const uint64_t params[2] = {0xB400757, 0x438};
  FakeDevice device;
  FakeView context(&device, 0);
  for (int i = 0; i < 999; ++i) {
    FakeLaunch(context.AsContext(), nullptr, 1, 1, 1, params, sizeof(params), nullptr, 0, nullptr, 0);
  }
  Check(!LogSays("does not know"), "nothing is said too early");
  FakeLaunch(context.AsContext(), nullptr, 1, 1, 1, params, sizeof(params), nullptr, 0, nullptr, 0);
  Check(LogSays("in a way this version does not know: nothing will be changed"), "the log says that this DLSS is not covered");
  Check(g_received.size() == sizeof(params) && !memcmp(g_received.data(), params, sizeof(params)), "nothing is changed");
  return g_failed;
}

int TestSkse(HMODULE fix) {
  struct Skse {
    uint32_t skse, runtime, editor, isEditor;
  };
  struct Info {
    uint32_t infoVersion;
    const char* name;
    uint32_t version;
  };
  const auto query = reinterpret_cast<bool (*)(const Skse*, Info*)>(GetProcAddress(fix, "SKSEPlugin_Query"));
  const auto folder = reinterpret_cast<const wchar_t* (*)(uint32_t)>(GetProcAddress(fix, "DlssTextureFix_GameFolder"));
  const auto* const data = reinterpret_cast<const char*>(GetProcAddress(fix, "SKSEPlugin_Version"));
  Check(query && folder && data && GetProcAddress(fix, "SKSEPlugin_Load"), "all exports are there");
  if (g_failed) {
    return g_failed;
  }
  Info info{};
  Skse skse{0, 0x01050610, 0, 0};
  Check(query(&skse, &info) && info.infoVersion == 1 && !strcmp(info.name, "DlssTextureFix") && info.version == 0x01000000, "1.5.97 and VR: the query answers");
  skse.isEditor = 1;
  Check(!query(&skse, &info), "the Creation Kit is refused");
  // The rules of CheckPluginCompatibility in skse64/PluginManager.cpp, for a plugin without addresses and structures.
  uint32_t words[2], list;
  memcpy(words, data + 8 + 256 + 256 + 252, sizeof(words));
  memcpy(&list, data + 8 + 256 + 256 + 252 + 8, sizeof(list));
  Check(words[0] == 1 && words[1] == 2 && !list, "1.6 and later: free of the game version");
  Check(!wcscmp(folder(0x01064920), L"Skyrim Special Edition") && !wcscmp(folder(0x01050610), L"Skyrim Special Edition") &&
            !wcscmp(folder(0x010649B1), L"Skyrim Special Edition GOG") && !wcscmp(folder(0x01064922), L"Skyrim Special Edition EPIC") &&
            !wcscmp(folder(0x010400F0), L"Skyrim VR"),
        "the log goes where SKSE's own log is");
  return g_failed;
}

int main(int argc, char** argv) {
  const char* const mode = argc > 1 ? argv[1] : "renumber";
  g_unknown = !strcmp(mode, "unknown");
  const bool real = !strcmp(mode, "real"), rules = !strcmp(mode, "rules");
  const bool legacy = !strcmp(mode, "legacy"), skse = !strcmp(mode, "skse");
  const bool threads = !strcmp(mode, "threads"), half = !strcmp(mode, "half");
  if (!rules && !legacy && !skse && !threads && !half && FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &g_device, nullptr, &g_context))) {
    puts("FAIL no hardware device");
    return 1;
  }
  const HMODULE fix = LoadLibraryW(L"DlssTextureFix.dll");
  const auto start = fix ? reinterpret_cast<bool (*)(const wchar_t*, void*(__cdecl*)(uint32_t))>(GetProcAddress(fix, "DlssTextureFix_Start")) : nullptr;
  const auto corrected = fix ? reinterpret_cast<uint64_t (*)()>(GetProcAddress(fix, "DlssTextureFix_Corrected")) : nullptr;
  if (!start || !corrected) {
    puts("FAIL DlssTextureFix.dll");
    return 1;
  }
  if (skse) {
    return TestSkse(fix);
  }
  if (half) {
    return TestHalf(start, corrected);
  }
  void*(__cdecl* query)(uint32_t) = rules || threads ? &RulesQuery : &FakeQuery;
  if (real) {
    const HMODULE nvapi = LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    g_nvapi = nvapi ? reinterpret_cast<void*(__cdecl*)(uint32_t)>(GetProcAddress(nvapi, "nvapi_QueryInterface")) : nullptr;
    if (!g_nvapi || reinterpret_cast<int(__cdecl*)()>(g_nvapi(0x0150E828))()) {
      puts("FAIL no NVAPI");
      return 1;
    }
    query = &RealQueryFakeLaunch;
  }
  Check(start((std::wstring(L"fix_test-") + std::wstring(mode, mode + strlen(mode)) + L".log").c_str(), query), "the fix starts");
  if (rules) {
    return TestRules(corrected);
  }
  if (threads) {
    return TestThreads(corrected);
  }
  if (legacy) {
    return TestLegacy();
  }

  D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
  sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
  sd.Texture2D.MipLevels = 1;
  D3D11_SAMPLER_DESC smp{};
  smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  smp.MaxLOD = D3D11_FLOAT32_MAX;
  smp.MaxAnisotropy = 1;
  smp.ComparisonFunc = D3D11_COMPARISON_NEVER;
  const auto merged = reinterpret_cast<int(__cdecl*)(MergedParams*)>(query(0x5D637D8F));
  struct Texture {
    ID3D11Texture2D* texture;
    ID3D11DeviceChild* view;
    uint64_t handle;
  };
  std::vector<Texture> textures;
  ID3D11Texture2D* const other = MakeTexture(1920, 1080);
  ID3D11RenderTargetView *source = nullptr, *screen = nullptr;
  g_device->CreateRenderTargetView(other, nullptr, &source);
  g_device->CreateRenderTargetView(MakeTexture(1920, 1080), nullptr, &screen);
  // One frame of the program: the source is drawn, copied into the texture, and that is read.
  const auto frame = [&](ID3D11Texture2D* texture) {
    ID3D11ShaderResourceView* view = nullptr;
    g_device->CreateShaderResourceView(texture, &sd, &view);
    Draw(source, nullptr);
    g_context->CopyResource(texture, other);
    Draw(screen, view);
    WaitForGpu();
    view->Release();
  };
  for (int i = 0; i < 10; ++i) {
    MergedParams m{};
    m.sizeIn = m.sizeOut = sizeof(m);
    m.device = g_device;
    m.resource = MakeTexture(1920, 1080);
    m.texture.desc = &sd;
    m.sampler.desc = &smp;
    if (real) {
      frame(static_cast<ID3D11Texture2D*>(m.resource));  // copied into before NVAPI is asked
    }
    if (merged(&m)) {
      puts("FAIL no number for a texture");
      return 1;
    }
    textures.push_back({static_cast<ID3D11Texture2D*>(m.resource), m.texture.object, m.handle});
  }
  if (!real) {
    IndependentParams s{};  // a surface whose number looks like the height in the parameters
    s.sizeIn = sizeof(s);
    s.type = 0;
    s.desc.object = textures[0].view;
    reinterpret_cast<int(__cdecl*)(IndependentParams*)>(query(0x34D2AFA8))(&s);
  }

  const auto launch = reinterpret_cast<int(__cdecl*)(ID3D11DeviceContext*, void*, uint32_t, uint32_t, uint32_t, const void*, uint32_t, void* const*, uint32_t,
                                                     void* const*, uint32_t)>(query(0x427E236D));
  // As DLSS lays them out: addresses, sizes, handles, an empty place, and 4 bytes at the end.
  std::vector<uint8_t> params(15 * 8 + 4, 0xEE);
  const auto put = [&](size_t at, uint64_t value) { memcpy(params.data() + at * 8, &value, 8); };
  put(0, 0x1B0E7E4000);
  put(1, 0x438);
  put(2, 0x44000000780);
  put(3, 0);
  for (size_t i = 0; i < textures.size(); ++i) {
    put(4 + i, textures[i].handle);
  }
  put(14, 1);
  Check(launch(g_context, nullptr, 1, 2, 3, params.data(), static_cast<uint32_t>(params.size()), nullptr, 0, nullptr, 0) == 6, "the launch returns what NVAPI returns");
  // What has to arrive: each texture with the number its view has now, the rest untouched.
  uint64_t wrong = 0;
  const auto expected = [&] {
    std::vector<uint8_t> bytes = params;
    for (size_t i = 0; i < textures.size(); ++i) {
      if (!g_unknown && textures[i].view) {
        const uint64_t right = (textures[i].handle & ~0xFFFFFull) | Kept(textures[i].view);
        wrong += right != textures[i].handle;
        memcpy(bytes.data() + (4 + i) * 8, &right, 8);
      }
    }
    return bytes;
  };
  Check(g_received == expected(), "every texture arrives with the number its view has");
  if (!real) {
    Check(g_received == params, "nothing is changed while the numbers are right");
  }

  if (real) {
    frame(textures[3].texture);
  } else {
    // A view NVAPI does not know: drawn, read, copied out and copied back.
    ID3D11RenderTargetView* target = nullptr;
    g_device->CreateRenderTargetView(textures[3].texture, nullptr, &target);
    Draw(target, nullptr);
    Draw(screen, static_cast<ID3D11ShaderResourceView*>(textures[3].view));
    g_context->CopyResource(other, textures[3].texture);
    g_context->CopyResource(textures[3].texture, other);
    WaitForGpu();
    target->Release();
  }
  const uint32_t now = Kept(textures[3].view), before = g_unknown ? 0 : static_cast<uint32_t>(textures[3].handle & 0xFFFFF);
  printf("the driver changed the number of view 3: 0x%X -> 0x%X\n", before, now);
  if (!g_unknown) {
    Check(now != before, "the driver changes the number of a living view (precondition)");
  }
  launch(g_context, nullptr, 1, 2, 3, params.data(), static_cast<uint32_t>(params.size()), nullptr, 0, nullptr, 0);
  Check(g_received == expected(), g_unknown ? "nothing is changed when the place is unknown" : "only wrong numbers are replaced");
  printf("wrong numbers passed so far: %llu\n", wrong);
  Check(corrected() == wrong && (g_unknown ? wrong == 0 : wrong > 0), "the count of corrections");

  LARGE_INTEGER from, to, frequency;
  QueryPerformanceFrequency(&frequency);
  QueryPerformanceCounter(&from);
  constexpr int kLaunches = 100000;
  for (int i = 0; i < kLaunches; ++i) {
    launch(g_context, nullptr, 1, 2, 3, params.data(), static_cast<uint32_t>(params.size()), nullptr, 0, nullptr, 0);
  }
  QueryPerformanceCounter(&to);
  const double each = (to.QuadPart - from.QuadPart) * 1e6 / frequency.QuadPart / kLaunches;
  printf("a launch takes %.2f us with the fix\n", each);
  Check(each < 10, "the fix costs less than 10 us per launch");

  textures[3].view->Release();
  g_context->Flush();
  WaitForGpu();
  launch(g_context, nullptr, 1, 2, 3, params.data(), static_cast<uint32_t>(params.size()), nullptr, 0, nullptr, 0);
  textures[3].view = nullptr;
  Check(g_received == expected(), "a number whose view is gone is left alone");
  launch(g_context, nullptr, 1, 2, 3, nullptr, 0, nullptr, 0, nullptr, 0);
  Check(g_received.empty(), "a launch without parameters passes");
  return g_failed;
}
