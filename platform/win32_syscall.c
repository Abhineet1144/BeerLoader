#define _GNU_SOURCE
#include "win32_syscall.h"

#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <ucontext.h>
#include <unistd.h>

#ifndef PR_SET_SYSCALL_USER_DISPATCH
#define PR_SET_SYSCALL_USER_DISPATCH 59
#endif
#ifndef PR_SYS_DISPATCH_ON
#define PR_SYS_DISPATCH_ON 1
#endif
#ifndef SYS_USER_DISPATCH
#define SYS_USER_DISPATCH 2
#endif

__thread uint8_t beer_win32_syscall_selector;
__thread uint64_t beer_win32_syscall_resume_rip;
__thread uint64_t beer_win32_syscall_guest_rsp;   /* RSP of the guest call being served (diagnostics) */
__thread uint64_t beer_win32_syscall_guest_rdi;   /* nonvolatile guest register at the active service boundary */
__thread const BeerWin32SyscallFrame *beer_win32_syscall_frame;
__thread BeerWin32SyscallObserver beer_win32_syscall_next_observer;

/* Re-enter guest code after a serviced call: block guest system calls again
 * and continue at the saved address. No register or flag is changed. */
extern void beer_win32_syscall_resume(void);
__asm__(
    ".text\n"
    ".global beer_win32_syscall_resume\n"
    "beer_win32_syscall_resume:\n"
    "    movb $1, %fs:beer_win32_syscall_selector@tpoff\n"
    "    jmp *%fs:beer_win32_syscall_resume_rip@tpoff\n"
);

/* Return from a host system call served inside the SIGSYS handler: block guest calls again and continue at RCX.
 * A Linux SYSCALL leaves the return address in RCX (and RFLAGS in R11), so the caller expects both clobbered and no
 * shared slot is needed. Using beer_win32_syscall_resume_rip here overwrote a guest resumption that a signal handler
 * had armed before making further calls on its way out (PBZ/FH6: "bad frame in rt_sigreturn", ip 0). */
extern void beer_win32_syscall_resume_rcx(void);
__asm__(
    ".text\n"
    ".global beer_win32_syscall_resume_rcx\n"
    "beer_win32_syscall_resume_rcx:\n"
    "    movb $1, %fs:beer_win32_syscall_selector@tpoff\n"
    "    jmp *%rcx\n"
);

static BeerWin32ContinueFn g_continue;
static _Atomic uint64_t g_instrumentation_callback;
static int g_installed;

static void arm_guest_resume(greg_t *regs, uint64_t rip)
{
    beer_win32_syscall_resume_rip = rip;
    regs[REG_RIP] = (greg_t)(uintptr_t)beer_win32_syscall_resume;
}

/* The SIGSYS handler's entry address: a trap delivered there interrupted the kernel's entry into the handler (for
 * example the single-step trap of a SYSCALL executed with EFLAGS.TF), not guest code. */
static void beer_win32_syscall_signal(int sig, siginfo_t *info, void *context);
uint64_t beer_win32_syscall_handler_entry(void)
{
    return (uint64_t)(uintptr_t)beer_win32_syscall_signal;
}

void beer_win32_syscall_prepare_guest_resume(void *ucontext)
{
    if (!g_installed) return;
    greg_t *regs = ((ucontext_t *)ucontext)->uc_mcontext.gregs;
    arm_guest_resume(regs, (uint64_t)regs[REG_RIP]);
}

void beer_win32_syscall_set_instrumentation_callback(uint64_t callback)
{
    atomic_store(&g_instrumentation_callback, callback);
}

/* The return to user mode at the end of a system service: with a process instrumentation callback set, Windows
 * resumes at the callback instead, with R10 holding the address the thread would have resumed at (the callback
 * ends with jmp r10). SYSRET takes the new RIP from RCX, so RCX holds the callback. */
static void resume_guest(greg_t *regs, uint64_t rip)
{
    const uint64_t callback = atomic_load_explicit(&g_instrumentation_callback, memory_order_relaxed);
    if (callback) {
        regs[REG_R10] = (greg_t)rip;
        regs[REG_RCX] = (greg_t)callback;
        rip = callback;
    }
    arm_guest_resume(regs, rip);
}

void beer_win32_syscall_set_continue(BeerWin32ContinueFn fn) { g_continue = fn; }

typedef struct {
    char name[64];              /* canonical Nt<Name>; empty when unused */
    BeerWin32SyscallFn fn;
    int reported;
} BeerWin32Service;

static BeerWin32Service g_services[BEER_WIN32_SYSCALL_CAPACITY];
static unsigned g_next_extra = BEER_WIN32_SYSCALL_EXTRA_BASE;
static int g_trace = -1;

/* System-service numbers of Windows 10 build 19045 (22H2, x64), complete: every Nt/Zw stub Beer exports
 * carries the number real ntdll has. Protection code reads the numbers from ntdll (or from a mapping of
 * ntdll.dll) and can check them against the build it reports. Builds 19041 through 19045 share this table.
 * Source: j00ru/windows-syscalls, x64 nt.csv, "Windows 10 (22H2)". */
static const struct { const char *name; uint16_t number; } g_windows_19045[] = {
    {"NtAccessCheck", 0x000}, {"NtWorkerFactoryWorkerReady", 0x001}, {"NtAcceptConnectPort", 0x002},
    {"NtMapUserPhysicalPagesScatter", 0x003}, {"NtWaitForSingleObject", 0x004}, {"NtCallbackReturn", 0x005},
    {"NtReadFile", 0x006}, {"NtDeviceIoControlFile", 0x007}, {"NtWriteFile", 0x008},
    {"NtRemoveIoCompletion", 0x009}, {"NtReleaseSemaphore", 0x00A}, {"NtReplyWaitReceivePort", 0x00B},
    {"NtReplyPort", 0x00C}, {"NtSetInformationThread", 0x00D}, {"NtSetEvent", 0x00E}, {"NtClose", 0x00F},
    {"NtQueryObject", 0x010}, {"NtQueryInformationFile", 0x011}, {"NtOpenKey", 0x012},
    {"NtEnumerateValueKey", 0x013}, {"NtFindAtom", 0x014}, {"NtQueryDefaultLocale", 0x015}, {"NtQueryKey", 0x016},
    {"NtQueryValueKey", 0x017}, {"NtAllocateVirtualMemory", 0x018}, {"NtQueryInformationProcess", 0x019},
    {"NtWaitForMultipleObjects32", 0x01A}, {"NtWriteFileGather", 0x01B}, {"NtSetInformationProcess", 0x01C},
    {"NtCreateKey", 0x01D}, {"NtFreeVirtualMemory", 0x01E}, {"NtImpersonateClientOfPort", 0x01F},
    {"NtReleaseMutant", 0x020}, {"NtQueryInformationToken", 0x021}, {"NtRequestWaitReplyPort", 0x022},
    {"NtQueryVirtualMemory", 0x023}, {"NtOpenThreadToken", 0x024}, {"NtQueryInformationThread", 0x025},
    {"NtOpenProcess", 0x026}, {"NtSetInformationFile", 0x027}, {"NtMapViewOfSection", 0x028},
    {"NtAccessCheckAndAuditAlarm", 0x029}, {"NtUnmapViewOfSection", 0x02A}, {"NtReplyWaitReceivePortEx", 0x02B},
    {"NtTerminateProcess", 0x02C}, {"NtSetEventBoostPriority", 0x02D}, {"NtReadFileScatter", 0x02E},
    {"NtOpenThreadTokenEx", 0x02F}, {"NtOpenProcessTokenEx", 0x030}, {"NtQueryPerformanceCounter", 0x031},
    {"NtEnumerateKey", 0x032}, {"NtOpenFile", 0x033}, {"NtDelayExecution", 0x034}, {"NtQueryDirectoryFile", 0x035},
    {"NtQuerySystemInformation", 0x036}, {"NtOpenSection", 0x037}, {"NtQueryTimer", 0x038},
    {"NtFsControlFile", 0x039}, {"NtWriteVirtualMemory", 0x03A}, {"NtCloseObjectAuditAlarm", 0x03B},
    {"NtDuplicateObject", 0x03C}, {"NtQueryAttributesFile", 0x03D}, {"NtClearEvent", 0x03E},
    {"NtReadVirtualMemory", 0x03F}, {"NtOpenEvent", 0x040}, {"NtAdjustPrivilegesToken", 0x041},
    {"NtDuplicateToken", 0x042}, {"NtContinue", 0x043}, {"NtQueryDefaultUILanguage", 0x044},
    {"NtQueueApcThread", 0x045}, {"NtYieldExecution", 0x046}, {"NtAddAtom", 0x047}, {"NtCreateEvent", 0x048},
    {"NtQueryVolumeInformationFile", 0x049}, {"NtCreateSection", 0x04A}, {"NtFlushBuffersFile", 0x04B},
    {"NtApphelpCacheControl", 0x04C}, {"NtCreateProcessEx", 0x04D}, {"NtCreateThread", 0x04E},
    {"NtIsProcessInJob", 0x04F}, {"NtProtectVirtualMemory", 0x050}, {"NtQuerySection", 0x051},
    {"NtResumeThread", 0x052}, {"NtTerminateThread", 0x053}, {"NtReadRequestData", 0x054}, {"NtCreateFile", 0x055},
    {"NtQueryEvent", 0x056}, {"NtWriteRequestData", 0x057}, {"NtOpenDirectoryObject", 0x058},
    {"NtAccessCheckByTypeAndAuditAlarm", 0x059}, {"NtQuerySystemTime", 0x05A}, {"NtWaitForMultipleObjects", 0x05B},
    {"NtSetInformationObject", 0x05C}, {"NtCancelIoFile", 0x05D}, {"NtTraceEvent", 0x05E},
    {"NtPowerInformation", 0x05F}, {"NtSetValueKey", 0x060}, {"NtCancelTimer", 0x061}, {"NtSetTimer", 0x062},
    {"NtAccessCheckByType", 0x063}, {"NtAccessCheckByTypeResultList", 0x064},
    {"NtAccessCheckByTypeResultListAndAuditAlarm", 0x065},
    {"NtAccessCheckByTypeResultListAndAuditAlarmByHandle", 0x066}, {"NtAcquireCrossVmMutant", 0x067},
    {"NtAcquireProcessActivityReference", 0x068}, {"NtAddAtomEx", 0x069}, {"NtAddBootEntry", 0x06A},
    {"NtAddDriverEntry", 0x06B}, {"NtAdjustGroupsToken", 0x06C}, {"NtAdjustTokenClaimsAndDeviceGroups", 0x06D},
    {"NtAlertResumeThread", 0x06E}, {"NtAlertThread", 0x06F}, {"NtAlertThreadByThreadId", 0x070},
    {"NtAllocateLocallyUniqueId", 0x071}, {"NtAllocateReserveObject", 0x072},
    {"NtAllocateUserPhysicalPages", 0x073}, {"NtAllocateUserPhysicalPagesEx", 0x074}, {"NtAllocateUuids", 0x075},
    {"NtAllocateVirtualMemoryEx", 0x076}, {"NtAlpcAcceptConnectPort", 0x077}, {"NtAlpcCancelMessage", 0x078},
    {"NtAlpcConnectPort", 0x079}, {"NtAlpcConnectPortEx", 0x07A}, {"NtAlpcCreatePort", 0x07B},
    {"NtAlpcCreatePortSection", 0x07C}, {"NtAlpcCreateResourceReserve", 0x07D}, {"NtAlpcCreateSectionView", 0x07E},
    {"NtAlpcCreateSecurityContext", 0x07F}, {"NtAlpcDeletePortSection", 0x080},
    {"NtAlpcDeleteResourceReserve", 0x081}, {"NtAlpcDeleteSectionView", 0x082},
    {"NtAlpcDeleteSecurityContext", 0x083}, {"NtAlpcDisconnectPort", 0x084},
    {"NtAlpcImpersonateClientContainerOfPort", 0x085}, {"NtAlpcImpersonateClientOfPort", 0x086},
    {"NtAlpcOpenSenderProcess", 0x087}, {"NtAlpcOpenSenderThread", 0x088}, {"NtAlpcQueryInformation", 0x089},
    {"NtAlpcQueryInformationMessage", 0x08A}, {"NtAlpcRevokeSecurityContext", 0x08B},
    {"NtAlpcSendWaitReceivePort", 0x08C}, {"NtAlpcSetInformation", 0x08D}, {"NtAreMappedFilesTheSame", 0x08E},
    {"NtAssignProcessToJobObject", 0x08F}, {"NtAssociateWaitCompletionPacket", 0x090}, {"NtCallEnclave", 0x091},
    {"NtCancelIoFileEx", 0x092}, {"NtCancelSynchronousIoFile", 0x093}, {"NtCancelTimer2", 0x094},
    {"NtCancelWaitCompletionPacket", 0x095}, {"NtCommitComplete", 0x096}, {"NtCommitEnlistment", 0x097},
    {"NtCommitRegistryTransaction", 0x098}, {"NtCommitTransaction", 0x099}, {"NtCompactKeys", 0x09A},
    {"NtCompareObjects", 0x09B}, {"NtCompareSigningLevels", 0x09C}, {"NtCompareTokens", 0x09D},
    {"NtCompleteConnectPort", 0x09E}, {"NtCompressKey", 0x09F}, {"NtConnectPort", 0x0A0}, {"NtContinueEx", 0x0A1},
    {"NtConvertBetweenAuxiliaryCounterAndPerformanceCounter", 0x0A2}, {"NtCopyFileChunk", 0x0A3},
    {"NtCreateCrossVmEvent", 0x0A4}, {"NtCreateCrossVmMutant", 0x0A5}, {"NtCreateDebugObject", 0x0A6},
    {"NtCreateDirectoryObject", 0x0A7}, {"NtCreateDirectoryObjectEx", 0x0A8}, {"NtCreateEnclave", 0x0A9},
    {"NtCreateEnlistment", 0x0AA}, {"NtCreateEventPair", 0x0AB}, {"NtCreateIRTimer", 0x0AC},
    {"NtCreateIoCompletion", 0x0AD}, {"NtCreateJobObject", 0x0AE}, {"NtCreateJobSet", 0x0AF},
    {"NtCreateKeyTransacted", 0x0B0}, {"NtCreateKeyedEvent", 0x0B1}, {"NtCreateLowBoxToken", 0x0B2},
    {"NtCreateMailslotFile", 0x0B3}, {"NtCreateMutant", 0x0B4}, {"NtCreateNamedPipeFile", 0x0B5},
    {"NtCreatePagingFile", 0x0B6}, {"NtCreatePartition", 0x0B7}, {"NtCreatePort", 0x0B8},
    {"NtCreatePrivateNamespace", 0x0B9}, {"NtCreateProcess", 0x0BA}, {"NtCreateProfile", 0x0BB},
    {"NtCreateProfileEx", 0x0BC}, {"NtCreateRegistryTransaction", 0x0BD}, {"NtCreateResourceManager", 0x0BE},
    {"NtCreateSectionEx", 0x0BF}, {"NtCreateSemaphore", 0x0C0}, {"NtCreateSymbolicLinkObject", 0x0C1},
    {"NtCreateThreadEx", 0x0C2}, {"NtCreateTimer", 0x0C3}, {"NtCreateTimer2", 0x0C4}, {"NtCreateToken", 0x0C5},
    {"NtCreateTokenEx", 0x0C6}, {"NtCreateTransaction", 0x0C7}, {"NtCreateTransactionManager", 0x0C8},
    {"NtCreateUserProcess", 0x0C9}, {"NtCreateWaitCompletionPacket", 0x0CA}, {"NtCreateWaitablePort", 0x0CB},
    {"NtCreateWnfStateName", 0x0CC}, {"NtCreateWorkerFactory", 0x0CD}, {"NtDebugActiveProcess", 0x0CE},
    {"NtDebugContinue", 0x0CF}, {"NtDeleteAtom", 0x0D0}, {"NtDeleteBootEntry", 0x0D1},
    {"NtDeleteDriverEntry", 0x0D2}, {"NtDeleteFile", 0x0D3}, {"NtDeleteKey", 0x0D4},
    {"NtDeleteObjectAuditAlarm", 0x0D5}, {"NtDeletePrivateNamespace", 0x0D6}, {"NtDeleteValueKey", 0x0D7},
    {"NtDeleteWnfStateData", 0x0D8}, {"NtDeleteWnfStateName", 0x0D9}, {"NtDirectGraphicsCall", 0x0DA},
    {"NtDisableLastKnownGood", 0x0DB}, {"NtDisplayString", 0x0DC}, {"NtDrawText", 0x0DD},
    {"NtEnableLastKnownGood", 0x0DE}, {"NtEnumerateBootEntries", 0x0DF}, {"NtEnumerateDriverEntries", 0x0E0},
    {"NtEnumerateSystemEnvironmentValuesEx", 0x0E1}, {"NtEnumerateTransactionObject", 0x0E2},
    {"NtExtendSection", 0x0E3}, {"NtFilterBootOption", 0x0E4}, {"NtFilterToken", 0x0E5}, {"NtFilterTokenEx", 0x0E6},
    {"NtFlushBuffersFileEx", 0x0E7}, {"NtFlushInstallUILanguage", 0x0E8}, {"NtFlushInstructionCache", 0x0E9},
    {"NtFlushKey", 0x0EA}, {"NtFlushProcessWriteBuffers", 0x0EB}, {"NtFlushVirtualMemory", 0x0EC},
    {"NtFlushWriteBuffer", 0x0ED}, {"NtFreeUserPhysicalPages", 0x0EE}, {"NtFreezeRegistry", 0x0EF},
    {"NtFreezeTransactions", 0x0F0}, {"NtGetCachedSigningLevel", 0x0F1},
    {"NtGetCompleteWnfStateSubscription", 0x0F2}, {"NtGetContextThread", 0x0F3},
    {"NtGetCurrentProcessorNumber", 0x0F4}, {"NtGetCurrentProcessorNumberEx", 0x0F5},
    {"NtGetDevicePowerState", 0x0F6}, {"NtGetMUIRegistryInfo", 0x0F7}, {"NtGetNextProcess", 0x0F8},
    {"NtGetNextThread", 0x0F9}, {"NtGetNlsSectionPtr", 0x0FA}, {"NtGetNotificationResourceManager", 0x0FB},
    {"NtGetWriteWatch", 0x0FC}, {"NtImpersonateAnonymousToken", 0x0FD}, {"NtImpersonateThread", 0x0FE},
    {"NtInitializeEnclave", 0x0FF}, {"NtInitializeNlsFiles", 0x100}, {"NtInitializeRegistry", 0x101},
    {"NtInitiatePowerAction", 0x102}, {"NtIsSystemResumeAutomatic", 0x103}, {"NtIsUILanguageComitted", 0x104},
    {"NtListenPort", 0x105}, {"NtLoadDriver", 0x106}, {"NtLoadEnclaveData", 0x107}, {"NtLoadKey", 0x108},
    {"NtLoadKey2", 0x109}, {"NtLoadKeyEx", 0x10A}, {"NtLockFile", 0x10B}, {"NtLockProductActivationKeys", 0x10C},
    {"NtLockRegistryKey", 0x10D}, {"NtLockVirtualMemory", 0x10E}, {"NtMakePermanentObject", 0x10F},
    {"NtMakeTemporaryObject", 0x110}, {"NtManageHotPatch", 0x111}, {"NtManagePartition", 0x112},
    {"NtMapCMFModule", 0x113}, {"NtMapUserPhysicalPages", 0x114}, {"NtMapViewOfSectionEx", 0x115},
    {"NtModifyBootEntry", 0x116}, {"NtModifyDriverEntry", 0x117}, {"NtNotifyChangeDirectoryFile", 0x118},
    {"NtNotifyChangeDirectoryFileEx", 0x119}, {"NtNotifyChangeKey", 0x11A}, {"NtNotifyChangeMultipleKeys", 0x11B},
    {"NtNotifyChangeSession", 0x11C}, {"NtOpenEnlistment", 0x11D}, {"NtOpenEventPair", 0x11E},
    {"NtOpenIoCompletion", 0x11F}, {"NtOpenJobObject", 0x120}, {"NtOpenKeyEx", 0x121},
    {"NtOpenKeyTransacted", 0x122}, {"NtOpenKeyTransactedEx", 0x123}, {"NtOpenKeyedEvent", 0x124},
    {"NtOpenMutant", 0x125}, {"NtOpenObjectAuditAlarm", 0x126}, {"NtOpenPartition", 0x127},
    {"NtOpenPrivateNamespace", 0x128}, {"NtOpenProcessToken", 0x129}, {"NtOpenRegistryTransaction", 0x12A},
    {"NtOpenResourceManager", 0x12B}, {"NtOpenSemaphore", 0x12C}, {"NtOpenSession", 0x12D},
    {"NtOpenSymbolicLinkObject", 0x12E}, {"NtOpenThread", 0x12F}, {"NtOpenTimer", 0x130},
    {"NtOpenTransaction", 0x131}, {"NtOpenTransactionManager", 0x132}, {"NtPlugPlayControl", 0x133},
    {"NtPrePrepareComplete", 0x134}, {"NtPrePrepareEnlistment", 0x135}, {"NtPrepareComplete", 0x136},
    {"NtPrepareEnlistment", 0x137}, {"NtPrivilegeCheck", 0x138}, {"NtPrivilegeObjectAuditAlarm", 0x139},
    {"NtPrivilegedServiceAuditAlarm", 0x13A}, {"NtPropagationComplete", 0x13B}, {"NtPropagationFailed", 0x13C},
    {"NtPssCaptureVaSpaceBulk", 0x13D}, {"NtPulseEvent", 0x13E}, {"NtQueryAuxiliaryCounterFrequency", 0x13F},
    {"NtQueryBootEntryOrder", 0x140}, {"NtQueryBootOptions", 0x141}, {"NtQueryDebugFilterState", 0x142},
    {"NtQueryDirectoryFileEx", 0x143}, {"NtQueryDirectoryObject", 0x144}, {"NtQueryDriverEntryOrder", 0x145},
    {"NtQueryEaFile", 0x146}, {"NtQueryFullAttributesFile", 0x147}, {"NtQueryInformationAtom", 0x148},
    {"NtQueryInformationByName", 0x149}, {"NtQueryInformationEnlistment", 0x14A},
    {"NtQueryInformationJobObject", 0x14B}, {"NtQueryInformationPort", 0x14C},
    {"NtQueryInformationResourceManager", 0x14D}, {"NtQueryInformationTransaction", 0x14E},
    {"NtQueryInformationTransactionManager", 0x14F}, {"NtQueryInformationWorkerFactory", 0x150},
    {"NtQueryInstallUILanguage", 0x151}, {"NtQueryIntervalProfile", 0x152}, {"NtQueryIoCompletion", 0x153},
    {"NtQueryLicenseValue", 0x154}, {"NtQueryMultipleValueKey", 0x155}, {"NtQueryMutant", 0x156},
    {"NtQueryOpenSubKeys", 0x157}, {"NtQueryOpenSubKeysEx", 0x158}, {"NtQueryPortInformationProcess", 0x159},
    {"NtQueryQuotaInformationFile", 0x15A}, {"NtQuerySecurityAttributesToken", 0x15B},
    {"NtQuerySecurityObject", 0x15C}, {"NtQuerySecurityPolicy", 0x15D}, {"NtQuerySemaphore", 0x15E},
    {"NtQuerySymbolicLinkObject", 0x15F}, {"NtQuerySystemEnvironmentValue", 0x160},
    {"NtQuerySystemEnvironmentValueEx", 0x161}, {"NtQuerySystemInformationEx", 0x162},
    {"NtQueryTimerResolution", 0x163}, {"NtQueryWnfStateData", 0x164}, {"NtQueryWnfStateNameInformation", 0x165},
    {"NtQueueApcThreadEx", 0x166}, {"NtQueueApcThreadEx2", 0x167}, {"NtRaiseException", 0x168},
    {"NtRaiseHardError", 0x169}, {"NtReadOnlyEnlistment", 0x16A}, {"NtRecoverEnlistment", 0x16B},
    {"NtRecoverResourceManager", 0x16C}, {"NtRecoverTransactionManager", 0x16D},
    {"NtRegisterProtocolAddressInformation", 0x16E}, {"NtRegisterThreadTerminatePort", 0x16F},
    {"NtReleaseKeyedEvent", 0x170}, {"NtReleaseWorkerFactoryWorker", 0x171}, {"NtRemoveIoCompletionEx", 0x172},
    {"NtRemoveProcessDebug", 0x173}, {"NtRenameKey", 0x174}, {"NtRenameTransactionManager", 0x175},
    {"NtReplaceKey", 0x176}, {"NtReplacePartitionUnit", 0x177}, {"NtReplyWaitReplyPort", 0x178},
    {"NtRequestPort", 0x179}, {"NtResetEvent", 0x17A}, {"NtResetWriteWatch", 0x17B}, {"NtRestoreKey", 0x17C},
    {"NtResumeProcess", 0x17D}, {"NtRevertContainerImpersonation", 0x17E}, {"NtRollbackComplete", 0x17F},
    {"NtRollbackEnlistment", 0x180}, {"NtRollbackRegistryTransaction", 0x181}, {"NtRollbackTransaction", 0x182},
    {"NtRollforwardTransactionManager", 0x183}, {"NtSaveKey", 0x184}, {"NtSaveKeyEx", 0x185},
    {"NtSaveMergedKeys", 0x186}, {"NtSecureConnectPort", 0x187}, {"NtSerializeBoot", 0x188},
    {"NtSetBootEntryOrder", 0x189}, {"NtSetBootOptions", 0x18A}, {"NtSetCachedSigningLevel", 0x18B},
    {"NtSetCachedSigningLevel2", 0x18C}, {"NtSetContextThread", 0x18D}, {"NtSetDebugFilterState", 0x18E},
    {"NtSetDefaultHardErrorPort", 0x18F}, {"NtSetDefaultLocale", 0x190}, {"NtSetDefaultUILanguage", 0x191},
    {"NtSetDriverEntryOrder", 0x192}, {"NtSetEaFile", 0x193}, {"NtSetHighEventPair", 0x194},
    {"NtSetHighWaitLowEventPair", 0x195}, {"NtSetIRTimer", 0x196}, {"NtSetInformationDebugObject", 0x197},
    {"NtSetInformationEnlistment", 0x198}, {"NtSetInformationJobObject", 0x199}, {"NtSetInformationKey", 0x19A},
    {"NtSetInformationResourceManager", 0x19B}, {"NtSetInformationSymbolicLink", 0x19C},
    {"NtSetInformationToken", 0x19D}, {"NtSetInformationTransaction", 0x19E},
    {"NtSetInformationTransactionManager", 0x19F}, {"NtSetInformationVirtualMemory", 0x1A0},
    {"NtSetInformationWorkerFactory", 0x1A1}, {"NtSetIntervalProfile", 0x1A2}, {"NtSetIoCompletion", 0x1A3},
    {"NtSetIoCompletionEx", 0x1A4}, {"NtSetLdtEntries", 0x1A5}, {"NtSetLowEventPair", 0x1A6},
    {"NtSetLowWaitHighEventPair", 0x1A7}, {"NtSetQuotaInformationFile", 0x1A8}, {"NtSetSecurityObject", 0x1A9},
    {"NtSetSystemEnvironmentValue", 0x1AA}, {"NtSetSystemEnvironmentValueEx", 0x1AB},
    {"NtSetSystemInformation", 0x1AC}, {"NtSetSystemPowerState", 0x1AD}, {"NtSetSystemTime", 0x1AE},
    {"NtSetThreadExecutionState", 0x1AF}, {"NtSetTimer2", 0x1B0}, {"NtSetTimerEx", 0x1B1},
    {"NtSetTimerResolution", 0x1B2}, {"NtSetUuidSeed", 0x1B3}, {"NtSetVolumeInformationFile", 0x1B4},
    {"NtSetWnfProcessNotificationEvent", 0x1B5}, {"NtShutdownSystem", 0x1B6}, {"NtShutdownWorkerFactory", 0x1B7},
    {"NtSignalAndWaitForSingleObject", 0x1B8}, {"NtSinglePhaseReject", 0x1B9}, {"NtStartProfile", 0x1BA},
    {"NtStopProfile", 0x1BB}, {"NtSubscribeWnfStateChange", 0x1BC}, {"NtSuspendProcess", 0x1BD},
    {"NtSuspendThread", 0x1BE}, {"NtSystemDebugControl", 0x1BF}, {"NtTerminateEnclave", 0x1C0},
    {"NtTerminateJobObject", 0x1C1}, {"NtTestAlert", 0x1C2}, {"NtThawRegistry", 0x1C3},
    {"NtThawTransactions", 0x1C4}, {"NtTraceControl", 0x1C5}, {"NtTranslateFilePath", 0x1C6},
    {"NtUmsThreadYield", 0x1C7}, {"NtUnloadDriver", 0x1C8}, {"NtUnloadKey", 0x1C9}, {"NtUnloadKey2", 0x1CA},
    {"NtUnloadKeyEx", 0x1CB}, {"NtUnlockFile", 0x1CC}, {"NtUnlockVirtualMemory", 0x1CD},
    {"NtUnmapViewOfSectionEx", 0x1CE}, {"NtUnsubscribeWnfStateChange", 0x1CF}, {"NtUpdateWnfStateData", 0x1D0},
    {"NtVdmControl", 0x1D1}, {"NtWaitForAlertByThreadId", 0x1D2}, {"NtWaitForDebugEvent", 0x1D3},
    {"NtWaitForKeyedEvent", 0x1D4}, {"NtWaitForWorkViaWorkerFactory", 0x1D5}, {"NtWaitHighEventPair", 0x1D6},
    {"NtLoadKey3", 0x1D7}, {"NtWaitLowEventPair", 0x1D8},
};

int beer_win32_syscall_is_service_name(const char *name)
{
    if (!name) return 0;
    if (strncmp(name, "Nt", 2) && strncmp(name, "Zw", 2)) return 0;
    if (!strncmp(name, "Ntdll", 5)) return 0;               /* NtdllDefWindowProc_A and similar */
    if (!strcmp(name + 2, "GetTickCount") || !strcmp(name + 2, "CurrentTeb")) return 0;
    return name[2] >= 'A' && name[2] <= 'Z';
}

static char g_service_aliases[BEER_WIN32_SYSCALL_CAPACITY][64];
static int g_catalog_initialized;

static void service_catalog_init(void)
{
    if (g_catalog_initialized) return;
    _Static_assert(sizeof(g_windows_19045) / sizeof(*g_windows_19045) ==
                   BEER_WIN32_SYSCALL_EXTRA_BASE, "service prefix must be contiguous");
    for (size_t i = 0; i < sizeof(g_windows_19045) / sizeof(*g_windows_19045); ++i) {
        unsigned number = g_windows_19045[i].number;
        snprintf(g_services[number].name, sizeof(g_services[number].name), "%s", g_windows_19045[i].name);
        snprintf(g_service_aliases[number], sizeof(g_service_aliases[number]), "Zw%s", g_windows_19045[i].name + 2);
    }
    g_catalog_initialized = 1;
}

size_t beer_win32_syscall_count(void)
{
    service_catalog_init();
    return g_next_extra;
}

const char *beer_win32_syscall_name(uint32_t number, int zw_alias)
{
    service_catalog_init();
    if (number >= g_next_extra || !g_services[number].name[0]) return NULL;
    return zw_alias ? g_service_aliases[number] : g_services[number].name;
}

int beer_win32_syscall_supported(uint32_t number)
{
    service_catalog_init();
    return number < g_next_extra && g_services[number].fn != NULL;
}

int beer_win32_syscall_register(const char *name, BeerWin32SyscallFn fn)
{
    if (!beer_win32_syscall_is_service_name(name) || strlen(name) >= sizeof(g_services[0].name))
        return -1;
    char canonical[64];
    snprintf(canonical, sizeof(canonical), "Nt%s", name + 2);
    service_catalog_init();
    int number = -1;
    for (size_t i = 0; i < sizeof(g_windows_19045) / sizeof(*g_windows_19045); ++i)
        if (!strcmp(g_windows_19045[i].name, canonical)) number = g_windows_19045[i].number;
    if (number < 0) {
        for (unsigned i = BEER_WIN32_SYSCALL_EXTRA_BASE; i < g_next_extra; ++i)
            if (!strcmp(g_services[i].name, canonical)) number = (int)i;
    }
    if (number < 0) {
        if (g_next_extra >= BEER_WIN32_SYSCALL_CAPACITY) return -1;
        number = (int)g_next_extra++;
    }
    BeerWin32Service *service = &g_services[number];
    if (!service->name[0]) {
        snprintf(service->name, sizeof(service->name), "%s", canonical);
        snprintf(g_service_aliases[number], sizeof(g_service_aliases[number]), "Zw%s", canonical + 2);
    }
    if (!service->fn) service->fn = fn;
    return number;
}

size_t beer_win32_syscall_write_stub(uint8_t *out, size_t capacity, uint32_t number)
{
    static const uint8_t stub[BEER_WIN32_SYSCALL_STUB_SIZE] = {
        0x4C, 0x8B, 0xD1,                               /* mov r10, rcx */
        0xB8, 0, 0, 0, 0,                               /* mov eax, number */
        0xF6, 0x04, 0x25, 0x08, 0x03, 0xFE, 0x7F, 0x01, /* test byte ptr [7FFE0308h], 1 */
        0x75, 0x03,                                     /* jne int2e */
        0x0F, 0x05,                                     /* syscall */
        0xC3,                                           /* ret */
        0xCD, 0x2E,                                     /* int 2Eh */
        0xC3,                                           /* ret */
    };
    if (!out || capacity < sizeof(stub)) return 0;
    memcpy(out, stub, sizeof(stub));
    memcpy(out + 4, &number, sizeof(number));
    return sizeof(stub);
}

/* ---- Host or guest caller ----
 * Host code is the loader binary, shared objects and the vDSO. Everything else
 * that executes (PE images, guest allocations) is guest code. Ranges are cached
 * from /proc/self/maps, which is reread when an address is in no known range. */
typedef struct { uintptr_t start, end; uint8_t host; } BeerMapRange;
static BeerMapRange g_ranges[16384];
static _Atomic int g_range_count;
static atomic_flag g_ranges_lock = ATOMIC_FLAG_INIT;
static char g_exe_path[512];

static int mapping_is_host(const char *path)
{
    if (!path[0]) return 0;
    if (!strcmp(path, "[vdso]") || !strcmp(path, "[vsyscall]")) return 1;
    if (path[0] != '/') return 0;
    if (g_exe_path[0] && !strncmp(path, g_exe_path, strlen(g_exe_path))) return 1;
    for (const char *so = strstr(path, ".so"); so; so = strstr(so + 3, ".so"))
        if (so[3] == 0 || so[3] == '.' || so[3] == ' ') return 1;
    return 0;
}

static void ranges_refresh(void)
{
    while (atomic_flag_test_and_set_explicit(&g_ranges_lock, memory_order_acquire)) {}
    int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    int count = 0;
    static char buffer[1 << 16];
    static char line[1024];
    size_t line_length = 0;
    ssize_t got;
    while (fd >= 0 && (got = read(fd, buffer, sizeof(buffer))) > 0) {
        for (ssize_t i = 0; i < got; ++i) {
            char ch = buffer[i];
            if (ch != '\n') {
                if (line_length + 1 < sizeof(line)) line[line_length++] = ch;
                continue;
            }
            line[line_length] = 0;
            line_length = 0;
            unsigned long long start, end;
            char perms[8];
            int path_offset = 0;
            if (sscanf(line, "%llx-%llx %7s %*s %*s %*s %n", &start, &end, perms, &path_offset) < 3)
                continue;
            if (perms[2] != 'x' || count >= (int)(sizeof(g_ranges) / sizeof(*g_ranges))) continue;
            const char *path = path_offset ? line + path_offset : "";
            g_ranges[count].start = (uintptr_t)start;
            g_ranges[count].end = (uintptr_t)end;
            g_ranges[count].host = (uint8_t)mapping_is_host(path);
            ++count;
        }
    }
    if (fd >= 0) close(fd);
    atomic_store(&g_range_count, count);
    atomic_flag_clear_explicit(&g_ranges_lock, memory_order_release);
}

static int ranges_find(uintptr_t address)
{
    int count = atomic_load(&g_range_count);
    for (int i = 0; i < count; ++i)
        if (address >= g_ranges[i].start && address < g_ranges[i].end) return g_ranges[i].host;
    return -1;
}

static int address_is_host(uintptr_t address)
{
    int host = ranges_find(address);
    if (host < 0) {
        ranges_refresh();
        host = ranges_find(address);
    }
    return host == 1;
}

/* ---- Service dispatch ---- */
static void trace_object_name(const char *service, greg_t *regs, char *line, size_t size)
{
    uint64_t attributes = 0;
    if (!strcmp(service, "NtQueryAttributesFile") || !strcmp(service, "NtQueryFullAttributesFile"))
        attributes = (uint64_t)regs[REG_R10];
    else if (!strcmp(service, "NtCreateFile") || !strcmp(service, "NtOpenFile") ||
             !strcmp(service, "NtOpenSection"))
        attributes = (uint64_t)regs[REG_R8];
    if (!attributes) return;
    uint64_t object[3], unicode[2];
    uint16_t text[260];
    struct iovec local = { object, sizeof(object) };
    struct iovec remote = { (void *)(uintptr_t)attributes, sizeof(object) };
    if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) != (ssize_t)sizeof(object)) return;
    local = (struct iovec){ unicode, sizeof(unicode) };
    remote = (struct iovec){ (void *)(uintptr_t)object[2], sizeof(unicode) };
    if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) != (ssize_t)sizeof(unicode)) return;
    size_t chars = (unicode[0] & 0xffff) / 2;
    if (chars > 259) chars = 259;
    local = (struct iovec){ text, chars * 2 };
    remote = (struct iovec){ (void *)(uintptr_t)unicode[1], chars * 2 };
    if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) != (ssize_t)(chars * 2)) return;
    char narrow[264];
    for (size_t i = 0; i < chars; ++i) narrow[i] = text[i] < 0x80 ? (char)text[i] : '?';
    narrow[chars] = 0;
    int length = snprintf(line, size, "[SYSCALL]   object \"%s\"\n", narrow);
    if (length > 0) (void)!write(2, line, (size_t)length);
}

/* Performs a host system call from the SIGSYS handler for the interrupted host code: registers as the kernel ABI
 * (rax result, rdi rsi rdx r10 r8 r9 arguments). rt_sigprocmask is applied to the mask restored at sigreturn. Returns 0
 * for calls that must not run here (they change the process, the thread's signal frame or its alternate stack). */
static int host_syscall_in_handler(long number, ucontext_t *uc)
{
    greg_t *regs = uc->uc_mcontext.gregs;
    switch (number) {
    case SYS_rt_sigreturn: case SYS_clone: case SYS_fork: case SYS_vfork: case SYS_execve: case SYS_exit:
    case SYS_sigaltstack: case SYS_rt_sigsuspend:
#ifdef SYS_clone3
    case SYS_clone3:
#endif
#ifdef SYS_execveat
    case SYS_execveat:
#endif
        return 0;
    case SYS_rt_sigprocmask: {
        const int how = (int)regs[REG_RDI];
        const uint64_t *set = (const uint64_t *)(uintptr_t)regs[REG_RSI];
        uint64_t *old = (uint64_t *)(uintptr_t)regs[REG_RDX];
        uint64_t mask;
        memcpy(&mask, &uc->uc_sigmask, sizeof(mask));
        if ((size_t)regs[REG_R10] != sizeof(mask) || (set && how != SIG_BLOCK && how != SIG_UNBLOCK && how != SIG_SETMASK)) {
            regs[REG_RAX] = -EINVAL;
            return 1;
        }
        if (old) *old = mask;
        if (set) {
            /* SIGSYS stays deliverable: this code runs with guest calls blocked, so its next system call raises
             * SIGSYS, and a blocked SIGSYS kills the process (pthread_create blocks every signal around clone). */
            const uint64_t value = *set & ~((1ull << (SIGKILL - 1)) | (1ull << (SIGSTOP - 1)) | (1ull << (SIGSYS - 1)));
            mask = how == SIG_BLOCK ? mask | value : how == SIG_UNBLOCK ? mask & ~value : value;
            memcpy(&uc->uc_sigmask, &mask, sizeof(mask));
        }
        regs[REG_RAX] = 0;
        return 1;
    }
    default: {
        long result;
        register long r10 __asm__("r10") = (long)regs[REG_R10];
        register long r8 __asm__("r8") = (long)regs[REG_R8];
        register long r9 __asm__("r9") = (long)regs[REG_R9];
        __asm__ volatile("syscall"
                         : "=a"(result)
                         : "a"(number), "D"(regs[REG_RDI]), "S"(regs[REG_RSI]), "d"(regs[REG_RDX]),
                           "r"(r10), "r"(r8), "r"(r9)
                         : "rcx", "r11", "memory");
        regs[REG_RAX] = (greg_t)result;
        return 1;
    }
    }
}

static void beer_win32_syscall_signal(int sig, siginfo_t *info, void *context)
{
    (void)sig;
    beer_win32_syscall_selector = 0;        /* host code below may make system calls */
    if ((uintptr_t)context < 0x10000) {     /* not entered by the kernel: report how, then stop */
        uint64_t sp;
        __asm__ volatile("mov %%rsp, %0" : "=r"(sp));
        char text[256];
        int n = snprintf(text, sizeof(text), "[SYSCALL] FATAL: SIGSYS handler entered with sig=%d info=%p context=%p "
                         "return=%p rsp=0x%llx resume_rip=0x%llx\n", sig, (void *)info, context,
                         __builtin_return_address(0), (unsigned long long)sp,
                         (unsigned long long)beer_win32_syscall_resume_rip);
        if (n > 0) { ssize_t w = write(2, text, (size_t)n); (void)w; }
        const uint64_t *words = (const uint64_t *)(uintptr_t)(sp + 0x500);
        n = snprintf(text, sizeof(text), "[SYSCALL]   stack above: %llx %llx %llx %llx %llx %llx\n",
                     (unsigned long long)words[0], (unsigned long long)words[1], (unsigned long long)words[2],
                     (unsigned long long)words[3], (unsigned long long)words[4], (unsigned long long)words[5]);
        if (n > 0) { ssize_t w = write(2, text, (size_t)n); (void)w; }
        _exit(3);
    }
    ucontext_t *uc = (ucontext_t *)context;
    greg_t *regs = uc->uc_mcontext.gregs;
    uint64_t rip = (uint64_t)regs[REG_RIP];

    /* Host code reached without the import trampoline (a COM method called through its vtable, a host signal
     * handler) while guest calls were blocked. The call is made here on its behalf and the code continues with guest
     * calls still blocked: re-running it natively left the selector off until some later trampoline return, and guest
     * code running meanwhile had its raw SYSCALLs executed as Linux system calls (FH6: NtClose 0xF became
     * rt_sigreturn, "bad frame in rt_sigreturn", killed). Calls that cannot run inside a signal handler (process and
     * signal-frame changes) are still re-run natively as before. */
    if (address_is_host((uintptr_t)rip)) {
        const long number = (long)info->si_syscall;
        static int legacy = -1;   /* BEER_SYSCALL_LEGACY_HOST=1: the previous re-run-natively behaviour (bisection) */
        if (legacy < 0) { const char *v = getenv("BEER_SYSCALL_LEGACY_HOST"); legacy = v && !strcmp(v, "1"); }
        if (legacy) {
            regs[REG_RAX] = (greg_t)(unsigned)info->si_syscall;
            regs[REG_RIP] = (greg_t)(rip - 2);
            return;
        }
        static int stats = -1;   /* BEER_SYSCALL_HOST_STATS: how often host code reaches here, by Linux number */
        if (stats < 0) stats = getenv("BEER_SYSCALL_HOST_STATS") != NULL;
        if (stats) {
            static _Atomic uint64_t total, by_number[512];
            if (number >= 0 && number < 512) atomic_fetch_add(&by_number[number], 1);
            if (atomic_fetch_add(&total, 1) % 100000 == 99999) {
                char line[512];
                int n = snprintf(line, sizeof(line), "[SYSCALL] host calls served in the handler: %llu; top:",
                                 (unsigned long long)atomic_load(&total));
                for (int k = 0; k < 6; ++k) {
                    int best = -1; uint64_t most = 0;
                    for (int i = 0; i < 512; ++i) {
                        uint64_t v = atomic_load(&by_number[i]);
                        int taken = 0;
                        for (int j = 0; j < k; ++j) (void)j;
                        if (v > most && !taken) { most = v; best = i; }
                    }
                    if (best < 0) break;
                    n += snprintf(line + n, sizeof(line) - (size_t)n, " %d=%llu", best, (unsigned long long)most);
                    atomic_store(&by_number[best], 0);    /* report-and-reset keeps this simple */
                }
                n += snprintf(line + n, sizeof(line) - (size_t)n, "\n");
                (void)!write(2, line, (size_t)n);
            }
        }
        if (host_syscall_in_handler(number, uc)) {
            regs[REG_RCX] = (greg_t)rip;          /* what SYSCALL itself leaves there */
            regs[REG_R11] = regs[REG_EFL];
            regs[REG_RIP] = (greg_t)(uintptr_t)beer_win32_syscall_resume_rcx;   /* blocks guest calls again */
            return;
        }
        if (number == SYS_rt_sigreturn) {
            /* A handler that blocked guest calls for its return (beer_prepare_direct_guest_resume) traps on its own
             * rt_sigreturn. Re-running it natively used to resume the guest with its calls allowed, every guest
             * exception return: guest SYSCALLs then ran as Linux system calls. The frame it restores is at RSP
             * (rt_sigframe.uc, the return address already popped): send a guest resumption through the resume stub,
             * which blocks guest calls again once that context is back. */
            ucontext_t *outer = (ucontext_t *)(uintptr_t)regs[REG_RSP];
            if (outer && !((uintptr_t)outer & 7)) {
                greg_t *outer_regs = outer->uc_mcontext.gregs;
                const uint64_t outer_rip = (uint64_t)outer_regs[REG_RIP];
                if (outer_rip && !address_is_host((uintptr_t)outer_rip))
                    arm_guest_resume(outer_regs, outer_rip);
            }
        }
        {   /* BEER_SYSCALL_HOST_STATS: host calls re-run natively leave guest calls allowed until the next trampoline */
            static _Atomic int rerun_logged;
            if (stats && atomic_fetch_add(&rerun_logged, 1) < 32) {
                char line[160];
                int n = snprintf(line, sizeof(line), "[SYSCALL] host call %ld re-run natively at rip 0x%llx tid %ld\n",
                                 number, (unsigned long long)rip, (long)syscall(SYS_gettid));
                if (n > 0) (void)!write(2, line, (size_t)n);
            }
        }
        regs[REG_RAX] = (greg_t)(unsigned)info->si_syscall;
        regs[REG_RIP] = (greg_t)(rip - 2);
        return;
    }

    uint64_t status = BEER_STATUS_INVALID_SYSTEM_SERVICE;
    unsigned number = (unsigned)info->si_syscall;
    BeerWin32Service *service =
        number < BEER_WIN32_SYSCALL_CAPACITY && g_services[number].name[0] ? &g_services[number] : NULL;

    /* Trapped by the seccomp backstop, not by dispatch: guest code ran with the selector off (a guest function called
     * by Beer without blocking its calls). Without the filter this call would have run as Linux system call
     * `number`. The first ones are reported with their caller. */
    if (info->si_code != SYS_USER_DISPATCH) {
        static _Atomic int reported;
        if (atomic_fetch_add(&reported, 1) < 64) {
            uint64_t ret = 0;
            const uint64_t sp = (uint64_t)regs[REG_RSP];
            if (sp >= 0x10000 && !(sp & 7)) {
                struct iovec local = { &ret, sizeof(ret) }, remote = { (void *)(uintptr_t)sp, sizeof(ret) };
                if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) != (ssize_t)sizeof(ret)) ret = 0;
            }
            char line[256];
            int n = snprintf(line, sizeof(line), "[SYSCALL] seccomp backstop: guest service 0x%x %s at rip 0x%llx "
                             "(return 0x%llx, si_code %d) ran with guest calls allowed\n", number,
                             service ? service->name : "?", (unsigned long long)rip, (unsigned long long)ret,
                             info->si_code);
            if (n > 0) (void)!write(2, line, (size_t)n);
        }
    }

    /* Stack arguments five onwards follow the return address and the 32-byte
     * home area. Read them without trusting the guest RSP. */
    uint64_t stack[8] = {0};
    const uint64_t arguments = (uint64_t)regs[REG_RSP] + 0x28;
    uint64_t stack_base = 0, stack_limit = 0;      /* the thread's TEB: NT_TIB StackBase / StackLimit */
    uint64_t teb = 0;
    __asm__ volatile("rdgsbase %0" : "=r"(teb));
    if (teb) {
        stack_base = ((const volatile uint64_t *)(uintptr_t)teb)[1];
        stack_limit = ((const volatile uint64_t *)(uintptr_t)teb)[2];
    }
    if (stack_limit < stack_base && arguments >= stack_limit && arguments + sizeof(stack) <= stack_base) {
        /* Committed stack between RSP and the stack base: a plain copy, without a system call. */
        memcpy(stack, (const void *)(uintptr_t)arguments, sizeof(stack));
    } else {
        struct iovec local = { stack, sizeof(stack) };
        struct iovec remote = { (void *)(uintptr_t)arguments, sizeof(stack) };
        if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) != (ssize_t)sizeof(stack))
            memset(stack, 0, sizeof(stack));
    }

    BeerWin32SyscallObserver observer = beer_win32_syscall_next_observer;
    if (observer) {
        const BeerWin32SyscallFrame frame = {(uint64_t)regs[REG_RSP], (uint64_t)regs[REG_RBP], rip};
        beer_win32_syscall_next_observer = NULL;
        observer(service ? service->name : "unknown", &frame);
    }

    if (service && g_continue && !strcmp(service->name, "NtContinue")) {
        const uint64_t context = (uint64_t)regs[REG_R10];
        status = g_continue(uc, context, (uint64_t)regs[REG_RDX]);
        if (observer && status == 0) {
            const int saved_errno = errno;
            const uint64_t tid = teb ? ((const volatile uint64_t *)(uintptr_t)teb)[9] : 0;
            char line[288];
            const int n = snprintf(line, sizeof(line),
                "[SYSCALL-OBSERVED-CONTINUE] tid=%llu rip=%llx rsp=%llx rbp=%llx eax=%x ecx=%x edx=%x eflags=%llx\n",
                (unsigned long long)tid, (unsigned long long)regs[REG_RIP],
                (unsigned long long)regs[REG_RSP], (unsigned long long)regs[REG_RBP],
                (unsigned)regs[REG_RAX], (unsigned)regs[REG_RCX], (unsigned)regs[REG_RDX],
                (unsigned long long)regs[REG_EFL]);
            if (n > 0 && (size_t)n < sizeof(line)) (void)!write(2, line, (size_t)n);
            const BeerWin32SyscallFrame resumed = {
                (uint64_t)regs[REG_RSP], (uint64_t)regs[REG_RBP], (uint64_t)regs[REG_RIP],
            };
            observer("NtContinue-resume", &resumed);
            errno = saved_errno;
        }
        if (g_trace < 0) g_trace = (getenv("BEER_API_TRACE") != NULL && !getenv("BEER_API_TRACE_THREAD") && !getenv("BEER_API_TRACE_MODULE")) || getenv("BEER_SYSCALL_DIAGNOSTICS") != NULL;
        if (g_trace) {
            char line[160];
            int length = snprintf(line, sizeof(line), "[SYSCALL] 0x%x NtContinue(%llx) rip=%llx -> 0x%x, resume rip=%llx rsp=%llx\n",
                                  number, (unsigned long long)context, (unsigned long long)rip, (unsigned)status,
                                  (unsigned long long)regs[REG_RIP], (unsigned long long)regs[REG_RSP]);
            if (length > 0) (void)!write(2, line, (size_t)length);
        }
        if (status == 0) {                  /* the frame now holds the CONTEXT's registers */
            resume_guest(regs, (uint64_t)regs[REG_RIP]);
            return;
        }
    } else if (service && service->fn) {
        beer_win32_syscall_guest_rsp = (uint64_t)regs[REG_RSP];   /* diagnostics: the caller's stack */
        const uint64_t outer_rdi = beer_win32_syscall_guest_rdi;
        beer_win32_syscall_guest_rdi = (uint64_t)regs[REG_RDI];
        const BeerWin32SyscallFrame frame = {
            (uint64_t)regs[REG_RSP], (uint64_t)regs[REG_RBP], rip,
        };
        const BeerWin32SyscallFrame *outer_frame = beer_win32_syscall_frame;
        beer_win32_syscall_frame = &frame;
        status = (uint32_t)service->fn((uint64_t)regs[REG_R10], (uint64_t)regs[REG_RDX],
                                       (uint64_t)regs[REG_R8], (uint64_t)regs[REG_R9],
                                       stack[0], stack[1], stack[2], stack[3],
                                       stack[4], stack[5], stack[6], stack[7]);
        beer_win32_syscall_guest_rdi = outer_rdi;
        beer_win32_syscall_frame = outer_frame;
    } else if (service) {
        status = BEER_STATUS_NOT_IMPLEMENTED;
    }

    if (g_trace < 0) g_trace = (getenv("BEER_API_TRACE") != NULL && !getenv("BEER_API_TRACE_THREAD") && !getenv("BEER_API_TRACE_MODULE")) || getenv("BEER_SYSCALL_DIAGNOSTICS") != NULL;
    /* BEER_SYSCALL_TRACE_THREAD=<tid>[,<tid>...], using TEB ClientId.UniqueThread. */
    static __thread int trace_match = -1;
    static __thread uint64_t trace_tid;
    const uint64_t tid = teb ? ((const volatile uint64_t *)(uintptr_t)teb)[9] : 0;
    if (trace_match < 0 || trace_tid != tid) {
        const int saved_errno = errno;
        const char *p = getenv("BEER_SYSCALL_TRACE_THREAD");
        trace_tid = tid;
        trace_match = 0;
        while (tid && p && *p >= '0' && *p <= '9') {
            char *end;
            errno = 0;
            const unsigned long long id = strtoull(p, &end, 10);
            if (!errno && id == tid && (!*end || *end == ',')) { trace_match = 1; break; }
            if (*end != ',') break;
            p = end + 1;
        }
        errno = saved_errno;
    }
    const int thread_traced = trace_match;
    if (g_trace || thread_traced || !service || !service->fn) {
        static _Atomic uint8_t invalid_reported[BEER_WIN32_SYSCALL_CAPACITY];
        int first = service ? !service->reported
                            : number >= BEER_WIN32_SYSCALL_CAPACITY || !atomic_exchange(&invalid_reported[number], 1);
        if (g_trace || thread_traced || first) {
            char line[320];
            int length = snprintf(line, sizeof(line),
                                  "[SYSCALL] 0x%x %s(%llx, %llx, %llx, %llx, [%llx]) rip=%llx -> 0x%llx%s tid=%llu\n",
                                  number, service ? service->name : "<no Beer service>",
                                  (unsigned long long)regs[REG_R10], (unsigned long long)regs[REG_RDX],
                                  (unsigned long long)regs[REG_R8], (unsigned long long)regs[REG_R9],
                                  (unsigned long long)stack[0], (unsigned long long)rip, (unsigned long long)status,
                                  service && !service->fn ? " (not implemented)" : "", (unsigned long long)tid);
            if (length > 0) (void)!write(2, line, (size_t)length);
            if (service) {
                service->reported = 1;
                trace_object_name(service->name, regs, line, sizeof(line));
                /* Read only successful in/out values, without dereferencing guest pointers. */
                if ((g_trace || thread_traced) && !status && !strcmp(service->name, "NtProtectVirtualMemory")) {
                    uint64_t range[2];
                    uint32_t old;
                    const struct iovec local[] = {{range, sizeof(range)}, {&old, sizeof(old)}};
                    const struct iovec remote[] = {{(void *)(uintptr_t)regs[REG_RDX], 8},
                                                   {(void *)(uintptr_t)regs[REG_R8], 8},
                                                   {(void *)(uintptr_t)stack[0], 4}};
                    if (process_vm_readv(getpid(), local, 2, remote, 3, 0) == (ssize_t)(sizeof(range) + sizeof(old))) {
                        length = snprintf(line, sizeof(line), "[SYSCALL-PROTECT] rip=0x%llx base=0x%llx size=0x%llx old=0x%x new=0x%x\n",
                                          (unsigned long long)rip, (unsigned long long)range[0], (unsigned long long)range[1],
                                          old, (uint32_t)regs[REG_R9]);
                        if (length > 0) (void)!write(2, line, (size_t)length);
                    }
                }
                /* Query results and affinity arguments, as hex (diagnostic). */
                const char *nm = service->name;
                if (thread_traced) {
                    if (!status && !strcmp(nm, "NtQueryPerformanceCounter")) {
                        uint64_t values[2] = {0};
                        const struct iovec local = {values, sizeof(values)};
                        const struct iovec remote[] = {{(void *)(uintptr_t)regs[REG_R10], 8},
                                                       {(void *)(uintptr_t)regs[REG_RDX], 8}};
                        const unsigned count = regs[REG_RDX] ? 2 : 1;
                        if (process_vm_readv(getpid(), &local, 1, remote, count, 0) == (ssize_t)(count * 8)) {
                            length = snprintf(line, sizeof(line), "[SYSCALL-QPC] tid=%llu counter=%llu frequency=%llu\n",
                                              (unsigned long long)tid, (unsigned long long)values[0],
                                              (unsigned long long)values[1]);
                            if (length > 0) (void)!write(2, line, (size_t)length);
                        }
                    }
                    if (!strcmp(nm, "NtCreateFile")) {
                        uint64_t iosb[2];
                        const struct iovec local = { iosb, sizeof(iosb) };
                        const struct iovec remote = { (void *)(uintptr_t)regs[REG_R9], sizeof(iosb) };
                        if (!status && process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == (ssize_t)sizeof(iosb))
                            length = snprintf(line, sizeof(line), "[SYSCALL-FILE-CREATE] disposition=%u status=0x%x action=%llu\n",
                                              (uint32_t)stack[3], status, (unsigned long long)iosb[1]);
                        else
                            length = snprintf(line, sizeof(line), "[SYSCALL-FILE-CREATE] disposition=%u status=0x%x action=unavailable\n",
                                              (uint32_t)stack[3], status);
                        if (length > 0) (void)!write(2, line, (size_t)length);
                    }
                    if (!status && (uint32_t)regs[REG_R9] == 0x4000 && !strcmp(nm, "NtFreeVirtualMemory")) {
                        uint64_t range[2];
                        const struct iovec local = { range, sizeof(range) };
                        const struct iovec remote[] = {{(void *)(uintptr_t)regs[REG_RDX], 8},
                                                       {(void *)(uintptr_t)regs[REG_R8], 8}};
                        if (process_vm_readv(getpid(), &local, 1, remote, 2, 0) == (ssize_t)sizeof(range)) {
                            length = snprintf(line, sizeof(line), "[SYSCALL-DECOMMIT] base=0x%llx size=0x%llx\n",
                                              (unsigned long long)range[0], (unsigned long long)range[1]);
                            if (length > 0) (void)!write(2, line, (size_t)length);
                        }
                    }
                    const uint32_t cls = (uint32_t)stack[0];
                    const int set_size = (cls == 19 || cls == 20) && !strcmp(nm, "NtSetInformationFile");
                    const int query_size = cls == 5 && !status && !strcmp(nm, "NtQueryInformationFile");
                    const size_t size = query_size ? 16 : set_size ? 8 : 0;
                    if (size && (uint32_t)regs[REG_R9] >= size) {
                        int64_t sizes[2];
                        const struct iovec local = { sizes, size };
                        const struct iovec remote = { (void *)(uintptr_t)regs[REG_R8], size };
                        if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == (ssize_t)size) {
                            if (query_size)
                                length = snprintf(line, sizeof(line), "[SYSCALL-FILE-SIZE] query allocation=%lld eof=%lld\n",
                                                  (long long)sizes[0], (long long)sizes[1]);
                            else
                                length = snprintf(line, sizeof(line), "[SYSCALL-FILE-SIZE] set %s=%lld status=0x%x\n",
                                                  cls == 19 ? "allocation" : "eof", (long long)sizes[0], status);
                            if (length > 0) (void)!write(2, line, (size_t)length);
                        }
                    }
                }
                const uint8_t *buffer = NULL;
                size_t bytes = 0;
                if (status == 0 && !strcmp(nm, "NtQuerySystemInformation")) {
                    buffer = (const uint8_t *)(uintptr_t)regs[REG_RDX]; bytes = (size_t)regs[REG_R8];
                } else if (status == 0 && (!strcmp(nm, "NtQueryInformationProcess") || !strcmp(nm, "NtQueryInformationThread"))) {
                    buffer = (const uint8_t *)(uintptr_t)regs[REG_R8]; bytes = (size_t)regs[REG_R9];
                } else if (!strcmp(nm, "NtSetInformationThread") || !strcmp(nm, "NtDelayExecution")) {
                    buffer = (const uint8_t *)(uintptr_t)(nm[2] == 'S' ? regs[REG_R8] : regs[REG_RDX]); bytes = 8;
                }
                if (g_trace && buffer) {
                    if (bytes > 64) bytes = 64;
                    int used = snprintf(line, sizeof(line), "[SYSCALL]   data:");
                    for (size_t i = 0; i < bytes && used < (int)sizeof(line) - 4; ++i)
                        used += snprintf(line + used, sizeof(line) - (size_t)used, "%s%02x", (i % 8) ? "" : " ", buffer[i]);
                    used += snprintf(line + used, sizeof(line) - (size_t)used, "\n");
                    (void)!write(2, line, (size_t)used);
                }
            }
        }
    }
    regs[REG_RAX] = (greg_t)status;
    /* The syscall instruction itself loads RCX with the return address and R11 with RFLAGS, and sysret
     * returns them that way. Under syscall user dispatch the instruction is not executed, so the guest
     * would see its old RCX/R11; code that checks them after a direct system call (protectors) diverges. */
    regs[REG_RCX] = (greg_t)rip;
    regs[REG_R11] = regs[REG_EFL];
    resume_guest(regs, rip);
}

/* A second net under syscall user dispatch: a seccomp filter that traps (SIGSYS, served by the same handler) every
 * x86-64 system call made from guest code addresses, so a guest SYSCALL is never executed by Linux even when some
 * path left the selector off (guest code entered from Beer without re-blocking: a callback, an init routine, a
 * handler). FH6's xgameruntime called ntdll!NtClose there; service 0xF ran as rt_sigreturn and the kernel killed the
 * process ("bad frame in rt_sigreturn"). Guest code lives below 4 GiB (Beer's system modules, protector stubs) and in
 * the executable's range 0x100000000..0x17fffffff; Beer's own code and libraries are at 0x55.. and 0x7f... Syscall
 * user dispatch is checked first, so with the selector on nothing changes. Opt-in: BEER_GUEST_SECCOMP=1. */
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <linux/audit.h>
#include <stddef.h>
static void install_guest_seccomp(void)
{
    /* Opt-in (BEER_GUEST_SECCOMP=1): on by default it broke RE8's protection start-up ("Internal error 0x0A:
     * Protection initialization failed"), whose code in those ranges makes calls this filter must not take. */
    const char *opt = getenv("BEER_GUEST_SECCOMP");
    if (!opt || strcmp(opt, "1")) return;
    enum { ARCH = offsetof(struct seccomp_data, arch), IP_LO = offsetof(struct seccomp_data, instruction_pointer),
           IP_HI = offsetof(struct seccomp_data, instruction_pointer) + 4 };
    /* Jumps are relative to the next instruction.
     *  0 ld arch            1 jeq x86_64 ? 2 : 10   2 ld ip.hi          3 jeq 0 ? 4 : 6
     *  4 ld ip.lo           5 jge 0x10000 ? 9 : 10  6 jeq 1 ? 7 : 10    7 ld ip.lo
     *  8 jge 0x80000000 ? 10 : 9                    9 trap              10 allow */
    struct sock_filter program[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, ARCH),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_X86_64, 0, 8),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, IP_HI),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0, 0, 2),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, IP_LO),
        BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, 0x10000, 3, 4),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 1, 0, 3),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, IP_LO),
        BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, 0x80000000u, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog fprog = { (unsigned short)(sizeof(program) / sizeof(program[0])), program };
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 ||
        syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &fprog) != 0) {
        static int reported;
        if (!reported++) perror("[SYSCALL] guest seccomp filter");
    }
}

void beer_win32_syscall_thread_init(void)
{
    if (!g_installed) return;
    beer_win32_syscall_selector = 0;
    if (prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_ON, 0, 0,
              &beer_win32_syscall_selector) != 0) {
        static int reported;
        if (!reported++) perror("[SYSCALL] PR_SET_SYSCALL_USER_DISPATCH");
    }
}

int beer_win32_syscall_active(void) { return g_installed; }

void beer_win32_syscall_refresh_ranges(void)
{
    if (g_installed) ranges_refresh();
}

int beer_win32_syscall_install(void)
{
    ssize_t length = readlink("/proc/self/exe", g_exe_path, sizeof(g_exe_path) - 1);
    g_exe_path[length > 0 ? length : 0] = 0;

    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_sigaction = beer_win32_syscall_signal;
    /* A Beer implementation can run guest code (for example a callback), and
     * that code may make another system call, so SIGSYS stays deliverable
     * while the handler runs. */
    action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    if (sigaction(SIGSYS, &action, NULL) != 0) return 0;

    beer_win32_syscall_selector = 0;
    if (prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_ON, 0, 0,
              &beer_win32_syscall_selector) != 0)
        return 0;
    g_installed = 1;
    ranges_refresh();
    install_guest_seccomp();
    return 1;
}
