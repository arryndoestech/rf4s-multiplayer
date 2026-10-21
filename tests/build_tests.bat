@echo off
rem Builds and runs the standalone tests. Run from Bash as: cmd //c "C:\abs\path\tests\build_tests.bat"
cd /d "%~dp0"
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not exist ..\build mkdir ..\build
cl /nologo /W4 sidecar_test.c ..\src\sidecar.c /Fo..\build\ /Fe:..\build\sidecar_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 sharedfiles_test.c ..\src\sharedfiles.c ..\src\xpress.c /I..\src /Fo..\build\ /Fe:..\build\sharedfiles_test.exe || (echo BUILD FAILED & exit /b 1)
echo BUILT
