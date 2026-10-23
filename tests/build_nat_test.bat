@echo off
rem Builds and runs the NAT traversal test (join codes, STUN, hole punching, the relay; all on 127.0.0.1).
rem Run from Bash as: cmd //c "C:\abs\path\tests\build_nat_test.bat"
cd /d "%~dp0"
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not exist ..\build\nat_test mkdir ..\build\nat_test
cl /nologo /W4 /O2 /MT /DRELAY_NO_MAIN nat_test.c ..\src\net.c ..\src\netcrypt.c ..\relay\rf4mp_relay.c /Fo..\build\nat_test\ /Fe:..\build\nat_test.exe /link /NOLOGO ws2_32.lib || (echo BUILD FAILED & exit /b 1)
..\build\nat_test.exe || (echo TESTS FAILED & exit /b 1)
echo TESTS PASSED
