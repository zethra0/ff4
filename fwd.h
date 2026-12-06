static FARPROC g_fw[17];
static const char* g_fwnames[17]={"GetFileVersionInfoA","GetFileVersionInfoByHandle","GetFileVersionInfoExA","GetFileVersionInfoExW","GetFileVersionInfoSizeA","GetFileVersionInfoSizeExA","GetFileVersionInfoSizeExW","GetFileVersionInfoSizeW","GetFileVersionInfoW","VerFindFileA","VerFindFileW","VerInstallFileA","VerInstallFileW","VerLanguageNameA","VerLanguageNameW","VerQueryValueA","VerQueryValueW"};
__declspec(naked) void fw_GetFileVersionInfoA(void){ __asm jmp dword ptr [g_fw+0] }
__declspec(naked) void fw_GetFileVersionInfoByHandle(void){ __asm jmp dword ptr [g_fw+4] }
__declspec(naked) void fw_GetFileVersionInfoExA(void){ __asm jmp dword ptr [g_fw+8] }
__declspec(naked) void fw_GetFileVersionInfoExW(void){ __asm jmp dword ptr [g_fw+12] }
__declspec(naked) void fw_GetFileVersionInfoSizeA(void){ __asm jmp dword ptr [g_fw+16] }
__declspec(naked) void fw_GetFileVersionInfoSizeExA(void){ __asm jmp dword ptr [g_fw+20] }
__declspec(naked) void fw_GetFileVersionInfoSizeExW(void){ __asm jmp dword ptr [g_fw+24] }
__declspec(naked) void fw_GetFileVersionInfoSizeW(void){ __asm jmp dword ptr [g_fw+28] }
__declspec(naked) void fw_GetFileVersionInfoW(void){ __asm jmp dword ptr [g_fw+32] }
__declspec(naked) void fw_VerFindFileA(void){ __asm jmp dword ptr [g_fw+36] }
__declspec(naked) void fw_VerFindFileW(void){ __asm jmp dword ptr [g_fw+40] }
__declspec(naked) void fw_VerInstallFileA(void){ __asm jmp dword ptr [g_fw+44] }
__declspec(naked) void fw_VerInstallFileW(void){ __asm jmp dword ptr [g_fw+48] }
__declspec(naked) void fw_VerLanguageNameA(void){ __asm jmp dword ptr [g_fw+52] }
__declspec(naked) void fw_VerLanguageNameW(void){ __asm jmp dword ptr [g_fw+56] }
__declspec(naked) void fw_VerQueryValueA(void){ __asm jmp dword ptr [g_fw+60] }
__declspec(naked) void fw_VerQueryValueW(void){ __asm jmp dword ptr [g_fw+64] }
