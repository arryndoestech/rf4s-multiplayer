@echo off
rem Builds build\rf4mp_relay.exe, the optional UDP relay (DESIGN.md section 4, Relay). Run from Bash as:
rem   cmd //c "C:\abs\path\relay\build_relay.bat"
rem On Linux (a VPS), from the repository root: cc -O2 -o rf4mp_relay relay/rf4mp_relay.c
cd /d "%~dp0"
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not exist ..\build\relay mkdir ..\build\relay
cl /nologo /W4 /O2 /MT /Brepro rf4mp_relay.c /Fo..\build\relay\ /Fe:..\build\rf4mp_relay.exe /link /NOLOGO /Brepro ws2_32.lib || (echo BUILD FAILED & exit /b 1)
echo BUILT build\rf4mp_relay.exe
