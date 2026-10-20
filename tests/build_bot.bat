@echo off
rem Builds the headless test guest. Run from Bash as: cmd //c "C:\abs\path\tests\build_bot.bat"
cd /d "%~dp0"
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not exist ..\build\bot mkdir ..\build\bot
cl /nologo /W4 /O2 bot_guest.c ..\src\net.c ..\src\state_sync.c /I..\src /Fo..\build\bot\ /Fe:..\build\bot_guest.exe || (echo BUILD FAILED & exit /b 1)
echo BUILT
