@echo off
rem Builds build\rf4mpdriver.dll (the mod) and build\rf4mp.exe (the launcher). Run from Bash as: cmd //c "C:\abs\path\build.bat"
cd /d "%~dp0"
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not exist build mkdir build
if not exist build\imgui mkdir build\imgui
cl /nologo /c /W0 /O2 /DNDEBUG /GS- /MT /EHsc /Ithird_party\imgui third_party\imgui\imgui.cpp third_party\imgui\imgui_draw.cpp third_party\imgui\imgui_tables.cpp third_party\imgui\imgui_widgets.cpp third_party\imgui\backends\imgui_impl_opengl3.cpp third_party\imgui\backends\imgui_impl_win32.cpp /Fobuild\imgui\ || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 /O2 /DNDEBUG /GS- /LD /MT /EHsc /Ithird_party\imgui src\proxy.c src\mp.c src\fixes.c src\sidecar.c src\net.c src\state_sync.c src\puppet.c src\sleep.c src\options.c src\pvp.c src\locks.c src\world.c src\events.c src\monsters.c src\upnp.c src\companions.c src\npcs.c src\charmodel.c src\savepack.c src\quickjoin.c src\grounditems.c src\overlay.cpp src\hud.cpp build\imgui\*.obj /Fobuild\ /Fe:build\rf4mpdriver.dll /link /NOLOGO user32.lib gdi32.lib ws2_32.lib
if errorlevel 1 (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 /O2 /DNDEBUG /MT src\launcher.c /Fobuild\ /Fe:build\rf4mp.exe /link /NOLOGO /SUBSYSTEM:WINDOWS user32.lib
if errorlevel 1 (echo BUILD FAILED & exit /b 1)
echo BUILT build\rf4mpdriver.dll build\rf4mp.exe
