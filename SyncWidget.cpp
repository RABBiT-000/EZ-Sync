// SyncWidget.cpp - Win32 desktop widget to switch G-SYNC (NVIDIA) / FreeSync (AMD) quickly.
//  * NVIDIA: driver profile setting "Enable G-SYNC globally" (VRR_MODE_ID) through NVAPI (nvapi64.dll, loaded dynamically)
//  * AMD:    per-display FreeSync through ADLX (amdadlx64.dll, loaded dynamically, plain C vtables)
//  * Windows: "Variable refresh rate" (optimizations for windowed games) per-user DirectX setting
// Performance design: all driver calls run on one background worker; UI thread only paints (dirty rects) and handles input.
#include "ui_core.h"
#include <dxgi.h>
#ifdef _MSC_VER
#pragma comment(lib, "dxgi.lib")
#endif

struct Config { int nvOnMode = 1; int x = 0, y = 0; bool hasPos = false; };   // 1 = fullscreen, 2 = fullscreen + windowed
static Config g_cfg;

static void LoadConfig() {
    LoadUiCfg();
    g_cfg.nvOnMode = RI(L"NvOnMode", 1) == 2 ? 2 : 1;
    g_cfg.hasPos = RI(L"HasPos", 0) != 0; g_cfg.x = RI(L"X", 0); g_cfg.y = RI(L"Y", 0);
}
static void SaveConfig() {
    SaveUiCfg(); WIv(L"NvOnMode", g_cfg.nvOnMode);
    WIv(L"HasPos", g_cfg.hasPos); WIv(L"X", g_cfg.x); WIv(L"Y", g_cfg.y);
}

static void InvRow(int i);

// ------------------------------------------------------------------ process helpers
static std::wstring SysDir() { wchar_t p[MAX_PATH]; GetSystemDirectoryW(p, MAX_PATH); return p; }

static DWORD RunTool(const std::wstring& exe, const std::wstring& args) {
    std::wstring cmd = L"\"" + SysDir() + L"\\" + exe + L"\" " + args;
    std::vector<wchar_t> buf(cmd.begin(), cmd.end()); buf.push_back(0);
    STARTUPINFOW si = { sizeof si }; si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(NULL, buf.data(), NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) return (DWORD)-1;
    WaitForSingleObject(pi.hProcess, 20000);
    DWORD code = (DWORD)-1; GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    return code;
}

// ------------------------------------------------------------------ autostart (elevated scheduled task)
static const wchar_t* TASK_NAME = L"SyncWidgetAutostart";

static bool AutostartEnabled() { return GetFileAttributesW((SysDir() + L"\\Tasks\\" + TASK_NAME).c_str()) != INVALID_FILE_ATTRIBUTES; }

static std::wstring XmlEsc(const std::wstring& s) {
    std::wstring r;
    for (wchar_t c : s) { if (c == L'&') r += L"&amp;"; else if (c == L'<') r += L"&lt;"; else if (c == L'>') r += L"&gt;"; else r += c; }
    return r;
}

static bool SetAutostart(bool on) {
    if (!on) { RunTool(L"schtasks.exe", std::wstring(L"/Delete /F /TN ") + TASK_NAME); return !AutostartEnabled(); }
    wchar_t exe[MAX_PATH]; GetModuleFileNameW(NULL, exe, MAX_PATH);
    wchar_t user[256] = L"", dom[256] = L"";
    GetEnvironmentVariableW(L"USERNAME", user, 256); GetEnvironmentVariableW(L"USERDOMAIN", dom, 256);
    std::wstring who = XmlEsc(std::wstring(dom) + L"\\" + user);
    std::wstring xml =
        L"<?xml version=\"1.0\" encoding=\"UTF-16\"?>\r\n"
        L"<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\r\n"
        L"<Triggers><LogonTrigger><Enabled>true</Enabled><UserId>" + who + L"</UserId><Delay>PT5S</Delay></LogonTrigger></Triggers>\r\n"
        L"<Principals><Principal id=\"A\"><UserId>" + who + L"</UserId><LogonType>InteractiveToken</LogonType><RunLevel>HighestAvailable</RunLevel></Principal></Principals>\r\n"
        L"<Settings><MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy><DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>"
        L"<StopIfGoingOnBatteries>false</StopIfGoingOnBatteries><ExecutionTimeLimit>PT0S</ExecutionTimeLimit><Enabled>true</Enabled></Settings>\r\n"
        L"<Actions Context=\"A\"><Exec><Command>" + XmlEsc(exe) + L"</Command></Exec></Actions>\r\n</Task>\r\n";
    wchar_t tmp[MAX_PATH], tf[MAX_PATH]; GetTempPathW(MAX_PATH, tmp); GetTempFileNameW(tmp, L"dns", 0, tf);
    HANDLE f = CreateFileW(tf, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD wr; WORD bom = 0xFEFF; WriteFile(f, &bom, 2, &wr, NULL);
    WriteFile(f, xml.c_str(), (DWORD)(xml.size() * 2), &wr, NULL); CloseHandle(f);
    DWORD rc = RunTool(L"schtasks.exe", std::wstring(L"/Create /F /TN ") + TASK_NAME + L" /XML \"" + tf + L"\"");
    DeleteFileW(tf);
    return rc == 0;
}

// ------------------------------------------------------------------ GPU detection (DXGI)
struct GpuInfo { std::wstring name; UINT vendor; };
static std::vector<GpuInfo> g_gpus;

static void DetectGpus() {
    g_gpus.clear();
    IDXGIFactory1* f = NULL;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&f)) || !f) return;
    IDXGIAdapter1* a = NULL;
    for (UINT i = 0; f->EnumAdapters1(i, &a) == S_OK; i++) {
        DXGI_ADAPTER_DESC1 d; if (SUCCEEDED(a->GetDesc1(&d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && d.VendorId != 0x1414)
            g_gpus.push_back({ d.Description, d.VendorId });
        a->Release();
    }
    f->Release();
}
static std::vector<GpuInfo> u_gpus;   // UI-thread copy (the worker thread owns g_gpus)
static std::wstring GpuName(UINT vendor, const wchar_t* fallback) {
    for (auto& g : u_gpus) if (g.vendor == vendor) return g.name;
    return fallback;
}

// ------------------------------------------------------------------ NVIDIA: G-SYNC through NVAPI (driver profile setting)
typedef void* (__cdecl* NvQI_t)(unsigned int);
typedef int (__cdecl* NvInit_t)();
typedef int (__cdecl* NvCreate_t)(void**);
typedef int (__cdecl* NvSessOp_t)(void*);
typedef int (__cdecl* NvBase_t)(void*, void**);
struct NvSetting;
typedef int (__cdecl* NvGet_t)(void*, void*, unsigned int, NvSetting*);
typedef int (__cdecl* NvSet_t)(void*, void*, NvSetting*);

#pragma pack(push, 4)
struct NvSetting {                       // mirrors NVDRS_SETTING_V1 (12320 bytes)
    unsigned int version;
    unsigned short name[2048];
    unsigned int id, type, location, isCurPredefined, isPredefinedValid;
    unsigned char predefined[4100];
    unsigned char current[4100];
};
#pragma pack(pop)
static_assert(sizeof(NvSetting) == 12320, "NVDRS_SETTING layout mismatch");

static const unsigned int NV_VRR_MODE_ID = 0x1194F158;   // "Enable G-SYNC globally": 0 = off, 1 = fullscreen, 2 = fullscreen + windowed
static const int NV_ERR_NOT_FOUND = -160, NV_ERR_PRIVILEGE = -137;

static HMODULE g_nvDll = NULL; static NvQI_t g_nvQI = NULL;
static NvCreate_t nvCreate; static NvSessOp_t nvLoad, nvSave, nvDestroy; static NvBase_t nvBase; static NvGet_t nvGet; static NvSet_t nvSet;
struct NvState { bool present = false; int mode = 1; int err = 0; } g_nv;

static bool NvLoad() {
    static int tried = 0; if (tried) return g_nvQI != NULL; tried = 1;
    g_nvDll = LoadLibraryW(L"nvapi64.dll"); if (!g_nvDll) return false;
    g_nvQI = (NvQI_t)GetProcAddress(g_nvDll, "nvapi_QueryInterface"); if (!g_nvQI) return false;
    NvInit_t init = (NvInit_t)g_nvQI(0x0150e828);
    nvCreate = (NvCreate_t)g_nvQI(0x0694d52e); nvDestroy = (NvSessOp_t)g_nvQI(0xdad9cff8);
    nvLoad = (NvSessOp_t)g_nvQI(0x375dbd6b); nvSave = (NvSessOp_t)g_nvQI(0xfcbc7e14);
    nvBase = (NvBase_t)g_nvQI(0xda8466a0); nvGet = (NvGet_t)g_nvQI(0x73bf8338); nvSet = (NvSet_t)g_nvQI(0x577dd202);
    if (!init || !nvCreate || !nvDestroy || !nvLoad || !nvSave || !nvBase || !nvGet || !nvSet || init() != 0) { g_nvQI = NULL; return false; }
    return true;
}

struct NvSess {
    void* s = NULL; void* prof = NULL; int st = 0;
    bool open() {
        if ((st = nvCreate(&s)) != 0) { s = NULL; return false; }
        if ((st = nvLoad(s)) != 0) return false;
        if ((st = nvBase(s, &prof)) != 0) return false;
        return true;
    }
    ~NvSess() { if (s) nvDestroy(s); }
};

static void NvRead() {
    g_nv.present = false; g_nv.err = 0;
    bool hasNv = false; for (auto& g : g_gpus) if (g.vendor == 0x10DE) hasNv = true;
    if (!hasNv || !NvLoad()) return;
    g_nv.present = true;
    NvSess ss; if (!ss.open()) { g_nv.err = ss.st; return; }
    NvSetting st; memset(&st, 0, sizeof st); st.version = (unsigned)sizeof(NvSetting) | (1u << 16);
    int r = nvGet(ss.s, ss.prof, NV_VRR_MODE_ID, &st);
    if (r == 0) { unsigned v; memcpy(&v, st.current, 4); g_nv.mode = v > 2 ? 1 : (int)v; }
    else if (r == NV_ERR_NOT_FOUND) g_nv.mode = 1;          // driver default: G-SYNC for fullscreen
    else g_nv.err = r;
}

static int NvWrite(int mode) {
    if (!NvLoad()) return -4;
    NvSess ss; if (!ss.open()) return ss.st;
    NvSetting st; memset(&st, 0, sizeof st); st.version = (unsigned)sizeof(NvSetting) | (1u << 16);
    st.id = NV_VRR_MODE_ID; st.type = 0 /*NVDRS_DWORD_TYPE*/; st.location = 0 /*CURRENT_PROFILE*/;
    unsigned v = (unsigned)mode; memcpy(st.current, &v, 4);
    int r = nvSet(ss.s, ss.prof, &st);
    if (r == 0) r = nvSave(ss.s);
    return r;
}

// ------------------------------------------------------------------ AMD: FreeSync through ADLX (C vtables, ABI-safe)
typedef int ADLX_RESULT; typedef unsigned char adlx_bool; typedef unsigned int adlx_uint;
struct IADLXSystem; struct IADLXDisplayServices; struct IADLXDisplayList; struct IADLXDisplay; struct IADLXDisplayFreeSync;
#define ADLXCALL __stdcall
struct IADLXSystemVtbl { void* slot0; void* slot1; void* slot2; ADLX_RESULT (ADLXCALL* GetDisplaysServices)(IADLXSystem*, IADLXDisplayServices**); void* more[8]; };
struct IADLXSystem { const IADLXSystemVtbl* v; };
struct IADLXDisplayServicesVtbl {
    void* Acquire; LONG (ADLXCALL* Release)(IADLXDisplayServices*); void* QueryInterface; void* GetNumberOfDisplays;
    ADLX_RESULT (ADLXCALL* GetDisplays)(IADLXDisplayServices*, IADLXDisplayList**);
    void* Get3DLUT; void* GetGamut; void* GetGamma; void* GetDisplayChangedHandling;
    ADLX_RESULT (ADLXCALL* GetFreeSync)(IADLXDisplayServices*, IADLXDisplay*, IADLXDisplayFreeSync**);
    void* more[10];
};
struct IADLXDisplayServices { const IADLXDisplayServicesVtbl* v; };
struct IADLXDisplayListVtbl {
    void* Acquire; LONG (ADLXCALL* Release)(IADLXDisplayList*); void* QueryInterface;
    adlx_uint (ADLXCALL* Size)(IADLXDisplayList*);
    void* Empty; void* Begin; void* End; void* At; void* Clear; void* Remove_Back; void* Add_Back;
    ADLX_RESULT (ADLXCALL* At_DisplayList)(IADLXDisplayList*, adlx_uint, IADLXDisplay**);
    void* more[2];
};
struct IADLXDisplayList { const IADLXDisplayListVtbl* v; };
struct IADLXDisplayVtbl {
    void* Acquire; LONG (ADLXCALL* Release)(IADLXDisplay*); void* QueryInterface;
    void* ManufacturerID; void* DisplayType; void* ConnectorType;
    ADLX_RESULT (ADLXCALL* Name)(IADLXDisplay*, const char**);
    void* more[6];
};
struct IADLXDisplay { const IADLXDisplayVtbl* v; };
struct IADLXFreeSyncVtbl {
    void* Acquire; LONG (ADLXCALL* Release)(IADLXDisplayFreeSync*); void* QueryInterface;
    ADLX_RESULT (ADLXCALL* IsSupported)(IADLXDisplayFreeSync*, adlx_bool*);
    ADLX_RESULT (ADLXCALL* IsEnabled)(IADLXDisplayFreeSync*, adlx_bool*);
    ADLX_RESULT (ADLXCALL* SetEnabled)(IADLXDisplayFreeSync*, adlx_bool);
};
struct IADLXDisplayFreeSync { const IADLXFreeSyncVtbl* v; };

typedef ADLX_RESULT (__cdecl* AdlxQueryVer_t)(unsigned long long*);
typedef ADLX_RESULT (__cdecl* AdlxInit_t)(unsigned long long, IADLXSystem**);
typedef ADLX_RESULT (__cdecl* AdlxTerm_t)();

static bool AdlxOk(int r) { return r == 0 || r == 1 || r == 2; }   // ADLX_OK, ALREADY_ENABLED, ALREADY_INITIALIZED

struct AmdDisp { std::wstring name; bool supported = false, enabled = false; IADLXDisplayFreeSync* fs = NULL; };
static std::vector<AmdDisp> g_amd;
static bool g_amdPresent = false;
static HMODULE g_adlx = NULL; static IADLXSystem* g_adlxSys = NULL; static AdlxTerm_t g_adlxTerm = NULL;

static bool AmdInit() {
    static int tried = 0; if (tried) return g_adlxSys != NULL; tried = 1;
    bool hasAmd = false; for (auto& g : g_gpus) if (g.vendor == 0x1002) hasAmd = true;
    if (!hasAmd) return false;
    g_adlx = LoadLibraryW(L"amdadlx64.dll"); if (!g_adlx) return false;
    AdlxQueryVer_t q = (AdlxQueryVer_t)GetProcAddress(g_adlx, "ADLXQueryFullVersion");
    AdlxInit_t init = (AdlxInit_t)GetProcAddress(g_adlx, "ADLXInitialize");
    g_adlxTerm = (AdlxTerm_t)GetProcAddress(g_adlx, "ADLXTerminate");
    if (!init) return false;
    unsigned long long ver = 0; if (q) q(&ver);
    if (!ver) ver = 1ull << 48;                                   // ADLX 1.0.0.0
    if (!AdlxOk(init(ver, &g_adlxSys))) g_adlxSys = NULL;
    return g_adlxSys != NULL;
}

static void AmdClear() {
    for (auto& d : g_amd) if (d.fs) d.fs->v->Release(d.fs);
    g_amd.clear();
}

static void AmdRead() {
    AmdClear(); g_amdPresent = false;
    if (!AmdInit()) return;
    IADLXDisplayServices* ds = NULL;
    if (!AdlxOk(g_adlxSys->v->GetDisplaysServices(g_adlxSys, &ds)) || !ds) return;
    g_amdPresent = true;
    IADLXDisplayList* list = NULL;
    if (AdlxOk(ds->v->GetDisplays(ds, &list)) && list) {
        adlx_uint n = list->v->Size(list);
        for (adlx_uint i = 0; i < n; i++) {
            IADLXDisplay* d = NULL;
            if (!AdlxOk(list->v->At_DisplayList(list, i, &d)) || !d) continue;
            AmdDisp ad; const char* nm = NULL;
            if (AdlxOk(d->v->Name(d, &nm)) && nm) { wchar_t w[128]; MultiByteToWideChar(CP_UTF8, 0, nm, -1, w, 128); ad.name = w; }
            if (ad.name.empty()) ad.name = L"Display " + std::to_wstring(i + 1);
            IADLXDisplayFreeSync* fs = NULL;
            if (AdlxOk(ds->v->GetFreeSync(ds, d, &fs)) && fs) {
                adlx_bool sup = 0, en = 0;
                fs->v->IsSupported(fs, &sup); fs->v->IsEnabled(fs, &en);
                ad.supported = sup != 0; ad.enabled = en != 0; ad.fs = fs;
            }
            d->v->Release(d);
            g_amd.push_back(ad);
        }
        list->v->Release(list);
    }
    ds->v->Release(ds);
}

// ------------------------------------------------------------------ Windows: variable refresh rate for windowed games (per user)
static const wchar_t* DX_KEY = L"Software\\Microsoft\\DirectX\\UserGpuPreferences";
static const wchar_t* DX_VAL = L"DirectXUserGlobalSettings";
static bool g_winVrr = false;

static std::wstring DxRead() {
    wchar_t buf[1024]; DWORD sz = sizeof buf;
    if (RegGetValueW(HKEY_CURRENT_USER, DX_KEY, DX_VAL, RRF_RT_REG_SZ, NULL, buf, &sz) != ERROR_SUCCESS) return L"";
    return buf;
}
static void WinVrrRead() {
    std::wstring s = DxRead(); size_t p = s.find(L"VRROptimizeEnable=");
    g_winVrr = p != std::wstring::npos && p + 18 < s.size() && s[p + 18] == L'1';
}
static bool WinVrrWrite(bool on) {
    std::wstring s = DxRead(), out;
    size_t st = 0;
    while (st < s.size()) {
        size_t e = s.find(L';', st); if (e == std::wstring::npos) e = s.size();
        std::wstring tok = s.substr(st, e - st);
        if (!tok.empty() && tok.compare(0, 18, L"VRROptimizeEnable=") != 0) out += tok + L";";
        st = e + 1;
    }
    out += on ? L"VRROptimizeEnable=1;" : L"VRROptimizeEnable=0;";
    HKEY k; if (RegCreateKeyExW(HKEY_CURRENT_USER, DX_KEY, 0, NULL, 0, KEY_SET_VALUE, NULL, &k, NULL) != ERROR_SUCCESS) return false;
    bool ok = RegSetValueExW(k, DX_VAL, 0, REG_SZ, (const BYTE*)out.c_str(), (DWORD)((out.size() + 1) * 2)) == ERROR_SUCCESS;
    RegCloseKey(k); return ok;
}

static NvState u_nv; static std::vector<AmdDisp> u_amd; static bool u_amdPresent = false, u_winVrr = false, u_ready = false;

// ------------------------------------------------------------------ model: rows shown in the widget
enum { R_SECTION, R_TOGGLE, R_NOTE };
enum { K_MASTER, K_NV_GSYNC, K_NV_WIN, K_AMD, K_WIN };
struct Row { int type = 0, kind = 0, idx = 0; std::wstring title, sub; bool on = false, enabled = true; };

static std::vector<Row> g_rows;
static std::vector<int> g_rowTop;
static int g_rowsTotal = 0, g_scroll = 0, g_hoverRow = -1, g_hoverBtn = 0;
static bool g_tracking = false;
static std::wstring g_msg;
static const UINT_PTR TMR_REFRESH = 1, TMR_MSG = 2;

static int RowHeight(const Row& r) { return r.type == R_SECTION ? g_smallH + S(20) : r.type == R_NOTE ? g_smallH + S(14) : RowH(); }

static void LayoutRows() {
    g_rowTop.clear(); int y = S(4);
    for (auto& r : g_rows) { g_rowTop.push_back(y); y += RowHeight(r); }
    g_rowsTotal = y + S(6);
}

static std::wstring ModeText(int m) { return m == 0 ? L"Off" : m == 1 ? L"On \u00B7 fullscreen games" : L"On \u00B7 fullscreen + windowed"; }

static void BuildRows() {
    g_rows.clear();
    if (!u_ready) {
        Row m; m.type = R_TOGGLE; m.kind = K_MASTER; m.title = L"G-SYNC / FreeSync"; m.sub = L"Detecting GPUs..."; m.enabled = false; g_rows.push_back(m);
        LayoutRows(); return;
    }
    // controllable GPU features (master switch)
    int total = 0, onCount = 0;
    bool nvOk = u_nv.present && u_nv.err == 0;
    if (nvOk) { total++; if (u_nv.mode > 0) onCount++; }
    for (auto& d : u_amd) if (d.supported) { total++; if (d.enabled) onCount++; }

    Row m; m.type = R_TOGGLE; m.kind = K_MASTER; m.title = L"G-SYNC / FreeSync";
    m.enabled = total > 0; m.on = total > 0 && onCount == total;
    m.sub = total == 0 ? L"No controllable display found" : std::to_wstring(onCount) + L" of " + std::to_wstring(total) + L" enabled";
    g_rows.push_back(m);

    bool shownGpu = false;
    if (u_nv.present) {
        shownGpu = true;
        Row s; s.type = R_SECTION; s.title = L"NVIDIA \u00B7 " + GpuName(0x10DE, L"GeForce"); g_rows.push_back(s);
        if (u_nv.err) {
            Row n; n.type = R_NOTE; n.title = u_nv.err == NV_ERR_PRIVILEGE ? L"Run as administrator to control G-SYNC" : L"NVAPI error " + std::to_wstring(u_nv.err);
            g_rows.push_back(n);
        } else {
            Row a; a.type = R_TOGGLE; a.kind = K_NV_GSYNC; a.title = L"G-SYNC"; a.sub = ModeText(u_nv.mode); a.on = u_nv.mode > 0; g_rows.push_back(a);
            Row b; b.type = R_TOGGLE; b.kind = K_NV_WIN; b.title = L"Windowed mode"; b.sub = L"Also for windowed / borderless games";
            b.on = u_nv.mode == 2; b.enabled = u_nv.mode > 0; g_rows.push_back(b);
        }
    }
    if (u_amdPresent) {
        shownGpu = true;
        Row s; s.type = R_SECTION; s.title = L"AMD \u00B7 " + GpuName(0x1002, L"Radeon"); g_rows.push_back(s);
        if (u_amd.empty()) { Row n; n.type = R_NOTE; n.title = L"No displays reported by the AMD driver"; g_rows.push_back(n); }
        for (int i = 0; i < (int)u_amd.size(); i++) {
            Row a; a.type = R_TOGGLE; a.kind = K_AMD; a.idx = i; a.title = L"FreeSync";
            a.sub = u_amd[i].name + (u_amd[i].supported ? L"" : L" \u00B7 not supported");
            a.on = u_amd[i].enabled; a.enabled = u_amd[i].supported; g_rows.push_back(a);
        }
    }
    if (!shownGpu) {
        Row s; s.type = R_SECTION; s.title = L"GPU"; g_rows.push_back(s);
        Row n; n.type = R_NOTE;
        bool amdGpu = false; for (auto& g : u_gpus) if (g.vendor == 0x1002) amdGpu = true;
        n.title = amdGpu ? L"AMD driver without ADLX found (update Adrenalin)" : L"No NVIDIA or AMD GPU control available";
        g_rows.push_back(n);
    }
    Row s; s.type = R_SECTION; s.title = L"WINDOWS"; g_rows.push_back(s);
    Row w; w.type = R_TOGGLE; w.kind = K_WIN; w.title = L"Variable refresh rate"; w.sub = L"Optimizations for windowed games"; w.on = u_winVrr; g_rows.push_back(w);
    LayoutRows();
}

static void ClampScroll();
static void FitWindow();

static void RequestRefresh();

static void ShowMsg(const std::wstring& m, int ms = 3500) {
    g_msg = m; SetTimer(g_hMain, TMR_MSG, ms, NULL); InvHeader(g_hMain);
}

static std::wstring NvErr(int r) { return r == NV_ERR_PRIVILEGE ? L"NVIDIA: run as administrator" : L"NVIDIA error " + std::to_wstring(r); }

// ---- background worker: every driver call (NVAPI / ADLX / DXGI / registry) runs off the UI thread
static const UINT WM_BACKEND = WM_APP + 1, WM_AUTODONE = WM_APP + 2;
struct Job { int type = 0, kind = 0, idx = 0; bool target = false; };   // type 0 = refresh, 1 = toggle
struct Snapshot { std::vector<GpuInfo> gpus; NvState nv; bool amdPresent = false; std::vector<AmdDisp> amd; bool winVrr = false; };
static CRITICAL_SECTION g_cs; static std::vector<Job> g_jobs; static HANDLE g_jobEvent = NULL;
static Snapshot g_snap; static std::wstring g_pendingErr; static int g_togglesDone = 0;
static int g_inflight = 0, g_toggleSent = 0; static bool g_toggling = false;   // UI thread only

static void Enqueue(const Job& j) { EnterCriticalSection(&g_cs); g_jobs.push_back(j); LeaveCriticalSection(&g_cs); SetEvent(g_jobEvent); }

static void WorkerToggle(const Job& j, std::wstring& err) {
    switch (j.kind) {
    case K_NV_GSYNC: { int rc = NvWrite(j.target ? g_cfg.nvOnMode : 0); if (rc) err = NvErr(rc); break; }
    case K_NV_WIN:   { int rc = NvWrite(j.target ? 2 : 1); if (rc) err = NvErr(rc); break; }
    case K_AMD: {
        if (j.idx < 0 || j.idx >= (int)g_amd.size() || !g_amd[j.idx].fs) { err = L"FreeSync unavailable"; break; }
        AmdDisp& d = g_amd[j.idx];
        int rc = d.fs->v->SetEnabled(d.fs, j.target ? 1 : 0); if (!AdlxOk(rc)) err = L"AMD error " + std::to_wstring(rc);
        break; }
    case K_WIN: if (!WinVrrWrite(j.target)) err = L"Could not write Windows setting"; break;
    case K_MASTER:
        if (g_nv.present && g_nv.err == 0) { int rc = NvWrite(j.target ? g_cfg.nvOnMode : 0); if (rc) err = NvErr(rc); }
        for (auto& d : g_amd) if (d.supported && d.fs) { int rc = d.fs->v->SetEnabled(d.fs, j.target ? 1 : 0); if (!AdlxOk(rc) && err.empty()) err = L"AMD error " + std::to_wstring(rc); }
        break;
    }
}

static DWORD WINAPI WorkerProc(LPVOID) {
    DetectGpus();
    for (;;) {
        WaitForSingleObject(g_jobEvent, INFINITE);
        for (;;) {
            Job j; bool have = false;
            EnterCriticalSection(&g_cs);
            if (!g_jobs.empty()) { j = g_jobs.front(); g_jobs.erase(g_jobs.begin()); have = true; }
            LeaveCriticalSection(&g_cs);
            if (!have) break;
            std::wstring err; if (j.type == 1) WorkerToggle(j, err);
            NvRead(); AmdRead(); WinVrrRead();
            Snapshot sn; sn.gpus = g_gpus; sn.nv = g_nv; sn.amdPresent = g_amdPresent; sn.amd = g_amd; sn.winVrr = g_winVrr;
            for (auto& d : sn.amd) d.fs = NULL;                  // interface pointers stay private to this thread
            EnterCriticalSection(&g_cs);
            g_snap = sn; if (j.type == 1) g_togglesDone++; if (!err.empty()) g_pendingErr = err;
            LeaveCriticalSection(&g_cs);
            PostMessageW(g_hMain, WM_BACKEND, 0, 0);
        }
    }
    return 0;
}

static void RequestRefresh() { if (g_inflight > 0) return; g_inflight++; Job j; Enqueue(j); }

static bool RowsEqual(const std::vector<Row>& a, const std::vector<Row>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++)
        if (a[i].type != b[i].type || a[i].kind != b[i].kind || a[i].on != b[i].on || a[i].enabled != b[i].enabled || a[i].title != b[i].title || a[i].sub != b[i].sub) return false;
    return true;
}

static void OnBackend() {
    Snapshot sn; std::wstring err; int done;
    EnterCriticalSection(&g_cs); sn = g_snap; err = g_pendingErr; g_pendingErr.clear(); done = g_togglesDone; LeaveCriticalSection(&g_cs);
    if (g_inflight > 0) g_inflight--;
    u_gpus = sn.gpus; u_nv = sn.nv; u_amdPresent = sn.amdPresent; u_amd = sn.amd; u_winVrr = sn.winVrr; u_ready = true;
    bool was = g_toggling; if (done >= g_toggleSent) g_toggling = false;
    std::vector<Row> before; before.swap(g_rows); BuildRows();
    if (!RowsEqual(before, g_rows)) { FitWindow(); InvalidateRect(g_hMain, NULL, FALSE); }   // nothing changed -> no repaint
    if (!err.empty()) ShowMsg(err, 5000);
    else if (was && !g_toggling) ShowMsg(L"Applied", 2000);
}

static void DoToggle(int i) {
    if (!u_ready || g_toggling || i < 0 || i >= (int)g_rows.size() || g_rows[i].type != R_TOGGLE || !g_rows[i].enabled) return;
    Row r = g_rows[i]; bool target = !r.on;
    if (r.kind == K_NV_WIN) { g_cfg.nvOnMode = target ? 2 : 1; ScheduleSave(); }
    g_rows[i].on = target; InvRow(i);                            // instant visual feedback, the worker confirms
    g_toggling = true; g_toggleSent++; g_inflight++;
    ShowMsg(L"Applying...", 20000);
    Job j; j.type = 1; j.kind = r.kind; j.idx = r.idx; j.target = target; Enqueue(j);
}


// ------------------------------------------------------------------ widget geometry / painting
static Layer g_layMain, g_laySettings;

static int WidgetW() { return S(MulDiv(300, std::max(8, g_ui.fontPt), 10)); }
static int MaxScroll() {
    RECT c; GetClientRect(g_hMain, &c);
    return std::max(0, (int)(g_rowsTotal - (c.bottom - HeaderH())));
}
static void ClampScroll() { g_scroll = std::max(0, std::min(g_scroll, MaxScroll())); }

static void FitWindow() {
    if (!g_hMain) return;
    HMONITOR mon = MonitorFromWindow(g_hMain, MONITOR_DEFAULTTONEAREST); MONITORINFO mi = { sizeof mi }; GetMonitorInfoW(mon, &mi);
    int W = WidgetW(), want = HeaderH() + g_rowsTotal, maxH = (int)(mi.rcWork.bottom - mi.rcWork.top) - S(40), H = std::min(want, maxH);
    RECT wr; GetWindowRect(g_hMain, &wr);
    int top = wr.top; if (top + H > mi.rcWork.bottom) top = std::max((int)mi.rcWork.top, (int)mi.rcWork.bottom - H);
    if (W != wr.right - wr.left || H != wr.bottom - wr.top || top != wr.top)
        SetWindowPos(g_hMain, g_ui.topmost ? HWND_TOPMOST : HWND_NOTOPMOST, wr.left, top, W, H, SWP_NOACTIVATE);
    ClampScroll();
}

static RECT BtnRect(int i) { RECT c; GetClientRect(g_hMain, &c); return BtnRectAt(c.right, HeaderH(), i); }
static int HitBtn(int x, int y) {
    for (int i = 0; i < 2; i++) { RECT r = BtnRect(i); POINT p = { x, y }; if (PtInRect(&r, p)) return i + 1; }
    return 0;
}
static int HitRow(int, int y) {
    int hh = HeaderH(); if (y < hh) return -1;
    int cy = y - hh + g_scroll;
    for (int i = 0; i < (int)g_rows.size(); i++)
        if (cy >= g_rowTop[i] && cy < g_rowTop[i] + RowHeight(g_rows[i])) return g_rows[i].type == R_TOGGLE ? i : -1;
    return -1;
}
static RECT RowRect(int i) {
    RECT c; GetClientRect(g_hMain, &c); int top = HeaderH() + g_rowTop[i] - g_scroll;
    return { 0, top, c.right, top + RowHeight(g_rows[i]) };
}
static void InvRow(int i) { if (i >= 0 && i < (int)g_rows.size() && i < (int)g_rowTop.size()) { RECT r = RowRect(i); InvalidateRect(g_hMain, &r, FALSE); } }

static RECT SwitchIn(const RECT& row) { int w = S(42), h = S(22); int cy = (row.top + row.bottom) / 2; return { row.right - S(14) - w, cy - h / 2, row.right - S(14), cy + h / 2 }; }

static std::wstring StatusText() {
    if (!g_msg.empty()) return g_msg;
    if (!u_ready) return L"Detecting GPUs...";
    std::wstring s;
    if (u_nv.present) s += L"NVIDIA";
    if (u_amdPresent) s += (s.empty() ? L"" : L" + ") + std::wstring(L"AMD");
    return s.empty() ? L"Adaptive sync" : s + L" detected";
}

static inline bool Hits(const RECT& a, const RECT& b) { return a.left < b.right && b.left < a.right && a.top < b.bottom && b.top < a.bottom; }

static void DoPaint(HWND h) {
    LayerPaint lp(g_layMain, h, g_ui.opacity * 255 / 100); if (!lp.ok) return;
    HDC dc = lp.dc; int W = lp.W, H = lp.H; Theme t = TH(); int hh = HeaderH();
    FillRc(dc, lp.dirty, t.bg);

    RECT body = { 0, hh, W, H }; lp.Clip(body);
    for (int i = 0; i < (int)g_rows.size(); i++) {
        const Row& r = g_rows[i]; int top = hh + g_rowTop[i] - g_scroll, rh = RowHeight(r);
        RECT full = { 0, top, W, top + rh };
        if (top + rh < hh || top > H || !Hits(full, lp.dirty)) continue;
        if (r.type == R_SECTION) {
            RECT sr = { S(16), top, W - S(16), top + rh - S(4) };
            DrawTxt(dc, g_fSmall, t.ac, r.title, sr, DT_LEFT | DT_BOTTOM);
            RECT ln = { S(16), top + rh - S(1), W - S(16), top + rh }; FillRc(dc, ln, t.line);
        } else if (r.type == R_NOTE) {
            RECT nr = { S(16), top, W - S(16), top + rh };
            DrawTxt(dc, g_fSmall, t.dim, r.title, nr, DT_LEFT | DT_VCENTER);
        } else {
            RECT row = { S(6), top + S(2), W - S(6), top + rh - S(2) };
            bool master = r.kind == K_MASTER;
            if (master) RoundBox(dc, row, Mix(t.bg, t.ac, r.on ? 22 : 10), S(10));
            else if (i == g_hoverRow && r.enabled) RoundBox(dc, row, Mix(t.bg, t.fg, 9), S(10));
            RECT sw = SwitchIn(row);
            COLORREF tc = r.enabled ? t.fg : Mix(t.fg, t.bg, 60);
            RECT nr = { row.left + S(14), row.top + S(6), sw.left - S(10), row.top + S(6) + g_lineH };
            RECT ar = { nr.left, nr.bottom, nr.right, nr.bottom + g_smallH };
            DrawTxt(dc, master ? g_fTitle : g_fMain, tc, r.title, nr, DT_LEFT | DT_TOP);
            DrawTxt(dc, g_fSmall, r.enabled ? t.dim : Mix(t.dim, t.bg, 40), r.sub, ar, DT_LEFT | DT_TOP);
            DrawSwitch(dc, sw, r.on, r.enabled, t);
        }
    }
    int ms = MaxScroll();
    if (ms > 0) {
        int viewH = H - hh, th = std::max((int)S(20), viewH * viewH / g_rowsTotal);
        int ty = hh + (int)((long long)(viewH - th) * g_scroll / ms);
        RECT r = { W - S(5), ty, W - S(2), ty + th }; RoundBox(dc, r, Mix(t.bg, t.fg, 30), S(3));
    }
    lp.Unclip();

    RECT hdr = { 0, 0, W, hh };
    if (Hits(hdr, lp.dirty)) {
        RECT gb = BtnRectAt(W, hh, 0);
        DrawHeaderBar(dc, W, hh, t, L"Adaptive Sync", StatusText(), g_msg.empty() ? t.dim : t.ac, gb.left);
        DrawIconBtn(dc, gb, L"\u2699", g_hoverBtn == 1, false, t);
        DrawIconBtn(dc, BtnRectAt(W, hh, 1), L"\u2715", g_hoverBtn == 2, true, t);
    }
    if (lp.dirty.left <= 1 || lp.dirty.top <= 1 || lp.dirty.right >= W - 1 || lp.dirty.bottom >= H - 1) DrawBorder(dc, W, H, t);
}

static void SettingsRelayout();

static void ApplyLive(bool save = true) {
    RebuildFonts(); LayoutRows(); FitWindow();
    InvalidateRect(g_hMain, NULL, FALSE);
    LayerSetOpacity(g_layMain, g_hMain, g_ui.opacity * 255 / 100);
    SettingsRelayout();
    if (save) ScheduleSave();
}

// ------------------------------------------------------------------ settings window (custom drawn, same style as the widget)
enum { IT_SECTION, IT_SLIDER, IT_COLOR, IT_FONT, IT_TOGGLE, IT_NOTE };
enum { ID_OPAC = 1, ID_DARK, ID_BG, ID_FG, ID_ACC, ID_FONT, ID_TOP, ID_AUTO };

struct SItem { int type = 0, id = 0, a = 0; RECT r = {}; std::wstring label, value; bool on = false, enabled = true; COLORREF col = 0; };

static std::vector<SItem> g_si;
static int g_sContentH = 0, g_sScroll = 0, g_sHover = -1, g_sLayoutW = -1;
static bool g_sDrag = false, g_sTracking = false, g_sDirty = false, g_autoOn = false, g_autoBusy = false, g_sLayoutDirty = true;
static std::wstring g_sMsg;
static const UINT_PTR TMR_SMSG = 2;
static const int SETTINGS_W = 400;

static void SLayout(int W) {
    g_si.clear();
    int y = S(2);
    auto add = [&](int type, int id, int h) -> SItem& {
        SItem it; it.type = type; it.id = id; it.r = { 0, y, W, y + h }; g_si.push_back(std::move(it)); y += h; return g_si.back(); };
    auto section = [&](const wchar_t* s) { y += S(8); add(IT_SECTION, 0, g_smallH + S(10)).label = s; };
    const int rowH = g_lineH + S(16);
    Theme t = TH();

    section(L"APPEARANCE");
    { auto& i = add(IT_SLIDER, ID_OPAC, g_lineH + S(38)); i.label = L"Opacity"; i.value = std::to_wstring(g_ui.opacity) + L"%"; i.a = g_ui.opacity; }
    { auto& i = add(IT_TOGGLE, ID_DARK, rowH); i.label = L"Dark mode"; i.on = g_ui.dark; }
    { auto& i = add(IT_COLOR, ID_BG, rowH); i.label = g_ui.dark ? L"Background (dark)" : L"Background (light)"; i.col = t.bg; }
    { auto& i = add(IT_COLOR, ID_FG, rowH); i.label = g_ui.dark ? L"Text (dark)" : L"Text (light)"; i.col = t.fg; }
    { auto& i = add(IT_COLOR, ID_ACC, rowH); i.label = L"Accent"; i.col = t.ac; }
    { auto& i = add(IT_FONT, ID_FONT, rowH); i.label = L"Font"; i.value = FontLabel(); }
    section(L"BEHAVIOR");
    { auto& i = add(IT_TOGGLE, ID_TOP, rowH); i.label = L"Always on top"; i.on = g_ui.topmost; }
    { auto& i = add(IT_TOGGLE, ID_AUTO, rowH); i.label = L"Start with Windows"; i.on = g_autoOn; }
    section(L"ABOUT");
    add(IT_NOTE, 0, g_smallH + S(12)).label = L"NVIDIA: driver G-SYNC mode (needs administrator)";
    add(IT_NOTE, 0, g_smallH + S(12)).label = L"AMD: FreeSync per display via ADLX (Adrenalin driver)";
    add(IT_NOTE, 0, g_smallH + S(12)).label = L"Restart running games after switching.";
    g_sContentH = y + S(8);
}

static void SEnsure() {
    RECT c; GetClientRect(g_hSettings, &c);
    if (g_sLayoutDirty || c.right != g_sLayoutW) { SLayout(c.right); g_sLayoutW = c.right; g_sLayoutDirty = false; }
}
static int SMaxScroll() { RECT c; GetClientRect(g_hSettings, &c); return std::max(0, (int)(g_sContentH - (c.bottom - HeaderH()))); }
static void SClamp() { g_sScroll = std::max(0, std::min(g_sScroll, SMaxScroll())); }

static void SettingsRelayout() {
    if (!g_hSettings) return;
    HMONITOR mon = MonitorFromWindow(g_hSettings, MONITOR_DEFAULTTONEAREST); MONITORINFO mi = { sizeof mi }; GetMonitorInfoW(mon, &mi);
    int W = S(SETTINGS_W); g_sLayoutDirty = true; SLayout(W); g_sLayoutW = W; g_sLayoutDirty = false;
    int want = HeaderH() + g_sContentH, maxH = (int)(mi.rcWork.bottom - mi.rcWork.top) - S(30), H = std::min(want, maxH);
    RECT wr; GetWindowRect(g_hSettings, &wr);
    int top = wr.top; if (top + H > mi.rcWork.bottom) top = std::max((int)mi.rcWork.top, (int)mi.rcWork.bottom - H);
    if (H != wr.bottom - wr.top || W != wr.right - wr.left || top != wr.top)
        SetWindowPos(g_hSettings, NULL, wr.left, top, W, H, SWP_NOZORDER | SWP_NOACTIVATE);
    SEnsure(); SClamp(); InvalidateRect(g_hSettings, NULL, FALSE);
}

static RECT SwitchRect(const RECT& r) { int pad = S(16), w = S(42), h = S(22); return { r.right - pad - w, (r.top + r.bottom - h) / 2, r.right - pad, (r.top + r.bottom + h) / 2 }; }
static RECT SwatchRect(const RECT& r) { int pad = S(16), w = S(56), h = S(24); return { r.right - pad - w, (r.top + r.bottom - h) / 2, r.right - pad, (r.top + r.bottom + h) / 2 }; }
static RECT FontBtnRect(const RECT& r) { int pad = S(16), h = g_lineH + S(8); return { r.left + pad + S(90), (r.top + r.bottom - h) / 2, r.right - pad, (r.top + r.bottom + h) / 2 }; }
static RECT SliderTrack(const RECT& r) { int pad = S(16); return { r.left + pad + S(8), r.bottom - S(16), r.right - pad - S(8), r.bottom - S(12) }; }

static int SHit(int x, int y) {
    int hh = HeaderH(); if (y < hh) return -1;
    POINT p = { x, y - hh + g_sScroll };
    for (int i = 0; i < (int)g_si.size(); i++) {
        const SItem& it = g_si[i];
        if (it.type == IT_SECTION || it.type == IT_NOTE) continue;
        if (PtInRect(&it.r, p)) return i;
    }
    return -1;
}
static RECT SItemRect(int i) {            // item rectangle in client coordinates
    RECT c; GetClientRect(g_hSettings, &c); int off = HeaderH() - g_sScroll;
    if (i < 0 || i >= (int)g_si.size()) return { 0, 0, 0, 0 };
    RECT r = g_si[i].r; OffsetRect(&r, 0, off); r.right = c.right; return r;
}
static void InvSItem(int i) {
    if (!g_hSettings) return;
    if (i == -2) { RECT c; GetClientRect(g_hSettings, &c); c.bottom = HeaderH(); InvalidateRect(g_hSettings, &c, FALSE); }
    else if (i >= 0) { RECT r = SItemRect(i); InvalidateRect(g_hSettings, &r, FALSE); }
}

static void SettingsMsg(const std::wstring& m) { g_sMsg = m; SetTimer(g_hSettings, TMR_SMSG, 5000, NULL); InvSItem(-2); }

static void SPaint(HWND h) {
    LayerPaint lp(g_laySettings, h, 255); if (!lp.ok) return;
    HDC dc = lp.dc; int W = lp.W, H = lp.H; Theme t = TH(); SEnsure(); SClamp();
    FillRc(dc, lp.dirty, t.bg);
    int hh = HeaderH(); RECT body = { 0, hh, W, H }; lp.Clip(body);
    int off = hh - g_sScroll;
    for (int idx = 0; idx < (int)g_si.size(); idx++) {
        const SItem& it = g_si[idx]; RECT r = it.r; OffsetRect(&r, 0, off);
        if (r.bottom < hh || r.top > H || !Hits(r, lp.dirty)) continue;
        bool hov = idx == g_sHover; int pad = S(16);
        RECT lr = { r.left + pad, r.top, r.right - pad, r.bottom };
        switch (it.type) {
        case IT_SECTION: {
            RECT sr = { pad, r.top + S(4), W - pad, r.bottom };
            DrawTxt(dc, g_fSmall, t.ac, it.label, sr, DT_LEFT | DT_BOTTOM);
            RECT ln = { pad, r.bottom - 1, W - pad, r.bottom }; FillRc(dc, ln, t.line);
            break; }
        case IT_NOTE: DrawTxt(dc, g_fSmall, t.dim, it.label, lr, DT_LEFT | DT_VCENTER); break;
        case IT_SLIDER: {
            RECT top = { lr.left, r.top + S(8), lr.right, r.top + S(8) + g_lineH };
            DrawTxt(dc, g_fMain, t.fg, it.label, top, DT_LEFT | DT_TOP);
            DrawTxt(dc, g_fMain, t.dim, it.value, top, DT_RIGHT | DT_TOP);
            RECT tr = SliderTrack(r);
            RoundBox(dc, tr, Mix(t.bg, t.fg, 20), S(4));
            int kx = tr.left + (tr.right - tr.left) * (it.a - 20) / 80;
            RECT fl = { tr.left, tr.top, kx, tr.bottom }; RoundBox(dc, fl, t.ac, S(4));
            Dot(dc, (float)kx, (tr.top + tr.bottom) / 2.0f, (float)S(8), RGB(255, 255, 255), true, t.ac, (float)S(2));
            break; }
        case IT_TOGGLE:
            if (hov) RoundBox(dc, { S(6), r.top + S(1), W - S(6), r.bottom - S(1) }, Mix(t.bg, t.fg, 7), S(8));
            DrawTxt(dc, g_fMain, t.fg, it.label, lr, DT_LEFT | DT_VCENTER);
            DrawSwitch(dc, SwitchRect(r), it.on, it.enabled, t); break;
        case IT_COLOR:
            if (hov) RoundBox(dc, { S(6), r.top + S(1), W - S(6), r.bottom - S(1) }, Mix(t.bg, t.fg, 7), S(8));
            DrawTxt(dc, g_fMain, t.fg, it.label, lr, DT_LEFT | DT_VCENTER);
            RoundBox(dc, SwatchRect(r), it.col, S(8), true, Mix(t.bg, t.fg, 45));
            break;
        case IT_FONT: {
            DrawTxt(dc, g_fMain, t.fg, it.label, lr, DT_LEFT | DT_VCENTER);
            RECT fb = FontBtnRect(r);
            RoundBox(dc, fb, Mix(t.bg, t.fg, hov ? 18 : 10), S(8));
            RECT tx = fb; tx.left += S(10); tx.right -= S(10);
            DrawTxt(dc, g_fSmall, t.fg, it.value, tx, DT_LEFT | DT_VCENTER);
            break; }
        }
    }
    int ms = SMaxScroll();
    if (ms > 0) {
        int viewH = H - hh, th = std::max((int)S(20), viewH * viewH / g_sContentH);
        int ty = hh + (int)((long long)(viewH - th) * g_sScroll / ms);
        RECT r = { W - S(5), ty, W - S(2), ty + th }; RoundBox(dc, r, Mix(t.bg, t.fg, 30), S(3));
    }
    lp.Unclip();
    RECT hdr = { 0, 0, W, hh };
    if (Hits(hdr, lp.dirty)) {
        RECT cb = BtnRectAt(W, hh, 1);
        DrawHeaderBar(dc, W, hh, t, L"Settings", g_sMsg.empty() ? std::wstring(L"Changes apply instantly") : g_sMsg, g_sMsg.empty() ? t.dim : t.ac, cb.left);
        DrawIconBtn(dc, cb, L"\u2715", g_sHover == -2, true, t);
    }
    if (lp.dirty.left <= 1 || lp.dirty.top <= 1 || lp.dirty.right >= W - 1 || lp.dirty.bottom >= H - 1) DrawBorder(dc, W, H, t);
}

static void SSetSlider(int x) {
    for (int i = 0; i < (int)g_si.size(); i++) if (g_si[i].type == IT_SLIDER) {
        RECT tr = SliderTrack(g_si[i].r);
        int v = 20 + (x - tr.left) * 80 / std::max(1, (int)(tr.right - tr.left));
        v = std::max(20, std::min(v, 100));
        if (v != g_ui.opacity) {
            g_ui.opacity = v; g_sDirty = true;
            g_si[i].a = v; g_si[i].value = std::to_wstring(v) + L"%";
            LayerSetOpacity(g_layMain, g_hMain, v * 255 / 100);          // compositor-only: the widget is not repainted
            InvSItem(i);
        }
        return;
    }
}

static DWORD WINAPI AutoThread(LPVOID p) {
    bool want = (INT_PTR)p != 0; bool ok = SetAutostart(want);
    PostMessageW(g_hMain, WM_AUTODONE, want, ok); return 0;
}

static void SClick(HWND h, int x, int y) {
    int hh = HeaderH();
    RECT c; GetClientRect(h, &c);
    RECT cb = BtnRectAt(c.right, hh, 1); POINT pt = { x, y };
    if (PtInRect(&cb, pt)) { DestroyWindow(h); return; }
    if (y < hh) { ReleaseCapture(); SendMessageW(h, WM_NCLBUTTONDOWN, HTCAPTION, 0); return; }
    SEnsure(); int i = SHit(x, y); if (i < 0) return;
    int type = g_si[i].type, id = g_si[i].id;
    switch (type) {
    case IT_SLIDER: g_sDrag = true; SetCapture(h); SSetSlider(x); break;
    case IT_COLOR: {
        COLORREF& col = id == ID_ACC ? g_ui.accent : id == ID_BG ? (g_ui.dark ? g_ui.bgD : g_ui.bgL) : (g_ui.dark ? g_ui.fgD : g_ui.fgL);
        if (PickColor(h, col)) ApplyLive();
        break; }
    case IT_FONT: if (PickFont(h)) ApplyLive(); break;
    case IT_TOGGLE:
        if (id == ID_DARK) { g_ui.dark = !g_ui.dark; ApplyLive(); }
        else if (id == ID_TOP) { g_ui.topmost = !g_ui.topmost; ApplyLive(); }
        else if (id == ID_AUTO && !g_autoBusy) {
            bool want = !g_autoOn; g_autoOn = want; g_autoBusy = true;
            HANDLE th = CreateThread(NULL, 0, AutoThread, (LPVOID)(INT_PTR)want, 0, NULL);
            if (th) CloseHandle(th); else g_autoBusy = false;
            g_sLayoutDirty = true; SEnsure(); InvSItem(i);
        }
        break;
    }
}

static LRESULT CALLBACK SettingsProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_PAINT: SPaint(h); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_SIZE: g_sLayoutDirty = true; InvalidateRect(h, NULL, FALSE); return 0;
    case WM_LBUTTONDOWN: SClick(h, GET_X_LPARAM(l), GET_Y_LPARAM(l)); return 0;
    case WM_LBUTTONUP:
        if (GetCapture() == h) ReleaseCapture();
        g_sDrag = false;
        if (g_sDirty) { g_sDirty = false; ScheduleSave(); }
        return 0;
    case WM_TIMER:
        if (w == TMR_SMSG) { KillTimer(h, TMR_SMSG); g_sMsg.clear(); InvSItem(-2); }
        return 0;
    case WM_MOUSEMOVE: {
        int x = GET_X_LPARAM(l), y = GET_Y_LPARAM(l);
        if (g_sDrag) { SSetSlider(x); return 0; }
        RECT c; GetClientRect(h, &c); RECT cb = BtnRectAt(c.right, HeaderH(), 1); POINT p = { x, y };
        int hv = PtInRect(&cb, p) ? -2 : SHit(x, y);
        if (hv != g_sHover) { int old = g_sHover; g_sHover = hv; InvSItem(old); InvSItem(hv); }
        if (!g_sTracking) { TRACKMOUSEEVENT te = { sizeof te, TME_LEAVE, h, 0 }; TrackMouseEvent(&te); g_sTracking = true; }
        return 0; }
    case WM_MOUSELEAVE: { g_sTracking = false; int old = g_sHover; g_sHover = -1; InvSItem(old); return 0; }
    case WM_SETCURSOR:
        if (LOWORD(l) == HTCLIENT && g_sHover != -1) { SetCursor(LoadCursorW(NULL, IDC_HAND)); return TRUE; }
        break;
    case WM_MOUSEWHEEL: {
        int old = g_sScroll; g_sScroll -= GET_WHEEL_DELTA_WPARAM(w) * RowH() / 2 / WHEEL_DELTA; SClamp();
        if (old != g_sScroll) InvalidateRect(h, NULL, FALSE);
        return 0; }
    case WM_KEYDOWN: if (w == VK_ESCAPE) DestroyWindow(h); return 0;
    case WM_CLOSE: DestroyWindow(h); return 0;
    case WM_DESTROY: g_hSettings = NULL; g_sHover = -1; g_laySettings.Free(); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static void OpenSettings() {
    if (g_hSettings) { SetForegroundWindow(g_hSettings); return; }
    g_autoOn = AutostartEnabled(); g_sScroll = 0; g_sHover = -1; g_sMsg.clear(); g_sLayoutDirty = true;
    RECT mr; GetWindowRect(g_hMain, &mr);
    HMONITOR mon = MonitorFromWindow(g_hMain, MONITOR_DEFAULTTONEAREST); MONITORINFO mi = { sizeof mi }; GetMonitorInfoW(mon, &mi);
    int ww = S(SETTINGS_W); SLayout(ww);
    int wh = std::min(HeaderH() + g_sContentH, (int)(mi.rcWork.bottom - mi.rcWork.top) - S(30));
    int x = mr.left - ww - S(10); if (x < mi.rcWork.left) x = mr.right + S(10);
    if (x + ww > mi.rcWork.right) x = mi.rcWork.right - ww;
    int y = std::max((int)mi.rcWork.top, std::min((int)mr.top, (int)mi.rcWork.bottom - wh));
    g_hSettings = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST, L"SyncWidgetSettings", L"Adaptive Sync Settings", WS_POPUP, x, y, ww, wh, g_hMain, NULL, g_hInst, NULL);
    ShowWindow(g_hSettings, SW_SHOW); UpdateWindow(g_hSettings); SetForegroundWindow(g_hSettings);
}

// ------------------------------------------------------------------ main window
static void ShowContextMenu(HWND h, int x, int y) {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, 1, L"Settings...");
    AppendMenuW(m, MF_STRING, 2, L"Refresh");
    AppendMenuW(m, MF_STRING | (g_ui.dark ? MF_CHECKED : 0), 3, L"Dark mode");
    AppendMenuW(m, MF_STRING | (g_ui.topmost ? MF_CHECKED : 0), 5, L"Always on top");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, 4, L"Exit");
    POINT p = { x, y }; ClientToScreen(h, &p);
    int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, h, NULL);
    DestroyMenu(m);
    if (cmd == 1) OpenSettings();
    else if (cmd == 2) RequestRefresh();
    else if (cmd == 3) { g_ui.dark = !g_ui.dark; ApplyLive(); }
    else if (cmd == 5) { g_ui.topmost = !g_ui.topmost; ApplyLive(); }
    else if (cmd == 4) DestroyWindow(h);
}

static LRESULT CALLBACK MainProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_PAINT: DoPaint(h); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_SIZE: ClampScroll(); InvalidateRect(h, NULL, FALSE); return 0;
    case WM_TIMER:
        if (w == TMR_REFRESH) RequestRefresh();
        else if (w == TMR_SAVE) { KillTimer(h, TMR_SAVE); SaveConfig(); }
        else if (w == TMR_MSG) { KillTimer(h, TMR_MSG); g_msg.clear(); InvHeader(h); }
        return 0;
    case WM_MOUSEMOVE: {
        int x = GET_X_LPARAM(l), y = GET_Y_LPARAM(l);
        int r = HitRow(x, y), b = HitBtn(x, y);
        if (r != g_hoverRow || b != g_hoverBtn) {
            int oldR = g_hoverRow, oldB = g_hoverBtn; g_hoverRow = r; g_hoverBtn = b;
            if (r != oldR) { InvRow(oldR); InvRow(r); }
            if (b != oldB) InvHeader(h);
        }
        if (!g_tracking) { TRACKMOUSEEVENT t = { sizeof t, TME_LEAVE, h, 0 }; TrackMouseEvent(&t); g_tracking = true; }
        return 0; }
    case WM_MOUSELEAVE: { g_tracking = false; int oldR = g_hoverRow, oldB = g_hoverBtn; g_hoverRow = -1; g_hoverBtn = 0; InvRow(oldR); if (oldB) InvHeader(h); return 0; }
    case WM_SETCURSOR:
        if (LOWORD(l) == HTCLIENT && (g_hoverBtn || (g_hoverRow >= 0 && g_hoverRow < (int)g_rows.size() && g_rows[g_hoverRow].enabled))) { SetCursor(LoadCursorW(NULL, IDC_HAND)); return TRUE; }
        break;
    case WM_MOUSEWHEEL: {
        int old = g_scroll; g_scroll -= GET_WHEEL_DELTA_WPARAM(w) * RowH() / 2 / WHEEL_DELTA; ClampScroll();
        if (old != g_scroll) InvalidateRect(h, NULL, FALSE);
        return 0; }
    case WM_LBUTTONDOWN: {
        int x = GET_X_LPARAM(l), y = GET_Y_LPARAM(l);
        int b = HitBtn(x, y);
        if (b == 1) { OpenSettings(); return 0; }
        if (b == 2) { DestroyWindow(h); return 0; }
        if (y < HeaderH()) { ReleaseCapture(); SendMessageW(h, WM_NCLBUTTONDOWN, HTCAPTION, 0); return 0; }
        int r = HitRow(x, y); if (r >= 0) DoToggle(r);
        return 0; }
    case WM_RBUTTONUP: ShowContextMenu(h, GET_X_LPARAM(l), GET_Y_LPARAM(l)); return 0;
    case WM_EXITSIZEMOVE: { RECT r; GetWindowRect(h, &r); g_cfg.x = r.left; g_cfg.y = r.top; g_cfg.hasPos = true; ScheduleSave(); return 0; }
    case WM_BACKEND: OnBackend(); return 0;
    case WM_AUTODONE:
        g_autoBusy = false;
        if (!l) { g_autoOn = !w; if (g_hSettings) SettingsMsg(L"Could not change startup task (run as admin)"); }
        g_sLayoutDirty = true; if (g_hSettings) { SEnsure(); InvalidateRect(g_hSettings, NULL, FALSE); }
        return 0;
    case WM_DESTROY: g_layMain.Free(); PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int) {
    g_hInst = hInst;
    HANDLE mtx = CreateMutexW(NULL, TRUE, L"Local\\SyncWidgetSingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) return 0;
    SetProcessDPIAware();
    { Gdiplus::GdiplusStartupInput gi; Gdiplus::GdiplusStartup(&g_gdipToken, &gi, NULL); }
    HDC sdc = GetDC(NULL); g_dpi = GetDeviceCaps(sdc, LOGPIXELSY); ReleaseDC(NULL, sdc);

    g_ui.accent = RGB(118, 185, 0);
    InitIni(L"SyncWidget"); LoadConfig(); RebuildFonts();
    InitializeCriticalSection(&g_cs); g_jobEvent = CreateEventW(NULL, FALSE, FALSE, NULL);

    WNDCLASSEXW wc = { sizeof wc }; wc.hInstance = hInst; wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.lpfnWndProc = MainProc; wc.lpszClassName = L"SyncWidgetMain"; RegisterClassExW(&wc);
    wc.lpfnWndProc = SettingsProc; wc.lpszClassName = L"SyncWidgetSettings"; RegisterClassExW(&wc);

    RECT wa; SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    int W = WidgetW(), H = S(150), x = wa.right - W - S(24), y = wa.top + S(24);
    if (g_cfg.hasPos) {
        int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN), vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
        if (g_cfg.x > vx - W + S(60) && g_cfg.x < vx + vw - S(60) && g_cfg.y >= vy && g_cfg.y < vy + vh - S(40)) { x = g_cfg.x; y = g_cfg.y; }
    }
    g_hMain = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | (g_ui.topmost ? WS_EX_TOPMOST : 0), L"SyncWidgetMain", L"Adaptive Sync",
                              WS_POPUP, x, y, W, H, NULL, NULL, hInst, NULL);
    BuildRows(); FitWindow();
    ShowWindow(g_hMain, SW_SHOWNOACTIVATE); UpdateWindow(g_hMain);                 // first frame immediately
    { HANDLE t = CreateThread(NULL, 0, WorkerProc, NULL, 0, NULL); if (t) CloseHandle(t); }
    RequestRefresh();
    SetTimer(g_hMain, TMR_REFRESH, 10000, NULL);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    SaveConfig();
    CloseHandle(mtx);
    return 0;                                                                      // process teardown frees the rest
}
