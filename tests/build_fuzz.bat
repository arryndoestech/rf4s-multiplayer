@echo off
rem Builds and runs the offline fuzz harnesses (tests\fuzz\fz_*.c, engine tests\fuzz\fuzz_engine.c; DESIGN.md
rem section 17 "Fuzz harnesses"). Run from Bash as: cmd //c "C:\abs\path\tests\build_fuzz.bat" [harness ...]
rem   no arguments: build all, run each for FUZZ_SECONDS (default 6) seconds; names: only those (e.g. fz_net)
rem   FUZZ_SEED (default 1) makes the run reproducible; FUZZ_BUILD_ONLY=1 builds without running.
rem A crash saves its input in tests\fuzz_crashes\ (name-kind-hash.bin); reproduce with
rem   ..\build\fuzz\fz_x.exe fuzz_crashes\file.bin     (run from tests\), shrink with  -min file.
rem AddressSanitizer + /RTC1 + coverage counters when the compiler's ASan runs here (on an ARM64 PC the
rem harnesses are built natively for ARM64: x64 ASan does not start under the x64 emulator); otherwise
rem /RTC1 with a guard page behind every input, and no coverage feedback.
setlocal EnableDelayedExpansion
cd /d "%~dp0"
set "VS=C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build"
set "ARCH=x64"
for /f "tokens=3" %%a in ('reg query "HKLM\SYSTEM\CurrentControlSet\Control\Session Manager\Environment" /v PROCESSOR_ARCHITECTURE 2^>nul ^| "%SystemRoot%\System32\findstr.exe" PROCESSOR_ARCHITECTURE') do set "NATIVE=%%a"
if /i "%NATIVE%"=="ARM64" set "ARCH=arm64"
if "%ARCH%"=="arm64" (call "%VS%\vcvarsarm64.bat" >nul) else (call "%VS%\vcvars64.bat" >nul)
if errorlevel 1 (echo FUZZ BUILD FAILED: no compiler & exit /b 1)
if "%FUZZ_SECONDS%"=="" set "FUZZ_SECONDS=6"
if "%FUZZ_SEED%"=="" set "FUZZ_SEED=1"
set "OUT=..\build\fuzz"
if not exist ..\build mkdir ..\build
if not exist %OUT% mkdir %OUT%
if not exist %OUT%\obj mkdir %OUT%\obj
if not exist fuzz_crashes mkdir fuzz_crashes

set "ALL=fz_apsession fz_fontpick fz_sfnt fz_emoteicon fz_launcher fz_report fz_sidecar fz_chat fz_sharedfiles fz_xpress fz_savepack fz_state_sync fz_vitals fz_flight fz_lift fz_rewardbox fz_sessrep"
set "LIST=%*"
if "%LIST%"=="" set "LIST=%ALL%"

rem per-harness extra sources and libraries
set "X_fz_chat=..\src\chat.c"
set "X_fz_sharedfiles=..\src\sharedfiles.c ..\src\xpress.c"
set "X_fz_xpress=..\src\xpress.c"
set "X_fz_savepack=..\src\savepack.c"
set "X_fz_state_sync=..\src\state_sync.c"
set "L_fz_chat=user32.lib"

rem 1. the mode: ASan if a probe built with it starts here
set "MODE=asan"
> %OUT%\obj\probe.c echo int main(void) { return 0; }
cl /nologo /Od /RTC1 /fsanitize=address %OUT%\obj\probe.c /Fo%OUT%\obj\ /Fe:%OUT%\probe.exe >nul 2>nul || set "MODE=plain"
if "%MODE%"=="asan" (
    for /f "delims=" %%d in ('where clang_rt.asan_dynamic-*.dll 2^>nul') do copy /y "%%d" %OUT%\ >nul
    %OUT%\probe.exe >nul 2>nul || set "MODE=plain"
)
if "%MODE%"=="asan" (
    set "CF=/nologo /W4 /Zi /Od /RTC1 /fsanitize=address /DFUZZ_COVERAGE"
    set "COV=/fsanitize-coverage=inline-8bit-counters /fsanitize-coverage=edge"
) else (
    set "CF=/nologo /W4 /Zi /Od /RTC1 /MTd"
    set "COV="
)
echo fuzz: %ARCH%, %MODE% build, %FUZZ_SECONDS% s per harness, seed %FUZZ_SEED%

rem 2. the engine (no coverage: only the harness and what it includes count)
cl %CF% /c fuzz\fuzz_engine.c /Fo%OUT%\obj\fuzz_engine.obj /Fd%OUT%\obj\engine.pdb >%OUT%\obj\engine.txt 2>&1
if errorlevel 1 (type %OUT%\obj\engine.txt & echo FUZZ BUILD FAILED & exit /b 1)

rem 3. the harnesses
set "BUILT="
for %%h in (%LIST%) do (
    if not exist fuzz\%%h.c (echo fuzz: no harness fuzz\%%h.c & exit /b 1)
    if not exist %OUT%\obj\%%h mkdir %OUT%\obj\%%h
    cl %CF% %COV% /I..\src fuzz\%%h.c !X_%%h! %OUT%\obj\fuzz_engine.obj /Fo%OUT%\obj\%%h\ /Fd%OUT%\obj\%%h\ /Fe:%OUT%\%%h.exe /link /INCREMENTAL:NO !L_%%h! >%OUT%\obj\%%h\build.txt 2>&1
    if errorlevel 1 (type %OUT%\obj\%%h\build.txt & echo FUZZ BUILD FAILED: %%h & exit /b 1)
    findstr /r /c:"warning C[0-9]" %OUT%\obj\%%h\build.txt
)
echo BUILT
if "%FUZZ_BUILD_ONLY%"=="1" exit /b 0

rem 4. run each (a crash ends that harness; the others still run)
set "FOUND="
for %%h in (%LIST%) do (
    %OUT%\%%h.exe -t %FUZZ_SECONDS% -s %FUZZ_SEED% -o fuzz_crashes
    if errorlevel 1 (set "FOUND=!FOUND! %%h" & echo fuzz: %%h FOUND A CRASH)
)
if defined FOUND (echo FUZZ FOUND CRASHES in:%FOUND% ^(inputs in tests\fuzz_crashes^) & exit /b 1)
echo FUZZ PASSED
