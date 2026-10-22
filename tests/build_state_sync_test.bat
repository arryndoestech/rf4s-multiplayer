@echo off
rem Builds and runs the state_sync engine test. Run from Bash as: cmd //c "C:\abs\path\tests\build_state_sync_test.bat"
cd /d "%~dp0"
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not exist ..\build\sst mkdir ..\build\sst
cl /nologo /W4 /WX /Zi state_sync_test.c ..\src\state_sync.c ..\src\desync.c /DDESYNC_OFFLINE /I..\src /Fo..\build\sst\ /Fd..\build\sst\ /Fe:..\build\state_sync_test.exe || (echo BUILD FAILED & exit /b 1)
echo BUILT
..\build\state_sync_test.exe
if errorlevel 1 (echo TEST FAILED & exit /b 1)
echo TEST PASSED
