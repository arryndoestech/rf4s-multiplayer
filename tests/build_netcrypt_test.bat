@echo off
rem Builds and runs the netcrypt test (known answers, handshake, framing, join codes, then net.c over 127.0.0.1).
rem Run from Bash as: cmd //c "C:\abs\path\tests\build_netcrypt_test.bat"   (-v as the argument: net.c's log lines too)
cd /d "%~dp0"
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not exist ..\build\netcrypt_test mkdir ..\build\netcrypt_test
cl /nologo /W4 /O2 /MT /DRELAY_NO_MAIN netcrypt_test.c ..\src\net.c ..\src\netcrypt.c ..\relay\rf4mp_relay.c /Fo..\build\netcrypt_test\ /Fe:..\build\netcrypt_test.exe /link /NOLOGO ws2_32.lib || (echo BUILD FAILED & exit /b 1)
..\build\netcrypt_test.exe %1 || (echo TESTS FAILED & exit /b 1)
echo TESTS PASSED
