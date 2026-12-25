# DMC5 IAT function map

Generated from dmc5-iat-functions.json for the pinned executable.

## Summary

| Metric | Value |
|---|---:|
| IAT slots scanned | 553 |
| Referenced IAT slots | 553 |
| Instruction references (slot-wide) | 9054 |
| Slots with no .pdata attribution | 149 |
| Distinct .pdata functions mapped | 4031 |
| Function-to-import bindings | 6797 |
| Functions with multiple imports | 1780 |
| Maximum imports in one function | 14 |

## Most widely referenced imports

Function counts are distinct .pdata ranges associated with each IAT slot. Instruction-reference counts are slot-wide, not per-function.

| DLL | Import | Functions | Instruction refs |
|---|---|---:|---:|
| KERNEL32.dll | LeaveCriticalSection | 1511 | 1808 |
| KERNEL32.dll | EnterCriticalSection | 1463 | 1710 |
| KERNEL32.dll | Sleep | 358 | 415 |
| api-ms-win-crt-string-l1-1-0.dll | wcsncpy_s | 208 | 350 |
| KERNEL32.dll | InitializeCriticalSection | 182 | 254 |
| KERNEL32.dll | DeleteCriticalSection | 147 | 237 |
| KERNEL32.dll | ReleaseSRWLockShared | 141 | 176 |
| KERNEL32.dll | AcquireSRWLockShared | 129 | 136 |
| KERNEL32.dll | ReleaseSRWLockExclusive | 118 | 164 |
| KERNEL32.dll | AcquireSRWLockExclusive | 115 | 147 |
| steam_api64.dll | SteamAPI_GetHSteamPipe | 99 | 171 |
| KERNEL32.dll | SetEvent | 72 | 91 |
| KERNEL32.dll | InitializeSRWLock | 67 | 102 |
| KERNEL32.dll | WaitForSingleObject | 62 | 66 |
| api-ms-win-crt-convert-l1-1-0.dll | atof | 52 | 194 |
| api-ms-win-crt-string-l1-1-0.dll | strncpy_s | 52 | 88 |
| api-ms-win-crt-math-l1-1-0.dll | _fpclass | 51 | 124 |
| KERNEL32.dll | CloseHandle | 48 | 76 |
| api-ms-win-crt-runtime-l1-1-0.dll | _invalid_parameter_noinfo_noreturn | 44 | 50 |
| MSVCP140.dll | ??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAA@XZ | 43 | 43 |

## Functions with the most imported APIs

| Function RVA | Imports | Imported APIs |
|---|---:|---|
| 0x2529b10 | 14 | api-ms-win-crt-convert-l1-1-0.dll!_itow_s, api-ms-win-crt-runtime-l1-1-0.dll!_exit, api-ms-win-crt-runtime-l1-1-0.dll!raise, api-ms-win-crt-string-l1-1-0.dll!wcsncat, KERNEL32.dll!EnterCriticalSection, KERNEL32.dll!GetCurrentThreadId, KERNEL32.dll!GetModuleFileNameW, KERNEL32.dll!LeaveCriticalSection, USER32.dll!GetActiveWindow, USER32.dll!GetLastActivePopup, USER32.dll!IsWindow, USER32.dll!MessageBoxW, USER32.dll!SetWindowsHookExW, USER32.dll!UnhookWindowsHookEx |
| 0x2582d10 | 13 | GDI32.dll!GetStockObject, KERNEL32.dll!GetModuleHandleW, SHELL32.dll!DragAcceptFiles, USER32.dll!AdjustWindowRect, USER32.dll!CreateWindowExW, USER32.dll!LoadCursorW, USER32.dll!LoadIconW, USER32.dll!RegisterClassExW, USER32.dll!SendMessageW, USER32.dll!SetPropW, USER32.dll!ShowWindow, USER32.dll!SystemParametersInfoW, USER32.dll!UpdateWindow |
| 0x2b69120 | 11 | KERNEL32.dll!AcquireSRWLockShared, KERNEL32.dll!EnterCriticalSection, KERNEL32.dll!LeaveCriticalSection, KERNEL32.dll!ReleaseSRWLockShared, USER32.dll!GetDesktopWindow, USER32.dll!GetWindowLongW, USER32.dll!GetWindowRect, USER32.dll!IsWindowVisible, USER32.dll!SetWindowLongW, USER32.dll!SetWindowPos, USER32.dll!ShowWindow |
| 0x3a470 | 10 | MSVCP140.dll!??_D?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAXXZ, MSVCP140.dll!??0?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@_N@Z, MSVCP140.dll!??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAA@XZ, MSVCP140.dll!??1?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAA@XZ, MSVCP140.dll!??5?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@AEAM@Z, MSVCP140.dll!??Bios_base@std@@QEBA_NXZ, MSVCP140.dll!?get@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAGXZ, MSVCP140.dll!?precision@ios_base@std@@QEAA_J_J@Z, MSVCP140.dll!?setg@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXPEA_W00@Z, MSVCP140.dll!?unsetf@ios_base@std@@QEAAXH@Z |
| 0x3a610 | 10 | MSVCP140.dll!??_D?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAXXZ, MSVCP140.dll!??0?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@_N@Z, MSVCP140.dll!??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAA@XZ, MSVCP140.dll!??1?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAA@XZ, MSVCP140.dll!??5?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@AEAN@Z, MSVCP140.dll!??Bios_base@std@@QEBA_NXZ, MSVCP140.dll!?get@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAGXZ, MSVCP140.dll!?precision@ios_base@std@@QEAA_J_J@Z, MSVCP140.dll!?setg@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXPEA_W00@Z, MSVCP140.dll!?unsetf@ios_base@std@@QEAAXH@Z |
| 0x2512ff0 | 10 | api-ms-win-crt-string-l1-1-0.dll!wcsncpy_s, MSVCP140.dll!??_D?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAXXZ, MSVCP140.dll!??0?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@_N@Z, MSVCP140.dll!??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAA@XZ, MSVCP140.dll!??1?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAA@XZ, MSVCP140.dll!??Bios_base@std@@QEBA_NXZ, MSVCP140.dll!?get@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAGXZ, MSVCP140.dll!?precision@ios_base@std@@QEAA_J_J@Z, MSVCP140.dll!?setg@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXPEA_W00@Z, MSVCP140.dll!?unsetf@ios_base@std@@QEAAXH@Z |
| 0x35710 | 9 | MSVCP140.dll!?_Ipfx@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAA_N_N@Z, MSVCP140.dll!?getloc@ios_base@std@@QEBA?AVlocale@2@XZ, MSVCP140.dll!?is@?$ctype@_W@std@@QEBA_NF_W@Z, MSVCP140.dll!?rdbuf@?$basic_ios@_WU?$char_traits@_W@std@@@std@@QEBAPEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@2@XZ, MSVCP140.dll!?setstate@?$basic_ios@_WU?$char_traits@_W@std@@@std@@QEAAXH_N@Z, MSVCP140.dll!?sgetc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QEAAGXZ, MSVCP140.dll!?snextc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QEAAGXZ, MSVCP140.dll!?width@ios_base@std@@QEAA_J_J@Z, MSVCP140.dll!?width@ios_base@std@@QEBA_JXZ |
| 0x3a7b0 | 9 | MSVCP140.dll!??_D?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAXXZ, MSVCP140.dll!??0?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@_N@Z, MSVCP140.dll!??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAA@XZ, MSVCP140.dll!??1?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAA@XZ, MSVCP140.dll!??Bios_base@std@@QEBA_NXZ, MSVCP140.dll!?get@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAGXZ, MSVCP140.dll!?precision@ios_base@std@@QEAA_J_J@Z, MSVCP140.dll!?setg@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXPEA_W00@Z, MSVCP140.dll!?unsetf@ios_base@std@@QEAAXH@Z |
| 0x2506a70 | 9 | MSVCP140.dll!??_D?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAXXZ, MSVCP140.dll!??0?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@_N@Z, MSVCP140.dll!??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAA@XZ, MSVCP140.dll!??1?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAA@XZ, MSVCP140.dll!??Bios_base@std@@QEBA_NXZ, MSVCP140.dll!?get@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAGXZ, MSVCP140.dll!?precision@ios_base@std@@QEAA_J_J@Z, MSVCP140.dll!?setg@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXPEA_W00@Z, MSVCP140.dll!?unsetf@ios_base@std@@QEAAXH@Z |
| 0x25088f0 | 9 | MSVCP140.dll!??_D?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAXXZ, MSVCP140.dll!??0?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@_N@Z, MSVCP140.dll!??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAA@XZ, MSVCP140.dll!??1?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAA@XZ, MSVCP140.dll!??Bios_base@std@@QEBA_NXZ, MSVCP140.dll!?get@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAGXZ, MSVCP140.dll!?precision@ios_base@std@@QEAA_J_J@Z, MSVCP140.dll!?setg@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXPEA_W00@Z, MSVCP140.dll!?unsetf@ios_base@std@@QEAAXH@Z |
| 0x2509240 | 9 | MSVCP140.dll!??_D?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAXXZ, MSVCP140.dll!??0?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@_N@Z, MSVCP140.dll!??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAA@XZ, MSVCP140.dll!??1?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAA@XZ, MSVCP140.dll!??Bios_base@std@@QEBA_NXZ, MSVCP140.dll!?get@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAGXZ, MSVCP140.dll!?precision@ios_base@std@@QEAA_J_J@Z, MSVCP140.dll!?setg@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXPEA_W00@Z, MSVCP140.dll!?unsetf@ios_base@std@@QEAAXH@Z |
| 0x2509470 | 9 | MSVCP140.dll!??_D?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAXXZ, MSVCP140.dll!??0?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@_N@Z, MSVCP140.dll!??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAA@XZ, MSVCP140.dll!??1?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAA@XZ, MSVCP140.dll!??Bios_base@std@@QEBA_NXZ, MSVCP140.dll!?get@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAGXZ, MSVCP140.dll!?precision@ios_base@std@@QEAA_J_J@Z, MSVCP140.dll!?setg@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXPEA_W00@Z, MSVCP140.dll!?unsetf@ios_base@std@@QEAAXH@Z |
| 0x25096a0 | 9 | MSVCP140.dll!??_D?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAXXZ, MSVCP140.dll!??0?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@_N@Z, MSVCP140.dll!??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAA@XZ, MSVCP140.dll!??1?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAA@XZ, MSVCP140.dll!??Bios_base@std@@QEBA_NXZ, MSVCP140.dll!?get@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAGXZ, MSVCP140.dll!?precision@ios_base@std@@QEAA_J_J@Z, MSVCP140.dll!?setg@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXPEA_W00@Z, MSVCP140.dll!?unsetf@ios_base@std@@QEAAXH@Z |
| 0x25098a0 | 9 | MSVCP140.dll!??_D?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAXXZ, MSVCP140.dll!??0?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@_N@Z, MSVCP140.dll!??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAA@XZ, MSVCP140.dll!??1?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAA@XZ, MSVCP140.dll!??Bios_base@std@@QEBA_NXZ, MSVCP140.dll!?get@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAGXZ, MSVCP140.dll!?precision@ios_base@std@@QEAA_J_J@Z, MSVCP140.dll!?setg@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXPEA_W00@Z, MSVCP140.dll!?unsetf@ios_base@std@@QEAAXH@Z |
| 0x2509ab0 | 9 | MSVCP140.dll!??_D?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAXXZ, MSVCP140.dll!??0?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@_N@Z, MSVCP140.dll!??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAA@XZ, MSVCP140.dll!??1?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAA@XZ, MSVCP140.dll!??Bios_base@std@@QEBA_NXZ, MSVCP140.dll!?get@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAGXZ, MSVCP140.dll!?precision@ios_base@std@@QEAA_J_J@Z, MSVCP140.dll!?setg@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXPEA_W00@Z, MSVCP140.dll!?unsetf@ios_base@std@@QEAAXH@Z |
| 0x2509ca0 | 9 | MSVCP140.dll!??_D?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAXXZ, MSVCP140.dll!??0?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@_N@Z, MSVCP140.dll!??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAA@XZ, MSVCP140.dll!??1?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAA@XZ, MSVCP140.dll!??Bios_base@std@@QEBA_NXZ, MSVCP140.dll!?get@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAGXZ, MSVCP140.dll!?precision@ios_base@std@@QEAA_J_J@Z, MSVCP140.dll!?setg@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXPEA_W00@Z, MSVCP140.dll!?unsetf@ios_base@std@@QEAAXH@Z |
| 0x2509e90 | 9 | MSVCP140.dll!??_D?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAXXZ, MSVCP140.dll!??0?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@_N@Z, MSVCP140.dll!??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAA@XZ, MSVCP140.dll!??1?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAA@XZ, MSVCP140.dll!??Bios_base@std@@QEBA_NXZ, MSVCP140.dll!?get@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAGXZ, MSVCP140.dll!?precision@ios_base@std@@QEAA_J_J@Z, MSVCP140.dll!?setg@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXPEA_W00@Z, MSVCP140.dll!?unsetf@ios_base@std@@QEAAXH@Z |
| 0x250a080 | 9 | MSVCP140.dll!??_D?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAXXZ, MSVCP140.dll!??0?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@_N@Z, MSVCP140.dll!??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAA@XZ, MSVCP140.dll!??1?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAA@XZ, MSVCP140.dll!??Bios_base@std@@QEBA_NXZ, MSVCP140.dll!?get@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAGXZ, MSVCP140.dll!?precision@ios_base@std@@QEAA_J_J@Z, MSVCP140.dll!?setg@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXPEA_W00@Z, MSVCP140.dll!?unsetf@ios_base@std@@QEAAXH@Z |
| 0x250a270 | 9 | MSVCP140.dll!??_D?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAXXZ, MSVCP140.dll!??0?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@_N@Z, MSVCP140.dll!??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAA@XZ, MSVCP140.dll!??1?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAA@XZ, MSVCP140.dll!??Bios_base@std@@QEBA_NXZ, MSVCP140.dll!?get@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAGXZ, MSVCP140.dll!?precision@ios_base@std@@QEAA_J_J@Z, MSVCP140.dll!?setg@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXPEA_W00@Z, MSVCP140.dll!?unsetf@ios_base@std@@QEAAXH@Z |
| 0x250a480 | 9 | MSVCP140.dll!??_D?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAXXZ, MSVCP140.dll!??0?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@_N@Z, MSVCP140.dll!??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAA@XZ, MSVCP140.dll!??1?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAA@XZ, MSVCP140.dll!??Bios_base@std@@QEBA_NXZ, MSVCP140.dll!?get@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAGXZ, MSVCP140.dll!?precision@ios_base@std@@QEAA_J_J@Z, MSVCP140.dll!?setg@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAXPEA_W00@Z, MSVCP140.dll!?unsetf@ios_base@std@@QEAAXH@Z |

## DLL distribution

| DLL | Distinct functions | Function/API bindings |
|---|---:|---:|
| KERNEL32.dll | 3089 | 4917 |
| api-ms-win-crt-string-l1-1-0.dll | 351 | 399 |
| steam_api64.dll | 133 | 161 |
| MSVCP140.dll | 123 | 622 |
| api-ms-win-crt-convert-l1-1-0.dll | 92 | 106 |
| api-ms-win-crt-math-l1-1-0.dll | 64 | 65 |
| api-ms-win-crt-heap-l1-1-0.dll | 54 | 67 |
| api-ms-win-crt-utility-l1-1-0.dll | 54 | 54 |
| USER32.dll | 53 | 119 |
| api-ms-win-crt-runtime-l1-1-0.dll | 51 | 54 |
| api-ms-win-crt-stdio-l1-1-0.dll | 35 | 40 |
| CONCRT140.dll | 32 | 53 |
| VCRUNTIME140.dll | 25 | 26 |
| ole32.dll | 21 | 32 |
| WS2_32.dll | 11 | 34 |
| WINHTTP.dll | 7 | 14 |
| dbghelp.dll | 5 | 5 |
| api-ms-win-crt-time-l1-1-0.dll | 4 | 4 |
| SETUPAPI.dll | 3 | 9 |
| SHELL32.dll | 3 | 3 |
| ADVAPI32.dll | 2 | 4 |
| GDI32.dll | 2 | 2 |
| OLEAUT32.dll | 2 | 4 |
| api-ms-win-crt-filesystem-l1-1-0.dll | 1 | 1 |
| WINMM.dll | 1 | 2 |

## Interpretation limits

- objdump uses linear disassembly; decoded bytes are not guaranteed to be reachable instructions.
- The source schema does not preserve an instruction-RVA to function-RVA pair, so instruction counts are not assigned to individual functions.
- An import reference does not prove that the function executes in a normal game session or that the API is mandatory.

The complete per-function import mapping is in iat-function-map.json.
