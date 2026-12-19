Adaptive Sync Widget (G-SYNC / FreeSync) - Win32, 64-bit
========================================================
Run SyncWidget.exe (asks for administrator rights; NVIDIA's driver profile needs them).

What it controls
- NVIDIA: the driver's "Enable G-SYNC globally" setting (NVAPI DRS, setting 0x1194F158):
  off / fullscreen / fullscreen + windowed. Toggle "Windowed mode" picks the second.
- AMD: FreeSync per display through ADLX (amdadlx64.dll, installed with Adrenalin).
  Displays without FreeSync are shown greyed out.
- Windows: per-user "Variable refresh rate / optimizations for windowed games".
- The top "G-SYNC / FreeSync" switch turns all NVIDIA + AMD features on or off at once.
Restart running games after switching.

UI: click a row to toggle it, drag the header to move, right-click for menu.
Gear icon: opacity, dark/light mode, background/text/accent colors, font, always on top,
start with Windows (elevated Task Scheduler task, no UAC prompt). Settings: %APPDATA%\SyncWidget\config.ini

Rebuild: build_mingw.bat or build_msvc.bat. NVAPI and ADLX are loaded at runtime; no SDK needed to build.
