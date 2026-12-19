@echo off
rem Optimized build with MinGW-w64 (g++ and windres on PATH)
windres app.rc -O coff -o app.res.o || exit /b 1
g++ -O3 -flto -std=c++17 -fno-exceptions -fno-rtti -fno-asynchronous-unwind-tables -ffunction-sections -fdata-sections -municode -mwindows -static -static-libgcc -static-libstdc++ -Wl,--gc-sections -s SyncWidget.cpp app.res.o -o SyncWidget.exe -lcomdlg32 -lshell32 -lgdi32 -luser32 -ladvapi32 -lole32 -lgdiplus -ldxgi -luuid
