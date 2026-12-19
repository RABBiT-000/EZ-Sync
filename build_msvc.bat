@echo off
rem Run from an "x64 Native Tools Command Prompt for VS"; builds both widgets with /O2 /GL /LTCG
rc /nologo app.rc || exit /b 1
rc /nologo dns.rc || exit /b 1
cl /nologo /O2 /GL /EHsc /std:c++17 /DUNICODE /D_UNICODE SyncWidget.cpp app.res /link /LTCG /OPT:REF /OPT:ICF /MANIFEST:NO /SUBSYSTEM:WINDOWS /OUT:SyncWidget.exe || exit /b 1
cl /nologo /O2 /GL /EHsc /std:c++17 /DUNICODE /D_UNICODE DnsWidget.cpp dns.res /link /LTCG /OPT:REF /OPT:ICF /MANIFEST:NO /SUBSYSTEM:WINDOWS /OUT:DnsWidget.exe
