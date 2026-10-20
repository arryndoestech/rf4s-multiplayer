@echo off
rem Builds build\emotedriver.dll (the proxy). Run from Bash as: cmd //c "C:\abs\path\build.bat"
cd /d "%~dp0"
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not exist build mkdir build
cl /nologo /W4 /O2 /GS- /LD /MT src\proxy.c src\mp.c src\fixes.c src\sidecar.c src\net.c src\state_sync.c src\puppet.c src\sleep.c src\options.c /Fobuild\ /Fe:build\emotedriver.dll /link /NOLOGO user32.lib gdi32.lib ws2_32.lib
if errorlevel 1 (echo BUILD FAILED & exit /b 1)
echo BUILT build\emotedriver.dll
