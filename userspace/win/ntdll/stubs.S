/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * stubs.S: one stub per Windows system call of the Ranix kernel. The numbers are
 * ours (win ABI, 0x4E540000 + n). Each stub has 32 bytes: the Linux stand-in
 * turns the syscall instruction into a jump through the bytes behind it.
 */
	.intel_syntax noprefix
	.text

#ifdef __x86_64__
.macro STUB name, nr, words
	.p2align 5
	.globl	\name
	.def	\name; .scl 2; .type 32; .endef
\name:
	.byte	0x4c, 0x8b, 0xd1        /* mov r10, rcx, in the encoding of the Windows stubs */
	mov	eax, 0x4E540000 + \nr
	syscall
	ret
	.section .drectve, "yn"
	.ascii	" -export:\name"
	.text
.endm

.macro BOTH name, nr, words
	STUB	Nt\name, \nr, \words
	.globl	Zw\name
	.set	Zw\name, Nt\name
	.section .drectve, "yn"
	.ascii	" -export:Zw\name"
	.text
.endm
#else
/* 32-bit code: through the gate of winstart (standin/wow.c), which finds the arguments on the stack */
.altmacro
.macro STUB name, nr, words
	STUB_	name, nr, %(4 * words)
.endm

.macro BOTH name, nr, words
	STUB_	Nt&name, nr, %(4 * words)
	ALIAS_	Zw&name, Nt&name, %(4 * words)
.endm

.macro EXPORT_ name
	.globl	_&name
	.section .drectve, "yn"
	.ascii	" -export:&name"
	.text
.endm

.macro STUB_ name, nr, bytes
	EXPORT_	name&@&bytes
_&name&@&bytes:
	mov	eax, 0x4E540000 + nr
	call	fs:[0xC0]
	ret	bytes
.endm

.macro ALIAS_ name, to, bytes
	EXPORT_	name&@&bytes
	.set	_&name&@&bytes, _&to&@&bytes
.endm
#endif

	STUB	NtRtxVersion, 0x000, 0
	BOTH	Close, 0x001, 1
	BOTH	DuplicateObject, 0x002, 7
	BOTH	QueryObject, 0x003, 5
	BOTH	SetInformationObject, 0x004, 4
	BOTH	WaitForSingleObject, 0x005, 3
	BOTH	WaitForMultipleObjects, 0x006, 5
	BOTH	SignalAndWaitForSingleObject, 0x007, 4
	BOTH	DelayExecution, 0x008, 2
	BOTH	YieldExecution, 0x009, 0
	BOTH	CreateEvent, 0x010, 5
	BOTH	OpenEvent, 0x011, 3
	BOTH	SetEvent, 0x012, 2
	BOTH	ResetEvent, 0x013, 2
	BOTH	ClearEvent, 0x014, 1
	BOTH	PulseEvent, 0x015, 2
	BOTH	QueryEvent, 0x016, 5
	BOTH	CreateMutant, 0x018, 4
	BOTH	OpenMutant, 0x019, 3
	BOTH	ReleaseMutant, 0x01A, 2
	BOTH	QueryMutant, 0x01B, 5
	BOTH	CreateSemaphore, 0x01C, 5
	BOTH	OpenSemaphore, 0x01D, 3
	BOTH	ReleaseSemaphore, 0x01E, 3
	BOTH	QuerySemaphore, 0x01F, 5
	BOTH	CreateTimer, 0x020, 4
	BOTH	OpenTimer, 0x021, 3
	BOTH	SetTimer, 0x022, 7
	BOTH	CancelTimer, 0x023, 2
	BOTH	QueryTimer, 0x024, 5
	BOTH	WaitForAlertByThreadId, 0x028, 2
	BOTH	AlertThreadByThreadId, 0x029, 1
	BOTH	AlertThread, 0x02A, 1
	BOTH	TestAlert, 0x02B, 0
	BOTH	CreateIoCompletion, 0x030, 4
	BOTH	SetIoCompletion, 0x031, 5
	BOTH	RemoveIoCompletion, 0x032, 5
	BOTH	RemoveIoCompletionEx, 0x033, 6
	BOTH	AllocateVirtualMemory, 0x040, 6
	BOTH	FreeVirtualMemory, 0x041, 4
	BOTH	ProtectVirtualMemory, 0x042, 5
	BOTH	QueryVirtualMemory, 0x043, 6
	BOTH	ReadVirtualMemory, 0x044, 5
	BOTH	WriteVirtualMemory, 0x045, 5
	BOTH	FlushInstructionCache, 0x046, 3
	BOTH	FlushProcessWriteBuffers, 0x047, 0
	BOTH	LockVirtualMemory, 0x048, 4
	BOTH	UnlockVirtualMemory, 0x049, 4
	BOTH	GetWriteWatch, 0x04A, 7
	BOTH	ResetWriteWatch, 0x04B, 3
	BOTH	CreateSection, 0x050, 7
	BOTH	OpenSection, 0x051, 3
	BOTH	MapViewOfSection, 0x052, 10
	BOTH	UnmapViewOfSection, 0x053, 2
	BOTH	QuerySection, 0x054, 5
	BOTH	FlushVirtualMemory, 0x055, 4
	STUB	RtxCreateThreadRaw, 0x060, 11
	BOTH	OpenThread, 0x061, 4
	BOTH	TerminateThread, 0x062, 2
	BOTH	SuspendThread, 0x063, 2
	BOTH	ResumeThread, 0x064, 2
	BOTH	GetContextThread, 0x065, 2
	BOTH	SetContextThread, 0x066, 2
	BOTH	QueryInformationThread, 0x067, 5
	BOTH	SetInformationThread, 0x068, 4
	BOTH	QueueApcThread, 0x069, 5
	BOTH	Continue, 0x06A, 2
	BOTH	RaiseException, 0x06B, 3
	STUB	NtRtxAttachThread, 0x06C, 1
	STUB	NtRtxDetachThread, 0x06D, 1
	STUB	NtRtxSetUnixTls, 0x06E, 3
	STUB	NtRtxCreateProcess, 0x070, 2
	BOTH	OpenProcess, 0x071, 4
	BOTH	TerminateProcess, 0x072, 2
	BOTH	QueryInformationProcess, 0x073, 5
	BOTH	SetInformationProcess, 0x074, 4
	BOTH	CreateFile, 0x080, 11
	BOTH	OpenFile, 0x081, 6
	BOTH	ReadFile, 0x082, 9
	BOTH	WriteFile, 0x083, 9
	BOTH	QueryInformationFile, 0x084, 5
	BOTH	SetInformationFile, 0x085, 5
	BOTH	QueryDirectoryFile, 0x086, 11
	BOTH	QueryAttributesFile, 0x087, 2
	BOTH	QueryFullAttributesFile, 0x088, 2
	BOTH	QueryVolumeInformationFile, 0x089, 5
	BOTH	FlushBuffersFile, 0x08A, 2
	BOTH	LockFile, 0x08B, 10
	BOTH	UnlockFile, 0x08C, 5
	BOTH	CancelIoFileEx, 0x08D, 3
	BOTH	DeleteFile, 0x08E, 1
	BOTH	CreateNamedPipeFile, 0x08F, 14
	BOTH	FsControlFile, 0x090, 10
	BOTH	DeviceIoControlFile, 0x091, 10
	BOTH	QuerySystemTime, 0x0A0, 1
	BOTH	QueryPerformanceCounter, 0x0A1, 2
	STUB	NtRtxFdToHandle, 0x0F0, 4
	STUB	NtRtxHandleToFd, 0x0F1, 3
	STUB	NtRtxSetDrive, 0x0F2, 2
	STUB	NtRtxUnixPath, 0x0F3, 3
	STUB	NtRtxSignal, 0x0F4, 3
