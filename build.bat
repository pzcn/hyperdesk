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
link.exe /nologo build\main.obj /OUT:build\oss.exe /SUBSYSTEM:CONSOLE d3d11.lib d3dcompiler.lib dxgi.lib mfplat.lib mf.lib mfuuid.lib strmiids.lib ws2_32.lib avrt.lib winmm.lib user32.lib gdi32.lib ole32.lib oleaut32.lib
if errorlevel 1 exit /b 1

echo [Build] Compiling GUI launcher src\gui_main.cpp...
cl.exe /nologo /c /std:c++20 /O2 /EHsc /utf-8 /W3 src\gui_main.cpp /Fo:build\gui_main.obj
if errorlevel 1 exit /b 1

echo [Build] Linking build\oss_gui.exe...
link.exe /nologo build\gui_main.obj /OUT:build\oss_gui.exe /SUBSYSTEM:WINDOWS user32.lib gdi32.lib comctl32.lib ws2_32.lib shell32.lib
if errorlevel 1 exit /b 1

echo [Build] Success: build\oss.exe and build\oss_gui.exe
