/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * whp_caps - which WHP features does this Windows offer that a user-mode
 * VMBus and GPU-PV would need? Unknown U2 of docs/GPUP_STUDY.md (branch
 * study/gpup), written up with its result columns in docs/WHP_CAPS.md.
 *
 * It
 *   1. prints Windows' version and build, the CPU, and whether the
 *      hypervisor runs (CPUID 40000000h and WHvCapabilityCodeHypervisorPresent);
 *   2. looks up every export of WinHvPlatform.dll and WinHvEmulation.dll
 *      (GetProcAddress: a missing one is reported, never fatal);
 *   3. asks WHvGetCapability for every capability code and prints the raw
 *      value and its bits, marking with '*' the bits the study needs
 *      (hypercall, MSR and CPUID exits, APIC emulation, SynIC, signal
 *      events, unknown SynIC connections, VPCI);
 *   4. really tries the operations on a small partition with one vCPU and
 *      no guest code: SynIC, hypercall page and hypercall exits switched
 *      on; SynIC registers set from the host; a SynIC message posted and
 *      a SynIC event signalled, each looked for in the guest's pages;
 *      notification ports (event and doorbell), triggers, the older
 *      doorbell events; WHvMapGpaRange2 with this process's own handle;
 *      the VPCI calls once each, with arguments that must be refused;
 *   5. prints a PASS / FAIL / MISSING table and a U2 summary.
 *
 * Only this process is touched: its own partitions, its own memory, its
 * own process handle. No administrator rights are needed or used.
 * Everything is unmapped and deleted before it ends. WinHvPlatform.dll
 * and WinHvEmulation.dll are loaded from System32 only, at run time.
 *
 * The MinGW-w64 headers this project builds with predate most of these
 * functions, so their types, codes and bit numbers are written out here
 * (prefix Wc / WC_), from mingw-w64 master's winhvplatformdefs.h (read
 * 2026-12-28; it follows the Windows SDK's). Build with that header to
 * check every one of them:
 *   x86_64-w64-mingw32-gcc -DWC_HEADER_CHECK -I<dir with master's
 *     winhvplatform.h and winhvplatformdefs.h> -O2 -Wall -Wextra -static
 *     -o whp_caps_check.exe tools/probe/whp_caps.c
 *   whp_caps_check.exe -check-header       (also under Wine)
 *
 * Build (one file, no dependencies; x64 Windows only):
 *   make probe-whp-caps
 * or by hand:
 *   x86_64-w64-mingw32-gcc -std=gnu11 -O2 -Wall -Wextra -static -o build/whp_caps.exe tools/probe/whp_caps.c
 *
 * Run:  .\whp_caps.exe -o caps-pc.txt      (docs/WHP_CAPS.md)
 */
#ifndef _WIN32
#error "whp_caps is a Windows program: build it with MinGW-w64 (make probe-whp-caps)"
#endif
#define __USE_MINGW_ANSI_STDIO 1   /* %llu in printf */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>
#include <sys/stat.h>
#include <cpuid.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef WC_HEADER_CHECK
#include <winhvplatform.h>
#endif

_Static_assert(sizeof(void *) == 8, "x64 only");

/* ------------------------------------------------------------ output */
static FILE *g_file;   /* -o FILE, or NULL */

static void out(const char *fmt, ...) __attribute__((format(gnu_printf, 1, 2)));
static void out(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    if (g_file) {
        va_start(ap, fmt);
        vfprintf(g_file, fmt, ap);
        va_end(ap);
    }
    fflush(stdout);
}

/* Text from the system (CPU name, registry strings) as plain ASCII only. */
static void ascii_copy(char *d, size_t n, const char *s)
{
    size_t i = 0;
    for (; i + 1 < n && s[i]; i++)
        d[i] = (s[i] >= 0x20 && s[i] < 0x7F) ? s[i] : '?';
    d[i] = 0;
}

/* ------------------------------------------------------------ HRESULTs */
static const char *hv_status_name(unsigned code)
{
    /* HV_STATUS_* (TLFS; Linux include/hyperv/hvgdk_mini.h) */
    switch (code) {
    case 0x02: return "INVALID_HYPERCALL_CODE";
    case 0x03: return "INVALID_HYPERCALL_INPUT";
    case 0x04: return "INVALID_ALIGNMENT";
    case 0x05: return "INVALID_PARAMETER";
    case 0x06: return "ACCESS_DENIED";
    case 0x07: return "INVALID_PARTITION_STATE";
    case 0x08: return "OPERATION_DENIED";
    case 0x09: return "UNKNOWN_PROPERTY";
    case 0x0A: return "PROPERTY_VALUE_OUT_OF_RANGE";
    case 0x0B: return "INSUFFICIENT_MEMORY";
    case 0x0D: return "INVALID_PARTITION_ID";
    case 0x0E: return "INVALID_VP_INDEX";
    case 0x10: return "NOT_FOUND";
    case 0x11: return "INVALID_PORT_ID";
    case 0x12: return "INVALID_CONNECTION_ID";
    case 0x13: return "INSUFFICIENT_BUFFERS";
    case 0x14: return "NOT_ACKNOWLEDGED";
    case 0x15: return "INVALID_VP_STATE";
    case 0x1D: return "NO_RESOURCES";
    case 0x20: return "PROCESSOR_FEATURE_NOT_SUPPORTED";
    case 0x50: return "INVALID_REGISTER_VALUE";
    case 0x71: return "OPERATION_FAILED";
    default: return NULL;
    }
}

/* "0x80070057 E_INVALIDARG"; the hex value is the result, the name a help. */
static const char *hr_text(long hr, char *b, size_t n)
{
    unsigned long u = (unsigned long)hr & 0xFFFFFFFFul;
    const char *nm = NULL;
    switch (u) {
    case 0x00000000ul: nm = "S_OK"; break;
    case 0x00000001ul: nm = "S_FALSE"; break;
    case 0x80004001ul: nm = "E_NOTIMPL"; break;
    case 0x80004002ul: nm = "E_NOINTERFACE"; break;
    case 0x80004003ul: nm = "E_POINTER"; break;
    case 0x80004005ul: nm = "E_FAIL"; break;
    case 0x8000FFFFul: nm = "E_UNEXPECTED"; break;
    case 0x80070005ul: nm = "E_ACCESSDENIED"; break;
    case 0x80070006ul: nm = "E_HANDLE"; break;
    case 0x8007000Eul: nm = "E_OUTOFMEMORY"; break;
    case 0x80070032ul: nm = "ERROR_NOT_SUPPORTED"; break;
    case 0x80070057ul: nm = "E_INVALIDARG"; break;
    case 0x80070490ul: nm = "ERROR_NOT_FOUND"; break;
    case 0x80370300ul: nm = "WHV_E_UNKNOWN_CAPABILITY"; break;
    case 0x80370301ul: nm = "WHV_E_INSUFFICIENT_BUFFER"; break;
    case 0x80370302ul: nm = "WHV_E_UNKNOWN_PROPERTY"; break;
    case 0x80370303ul: nm = "WHV_E_UNSUPPORTED_HYPERVISOR_CONFIG"; break;
    case 0x80370304ul: nm = "WHV_E_INVALID_PARTITION_CONFIG"; break;
    case 0x80370305ul: nm = "WHV_E_GPA_RANGE_NOT_FOUND"; break;
    case 0x80370306ul: nm = "WHV_E_VP_ALREADY_EXISTS"; break;
    case 0x80370307ul: nm = "WHV_E_VP_DOES_NOT_EXIST"; break;
    case 0x80370308ul: nm = "WHV_E_INVALID_VP_STATE"; break;
    case 0x80370309ul: nm = "WHV_E_INVALID_VP_REGISTER_NAME"; break;
    case 0x80370310ul: nm = "WHV_E_UNSUPPORTED_PROCESSOR_CONFIG"; break;
    default: break;
    }
    if (nm) snprintf(b, n, "0x%08lX %s", u, nm);
    else if ((u & 0xFFFF0000ul) == 0xC0350000ul && hv_status_name((unsigned)(u & 0xFFFF)))
        snprintf(b, n, "0x%08lX HV_STATUS_%s", u, hv_status_name((unsigned)(u & 0xFFFF)));
    else if ((u & 0xFFFF0000ul) == 0x80070000ul) snprintf(b, n, "0x%08lX Win32 error %lu", u, u & 0xFFFF);
    else snprintf(b, n, "0x%08lX", u);
    return b;
}
#define HRT(hr) hr_text((long)(hr), (char[96]){ 0 }, 96)

/* ------------------------------------------------------------ WHP types */
/* Written out from winhvplatformdefs.h (see the top); WC_HEADER_CHECK
 * compares each with the real one. */
typedef void *WcPart;
typedef void *WcHandle;   /* WHV_NOTIFICATION_PORT_HANDLE, WHV_TRIGGER_HANDLE */

/* WHV_CAPABILITY_CODE */
#define WC_CAP_HYPERVISOR_PRESENT   0x00000000u
#define WC_CAP_FEATURES             0x00000001u
#define WC_CAP_EXTENDED_VM_EXITS    0x00000002u
#define WC_CAP_EXCEPTION_EXIT_BITMAP 0x00000003u
#define WC_CAP_X64_MSR_EXIT_BITMAP  0x00000004u
#define WC_CAP_GPA_POPULATE_FLAGS   0x00000005u
#define WC_CAP_SCHEDULER_FEATURES   0x00000006u
#define WC_CAP_PROCESSOR_VENDOR     0x00001000u
#define WC_CAP_PROCESSOR_FEATURES   0x00001001u
#define WC_CAP_CLFLUSH_SIZE         0x00001002u
#define WC_CAP_XSAVE_FEATURES       0x00001003u
#define WC_CAP_PROCESSOR_CLOCK      0x00001004u
#define WC_CAP_INTERRUPT_CLOCK      0x00001005u
#define WC_CAP_PROCESSOR_BANKS      0x00001006u
#define WC_CAP_FREQUENCY_CAP        0x00001007u
#define WC_CAP_SYNTH_BANKS          0x00001008u
#define WC_CAP_PERFMON_FEATURES     0x00001009u
#define WC_CAP_PHYS_ADDR_WIDTH      0x0000100Au
#define WC_CAP_VMX_FIRST            0x00002000u   /* VmxBasic ... VmxTrueEntryCtls */
#define WC_CAP_VMX_LAST             0x00002010u

/* WHV_PARTITION_PROPERTY_CODE */
#define WC_PROP_EXTENDED_VM_EXITS   0x00000001u
#define WC_PROP_ALLOW_DEVICE_ASSIGNMENT 0x0000000Cu
#define WC_PROP_LOCAL_APIC_MODE     0x00001005u
#define WC_PROP_SYNTH_BANKS         0x0000100Cu
#define WC_PROP_PROCESSOR_COUNT     0x00001FFFu

/* WHV_X64_LOCAL_APIC_EMULATION_MODE */
#define WC_APIC_NONE  0u
#define WC_APIC_XAPIC 1u
#define WC_APIC_X2APIC 2u

/* WHV_MAP_GPA_RANGE_FLAGS */
#define WC_MAP_READ  1u
#define WC_MAP_WRITE 2u
#define WC_MAP_EXEC  4u

/* WHV_REGISTER_NAME (the SynIC and hypercall registers) */
#define WC_REG_SINT0      0x00004000u
#define WC_REG_SCONTROL   0x00004010u
#define WC_REG_SVERSION   0x00004011u
#define WC_REG_SIEFP      0x00004012u
#define WC_REG_SIMP       0x00004013u
#define WC_REG_HYPERCALL  0x00005001u
#define WC_REG_GUEST_OS_ID 0x00005002u

/* WHV_TRIGGER_TYPE, WHV_NOTIFICATION_PORT_TYPE, ..._PROPERTY_CODE */
#define WC_TRIGGER_INTERRUPT   0u
#define WC_TRIGGER_SYNIC_EVENT 1u
#define WC_PORT_EVENT    2u
#define WC_PORT_DOORBELL 4u
#define WC_PORT_PROP_PREFERRED_TARGET_VP 1u

typedef struct { uint32_t BanksCount, Reserved0; uint64_t Bank[2]; } WcBanks;  /* WHV_PROCESSOR_FEATURES_BANKS */
typedef struct { uint32_t BanksCount, Reserved0; uint64_t Bank0; } WcSynthBanks;  /* WHV_SYNTHETIC_..._BANKS */
typedef struct {                       /* WHV_DOORBELL_MATCH_DATA */
    uint64_t GuestAddress, Value;
    uint32_t Length;
    uint32_t Flags;                    /* bit 0 MatchOnValue, bit 1 MatchOnLength */
} WcDoorbell;
typedef struct { uint32_t VpIndex; uint8_t TargetSint, TargetVtl; uint16_t FlagNumber; } WcSynicEvent;  /* WHV_SYNIC_EVENT_PARAMETERS */
typedef struct {                       /* WHV_INTERRUPT_CONTROL (x64) */
    uint64_t Ctl;                      /* Type:8 DestinationMode:4 TriggerMode:4 TargetVtl:8 */
    uint32_t Destination, Vector;
} WcIntCtl;
typedef struct {                       /* WHV_TRIGGER_PARAMETERS */
    uint32_t TriggerType, Reserved;
    union {
        WcIntCtl Interrupt;
        WcSynicEvent SynicEvent;
        struct { uint64_t LogicalDeviceId, MsiAddress; uint32_t MsiData, Reserved; } DeviceInterrupt;
    } u;
} WcTrigger;
typedef struct {                       /* WHV_NOTIFICATION_PORT_PARAMETERS */
    uint32_t NotificationPortType;
    uint16_t Reserved;
    uint8_t Reserved1, ConnectionVtl;
    union { WcDoorbell Doorbell; struct { uint32_t ConnectionId; } Event; } u;
} WcPort;
typedef union __attribute__((aligned(16))) {  /* WHV_REGISTER_VALUE */
    uint64_t Reg64;
    struct { uint64_t Low64, High64; } Reg128;
} WcReg;
typedef struct {                       /* WHV_SRIOV_RESOURCE_DESCRIPTOR */
    WCHAR PnpInstanceId[200];
    LUID VirtualFunctionId;
    uint16_t VirtualFunctionIndex, Reserved;
} WcSriov;

_Static_assert(sizeof(WcBanks) == 24, "banks");
_Static_assert(sizeof(WcSynthBanks) == 16, "synthetic banks");
_Static_assert(sizeof(WcDoorbell) == 24, "doorbell");
_Static_assert(sizeof(WcSynicEvent) == 8, "synic event");
_Static_assert(sizeof(WcIntCtl) == 16, "interrupt control");
_Static_assert(sizeof(WcTrigger) == 32, "trigger");
_Static_assert(sizeof(WcPort) == 32, "notification port");
_Static_assert(sizeof(WcReg) == 16, "register value");
_Static_assert(sizeof(WcSriov) == 412, "SR-IOV descriptor");

/* The bits of each capability (x64), from winhvplatformdefs.h: X(bit,
 * name, 1 = the GPU-P study needs it). */
/* WHV_CAPABILITY_FEATURES */
#define WC_FEATURES(X) X(0, PartialUnmap, 0) X(1, LocalApicEmulation, 1) X(2, Xsave, 0) \
    X(3, DirtyPageTracking, 1) X(4, SpeculationControl, 0) X(5, ApicRemoteRead, 1) X(6, IdleSuspend, 0) \
    X(7, VirtualPciDeviceSupport, 1) X(8, IommuSupport, 1) X(9, VpHotAddRemove, 0) \
    X(10, DeviceAccessTracking, 1)

/* WHV_EXTENDED_VM_EXITS */
#define WC_EXTEXITS(X) X(0, X64CpuidExit, 1) X(1, X64MsrExit, 1) X(2, ExceptionExit, 0) \
    X(3, X64RdtscExit, 0) X(4, X64ApicSmiExitTrap, 0) X(5, HypercallExit, 1) \
    X(6, X64ApicInitSipiExitTrap, 0) X(7, X64ApicWriteLint0ExitTrap, 0) X(8, X64ApicWriteLint1ExitTrap, 0) \
    X(9, X64ApicWriteSvrExitTrap, 0) X(10, UnknownSynicConnection, 1) X(11, RetargetUnknownVpciDevice, 1) \
    X(12, X64ApicWriteLdrExitTrap, 0) X(13, X64ApicWriteDfrExitTrap, 0) X(14, GpaAccessFaultExit, 1)

/* WHV_SYNTHETIC_PROCESSOR_FEATURES */
#define WC_SYNTH(X) X(0, HypervisorPresent, 1) X(1, Hv1, 1) X(2, AccessVpRunTimeReg, 0) \
    X(3, AccessPartitionReferenceCounter, 1) X(4, AccessSynicRegs, 1) X(5, AccessSyntheticTimerRegs, 1) \
    X(6, AccessIntrCtrlRegs, 1) X(7, AccessHypercallRegs, 1) X(8, AccessVpIndex, 1) \
    X(9, AccessPartitionReferenceTsc, 1) X(10, AccessGuestIdleReg, 0) X(11, AccessFrequencyRegs, 0) \
    X(15, EnableExtendedGvaRangesForFlushVirtualAddressList, 0) X(18, FastHypercallOutput, 1) \
    X(22, DirectSyntheticTimers, 1) X(24, ExtendedProcessorMasks, 0) X(25, TbFlushHypercalls, 0) \
    X(26, SyntheticClusterIpi, 0) X(27, NotifyLongSpinWait, 0) X(28, QueryNumaDistance, 0) \
    X(29, SignalEvents, 1) X(30, RetargetDeviceInterrupt, 1) X(31, RestoreTime, 0) X(32, EnlightenedVmcs, 0) \
    X(33, NestedDebugCtl, 0) X(34, SyntheticTimeUnhaltedTimer, 0) X(35, IdleSpecCtrl, 0) X(37, WakeVps, 0) \
    X(38, AccessVpRegs, 0)

/* WHV_SCHEDULER_FEATURES */
#define WC_SCHED(X) X(0, CpuReserve, 0) X(1, CpuCap, 0) X(2, CpuWeight, 0) X(3, CpuGroupId, 0) \
    X(4, DisableSmt, 0)

/* WHV_PROCESSOR_PERFMON_FEATURES */
#define WC_PERFMON(X) X(0, PmuSupport, 0) X(1, LbrSupport, 0)

/* WHV_X64_MSR_EXIT_BITMAP */
#define WC_MSREXIT(X) X(0, UnhandledMsrs, 1) X(1, TscMsrWrite, 0) X(2, TscMsrRead, 0) \
    X(3, ApicBaseMsrWrite, 0) X(4, MiscEnableMsrRead, 0) X(5, McUpdatePatchLevelMsrRead, 0)

/* WHV_PROCESSOR_XSAVE_FEATURES */
#define WC_XSAVE(X) X(0, XsaveSupport, 0) X(1, XsaveoptSupport, 0) X(2, AvxSupport, 0) X(3, Avx2Support, 0) \
    X(4, FmaSupport, 0) X(5, MpxSupport, 0) X(6, Avx512Support, 0) X(7, Avx512DQSupport, 0) \
    X(8, Avx512CDSupport, 0) X(9, Avx512BWSupport, 0) X(10, Avx512VLSupport, 0) X(11, XsaveCompSupport, 0) \
    X(12, XsaveSupervisorSupport, 0) X(13, Xcr1Support, 0) X(14, Avx512BitalgSupport, 0) \
    X(15, Avx512IfmaSupport, 0) X(16, Avx512VBmiSupport, 0) X(17, Avx512VBmi2Support, 0) \
    X(18, Avx512VnniSupport, 0) X(19, GfniSupport, 0) X(20, VaesSupport, 0) X(21, Avx512VPopcntdqSupport, 0) \
    X(22, VpclmulqdqSupport, 0) X(23, Avx512Bf16Support, 0) X(24, Avx512Vp2IntersectSupport, 0) \
    X(25, Avx512Fp16Support, 0) X(26, XfdSupport, 0) X(27, AmxTileSupport, 0) X(28, AmxBf16Support, 0) \
    X(29, AmxInt8Support, 0) X(30, AvxVnniSupport, 0) X(31, AvxIfmaSupport, 0) X(32, AvxNeConvertSupport, 0) \
    X(33, AvxVnniInt8Support, 0) X(34, AvxVnniInt16Support, 0) X(35, Avx10_1_256Support, 0) \
    X(36, Avx10_1_512Support, 0) X(37, AmxFp16Support, 0)

/* WHV_X64_PROCESSOR_FEATURES (bank 0) */
#define WC_PROC0(X) X(0, Sse3Support, 0) X(1, LahfSahfSupport, 0) X(2, Ssse3Support, 0) \
    X(3, Sse4_1Support, 0) X(4, Sse4_2Support, 0) X(5, Sse4aSupport, 0) X(6, XopSupport, 0) \
    X(7, PopCntSupport, 0) X(8, Cmpxchg16bSupport, 0) X(9, Altmovcr8Support, 0) X(10, LzcntSupport, 0) \
    X(11, MisAlignSseSupport, 0) X(12, MmxExtSupport, 0) X(13, Amd3DNowSupport, 0) \
    X(14, ExtendedAmd3DNowSupport, 0) X(15, Page1GbSupport, 0) X(16, AesSupport, 0) \
    X(17, PclmulqdqSupport, 0) X(18, PcidSupport, 0) X(19, Fma4Support, 0) X(20, F16CSupport, 0) \
    X(21, RdRandSupport, 0) X(22, RdWrFsGsSupport, 0) X(23, SmepSupport, 0) \
    X(24, EnhancedFastStringSupport, 0) X(25, Bmi1Support, 0) X(26, Bmi2Support, 0) X(29, MovbeSupport, 0) \
    X(30, Npiep1Support, 0) X(31, DepX87FPUSaveSupport, 0) X(32, RdSeedSupport, 0) X(33, AdxSupport, 0) \
    X(34, IntelPrefetchSupport, 0) X(35, SmapSupport, 0) X(36, HleSupport, 0) X(37, RtmSupport, 0) \
    X(38, RdtscpSupport, 0) X(39, ClflushoptSupport, 0) X(40, ClwbSupport, 0) X(41, ShaSupport, 0) \
    X(42, X87PointersSavedSupport, 0) X(43, InvpcidSupport, 0) X(44, IbrsSupport, 0) X(45, StibpSupport, 0) \
    X(46, IbpbSupport, 0) X(47, UnrestrictedGuestSupport, 0) X(48, SsbdSupport, 0) \
    X(49, FastShortRepMovSupport, 0) X(51, RdclNo, 0) X(52, IbrsAllSupport, 0) X(54, SsbNo, 0) \
    X(55, RsbANo, 0) X(57, RdPidSupport, 0) X(58, UmipSupport, 0) X(59, MdsNoSupport, 0) \
    X(60, MdClearSupport, 0) X(61, TaaNoSupport, 0) X(62, TsxCtrlSupport, 0)

/* WHV_X64_PROCESSOR_FEATURES1 (bank 1) */
#define WC_PROC1(X) X(0, ACountMCountSupport, 0) X(1, TscInvariantSupport, 0) X(2, ClZeroSupport, 0) \
    X(3, RdpruSupport, 0) X(4, La57Support, 0) X(5, MbecSupport, 0) X(6, NestedVirtSupport, 0) \
    X(7, PsfdSupport, 0) X(8, CetSsSupport, 0) X(9, CetIbtSupport, 0) X(10, VmxExceptionInjectSupport, 0) \
    X(12, UmwaitTpauseSupport, 0) X(13, MovdiriSupport, 0) X(14, Movdir64bSupport, 0) \
    X(15, CldemoteSupport, 0) X(16, SerializeSupport, 0) X(17, TscDeadlineTmrSupport, 0) \
    X(18, TscAdjustSupport, 0) X(19, FZLRepMovsb, 0) X(20, FSRepStosb, 0) X(21, FSRepCmpsb, 0) \
    X(22, TsxLdTrkSupport, 0) X(23, VmxInsOutsExitInfoSupport, 0) X(25, SbdrSsdpNoSupport, 0) \
    X(26, FbsdpNoSupport, 0) X(27, PsdpNoSupport, 0) X(28, FbClearSupport, 0) X(29, BtcNoSupport, 0) \
    X(30, IbpbRsbFlushSupport, 0) X(31, StibpAlwaysOnSupport, 0) X(32, PerfGlobalCtrlSupport, 0) \
    X(33, NptExecuteOnlySupport, 0) X(34, NptADFlagsSupport, 0) X(35, Npt1GbPageSupport, 0) \
    X(40, CmpccxaddSupport, 0) X(45, PrefetchISupport, 0) X(46, Sha512Support, 0) X(50, SM3Support, 0) \
    X(51, SM4Support, 0) X(54, SbpbSupported, 0) X(55, IbpbBrTypeSupported, 0) X(56, SrsoNoSupported, 0) \
    X(57, SrsoUserKernelNoSupported, 0)

/* WHV_ADVISE_GPA_RANGE_POPULATE_FLAGS (32 bits) */
#define WC_POPULATE(X) X(0, Prefetch, 0) X(1, AvoidHardFaults, 0)

struct bitname { uint8_t bit, rel; const char *name; };
#define WC_BN(b, n, r) { b, r, #n },
static const struct bitname T_FEATURES[] = { WC_FEATURES(WC_BN) };
static const struct bitname T_EXTEXITS[] = { WC_EXTEXITS(WC_BN) };
static const struct bitname T_SYNTH[] = { WC_SYNTH(WC_BN) };
static const struct bitname T_SCHED[] = { WC_SCHED(WC_BN) };
static const struct bitname T_PERFMON[] = { WC_PERFMON(WC_BN) };
static const struct bitname T_MSREXIT[] = { WC_MSREXIT(WC_BN) };
static const struct bitname T_XSAVE[] = { WC_XSAVE(WC_BN) };
static const struct bitname T_PROC0[] = { WC_PROC0(WC_BN) };
static const struct bitname T_PROC1[] = { WC_PROC1(WC_BN) };
static const struct bitname T_POPULATE[] = { WC_POPULATE(WC_BN) };
#define NB(t) (sizeof t / sizeof t[0])

/* Single bits used below. */
#define WC_BIT(n) (1ull << (n))
#define EX_CPUID      WC_BIT(0)
#define EX_MSR        WC_BIT(1)
#define EX_HYPERCALL  WC_BIT(5)
#define EX_UNKNOWN_SYNIC WC_BIT(10)
#define FT_LOCAL_APIC WC_BIT(1)
#define FT_VPCI       WC_BIT(7)
#define SY_PRESENT    WC_BIT(0)
#define SY_HV1        WC_BIT(1)
#define SY_REFCOUNT   WC_BIT(3)
#define SY_SYNIC      WC_BIT(4)
#define SY_STIMER     WC_BIT(5)
#define SY_INTRCTRL   WC_BIT(6)
#define SY_HYPERCALL  WC_BIT(7)
#define SY_VPINDEX    WC_BIT(8)
#define SY_FASTOUT    WC_BIT(18)
#define SY_SIGNAL_EVENTS WC_BIT(29)
/* What a VMBus host needs from the guest's view of the hypervisor. */
#define SY_WANT (SY_PRESENT | SY_HV1 | SY_REFCOUNT | SY_SYNIC | SY_STIMER | SY_INTRCTRL | SY_HYPERCALL | \
                 SY_VPINDEX | SY_FASTOUT | SY_SIGNAL_EVENTS)
#define EX_WANT (EX_HYPERCALL | EX_UNKNOWN_SYNIC | EX_MSR | EX_CPUID)

/* ------------------------------------------------------------ exports */
/* X(name without "WHv", dll 0 = WinHvPlatform 1 = WinHvEmulation, tag):
 * tag U2 = named by the study's U2, vmbus / vpci / map = what a VMBus,
 * vPCI or GPU memory path would use, "" = the rest. */
#define WC_EXPORTS(X) \
    X(GetCapability, 0, "base") X(CreatePartition, 0, "base") X(SetupPartition, 0, "base") \
    X(ResetPartition, 0, "") X(DeletePartition, 0, "base") X(GetPartitionProperty, 0, "base") \
    X(SetPartitionProperty, 0, "base") X(SuspendPartitionTime, 0, "") X(ResumePartitionTime, 0, "") \
    X(MapGpaRange, 0, "base") X(MapGpaRange2, 0, "U2") X(UnmapGpaRange, 0, "base") X(TranslateGva, 0, "") \
    X(CreateVirtualProcessor, 0, "base") X(CreateVirtualProcessor2, 0, "") X(DeleteVirtualProcessor, 0, "base") \
    X(RunVirtualProcessor, 0, "base") X(CancelRunVirtualProcessor, 0, "base") \
    X(GetVirtualProcessorRegisters, 0, "base") X(SetVirtualProcessorRegisters, 0, "base") \
    X(GetVirtualProcessorInterruptControllerState, 0, "") X(SetVirtualProcessorInterruptControllerState, 0, "") \
    X(RequestInterrupt, 0, "") X(GetVirtualProcessorXsaveState, 0, "") X(SetVirtualProcessorXsaveState, 0, "") \
    X(QueryGpaRangeDirtyBitmap, 0, "") X(GetPartitionCounters, 0, "") X(GetVirtualProcessorCounters, 0, "") \
    X(GetVirtualProcessorInterruptControllerState2, 0, "") X(SetVirtualProcessorInterruptControllerState2, 0, "") \
    X(RegisterPartitionDoorbellEvent, 0, "vmbus") X(UnregisterPartitionDoorbellEvent, 0, "vmbus") \
    X(AdviseGpaRange, 0, "") X(ReadGpaRange, 0, "") X(WriteGpaRange, 0, "") \
    X(SignalVirtualProcessorSynicEvent, 0, "vmbus") X(GetVirtualProcessorState, 0, "vmbus") \
    X(SetVirtualProcessorState, 0, "vmbus") X(AllocateVpciResource, 0, "vpci") X(CreateVpciDevice, 0, "vpci") \
    X(DeleteVpciDevice, 0, "vpci") X(GetVpciDeviceProperty, 0, "vpci") X(GetVpciDeviceNotification, 0, "vpci") \
    X(MapVpciDeviceMmioRanges, 0, "vpci") X(UnmapVpciDeviceMmioRanges, 0, "vpci") \
    X(SetVpciDevicePowerState, 0, "vpci") X(ReadVpciDeviceRegister, 0, "vpci") \
    X(WriteVpciDeviceRegister, 0, "vpci") X(MapVpciDeviceInterrupt, 0, "vpci") \
    X(UnmapVpciDeviceInterrupt, 0, "vpci") X(RetargetVpciDeviceInterrupt, 0, "vpci") \
    X(RequestVpciDeviceInterrupt, 0, "vpci") X(GetVpciDeviceInterruptTarget, 0, "vpci") \
    X(CreateTrigger, 0, "U2") X(UpdateTriggerParameters, 0, "vmbus") X(DeleteTrigger, 0, "vmbus") \
    X(CreateNotificationPort, 0, "U2") X(SetNotificationPortProperty, 0, "vmbus") \
    X(DeleteNotificationPort, 0, "vmbus") X(PostVirtualProcessorSynicMessage, 0, "U2") \
    X(GetVirtualProcessorCpuidOutput, 0, "") X(GetInterruptTargetVpSet, 0, "") \
    X(StartPartitionMigration, 0, "") X(CancelPartitionMigration, 0, "") \
    X(CompletePartitionMigration, 0, "") X(AcceptPartitionMigration, 0, "") \
    X(EmulatorCreateEmulator, 1, "") X(EmulatorDestroyEmulator, 1, "") \
    X(EmulatorTryIoEmulation, 1, "") X(EmulatorTryMmioEmulation, 1, "")

#define WC_ENUM(n, d, t) E_##n,
enum { WC_EXPORTS(WC_ENUM) E_N };
#define WC_EXROW(n, d, t) { "WHv" #n, d, t },
static const struct { const char *name; int dll; const char *tag; } EXI[] = { WC_EXPORTS(WC_EXROW) };
static FARPROC EXP[E_N];
static HMODULE g_lib[2];

/* The typed function behind an export (NULL when missing). */
#define FN(id, ret, ...) ((ret (WINAPI *)(__VA_ARGS__))(void *)EXP[id])
#define HAVE(id) (EXP[id] != NULL)
#define W_GetCapability FN(E_GetCapability, HRESULT, uint32_t, void *, uint32_t, uint32_t *)
#define W_CreatePartition FN(E_CreatePartition, HRESULT, WcPart *)
#define W_SetupPartition FN(E_SetupPartition, HRESULT, WcPart)
#define W_DeletePartition FN(E_DeletePartition, HRESULT, WcPart)
#define W_GetPartitionProperty FN(E_GetPartitionProperty, HRESULT, WcPart, uint32_t, void *, uint32_t, uint32_t *)
#define W_SetPartitionProperty FN(E_SetPartitionProperty, HRESULT, WcPart, uint32_t, const void *, uint32_t)
#define W_MapGpaRange FN(E_MapGpaRange, HRESULT, WcPart, void *, uint64_t, uint64_t, uint32_t)
#define W_MapGpaRange2 FN(E_MapGpaRange2, HRESULT, WcPart, HANDLE, void *, uint64_t, uint64_t, uint32_t)
#define W_UnmapGpaRange FN(E_UnmapGpaRange, HRESULT, WcPart, uint64_t, uint64_t)
#define W_CreateVirtualProcessor FN(E_CreateVirtualProcessor, HRESULT, WcPart, uint32_t, uint32_t)
#define W_DeleteVirtualProcessor FN(E_DeleteVirtualProcessor, HRESULT, WcPart, uint32_t)
#define W_GetVpRegisters FN(E_GetVirtualProcessorRegisters, HRESULT, WcPart, uint32_t, const uint32_t *, uint32_t, WcReg *)
#define W_SetVpRegisters FN(E_SetVirtualProcessorRegisters, HRESULT, WcPart, uint32_t, const uint32_t *, uint32_t, const WcReg *)
#define W_RegisterDoorbell FN(E_RegisterPartitionDoorbellEvent, HRESULT, WcPart, const WcDoorbell *, HANDLE)
#define W_UnregisterDoorbell FN(E_UnregisterPartitionDoorbellEvent, HRESULT, WcPart, const WcDoorbell *)
#define W_SignalSynicEvent FN(E_SignalVirtualProcessorSynicEvent, HRESULT, WcPart, WcSynicEvent, BOOL *)
#define W_PostSynicMessage FN(E_PostVirtualProcessorSynicMessage, HRESULT, WcPart, uint32_t, uint32_t, const void *, uint32_t)
#define W_CreateNotificationPort FN(E_CreateNotificationPort, HRESULT, WcPart, const WcPort *, HANDLE, WcHandle *)
#define W_SetNotificationPortProperty FN(E_SetNotificationPortProperty, HRESULT, WcPart, WcHandle, uint32_t, uint64_t)
#define W_DeleteNotificationPort FN(E_DeleteNotificationPort, HRESULT, WcPart, WcHandle)
#define W_CreateTrigger FN(E_CreateTrigger, HRESULT, WcPart, const WcTrigger *, WcHandle *, HANDLE *)
#define W_UpdateTriggerParameters FN(E_UpdateTriggerParameters, HRESULT, WcPart, const WcTrigger *, WcHandle)
#define W_DeleteTrigger FN(E_DeleteTrigger, HRESULT, WcPart, WcHandle)
#define W_AllocateVpciResource FN(E_AllocateVpciResource, HRESULT, const GUID *, uint32_t, const void *, uint32_t, HANDLE *)
#define W_CreateVpciDevice FN(E_CreateVpciDevice, HRESULT, WcPart, uint64_t, HANDLE, uint32_t, HANDLE)
#define W_DeleteVpciDevice FN(E_DeleteVpciDevice, HRESULT, WcPart, uint64_t)

static void load_exports(void)
{
    static const char *const dlls[2] = { "WinHvPlatform.dll", "WinHvEmulation.dll" };
    out("\n== Exports ==\n");
    for (int d = 0; d < 2; d++) {
        g_lib[d] = LoadLibraryExA(dlls[d], NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (g_lib[d]) out("%s: loaded from System32\n", dlls[d]);
        else out("%s: NOT FOUND (error %lu)%s\n", dlls[d], GetLastError(),
                 d ? "" : ": turn on the Windows feature \"Windows Hypervisor Platform\"");
    }
    int have = 0;
    for (int i = 0; i < E_N; i++) {
        if (g_lib[EXI[i].dll]) EXP[i] = GetProcAddress(g_lib[EXI[i].dll], EXI[i].name);
        have += EXP[i] != NULL;
        out("  %-7s %-46s %s\n", EXP[i] ? "yes" : "MISSING", EXI[i].name, EXI[i].tag);
    }
    out("%d of %d exports present\n", have, E_N);
}

/* ------------------------------------------------------------ system */
static void print_system(void)
{
    unsigned a = 0, b = 0, c = 0, d = 0;
    uint32_t w[13] = { 0 };
    out("== System ==\n");
    if (__get_cpuid(0x80000000u, &a, &b, &c, &d) && a >= 0x80000004u)
        for (unsigned i = 0; i < 3; i++)
            __get_cpuid(0x80000002u + i, &w[i * 4], &w[i * 4 + 1], &w[i * 4 + 2], &w[i * 4 + 3]);
    char brand[49], clean[49];
    memcpy(brand, w, 48);
    brand[48] = 0;
    ascii_copy(clean, sizeof clean, brand);
    for (size_t k = strlen(clean); k && clean[k - 1] == ' '; k--) clean[k - 1] = 0;
    uint32_t v[4] = { 0 };
    __cpuid(0, a, v[0], v[2], v[1]);   /* vendor: EBX EDX ECX */
    char vend[13], vclean[13];
    memcpy(vend, v, 12);
    vend[12] = 0;
    ascii_copy(vclean, sizeof vclean, vend);
    __cpuid(1, a, b, c, d);
    out("CPU: %s (%s, family/model/stepping 0x%X)\n", clean, vclean, a);
    out("CPUID.1:ECX bit 31 (running under a hypervisor): %u\n", (c >> 31) & 1);
    if ((c >> 31) & 1) {
        unsigned max;
        __cpuid(0x40000000u, max, v[0], v[1], v[2]);
        memcpy(vend, v, 12);
        ascii_copy(vclean, sizeof vclean, vend);
        out("CPUID 40000000h: max leaf 0x%X, vendor \"%s\"%s\n", max, vclean,
            !strcmp(vclean, "Microsoft Hv") ? " (Hyper-V)" : "");
        for (unsigned l = 0x40000001u; l <= 0x40000006u && l <= max; l++) {
            __cpuid(l, a, b, c, d);
            out("CPUID %08Xh: EAX %08X EBX %08X ECX %08X EDX %08X%s\n", l, a, b, c, d,
                l == 0x40000001u ? (a == 0x31237648u ? "  (\"Hv#1\")" : "") :
                l == 0x40000002u ? "  (hypervisor build in EBX)" :
                l == 0x40000003u ? "  (features and privileges of this, the root, partition)" : "");
        }
    }

    typedef LONG (WINAPI *RtlGetVersion_t)(OSVERSIONINFOW *);
    OSVERSIONINFOW vi;
    memset(&vi, 0, sizeof vi);
    vi.dwOSVersionInfoSize = sizeof vi;
    HMODULE nt = GetModuleHandleA("ntdll.dll");
    RtlGetVersion_t gv = nt ? (RtlGetVersion_t)(void *)GetProcAddress(nt, "RtlGetVersion") : NULL;
    if (gv && gv(&vi) == 0) out("Windows: %lu.%lu build %lu\n", vi.dwMajorVersion, vi.dwMinorVersion, vi.dwBuildNumber);
    else out("Windows: RtlGetVersion not available\n");
    static const char key[] = "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    char s[128], sc[128];
    DWORD n = sizeof s, ubr = 0, un = sizeof ubr;
    if (RegGetValueA(HKEY_LOCAL_MACHINE, key, "ProductName", RRF_RT_REG_SZ, NULL, s, &n) == ERROR_SUCCESS) {
        ascii_copy(sc, sizeof sc, s);
        out("Product: %s\n", sc);   /* Windows 11 still says "Windows 10" here; the build tells */
    }
    n = sizeof s;
    if (RegGetValueA(HKEY_LOCAL_MACHINE, key, "DisplayVersion", RRF_RT_REG_SZ, NULL, s, &n) == ERROR_SUCCESS) {
        ascii_copy(sc, sizeof sc, s);
        out("Version: %s\n", sc);
    }
    if (RegGetValueA(HKEY_LOCAL_MACHINE, key, "UBR", RRF_RT_REG_DWORD, NULL, &ubr, &un) == ERROR_SUCCESS)
        out("Update build revision (UBR): %lu\n", ubr);

    HANDLE tok;
    TOKEN_ELEVATION el = { 0 };
    DWORD rl = 0;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        if (GetTokenInformation(tok, TokenElevation, &el, sizeof el, &rl))
            out("Elevated (administrator): %s%s\n", el.TokenIsElevated ? "yes" : "no",
                el.TokenIsElevated ? " - not needed; a normal PowerShell is the intended run" : "");
        CloseHandle(tok);
    }
}

/* ------------------------------------------------------------ capabilities */
enum { K_BOOL, K_BITS, K_BITS32, K_PROC_BANKS, K_SYNTH_BANKS, K_HZ, K_VENDOR, K_CLFLUSH, K_U32, K_FREQCAP,
       K_VECTORS, K_RAW };
struct capdef { uint32_t code; const char *name; int kind; const struct bitname *t; size_t nt; };
static const struct capdef CAPS[] = {
    { WC_CAP_HYPERVISOR_PRESENT, "HypervisorPresent", K_BOOL, NULL, 0 },
    { WC_CAP_FEATURES, "Features", K_BITS, T_FEATURES, NB(T_FEATURES) },
    { WC_CAP_EXTENDED_VM_EXITS, "ExtendedVmExits", K_BITS, T_EXTEXITS, NB(T_EXTEXITS) },
    { WC_CAP_EXCEPTION_EXIT_BITMAP, "ExceptionExitBitmap", K_VECTORS, NULL, 0 },
    { WC_CAP_X64_MSR_EXIT_BITMAP, "X64MsrExitBitmap", K_BITS, T_MSREXIT, NB(T_MSREXIT) },
    { WC_CAP_GPA_POPULATE_FLAGS, "GpaRangePopulateFlags", K_BITS32, T_POPULATE, NB(T_POPULATE) },
    { WC_CAP_SCHEDULER_FEATURES, "SchedulerFeatures", K_BITS, T_SCHED, NB(T_SCHED) },
    { WC_CAP_PROCESSOR_VENDOR, "ProcessorVendor", K_VENDOR, NULL, 0 },
    { WC_CAP_PROCESSOR_FEATURES, "ProcessorFeatures (bank 0)", K_BITS, T_PROC0, NB(T_PROC0) },
    { WC_CAP_CLFLUSH_SIZE, "ProcessorClFlushSize", K_CLFLUSH, NULL, 0 },
    { WC_CAP_XSAVE_FEATURES, "ProcessorXsaveFeatures", K_BITS, T_XSAVE, NB(T_XSAVE) },
    { WC_CAP_PROCESSOR_CLOCK, "ProcessorClockFrequency", K_HZ, NULL, 0 },
    { WC_CAP_INTERRUPT_CLOCK, "InterruptClockFrequency", K_HZ, NULL, 0 },
    { WC_CAP_PROCESSOR_BANKS, "ProcessorFeaturesBanks", K_PROC_BANKS, NULL, 0 },
    { WC_CAP_FREQUENCY_CAP, "ProcessorFrequencyCap", K_FREQCAP, NULL, 0 },
    { WC_CAP_SYNTH_BANKS, "SyntheticProcessorFeaturesBanks", K_SYNTH_BANKS, T_SYNTH, NB(T_SYNTH) },
    { WC_CAP_PERFMON_FEATURES, "ProcessorPerfmonFeatures", K_BITS, T_PERFMON, NB(T_PERFMON) },
    { WC_CAP_PHYS_ADDR_WIDTH, "PhysicalAddressWidth", K_U32, NULL, 0 },
};
static const char *const VMX_NAMES[] = {
    "VmxBasic", "VmxPinbasedCtls", "VmxProcbasedCtls", "VmxExitCtls", "VmxEntryCtls", "VmxMisc", "VmxCr0Fixed0",
    "VmxCr0Fixed1", "VmxCr4Fixed0", "VmxCr4Fixed1", "VmxVmcsEnum", "VmxProcbasedCtls2", "VmxEptVpidCap",
    "VmxTruePinbasedCtls", "VmxTrueProcbasedCtls", "VmxTrueExitCtls", "VmxTrueEntryCtls",
};
_Static_assert(sizeof VMX_NAMES / sizeof VMX_NAMES[0] == WC_CAP_VMX_LAST - WC_CAP_VMX_FIRST + 1, "VMX codes");

/* What the U2 summary needs from the capabilities (-1 = not reported). */
static struct { int ok; uint64_t v; } C_FEAT, C_EXITS, C_SYNTH, C_PRESENT;

static void print_bits(const char *indent, const char *label, uint64_t v, const struct bitname *t, size_t nt)
{
    char line[160];
    size_t len = 0;
    uint64_t known = 0;
    line[0] = 0;
    out("%s%s:", indent, label);
    for (size_t i = 0; i < nt; i++) {
        known |= WC_BIT(t[i].bit);
        if (!(v & WC_BIT(t[i].bit))) continue;
        size_t w = strlen(t[i].name) + 2 + t[i].rel;
        if (len + w > 96) { out("%s\n%s    ", line, indent); len = 0; line[0] = 0; }
        len += (size_t)snprintf(line + len, sizeof line - len, " %s%s", t[i].rel ? "*" : "", t[i].name);
    }
    out("%s%s\n", line, (v & known) ? "" : " (none)");
    if (v & ~known) out("%sunnamed bits set: 0x%llX\n", indent, (unsigned long long)(v & ~known));
    len = 0;
    line[0] = 0;
    int miss = 0;
    for (size_t i = 0; i < nt; i++)
        if (t[i].rel && !(v & WC_BIT(t[i].bit))) {
            if (!miss++) out("%sstudy bits NOT set:", indent);
            size_t w = strlen(t[i].name) + 2;
            if (len + w > 96) { out("%s\n%s    ", line, indent); len = 0; line[0] = 0; }
            len += (size_t)snprintf(line + len, sizeof line - len, " *%s", t[i].name);
        }
    if (miss) out("%s\n", line);
}

static void query_caps(void)
{
    out("\n== Capabilities (WHvGetCapability) ==\n"
        "'*' = a bit the GPU-P study needs; raw = the bytes written, as little-endian 64-bit words\n");
    if (!HAVE(E_GetCapability)) { out("WHvGetCapability is MISSING: nothing to ask\n"); return; }
    C_FEAT.ok = C_EXITS.ok = C_SYNTH.ok = C_PRESENT.ok = -1;
    size_t ncaps = sizeof CAPS / sizeof CAPS[0];
    for (size_t i = 0; i < ncaps + (WC_CAP_VMX_LAST - WC_CAP_VMX_FIRST + 1); i++) {
        int vmx = i >= ncaps;
        uint32_t code = vmx ? WC_CAP_VMX_FIRST + (uint32_t)(i - ncaps) : CAPS[i].code;
        const char *name = vmx ? VMX_NAMES[i - ncaps] : CAPS[i].name;
        int kind = vmx ? K_RAW : CAPS[i].kind;
        uint64_t buf[8];
        uint32_t wr = 0;
        memset(buf, 0, sizeof buf);
        HRESULT hr = W_GetCapability(code, buf, sizeof buf, &wr);
        if (FAILED(hr) && (kind == K_PROC_BANKS || kind == K_SYNTH_BANKS)) {
            /* some builds may want the bank count filled in: ask once more */
            HRESULT hr0 = hr;
            memset(buf, 0, sizeof buf);
            ((WcBanks *)(void *)buf)->BanksCount = kind == K_PROC_BANKS ? 2 : 1;
            hr = W_GetCapability(code, buf, sizeof buf, &wr);
            out("0x%04X %s: first ask %s, again with BanksCount set\n", code, name, HRT(hr0));
        }
        if (FAILED(hr)) {
            out("0x%04X %-32s %s\n", code, name, HRT(hr));
            continue;
        }
        if (wr > sizeof buf) wr = sizeof buf;
        out("0x%04X %-32s ok, %u bytes, raw", code, name, wr);
        for (uint32_t q = 0; q < (wr + 7) / 8; q++) out(" %016llX", (unsigned long long)buf[q]);
        out("\n");
        uint64_t v = buf[0];
        switch (kind) {
        case K_BOOL:
            out("       hypervisor present: %s\n", (uint32_t)v ? "yes" : "NO");
            C_PRESENT.ok = 1; C_PRESENT.v = (uint32_t)v;
            break;
        case K_BITS:
        case K_BITS32:
            if (kind == K_BITS32) v &= 0xFFFFFFFFull;
            print_bits("       ", "set", v, CAPS[i].t, CAPS[i].nt);
            if (code == WC_CAP_FEATURES) { C_FEAT.ok = 1; C_FEAT.v = v; }
            if (code == WC_CAP_EXTENDED_VM_EXITS) { C_EXITS.ok = 1; C_EXITS.v = v; }
            break;
        case K_PROC_BANKS: {
            const WcBanks *bk = (const WcBanks *)(const void *)buf;
            out("       banks: %u\n", bk->BanksCount);
            if (bk->BanksCount >= 1) print_bits("       ", "bank 0 set", bk->Bank[0], T_PROC0, NB(T_PROC0));
            if (bk->BanksCount >= 2) print_bits("       ", "bank 1 set", bk->Bank[1], T_PROC1, NB(T_PROC1));
            break;
        }
        case K_SYNTH_BANKS: {
            const WcSynthBanks *bk = (const WcSynthBanks *)(const void *)buf;
            out("       banks: %u\n", bk->BanksCount);
            if (bk->BanksCount >= 1) {
                print_bits("       ", "set", bk->Bank0, T_SYNTH, NB(T_SYNTH));
                C_SYNTH.ok = 1; C_SYNTH.v = bk->Bank0;
            }
            break;
        }
        case K_HZ:
            out("       %llu Hz (%.3f MHz)\n", (unsigned long long)v, (double)v / 1e6);
            break;
        case K_VENDOR:
            out("       %s\n", (uint32_t)v == 0 ? "AMD" : (uint32_t)v == 1 ? "Intel" : (uint32_t)v == 2 ? "Hygon" : "other");
            break;
        case K_CLFLUSH:
            out("       %u (in CPUID's 8-byte units: %u bytes)\n", (unsigned)(v & 0xFF), (unsigned)(v & 0xFF) * 8);
            break;
        case K_U32:
            out("       %u\n", (uint32_t)v);
            break;
        case K_FREQCAP: {
            uint32_t f[5];
            memcpy(f, buf, sizeof f);
            out("       supported %u, highest %u MHz, nominal %u MHz, lowest %u MHz, step %u MHz\n", f[0] & 1, f[1],
                f[2], f[3], f[4]);
            break;
        }
        case K_VECTORS:
            out("       exception vectors that can exit:");
            for (int e = 0; e < 32; e++) if (v & WC_BIT(e)) out(" %d", e);
            out("\n");
            break;
        default:
            break;
        }
    }
}

/* ------------------------------------------------------------ test rows */
enum { ST_PASS, ST_FAIL, ST_XFAIL, ST_MISSING, ST_SKIP };
static const char *const ST_NAME[] = { "PASS", "FAIL", "FAIL*", "MISSING", "SKIP" };
#define MAX_ROWS 64
static struct row { char name[56]; int st; long hr; int has_hr; char note[200]; } R[MAX_ROWS];
static int NR;

static struct row *row(const char *name, int st, int has_hr, HRESULT hr, const char *fmt, ...)
    __attribute__((format(gnu_printf, 5, 6)));
static struct row *row(const char *name, int st, int has_hr, HRESULT hr, const char *fmt, ...)
{
    static struct row spare;
    struct row *r = NR < MAX_ROWS ? &R[NR++] : &spare;
    memset(r, 0, sizeof *r);
    snprintf(r->name, sizeof r->name, "%s", name);
    r->st = st;
    r->hr = (long)hr;
    r->has_hr = has_hr;
    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(r->note, sizeof r->note, fmt, ap);
        va_end(ap);
    }
    out("  %-7s %-50s %s%s%s\n", ST_NAME[st], r->name, has_hr ? HRT(hr) : "", has_hr && r->note[0] ? "  " : "",
        r->note);
    return r;
}
/* A plain call: PASS on success, FAIL otherwise. */
#define ROW_HR(name, hr, ...) row(name, SUCCEEDED(hr) ? ST_PASS : ST_FAIL, 1, hr, __VA_ARGS__)
#define ROW_MISSING(name, fn) row(name, ST_MISSING, 0, 0, "%s is not exported here", fn)
#define ROW_SKIP(name, why) row(name, ST_SKIP, 0, 0, "%s", why)

/* ------------------------------------------------------------ the partition */
/* Guest RAM layout (64 KB at GPA 0, never run). */
#define G_RAM      0x10000u
#define G_SIMP     0x2000u    /* SynIC message page */
#define G_SIEFP    0x3000u    /* SynIC event flags page */
#define G_HCPAGE   0x4000u    /* hypercall page */
#define G_MAP2     0x100000ull  /* WHvMapGpaRange2 tests */
#define G_DOORBELL 0x10000000ull
#define SINT       2u         /* the VMBus SINT (Linux HV_SYNIC_VMBUS_SINT_INDEX) */
#define SINT_VECTOR 0x30u
#define EVENT_FLAG 5u
#define MSG_TYPE   1u         /* a guest-defined message type, as VMBus uses */

static struct {
    WcPart part;
    int vp;
    uint8_t *ram;
    int ram_mapped;
} P;

/* U2 answers, filled in by the tests: -1 not tried, 0 failed, 1 worked. */
static int U_exits_set = -1, U_synth_set = -1, U_post = -1, U_signal = -1, U_port_ev = -1, U_port_db = -1,
           U_trigger = -1, U_map2 = -1, U_synic_regs = -1, U_hcpage = -1;
static uint64_t U_exits_got, U_synth_got;

static HRESULT set_prop(WcPart p, uint32_t code, const void *v, uint32_t n)
{
    return W_SetPartitionProperty(p, code, v, n);
}

static HRESULT set_reg(uint32_t name, uint64_t v)
{
    WcReg r;
    memset(&r, 0, sizeof r);
    r.Reg64 = v;
    return W_SetVpRegisters(P.part, 0, &name, 1, &r);
}

static HRESULT get_reg(uint32_t name, uint64_t *v)
{
    WcReg r;
    memset(&r, 0, sizeof r);
    HRESULT hr = W_GetVpRegisters(P.part, 0, &name, 1, &r);
    *v = r.Reg64;
    return hr;
}

static int partition_setup(void)
{
    static const int need[] = { E_CreatePartition, E_SetupPartition, E_DeletePartition, E_SetPartitionProperty,
                                E_GetPartitionProperty, E_CreateVirtualProcessor, E_DeleteVirtualProcessor,
                                E_MapGpaRange, E_UnmapGpaRange, E_GetVirtualProcessorRegisters,
                                E_SetVirtualProcessorRegisters };
    for (size_t i = 0; i < sizeof need / sizeof need[0]; i++)
        if (!HAVE(need[i])) {
            row("partition", ST_MISSING, 0, 0, "%s is not exported: no partition tests", EXI[need[i]].name);
            return -1;
        }
    if (C_PRESENT.ok == 1 && !C_PRESENT.v) {
        ROW_SKIP("partition", "the hypervisor is not running: no partition tests");
        return -1;
    }
    HRESULT hr = W_CreatePartition(&P.part);
    ROW_HR("WHvCreatePartition", hr, NULL);
    if (FAILED(hr)) { P.part = NULL; return -1; }

    uint32_t one = 1;
    hr = set_prop(P.part, WC_PROP_PROCESSOR_COUNT, &one, sizeof one);
    ROW_HR("ProcessorCount = 1", hr, NULL);

    uint32_t mode = WC_APIC_X2APIC;
    hr = set_prop(P.part, WC_PROP_LOCAL_APIC_MODE, &mode, sizeof mode);
    ROW_HR("LocalApicEmulationMode = x2APIC", hr, "%s",
           C_FEAT.ok == 1 && !(C_FEAT.v & FT_LOCAL_APIC) ? "Features has no LocalApicEmulation" : "");
    if (FAILED(hr)) {
        mode = WC_APIC_XAPIC;
        hr = set_prop(P.part, WC_PROP_LOCAL_APIC_MODE, &mode, sizeof mode);
        ROW_HR("LocalApicEmulationMode = xAPIC", hr, NULL);
    }

    WcSynthBanks sb;
    memset(&sb, 0, sizeof sb);
    sb.BanksCount = 1;
    sb.Bank0 = C_SYNTH.ok == 1 ? (SY_WANT & C_SYNTH.v) : SY_WANT;
    hr = set_prop(P.part, WC_PROP_SYNTH_BANKS, &sb, sizeof sb);
    ROW_HR("synthetic features (SynIC, hypercall page)", hr, "asked 0x%llX%s%s",
           (unsigned long long)sb.Bank0, C_SYNTH.ok == 1 ? "" : " (offer unknown)",
           C_SYNTH.ok == 1 && (SY_WANT & ~C_SYNTH.v) ? ", some wanted bits not offered" : "");
    if (FAILED(hr) && C_SYNTH.ok == 1) {
        sb.Bank0 = (SY_PRESENT | SY_HV1 | SY_SYNIC | SY_HYPERCALL | SY_VPINDEX) & C_SYNTH.v;
        hr = set_prop(P.part, WC_PROP_SYNTH_BANKS, &sb, sizeof sb);
        ROW_HR("synthetic features (minimal SynIC set)", hr, "asked 0x%llX", (unsigned long long)sb.Bank0);
    }
    U_synth_set = SUCCEEDED(hr);

    uint64_t ex = C_EXITS.ok == 1 ? (EX_WANT & C_EXITS.v) : EX_WANT;
    hr = set_prop(P.part, WC_PROP_EXTENDED_VM_EXITS, &ex, sizeof ex);
    ROW_HR("extended exits (hypercall, SynIC, MSR, CPUID)", hr, "asked 0x%llX", (unsigned long long)ex);
    if (FAILED(hr) && ex != EX_HYPERCALL) {
        ex = EX_HYPERCALL;
        hr = set_prop(P.part, WC_PROP_EXTENDED_VM_EXITS, &ex, sizeof ex);
        ROW_HR("extended exits (hypercall only)", hr, "asked 0x%llX", (unsigned long long)ex);
    }
    U_exits_set = SUCCEEDED(hr);

    hr = W_SetupPartition(P.part);
    ROW_HR("WHvSetupPartition", hr, NULL);
    if (FAILED(hr)) { U_exits_set = U_synth_set = 0; return -1; }

    /* What stuck. */
    uint64_t buf[4];
    uint32_t wr = 0;
    memset(buf, 0, sizeof buf);
    hr = W_GetPartitionProperty(P.part, WC_PROP_EXTENDED_VM_EXITS, buf, sizeof buf, &wr);
    U_exits_got = buf[0];
    ROW_HR("read back extended exits", hr, "0x%llX%s", (unsigned long long)buf[0],
           SUCCEEDED(hr) && (buf[0] & EX_HYPERCALL) ? " (HypercallExit on)" : "");
    if (SUCCEEDED(hr) && !(buf[0] & EX_HYPERCALL)) U_exits_set = 0;
    memset(buf, 0, sizeof buf);
    hr = W_GetPartitionProperty(P.part, WC_PROP_SYNTH_BANKS, buf, sizeof buf, &wr);
    U_synth_got = buf[1];
    ROW_HR("read back synthetic features", hr, "banks %u, 0x%llX%s", (unsigned)(buf[0] & 0xFFFFFFFF),
           (unsigned long long)buf[1], SUCCEEDED(hr) && (buf[1] & SY_SYNIC) ? " (SynIC on)" : "");
    if (SUCCEEDED(hr) && !(buf[1] & SY_SYNIC)) U_synth_set = 0;
    memset(buf, 0, sizeof buf);
    hr = W_GetPartitionProperty(P.part, WC_PROP_LOCAL_APIC_MODE, buf, sizeof buf, &wr);
    ROW_HR("read back LocalApicEmulationMode", hr, "%u (0 none, 1 xAPIC, 2 x2APIC)", (unsigned)(buf[0] & 0xFFFFFFFF));

    hr = W_CreateVirtualProcessor(P.part, 0, 0);
    ROW_HR("WHvCreateVirtualProcessor 0", hr, NULL);
    if (FAILED(hr)) return -1;
    P.vp = 1;

    P.ram = VirtualAlloc(NULL, G_RAM, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!P.ram) { row("guest RAM", ST_FAIL, 0, 0, "VirtualAlloc error %lu", GetLastError()); return -1; }
    hr = W_MapGpaRange(P.part, P.ram, 0, G_RAM, WC_MAP_READ | WC_MAP_WRITE | WC_MAP_EXEC);
    ROW_HR("WHvMapGpaRange (64 KB RAM at GPA 0)", hr, NULL);
    if (FAILED(hr)) return -1;
    P.ram_mapped = 1;
    return 0;
}

/* WHvMapGpaRange2 over a fresh 64 KB with the given process handle. */
static void test_map2(const char *name, HANDLE proc)
{
    void *m = VirtualAlloc(NULL, 0x10000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!m) { row(name, ST_FAIL, 0, 0, "VirtualAlloc error %lu", GetLastError()); return; }
    memset(m, 0xA5, 0x10000);
    HRESULT hr = W_MapGpaRange2(P.part, proc, m, G_MAP2, 0x10000, WC_MAP_READ | WC_MAP_WRITE);
    if (SUCCEEDED(hr)) {
        HRESULT hu = W_UnmapGpaRange(P.part, G_MAP2, 0x10000);
        ROW_HR(name, hr, "unmap %s", HRT(hu));
        U_map2 = 1;
    } else {
        ROW_HR(name, hr, NULL);
        if (U_map2 < 0) U_map2 = 0;
    }
    VirtualFree(m, 0, MEM_RELEASE);
}

static void tests_memory(void)
{
    if (!HAVE(E_MapGpaRange2)) { ROW_MISSING("WHvMapGpaRange2", "WHvMapGpaRange2"); U_map2 = -2; return; }
    test_map2("MapGpaRange2, GetCurrentProcess()", GetCurrentProcess());
    HANDLE h = NULL;
    if (DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &h, 0, FALSE,
                        DUPLICATE_SAME_ACCESS)) {
        test_map2("MapGpaRange2, own real handle (all access)", h);
        CloseHandle(h);
    } else row("MapGpaRange2, own real handle (all access)", ST_SKIP, 0, 0, "DuplicateHandle error %lu", GetLastError());
    h = OpenProcess(PROCESS_VM_OPERATION | PROCESS_VM_READ | PROCESS_VM_WRITE | PROCESS_QUERY_INFORMATION, FALSE,
                    GetCurrentProcessId());
    if (h) {
        test_map2("MapGpaRange2, own handle (VM rights only)", h);
        CloseHandle(h);
    } else row("MapGpaRange2, own handle (VM rights only)", ST_SKIP, 0, 0, "OpenProcess error %lu",
               GetLastError());
}

/* SynIC and the hypercall page, set up from the host's side (no guest runs),
 * then a message posted and an event signalled and looked for in RAM. */
static void tests_synic(void)
{
    HRESULT hr;
    uint64_t v = 0;
    hr = get_reg(WC_REG_SVERSION, &v);
    ROW_HR("read SVERSION", hr, "0x%llX", (unsigned long long)v);

    /* Hypercall page: the guest OS id first (TLFS), then the page. */
    hr = set_reg(WC_REG_GUEST_OS_ID, 0x8100000000000000ull);   /* "open source", as a Linux guest says */
    HRESULT h2 = SUCCEEDED(hr) ? set_reg(WC_REG_HYPERCALL, G_HCPAGE | 1) : hr;
    if (SUCCEEDED(h2)) {
        const uint8_t *pg = P.ram + G_HCPAGE;
        int any = 0;
        for (int i = 0; i < 64; i++) any |= pg[i];
        U_hcpage = any != 0;
        row("hypercall page (GuestOsId, HYPERCALL)", any ? ST_PASS : ST_FAIL, 1, h2,
            "page %s: %02X %02X %02X %02X %02X %02X %02X %02X", any ? "written" : "still empty", pg[0], pg[1], pg[2],
            pg[3], pg[4], pg[5], pg[6], pg[7]);
    } else {
        ROW_HR("hypercall page (GuestOsId, HYPERCALL)", h2, "%s", FAILED(hr) ? "GuestOsId refused" : "HYPERCALL refused");
        U_hcpage = 0;
    }

    /* SynIC on: SCONTROL, SIMP, SIEFP, SINT2 unmasked. */
    static const struct { uint32_t reg; uint64_t val; const char *name; } regs[] = {
        { WC_REG_SCONTROL, 1, "SCONTROL" },
        { WC_REG_SIMP, G_SIMP | 1, "SIMP" },
        { WC_REG_SIEFP, G_SIEFP | 1, "SIEFP" },
        { WC_REG_SINT0 + SINT, SINT_VECTOR, "SINT2" },
    };
    const char *bad = NULL;
    hr = S_OK;
    for (size_t i = 0; i < sizeof regs / sizeof regs[0] && SUCCEEDED(hr); i++) {
        hr = set_reg(regs[i].reg, regs[i].val);
        if (FAILED(hr)) bad = regs[i].name;
    }
    uint64_t simp = 0;
    if (SUCCEEDED(hr)) hr = get_reg(WC_REG_SIMP, &simp);
    U_synic_regs = SUCCEEDED(hr);
    if (bad) ROW_HR("SynIC registers set from the host", hr, "%s refused", bad);
    else ROW_HR("SynIC registers set from the host", hr, "SIMP reads 0x%llX", (unsigned long long)simp);

    /* A SynIC message on SINT2. */
    if (!HAVE(E_PostVirtualProcessorSynicMessage)) {
        ROW_MISSING("WHvPostVirtualProcessorSynicMessage", "WHvPostVirtualProcessorSynicMessage");
        U_post = -2;
    } else {
        uint8_t msg[256];
        memset(msg, 0, sizeof msg);
        uint32_t type = MSG_TYPE;
        memcpy(msg, &type, 4);
        msg[4] = 16;                                   /* payload size */
        for (int i = 0; i < 16; i++) msg[16 + i] = (uint8_t)(0xC0 + i);
        hr = W_PostSynicMessage(P.part, 0, SINT, msg, sizeof msg);
        const uint8_t *slot = P.ram + G_SIMP + SINT * 256;
        uint32_t got = 0;
        memcpy(&got, slot, 4);
        int seen = got == MSG_TYPE && !memcmp(slot + 16, msg + 16, 16);
        U_post = SUCCEEDED(hr);
        ROW_HR("PostVirtualProcessorSynicMessage (SINT2)", hr, "SIMP slot: type 0x%X, %s", got,
               seen ? "the message arrived" : SUCCEEDED(hr) ? "not there (may wait for the vCPU to run)" : "empty");
    }

    /* A SynIC event flag on SINT2. */
    if (!HAVE(E_SignalVirtualProcessorSynicEvent)) {
        ROW_MISSING("WHvSignalVirtualProcessorSynicEvent", "WHvSignalVirtualProcessorSynicEvent");
        U_signal = -2;
    } else {
        WcSynicEvent ev;
        memset(&ev, 0, sizeof ev);
        ev.VpIndex = 0;
        ev.TargetSint = SINT;
        ev.FlagNumber = EVENT_FLAG;
        BOOL fresh = FALSE;
        hr = W_SignalSynicEvent(P.part, ev, &fresh);
        int set = (P.ram[G_SIEFP + SINT * 256 + EVENT_FLAG / 8] >> (EVENT_FLAG % 8)) & 1;
        U_signal = SUCCEEDED(hr);
        ROW_HR("SignalVirtualProcessorSynicEvent (SINT2 flag 5)", hr, "newly signalled %d, flag in SIEFP page %s",
               (int)fresh, set ? "set" : "not set");
    }
}

static void tests_ports(void)
{
    HRESULT hr;
    if (!HAVE(E_CreateNotificationPort) || !HAVE(E_DeleteNotificationPort)) {
        ROW_MISSING("WHvCreateNotificationPort", "WHvCreateNotificationPort/DeleteNotificationPort");
        U_port_ev = U_port_db = -2;
    } else {
        /* Event port: what a guest HvSignalEvent on a connection reaches. */
        HANDLE e = CreateEventA(NULL, FALSE, FALSE, NULL);
        WcPort pp;
        memset(&pp, 0, sizeof pp);
        pp.NotificationPortType = WC_PORT_EVENT;
        pp.u.Event.ConnectionId = 2;   /* VMBus's event connection (Linux VMBUS_EVENT_CONNECTION_ID) */
        WcHandle port = NULL;
        hr = e ? W_CreateNotificationPort(P.part, &pp, e, &port) : E_HANDLE;
        U_port_ev = SUCCEEDED(hr);
        ROW_HR("CreateNotificationPort (event, connection 2)", hr, NULL);
        if (SUCCEEDED(hr)) {
            if (HAVE(E_SetNotificationPortProperty)) {
                HRESULT hp = W_SetNotificationPortProperty(P.part, port, WC_PORT_PROP_PREFERRED_TARGET_VP, 0);
                ROW_HR("SetNotificationPortProperty (preferred VP 0)", hp, NULL);
            } else ROW_MISSING("SetNotificationPortProperty", "WHvSetNotificationPortProperty");
            ROW_HR("DeleteNotificationPort (event)", W_DeleteNotificationPort(P.part, port), NULL);
        }
        if (e) CloseHandle(e);

        /* Doorbell port: a guest write to a GPA. */
        e = CreateEventA(NULL, FALSE, FALSE, NULL);
        memset(&pp, 0, sizeof pp);
        pp.NotificationPortType = WC_PORT_DOORBELL;
        pp.u.Doorbell.GuestAddress = G_DOORBELL;
        pp.u.Doorbell.Length = 4;
        pp.u.Doorbell.Flags = 2;   /* MatchOnLength */
        port = NULL;
        hr = e ? W_CreateNotificationPort(P.part, &pp, e, &port) : E_HANDLE;
        U_port_db = SUCCEEDED(hr);
        ROW_HR("CreateNotificationPort (doorbell at 256 MB)", hr, NULL);
        if (SUCCEEDED(hr)) ROW_HR("DeleteNotificationPort (doorbell)", W_DeleteNotificationPort(P.part, port), NULL);
        if (e) CloseHandle(e);
    }

    if (!HAVE(E_CreateTrigger) || !HAVE(E_DeleteTrigger)) {
        ROW_MISSING("WHvCreateTrigger", "WHvCreateTrigger/DeleteTrigger");
        U_trigger = -2;
    } else {
        /* SynIC event trigger: the host sets an event handle, the hypervisor
         * signals the guest. The handle WHP returns is not closed here: who
         * owns it is not documented, and the process ends soon after. */
        WcTrigger tp;
        memset(&tp, 0, sizeof tp);
        tp.TriggerType = WC_TRIGGER_SYNIC_EVENT;
        tp.u.SynicEvent.VpIndex = 0;
        tp.u.SynicEvent.TargetSint = SINT;
        tp.u.SynicEvent.FlagNumber = EVENT_FLAG;
        WcHandle trig = NULL;
        HANDLE te = NULL;
        hr = W_CreateTrigger(P.part, &tp, &trig, &te);
        U_trigger = SUCCEEDED(hr);
        ROW_HR("CreateTrigger (SynIC event, SINT2 flag 5)", hr, "%s", SUCCEEDED(hr) && te ? "event handle returned" : "");
        if (SUCCEEDED(hr)) {
            if (HAVE(E_UpdateTriggerParameters)) {
                tp.u.SynicEvent.FlagNumber = EVENT_FLAG + 1;
                ROW_HR("UpdateTriggerParameters (flag 6)", W_UpdateTriggerParameters(P.part, &tp, trig), NULL);
            } else ROW_MISSING("UpdateTriggerParameters", "WHvUpdateTriggerParameters");
            ROW_HR("DeleteTrigger (SynIC event)", W_DeleteTrigger(P.part, trig), NULL);
        }
        /* Interrupt trigger: fixed vector 30h to APIC 0. */
        memset(&tp, 0, sizeof tp);
        tp.TriggerType = WC_TRIGGER_INTERRUPT;
        tp.u.Interrupt.Ctl = 0;   /* fixed, physical, edge, VTL 0 */
        tp.u.Interrupt.Destination = 0;
        tp.u.Interrupt.Vector = SINT_VECTOR;
        trig = NULL;
        te = NULL;
        hr = W_CreateTrigger(P.part, &tp, &trig, &te);
        ROW_HR("CreateTrigger (interrupt, vector 30h)", hr, NULL);
        if (SUCCEEDED(hr)) ROW_HR("DeleteTrigger (interrupt)", W_DeleteTrigger(P.part, trig), NULL);
    }

    /* The older doorbell events vslop already uses, for comparison. */
    if (!HAVE(E_RegisterPartitionDoorbellEvent) || !HAVE(E_UnregisterPartitionDoorbellEvent)) {
        ROW_MISSING("RegisterPartitionDoorbellEvent", "WHvRegisterPartitionDoorbellEvent");
    } else {
        HANDLE e = CreateEventA(NULL, FALSE, FALSE, NULL);
        WcDoorbell db;
        memset(&db, 0, sizeof db);
        db.GuestAddress = G_DOORBELL + 0x1000;
        db.Length = 4;
        db.Flags = 2;
        hr = e ? W_RegisterDoorbell(P.part, &db, e) : E_HANDLE;
        ROW_HR("RegisterPartitionDoorbellEvent (older API)", hr, NULL);
        if (SUCCEEDED(hr)) ROW_HR("UnregisterPartitionDoorbellEvent", W_UnregisterDoorbell(P.part, &db), NULL);
        if (e) CloseHandle(e);
    }
}

/* VPCI: one call each, with arguments that must be refused (a PnP id no
 * device has, no resource handle). Only the HRESULT is the result. */
static void tests_vpci(void)
{
    HRESULT hr;
    if (!HAVE(E_AllocateVpciResource)) ROW_MISSING("AllocateVpciResource", "WHvAllocateVpciResource");
    else {
        WcSriov d;
        memset(&d, 0, sizeof d);
        static const char id[] = "PCI\\VEN_0000&DEV_0000\\VSLOP_PROBE_NO_SUCH_DEVICE";
        for (size_t i = 0; i < sizeof id && i < 199; i++) d.PnpInstanceId[i] = (WCHAR)id[i];
        HANDLE res = NULL;
        hr = W_AllocateVpciResource(NULL, 0, &d, sizeof d, &res);
        row("AllocateVpciResource (no such device)", SUCCEEDED(hr) ? ST_PASS : ST_XFAIL, 1, hr, "%s",
            SUCCEEDED(hr) ? "unexpectedly accepted; handle closed at once" : "");
        if (SUCCEEDED(hr) && res) CloseHandle(res);
    }
    if (!HAVE(E_CreateVpciDevice)) ROW_MISSING("CreateVpciDevice", "WHvCreateVpciDevice");
    else if (!P.part) ROW_SKIP("CreateVpciDevice (no resource)", "no partition");
    else {
        hr = W_CreateVpciDevice(P.part, 1, NULL, 0, NULL);
        row("CreateVpciDevice (no resource)", SUCCEEDED(hr) ? ST_PASS : ST_XFAIL, 1, hr, "%s",
            SUCCEEDED(hr) ? "unexpectedly accepted; deleted at once" : "");
        if (SUCCEEDED(hr) && HAVE(E_DeleteVpciDevice)) W_DeleteVpciDevice(P.part, 1);
    }
    /* Device assignment on a second partition that is never set up. */
    if (HAVE(E_CreatePartition) && HAVE(E_SetPartitionProperty) && HAVE(E_DeletePartition) &&
        !(C_PRESENT.ok == 1 && !C_PRESENT.v)) {
        WcPart p2 = NULL;
        hr = W_CreatePartition(&p2);
        if (SUCCEEDED(hr)) {
            BOOL on = TRUE;
            hr = set_prop(p2, WC_PROP_ALLOW_DEVICE_ASSIGNMENT, &on, sizeof on);
            ROW_HR("AllowDeviceAssignment (second partition)", hr, "%s",
                   C_FEAT.ok == 1 && !(C_FEAT.v & FT_VPCI) ? "Features has no VirtualPciDeviceSupport" : "");
            W_DeletePartition(p2);
        } else ROW_HR("AllowDeviceAssignment (second partition)", hr, "WHvCreatePartition refused");
    }
}

static void partition_close(void)
{
    if (!P.part) return;
    if (P.ram_mapped) {
        HRESULT hr = W_UnmapGpaRange(P.part, 0, G_RAM);
        if (FAILED(hr)) out("  note: WHvUnmapGpaRange(RAM) %s\n", HRT(hr));
    }
    if (P.vp) W_DeleteVirtualProcessor(P.part, 0);
    HRESULT hr = W_DeletePartition(P.part);
    if (FAILED(hr)) out("  note: WHvDeletePartition %s\n", HRT(hr));
    P.part = NULL;
    if (P.ram) VirtualFree(P.ram, 0, MEM_RELEASE);
    P.ram = NULL;
}

/* ------------------------------------------------------------ summary */
static const char *yesno(int v)
{
    return v == 1 ? "yes" : v == 0 ? "NO" : v == -2 ? "MISSING (not exported)" : "not tried";
}

static void print_summary(void)
{
    int n[5] = { 0 };
    out("\n== Results ==\n");
    out("  %-7s %-50s %s\n", "status", "check", "HRESULT and note");
    for (int i = 0; i < NR; i++) {
        n[R[i].st]++;
        out("  %-7s %-50s %s%s%s\n", ST_NAME[R[i].st], R[i].name, R[i].has_hr ? HRT(R[i].hr) : "",
            R[i].has_hr && R[i].note[0] ? "  " : "", R[i].note);
    }
    out("  PASS %d, FAIL %d, FAIL* %d, MISSING %d, SKIP %d\n", n[ST_PASS], n[ST_FAIL], n[ST_XFAIL], n[ST_MISSING],
        n[ST_SKIP]);
    out("  FAIL* = expected to fail here (VPCI without a real device); the HRESULT is the result.\n");

    out("\n== U2 (docs/GPUP_STUDY.md) ==\n");
    out("  hypervisor present ................ %s\n", C_PRESENT.ok == 1 ? (C_PRESENT.v ? "yes" : "NO") : "not reported");
    out("  HypercallExit offered ............. %s\n", C_EXITS.ok == 1 ? yesno((C_EXITS.v & EX_HYPERCALL) != 0) : "not reported");
    out("  UnknownSynicConnection offered .... %s\n", C_EXITS.ok == 1 ? yesno((C_EXITS.v & EX_UNKNOWN_SYNIC) != 0) : "not reported");
    out("  SynIC offered (AccessSynicRegs) ... %s\n", C_SYNTH.ok == 1 ? yesno((C_SYNTH.v & SY_SYNIC) != 0) : "not reported");
    out("  SignalEvents offered .............. %s\n", C_SYNTH.ok == 1 ? yesno((C_SYNTH.v & SY_SIGNAL_EVENTS) != 0) : "not reported");
    out("  hypercall exits on a partition .... %s (read back 0x%llX)\n", yesno(U_exits_set), (unsigned long long)U_exits_got);
    out("  SynIC on a partition .............. %s (read back 0x%llX)\n", yesno(U_synth_set), (unsigned long long)U_synth_got);
    out("  hypercall page written ............ %s\n", yesno(U_hcpage));
    out("  SynIC registers from the host ..... %s\n", yesno(U_synic_regs));
    out("  PostVirtualProcessorSynicMessage .. %s\n", yesno(U_post));
    out("  SignalVirtualProcessorSynicEvent .. %s\n", yesno(U_signal));
    out("  notification port, event .......... %s\n", yesno(U_port_ev));
    out("  notification port, doorbell ....... %s\n", yesno(U_port_db));
    out("  trigger (SynIC event) ............. %s\n", yesno(U_trigger));
    out("  MapGpaRange2 (own process) ........ %s\n", yesno(U_map2));
    int all = C_PRESENT.ok == 1 && C_PRESENT.v && U_exits_set == 1 && U_synth_set == 1 && U_post == 1 &&
              U_port_ev == 1 && U_trigger == 1 && U_map2 == 1;
    out("  U2 verdict: %s\n", all ? "everything the study asks of WHP works here"
                                  : "something the study needs is missing or refused (see the NO lines)");
}

/* ------------------------------------------------------------ header check */
#ifdef WC_HEADER_CHECK
_Static_assert(WC_CAP_HYPERVISOR_PRESENT == WHvCapabilityCodeHypervisorPresent, "cap");
_Static_assert(WC_CAP_FEATURES == WHvCapabilityCodeFeatures, "cap");
_Static_assert(WC_CAP_EXTENDED_VM_EXITS == WHvCapabilityCodeExtendedVmExits, "cap");
_Static_assert(WC_CAP_EXCEPTION_EXIT_BITMAP == WHvCapabilityCodeExceptionExitBitmap, "cap");
_Static_assert(WC_CAP_X64_MSR_EXIT_BITMAP == WHvCapabilityCodeX64MsrExitBitmap, "cap");
_Static_assert(WC_CAP_GPA_POPULATE_FLAGS == WHvCapabilityCodeGpaRangePopulateFlags, "cap");
_Static_assert(WC_CAP_SCHEDULER_FEATURES == WHvCapabilityCodeSchedulerFeatures, "cap");
_Static_assert(WC_CAP_PROCESSOR_VENDOR == WHvCapabilityCodeProcessorVendor, "cap");
_Static_assert(WC_CAP_PROCESSOR_FEATURES == WHvCapabilityCodeProcessorFeatures, "cap");
_Static_assert(WC_CAP_CLFLUSH_SIZE == WHvCapabilityCodeProcessorClFlushSize, "cap");
_Static_assert(WC_CAP_XSAVE_FEATURES == WHvCapabilityCodeProcessorXsaveFeatures, "cap");
_Static_assert(WC_CAP_PROCESSOR_CLOCK == WHvCapabilityCodeProcessorClockFrequency, "cap");
_Static_assert(WC_CAP_INTERRUPT_CLOCK == WHvCapabilityCodeInterruptClockFrequency, "cap");
_Static_assert(WC_CAP_PROCESSOR_BANKS == WHvCapabilityCodeProcessorFeaturesBanks, "cap");
_Static_assert(WC_CAP_FREQUENCY_CAP == WHvCapabilityCodeProcessorFrequencyCap, "cap");
_Static_assert(WC_CAP_SYNTH_BANKS == WHvCapabilityCodeSyntheticProcessorFeaturesBanks, "cap");
_Static_assert(WC_CAP_PERFMON_FEATURES == WHvCapabilityCodeProcessorPerfmonFeatures, "cap");
_Static_assert(WC_CAP_PHYS_ADDR_WIDTH == WHvCapabilityCodePhysicalAddressWidth, "cap");
_Static_assert(WC_CAP_VMX_FIRST == WHvCapabilityCodeVmxBasic, "cap");
_Static_assert(WC_CAP_VMX_LAST == WHvCapabilityCodeVmxTrueEntryCtls, "cap");
_Static_assert(WC_PROP_EXTENDED_VM_EXITS == WHvPartitionPropertyCodeExtendedVmExits, "prop");
_Static_assert(WC_PROP_ALLOW_DEVICE_ASSIGNMENT == WHvPartitionPropertyCodeAllowDeviceAssignment, "prop");
_Static_assert(WC_PROP_LOCAL_APIC_MODE == WHvPartitionPropertyCodeLocalApicEmulationMode, "prop");
_Static_assert(WC_PROP_SYNTH_BANKS == WHvPartitionPropertyCodeSyntheticProcessorFeaturesBanks, "prop");
_Static_assert(WC_PROP_PROCESSOR_COUNT == WHvPartitionPropertyCodeProcessorCount, "prop");
_Static_assert(WC_APIC_XAPIC == WHvX64LocalApicEmulationModeXApic, "apic");
_Static_assert(WC_APIC_X2APIC == WHvX64LocalApicEmulationModeX2Apic, "apic");
_Static_assert(WC_MAP_READ == WHvMapGpaRangeFlagRead && WC_MAP_WRITE == WHvMapGpaRangeFlagWrite &&
               WC_MAP_EXEC == WHvMapGpaRangeFlagExecute, "map flags");
_Static_assert(WC_REG_SINT0 == WHvRegisterSint0 && WC_REG_SCONTROL == WHvRegisterScontrol &&
               WC_REG_SVERSION == WHvRegisterSversion && WC_REG_SIEFP == WHvRegisterSiefp &&
               WC_REG_SIMP == WHvRegisterSimp && WC_REG_HYPERCALL == WHvX64RegisterHypercall &&
               WC_REG_GUEST_OS_ID == WHvRegisterGuestOsId, "registers");
_Static_assert(WC_TRIGGER_INTERRUPT == WHvTriggerTypeInterrupt && WC_TRIGGER_SYNIC_EVENT == WHvTriggerTypeSynicEvent,
               "trigger type");
_Static_assert(WC_PORT_EVENT == WHvNotificationPortTypeEvent && WC_PORT_DOORBELL == WHvNotificationPortTypeDoorbell,
               "port type");
_Static_assert(WC_PORT_PROP_PREFERRED_TARGET_VP == WHvNotificationPortPropertyPreferredTargetVp, "port property");
_Static_assert(sizeof(WcBanks) == sizeof(WHV_PROCESSOR_FEATURES_BANKS), "banks");
_Static_assert(sizeof(WcSynthBanks) == sizeof(WHV_SYNTHETIC_PROCESSOR_FEATURES_BANKS), "synth banks");
_Static_assert(sizeof(WcDoorbell) == sizeof(WHV_DOORBELL_MATCH_DATA), "doorbell");
_Static_assert(offsetof(WcDoorbell, Length) == offsetof(WHV_DOORBELL_MATCH_DATA, Length), "doorbell");
_Static_assert(sizeof(WcSynicEvent) == sizeof(WHV_SYNIC_EVENT_PARAMETERS), "synic event");
_Static_assert(offsetof(WcSynicEvent, TargetSint) == offsetof(WHV_SYNIC_EVENT_PARAMETERS, TargetSint) &&
               offsetof(WcSynicEvent, FlagNumber) == offsetof(WHV_SYNIC_EVENT_PARAMETERS, FlagNumber), "synic event");
_Static_assert(sizeof(WcIntCtl) == sizeof(WHV_INTERRUPT_CONTROL), "interrupt control");
_Static_assert(offsetof(WcIntCtl, Destination) == offsetof(WHV_INTERRUPT_CONTROL, Destination) &&
               offsetof(WcIntCtl, Vector) == offsetof(WHV_INTERRUPT_CONTROL, Vector), "interrupt control");
_Static_assert(sizeof(WcTrigger) == sizeof(WHV_TRIGGER_PARAMETERS), "trigger");
_Static_assert(offsetof(WcTrigger, u) == offsetof(WHV_TRIGGER_PARAMETERS, SynicEvent), "trigger");
_Static_assert(sizeof(WcPort) == sizeof(WHV_NOTIFICATION_PORT_PARAMETERS), "port");
_Static_assert(offsetof(WcPort, ConnectionVtl) == offsetof(WHV_NOTIFICATION_PORT_PARAMETERS, ConnectionVtl) &&
               offsetof(WcPort, u) == offsetof(WHV_NOTIFICATION_PORT_PARAMETERS, Doorbell), "port");
_Static_assert(sizeof(WcReg) == sizeof(WHV_REGISTER_VALUE) && _Alignof(WcReg) == _Alignof(WHV_REGISTER_VALUE), "reg");
_Static_assert(sizeof(WcSriov) == sizeof(WHV_SRIOV_RESOURCE_DESCRIPTOR), "sriov");

static int g_bad;
static void ck(const char *what, uint64_t v, unsigned bit)
{
    if (v != WC_BIT(bit)) { printf("MISMATCH %s: header bit mask 0x%llX, table bit %u\n", what, (unsigned long long)v, bit); g_bad++; }
}
#define CK1(T, b, n) { T u_; uint64_t v_ = 0; memset(&u_, 0, sizeof u_); u_.n = 1; \
                       memcpy(&v_, &u_, sizeof u_ < 8 ? sizeof u_ : 8); ck(#T "." #n, v_, b); }
#define CK_FEATURES(b, n, r) CK1(WHV_CAPABILITY_FEATURES, b, n)
#define CK_EXTEXITS(b, n, r) CK1(WHV_EXTENDED_VM_EXITS, b, n)
#define CK_SYNTH(b, n, r) CK1(WHV_SYNTHETIC_PROCESSOR_FEATURES, b, n)
#define CK_SCHED(b, n, r) CK1(WHV_SCHEDULER_FEATURES, b, n)
#define CK_PERFMON(b, n, r) CK1(WHV_PROCESSOR_PERFMON_FEATURES, b, n)
#define CK_MSREXIT(b, n, r) CK1(WHV_X64_MSR_EXIT_BITMAP, b, n)
#define CK_XSAVE(b, n, r) CK1(WHV_PROCESSOR_XSAVE_FEATURES, b, n)
#define CK_PROC0(b, n, r) CK1(WHV_X64_PROCESSOR_FEATURES, b, n)
#define CK_PROC1(b, n, r) CK1(WHV_X64_PROCESSOR_FEATURES1, b, n)
#define CK_POPULATE(b, n, r) CK1(WHV_ADVISE_GPA_RANGE_POPULATE_FLAGS, b, n)

static int header_check(void)
{
    WC_FEATURES(CK_FEATURES) WC_EXTEXITS(CK_EXTEXITS) WC_SYNTH(CK_SYNTH) WC_SCHED(CK_SCHED)
    WC_PERFMON(CK_PERFMON) WC_MSREXIT(CK_MSREXIT) WC_XSAVE(CK_XSAVE) WC_PROC0(CK_PROC0) WC_PROC1(CK_PROC1)
    WC_POPULATE(CK_POPULATE)
    size_t n = NB(T_FEATURES) + NB(T_EXTEXITS) + NB(T_SYNTH) + NB(T_SCHED) + NB(T_PERFMON) + NB(T_MSREXIT) +
               NB(T_XSAVE) + NB(T_PROC0) + NB(T_PROC1) + NB(T_POPULATE);
    printf("header check: %zu bit names, %d mismatches (codes and layouts checked at compile time)\n", n, g_bad);
    return g_bad ? 1 : 0;
}
#endif

/* ------------------------------------------------------------ main */
static void usage(void)
{
    printf("whp_caps - which WHP features does this Windows offer for VMBus and GPU-PV?\n"
           "usage: whp_caps [-o FILE]\n"
           "  -o FILE   also write everything to FILE (a new file; an existing one is refused)\n"
           "  -h        this help\n"
           "Needs the Windows feature \"Windows Hypervisor Platform\"; no administrator rights.\n"
           "No vslop VM should run at the same time. docs/WHP_CAPS.md says what each line means.\n");
#ifdef WC_HEADER_CHECK
    printf("  -check-header  compare the built-in WHP tables with the header this was built with\n");
#endif
}

static int open_out(const char *path)
{
    int fd = _open(path, _O_WRONLY | _O_CREAT | _O_EXCL | _O_TEXT, _S_IREAD | _S_IWRITE);
    if (fd < 0) { printf("cannot create %s: %s (it must not exist yet)\n", path, strerror(errno)); return -1; }
    g_file = _fdopen(fd, "w");
    if (!g_file) { printf("cannot write %s\n", path); _close(fd); return -1; }
    return 0;
}

int main(int argc, char **argv)
{
    const char *outp = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc && !outp) outp = argv[++i];
#ifdef WC_HEADER_CHECK
        else if (!strcmp(argv[i], "-check-header")) return header_check();
#endif
        else { usage(); return strcmp(argv[i], "-h") && strcmp(argv[i], "--help") && strcmp(argv[i], "/?") ? 2 : 0; }
    }
    if (outp && open_out(outp)) return 1;

    out("whp_caps (vslop tools/probe): WHP features for VMBus and GPU-PV (docs/WHP_CAPS.md)\n\n");
    print_system();
    load_exports();
    query_caps();

    out("\n== Tests on a partition (1 vCPU, 64 KB RAM, no guest code runs) ==\n");
    if (partition_setup() == 0) {
        tests_memory();
        tests_synic();
        tests_ports();
    }
    tests_vpci();
    partition_close();

    print_summary();
    for (int d = 0; d < 2; d++) if (g_lib[d]) FreeLibrary(g_lib[d]);
    out("done\n");
    if (g_file) { fclose(g_file); printf("written to %s\n", outp); }
    /* started from Explorer (a console of its own): keep the window open */
    DWORD pl[2];
    if (GetConsoleProcessList(pl, 2) == 1) { printf("Press Enter to close.\n"); (void)getchar(); }
    return 0;
}
