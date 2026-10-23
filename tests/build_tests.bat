@echo off
rem Builds and runs the standalone tests. Run from Bash as: cmd //c "C:\abs\path\tests\build_tests.bat"
cd /d "%~dp0"
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not exist ..\build mkdir ..\build
cl /nologo /W4 sidecar_test.c ..\src\sidecar.c /Fo..\build\ /Fe:..\build\sidecar_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 sharedfiles_test.c ..\src\sharedfiles.c ..\src\xpress.c /I..\src /Fo..\build\ /Fe:..\build\sharedfiles_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 chat_test.c ..\src\chat.c /I..\src /Fo..\build\ /Fe:..\build\chat_test.exe || (echo BUILD FAILED & exit /b 1)
rem cjkchat: the font atlas logic (fontpick_logic.h)
cl /nologo /W4 font_test.c /I..\src /Fo..\build\ /Fe:..\build\font_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 proto_test.c /I..\src /Fo..\build\ /Fe:..\build\proto_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 scenefight_test.c /I..\src /Fo..\build\ /Fe:..\build\scenefight_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 bossform_test.c /I..\src /Fo..\build\ /Fe:..\build\bossform_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 requests_test.c /I..\src /Fo..\build\ /Fe:..\build\requests_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 events_test.c /I..\src /Fo..\build\ /Fe:..\build\events_test.exe user32.lib || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 relations_test.c /I..\src /Fo..\build\ /Fe:..\build\relations_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 worldobj_test.c /I..\src /Fo..\build\ /Fe:..\build\worldobj_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 flight_test.c /I..\src /Fo..\build\ /Fe:..\build\flight_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 portrait_test.c /I..\src /Fo..\build\ /Fe:..\build\portrait_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 castrules_test.c /I..\src /Fo..\build\ /Fe:..\build\castrules_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 uilayout_test.c /I..\src /Fo..\build\ /Fe:..\build\uilayout_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 vitals_test.c /I..\src /Fo..\build\ /Fe:..\build\vitals_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 spellfx_test.c /I..\src /Fo..\build\ /Fe:..\build\spellfx_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 lift_test.c /I..\src /Fo..\build\ /Fe:..\build\lift_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 furn_test.c /I..\src /Fo..\build\ /Fe:..\build\furn_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 fault_test.c /I..\src /Fo..\build\ /Fe:..\build\fault_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 report_test.c ..\src\zipwrite.c /I..\src /Fo..\build\ /Fe:..\build\report_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 crashdump_test.c ..\src\crashdump.c /I..\src /Fo..\build\ /Fe:..\build\crashdump_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 launcher_test.c /I..\src /Fo..\build\ /Fe:..\build\launcher_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 joinauth_test.c /I..\src /Fo..\build\ /Fe:..\build\joinauth_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 pvp_crate_test.c /I..\src /Fo..\build\ /Fe:..\build\pvp_crate_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 apsession_test.c /I..\src /Fo..\build\ /Fe:..\build\apsession_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 sessrep_test.c /I..\src /Fo..\build\ /Fe:..\build\sessrep_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 hpscale_test.c /I..\src /Fo..\build\ /Fe:..\build\hpscale_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 lvlscale_test.c /I..\src /Fo..\build\ /Fe:..\build\lvlscale_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 bossaggro_test.c /I..\src /Fo..\build\ /Fe:..\build\bossaggro_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 rewardbox_test.c /I..\src /Fo..\build\ /Fe:..\build\rewardbox_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 pad_test.c /I..\src /Fo..\build\ /Fe:..\build\pad_test.exe || (echo BUILD FAILED & exit /b 1)
rem emoteicons: the emote pictures (emoteicon_logic.h: .texture frames, BC7)
cl /nologo /W4 emoteicon_test.c /I..\src /Fo..\build\ /Fe:..\build\emoteicon_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 clock_test.c /I..\src /Fo..\build\ /Fe:..\build\clock_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 stats_test.c /I..\src /Fo..\build\ /Fe:..\build\stats_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 netsave_test.c /I..\src /Fo..\build\ /Fe:..\build\netsave_test.exe || (echo BUILD FAILED & exit /b 1)
if not exist ..\build\mrt mkdir ..\build\mrt
cl /nologo /W4 /WX mapreveal_test.c ..\src\state_sync.c /I..\src /Fo..\build\mrt\ /Fe:..\build\mapreveal_test.exe || (echo BUILD FAILED & exit /b 1)
cl /nologo /W4 noescape_test.c /I..\src /Fo..\build\ /Fe:..\build\noescape_test.exe || (echo BUILD FAILED & exit /b 1)
rem stunfx: the dizzy chicks bookkeeping
cl /nologo /W4 stunfx_test.c /I..\src /Fo..\build\ /Fe:..\build\stunfx_test.exe || (echo BUILD FAILED & exit /b 1)
echo BUILT
set "FAILED="
..\build\sidecar_test.exe || set "FAILED=1"
..\build\sharedfiles_test.exe || set "FAILED=1"
..\build\chat_test.exe || set "FAILED=1"
..\build\font_test.exe || set "FAILED=1"
..\build\proto_test.exe || set "FAILED=1"
..\build\scenefight_test.exe || set "FAILED=1"
..\build\bossform_test.exe || set "FAILED=1"
..\build\requests_test.exe || set "FAILED=1"
..\build\events_test.exe || set "FAILED=1"
..\build\relations_test.exe || set "FAILED=1"
..\build\worldobj_test.exe || set "FAILED=1"
..\build\flight_test.exe || set "FAILED=1"
..\build\portrait_test.exe || set "FAILED=1"
..\build\castrules_test.exe || set "FAILED=1"
..\build\uilayout_test.exe || set "FAILED=1"
..\build\vitals_test.exe || set "FAILED=1"
..\build\spellfx_test.exe || set "FAILED=1"
..\build\lift_test.exe || set "FAILED=1"
..\build\furn_test.exe || set "FAILED=1"
..\build\fault_test.exe || set "FAILED=1"
..\build\report_test.exe || set "FAILED=1"
..\build\crashdump_test.exe || set "FAILED=1"
..\build\launcher_test.exe || set "FAILED=1"
..\build\joinauth_test.exe || set "FAILED=1"
..\build\pvp_crate_test.exe || set "FAILED=1"
..\build\apsession_test.exe || set "FAILED=1"
..\build\sessrep_test.exe || set "FAILED=1"
..\build\hpscale_test.exe || set "FAILED=1"
..\build\lvlscale_test.exe || set "FAILED=1"
..\build\bossaggro_test.exe || set "FAILED=1"
..\build\rewardbox_test.exe || set "FAILED=1"
..\build\pad_test.exe || set "FAILED=1"
..\build\emoteicon_test.exe || set "FAILED=1"
..\build\clock_test.exe || set "FAILED=1"
..\build\stats_test.exe || set "FAILED=1"
..\build\netsave_test.exe || set "FAILED=1"
..\build\mapreveal_test.exe || set "FAILED=1"
..\build\noescape_test.exe || set "FAILED=1"
..\build\stunfx_test.exe || set "FAILED=1"
if defined FAILED (echo TESTS FAILED & exit /b 1)
echo TESTS PASSED
