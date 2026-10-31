// Exact Silent Hill title export aliases for libkernel.
//
// Evidence: each NID below is present in the PPSA10112 eboot import table and
// computes from the canonical function name with tools/nid.py. The targets are
// already implemented in the native libkernel sources; this file only publishes
// the ABI-facing NID aliases and adds no guessed or placeholder symbols.
// The targets live in other translation units, so the aliases are APS5_EXPORT_EXTERN tail-jump stubs: the
// earlier APS5_EXPORT `.set` form produced no symbol in the ELF build and a wrong address in the Mach-O build
// (ExportMacros.hpp).
#include "prx/libc/include/General.hpp"
#include "SceTypes.hpp"

extern "C" {
// libkernel exports implemented in common/ and libc/ (PS5 libkernel owns them; the game imports both from
// libkernel: Kyty libKernel.cpp LIB_FUNC 9BcDykPmo1I get_error_addr, Ou3iL1abvng stack_chk_fail).
int* APS5_VABI __error_nid_postfix();
[[noreturn]] void APS5_VABI __stack_chk_fail_nid_postfix();
int APS5_VABI sceKernelAddAmprEvent();
int APS5_VABI sceKernelAddUserEventEdge();
int APS5_VABI sceKernelAioDeleteRequest();
int APS5_VABI sceKernelAioInitializeImpl();
int APS5_VABI sceKernelAioInitializeParam();
int APS5_VABI sceKernelAioPollRequests();
int APS5_VABI sceKernelAioSubmitReadCommands();
int APS5_VABI sceKernelAioSubmitWriteCommands();
int APS5_VABI sceKernelAioWaitRequest();
int APS5_VABI sceKernelAllocateDirectMemory();
int APS5_VABI sceKernelAllocateMainDirectMemory();
int APS5_VABI sceKernelAprGetFileSize();
int APS5_VABI sceKernelAprGetFileStat();
int APS5_VABI sceKernelAprResolveFilepathsToIds();
int APS5_VABI sceKernelAprResolveFilepathsToIdsAndFileSizes();
int APS5_VABI sceKernelAprResolveFilepathsToIdsAndFileSizesForEach();
int APS5_VABI sceKernelAprResolveFilepathsToIdsForEach();
int APS5_VABI sceKernelAprResolveFilepathsWithPrefixToIds();
int APS5_VABI sceKernelAprResolveFilepathsWithPrefixToIdsAndFileSizes();
int APS5_VABI sceKernelAprResolveFilepathsWithPrefixToIdsAndFileSizesForEach();
int APS5_VABI sceKernelAprResolveFilepathsWithPrefixToIdsForEach();
int APS5_VABI sceKernelAprSubmitCommandBuffer();
int APS5_VABI sceKernelAprSubmitCommandBufferAndGetId();
int APS5_VABI sceKernelAprSubmitCommandBufferAndGetResult();
int APS5_VABI sceKernelAprWaitCommandBuffer();
int APS5_VABI sceKernelBatchMap();
int APS5_VABI sceKernelClose();
int APS5_VABI sceKernelCreateEqueue();
int APS5_VABI sceKernelCreateEventFlag();
int APS5_VABI sceKernelDeleteEqueue();
int APS5_VABI sceKernelDeleteEventFlag();
int APS5_VABI sceKernelFstat();
int APS5_VABI sceKernelFsync();
int APS5_VABI sceKernelFtruncate();
int APS5_VABI sceKernelGetCurrentCpu();
int APS5_VABI sceKernelGetDirectMemorySize();
int APS5_VABI sceKernelGetEventData();
int APS5_VABI sceKernelGetEventId();
int APS5_VABI sceKernelGetProcessTimeCounter();
int APS5_VABI sceKernelGetProcessTimeCounterFrequency();
int APS5_VABI sceKernelGetdents();
int APS5_VABI sceKernelLseek();
int APS5_VABI sceKernelMapDirectMemory();
int APS5_VABI sceKernelMapDirectMemory2();
int APS5_VABI sceKernelMkdir();
int APS5_VABI sceKernelMprotect();
int APS5_VABI sceKernelMunmap();
int APS5_VABI sceKernelOpen();
int APS5_VABI sceKernelPread();
int APS5_VABI sceKernelReleaseDirectMemory();
int APS5_VABI sceKernelRename();
int APS5_VABI sceKernelReserveVirtualRange();
int APS5_VABI sceKernelRmdir();
int APS5_VABI sceKernelSetEventFlag();
int APS5_VABI sceKernelStat();
int APS5_VABI sceKernelTriggerUserEvent();
int APS5_VABI sceKernelUnlink();
int APS5_VABI sceKernelVirtualQuery();
int APS5_VABI sceKernelWaitEqueue();
int APS5_VABI sceKernelWaitEventFlag();
int APS5_VABI sceKernelWrite();
int APS5_VABI scePthreadAttrDestroy();
int APS5_VABI scePthreadAttrGetschedparam();
int APS5_VABI scePthreadAttrInit();
int APS5_VABI scePthreadAttrSetaffinity();
int APS5_VABI scePthreadAttrSetdetachstate();
int APS5_VABI scePthreadAttrSetinheritsched();
int APS5_VABI scePthreadAttrSetschedparam();
int APS5_VABI scePthreadAttrSetschedpolicy();
int APS5_VABI scePthreadAttrSetstacksize();
int APS5_VABI scePthreadCondBroadcast();
int APS5_VABI scePthreadCondDestroy();
int APS5_VABI scePthreadCondInit();
int APS5_VABI scePthreadCondSignal();
int APS5_VABI scePthreadCondWait();
int APS5_VABI scePthreadCondattrDestroy();
int APS5_VABI scePthreadCondattrInit();
int APS5_VABI scePthreadCreate();
int APS5_VABI scePthreadExit();
int APS5_VABI scePthreadGetaffinity();
int APS5_VABI scePthreadGetspecific();
int APS5_VABI scePthreadGetthreadid();
int APS5_VABI scePthreadJoin();
int APS5_VABI scePthreadKeyCreate();
int APS5_VABI scePthreadKeyDelete();
int APS5_VABI scePthreadMutexDestroy();
int APS5_VABI scePthreadMutexInit();
int APS5_VABI scePthreadMutexLock();
int APS5_VABI scePthreadMutexTrylock();
int APS5_VABI scePthreadMutexUnlock();
int APS5_VABI scePthreadMutexattrDestroy();
int APS5_VABI scePthreadMutexattrInit();
int APS5_VABI scePthreadMutexattrSetprotocol();
int APS5_VABI scePthreadMutexattrSettype();
int APS5_VABI scePthreadSelf();
int APS5_VABI scePthreadSetaffinity();
int APS5_VABI scePthreadSetspecific();
int APS5_VABI scePthreadYield();
void APS5_VABI sceKernelSetThreadDtors(thread_dtors_func_t);
void APS5_VABI sceKernelSetThreadAtexitCount(get_thread_atexit_count_func_t);
void APS5_VABI sceKernelSetThreadAtexitReport(thread_atexit_report_func_t);
void APS5_VABI sceKernelDebugRaiseException(int, int);
void APS5_VABI sceKernelDebugRaiseExceptionOnReleaseMode(int, int);
// The callback ABI is one pointer; the implementation treats it as the
// allocator table. Keep the declaration bridgeable for the generated host
// registry (an incomplete array type is conservatively classified as R-4).
void APS5_VABI sceKernelRtldSetApplicationHeapAPI(void*);

// libc.prx imports a small set of libkernel helpers that are implemented in
// the module/signal backends but are not part of the common alias block above.
// The exact guest structs are private to their implementation units; aliases
// only emit a tail jump, so opaque pointers preserve the ABI without copying
// those private definitions into this registry TU.
int APS5_VABI sceKernelGetModuleInfoFromAddr(std::uint64_t, int, void*);
int APS5_VABI sceKernelInternalMemoryGetModuleSegmentInfo_nid_postfix(void*);
int APS5_VABI sceKernelRtldThreadAtexitDecrement(const void*);
int APS5_VABI sceKernelRtldThreadAtexitIncrement(const void*);
int APS5_VABI _sigprocmask_nid_postfix(int, const void*, void*);
void* APS5_VABI signal_nid_postfix(int, void*);
int APS5_VABI _is_signal_return_nid_postfix(std::uint64_t);
}

APS5_EXPORT_EXTERN("9BcDykPmo1I", __error_nid_postfix);
APS5_EXPORT_EXTERN("Ou3iL1abvng", __stack_chk_fail_nid_postfix);
APS5_EXPORT_EXTERN("bBfz7kMF2Ho", sceKernelAddAmprEvent);
APS5_EXPORT_EXTERN("WDszmSbWuDk", sceKernelAddUserEventEdge);
APS5_EXPORT_EXTERN("5TgME6AYty4", sceKernelAioDeleteRequest);
APS5_EXPORT_EXTERN("vYU8P9Td2Zo", sceKernelAioInitializeImpl);
APS5_EXPORT_EXTERN("nu4a0-arQis", sceKernelAioInitializeParam);
APS5_EXPORT_EXTERN("o7O4z3jwKzo", sceKernelAioPollRequests);
APS5_EXPORT_EXTERN("HgX7+AORI58", sceKernelAioSubmitReadCommands);
APS5_EXPORT_EXTERN("XQ8C8y+de+E", sceKernelAioSubmitWriteCommands);
APS5_EXPORT_EXTERN("KOF-oJbQVvc", sceKernelAioWaitRequest);
APS5_EXPORT_EXTERN("rTXw65xmLIA", sceKernelAllocateDirectMemory);
APS5_EXPORT_EXTERN("B+vc2AO2Zrc", sceKernelAllocateMainDirectMemory);
APS5_EXPORT_EXTERN("WvEu7yl3Ivg", sceKernelAprGetFileSize);
APS5_EXPORT_EXTERN("ApkYaHb8Sek", sceKernelAprGetFileStat);
APS5_EXPORT_EXTERN("WT-5NKy42fw", sceKernelAprResolveFilepathsToIds);
APS5_EXPORT_EXTERN("gEpBkcwxUjw", sceKernelAprResolveFilepathsToIdsAndFileSizes);
APS5_EXPORT_EXTERN("QzB4O+bJQyA", sceKernelAprResolveFilepathsToIdsAndFileSizesForEach);
APS5_EXPORT_EXTERN("eYAh2vlCY-U", sceKernelAprResolveFilepathsToIdsForEach);
APS5_EXPORT_EXTERN("i3HWvW35jao", sceKernelAprResolveFilepathsWithPrefixToIds);
APS5_EXPORT_EXTERN("w5fcCG+t31g", sceKernelAprResolveFilepathsWithPrefixToIdsAndFileSizes);
APS5_EXPORT_EXTERN("C+Khtbbx2g8", sceKernelAprResolveFilepathsWithPrefixToIdsAndFileSizesForEach);
APS5_EXPORT_EXTERN("VB-BtuIW8Xc", sceKernelAprResolveFilepathsWithPrefixToIdsForEach);
APS5_EXPORT_EXTERN("eE4Szl8sil8", sceKernelAprSubmitCommandBuffer);
APS5_EXPORT_EXTERN("qvMUCyyaCSI", sceKernelAprSubmitCommandBufferAndGetId);
APS5_EXPORT_EXTERN("ASoW5WE-UPo", sceKernelAprSubmitCommandBufferAndGetResult);
APS5_EXPORT_EXTERN("rqwFKI4PAiM", sceKernelAprWaitCommandBuffer);
APS5_EXPORT_EXTERN("2SKEx6bSq-4", sceKernelBatchMap);
APS5_EXPORT_EXTERN("UK2Tl2DWUns", sceKernelClose);
APS5_EXPORT_EXTERN("D0OdFMjp46I", sceKernelCreateEqueue);
APS5_EXPORT_EXTERN("BpFoboUJoZU", sceKernelCreateEventFlag);
APS5_EXPORT_EXTERN("jpFjmgAC5AE", sceKernelDeleteEqueue);
APS5_EXPORT_EXTERN("8mql9OcQnd4", sceKernelDeleteEventFlag);
APS5_EXPORT_EXTERN("kBwCPsYX-m4", sceKernelFstat);
APS5_EXPORT_EXTERN("fTx66l5iWIA", sceKernelFsync);
APS5_EXPORT_EXTERN("VW3TVZiM4-E", sceKernelFtruncate);
APS5_EXPORT_EXTERN("g0VTBxfJyu0", sceKernelGetCurrentCpu);
APS5_EXPORT_EXTERN("pO96TwzOm5E", sceKernelGetDirectMemorySize);
APS5_EXPORT_EXTERN("kwGyyjohI50", sceKernelGetEventData);
APS5_EXPORT_EXTERN("mJ7aghmgvfc", sceKernelGetEventId);
APS5_EXPORT_EXTERN("fgxnMeTNUtY", sceKernelGetProcessTimeCounter);
APS5_EXPORT_EXTERN("BNowx2l588E", sceKernelGetProcessTimeCounterFrequency);
APS5_EXPORT_EXTERN("j2AIqSqJP0w", sceKernelGetdents);
APS5_EXPORT_EXTERN("oib76F-12fk", sceKernelLseek);
APS5_EXPORT_EXTERN("L-Q3LEjIbgA", sceKernelMapDirectMemory);
APS5_EXPORT_EXTERN("BQQniolj9tQ", sceKernelMapDirectMemory2);
APS5_EXPORT_EXTERN("1-LFLmRFxxM", sceKernelMkdir);
APS5_EXPORT_EXTERN("vSMAm3cxYTY", sceKernelMprotect);
APS5_EXPORT_EXTERN("cQke9UuBQOk", sceKernelMunmap);
APS5_EXPORT_EXTERN("1G3lF1Gg1k8", sceKernelOpen);
APS5_EXPORT_EXTERN("+r3rMFwItV4", sceKernelPread);
APS5_EXPORT_EXTERN("MBuItvba6z8", sceKernelReleaseDirectMemory);
APS5_EXPORT_EXTERN("52NcYU9+lEo", sceKernelRename);
APS5_EXPORT_EXTERN("7oxv3PPCumo", sceKernelReserveVirtualRange);
APS5_EXPORT_EXTERN("naInUjYt3so", sceKernelRmdir);
APS5_EXPORT_EXTERN("IOnSvHzqu6A", sceKernelSetEventFlag);
APS5_EXPORT_EXTERN("eV9wAD2riIA", sceKernelStat);
APS5_EXPORT_EXTERN("F6e0kwo4cnk", sceKernelTriggerUserEvent);
APS5_EXPORT_EXTERN("AUXVxWeJU-A", sceKernelUnlink);
APS5_EXPORT_EXTERN("rVjRvHJ0X6c", sceKernelVirtualQuery);
APS5_EXPORT_EXTERN("fzyMKs9kim0", sceKernelWaitEqueue);
APS5_EXPORT_EXTERN("JTvBflhYazQ", sceKernelWaitEventFlag);
APS5_EXPORT_EXTERN("4wSze92BhLI", sceKernelWrite);
APS5_EXPORT_EXTERN("62KCwEMmzcM", scePthreadAttrDestroy);
APS5_EXPORT_EXTERN("FXPWHNk8Of0", scePthreadAttrGetschedparam);
APS5_EXPORT_EXTERN("nsYoNRywwNg", scePthreadAttrInit);
APS5_EXPORT_EXTERN("3qxgM4ezETA", scePthreadAttrSetaffinity);
APS5_EXPORT_EXTERN("-Wreprtu0Qs", scePthreadAttrSetdetachstate);
APS5_EXPORT_EXTERN("eXbUSpEaTsA", scePthreadAttrSetinheritsched);
APS5_EXPORT_EXTERN("DzES9hQF4f4", scePthreadAttrSetschedparam);
APS5_EXPORT_EXTERN("4+h9EzwKF4I", scePthreadAttrSetschedpolicy);
APS5_EXPORT_EXTERN("UTXzJbWhhTE", scePthreadAttrSetstacksize);
APS5_EXPORT_EXTERN("JGgj7Uvrl+A", scePthreadCondBroadcast);
APS5_EXPORT_EXTERN("g+PZd2hiacg", scePthreadCondDestroy);
APS5_EXPORT_EXTERN("2Tb92quprl0", scePthreadCondInit);
APS5_EXPORT_EXTERN("kDh-NfxgMtE", scePthreadCondSignal);
APS5_EXPORT_EXTERN("WKAXJ4XBPQ4", scePthreadCondWait);
APS5_EXPORT_EXTERN("waPcxYiR3WA", scePthreadCondattrDestroy);
APS5_EXPORT_EXTERN("m5-2bsNfv7s", scePthreadCondattrInit);
APS5_EXPORT_EXTERN("6UgtwV+0zb4", scePthreadCreate);
APS5_EXPORT_EXTERN("3kg7rT0NQIs", scePthreadExit);
APS5_EXPORT_EXTERN("rcrVFJsQWRY", scePthreadGetaffinity);
APS5_EXPORT_EXTERN("eoht7mQOCmo", scePthreadGetspecific);
APS5_EXPORT_EXTERN("EI-5-jlq2dE", scePthreadGetthreadid);
APS5_EXPORT_EXTERN("onNY9Byn-W8", scePthreadJoin);
APS5_EXPORT_EXTERN("geDaqgH9lTg", scePthreadKeyCreate);
APS5_EXPORT_EXTERN("PrdHuuDekhY", scePthreadKeyDelete);
APS5_EXPORT_EXTERN("2Of0f+3mhhE", scePthreadMutexDestroy);
APS5_EXPORT_EXTERN("cmo1RIYva9o", scePthreadMutexInit);
APS5_EXPORT_EXTERN("9UK1vLZQft4", scePthreadMutexLock);
APS5_EXPORT_EXTERN("upoVrzMHFeE", scePthreadMutexTrylock);
APS5_EXPORT_EXTERN("tn3VlD0hG60", scePthreadMutexUnlock);
APS5_EXPORT_EXTERN("smWEktiyyG0", scePthreadMutexattrDestroy);
APS5_EXPORT_EXTERN("F8bUHwAG284", scePthreadMutexattrInit);
APS5_EXPORT_EXTERN("1FGvU0i9saQ", scePthreadMutexattrSetprotocol);
APS5_EXPORT_EXTERN("iMp8QpE+XO4", scePthreadMutexattrSettype);
APS5_EXPORT_EXTERN("aI+OeCz8xrQ", scePthreadSelf);
APS5_EXPORT_EXTERN("bt3CTBKmGyI", scePthreadSetaffinity);
APS5_EXPORT_EXTERN("+BzXYkqYeLE", scePthreadSetspecific);
APS5_EXPORT_EXTERN("T72hz6ffq08", scePthreadYield);
APS5_EXPORT_EXTERN("rNhWz+lvOMU", sceKernelSetThreadDtors);
APS5_EXPORT_EXTERN("pB-yGZ2nQ9o", sceKernelSetThreadAtexitCount);
APS5_EXPORT_EXTERN("WhCc1w3EhSI", sceKernelSetThreadAtexitReport);
APS5_EXPORT_EXTERN("OMDRKKAZ8I4", sceKernelDebugRaiseException);
APS5_EXPORT_EXTERN("zE-wXIZjLoM", sceKernelDebugRaiseExceptionOnReleaseMode);
APS5_EXPORT_EXTERN("p5EcQeEeJAE", sceKernelRtldSetApplicationHeapAPI);
// Exact imports from sce_module/libc.prx. These map to existing native
// implementations (Kyty names are included in the audit notes), not guessed
// abort thunks.
APS5_EXPORT_EXTERN("-YTW+qXc3CQ", sceKernelInternalMemoryGetModuleSegmentInfo_nid_postfix);
APS5_EXPORT_EXTERN("8OnWXlgQlvo", sceKernelRtldThreadAtexitDecrement);
APS5_EXPORT_EXTERN("Tz4RNUCBbGI", sceKernelRtldThreadAtexitIncrement);
APS5_EXPORT_EXTERN("f7KBOafysXo", sceKernelGetModuleInfoFromAddr);
APS5_EXPORT_EXTERN("6xVpy0Fdq+I", _sigprocmask_nid_postfix);
APS5_EXPORT_EXTERN("VADc3MNQ3cM", signal_nid_postfix);
APS5_EXPORT_EXTERN("crb5j7mkk1c", _is_signal_return_nid_postfix);
