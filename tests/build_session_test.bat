@echo off
rem Builds the bots and runs the 3+ player session test (bot host + bot guests, about 35 s).
rem Run from Bash as: cmd //c "C:\abs\path\tests\build_session_test.bat"  (needs build.bat run once: build\buildid.h)
cd /d "%~dp0"
call "%~dp0build_bot.bat" >nul 2>nul || (echo bot_guest BUILD FAILED & exit /b 1)
cd /d "%~dp0"
call "%~dp0build_bot_host.bat" >nul 2>nul || (echo bot_host BUILD FAILED & exit /b 1)
cd /d "%~dp0"
rem the bots' builds already set up the compiler in this shell
where cl >nul 2>nul || call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not exist ..\build\session mkdir ..\build\session
cl /nologo /W4 session_test.c /I..\src /I..\build /Fo..\build\session\ /Fe:..\build\session_test.exe || (echo BUILD FAILED & exit /b 1)
..\build\session_test.exe || (echo TESTS FAILED & exit /b 1)
echo TESTS PASSED
