@echo off
rem Builds the UPnP / NAT-PMP probe. Run from Bash as: cmd //c "C:\abs\path\tests\build_upnp_probe.bat"
rem   build\upnp_probe.exe [port] [hold_seconds]   real router;  build\upnp_probe.exe --selftest   fake IGD
cd /d "%~dp0"
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not exist ..\build\upnp mkdir ..\build\upnp
cl /nologo /W4 /O2 upnp_probe.c /I..\src /Fo..\build\upnp\ /Fe:..\build\upnp_probe.exe || (echo BUILD FAILED & exit /b 1)
echo BUILT
