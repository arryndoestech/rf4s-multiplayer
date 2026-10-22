/* emotedriver.dll for a direct start (rf4mp.exe --install-direct-start; DESIGN.md section 1 "Direct start").
 *
 * Tools that start RF4S.exe themselves (the Archipelago client starts it suspended, patches it and resumes
 * it) never go through rf4mp.exe, so the mod would not load. With the direct start installed, the game
 * folder's emotedriver.dll is this stub and the game's own is renamed emotedriver_game.dll. The stub
 * imports rf4mpdriver.dll, so the loader maps and initializes the mod (mp_init) before the stub and before
 * any game code, and every export forwards to emotedriver_game.dll. Started through rf4mp.exe the game
 * imports rf4mpdriver.dll, whose forwarders name "emotedriver": that is this stub again, and the mod is the
 * same module, so it still loads once. The exported marker lets rf4mp.exe and install.py tell the stub
 * from the game's own DLL. */
#pragma comment(linker, "/export:??0IEmoteDevice@@QEAA@AEBV0@@Z=emotedriver_game.??0IEmoteDevice@@QEAA@AEBV0@@Z,@1")
#pragma comment(linker, "/export:??0IEmoteDevice@@QEAA@XZ=emotedriver_game.??0IEmoteDevice@@QEAA@XZ,@2")
#pragma comment(linker, "/export:??0IEmotePlayer@@QEAA@AEBV0@@Z=emotedriver_game.??0IEmotePlayer@@QEAA@AEBV0@@Z,@3")
#pragma comment(linker, "/export:??0IEmotePlayer@@QEAA@XZ=emotedriver_game.??0IEmotePlayer@@QEAA@XZ,@4")
#pragma comment(linker, "/export:??1IEmoteDevice@@UEAA@XZ=emotedriver_game.??1IEmoteDevice@@UEAA@XZ,@5")
#pragma comment(linker, "/export:??1IEmotePlayer@@UEAA@XZ=emotedriver_game.??1IEmotePlayer@@UEAA@XZ,@6")
#pragma comment(linker, "/export:??4IEmoteDevice@@QEAAAEAV0@AEBV0@@Z=emotedriver_game.??4IEmoteDevice@@QEAAAEAV0@AEBV0@@Z,@7")
#pragma comment(linker, "/export:??4IEmotePlayer@@QEAAAEAV0@AEBV0@@Z=emotedriver_game.??4IEmotePlayer@@QEAAAEAV0@AEBV0@@Z,@8")
#pragma comment(linker, "/export:??_7IEmoteDevice@@6B@=emotedriver_game.??_7IEmoteDevice@@6B@,@9")
#pragma comment(linker, "/export:??_7IEmotePlayer@@6B@=emotedriver_game.??_7IEmotePlayer@@6B@,@10")
#pragma comment(linker, "/export:?EmoteCheckValidObject@@YA_NPEBEI@Z=emotedriver_game.?EmoteCheckValidObject@@YA_NPEBEI@Z,@11")
#pragma comment(linker, "/export:?EmoteCreate@@YAPEAVIEmoteDevice@@AEBUInitParam@1@@Z=emotedriver_game.?EmoteCreate@@YAPEAVIEmoteDevice@@AEBUInitParam@1@@Z,@12")
#pragma comment(linker, "/export:?EmoteFilterTexture@@YAXPEAEIP6AX0I@Z@Z=emotedriver_game.?EmoteFilterTexture@@YAXPEAEIP6AX0I@Z@Z,@13")
#pragma comment(linker, "/export:?EmoteGetBuildDateTime@@YAPEBDXZ=emotedriver_game.?EmoteGetBuildDateTime@@YAPEBDXZ,@14")
#pragma comment(linker, "/export:?EmoteGetSDKVersion@@YAPEBDXZ=emotedriver_game.?EmoteGetSDKVersion@@YAPEBDXZ,@15")
#pragma comment(linker, "/export:glAsciiFinalize=emotedriver_game.glAsciiFinalize,@16")
#pragma comment(linker, "/export:glAsciiInitialize=emotedriver_game.glAsciiInitialize,@17")
#pragma comment(linker, "/export:glAsciiPrintf=emotedriver_game.glAsciiPrintf,@18")
#pragma comment(linker, "/export:glAsciiPutString=emotedriver_game.glAsciiPutString,@19")

#include <windows.h>

__declspec(dllimport) int rf4mp_direct_start_stub_loaded(void);   /* proxy.c */
__declspec(dllexport) const char rf4mp_direct_start_marker[] = "RF4MP-DIRECT-START-STUB-1";

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        rf4mp_direct_start_stub_loaded();   /* the import that makes the loader map the mod first */
    }
    return TRUE;
}
