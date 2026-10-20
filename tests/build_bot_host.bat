@echo off
rem Builds the headless test host (quick-join tests with the game as the guest). Run from Bash as: cmd //c "C:\abs\path\tests\build_bot_host.bat"
cd /d "%~dp0"
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not exist ..\build\bot_host mkdir ..\build\bot_host
cl /nologo /W4 /O2 bot_host.c ..\src\net.c ..\src\savepack.c /I..\src /Fo..\build\bot_host\ /Fe:..\build\bot_host.exe /link ws2_32.lib || (echo BUILD FAILED & exit /b 1)
echo BUILT
