/* kernel/compatibility/linux/system/umip.c — SGDT/SIDT return dummy tables and SMSW a fixed CR0 like Linux, so Wine games keep working with UMIP on. */
#include "umip.h"
#include "hal/cpu/msr.h"
#include "mm/virtual/user_memory.h"

#define INSTRUCTION_MAXIMUM_BYTES 15
#define UMIP_DUMMY_GDT_BASE       0xFFFFFFFFFFFE0000ULL
#define UMIP_DUMMY_IDT_BASE       0xFFFFFFFFFFFF0000ULL
#define UMIP_DUMMY_MACHINE_STATUS 0x80050033ULL   /* PE MP ET NE WP AM PG, Linux CR0_STATE */
#define PREFIX_OPERAND_SIZE       0x66
#define PREFIX_ADDRESS_SIZE       0x67
#define PREFIX_SEGMENT_FS         0x64
#define PREFIX_SEGMENT_GS         0x65
#define REX_W                     0x8
#define REX_X                     0x2
#define REX_B                     0x1
#define GROUP_7_SECOND_BYTE       0x01
#define GROUP_7_SGDT              0
#define GROUP_7_SIDT              1
#define GROUP_7_SMSW              4
#define MODRM_REGISTER_OPERAND    3
#define MODRM_RM_SIB              4
#define MODRM_RM_DISPLACEMENT     5
#define SIB_NO_INDEX              4

typedef struct decoder {
    uint8_t  bytes[INSTRUCTION_MAXIMUM_BYTES];
    uint64_t available, position;
    int      operand_size_16, address_size_32;
    uint8_t  rex;
    uint64_t segment_base;
} decoder_t;

static int next_byte(decoder_t *decoder, uint8_t *value) {
    if (decoder->position >= decoder->available) return 0;
    *value = decoder->bytes[decoder->position++];
    return 1;
}

static int next_displacement(decoder_t *decoder, int bytes, int64_t *value) {
    uint64_t raw = 0;
    for (int index = 0; index < bytes; index++) {
        uint8_t byte;
        if (!next_byte(decoder, &byte)) return 0;
        raw |= (uint64_t)byte << (8 * index);
    }
    *value = bytes == 1 ? (int8_t)raw : (int32_t)raw;
    return 1;
}

/* General-purpose register by its encoding number (RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8-R15). */
static uint64_t *register_slot(trap_frame_t *frame, int number) {
    uint64_t *slots[16] = { &frame->rax, &frame->rcx, &frame->rdx, &frame->rbx, &frame->rsp, &frame->rbp, &frame->rsi,
                            &frame->rdi, &frame->r8, &frame->r9, &frame->r10, &frame->r11, &frame->r12, &frame->r13,
                            &frame->r14, &frame->r15 };
    return slots[number];
}

/* Legacy prefixes and REX; only FS and GS overrides change the address in 64-bit mode. */
static int decode_prefixes(decoder_t *decoder, uint8_t *opcode) {
    for (;;) {
        if (!next_byte(decoder, opcode)) return 0;
        if (*opcode == PREFIX_OPERAND_SIZE) decoder->operand_size_16 = 1;
        else if (*opcode == PREFIX_ADDRESS_SIZE) decoder->address_size_32 = 1;
        else if (*opcode == PREFIX_SEGMENT_FS) decoder->segment_base = msr_read(MSR_FS_BASE);
        else if (*opcode == PREFIX_SEGMENT_GS) decoder->segment_base = msr_read(MSR_KERNEL_GS_BASE);   /* the user GS while in the kernel */
        else if (*opcode == 0x2E || *opcode == 0x36 || *opcode == 0x3E || *opcode == 0x26 || *opcode == 0xF0 ||
                 *opcode == 0xF2 || *opcode == 0xF3) continue;
        else if ((*opcode & 0xF0) == 0x40) { decoder->rex = *opcode; if (!next_byte(decoder, opcode)) return 0; return 1; }
        else return 1;
    }
}

/* Effective address of a ModRM memory operand (SIB, RIP-relative and displacements), Intel SDM volume 2 section 2.2. */
static int decode_memory_operand(decoder_t *decoder, trap_frame_t *frame, uint8_t modrm, uint64_t *address) {
    int mode = modrm >> 6, rm = modrm & 7;
    int64_t displacement = 0;
    uint64_t base = 0;
    int rip_relative = 0;
    if (rm == MODRM_RM_SIB) {
        uint8_t sib;
        if (!next_byte(decoder, &sib)) return 0;
        int index = ((sib >> 3) & 7) | ((decoder->rex & REX_X) ? 8 : 0);
        int base_number = (sib & 7) | ((decoder->rex & REX_B) ? 8 : 0);
        if (index != SIB_NO_INDEX) base += *register_slot(frame, index) << (sib >> 6);
        if ((sib & 7) == MODRM_RM_DISPLACEMENT && mode == 0) { if (!next_displacement(decoder, 4, &displacement)) return 0; }
        else base += *register_slot(frame, base_number);
    } else if (rm == MODRM_RM_DISPLACEMENT && mode == 0) {
        rip_relative = 1;
        if (!next_displacement(decoder, 4, &displacement)) return 0;
    } else {
        base = *register_slot(frame, rm | ((decoder->rex & REX_B) ? 8 : 0));
    }
    if (mode == 1 && !next_displacement(decoder, 1, &displacement)) return 0;
    if (mode == 2 && !next_displacement(decoder, 4, &displacement)) return 0;
    if (rip_relative) base = frame->rip + decoder->position;   /* the end of the instruction: nothing follows the displacement */
    *address = base + (uint64_t)displacement;
    if (decoder->address_size_32) *address &= 0xFFFFFFFFULL;
    *address += decoder->segment_base;
    return 1;
}

int umip_emulate(trap_frame_t *frame) {
    decoder_t decoder = { 0 };
    uint64_t available = USER_SPACE_END - frame->rip < INSTRUCTION_MAXIMUM_BYTES ? USER_SPACE_END - frame->rip
                                                                                  : INSTRUCTION_MAXIMUM_BYTES;
    while (available && copy_from_user(decoder.bytes, frame->rip, available) < 0) available--;   /* the page may end early */
    decoder.available = available;
    uint8_t opcode, second, modrm;
    if (!decode_prefixes(&decoder, &opcode) || opcode != 0x0F || !next_byte(&decoder, &second) ||
        second != GROUP_7_SECOND_BYTE || !next_byte(&decoder, &modrm)) return 0;
    int operation = (modrm >> 3) & 7;
    if (operation != GROUP_7_SGDT && operation != GROUP_7_SIDT && operation != GROUP_7_SMSW) return 0;
    if ((modrm >> 6) == MODRM_REGISTER_OPERAND) {
        if (operation != GROUP_7_SMSW) return 0;
        uint64_t *destination = register_slot(frame, (modrm & 7) | ((decoder.rex & REX_B) ? 8 : 0));
        if (decoder.operand_size_16 && !(decoder.rex & REX_W)) *destination = (*destination & ~0xFFFFULL) | (UMIP_DUMMY_MACHINE_STATUS & 0xFFFF);
        else *destination = UMIP_DUMMY_MACHINE_STATUS;
        frame->rip += decoder.position;
        return 1;
    }
    uint64_t address;
    if (!decode_memory_operand(&decoder, frame, modrm, &address)) return 0;
    struct __attribute__((packed)) { uint16_t limit; uint64_t base; } table = {
        .limit = 0, .base = operation == GROUP_7_SGDT ? UMIP_DUMMY_GDT_BASE : UMIP_DUMMY_IDT_BASE,
    };
    uint16_t machine_status = (uint16_t)UMIP_DUMMY_MACHINE_STATUS;
    int stored = operation == GROUP_7_SMSW ? copy_to_user(address, &machine_status, sizeof(machine_status))
                                           : copy_to_user(address, &table, sizeof(table));
    if (stored < 0) return 0;
    frame->rip += decoder.position;
    return 1;
}
