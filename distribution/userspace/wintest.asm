; wintest.asm — PE32+ boot test of the NT personality, no imports (nasm -f bin); checks listed in docs/security.md.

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
    dd (code_padded_end - IMAGE_BASE) ; SizeOfImage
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
    dd (code_padded_end - code_start) ; SizeOfRawData (file-aligned)
    dd (code_start - IMAGE_BASE)    ; PointerToRawData (= RVA, since SECT_ALIGN=FILE_ALIGN)
    dd 0                            ; PointerToRelocations
    dd 0                            ; PointerToLinenumbers
    dw 0                            ; NumberOfRelocations
    dw 0                            ; NumberOfLinenumbers
    dd 0x60000020                   ; Characteristics: CODE|MEM_EXECUTE|MEM_READ

    ; Pad headers to FILE_ALIGN boundary
    times (FILE_ALIGN - ($ - dos_start)) db 0

; ── .text section (file offset FILE_ALIGN = 0x200, VA = IMAGE_BASE + 0x200) ──
%define NT_READ_FILE           0x0006
%define NT_WRITE_FILE          0x0008
%define NT_CLOSE               0x000F
%define NT_TERMINATE_PROCESS   0x002C
%define NT_CREATE_FILE         0x0055
%define NT_UNKNOWN_SERVICE     0x0FFF
%define STATUS_SUCCESS                0
%define STATUS_ACCESS_VIOLATION       0xC0000005
%define STATUS_INVALID_HANDLE         0xC0000008
%define STATUS_INVALID_SYSTEM_SERVICE 0xC000001C
%define STD_OUTPUT_HANDLE      0xFFFFFFF5   ; (DWORD)-11, zero-extended by "mov r10d"
%define CURRENT_PROCESS        0xFFFFFFFF   ; (HANDLE)-1
%define FIRST_HANDLE           4            ; every process numbers its own handles from 4
%define KERNEL_POINTER         -0x80000000  ; 0xFFFFFFFF80000000, the kernel image
%define SECOND_HANDLE          8            ; the race loop's handle, while the first stays open
%define HANDLE_SLOT            0            ; [rsp]: handle written by NtCreateFile
%define READ_SLOT              8            ; [rsp + 8]: bytes read by NtReadFile
%define RACE_HANDLE_SLOT       16           ; [rsp + 16]: the race loop's handle
%define RACE_OFFSET_SLOT       24           ; [rsp + 24]: the race loop's ByteOffset
%define RACE_ITERATIONS        2000
%define RACE_OFFSET_MASK       0x1F8        ; 8-byte reads within the first FILE_ALIGN bytes of .text

; check <status>, <step>: a different status ends the process with the step number as exit status
%macro check 2
    mov r12d, %2
    cmp eax, %1
    jne failed
%endmacro

%macro write_console 2
    mov r10d, STD_OUTPUT_HANDLE
    lea rdx, [rel %1]
    mov r8d, %2
    xor r9d, r9d
    mov eax, NT_WRITE_FILE
    syscall
%endmacro

code_start:
_start:
    sub rsp, 32
    write_console hello, hello_length
    check STATUS_SUCCESS, 1

    ; kernel memory never reaches the console
    mov r10d, STD_OUTPUT_HANDLE
    mov rdx, KERNEL_POINTER
    mov r8d, 16
    xor r9d, r9d
    mov eax, NT_WRITE_FILE
    syscall
    check STATUS_ACCESS_VIOLATION, 2

    ; a new process owns no handle, even while the other wintest holds its first one open
    mov r10d, FIRST_HANDLE
    lea rdx, [rsp + READ_SLOT]
    mov r8d, 2
    xor r9d, r9d
    mov eax, NT_READ_FILE
    syscall
    check STATUS_INVALID_HANDLE, 3
    mov r10d, FIRST_HANDLE
    mov eax, NT_CLOSE
    syscall
    check STATUS_INVALID_HANDLE, 4

    ; the kernel never writes a handle to a kernel address, and the failed open leaks no handle
    mov r10, KERNEL_POINTER
    xor edx, edx
    lea r8, [rel image_path]
    xor r9d, r9d
    mov eax, NT_CREATE_FILE
    syscall
    check STATUS_ACCESS_VIOLATION, 5

    lea r10, [rsp + HANDLE_SLOT]
    xor edx, edx
    lea r8, [rel image_path]
    xor r9d, r9d
    mov eax, NT_CREATE_FILE
    syscall
    check STATUS_SUCCESS, 6
    mov r12d, 7
    cmp qword [rsp + HANDLE_SLOT], FIRST_HANDLE
    jne failed

    mov r10, [rsp + HANDLE_SLOT]
    lea rdx, [rsp + READ_SLOT]
    mov r8d, 2
    xor r9d, r9d
    mov eax, NT_READ_FILE
    syscall
    check STATUS_SUCCESS, 8
    mov r12d, 9
    cmp word [rsp + READ_SLOT], 'MZ'
    jne failed

    ; a read into kernel memory fails before any byte is copied
    mov r10, [rsp + HANDLE_SLOT]
    mov rdx, KERNEL_POINTER
    mov r8d, 2
    xor r9d, r9d
    mov eax, NT_READ_FILE
    syscall
    check STATUS_ACCESS_VIOLATION, 10

    mov eax, NT_UNKNOWN_SERVICE
    syscall
    check STATUS_INVALID_SYSTEM_SERVICE, 11

    ; both wintest processes open, read and close this image at once, without the kernel lock
    xor ebx, ebx                    ; iteration (the kernel keeps RBX)
race_loop:
    lea r10, [rsp + RACE_HANDLE_SLOT]
    xor edx, edx
    lea r8, [rel image_path]
    xor r9d, r9d
    mov eax, NT_CREATE_FILE
    syscall
    check STATUS_SUCCESS, 12
    mov r12d, 13
    cmp qword [rsp + RACE_HANDLE_SLOT], SECOND_HANDLE
    jne failed
    lea eax, [rbx * 8]
    and eax, RACE_OFFSET_MASK
    add eax, FILE_ALIGN             ; .text starts at file offset FILE_ALIGN
    mov [rsp + RACE_OFFSET_SLOT], rax
    mov r10, [rsp + RACE_HANDLE_SLOT]
    lea rdx, [rsp + READ_SLOT]
    mov r8d, 8
    lea r9, [rsp + RACE_OFFSET_SLOT]
    mov eax, NT_READ_FILE
    syscall
    check STATUS_SUCCESS, 14
    mov rax, [rsp + RACE_OFFSET_SLOT]
    mov rdx, [rsp + READ_SLOT]
    mov r12d, 15
    cmp rdx, [rax + IMAGE_BASE]     ; file offset X is mapped at IMAGE_BASE + X
    jne failed
    mov r10, [rsp + RACE_HANDLE_SLOT]
    mov eax, NT_CLOSE
    syscall
    check STATUS_SUCCESS, 16
    inc ebx
    cmp ebx, RACE_ITERATIONS
    jb race_loop
    write_console races_passed, races_passed_length

    write_console passed, passed_length
    ; the handle stays open; this user-mode page fault must end only this process (docs/kernel/logging.md)
    xor eax, eax
    mov dword [rax], 1
failed:
    mov r10d, CURRENT_PROCESS
    mov edx, r12d
    mov eax, NT_TERMINATE_PROCESS
    syscall
    ud2

hello:
    db "Hello from Windows userspace!", 13, 10
hello_length equ ($ - hello)
passed:
    db "OCARINA-NT-SECURITY-OK", 10
passed_length equ ($ - passed)
races_passed:
    db "OCARINA-NT-RACES-OK", 10
races_passed_length equ ($ - races_passed)
image_path:
    db "/boot/wintest", 0

code_end:

    ; Pad .text to FILE_ALIGN boundary
    times (FILE_ALIGN - (($ - code_start) % FILE_ALIGN)) % FILE_ALIGN db 0
code_padded_end:
