/* rf4mpdriver.dll: the mod, loaded in place of emotedriver.dll. The launcher (launcher.c) starts
 * RF4S.exe suspended and renames its import of "emotedriver.dll" to "rf4mpdriver.dll" in memory, so
 * the loader maps this DLL before any game code runs; every export forwards to the game's untouched
 * emotedriver.dll. Nothing in the game folder is replaced. */
#pragma comment(linker, "/export:??0IEmoteDevice@@QEAA@AEBV0@@Z=emotedriver.??0IEmoteDevice@@QEAA@AEBV0@@Z,@1")
#pragma comment(linker, "/export:??0IEmoteDevice@@QEAA@XZ=emotedriver.??0IEmoteDevice@@QEAA@XZ,@2")
#pragma comment(linker, "/export:??0IEmotePlayer@@QEAA@AEBV0@@Z=emotedriver.??0IEmotePlayer@@QEAA@AEBV0@@Z,@3")
#pragma comment(linker, "/export:??0IEmotePlayer@@QEAA@XZ=emotedriver.??0IEmotePlayer@@QEAA@XZ,@4")
#pragma comment(linker, "/export:??1IEmoteDevice@@UEAA@XZ=emotedriver.??1IEmoteDevice@@UEAA@XZ,@5")
#pragma comment(linker, "/export:??1IEmotePlayer@@UEAA@XZ=emotedriver.??1IEmotePlayer@@UEAA@XZ,@6")
#pragma comment(linker, "/export:??4IEmoteDevice@@QEAAAEAV0@AEBV0@@Z=emotedriver.??4IEmoteDevice@@QEAAAEAV0@AEBV0@@Z,@7")
#pragma comment(linker, "/export:??4IEmotePlayer@@QEAAAEAV0@AEBV0@@Z=emotedriver.??4IEmotePlayer@@QEAAAEAV0@AEBV0@@Z,@8")
#pragma comment(linker, "/export:??_7IEmoteDevice@@6B@=emotedriver.??_7IEmoteDevice@@6B@,@9")
#pragma comment(linker, "/export:??_7IEmotePlayer@@6B@=emotedriver.??_7IEmotePlayer@@6B@,@10")
#pragma comment(linker, "/export:?EmoteCheckValidObject@@YA_NPEBEI@Z=emotedriver.?EmoteCheckValidObject@@YA_NPEBEI@Z,@11")
#pragma comment(linker, "/export:?EmoteCreate@@YAPEAVIEmoteDevice@@AEBUInitParam@1@@Z=emotedriver.?EmoteCreate@@YAPEAVIEmoteDevice@@AEBUInitParam@1@@Z,@12")
#pragma comment(linker, "/export:?EmoteFilterTexture@@YAXPEAEIP6AX0I@Z@Z=emotedriver.?EmoteFilterTexture@@YAXPEAEIP6AX0I@Z@Z,@13")
#pragma comment(linker, "/export:?EmoteGetBuildDateTime@@YAPEBDXZ=emotedriver.?EmoteGetBuildDateTime@@YAPEBDXZ,@14")
#pragma comment(linker, "/export:?EmoteGetSDKVersion@@YAPEBDXZ=emotedriver.?EmoteGetSDKVersion@@YAPEBDXZ,@15")
#pragma comment(linker, "/export:glAsciiFinalize=emotedriver.glAsciiFinalize,@16")
#pragma comment(linker, "/export:glAsciiInitialize=emotedriver.glAsciiInitialize,@17")
#pragma comment(linker, "/export:glAsciiPrintf=emotedriver.glAsciiPrintf,@18")
#pragma comment(linker, "/export:glAsciiPutString=emotedriver.glAsciiPutString,@19")

#include <windows.h>

void mp_init(void);
void mp_shutdown(void);
void mp_log(const char *fmt, ...);

/* directstart.c's import: the emotedriver.dll stub of a direct start calls it from its DllMain, after this
 * DLL's DllMain (the loader initializes the stub's import first) */
__declspec(dllexport) int rf4mp_direct_start_stub_loaded(void)
{
    mp_log("emotedriver.dll is the direct-start stub (the game's own is emotedriver_game.dll)");
    return 1;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        mp_init();
    } else if (reason == DLL_PROCESS_DETACH) {
        mp_shutdown();
    }
    return TRUE;
}
