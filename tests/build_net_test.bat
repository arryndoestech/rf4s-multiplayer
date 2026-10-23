@echo off
rem Builds and runs the net.c unit test. Run from Bash as: cmd //c "C:\abs\path\tests\build_net_test.bat"
cd /d "%~dp0"
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not exist ..\build\net_test mkdir ..\build\net_test
cl /nologo /W4 /O2 /MT net_test.c ..\src\net.c ..\src\netcrypt.c /Fo..\build\net_test\ /Fe:..\build\net_test.exe /link /NOLOGO ws2_32.lib || (echo BUILD FAILED & exit /b 1)
..\build\net_test.exe || (echo TESTS FAILED & exit /b 1)
echo TESTS PASSED
