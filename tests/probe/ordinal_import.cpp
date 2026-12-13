// probe_ordinal.asi imports dsound.dll by ordinal, as dsound.lib does. With the loader named dsound.dll the import has to
// reach the loader's export of the right name, see the ordinal_import scenario.
#include <windows.h>
#include <mmsystem.h>
#include <dsound.h>

extern "C" __declspec(dllexport) void* DirectSoundFunction()
{
    return (void*)&DirectSoundCreate8;
}

BOOL APIENTRY DllMain(HMODULE, DWORD, LPVOID)
{
    return TRUE;
}
