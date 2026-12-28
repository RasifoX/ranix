/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * nt.h: the NT structures and calls the public SDK headers leave out, for the
 * PE side (our DLLs). Layouts follow the public documentation (WDK, SDK,
 * winternl.h) and the offsets programs rely on; check them with NT_AT below.
 */
#ifndef RANIX_WIN_NT_H
#define RANIX_WIN_NT_H

#define WIN32_LEAN_AND_MEAN             /* no winsock.h: it clashes with winsock2.h */
#define WIN32_NO_STATUS
#ifndef _WIN64
#define __STRALIGN_H_                    /* it calls wcscpy without declaring it */
#endif
#include <windows.h>
#undef WIN32_NO_STATUS
#include <ntstatus.h>
#include <stddef.h>
#include <stdint.h>

#define _NTSTATUS_PSDK
typedef LONG NTSTATUS, *PNTSTATUS;
#define NT_SUCCESS(s) ((NTSTATUS)(s) >= 0)

/* where the documented structures have their fields, in 64-bit and in 32-bit programs */
#ifdef _WIN64
#define NT_AT(type, field, off, off32) _Static_assert(offsetof(type, field) == (off), #type "." #field)
#define OUR_MACHINE IMAGE_FILE_MACHINE_AMD64
#else
#define NT_AT(type, field, off, off32) _Static_assert(offsetof(type, field) == (off32), #type "." #field)
#define OUR_MACHINE IMAGE_FILE_MACHINE_I386
#define __builtin_ms_va_list __builtin_va_list
#define __builtin_ms_va_start __builtin_va_start
#define __builtin_ms_va_end __builtin_va_end
#define __builtin_ms_va_copy __builtin_va_copy
#endif

/* ---- strings, object names ------------------------------------------- */

#define __UNICODE_STRING_DEFINED
#define __STRING_DEFINED
typedef struct _UNICODE_STRING {
	USHORT Length, MaximumLength;       /* bytes, without the final 0 */
	PWSTR Buffer;
} UNICODE_STRING, *PUNICODE_STRING;
typedef const UNICODE_STRING *PCUNICODE_STRING;
#define RTL_CONSTANT_STRING(s) { sizeof(s) - sizeof *(s), sizeof(s), (void *)(s) }

typedef struct _STRING {
	USHORT Length, MaximumLength;
	PCHAR Buffer;
} STRING, *PSTRING, ANSI_STRING, *PANSI_STRING, OEM_STRING, *POEM_STRING;
typedef const STRING *PCSTRING, *PCANSI_STRING, *PCOEM_STRING;

typedef struct _OBJECT_ATTRIBUTES {
	ULONG Length;
	HANDLE RootDirectory;
	PUNICODE_STRING ObjectName;
	ULONG Attributes;
	PVOID SecurityDescriptor, SecurityQualityOfService;
} OBJECT_ATTRIBUTES, *POBJECT_ATTRIBUTES;

#define OBJ_INHERIT             0x00000002
#define OBJ_PERMANENT           0x00000010
#define OBJ_EXCLUSIVE           0x00000020
#define OBJ_CASE_INSENSITIVE    0x00000040
#define OBJ_OPENIF              0x00000080

#define InitializeObjectAttributes(p, n, a, r, s) do { \
	(p)->Length = sizeof(OBJECT_ATTRIBUTES); (p)->RootDirectory = (r); \
	(p)->Attributes = (a); (p)->ObjectName = (n); \
	(p)->SecurityDescriptor = (s); (p)->SecurityQualityOfService = NULL; } while (0)

typedef struct _IO_STATUS_BLOCK {
	union { NTSTATUS Status; PVOID Pointer; };
	ULONG_PTR Information;
} IO_STATUS_BLOCK, *PIO_STATUS_BLOCK;

typedef struct _CLIENT_ID { HANDLE UniqueProcess, UniqueThread; } CLIENT_ID, *PCLIENT_ID;

typedef VOID (NTAPI *PIO_APC_ROUTINE)(PVOID, PIO_STATUS_BLOCK, ULONG);
typedef VOID (NTAPI *PPS_APC_ROUTINE)(PVOID, PVOID, PVOID);
typedef NTSTATUS (NTAPI *PUSER_THREAD_START_ROUTINE)(PVOID);

#define NtCurrentProcess() ((HANDLE)(LONG_PTR)-1)
#define NtCurrentThread()  ((HANDLE)(LONG_PTR)-2)

/* ---- loader, process parameters, PEB, TEB ----------------------------- */

typedef struct _LDR_DATA_TABLE_ENTRY {
	LIST_ENTRY InLoadOrderLinks, InMemoryOrderLinks, InInitializationOrderLinks;
	PVOID DllBase, EntryPoint;
	ULONG SizeOfImage;
	UNICODE_STRING FullDllName, BaseDllName;
	ULONG Flags;
	USHORT LoadCount, TlsIndex;
	LIST_ENTRY HashLinks;
	ULONG TimeDateStamp;
	PVOID EntryPointActivationContext;
	PVOID Lock, DdagNode;
	LIST_ENTRY NodeModuleLink;
	PVOID LoadContext, ParentDllBase, SwitchBackContext;
	PVOID BaseAddressIndexNode[3], MappingInfoIndexNode[3];
	ULONG_PTR OriginalBase;
	LARGE_INTEGER LoadTime;
	ULONG BaseNameHashValue, LoadReason, ImplicitPathOptions, ReferenceCount;
	ULONG DependentLoadFlags;
	UCHAR SigningLevel;
} LDR_DATA_TABLE_ENTRY, *PLDR_DATA_TABLE_ENTRY;
NT_AT(LDR_DATA_TABLE_ENTRY, DllBase, 0x30, 0x18);
NT_AT(LDR_DATA_TABLE_ENTRY, FullDllName, 0x48, 0x24);
NT_AT(LDR_DATA_TABLE_ENTRY, Flags, 0x68, 0x34);
NT_AT(LDR_DATA_TABLE_ENTRY, OriginalBase, 0xf8, 0x80);

typedef struct _PEB_LDR_DATA {
	ULONG Length;
	BOOLEAN Initialized;
	HANDLE SsHandle;
	LIST_ENTRY InLoadOrderModuleList, InMemoryOrderModuleList, InInitializationOrderModuleList;
	PVOID EntryInProgress;
	BOOLEAN ShutdownInProgress;
	HANDLE ShutdownThreadId;
} PEB_LDR_DATA, *PPEB_LDR_DATA;

typedef struct _CURDIR { UNICODE_STRING DosPath; HANDLE Handle; } CURDIR, *PCURDIR;

typedef struct _RTL_DRIVE_LETTER_CURDIR {
	USHORT Flags, Length;
	ULONG TimeStamp;
	STRING DosPath;
} RTL_DRIVE_LETTER_CURDIR;

typedef struct _RTL_USER_PROCESS_PARAMETERS {
	ULONG MaximumLength, Length, Flags, DebugFlags;
	HANDLE ConsoleHandle;
	ULONG ConsoleFlags;
	HANDLE StandardInput, StandardOutput, StandardError;
	CURDIR CurrentDirectory;
	UNICODE_STRING DllPath, ImagePathName, CommandLine;
	PWSTR Environment;
	ULONG StartingX, StartingY, CountX, CountY, CountCharsX, CountCharsY, FillAttribute;
	ULONG WindowFlags, ShowWindowFlags;
	UNICODE_STRING WindowTitle, DesktopInfo, ShellInfo, RuntimeData;
	RTL_DRIVE_LETTER_CURDIR CurrentDirectories[32];
	SIZE_T EnvironmentSize, EnvironmentVersion;
	PVOID PackageDependencyData;
	ULONG ProcessGroupId, LoaderThreads;
} RTL_USER_PROCESS_PARAMETERS, *PRTL_USER_PROCESS_PARAMETERS;
NT_AT(RTL_USER_PROCESS_PARAMETERS, CommandLine, 0x70, 0x40);
NT_AT(RTL_USER_PROCESS_PARAMETERS, Environment, 0x80, 0x48);
NT_AT(RTL_USER_PROCESS_PARAMETERS, WindowTitle, 0xb0, 0x70);
NT_AT(RTL_USER_PROCESS_PARAMETERS, EnvironmentSize, 0x3f0, 0x290);

typedef struct _RTL_BITMAP { ULONG SizeOfBitMap; PULONG Buffer; } RTL_BITMAP, *PRTL_BITMAP;

typedef struct _PEB {
	BOOLEAN InheritedAddressSpace, ReadImageFileExecOptions, BeingDebugged, BitField;
	HANDLE Mutant;
	PVOID ImageBaseAddress;
	PPEB_LDR_DATA Ldr;
	PRTL_USER_PROCESS_PARAMETERS ProcessParameters;
	PVOID SubSystemData;
	PVOID ProcessHeap;
	PRTL_CRITICAL_SECTION FastPebLock;
	PVOID AtlThunkSListPtr, IFEOKey;
	ULONG CrossProcessFlags;
	PVOID KernelCallbackTable;
	ULONG SystemReserved, AtlThunkSListPtr32;
	PVOID ApiSetMap;
	ULONG TlsExpansionCounter;
	PRTL_BITMAP TlsBitmap;
	ULONG TlsBitmapBits[2];
	PVOID ReadOnlySharedMemoryBase, SharedData, ReadOnlyStaticServerData;
	PVOID AnsiCodePageData, OemCodePageData, UnicodeCaseTableData;
	ULONG NumberOfProcessors, NtGlobalFlag;
	LARGE_INTEGER CriticalSectionTimeout;
	SIZE_T HeapSegmentReserve, HeapSegmentCommit, HeapDeCommitTotalFreeThreshold, HeapDeCommitFreeBlockThreshold;
	ULONG NumberOfHeaps, MaximumNumberOfHeaps;
	PVOID *ProcessHeaps;
	PVOID GdiSharedHandleTable, ProcessStarterHelper;
	ULONG GdiDCAttributeList;
	PRTL_CRITICAL_SECTION LoaderLock;
	ULONG OSMajorVersion, OSMinorVersion;
	USHORT OSBuildNumber, OSCSDVersion;
	ULONG OSPlatformId, ImageSubsystem, ImageSubsystemMajorVersion, ImageSubsystemMinorVersion;
	ULONG_PTR ActiveProcessAffinityMask;
	ULONG GdiHandleBuffer[sizeof(PVOID) == 8 ? 60 : 34];
	PVOID PostProcessInitRoutine;
	PRTL_BITMAP TlsExpansionBitmap;
	ULONG TlsExpansionBitmapBits[32];
	ULONG SessionId;
	ULARGE_INTEGER AppCompatFlags, AppCompatFlagsUser;
	PVOID pShimData, AppCompatInfo;
	UNICODE_STRING CSDVersion;
	PVOID ActivationContextData, ProcessAssemblyStorageMap, SystemDefaultActivationContextData, SystemAssemblyStorageMap;
	SIZE_T MinimumStackCommit;
	PVOID Reserved[96];
} PEB, *PPEB;
NT_AT(PEB, ProcessHeap, 0x30, 0x18);
NT_AT(PEB, TlsBitmap, 0x78, 0x40);
NT_AT(PEB, NumberOfProcessors, 0xb8, 0x64);
NT_AT(PEB, LoaderLock, 0x110, 0xa0);
NT_AT(PEB, OSMajorVersion, 0x118, 0xa4);
NT_AT(PEB, ActiveProcessAffinityMask, 0x138, 0xc0);
NT_AT(PEB, TlsExpansionBitmap, 0x238, 0x150);
NT_AT(PEB, SessionId, 0x2c0, 0x1d4);
NT_AT(PEB, CSDVersion, 0x2e8, 0x1f0);
NT_AT(PEB, MinimumStackCommit, 0x318, 0x208);

typedef struct _TEB {
	NT_TIB NtTib;                                   /* 0x000 */
	PVOID EnvironmentPointer;
	CLIENT_ID ClientId;                             /* 0x040 */
	PVOID ActiveRpcHandle;
	PVOID *ThreadLocalStoragePointer;               /* 0x058 */
	PPEB ProcessEnvironmentBlock;                   /* 0x060 */
	ULONG LastErrorValue, CountOfOwnedCriticalSections; /* 0x068 */
	PVOID CsrClientThread, Win32ThreadInfo;
	ULONG User32Reserved[26], UserReserved[5];
	PVOID WOW32Reserved;                            /* 0x100 */
	ULONG CurrentLocale, FpSoftwareStatusRegister;
	PVOID ReservedForDebugger[16], SystemReserved1[38];
	LONG ExceptionCode;                             /* 0x2c0 */
	PVOID ActivationContextStackPointer;
	UCHAR SpareBytes[sizeof(PVOID) == 8 ? 0x1250 - 0x2d0 : 0xbf4 - 0x1ac];
	NTSTATUS LastStatusValue;                       /* 0x1250 */
	UNICODE_STRING StaticUnicodeString;
	WCHAR StaticUnicodeBuffer[261];
	PVOID DeallocationStack;                        /* 0x1478 */
	PVOID TlsSlots[64];
	LIST_ENTRY TlsLinks;                            /* 0x1680 */
	PVOID Vdm, ReservedForNtRpc, DbgSsReserved[2];
	ULONG HardErrorMode;                            /* 0x16b0 */
	PVOID Instrumentation[sizeof(PVOID) == 8 ? 11 : 9];
	GUID ActivityId;                                /* 0x1710 */
	PVOID SubProcessTag, PerflibData, EtwTraceData, WinSockData;
	ULONG GdiBatchCount, IdealProcessorValue, GuaranteedStackBytes;
	PVOID ReservedForPerf, ReservedForOle;          /* 0x1750 */
	ULONG WaitingOnLoaderLock;
	PVOID SavedPriorityState, ReservedForCodeCoverage, ThreadPoolData;
	PVOID *TlsExpansionSlots;                       /* 0x1780 */
#ifdef _WIN64
	PVOID DeallocationBStore, BStoreLimit;
#endif
	ULONG MuiGeneration, IsImpersonating;
	PVOID NlsCache, pShimData, HeapData, CurrentTransactionHandle, ActiveFrame;
	PVOID FlsData;                                  /* 0x17c8 */
	PVOID PreferredLanguages, UserPrefLanguages, MergedPrefLanguages;
	ULONG MuiImpersonation;
	USHORT CrossTebFlags, SameTebFlags;             /* 0x17ec */
	PVOID TxnScopeEnterCallback, TxnScopeExitCallback, TxnScopeContext;
	ULONG LockCount, WowTebOffset;
	PVOID ResourceRetValue, ReservedForWdf;
	ULONGLONG ReservedForCrt;
	GUID EffectiveContainerId;
	/* ours, behind the documented part (the TEB block is two pages) */
	PVOID RxTls[32];                                /* one slot per system DLL */
} TEB, *PTEB;
NT_AT(TEB, ClientId, 0x40, 0x20);
NT_AT(TEB, ThreadLocalStoragePointer, 0x58, 0x2c);
NT_AT(TEB, LastErrorValue, 0x68, 0x34);
NT_AT(TEB, WOW32Reserved, 0x100, 0xc0);
NT_AT(TEB, ExceptionCode, 0x2c0, 0x1a4);
NT_AT(TEB, LastStatusValue, 0x1250, 0xbf4);
NT_AT(TEB, DeallocationStack, 0x1478, 0xe0c);
NT_AT(TEB, TlsSlots, 0x1480, 0xe10);
NT_AT(TEB, HardErrorMode, 0x16b0, 0xf28);
NT_AT(TEB, ActivityId, 0x1710, 0xf50);
NT_AT(TEB, ReservedForPerf, 0x1750, 0xf7c);
NT_AT(TEB, TlsExpansionSlots, 0x1780, 0xf94);
NT_AT(TEB, FlsData, 0x17c8, 0xfb4);
NT_AT(TEB, SameTebFlags, 0x17ee, 0xfca);

/* RxTls slots */
enum { RXTLS_NTDLL, RXTLS_KERNEL32, RXTLS_MSVCRT, RXTLS_UCRT, RXTLS_USER32, RXTLS_GDI32, RXTLS_OLE32, RXTLS_OPENGL32, RXTLS_WS2, RXTLS_WINMM,
	RXTLS_HELPER = 30,      /* whose glibc thread block a thread borrows, see unixside.c */
	RXTLS_UNIXSP = 31 };    /* where a glibc thread goes back to when its Windows part ends; 1 = it does so itself, 0 = not a glibc thread */

#ifdef _WIN64
static inline PTEB rx_teb(void) { PTEB t; __asm__("movq %%gs:0x30, %0" : "=r"(t)); return t; }
static inline PPEB rx_peb(void) { PPEB p; __asm__("movq %%gs:0x60, %0" : "=r"(p)); return p; }
#else
static inline PTEB rx_teb(void) { PTEB t; __asm__("movl %%fs:0x18, %0" : "=r"(t)); return t; }
static inline PPEB rx_peb(void) { PPEB p; __asm__("movl %%fs:0x30, %0" : "=r"(p)); return p; }
#endif

/* ---- information classes ---------------------------------------------- */

typedef enum { MemoryBasicInformation = 0, MemoryWorkingSetInformation = 1, MemoryMappedFilenameInformation = 2,
	MemoryRegionInformation = 3, MemoryWorkingSetExInformation = 4, MemorySharedCommitInformation = 5,
	MemoryImageInformation = 6 } MEMORY_INFORMATION_CLASS;

typedef enum { ViewShare = 1, ViewUnmap = 2 } SECTION_INHERIT;
typedef enum { NotificationEvent, SynchronizationEvent } EVENT_TYPE;
typedef enum { NotificationTimer, SynchronizationTimer } TIMER_TYPE;
typedef enum { WaitAll, WaitAny } WAIT_TYPE;

typedef struct { EVENT_TYPE EventType; LONG EventState; } EVENT_BASIC_INFORMATION;
typedef struct { ULONG CurrentCount, MaximumCount; } SEMAPHORE_BASIC_INFORMATION;
typedef struct { LONG CurrentCount; BOOLEAN OwnedByCaller, AbandonedState; } MUTANT_BASIC_INFORMATION;
typedef struct { LARGE_INTEGER RemainingTime; BOOLEAN TimerState; } TIMER_BASIC_INFORMATION;

typedef struct { PVOID BaseAddress; ULONG AllocationAttributes; LARGE_INTEGER MaximumSize; } SECTION_BASIC_INFORMATION;
typedef struct {
	PVOID TransferAddress;
	ULONG ZeroBits;
	SIZE_T MaximumStackSize, CommittedStackSize;
	ULONG SubSystemType;
	USHORT SubSystemMinorVersion, SubSystemMajorVersion;
	ULONG OperatingSystemVersion;
	USHORT ImageCharacteristics, DllCharacteristics, Machine;
	BOOLEAN ImageContainsCode;
	UCHAR ImageFlags;
	ULONG LoaderFlags, ImageFileSize, CheckSum;
} SECTION_IMAGE_INFORMATION;
enum { SectionBasicInformation, SectionImageInformation };

typedef enum {
	ProcessBasicInformation = 0, ProcessQuotaLimits = 1, ProcessIoCounters = 2, ProcessVmCounters = 3,
	ProcessTimes = 4, ProcessBasePriority = 5, ProcessDebugPort = 7, ProcessDefaultHardErrorMode = 12,
	ProcessPriorityClass = 18, ProcessWx86Information = 19, ProcessHandleCount = 20, ProcessAffinityMask = 21,
	ProcessPriorityBoost = 22, ProcessWow64Information = 26, ProcessImageFileName = 27,
	ProcessDebugObjectHandle = 30, ProcessDebugFlags = 31, ProcessExecuteFlags = 34, ProcessCookie = 36,
	ProcessImageInformation = 37, ProcessImageFileNameWin32 = 43, ProcessMitigationPolicy = 52,
	ProcessCommandLineInformation = 60
} PROCESSINFOCLASS;

typedef struct {
	NTSTATUS ExitStatus;
	PPEB PebBaseAddress;
	ULONG_PTR AffinityMask;
	LONG BasePriority;
	HANDLE UniqueProcessId, InheritedFromUniqueProcessId;
} PROCESS_BASIC_INFORMATION;

typedef struct { LARGE_INTEGER CreateTime, ExitTime, KernelTime, UserTime; } KERNEL_USER_TIMES;

typedef enum {
	ThreadBasicInformation = 0, ThreadTimes = 1, ThreadPriority = 2, ThreadBasePriority = 3, ThreadAffinityMask = 4,
	ThreadImpersonationToken = 5, ThreadQuerySetWin32StartAddress = 9, ThreadZeroTlsCell = 10,
	ThreadAmILastThread = 12, ThreadIdealProcessor = 13, ThreadPriorityBoost = 14, ThreadHideFromDebugger = 17,
	ThreadIsTerminated = 20, ThreadGroupInformation = 30, ThreadIdealProcessorEx = 33, ThreadNameInformation = 38
} THREADINFOCLASS;

typedef struct {
	NTSTATUS ExitStatus;
	PVOID TebBaseAddress;
	CLIENT_ID ClientId;
	ULONG_PTR AffinityMask;
	LONG Priority, BasePriority;
} THREAD_BASIC_INFORMATION;

typedef enum {
	FileDirectoryInformation = 1, FileFullDirectoryInformation = 2, FileBothDirectoryInformation = 3,
	FileBasicInformation = 4, FileStandardInformation = 5, FileInternalInformation = 6, FileEaInformation = 7,
	FileAccessInformation = 8, FileNameInformation = 9, FileRenameInformation = 10, FileLinkInformation = 11,
	FileNamesInformation = 12, FileDispositionInformation = 13, FilePositionInformation = 14,
	FileModeInformation = 16, FileAlignmentInformation = 17, FileAllInformation = 18, FileAllocationInformation = 19,
	FileEndOfFileInformation = 20, FileAlternateNameInformation = 21, FileStreamInformation = 22,
	FilePipeInformation = 23, FilePipeLocalInformation = 24, FileCompletionInformation = 30,
	FileNetworkOpenInformation = 34, FileAttributeTagInformation = 35, FileIdBothDirectoryInformation = 37,
	FileIdFullDirectoryInformation = 38, FileIoCompletionNotificationInformation = 41,
	FileNormalizedNameInformation = 48, FileIdInformation = 59, FileIdExtdDirectoryInformation = 60,
	FileDispositionInformationEx = 64, FileRenameInformationEx = 65
} FILE_INFORMATION_CLASS;

typedef struct { LARGE_INTEGER CreationTime, LastAccessTime, LastWriteTime, ChangeTime; ULONG FileAttributes; } FILE_BASIC_INFORMATION;
typedef struct { LARGE_INTEGER AllocationSize, EndOfFile; ULONG NumberOfLinks; BOOLEAN DeletePending, Directory; } FILE_STANDARD_INFORMATION;
typedef struct { LARGE_INTEGER IndexNumber; } FILE_INTERNAL_INFORMATION;
typedef struct { ULONG EaSize; } FILE_EA_INFORMATION;
typedef struct { ACCESS_MASK AccessFlags; } FILE_ACCESS_INFORMATION;
typedef struct { ULONG FileNameLength; WCHAR FileName[1]; } FILE_NAME_INFORMATION;
typedef struct { LARGE_INTEGER CurrentByteOffset; } FILE_POSITION_INFORMATION;
typedef struct { ULONG Mode; } FILE_MODE_INFORMATION;
typedef struct { ULONG AlignmentRequirement; } FILE_ALIGNMENT_INFORMATION;
typedef struct { LARGE_INTEGER EndOfFile; } FILE_END_OF_FILE_INFORMATION;
typedef struct { LARGE_INTEGER AllocationSize; } FILE_ALLOCATION_INFORMATION;
typedef struct { BOOLEAN DeleteFile; } FILE_DISPOSITION_INFORMATION;
typedef struct { ULONG Flags; } FILE_DISPOSITION_INFORMATION_EX;
typedef struct { union { BOOLEAN ReplaceIfExists; ULONG Flags; }; HANDLE RootDirectory; ULONG FileNameLength; WCHAR FileName[1]; } FILE_RENAME_INFORMATION, FILE_LINK_INFORMATION;
typedef struct { LARGE_INTEGER CreationTime, LastAccessTime, LastWriteTime, ChangeTime, AllocationSize, EndOfFile; ULONG FileAttributes; } FILE_NETWORK_OPEN_INFORMATION;
typedef struct { ULONG FileAttributes, ReparseTag; } FILE_ATTRIBUTE_TAG_INFORMATION;
typedef struct { ULONG NextEntryOffset, StreamNameLength; LARGE_INTEGER StreamSize, StreamAllocationSize; WCHAR StreamName[1]; } FILE_STREAM_INFORMATION;
typedef struct { ULONG ReadMode, CompletionMode; } FILE_PIPE_INFORMATION;
typedef struct { ULONG NamedPipeType, NamedPipeConfiguration, MaximumInstances, CurrentInstances, InboundQuota, ReadDataAvailable, OutboundQuota, WriteQuotaAvailable, NamedPipeState, NamedPipeEnd; } FILE_PIPE_LOCAL_INFORMATION;
typedef struct { HANDLE Port; PVOID Key; } FILE_COMPLETION_INFORMATION;
typedef struct { ULONG Flags; } FILE_IO_COMPLETION_NOTIFICATION_INFORMATION;
typedef struct { ULONGLONG VolumeSerialNumber; UCHAR FileId[16]; } FILE_ID_INFORMATION;
typedef struct {
	FILE_BASIC_INFORMATION BasicInformation;
	FILE_STANDARD_INFORMATION StandardInformation;
	FILE_INTERNAL_INFORMATION InternalInformation;
	FILE_EA_INFORMATION EaInformation;
	FILE_ACCESS_INFORMATION AccessInformation;
	FILE_POSITION_INFORMATION PositionInformation;
	FILE_MODE_INFORMATION ModeInformation;
	FILE_ALIGNMENT_INFORMATION AlignmentInformation;
	FILE_NAME_INFORMATION NameInformation;
} FILE_ALL_INFORMATION;

#define NT_DIR_HEAD ULONG NextEntryOffset, FileIndex; \
	LARGE_INTEGER CreationTime, LastAccessTime, LastWriteTime, ChangeTime, EndOfFile, AllocationSize; \
	ULONG FileAttributes, FileNameLength
typedef struct { NT_DIR_HEAD; WCHAR FileName[1]; } FILE_DIRECTORY_INFORMATION;
typedef struct { NT_DIR_HEAD; ULONG EaSize; WCHAR FileName[1]; } FILE_FULL_DIR_INFORMATION;
typedef struct { NT_DIR_HEAD; ULONG EaSize; CCHAR ShortNameLength; WCHAR ShortName[12]; WCHAR FileName[1]; } FILE_BOTH_DIR_INFORMATION;
typedef struct { NT_DIR_HEAD; ULONG EaSize; LARGE_INTEGER FileId; WCHAR FileName[1]; } FILE_ID_FULL_DIR_INFORMATION;
typedef struct { NT_DIR_HEAD; ULONG EaSize; CCHAR ShortNameLength; WCHAR ShortName[12]; LARGE_INTEGER FileId; WCHAR FileName[1]; } FILE_ID_BOTH_DIR_INFORMATION;
typedef struct { ULONG NextEntryOffset, FileIndex, FileNameLength; WCHAR FileName[1]; } FILE_NAMES_INFORMATION;

typedef enum { FileFsVolumeInformation = 1, FileFsLabelInformation, FileFsSizeInformation, FileFsDeviceInformation,
	FileFsAttributeInformation, FileFsControlInformation, FileFsFullSizeInformation, FileFsObjectIdInformation } FS_INFORMATION_CLASS;
typedef struct { LARGE_INTEGER VolumeCreationTime; ULONG VolumeSerialNumber, VolumeLabelLength; BOOLEAN SupportsObjects; WCHAR VolumeLabel[1]; } FILE_FS_VOLUME_INFORMATION;
typedef struct { LARGE_INTEGER TotalAllocationUnits, AvailableAllocationUnits; ULONG SectorsPerAllocationUnit, BytesPerSector; } FILE_FS_SIZE_INFORMATION;
typedef struct { LARGE_INTEGER TotalAllocationUnits, CallerAvailableAllocationUnits, ActualAvailableAllocationUnits; ULONG SectorsPerAllocationUnit, BytesPerSector; } FILE_FS_FULL_SIZE_INFORMATION;
typedef struct { ULONG DeviceType, Characteristics; } FILE_FS_DEVICE_INFORMATION;
typedef struct { ULONG FileSystemAttributes; LONG MaximumComponentNameLength; ULONG FileSystemNameLength; WCHAR FileSystemName[1]; } FILE_FS_ATTRIBUTE_INFORMATION;

/* NtCreateFile */
#define FILE_USE_FILE_POINTER_POSITION  0xfffffffe
#define FILE_WRITE_TO_END_OF_FILE       0xffffffff
/* what NtCreateFile did, in Information */
#define FILE_SUPERSEDED_                0
#define FILE_OPENED_                    1
#define FILE_CREATED_                   2
#define FILE_OVERWRITTEN_               3

#define FILE_DEVICE_CONSOLE_            0x50
#define FILE_DEVICE_NAMED_PIPE_         0x11
#define FILE_DEVICE_DISK_               0x07
#define FILE_DEVICE_NULL_               0x15

typedef enum { ObjectBasicInformation = 0, ObjectNameInformation = 1, ObjectTypeInformation = 2, ObjectHandleFlagInformation = 4 } OBJECT_INFORMATION_CLASS;
typedef struct { ULONG Attributes; ACCESS_MASK GrantedAccess; ULONG HandleCount, PointerCount, Reserved[10]; } OBJECT_BASIC_INFORMATION;
typedef struct { UNICODE_STRING Name; } OBJECT_NAME_INFORMATION;
typedef struct { BOOLEAN Inherit, ProtectFromClose; } OBJECT_HANDLE_FLAG_INFORMATION;

typedef struct _FILE_IO_COMPLETION_INFORMATION { PVOID KeyContext, ApcContext; IO_STATUS_BLOCK IoStatusBlock; } FILE_IO_COMPLETION_INFORMATION;

/* ---- kernel calls (stubs in ntdll/stubs.S) ----------------------------- */

#ifdef RX_NTDLL
#define NTX
#else
#define NTX __declspec(dllimport)
#endif

NTX NTSTATUS NTAPI NtClose(HANDLE);
NTX NTSTATUS NTAPI NtDuplicateObject(HANDLE, HANDLE, HANDLE, PHANDLE, ACCESS_MASK, ULONG, ULONG);
NTX NTSTATUS NTAPI NtQueryObject(HANDLE, OBJECT_INFORMATION_CLASS, PVOID, ULONG, PULONG);
NTX NTSTATUS NTAPI NtSetInformationObject(HANDLE, OBJECT_INFORMATION_CLASS, PVOID, ULONG);
NTX NTSTATUS NTAPI NtWaitForSingleObject(HANDLE, BOOLEAN, PLARGE_INTEGER);
NTX NTSTATUS NTAPI NtWaitForMultipleObjects(ULONG, const HANDLE *, WAIT_TYPE, BOOLEAN, PLARGE_INTEGER);
NTX NTSTATUS NTAPI NtSignalAndWaitForSingleObject(HANDLE, HANDLE, BOOLEAN, PLARGE_INTEGER);
NTX NTSTATUS NTAPI NtDelayExecution(BOOLEAN, const LARGE_INTEGER *);
NTX NTSTATUS NTAPI NtYieldExecution(void);
NTX NTSTATUS NTAPI NtCreateEvent(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, EVENT_TYPE, BOOLEAN);
NTX NTSTATUS NTAPI NtOpenEvent(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES);
NTX NTSTATUS NTAPI NtSetEvent(HANDLE, PLONG);
NTX NTSTATUS NTAPI NtResetEvent(HANDLE, PLONG);
NTX NTSTATUS NTAPI NtClearEvent(HANDLE);
NTX NTSTATUS NTAPI NtPulseEvent(HANDLE, PLONG);
NTX NTSTATUS NTAPI NtQueryEvent(HANDLE, ULONG, PVOID, ULONG, PULONG);
NTX NTSTATUS NTAPI NtCreateMutant(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, BOOLEAN);
NTX NTSTATUS NTAPI NtOpenMutant(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES);
NTX NTSTATUS NTAPI NtReleaseMutant(HANDLE, PLONG);
NTX NTSTATUS NTAPI NtQueryMutant(HANDLE, ULONG, PVOID, ULONG, PULONG);
NTX NTSTATUS NTAPI NtCreateSemaphore(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, LONG, LONG);
NTX NTSTATUS NTAPI NtOpenSemaphore(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES);
NTX NTSTATUS NTAPI NtReleaseSemaphore(HANDLE, LONG, PLONG);
NTX NTSTATUS NTAPI NtQuerySemaphore(HANDLE, ULONG, PVOID, ULONG, PULONG);
NTX NTSTATUS NTAPI NtCreateTimer(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, TIMER_TYPE);
NTX NTSTATUS NTAPI NtOpenTimer(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES);
NTX NTSTATUS NTAPI NtSetTimer(HANDLE, PLARGE_INTEGER, PVOID, PVOID, BOOLEAN, LONG, PBOOLEAN);
NTX NTSTATUS NTAPI NtCancelTimer(HANDLE, PBOOLEAN);
NTX NTSTATUS NTAPI NtQueryTimer(HANDLE, ULONG, PVOID, ULONG, PULONG);
NTX NTSTATUS NTAPI NtWaitForAlertByThreadId(PVOID, PLARGE_INTEGER);
NTX NTSTATUS NTAPI NtAlertThreadByThreadId(HANDLE);
NTX NTSTATUS NTAPI NtAlertThread(HANDLE);
NTX NTSTATUS NTAPI NtTestAlert(void);
NTX NTSTATUS NTAPI NtCreateIoCompletion(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, ULONG);
NTX NTSTATUS NTAPI NtSetIoCompletion(HANDLE, PVOID, PVOID, NTSTATUS, ULONG_PTR);
NTX NTSTATUS NTAPI NtRemoveIoCompletion(HANDLE, PVOID *, PVOID *, PIO_STATUS_BLOCK, PLARGE_INTEGER);
NTX NTSTATUS NTAPI NtRemoveIoCompletionEx(HANDLE, FILE_IO_COMPLETION_INFORMATION *, ULONG, PULONG, PLARGE_INTEGER, BOOLEAN);
NTX NTSTATUS NTAPI NtAllocateVirtualMemory(HANDLE, PVOID *, ULONG_PTR, PSIZE_T, ULONG, ULONG);
NTX NTSTATUS NTAPI NtFreeVirtualMemory(HANDLE, PVOID *, PSIZE_T, ULONG);
NTX NTSTATUS NTAPI NtProtectVirtualMemory(HANDLE, PVOID *, PSIZE_T, ULONG, PULONG);
NTX NTSTATUS NTAPI NtQueryVirtualMemory(HANDLE, LPCVOID, MEMORY_INFORMATION_CLASS, PVOID, SIZE_T, PSIZE_T);
NTX NTSTATUS NTAPI NtReadVirtualMemory(HANDLE, LPCVOID, PVOID, SIZE_T, PSIZE_T);
NTX NTSTATUS NTAPI NtWriteVirtualMemory(HANDLE, PVOID, LPCVOID, SIZE_T, PSIZE_T);
NTX NTSTATUS NTAPI NtFlushInstructionCache(HANDLE, LPCVOID, SIZE_T);
NTX VOID NTAPI NtFlushProcessWriteBuffers(void);
NTX NTSTATUS NTAPI NtLockVirtualMemory(HANDLE, PVOID *, PSIZE_T, ULONG);
NTX NTSTATUS NTAPI NtUnlockVirtualMemory(HANDLE, PVOID *, PSIZE_T, ULONG);
NTX NTSTATUS NTAPI NtGetWriteWatch(HANDLE, ULONG, PVOID, SIZE_T, PVOID *, PULONG_PTR, PULONG);
NTX NTSTATUS NTAPI NtResetWriteWatch(HANDLE, PVOID, SIZE_T);
NTX NTSTATUS NTAPI NtCreateSection(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PLARGE_INTEGER, ULONG, ULONG, HANDLE);
NTX NTSTATUS NTAPI NtOpenSection(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES);
NTX NTSTATUS NTAPI NtMapViewOfSection(HANDLE, HANDLE, PVOID *, ULONG_PTR, SIZE_T, PLARGE_INTEGER, PSIZE_T, SECTION_INHERIT, ULONG, ULONG);
NTX NTSTATUS NTAPI NtUnmapViewOfSection(HANDLE, PVOID);
NTX NTSTATUS NTAPI NtQuerySection(HANDLE, ULONG, PVOID, SIZE_T, PSIZE_T);
NTX NTSTATUS NTAPI NtFlushVirtualMemory(HANDLE, LPCVOID *, PSIZE_T, PIO_STATUS_BLOCK);
NTX NTSTATUS NTAPI NtOpenThread(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, CLIENT_ID *);
NTX NTSTATUS NTAPI NtTerminateThread(HANDLE, NTSTATUS);
NTX NTSTATUS NTAPI NtSuspendThread(HANDLE, PULONG);
NTX NTSTATUS NTAPI NtResumeThread(HANDLE, PULONG);
NTX NTSTATUS NTAPI NtGetContextThread(HANDLE, PCONTEXT);
NTX NTSTATUS NTAPI NtSetContextThread(HANDLE, const CONTEXT *);
NTX NTSTATUS NTAPI NtQueryInformationThread(HANDLE, THREADINFOCLASS, PVOID, ULONG, PULONG);
NTX NTSTATUS NTAPI NtSetInformationThread(HANDLE, THREADINFOCLASS, PVOID, ULONG);
NTX NTSTATUS NTAPI NtQueueApcThread(HANDLE, PPS_APC_ROUTINE, PVOID, PVOID, PVOID);
NTX NTSTATUS NTAPI NtContinue(PCONTEXT, BOOLEAN);
NTX NTSTATUS NTAPI NtRaiseException(PEXCEPTION_RECORD, PCONTEXT, BOOLEAN);
NTX NTSTATUS NTAPI NtOpenProcess(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, CLIENT_ID *);
NTX NTSTATUS NTAPI NtTerminateProcess(HANDLE, NTSTATUS);
NTX NTSTATUS NTAPI NtQueryInformationProcess(HANDLE, PROCESSINFOCLASS, PVOID, ULONG, PULONG);
NTX NTSTATUS NTAPI NtSetInformationProcess(HANDLE, PROCESSINFOCLASS, PVOID, ULONG);
NTX NTSTATUS NTAPI NtCreateFile(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
NTX NTSTATUS NTAPI NtOpenFile(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, ULONG, ULONG);
NTX NTSTATUS NTAPI NtReadFile(HANDLE, HANDLE, PIO_APC_ROUTINE, PVOID, PIO_STATUS_BLOCK, PVOID, ULONG, PLARGE_INTEGER, PULONG);
NTX NTSTATUS NTAPI NtWriteFile(HANDLE, HANDLE, PIO_APC_ROUTINE, PVOID, PIO_STATUS_BLOCK, LPCVOID, ULONG, PLARGE_INTEGER, PULONG);
NTX NTSTATUS NTAPI NtQueryInformationFile(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS);
NTX NTSTATUS NTAPI NtSetInformationFile(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS);
NTX NTSTATUS NTAPI NtQueryDirectoryFile(HANDLE, HANDLE, PIO_APC_ROUTINE, PVOID, PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS, BOOLEAN, PUNICODE_STRING, BOOLEAN);
NTX NTSTATUS NTAPI NtQueryAttributesFile(POBJECT_ATTRIBUTES, FILE_BASIC_INFORMATION *);
NTX NTSTATUS NTAPI NtQueryFullAttributesFile(POBJECT_ATTRIBUTES, FILE_NETWORK_OPEN_INFORMATION *);
NTX NTSTATUS NTAPI NtQueryVolumeInformationFile(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, FS_INFORMATION_CLASS);
NTX NTSTATUS NTAPI NtFlushBuffersFile(HANDLE, PIO_STATUS_BLOCK);
NTX NTSTATUS NTAPI NtLockFile(HANDLE, HANDLE, PIO_APC_ROUTINE, PVOID, PIO_STATUS_BLOCK, PLARGE_INTEGER, PLARGE_INTEGER, ULONG, BOOLEAN, BOOLEAN);
NTX NTSTATUS NTAPI NtUnlockFile(HANDLE, PIO_STATUS_BLOCK, PLARGE_INTEGER, PLARGE_INTEGER, ULONG);
NTX NTSTATUS NTAPI NtCancelIoFileEx(HANDLE, PIO_STATUS_BLOCK, PIO_STATUS_BLOCK);
NTX NTSTATUS NTAPI NtDeleteFile(POBJECT_ATTRIBUTES);
NTX NTSTATUS NTAPI NtCreateNamedPipeFile(PHANDLE, ULONG, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, ULONG, ULONG, ULONG, ULONG, ULONG, ULONG, ULONG, ULONG, ULONG, PLARGE_INTEGER);
NTX NTSTATUS NTAPI NtFsControlFile(HANDLE, HANDLE, PIO_APC_ROUTINE, PVOID, PIO_STATUS_BLOCK, ULONG, PVOID, ULONG, PVOID, ULONG);
NTX NTSTATUS NTAPI NtDeviceIoControlFile(HANDLE, HANDLE, PIO_APC_ROUTINE, PVOID, PIO_STATUS_BLOCK, ULONG, PVOID, ULONG, PVOID, ULONG);
NTX NTSTATUS NTAPI NtQuerySystemTime(PLARGE_INTEGER);
NTX NTSTATUS NTAPI NtQueryPerformanceCounter(PLARGE_INTEGER, PLARGE_INTEGER);

/* ---- Rtl, Ldr (ntdll) --------------------------------------------------- */

NTX VOID NTAPI RtlInitUnicodeString(PUNICODE_STRING, PCWSTR);
NTX NTSTATUS NTAPI RtlInitUnicodeStringEx(PUNICODE_STRING, PCWSTR);
NTX VOID NTAPI RtlInitAnsiString(PANSI_STRING, PCSTR);
NTX NTSTATUS NTAPI RtlAnsiStringToUnicodeString(PUNICODE_STRING, PCANSI_STRING, BOOLEAN);
NTX NTSTATUS NTAPI RtlUnicodeStringToAnsiString(PANSI_STRING, PCUNICODE_STRING, BOOLEAN);
NTX VOID NTAPI RtlFreeUnicodeString(PUNICODE_STRING);
NTX VOID NTAPI RtlFreeAnsiString(PANSI_STRING);
NTX LONG NTAPI RtlCompareUnicodeString(PCUNICODE_STRING, PCUNICODE_STRING, BOOLEAN);
NTX LONG NTAPI RtlCompareUnicodeStrings(PCWCH, SIZE_T, PCWCH, SIZE_T, BOOLEAN);
NTX BOOLEAN NTAPI RtlEqualUnicodeString(PCUNICODE_STRING, PCUNICODE_STRING, BOOLEAN);
NTX WCHAR NTAPI RtlUpcaseUnicodeChar(WCHAR);
NTX WCHAR NTAPI RtlDowncaseUnicodeChar(WCHAR);
NTX NTSTATUS NTAPI RtlMultiByteToUnicodeN(PWSTR, ULONG, PULONG, PCCH, ULONG);
NTX NTSTATUS NTAPI RtlUnicodeToMultiByteN(PCHAR, ULONG, PULONG, PCWCH, ULONG);
NTX NTSTATUS NTAPI RtlUTF8ToUnicodeN(PWSTR, ULONG, PULONG, PCCH, ULONG);
NTX NTSTATUS NTAPI RtlUnicodeToUTF8N(PCHAR, ULONG, PULONG, PCWCH, ULONG);
NTX ULONG NTAPI RtlNtStatusToDosError(NTSTATUS);
NTX PVOID NTAPI RtlCreateHeap(ULONG, PVOID, SIZE_T, SIZE_T, PVOID, PVOID);
NTX PVOID NTAPI RtlDestroyHeap(PVOID);
NTX PVOID NTAPI RtlAllocateHeap(PVOID, ULONG, SIZE_T);
NTX PVOID NTAPI RtlReAllocateHeap(PVOID, ULONG, PVOID, SIZE_T);
NTX BOOLEAN NTAPI RtlFreeHeap(PVOID, ULONG, PVOID);
NTX SIZE_T NTAPI RtlSizeHeap(PVOID, ULONG, PVOID);
NTX BOOLEAN NTAPI RtlValidateHeap(PVOID, ULONG, PVOID);
NTX PIMAGE_NT_HEADERS NTAPI RtlImageNtHeader(PVOID);
NTX PVOID NTAPI RtlImageDirectoryEntryToData(PVOID, BOOLEAN, USHORT, PULONG);
NTX NTSTATUS NTAPI LdrLoadDll(PCWSTR, PULONG, PCUNICODE_STRING, PHANDLE);
NTX NTSTATUS NTAPI LdrUnloadDll(PVOID);
NTX NTSTATUS NTAPI LdrGetDllHandle(PCWSTR, PULONG, PCUNICODE_STRING, PHANDLE);
NTX NTSTATUS NTAPI LdrGetDllHandleEx(ULONG, PCWSTR, PULONG, PCUNICODE_STRING, PHANDLE);
NTX NTSTATUS NTAPI LdrGetProcedureAddress(PVOID, const ANSI_STRING *, ULONG, PVOID *);
NTX NTSTATUS NTAPI LdrFindEntryForAddress(PVOID, PLDR_DATA_TABLE_ENTRY *);
NTX NTSTATUS NTAPI LdrFindResource_U(PVOID, const ULONG_PTR *, ULONG, PIMAGE_RESOURCE_DATA_ENTRY *);
NTX NTSTATUS NTAPI LdrFindResourceDirectory_U(PVOID, const ULONG_PTR *, ULONG, PVOID *);
NTX NTSTATUS NTAPI LdrAccessResource(PVOID, PIMAGE_RESOURCE_DATA_ENTRY, PVOID *, PULONG);
NTX NTSTATUS NTAPI LdrDisableThreadCalloutsForDll(PVOID);
NTX NTSTATUS NTAPI LdrAddRefDll(ULONG, PVOID);
NTX NTSTATUS NTAPI LdrLockLoaderLock(ULONG, PULONG, PULONG_PTR);
NTX NTSTATUS NTAPI LdrUnlockLoaderLock(ULONG, ULONG_PTR);
NTX VOID NTAPI LdrShutdownProcess(void);
NTX VOID NTAPI LdrShutdownThread(void);
NTX VOID NTAPI RtlExitUserThread(NTSTATUS) __attribute__((noreturn));
NTX VOID NTAPI RtlExitUserProcess(NTSTATUS) __attribute__((noreturn));
NTX NTSTATUS NTAPI RtlCreateUserThread(HANDLE, PVOID, BOOLEAN, ULONG, SIZE_T, SIZE_T, PVOID, PVOID, PHANDLE, PCLIENT_ID);
NTX NTSTATUS NTAPI NtCreateThreadEx(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, HANDLE, PVOID, PVOID, ULONG, SIZE_T, SIZE_T, SIZE_T, PVOID);
NTX NTSTATUS NTAPI RtlDosPathNameToNtPathName_U_WithStatus(PCWSTR, PUNICODE_STRING, PWSTR *, PVOID);
NTX ULONG NTAPI RtlGetFullPathName_U(PCWSTR, ULONG, PWSTR, PWSTR *);
NTX ULONG NTAPI RtlGetCurrentDirectory_U(ULONG, PWSTR);
NTX NTSTATUS NTAPI RtlSetCurrentDirectory_U(PCUNICODE_STRING);
NTX ULONG NTAPI RtlDetermineDosPathNameType_U(PCWSTR);
NTX NTSTATUS NTAPI RtlQueryEnvironmentVariable_U(PWSTR, PCUNICODE_STRING, PUNICODE_STRING);
NTX NTSTATUS NTAPI RtlSetEnvironmentVariable(PWSTR *, PCUNICODE_STRING, PCUNICODE_STRING);
NTX NTSTATUS NTAPI RtlExpandEnvironmentStrings_U(PWSTR, PCUNICODE_STRING, PUNICODE_STRING, PULONG);
NTX VOID NTAPI RtlRaiseStatus(NTSTATUS);
NTX NTSTATUS NTAPI RtlWaitOnAddress(const volatile void *, PVOID, SIZE_T, const LARGE_INTEGER *);
NTX VOID NTAPI RtlWakeAddressAll(PVOID);
NTX VOID NTAPI RtlWakeAddressSingle(PVOID);
NTX VOID NTAPI RtlAcquirePebLock(void);
NTX VOID NTAPI RtlReleasePebLock(void);
NTX NTSTATUS NTAPI RtlFindMessage(PVOID, ULONG, ULONG, ULONG, const MESSAGE_RESOURCE_ENTRY **);
NTX NTSTATUS NTAPI NtQuerySystemInformation(ULONG, PVOID, ULONG, PULONG);
NTX NTSTATUS NTAPI NtSetSystemInformation(ULONG, PVOID, ULONG);
NTX LONG NTAPI RtlFlsAlloc(PFLS_CALLBACK_FUNCTION, PULONG);
NTX NTSTATUS NTAPI RtlFlsFree(ULONG);
NTX NTSTATUS NTAPI RtlFlsGetValue(ULONG, PVOID *);
NTX NTSTATUS NTAPI RtlFlsSetValue(ULONG, PVOID);
NTX ULONG NTAPI RtlRandomEx(PULONG);
NTX NTSTATUS NTAPI RtlGetVersion(PRTL_OSVERSIONINFOW);

#endif
