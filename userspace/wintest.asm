; wintest.asm — Minimal PE32+ (64-bit) test executable for OcarinaOs.
;
; Assembled with: nasm -f bin -o wintest.exe wintest.asm
;
; This binary calls two NT syscalls directly (no ntdll, no imports):
;   NtWriteFile (0x0008)      — write a message to the serial console
;   NtTerminateProcess (0x2C) — exit cleanly
;
; NT x64 syscall calling convention:
;   rax = syscall number
;   r10 = arg1  (caller puts arg1 in rcx, ntdll stub moves it: "mov r10, rcx")
;   rdx = arg2
;   r8  = arg3
;   r9  = arg4
;   syscall instruction
;
; OcarinaOs Phase-4 simplified NtWriteFile mapping (kernel side):
;   NT arg1 (r10) = FileHandle
;   NT arg2 (rdx) = Buffer virtual address
;   NT arg3 (r8)  = Length in bytes
;
; STD_OUTPUT_HANDLE = (DWORD)(-11) = 0xFFFFFFF5
;   In 64-bit code "mov r10d, 0xFFFFFFF5" zero-extends to 0x00000000FFFFFFF5.
;   The kernel defines NT_STDOUT_HANDLE = (uint64_t)(uint32_t)(-11) = same value.
;
; GetCurrentProcess() = (HANDLE)(-1) → 0x00000000FFFFFFFF after zero-extension.

bits 64

; ── Layout constants ─────────────────────────────────────────────────────────
; We use SectionAlignment = FileAlignment = 0x200 so the section RVA equals
; the file offset of the code, making the binary very compact (< 2 KB total).

%define IMAGE_BASE   0x400000
%define FILE_ALIGN   0x200
%define SECT_ALIGN   0x200          ; = FILE_ALIGN → no page-padding between sections

org IMAGE_BASE                      ; all labels get their final virtual addresses

; ── DOS Header (64 bytes, offset 0x000) ──────────────────────────────────────
dos_start:
    dw 0x5A4D                       ; e_magic = 'MZ'
    times 58 db 0                   ; unused fields (offsets 0x02–0x3B)
    dd 0x40                         ; e_lfanew: PE header is at file offset 0x40

; ── PE Header (at file offset 0x040) ─────────────────────────────────────────
pe_header:
    dd 0x00004550                   ; Signature 'PE\0\0'

    ; COFF header (20 bytes)
    dw 0x8664                       ; Machine = IMAGE_FILE_MACHINE_AMD64
    dw 1                            ; NumberOfSections = 1
    dd 0                            ; TimeDateStamp
    dd 0                            ; PointerToSymbolTable
    dd 0                            ; NumberOfSymbols
    dw (opt_end - opt_start)        ; SizeOfOptionalHeader = 240
    dw 0x0002                       ; Characteristics = IMAGE_FILE_EXECUTABLE_IMAGE

    ; Optional header PE32+ (240 bytes)
opt_start:
    dw 0x020B                       ; Magic = PE32+
    db 14, 0                        ; Linker version (14.x = MSVC 2015+)
    dd (code_end - code_start)      ; SizeOfCode
    dd 0                            ; SizeOfInitializedData
    dd 0                            ; SizeOfUninitializedData
    dd (_start - IMAGE_BASE)        ; AddressOfEntryPoint (RVA)
    dd (code_start - IMAGE_BASE)    ; BaseOfCode (RVA)
    dq IMAGE_BASE                   ; ImageBase
    dd SECT_ALIGN                   ; SectionAlignment
    dd FILE_ALIGN                   ; FileAlignment
    dw 6, 0                         ; MajorOperatingSystemVersion, Minor (6.0 = Vista)
    dw 0, 0                         ; MajorImageVersion, Minor
    dw 6, 0                         ; MajorSubsystemVersion, Minor
    dd 0                            ; Win32VersionValue (must be 0)
    dd (IMAGE_BASE + 0x600) - IMAGE_BASE  ; SizeOfImage (generous fixed value = 0x600)
    dd FILE_ALIGN                   ; SizeOfHeaders (= one FILE_ALIGN block)
    dd 0                            ; CheckSum
    dw 3                            ; Subsystem = IMAGE_SUBSYSTEM_WINDOWS_CUI
    dw 0                            ; DllCharacteristics
    dq 0x100000                     ; SizeOfStackReserve = 1 MB
    dq 0x1000                       ; SizeOfStackCommit  = 4 KB
    dq 0x100000                     ; SizeOfHeapReserve  = 1 MB
    dq 0x1000                       ; SizeOfHeapCommit   = 4 KB
    dd 0                            ; LoaderFlags
    dd 16                           ; NumberOfRvaAndSizes
    times 16 dq 0                   ; DataDirectory[16] – all zero (no imports)
opt_end:

    ; Section table – one entry for .text (40 bytes)
    db ".text", 0, 0, 0             ; Name (8 bytes, zero-padded)
    dd (code_end - code_start)      ; VirtualSize (exact)
    dd (code_start - IMAGE_BASE)    ; VirtualAddress (RVA = FILE_ALIGN = 0x200)
    dd FILE_ALIGN                   ; SizeOfRawData (one file-aligned block)
    dd (code_start - IMAGE_BASE)    ; PointerToRawData (= RVA, since SECT_ALIGN=FILE_ALIGN)
    dd 0                            ; PointerToRelocations
    dd 0                            ; PointerToLinenumbers
    dw 0                            ; NumberOfRelocations
    dw 0                            ; NumberOfLinenumbers
    dd 0x60000020                   ; Characteristics: CODE|MEM_EXECUTE|MEM_READ

    ; Pad headers to FILE_ALIGN boundary
    times (FILE_ALIGN - ($ - dos_start)) db 0

; ── .text section (file offset FILE_ALIGN = 0x200, VA = IMAGE_BASE + 0x200) ──
code_start:
_start:
    ; NtWriteFile — write message to stdout.
    ; OcarinaOs Phase-4 simplified calling convention:
    ;   r10 = FileHandle (NT arg1)
    ;   rdx = Buffer VA  (NT arg2, remapped from rdx in nt_dispatch)
    ;   r8  = Length     (NT arg3, remapped from r8  in nt_dispatch)
    mov r10d, 0xFFFFFFF5            ; STD_OUTPUT_HANDLE (-11, zero-extended)
    lea rdx, [rel msg]              ; buffer: RIP-relative address of msg label
    mov r8d, msg_len                ; length in bytes
    xor r9d, r9d                    ; arg4 = 0
    mov eax, 0x0008                 ; NtWriteFile syscall number (Windows 10)
    syscall

    ; NtTerminateProcess — exit with status 0.
    ;   r10 = ProcessHandle (-1 = current process, zero-extended)
    ;   rdx = ExitStatus (0 = success)
    mov r10d, 0xFFFFFFFF            ; GetCurrentProcess() = -1, zero-extended
    xor edx, edx                    ; ExitStatus = 0
    mov eax, 0x002C                 ; NtTerminateProcess syscall number (Windows 10)
    syscall

    ; Should never reach here
    ud2

msg:
    db "Hello from Windows userspace!", 13, 10
msg_len equ ($ - msg)

code_end:

    ; Pad .text to FILE_ALIGN boundary
    times (FILE_ALIGN - (($ - code_start) % FILE_ALIGN)) % FILE_ALIGN db 0
