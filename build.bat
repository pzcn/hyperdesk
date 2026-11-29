@echo off
setlocal
call "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 (
    echo [ERROR] Failed to initialize MSVC x64 toolchain.
    exit /b 1
)

if not exist build mkdir build

echo [Build] Compiling core engine src\main.cpp (C++20 + AVX2)...
cl.exe /nologo /c /std:c++20 /O2 /Oi /arch:AVX2 /EHsc /utf-8 /W3 src\main.cpp /Fo:build\main.obj
if errorlevel 1 exit /b 1

echo [Build] Linking build\oss.exe...
set OSS_BIN=build\oss.exe
link.exe /nologo build\main.obj /OUT:build\oss.exe /SUBSYSTEM:CONSOLE d3d11.lib dxgi.lib mfplat.lib mf.lib mfuuid.lib strmiids.lib ws2_32.lib avrt.lib winmm.lib user32.lib gdi32.lib ole32.lib oleaut32.lib >nul 2>&1
if errorlevel 1 (
    del /f /q build\oss.old.exe >nul 2>&1
    move /y build\oss.exe build\oss.old.exe >nul 2>&1
    link.exe /nologo build\main.obj /OUT:build\oss.exe /SUBSYSTEM:CONSOLE d3d11.lib dxgi.lib mfplat.lib mf.lib mfuuid.lib strmiids.lib ws2_32.lib avrt.lib winmm.lib user32.lib gdi32.lib ole32.lib oleaut32.lib >nul 2>&1
    if errorlevel 1 (
        echo [WARN] build\oss.exe is in use/locked; linking build\oss_next.exe instead.
        set OSS_BIN=build\oss_next.exe
        link.exe /nologo build\main.obj /OUT:build\oss_next.exe /SUBSYSTEM:CONSOLE d3d11.lib dxgi.lib mfplat.lib mf.lib mfuuid.lib strmiids.lib ws2_32.lib avrt.lib winmm.lib user32.lib gdi32.lib ole32.lib oleaut32.lib
        if errorlevel 1 exit /b 1
    )
)

echo [Build] Compiling GUI launcher src\gui_main.cpp...
cl.exe /nologo /c /std:c++20 /O2 /EHsc /utf-8 /W3 src\gui_main.cpp /Fo:build\gui_main.obj
if errorlevel 1 exit /b 1

echo [Build] Linking build\oss_gui.exe...
set GUI_BIN=build\oss_gui.exe
link.exe /nologo build\gui_main.obj /OUT:build\oss_gui.exe /SUBSYSTEM:WINDOWS user32.lib gdi32.lib comctl32.lib ws2_32.lib shell32.lib >nul 2>&1
if errorlevel 1 (
    del /f /q build\oss_gui.old.exe >nul 2>&1
    move /y build\oss_gui.exe build\oss_gui.old.exe >nul 2>&1
    link.exe /nologo build\gui_main.obj /OUT:build\oss_gui.exe /SUBSYSTEM:WINDOWS user32.lib gdi32.lib comctl32.lib ws2_32.lib shell32.lib >nul 2>&1
    if errorlevel 1 (
        echo [WARN] build\oss_gui.exe is in use/locked; linking build\oss_gui_next.exe instead.
        set GUI_BIN=build\oss_gui_next.exe
        link.exe /nologo build\gui_main.obj /OUT:build\oss_gui_next.exe /SUBSYSTEM:WINDOWS user32.lib gdi32.lib comctl32.lib ws2_32.lib shell32.lib
        if errorlevel 1 exit /b 1
    )
)

echo [Build] Success: %OSS_BIN% and %GUI_BIN%
