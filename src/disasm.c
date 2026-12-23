/* Turning machine code back into assembly, with the Capstone library. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <capstone/capstone.h>

#include "haltscope.h"

#define MAX_INSTRUCTION 15      /* the longest x86 instruction, in bytes */
#define STRING_PREVIEW 40

/* The disassembler for 32 or 64-bit code, or 0 if it cannot be had. */
static csh engine_for(int bits)
{
    static csh engines[2];
    csh *engine = &engines[bits == 64];

    if (!*engine) {
        if (cs_open(CS_ARCH_X86, bits == 64 ? CS_MODE_64 : CS_MODE_32, engine) != CS_ERR_OK)
            return 0;
        cs_option(*engine, CS_OPT_DETAIL, CS_OPT_ON);    /* operands, groups */
    }
    return *engine;
}

/* The program's own bytes, even where we have planted an int3. */
static size_t read_code(Debugger *dbg, DWORD64 address, unsigned char *bytes)
{
    const void *source = (const void *)(uintptr_t)address;
    size_t size = MAX_INSTRUCTION;

    if (!ReadProcessMemory(dbg->process, source, bytes, size, NULL)) {
        /* perhaps the page ends here: read what is left of it */
        size = 0x1000 - (size_t)(address & 0xFFF);
        if (size >= MAX_INSTRUCTION ||
            !ReadProcessMemory(dbg->process, source, bytes, size, NULL))
            return 0;
    }
    breakpoint_mask(dbg, address, bytes, size);
    return size;
}

/* If target holds readable text, copy it in quotes. */
static int string_at(Debugger *dbg, DWORD64 target, char *text, size_t size)
{
    unsigned char bytes[STRING_PREVIEW];
    size_t length = 0, used = 0;

    if (!ReadProcessMemory(dbg->process, (const void *)(uintptr_t)target,
                           bytes, sizeof bytes, NULL))
        return 0;
    while (length < sizeof bytes &&
           ((bytes[length] >= 32 && bytes[length] < 127) ||
            bytes[length] == '\n' || bytes[length] == '\t'))
        length++;
    if (length < 4 || (length < sizeof bytes && bytes[length] != 0))
        return 0;

    text[used++] = '"';
    for (size_t i = 0; i < length && used + 6 < size; i++) {
        if (bytes[i] == '\n' || bytes[i] == '\t') {
            text[used++] = '\\';
            text[used++] = bytes[i] == '\n' ? 'n' : 't';
        } else {
            text[used++] = (char)bytes[i];
        }
    }
    snprintf(text + used, size - used, "%s\"", length == sizeof bytes ? "..." : "");
    return 1;
}

/* Say what an address refers to: a function, or a string. */
static void annotate(Debugger *dbg, DWORD64 target, int is_code, char *text, size_t size)
{
    char note[256];
    size_t used = strlen(text);

    if (symbols_name(dbg->process, target, note, sizeof note))
        snprintf(text + used, size - used, "  <%s>", note);
    else if (!is_code && string_at(dbg, target, note, sizeof note))
        snprintf(text + used, size - used, "  %s", note);
}

int disasm_at(Debugger *dbg, DWORD64 address, Instruction *out)
{
    unsigned char bytes[MAX_INSTRUCTION];
    const uint8_t *code = bytes;
    uint64_t at = address;
    size_t size = read_code(dbg, address, bytes);
    csh engine = engine_for(dbg->bits);

    if (!size || !engine)
        return 0;
    cs_insn *insn = cs_malloc(engine);
    if (!insn)
        return 0;
    if (!cs_disasm_iter(engine, &code, &size, &at, insn)) {
        cs_free(insn, 1);
        return 0;
    }

    int is_jump = cs_insn_group(engine, insn, CS_GRP_JUMP);
    out->address = address;
    out->length = insn->size;
    out->is_call = cs_insn_group(engine, insn, CS_GRP_CALL);
    out->is_jump = insn->id == X86_INS_JMP;
    out->is_repeat = insn->detail->x86.prefix[0] == X86_PREFIX_REP ||
                     insn->detail->x86.prefix[0] == X86_PREFIX_REPNE;
    snprintf(out->text, sizeof out->text, "%s%s%s", insn->mnemonic,
             insn->op_str[0] ? " " : "", insn->op_str);

    int branch = out->is_call || is_jump;
    const cs_x86 *x86 = &insn->detail->x86;
    for (int i = 0; i < x86->op_count; i++) {
        const cs_x86_op *op = &x86->operands[i];
        DWORD64 target, pointer = 0;

        if (op->type == X86_OP_IMM) {
            /* 32-bit code also pushes and loads addresses as plain numbers */
            if (branch || (dbg->bits == 32 && op->imm > 0xFFFF))
                annotate(dbg, (DWORD64)op->imm, branch, out->text, sizeof out->text);
            continue;
        }
        if (op->type != X86_OP_MEM)
            continue;
        if (op->mem.base == X86_REG_RIP)
            target = address + insn->size + (DWORD64)op->mem.disp;
        else if (dbg->bits == 32 && op->mem.base == X86_REG_INVALID &&
                 op->mem.index == X86_REG_INVALID)
            target = (DWORD)op->mem.disp;
        else
            continue;
        /* "call [x]" goes through a pointer: name where it leads */
        if (!branch)
            annotate(dbg, target, 0, out->text, sizeof out->text);
        else if (ReadProcessMemory(dbg->process, (const void *)(uintptr_t)target,
                                   &pointer, (SIZE_T)dbg->bits / 8, NULL))
            annotate(dbg, pointer, 1, out->text, sizeof out->text);
    }
    cs_free(insn, 1);
    return 1;
}

/* A listing: '*' marks a breakpoint, '->' where the program is. */
void disasm_print(Debugger *dbg, DWORD64 address, int count)
{
    Registers registers;
    int known = registers_read(dbg, dbg->current_thread, &registers);

    for (int i = 0; i < count; i++) {
        Instruction insn;
        char name[256] = "";

        if (!disasm_at(dbg, address, &insn)) {
            printf("cannot disassemble at 0x%llx\n", (unsigned long long)address);
            return;
        }
        symbols_name(dbg->process, address, name, sizeof name);
        printf("%c%s 0x%0*llx  %-22s %s\n",
               breakpoint_at(dbg, address) ? '*' : ' ',
               known && registers.ip == address ? "->" : "  ",
               dbg->bits / 4, (unsigned long long)address, name, insn.text);
        address += (DWORD64)insn.length;
    }
}
