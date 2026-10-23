@echo off
rem Builds the headless test guest. Run from Bash as: cmd //c "C:\abs\path\tests\build_bot.bat"
rem It joins as the mod build in build\ (build\buildid.h, written by build.bat).
cd /d "%~dp0"
if not exist ..\build\buildid.h (echo run build.bat first: it writes build\buildid.h & exit /b 1)
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not exist ..\build\bot mkdir ..\build\bot
cl /nologo /W4 /O2 bot_guest.c ..\src\net.c ..\src\netcrypt.c ..\src\state_sync.c ..\src\version.c /I..\src /I..\build /Fo..\build\bot\ /Fe:..\build\bot_guest.exe /link user32.lib || (echo BUILD FAILED & exit /b 1)
echo BUILT
