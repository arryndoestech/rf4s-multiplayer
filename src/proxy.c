/* emotedriver.dll proxy: RF4S.exe imports EmoteCreate from emotedriver.dll, so this DLL loads
 * before any game code runs. Every export forwards to the original, renamed emotedriver_orig.dll. */
#pragma comment(linker, "/export:??0IEmoteDevice@@QEAA@AEBV0@@Z=emotedriver_orig.??0IEmoteDevice@@QEAA@AEBV0@@Z,@1")
#pragma comment(linker, "/export:??0IEmoteDevice@@QEAA@XZ=emotedriver_orig.??0IEmoteDevice@@QEAA@XZ,@2")
#pragma comment(linker, "/export:??0IEmotePlayer@@QEAA@AEBV0@@Z=emotedriver_orig.??0IEmotePlayer@@QEAA@AEBV0@@Z,@3")
#pragma comment(linker, "/export:??0IEmotePlayer@@QEAA@XZ=emotedriver_orig.??0IEmotePlayer@@QEAA@XZ,@4")
#pragma comment(linker, "/export:??1IEmoteDevice@@UEAA@XZ=emotedriver_orig.??1IEmoteDevice@@UEAA@XZ,@5")
#pragma comment(linker, "/export:??1IEmotePlayer@@UEAA@XZ=emotedriver_orig.??1IEmotePlayer@@UEAA@XZ,@6")
#pragma comment(linker, "/export:??4IEmoteDevice@@QEAAAEAV0@AEBV0@@Z=emotedriver_orig.??4IEmoteDevice@@QEAAAEAV0@AEBV0@@Z,@7")
#pragma comment(linker, "/export:??4IEmotePlayer@@QEAAAEAV0@AEBV0@@Z=emotedriver_orig.??4IEmotePlayer@@QEAAAEAV0@AEBV0@@Z,@8")
#pragma comment(linker, "/export:??_7IEmoteDevice@@6B@=emotedriver_orig.??_7IEmoteDevice@@6B@,@9")
#pragma comment(linker, "/export:??_7IEmotePlayer@@6B@=emotedriver_orig.??_7IEmotePlayer@@6B@,@10")
#pragma comment(linker, "/export:?EmoteCheckValidObject@@YA_NPEBEI@Z=emotedriver_orig.?EmoteCheckValidObject@@YA_NPEBEI@Z,@11")
#pragma comment(linker, "/export:?EmoteCreate@@YAPEAVIEmoteDevice@@AEBUInitParam@1@@Z=emotedriver_orig.?EmoteCreate@@YAPEAVIEmoteDevice@@AEBUInitParam@1@@Z,@12")
#pragma comment(linker, "/export:?EmoteFilterTexture@@YAXPEAEIP6AX0I@Z@Z=emotedriver_orig.?EmoteFilterTexture@@YAXPEAEIP6AX0I@Z@Z,@13")
#pragma comment(linker, "/export:?EmoteGetBuildDateTime@@YAPEBDXZ=emotedriver_orig.?EmoteGetBuildDateTime@@YAPEBDXZ,@14")
#pragma comment(linker, "/export:?EmoteGetSDKVersion@@YAPEBDXZ=emotedriver_orig.?EmoteGetSDKVersion@@YAPEBDXZ,@15")
#pragma comment(linker, "/export:glAsciiFinalize=emotedriver_orig.glAsciiFinalize,@16")
#pragma comment(linker, "/export:glAsciiInitialize=emotedriver_orig.glAsciiInitialize,@17")
#pragma comment(linker, "/export:glAsciiPrintf=emotedriver_orig.glAsciiPrintf,@18")
#pragma comment(linker, "/export:glAsciiPutString=emotedriver_orig.glAsciiPutString,@19")

#include <windows.h>

void mp_init(void);
void mp_shutdown(void);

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
