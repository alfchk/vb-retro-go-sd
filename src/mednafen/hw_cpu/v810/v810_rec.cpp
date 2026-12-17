/* vb-retro-go-sd: V810 -> Thumb-2 recompiler (Cortex-M7).
 *
 * Blocks of V810 instructions (from the ROM: every game runs its code from
 * there) are translated into Thumb-2 code that does exactly what Beetle's
 * fast interpreter (v810_oploop.inc) does, cycle for cycle:
 *  - the clock (r10) gets the same cycles, the same lastop pipeline extras;
 *  - a block only runs when no event can fall inside it (the dispatcher
 *    checks the clock against next_event_ts with the block's worst case);
 *  - loads and stores of plain memory (WRAM, cartridge RAM, ROM) go straight
 *    to it, the others through the same handlers; after a handler the block
 *    leaves if an event or an interrupt is now due before its end;
 *  - what is not compiled (MUL/DIV, FPU, bit strings, system registers,
 *    traps, IN/OUT, HALT...) runs in the interpreter, one instruction at a
 *    time (V810::Step_Fast).
 * So the machine gives the same pictures and sound with or without it.
 *
 * Registers while a block runs: r11 = the V810 object, r10 = the clock,
 * r9 = PSW, r8 = the flag tables; r0-r3, r12, lr: scratch; r4-r7: kept over
 * handler calls. The V810 registers stay in P_REG[] (in memory).
 */
#include <stdlib.h>
#include <string.h>
#include <boolean.h>
#include "../../masmem.h"
#include "../../math_ops.h"
#include "v810_opt.h"
/* the recompiler's static functions read the CPU's private members */
#define private public
#include "v810_cpu.h"
#undef private

#ifdef VB_GW
extern "C" void *vb_alloc(size_t size);
#define VB_MAP_ALLOC(n) vb_alloc(n)
#else
#define VB_MAP_ALLOC(n) malloc(n)
#endif
#include <stddef.h>
#include <stdio.h>

#if defined(__arm__) && defined(__thumb2__)

/* PSW bits Z, S, OV, CY from the ARM flags (APSR >> 28 = N Z C V) */
static uint8 FlagLUT[48] __attribute__((aligned(16)));

static void MakeFlagLUT(void)
{
   for (unsigned i = 0; i < 16; i++)
   {
      const unsigned n = (i >> 3) & 1, z = (i >> 2) & 1, c = (i >> 1) & 1, v = i & 1;
      FlagLUT[i]      = z | n << 1 | v << 2 | c << 3;          /* add: CY = carry */
      FlagLUT[16 + i] = z | n << 1 | v << 2 | (c ^ 1) << 3;    /* sub: CY = borrow */
      FlagLUT[32 + i] = z | n << 1;                            /* logic: OV = 0 (CY kept) */
   }
}
enum { FL_ADD = 0, FL_SUB = 16, FL_LOGIC = 32 };

enum { R0 = 0, R1, R2, R3, R4, R5, R6, R7, R8, R9, R10, R11, R12, SP = 13, LR = 14, PCR = 15 };
enum { C_EQ = 0, C_NE, C_CS, C_CC, C_MI, C_PL, C_VS, C_VC, C_HI, C_LS, C_GE, C_LT, C_GT, C_LE, C_AL };

#define TABLE_BITS 13
#define MAX_INSNS  16
#ifndef REC_HOT
#define REC_HOT    16      /* runs in a frame before a block is compiled */
#endif

/* the words { next PC, lastop | cycles << 16 } of the last block exit taken
 * through the exit stub (to chain it), or NULL */
static uint32 *rec_last_exit;

struct V810Rec
{
   V810 *cpu;
   uint16 *buf, *end, *p;
   uint32 (*enter)(V810 *, const void *, uint32 extra);
   uint16 *leave, *exit_stub, *exit_stub_nc, *read_stub, *write_stub;
   int o_preg, o_psw, o_ts, o_next, o_ipend, o_lastop, o_pcptr, o_pcbase;
   int o_fastr, o_fastw, o_lastw, o_lastwsize, o_fastwrites;
   /* code: offset in halfwords from buf (0: none); maxc 0xFFFF: not compilable */
   struct Entry { uint32 pc; uint16 code; uint16 maxc; } table[1 << TABLE_BITS];
   /* the block's slow memory paths, put after its end */
   struct Slow { uint16 *branch, *back, *direct; uint32 next_pc, lim; uint8 size, reg, write, dyn, last, cond, vip; uint32 post; int32 lastop; } slow[MAX_INSNS];
   unsigned nslow;
   uint32 blocks, flushes;
   uint32 runs, steps, uncompilable, insns, bytes;   /* statistics */
   uint32 st_cold, st_event, st_unsup, st_nocode, chains;
   /* the block being compiled */
   bool known[32];
   uint32 kval[32];
   uint32 pend;          /* cycles not yet added to r10 */
   int r0vr;             /* the V810 register ARM r0 holds (-1: none) */
   uint8 epoch;          /* frames, for the blocks' heat */
};

/* ------------------------------------------------------------------ */
/* Thumb-2 encoder                                                     */
/* ------------------------------------------------------------------ */
static inline void E16(V810Rec *r, uint16 h) { *r->p++ = h; }
static inline void E32(V810Rec *r, uint16 h1, uint16 h2) { r->p[0] = h1; r->p[1] = h2; r->p += 2; }

static void MOVW(V810Rec *r, int rd, uint32 v)
{
   E32(r, 0xF240 | ((v >> 1) & 0x400) | ((v >> 12) & 0xF), ((v << 4) & 0x7000) | rd << 8 | (v & 0xFF));
}
static void MOVT(V810Rec *r, int rd, uint32 v)
{
   E32(r, 0xF2C0 | ((v >> 1) & 0x400) | ((v >> 12) & 0xF), ((v << 4) & 0x7000) | rd << 8 | (v & 0xFF));
}
static void MOV32(V810Rec *r, int rd, uint32 v)
{
   MOVW(r, rd, v & 0xFFFF);
   if (v >> 16)
      MOVT(r, rd, v >> 16);
}
static void MOVR(V810Rec *r, int rd, int rm)            /* MOV rd, rm (T1) */
{
   E16(r, 0x4600 | (rd & 8) << 4 | rm << 3 | (rd & 7));
}
/* LDR/STR family, 12-bit offset (T3): base opcodes */
enum { LDR = 0xF8D0, STR = 0xF8C0, LDRB = 0xF890, STRB = 0xF880, LDRH = 0xF8B0, STRH = 0xF8A0, LDRSB = 0xF990, LDRSH = 0xF9B0 };
static void MEMI(V810Rec *r, uint16 op, int rt, int rn, uint32 off)
{
   E32(r, op | rn, rt << 12 | (off & 0xFFF));
}
/* register offset (T2): op - 0x80 gives the register form */
static void MEMR(V810Rec *r, uint16 op, int rt, int rn, int rm, int lsl)
{
   E32(r, (op - 0x80) | rn, rt << 12 | lsl << 4 | rm);
}
/* data processing, register (T2/T3): op 0 AND, 1 BIC, 2 ORR, 3 ORN, 4 EOR, 8 ADD, 13 SUB */
enum { DP_AND = 0, DP_BIC = 1, DP_ORR = 2, DP_ORN = 3, DP_EOR = 4, DP_ADD = 8, DP_SUB = 13 };
enum { SH_LSL = 0, SH_LSR = 1, SH_ASR = 2 };
static void DPR(V810Rec *r, int op, int s, int rd, int rn, int rm, int sh = SH_LSL, int amt = 0)
{
   E32(r, 0xEA00 | op << 5 | s << 4 | rn, (amt & 0x1C) << 10 | rd << 8 | (amt & 3) << 6 | sh << 4 | rm);
}
/* data processing, small immediate 0-255 (T1 modified immediate) */
static void DPI(V810Rec *r, int op, int s, int rd, int rn, uint32 imm8)
{
   E32(r, 0xF000 | op << 5 | s << 4 | rn, rd << 8 | (imm8 & 0xFF));
}
static void ADDW(V810Rec *r, int rd, int rn, uint32 imm12)   /* no flags, 0-4095 */
{
   E32(r, 0xF200 | ((imm12 >> 1) & 0x400) | rn, ((imm12 << 4) & 0x7000) | rd << 8 | (imm12 & 0xFF));
}
static void SUBW(V810Rec *r, int rd, int rn, uint32 imm12)
{
   E32(r, 0xF2A0 | ((imm12 >> 1) & 0x400) | rn, ((imm12 << 4) & 0x7000) | rd << 8 | (imm12 & 0xFF));
}
static void SHIFTR(V810Rec *r, int sh, int s, int rd, int rn, int rm)   /* rd = rn shift rm */
{
   E32(r, 0xFA00 | sh << 5 | s << 4 | rn, 0xF000 | rd << 8 | rm);
}
static void SHIFTI(V810Rec *r, int sh, int s, int rd, int rm, int amt)  /* MOV{S}.W rd, rm, sh #amt */
{
   DPR(r, DP_ORR, s, rd, PCR, rm, sh, amt);
}
static void UBFX(V810Rec *r, int rd, int rn, int lsb, int width)
{
   E32(r, 0xF3C0 | rn, (lsb & 0x1C) << 10 | rd << 8 | (lsb & 3) << 6 | (width - 1));
}
static void BFI(V810Rec *r, int rd, int rn, int lsb, int width)
{
   const int msb = lsb + width - 1;
   E32(r, 0xF360 | rn, (lsb & 0x1C) << 10 | rd << 8 | (lsb & 3) << 6 | msb);
}
static void ALIGN4(V810Rec *r) { if ((uintptr_t)r->p & 2) E16(r, 0xBF00); }
static void LDRD(V810Rec *r, int rt, int rt2, int rn, uint32 off) { E32(r, 0xE9D0 | rn, rt << 12 | rt2 << 8 | (off >> 2)); }
static void MRS_APSR(V810Rec *r, int rd) { E32(r, 0xF3EF, 0x8000 | rd << 8); }
static void BLX(V810Rec *r, int rm) { E16(r, 0x4780 | rm << 3); }

/* branches: the place is patched once the target is known */
static void PatchB(uint16 *at, const uint16 *to)       /* B.W (T4) */
{
   const int32 off = (int32)((const uint8 *)to - ((const uint8 *)at + 4));
   const uint32 s = (off >> 24) & 1, i1 = (off >> 23) & 1, i2 = (off >> 22) & 1;
   const uint32 j1 = (~i1 ^ s) & 1, j2 = (~i2 ^ s) & 1;
   at[0] = 0xF000 | s << 10 | ((off >> 12) & 0x3FF);
   at[1] = 0x9000 | j1 << 13 | j2 << 11 | ((off >> 1) & 0x7FF);
}
static void PatchBcc(uint16 *at, int cond, const uint16 *to)   /* B<c>.W (T3), +-1 MB */
{
   const int32 off = (int32)((const uint8 *)to - ((const uint8 *)at + 4));
   const uint32 s = (off >> 20) & 1, j2 = (off >> 19) & 1, j1 = (off >> 18) & 1;
   at[0] = 0xF000 | s << 10 | cond << 6 | ((off >> 12) & 0x3F);
   at[1] = 0x8000 | j1 << 13 | j2 << 11 | ((off >> 1) & 0x7FF);
}
static void EmitBL(V810Rec *r, const uint16 *to)
{
   uint16 *at = r->p;
   r->p += 2;
   PatchB(at, to);
   at[1] = (at[1] & ~0x9000) | 0xD000;
}
static uint16 *Bfwd(V810Rec *r) { uint16 *at = r->p; E32(r, 0xBF00, 0xBF00); return at; }
static void Bto(V810Rec *r, const uint16 *to) { uint16 *at = r->p; r->p += 2; PatchB(at, to); }

/* ------------------------------------------------------------------ */
/* helpers for the compiled code                                       */
/* ------------------------------------------------------------------ */
static void LoadReg(V810Rec *r, int rd, unsigned vr)
{
   if (vr && (int)vr == r->r0vr)
   {
      if (rd != R0)
         MOVR(r, rd, R0);
      return;
   }
   if (rd == R0)
      r->r0vr = vr ? (int)vr : -1;
   if (vr == 0)
      MOVW(r, rd, 0);
   else if (r->known[vr])
      MOV32(r, rd, r->kval[vr]);
   else
      MEMI(r, LDR, rd, R11, r->o_preg + 4 * vr);
}
static void StoreReg(V810Rec *r, unsigned vr, int rs)
{
   if (vr)
   {
      MEMI(r, STR, rs, R11, r->o_preg + 4 * vr);
      r->known[vr] = false;
   }
   if (rs == R0)
      r->r0vr = vr ? (int)vr : -1;
   else if ((int)vr == r->r0vr)
      r->r0vr = -1;
}
static void SetKnown(V810Rec *r, unsigned vr, uint32 v)
{
   if (vr)
   {
      MOV32(r, R0, v);
      MEMI(r, STR, R0, R11, r->o_preg + 4 * vr);
      r->r0vr = -1;
      r->known[vr] = true;
      r->kval[vr] = v;
   }
}
static void FlushTS(V810Rec *r)
{
   if (r->pend)
   {
      ADDW(r, R10, R10, r->pend);
      r->pend = 0;
   }
}
/* the PSW flags from the ARM flags just set */
static void Flags(V810Rec *r, int table)
{
   MRS_APSR(r, R3);
   E16(r, 0x0800 | 28 << 6 | R3 << 3 | R3);      /* lsrs r3, r3, #28 */
   if (table)
      E16(r, 0x3000 | R3 << 8 | table);          /* adds r3, #table */
   E16(r, 0x5C00 | R3 << 6 | R4 << 3 | R3);      /* ldrb r3, [r4, r3] */
   BFI(r, R9, R3, 0, table == FL_LOGIC ? 3 : 4);
}

static uint8 *HostPtr(V810 *cpu, uint32 pc);

/* the PC the handlers see (GetPC): the instruction after this one */
static void SetPCForHandler(V810Rec *r, uint32 next_pc)
{
   uint8 *ptr = HostPtr(r->cpu, next_pc);
   MOV32(r, R0, (uint32)(uintptr_t)ptr);
   MEMI(r, STR, R0, R11, r->o_pcptr);
   MOV32(r, R0, (uint32)(uintptr_t)(ptr - next_pc));
   MEMI(r, STR, R0, R11, r->o_pcbase);
}
/* call fn(&timestamp, r1, r2): the clock goes through v810_timestamp */
static void CallHandler(V810Rec *r, const void *fn)
{
   MEMI(r, STR, R10, R11, r->o_ts);
   ADDW(r, R0, R11, r->o_ts);
   MOV32(r, R12, (uint32)(uintptr_t)fn);
   BLX(r, R12);
   MEMI(r, LDR, R10, R11, r->o_ts);
}
/* leave the block: r0 = the next PC (bit 0: interpret it), lastop */
static void ExitTo(V810Rec *r, uint32 pc, int32 lastop)
{
   if (r->pend > 0xFFFF)
      FlushTS(r);
   ALIGN4(r);                     /* the words after the BL: 4-aligned */
   EmitBL(r, r->exit_stub);
   E16(r, pc & 0xFFFF); E16(r, pc >> 16);
   E16(r, (uint32)lastop & 0xFFFF); E16(r, r->pend);   /* lastop, cycles */
   r->pend = 0;
}

/* ------------------------------------------------------------------ */
/* decoding                                                            */
/* ------------------------------------------------------------------ */
struct Insn
{
   uint32 pc;
   uint16 h0, h1;
   unsigned op;        /* h0 >> 9: the interpreter's opcode (branches 0x40-0x4F) */
   unsigned len;
   unsigned cmax;      /* worst-case cycles */
   bool may_exit;      /* may leave the block after it (handler call) */
   uint8 fl_w;         /* PSW flags it writes (bits Z S OV CY) */
   bool fl_r;          /* reads the flags */
   bool fl_need;       /* its flags must be made */
};

enum { F_Z = 1, F_S = 2, F_OV = 4, F_CY = 8, F_ALL = 15 };

static uint8 *HostPtr(V810 *cpu, uint32 pc);

/* what the recompiler handles: 0 no, 1 yes, 2 yes and ends the block */
static int Supported(unsigned op)
{
   if (op >= 0x40 && op < 0x50)
      return op == 0x4D ? 1 : 2;               /* NOP / Bcond */
   switch (op >> 1)
   {
      case 0x00: case 0x01: case 0x02: case 0x03: case 0x04: case 0x05: case 0x07:   /* MOV ADD SUB CMP SHL SHR SAR */
      case 0x0C: case 0x0D: case 0x0E: case 0x0F:                                     /* OR AND XOR NOT */
      case 0x10: case 0x11: case 0x13: case 0x14: case 0x15: case 0x17:               /* imm5 forms */
      case 0x28: case 0x29: case 0x2C: case 0x2D: case 0x2E: case 0x2F:               /* MOVEA ADDI ORI ANDI XORI MOVHI */
      case 0x30: case 0x31: case 0x33: case 0x34: case 0x35: case 0x37:               /* LD ST */
         return 1;
      case 0x06: case 0x2A: case 0x2B:                                                /* JMP JR JAL */
         return 2;
   }
   return 0;
}

static unsigned InsnLen(unsigned op)
{
   if (op >= 0x40 && op < 0x50)
      return 2;
   return (op >> 1) >= 0x28 ? 4 : 2;
}

/* ------------------------------------------------------------------ */
/* the block compiler                                                  */
/* ------------------------------------------------------------------ */
enum { LO_LD = 0x100, LO_ST = 0x200 };

static uint32 ExtraLD(unsigned w, int32 lastop)      /* cycles after a load */
{
   if (lastop < 0) return 0;
   if (lastop == LO_LD) return w ? 3 : 1;
   return w ? 4 : 2;
}
static uint32 ExtraST(unsigned w, int32 lastop)
{
   return lastop == LO_ST ? (w ? 3 : 1) : 0;
}

/* The slow memory accesses (hardware, or a dynamic address that is not
 * plain memory) go through these, with what the call site knows. */
struct RecDesc
{
   uint8 *pc_ptr;             /* the PC the handlers see: the next instruction */
   uint32 next_pc;
   const uint16 *back;        /* where the block goes on (Thumb address) */
   uint16 lim;                /* the block goes on if ts + lim < next_event_ts */
   uint8 post;                /* lastop cycles after the access */
   uint8 size;                /* 1, 2, 4; +8: the block's first instruction */
   uint8 reg;                 /* the load's destination */
};

static uint32 ExtraLD(unsigned w, int32 lastop);
static uint32 ExtraST(unsigned w, int32 lastop);

/* after the handlers: 1 to go on, else the PC to leave the block with */
extern "C" uint8 *const VIP_DRAM8;
extern "C" uint8 *const VIP_CHR8;
extern uint32 MemWriteCount;
static INLINE uint32 RecSlowEnd(V810 *cpu, const RecDesc *d, bool write)
{
   v810_timestamp_t &ts = cpu->v810_timestamp;
   if (d->size & 8)       /* first instruction: the extra cycles of the lastop the block came with */
      ts += write ? ExtraST((d->size & 7) == 4, cpu->lastop) : ExtraLD((d->size & 7) == 4, cpu->lastop);
   if ((int32)(ts + d->lim - cpu->next_event_ts) < 0 && !cpu->IPendingCache)
      return 1;
   ts += d->post;
   cpu->lastop = write ? 0x200 : 0x100;
   return d->next_pc;
}

#ifdef VB_SLOWHIST
extern "C" { uint32 rec_slow_hist[2][72]; }
#endif
static uint32 RecSlowRead(V810 *cpu, uint32 A, uint32 unused, const RecDesc *d)
{
   (void)unused;
#ifdef VB_SLOWHIST
   rec_slow_hist[0][(A >> 24) & 7 ? (A >> 24) & 7 : 8 + ((A >> 12) & 0x3F)]++;
#endif
   v810_timestamp_t &ts = cpu->v810_timestamp;
   const unsigned size = d->size & 7;
   uint32 v;
   if ((A & 0x07FE0000) == 0x00020000             /* DRAM du VIP, ou miroir des caractères */
       || (A & 0x07FF0000) == 0x00070000)         /* (0x70000-0x7FFFF) : sans effet de bord */
   {
      const uint8 *p = (A & 0x40000) ? VIP_CHR8 + (A & 0x7FFF) : VIP_DRAM8 + (A & 0x1FFFF);
      v = size == 1 ? (uint32)(int32)(int8)p[0] : size == 2 ? (uint32)(int32)(int16)LoadU16_LE((const uint16 *)p) : LoadU32_LE((const uint32 *)p);
      if (d->reg)
         cpu->P_REG[d->reg] = v;
      cpu->PC_ptr = d->pc_ptr;
      cpu->PC_base = d->pc_ptr - d->next_pc;
      return RecSlowEnd(cpu, d, false);
   }
   cpu->PC_ptr = d->pc_ptr;
   cpu->PC_base = d->pc_ptr - d->next_pc;
   if (size == 1)
      v = (uint32)(int32)(int8)cpu->MemRead8(ts, A);
   else if (size == 2)
      v = (uint32)(int32)(int16)cpu->MemRead16(ts, A);
   else
   {
      v = cpu->MemRead16(ts, A);
      v |= (uint32)cpu->MemRead16(ts, A | 2) << 16;
   }
   if (d->reg)
      cpu->P_REG[d->reg] = v;
   return RecSlowEnd(cpu, d, false);
}

static uint32 RecSlowWrite(V810 *cpu, uint32 A, uint32 v, const RecDesc *d)
{
#ifdef VB_SLOWHIST
   rec_slow_hist[1][(A >> 24) & 7 ? (A >> 24) & 7 : 8 + ((A >> 12) & 0x3F)]++;
#endif
   v810_timestamp_t &ts = cpu->v810_timestamp;
   const unsigned size = d->size & 7;
   cpu->PC_ptr = d->pc_ptr;
   cpu->PC_base = d->pc_ptr - d->next_pc;
   /* DRAM du VIP, hors table des colonnes (lue par l'affichage, voir VIP_WriteSeen) :
    * une simple écriture, comptée comme MemWrite8/16 le fait (saut des attentes) */
   if (((A & 0x07FE0000) == 0x00020000 && (A & 0x1FC00) != 0x1DC00)
       || (A & 0x07FF0000) == 0x00070000)         /* miroir des caractères */
   {
      uint8 *p = (A & 0x40000) ? VIP_CHR8 + (A & 0x7FFF) : VIP_DRAM8 + (A & 0x1FFFF);
      if (size == 1)
         p[0] = (uint8)v, MemWriteCount++;
      else if (size == 2)
         StoreU16_LE((uint16 *)p, (uint16)v), MemWriteCount++;
      else
         StoreU32_LE((uint32 *)p, v), MemWriteCount += 2;
      return RecSlowEnd(cpu, d, true);
   }
   if (size == 1)
      cpu->MemWrite8(ts, A, v);
   else if (size == 2)
      cpu->MemWrite16(ts, A, v);
   else
   {
      cpu->MemWrite16(ts, A, v & 0xFFFF);
      cpu->MemWrite16(ts, A | 2, v >> 16);
   }
   return RecSlowEnd(cpu, d, true);
}

/* address = P_REG[base] + disp, aligned; r1 (dynamic) or a constant */
static bool Address(V810Rec *r, unsigned base, uint32 disp, uint32 align_mask, uint32 *konst)
{
   if (base == 0 || r->known[base])
   {
      *konst = ((base ? r->kval[base] : 0) + disp) & align_mask;
      return true;
   }
   LoadReg(r, R1, base);
   if (disp)
   {
      if ((int32)disp > 0 && disp < 4096)
         ADDW(r, R1, R1, disp);
      else if ((int32)disp < 0 && (uint32)-(int32)disp < 4096)
         SUBW(r, R1, R1, -(int32)disp);
      else
      {
         MOV32(r, R2, disp);
         DPR(r, DP_ADD, 0, R1, R1, R2);
      }
   }
   if (align_mask != 0xFFFFFFFF)
      DPI(r, DP_BIC, 0, R1, R1, ~align_mask & 0xFF);
   return false;
}

/* region table lookup for the address in r1: r2 = base (0: no direct
 * memory, EQ), r3 = offset */
static void RegionLookup(V810Rec *r, int table_off)
{
   UBFX(r, R2, R1, 24, 3);
   DPR(r, DP_ADD, 0, R3, R11, R2, SH_LSL, 3);
   LDRD(r, R2, R3, R3, table_off);
   DPR(r, DP_AND, 0, R3, R1, R3);
   E16(r, 0x2800 | R2 << 8);                     /* cmp r2, #0 */
}

/* a slow path for later: the branch to it is at r->p (cond, or always) */
static void AddSlow(V810Rec *r, int cond, unsigned size, unsigned reg, bool write, uint32 next_pc,
                    uint32 post, bool dyn, uint32 rest, bool last, int32 lastop)
{
   (void)last; (void)lastop;
   V810Rec::Slow &sl = r->slow[r->nslow++];
   sl.branch = Bfwd(r);
   sl.cond = cond;
   sl.size = size | (dyn ? 8 : 0); sl.reg = reg; sl.write = write;
   sl.next_pc = next_pc; sl.post = post;
   sl.lim = post + rest;
   sl.back = r->p;
   sl.direct = NULL;
   sl.vip = 0;
}

/* vb-retro-go-sd : mémoire du VIP sans effet de bord, accessible directement
 * (voir RecSlowRead/Write) : DRAM 0x20000-0x3FFFF (en écriture, hors table des
 * colonnes 0x3DC00-0x3DFFF que l'affichage lit) et miroir des caractères
 * 0x70000-0x7FFFF. Renvoie l'adresse hôte, ou NULL. */
static uint8 *VipDirect(uint32 A, bool write)
{
   if ((A & 0x07FF0000) == 0x00070000)
      return VIP_CHR8 + (A & 0x7FFF);
   if ((A & 0x07FE0000) == 0x00020000 && !(write && (A & 0x1FC00) == 0x1DC00))
      return VIP_DRAM8 + (A & 0x1FFFF);
   return NULL;
}

/* une écriture directe dans la mémoire du VIP est comptée comme MemWrite8/16
 * la compte (saut des attentes) : MemWriteCount += n */
static void CountMemWrite(V810Rec *r, unsigned n)
{
   MOV32(r, R0, (uint32)(uintptr_t)&MemWriteCount);
   MEMI(r, LDR, R3, R0, 0);
   E16(r, 0x3000 | R3 << 8 | n);                 /* adds r3, #n */
   MEMI(r, STR, R3, R0, 0);
}

/* dans le chemin lent d'un accès à adresse variable (r1 = adresse) : la
 * mémoire du VIP sans effet de bord est traitée ici, le reste va au stub */
static void EmitVipPath(V810Rec *r, const V810Rec::Slow &sl)
{
   const unsigned size = sl.size & 7;
   uint16 *to_chr, *to_stub, *to_stub2 = NULL;
   UBFX(r, R2, R1, 16, 11);
   E16(r, 0x2800 | R2 << 8 | 7);                 /* cmp r2, #7 : 0x7xxxx */
   to_chr = Bfwd(r);
   E16(r, 0x0800 | 1 << 6 | R2 << 3 | R2);       /* lsrs r2, r2, #1 */
   E16(r, 0x2800 | R2 << 8 | 1);                 /* cmp r2, #1 : 0x2xxxx-0x3xxxx */
   to_stub = Bfwd(r);
   if (sl.write)
   {
      UBFX(r, R3, R1, 10, 7);
      E16(r, 0x2800 | R3 << 8 | 0x77);           /* cmp r3, #0x77 : table des colonnes */
      to_stub2 = Bfwd(r);
   }
   for (int chr = 0; chr < 2; chr++)
   {
      if (chr)
         PatchBcc(to_chr, C_EQ, r->p);
      MOV32(r, R2, (uint32)(uintptr_t)(chr ? VIP_CHR8 : VIP_DRAM8));
      UBFX(r, R3, R1, 0, chr ? 15 : 17);
      if (!sl.write)
         Bto(r, sl.direct);                       /* ldr(sh/sb) r0, [r2, r3] ; ... du chemin direct */
      else
      {
         E16(r, (size == 4 ? 0x5000 : size == 2 ? 0x5200 : 0x5400) | R3 << 6 | R2 << 3 | R7);   /* str(h/b) r7, [r2, r3] */
         CountMemWrite(r, size == 4 ? 2 : 1);
         if (sl.size & 8)
            DPR(r, DP_ADD, 0, R10, R10, R6);
         Bto(r, sl.back);
      }
   }
   PatchBcc(to_stub, C_NE, r->p);
   if (to_stub2)
      PatchBcc(to_stub2, C_EQ, r->p);
}

/* each slow path: its descriptor, then adr r3, desc; b stub */
static void EmitSlowPaths(V810Rec *r)
{
   for (unsigned k = 0; k < r->nslow; k++)
   {
      const V810Rec::Slow &sl = r->slow[k];
      ALIGN4(r);
      RecDesc *d = (RecDesc *)r->p;
      d->pc_ptr = HostPtr(r->cpu, sl.next_pc);
      d->next_pc = sl.next_pc;
      d->back = (const uint16 *)((uintptr_t)sl.back | 1);
      d->lim = sl.lim;
      d->post = sl.post;
      d->size = sl.size;
      d->reg = sl.reg;
      r->p += (sizeof(RecDesc) + 3) / 4 * 2;
      if (sl.cond == C_AL)
         PatchB(sl.branch, r->p);
      else
         PatchBcc(sl.branch, sl.cond, r->p);
      if (sl.vip)
         EmitVipPath(r, sl);
      /* adr.w r3, d (sub): pc = this + 4, aligned */
      const uint32 off = (uint32)(((uintptr_t)r->p + 4) & ~(uintptr_t)3) - (uint32)(uintptr_t)d;
      E32(r, 0xF2AF | ((off >> 1) & 0x400), ((off << 4) & 0x7000) | R3 << 8 | (off & 0xFF));
      Bto(r, sl.write ? r->write_stub : r->read_stub);
   }
   r->nslow = 0;
}

/* The clock after a load or store: `post` extra cycles (lastop), and when
 * the instruction is the block's first, the extra cycles in r6 (dyn). */
static void AddPost(V810Rec *r, uint32 post, bool dyn)
{
   if (dyn)
      DPR(r, DP_ADD, 0, R10, R10, R6);
   r->pend += post;
}

/* a load: size 1, 2, 4 */
static void EmitLoad(V810Rec *r, const Insn &in, unsigned size, uint32 post, bool dyn, uint32 rest, int32 lastop_after, bool last)
{
   V810 *cpu = r->cpu;
   const unsigned dst = (in.h0 >> 5) & 31, base = in.h0 & 31;
   const uint32 disp = (uint32)(int32)(int16)in.h1;
   const uint32 align = size == 4 ? ~3u : size == 2 ? ~1u : ~0u;
   const uint32 next_pc = in.pc + in.len;
   uint32 A;

   r->pend += 1;                                  /* ADDCLOCK(1) before the access */
   if (Address(r, base, disp, align, &A))
   {
      const unsigned reg = (A >> 24) & 7;
      if (cpu->DataFastR[reg].base)
      {
         const uint16 op = size == 4 ? LDR : size == 2 ? LDRSH : LDRSB;
         MOV32(r, R1, (uint32)(uintptr_t)&cpu->DataFastR[reg].base[A & cpu->DataFastR[reg].mask]);
         MEMI(r, op, R0, R1, 0);
         StoreReg(r, dst, R0);
         AddPost(r, post, dyn);
         return;
      }
      if (uint8 *vp = VipDirect(A, false))
      {
         const uint16 op = size == 4 ? LDR : size == 2 ? LDRSH : LDRSB;
         MOV32(r, R1, (uint32)(uintptr_t)vp);
         MEMI(r, op, R0, R1, 0);
         StoreReg(r, dst, R0);
         AddPost(r, post, dyn);
         return;
      }
      FlushTS(r);
      MOV32(r, R1, A);
      AddSlow(r, C_AL, size, dst, false, next_pc, post, dyn, rest, last, lastop_after);
      memset(r->known, 0, sizeof r->known);       /* the handler may change registers (idle skip) */
      r->r0vr = -1;
      r->pend = post;
      return;
   }
   FlushTS(r);
   RegionLookup(r, r->o_fastr);
   const uint16 *ldr_t1 = NULL;
   AddSlow(r, C_EQ, size, dst, false, next_pc, post, dyn, rest, last, lastop_after);
   (void)ldr_t1;
   /* the direct path: it goes on after the slow path's return point */
   {
      V810Rec::Slow &sl = r->slow[r->nslow - 1];
      sl.direct = r->p;
      sl.vip = 1;
      E16(r, (size == 4 ? 0x5800 : size == 2 ? 0x5E00 : 0x5600) | R3 << 6 | R2 << 3 | R0);   /* ldr(sh/sb) r0, [r2, r3] */
      StoreReg(r, dst, R0);
      if (dyn)
         DPR(r, DP_ADD, 0, R10, R10, R6);
      sl.back = r->p;
   }
   memset(r->known, 0, sizeof r->known);
   r->r0vr = -1;
   r->pend = post;
}

/* a store to direct memory at [r2]: the idle-skip bookkeeping
 * (LastFastW, LastFastWSize, DataFastWrites) */
static void DirectWriteBook(V810Rec *r, int ptr_reg, unsigned size)
{
   MEMI(r, STR, ptr_reg, R11, r->o_lastw);
   E16(r, 0x2000 | R3 << 8 | size);              /* movs r3, #size */
   MEMI(r, STRB, R3, R11, r->o_lastwsize);
   MEMI(r, LDR, R3, R11, r->o_fastwrites);
   E16(r, 0x3000 | R3 << 8 | 1);                 /* adds r3, #1 */
   MEMI(r, STR, R3, R11, r->o_fastwrites);
}

static void EmitStore(V810Rec *r, const Insn &in, unsigned size, uint32 post, bool dyn, uint32 rest, int32 lastop_after, bool last)
{
   V810 *cpu = r->cpu;
   const unsigned src = (in.h0 >> 5) & 31, base = in.h0 & 31;
   const uint32 disp = (uint32)(int32)(int16)in.h1;
   const uint32 align = size == 4 ? ~3u : size == 2 ? ~1u : ~0u;
   const uint32 next_pc = in.pc + in.len;
   uint32 A;

   r->pend += 1;
   LoadReg(r, R7, src);
   if (Address(r, base, disp, align, &A))
   {
      const unsigned reg = (A >> 24) & 7;
      if (cpu->DataFastW[reg].base)
      {
         const uint16 op = size == 4 ? STR : size == 2 ? STRH : STRB;
         MOV32(r, R2, (uint32)(uintptr_t)&cpu->DataFastW[reg].base[A & cpu->DataFastW[reg].mask]);
         MEMI(r, op, R7, R2, 0);
         DirectWriteBook(r, R2, size);
         AddPost(r, post, dyn);
         return;
      }
      if (uint8 *vp = VipDirect(A, true))
      {
         const uint16 op = size == 4 ? STR : size == 2 ? STRH : STRB;
         MOV32(r, R2, (uint32)(uintptr_t)vp);
         MEMI(r, op, R7, R2, 0);
         CountMemWrite(r, size == 4 ? 2 : 1);
         AddPost(r, post, dyn);
         return;
      }
      FlushTS(r);
      MOV32(r, R1, A);
      AddSlow(r, C_AL, size, 0, true, next_pc, post, dyn, rest, last, lastop_after);
      memset(r->known, 0, sizeof r->known);
      r->r0vr = -1;
      r->pend = post;
      return;
   }
   FlushTS(r);
   RegionLookup(r, r->o_fastw);
   AddSlow(r, C_EQ, size, 0, true, next_pc, post, dyn, rest, last, lastop_after);
   {
      V810Rec::Slow &sl = r->slow[r->nslow - 1];
      sl.vip = 1;
      E16(r, 0x1800 | R3 << 6 | R2 << 3 | R2);    /* adds r2, r2, r3 */
      E16(r, (size == 4 ? 0x6000 : size == 2 ? 0x8000 : 0x7000) | R2 << 3 | R7);   /* str(h/b) r7, [r2] */
      DirectWriteBook(r, R2, size);
      if (dyn)
         DPR(r, DP_ADD, 0, R10, R10, R6);
      sl.back = r->p;
   }
   memset(r->known, 0, sizeof r->known);
   r->r0vr = -1;
   r->pend = post;
}

/* flags of the V810 condition into the ARM flags; returns the ARM
 * condition that means "taken" */
static int CondFromPSW(V810Rec *r, unsigned cond)
{
   static const uint8 bit[16]   = { F_OV, F_CY, F_Z, F_Z | F_CY, F_S, 0, 0, 0, F_OV, F_CY, F_Z, F_Z | F_CY, F_S, 0, 0, 0 };
   switch (cond & 7)
   {
      case 6:   /* LT / GE: S ^ OV */
         DPR(r, DP_EOR, 0, R12, R9, R9, SH_LSR, 1);
         DPI(r, DP_AND, 1, PCR, R12, 2);          /* tst r12, #2 */
         break;
      case 7:   /* LE / GT: (S ^ OV) | Z */
         DPR(r, DP_EOR, 0, R12, R9, R9, SH_LSR, 1);
         DPR(r, DP_ORR, 0, R12, R12, R9, SH_LSL, 1);
         DPI(r, DP_AND, 1, PCR, R12, 2);
         break;
      default:
         DPI(r, DP_AND, 1, PCR, R9, bit[cond]);   /* tst r9, #bits */
         break;
   }
   return cond < 8 ? C_NE : C_EQ;
}

static void EmitBranchExit(V810Rec *r, const Insn &in)
{
   const unsigned op = in.op;
   const int32 lastop = (int32)op;

   if (op >= 0x40 && op < 0x50)
   {
      const uint32 target = in.pc + (sign_9(in.h0 & 0x1FE) & 0xFFFFFFFE);
      const unsigned cond = op & 15;
      if (cond == 5)                                   /* BR */
      {
         r->pend += 3;
         ExitTo(r, target, lastop);
         return;
      }
      const int c = CondFromPSW(r, cond);
      uint16 *bt = Bfwd(r);
      const uint32 pend = r->pend;
      r->pend += 1;
      ExitTo(r, in.pc + 2, lastop);
      PatchBcc(bt, c, r->p);
      r->pend = pend + 3;
      ExitTo(r, target, lastop);
      return;
   }
   switch (op >> 1)
   {
      case 0x2A:   /* JR */
      case 0x2B:   /* JAL */
      {
         const uint32 disp = sign_26(((uint32)(in.h0 & 0x3FF) << 16) | in.h1) & 0xFFFFFFFE;
         if ((op >> 1) == 0x2B)
         {
            MOV32(r, R0, in.pc + 4);
            MEMI(r, STR, R0, R11, r->o_preg + 4 * 31);
         }
         r->pend += 3;
         ExitTo(r, in.pc + disp, lastop);
         return;
      }
      case 0x06:   /* JMP [reg] */
      {
         r->pend += 3;
         FlushTS(r);
         MOV32(r, R12, (uint32)lastop);
         MEMI(r, STR, R12, R11, r->o_lastop);
         LoadReg(r, R0, in.h0 & 31);
         DPI(r, DP_BIC, 0, R0, R0, 1);
         Bto(r, r->leave);
         return;
      }
   }
}

/* an ALU instruction (format I, II, V) */
static void EmitALU(V810Rec *r, const Insn &in)
{
   const unsigned a1 = in.h0 & 31, a2 = (in.h0 >> 5) & 31;   /* format I/II: reg1/imm5, reg2 */
   const uint32 imm16 = in.h1;
   const bool fl = in.fl_need;

   switch (in.op >> 1)
   {
      case 0x00:   /* MOV reg1, reg2 */
         if (a1 == 0 || r->known[a1])
            SetKnown(r, a2, a1 ? r->kval[a1] : 0);
         else
         {
            LoadReg(r, R0, a1);
            StoreReg(r, a2, R0);
         }
         return;
      case 0x01: case 0x02: case 0x03:   /* ADD SUB CMP */
         LoadReg(r, R0, a2);
         LoadReg(r, R1, a1);
         DPR(r, (in.op >> 1) == 0x01 ? DP_ADD : DP_SUB, 1, (in.op >> 1) == 0x03 ? PCR : R0, R0, R1);
         if (fl) Flags(r, (in.op >> 1) == 0x01 ? FL_ADD : FL_SUB);
         if ((in.op >> 1) != 0x03)
            StoreReg(r, a2, R0);
         return;
      case 0x04: case 0x05: case 0x07:   /* SHL SHR SAR reg1, reg2 */
      {
         const int sh = (in.op >> 1) == 0x04 ? SH_LSL : (in.op >> 1) == 0x05 ? SH_LSR : SH_ASR;
         LoadReg(r, R0, a2);
         LoadReg(r, R1, a1);
         DPI(r, DP_AND, 0, R1, R1, 31);
         DPI(r, DP_ADD, 1, PCR, R0, 0);               /* cmn r0, #0: C = V = 0 */
         SHIFTR(r, sh, 1, R0, R0, R1);
         if (fl) Flags(r, FL_ADD);
         StoreReg(r, a2, R0);
         return;
      }
      case 0x0C: case 0x0D: case 0x0E:   /* OR AND XOR */
      {
         const int dp = (in.op >> 1) == 0x0C ? DP_ORR : (in.op >> 1) == 0x0D ? DP_AND : DP_EOR;
         LoadReg(r, R0, a2);
         LoadReg(r, R1, a1);
         DPR(r, dp, 1, R0, R0, R1);
         if (fl) Flags(r, FL_LOGIC);
         StoreReg(r, a2, R0);
         return;
      }
      case 0x0F:   /* NOT */
         LoadReg(r, R1, a1);
         DPR(r, DP_ORN, 1, R0, PCR, R1);              /* mvns r0, r1 */
         if (fl) Flags(r, FL_LOGIC);
         StoreReg(r, a2, R0);
         return;
      case 0x10:   /* MOV imm5 */
         SetKnown(r, a2, sign_5(a1));
         return;
      case 0x11: case 0x13:   /* ADD imm5, CMP imm5 */
         LoadReg(r, R0, a2);
         MOV32(r, R1, sign_5(a1));
         DPR(r, (in.op >> 1) == 0x11 ? DP_ADD : DP_SUB, 1, (in.op >> 1) == 0x13 ? PCR : R0, R0, R1);
         if (fl) Flags(r, (in.op >> 1) == 0x11 ? FL_ADD : FL_SUB);
         if ((in.op >> 1) == 0x11)
            StoreReg(r, a2, R0);
         return;
      case 0x14: case 0x15: case 0x17:   /* SHL SHR SAR imm5 */
      {
         const int sh = (in.op >> 1) == 0x14 ? SH_LSL : (in.op >> 1) == 0x15 ? SH_LSR : SH_ASR;
         LoadReg(r, R0, a2);
         DPI(r, DP_ADD, 1, PCR, R0, 0);               /* cmn r0, #0 */
         if (a1)
            SHIFTI(r, sh, 1, R0, R0, a1);
         if (fl) Flags(r, FL_ADD);
         StoreReg(r, a2, R0);
         return;
      }
      /* format V: reg2 = h0 & 31 (source), reg3 = (h0 >> 5) & 31 (destination) */
      case 0x28:   /* MOVEA */
      case 0x2F:   /* MOVHI */
      {
         const unsigned src = in.h0 & 31, dst = (in.h0 >> 5) & 31;
         const uint32 add = (in.op >> 1) == 0x28 ? (uint32)(int32)(int16)imm16 : imm16 << 16;
         if (src == 0 || r->known[src])
            SetKnown(r, dst, (src ? r->kval[src] : 0) + add);
         else
         {
            LoadReg(r, R0, src);
            MOV32(r, R1, add);
            DPR(r, DP_ADD, 0, R0, R0, R1);
            StoreReg(r, dst, R0);
         }
         return;
      }
      case 0x29:   /* ADDI */
      {
         const unsigned src = in.h0 & 31, dst = (in.h0 >> 5) & 31;
         LoadReg(r, R0, src);
         MOV32(r, R1, (uint32)(int32)(int16)imm16);
         DPR(r, DP_ADD, 1, R0, R0, R1);
         if (fl) Flags(r, FL_ADD);
         StoreReg(r, dst, R0);
         return;
      }
      case 0x2C: case 0x2D: case 0x2E:   /* ORI ANDI XORI */
      {
         const unsigned src = in.h0 & 31, dst = (in.h0 >> 5) & 31;
         const int dp = (in.op >> 1) == 0x2C ? DP_ORR : (in.op >> 1) == 0x2D ? DP_AND : DP_EOR;
         LoadReg(r, R0, src);
         MOVW(r, R1, imm16);
         DPR(r, dp, 1, R0, R0, R1);
         if (fl) Flags(r, FL_LOGIC);
         StoreReg(r, dst, R0);
         return;
      }
   }
}

static void EmitTrampolines(V810Rec *r)
{
   r->p = r->buf;
   /* enter(cpu, code|1) */
   uint16 *enter = r->p;
   E32(r, 0xE92D, 0x4FF0);                         /* push {r4-r11, lr} */
   E16(r, 0xB081);                                 /* sub sp, #4 */
   MOVR(r, R11, R0);
   MEMI(r, LDR, R10, R11, r->o_ts);
   MEMI(r, LDR, R9, R11, r->o_psw);
   MOV32(r, R4, (uint32)(uintptr_t)FlagLUT);
   MOVR(r, R6, R2);
   E16(r, 0x4708);                                 /* bx r1 */
   /* slow memory stubs: r1 = address, r7 = value, r3 = the RecDesc */
   for (int w = 0; w < 2; w++)
   {
      ALIGN4(r);
      if (w) { r->write_stub = r->p; MOVR(r, R2, R7); }
      else r->read_stub = r->p;
      MEMI(r, STR, R10, R11, r->o_ts);
      MOVR(r, R0, R11);
      MOVR(r, R5, R3);
      MOV32(r, R12, (uint32)(uintptr_t)(w ? (const void *)RecSlowWrite : (const void *)RecSlowRead));
      BLX(r, R12);
      MEMI(r, LDR, R10, R11, r->o_ts);
      E16(r, 0x2801);                              /* cmp r0, #1 */
      uint16 *b = Bfwd(r);                         /* bne leave (patched below) */
      MEMI(r, LDR, PCR, R5, offsetof(RecDesc, back));
      w ? (void)(r->slow[1].branch = b) : (void)(r->slow[0].branch = b);
   }
   /* exit stub: lr - 1 = the words { next PC, lastop } after the BL */
   /* (exit_stub_nc: the same, for an exit that is not to be chained) */
   r->exit_stub_nc = r->p;
   SUBW(r, R12, LR, 1);
   uint16 *bc = Bfwd(r);
   r->exit_stub = r->p;
   SUBW(r, R12, LR, 1);
   MOV32(r, R3, (uint32)(uintptr_t)&rec_last_exit);
   MEMI(r, STR, R12, R3, 0);
   PatchB(bc, r->p);
   MEMI(r, LDR, R0, R12, 0);
   MEMI(r, LDR, R12, R12, 4);
   DPR(r, DP_ADD, 0, R10, R10, R12, SH_LSR, 16);
   E32(r, 0xFA0F, 0xF080 | R12 << 8 | R12);       /* sxth r12, r12 */
   MEMI(r, STR, R12, R11, r->o_lastop);
   /* leave: r0 = the result */
   r->leave = r->p;
   PatchBcc(r->slow[0].branch, C_NE, r->leave);
   PatchBcc(r->slow[1].branch, C_NE, r->leave);
   MEMI(r, STR, R10, R11, r->o_ts);
   MEMI(r, STR, R9, R11, r->o_psw);
   E16(r, 0xB001);                                 /* add sp, #4 */
   E32(r, 0xE8BD, 0x8FF0);                         /* pop {r4-r11, pc} */
   while ((uintptr_t)r->p & 3)
      E16(r, 0xBF00);
   r->enter = (uint32 (*)(V810 *, const void *, uint32))((uintptr_t)enter | 1);
}

static void Sync(void *start, void *end)
{
   (void)start; (void)end;
   __asm volatile("dsb\n isb" ::: "memory");
#ifdef V810_REC_CACHE_SYNC
   V810_REC_CACHE_SYNC(start, end);
#endif
}

void V810::RecFlush(void)
{
   V810Rec *r = Rec;
   if (!r)
      return;
   memset(r->table, 0, sizeof r->table);
   EmitTrampolines(r);
   Sync(r->buf, r->p);
   r->flushes++;
}

static uint8 *HostPtr(V810 *cpu, uint32 pc)
{
   return &cpu->FastMap[(pc & V810_ADDR_MASK) >> V810_FAST_MAP_SHIFT][pc & V810_ADDR_MASK];
}

bool V810::RecInit(uint8 *code, uint32 size)
{
   if (!Rec)
      Rec = (V810Rec *)VB_MAP_ALLOC(sizeof(V810Rec));
   if (!Rec)
      return false;
   V810Rec *r = Rec;
   memset(r, 0, sizeof *r);
   r->cpu = this;
   r->buf = (uint16 *)(((uintptr_t)code + 3) & ~(uintptr_t)3);
   r->end = (uint16 *)((uintptr_t)(code + size) & ~(uintptr_t)3);
#define OFF(f) (int)((uint8 *)&(f) - (uint8 *)this)
   r->o_preg = OFF(P_REG[0]);
   r->o_psw = OFF(S_REG[PSW]);
   r->o_ts = OFF(v810_timestamp);
   r->o_next = OFF(next_event_ts);
   r->o_ipend = OFF(IPendingCache);
   r->o_lastop = OFF(lastop);
   r->o_pcptr = OFF(PC_ptr);
   r->o_pcbase = OFF(PC_base);
   r->o_fastr = OFF(DataFastR[0]);
   r->o_fastw = OFF(DataFastW[0]);
   r->o_lastw = OFF(LastFastW);
   r->o_lastwsize = OFF(LastFastWSize);
   r->o_fastwrites = OFF(DataFastWrites);
#undef OFF
   const int offs[] = { r->o_preg + 124, r->o_psw, r->o_ts, r->o_next, r->o_ipend, r->o_lastop, r->o_pcptr, r->o_pcbase,
                        r->o_fastr + 64, r->o_fastw + 64, r->o_lastw, r->o_lastwsize, r->o_fastwrites };
   for (unsigned i = 0; i < sizeof offs / sizeof offs[0]; i++)
      if (offs[i] < 0 || offs[i] > 4000 || r->o_fastr > 1020 || r->o_fastw > 1020 || (r->o_fastr & 3) || (r->o_fastw & 3)
          || size > 128 * 1024)
      {
         Rec = NULL;
         return false;
      }
   MakeFlagLUT();
   RecFlush();
   return true;
}

/* compiles the block at pc; NULL: its first instruction is not compiled */
static uint16 *Compile(V810Rec *r, uint32 pc, uint32 *maxc_out, uint32 *kind_out)
{
   V810 *cpu = r->cpu;
   Insn in[MAX_INSNS];
   unsigned n = 0;
   uint32 a = pc;

   /* only code in the ROM (region 7): the rest may change */
   if (((pc >> 24) & 7) != 7 || !cpu->DataFastR[7].base)
      return NULL;

   bool ends = false;
   while (n < MAX_INSNS && !ends)
   {
      const uint8 *h = HostPtr(cpu, a);
      Insn &i = in[n];
      i.pc = a;
      i.h0 = LoadU16_LE((const uint16 *)h);
      i.op = i.h0 >> 9;
      const int s = Supported(i.op);
      if (!s)
         break;
      i.len = InsnLen(i.op);
      i.h1 = i.len == 4 ? LoadU16_LE((const uint16 *)(h + 2)) : 0;
      ends = s == 2;
      a += i.len;
      n++;
   }
   if (!n)
      return NULL;
   const bool stopped_unsupported = !ends && n < MAX_INSNS;

   /* cycles, flags */
   int32 lastop = -2;          /* unknown at the start */
   uint32 maxc = 0;
   for (unsigned k = 0; k < n; k++)
   {
      Insn &i = in[k];
      const unsigned o6 = i.op >> 1;
      i.may_exit = false;
      i.fl_w = 0;
      i.fl_r = false;
      if (i.op >= 0x40 && i.op < 0x50)
      {
         i.cmax = i.op == 0x4D ? 1 : 3;
         i.fl_r = (i.op & 15) != 5 && i.op != 0x4D;
         lastop = i.op;
      }
      else if (o6 >= 0x30)
      {
         const bool st = o6 >= 0x34, w = o6 == 0x33 || o6 == 0x37;
         if (st)
            i.cmax = 1 + (lastop == -2 ? (w ? 3 : 1) : ExtraST(w, lastop));
         else
            i.cmax = 1 + (lastop == -2 ? (w ? 4 : 2) : ExtraLD(w, lastop));
         i.may_exit = true;
         lastop = st ? LO_ST : LO_LD;
      }
      else
      {
         i.cmax = (o6 == 0x06 || o6 == 0x2A || o6 == 0x2B) ? 3 : 1;
         switch (o6)
         {
            case 0x01: case 0x02: case 0x03: case 0x04: case 0x05: case 0x07:
            case 0x11: case 0x13: case 0x14: case 0x15: case 0x17: case 0x29:
               i.fl_w = F_ALL; break;
            case 0x0C: case 0x0D: case 0x0E: case 0x0F: case 0x2C: case 0x2D: case 0x2E:
               i.fl_w = F_Z | F_S | F_OV; break;
         }
         lastop = i.op;
      }
      if (k + 1 < n)
         maxc += i.cmax;
   }
   /* which flag results are needed: all at the block's exits */
   {
      unsigned live = F_ALL;
      for (int k = (int)n - 1; k >= 0; k--)
      {
         Insn &i = in[k];
         if (i.may_exit)
            live = F_ALL;
         i.fl_need = (live & i.fl_w) != 0;
         live &= ~i.fl_w;
         if (i.fl_r)
            live = F_ALL;
      }
   }

   /* room: a block may take ~200 bytes an instruction */
   if ((uint8 *)r->end - (uint8 *)r->p < (ptrdiff_t)(n * 200 + 256))
      cpu->RecFlush();

   uint16 *code = r->p;
   memset(r->known, 0, sizeof r->known);
   r->pend = 0;
   r->r0vr = -1;
   *kind_out = 0;

   /* the first instruction's lastop extra cycles are only known now */
   lastop = -2;
   for (unsigned k = 0; k < n; k++)
   {
      Insn &i = in[k];
      const unsigned o6 = i.op >> 1;
      const bool last = k + 1 == n;
      uint32 rest = 0;
      for (unsigned j = k + 1; j + 1 < n; j++)
         rest += in[j].cmax;

      if (i.op >= 0x40 && i.op < 0x50 && i.op != 0x4D)
      {
         EmitBranchExit(r, i);
         lastop = i.op;
         continue;
      }
      if (i.op == 0x4D)                               /* NOP */
      {
         r->pend += 1;
         lastop = i.op;
      }
      else if (o6 == 0x06 || o6 == 0x2A || o6 == 0x2B)
      {
         EmitBranchExit(r, i);
         lastop = i.op;
         continue;
      }
      else if (o6 >= 0x30)
      {
         const bool st = o6 >= 0x34, w = o6 == 0x33 || o6 == 0x37;
         const unsigned size = (o6 & 3) == 0 ? 1 : (o6 & 3) == 1 ? 2 : 4;
         const int32 lo_after = st ? LO_ST : LO_LD;
         if (lastop == -2)
         {
            /* the block's first instruction: the extra cycles of the lastop
             * the block came with are in r6 (the dispatcher's) */
            *kind_out = (st ? 3 : 1) + (w ? 1 : 0);
            if (st)
               EmitStore(r, i, size, 0, true, rest, lo_after, last);
            else
               EmitLoad(r, i, size, 0, true, rest, lo_after, last);
         }
         else
         {
            const uint32 post = st ? ExtraST(w, lastop) : ExtraLD(w, lastop);
            if (st)
               EmitStore(r, i, size, post, false, rest, lo_after, last);
            else
               EmitLoad(r, i, size, post, false, rest, lo_after, last);
         }
         lastop = lo_after;
      }
      else
      {
         r->pend += 1;
         EmitALU(r, i);
         lastop = i.op;
      }
      if (last)
         ExitTo(r, (i.pc + i.len) | (stopped_unsupported ? 1 : 0), lastop);
   }
   EmitSlowPaths(r);
#ifdef VB_REC_TEST
   {
      extern uint32 *rec_log, rec_log_n;
      if (!rec_log) rec_log = (uint32 *)malloc(30000 * 4);
      if (rec_log && rec_log_n < 30000 - 3) { rec_log[rec_log_n++] = pc; rec_log[rec_log_n++] = n | (uint32)((uint8 *)r->p - (uint8 *)code) << 8; rec_log[rec_log_n++] = (uint32)(uintptr_t)code; }
   }
#endif
   r->insns += n;
   r->bytes += (uint32)((uint8 *)r->p - (uint8 *)code);
   Sync(code, r->p);
   *maxc_out = maxc;
   r->blocks++;
   return code;
}

/* The exit whose words are at lit goes to a compiled block: from now on it
 * jumps there itself when the block may end before the next event (else it
 * leaves as before). The block's code stays until the next flush. */
static void Chain(V810Rec *r, uint32 *lit, const uint16 *target, uint32 maxc, uint32 kind)
{
   const uint32 pc = lit[0];
   const int32 lastop = (int16)(lit[1] & 0xFFFF);
   const uint32 pend = lit[1] >> 16;
   uint32 extra = 0;
   switch (kind)
   {
      case 1: extra = ExtraLD(0, lastop); break;
      case 2: extra = ExtraLD(1, lastop); break;
      case 3: extra = ExtraST(0, lastop); break;
      case 4: extra = ExtraST(1, lastop); break;
   }
   if ((uint8 *)r->end - (uint8 *)r->p < 96 || pend + maxc > 4095)
      return;
   uint16 *site = (uint16 *)lit - 2;               /* the BL */
   uint16 *c = r->p;
   MEMI(r, LDR, R12, R11, r->o_next);
   ADDW(r, R2, R10, pend + maxc);
   DPR(r, DP_SUB, 1, PCR, R2, R12);                 /* cmp r2, r12 */
   uint16 *b = Bfwd(r);                             /* bge: leave */
   if (pend)
      ADDW(r, R10, R10, pend);
   MOVW(r, R12, (uint32)lastop & 0xFFFF);
   if (lastop < 0)
      MOVT(r, R12, 0xFFFF);
   MEMI(r, STR, R12, R11, r->o_lastop);
   MOVW(r, R6, extra);
   Bto(r, target);
   PatchBcc(b, C_GE, r->p);
   ALIGN4(r);
   EmitBL(r, r->exit_stub_nc);
   E16(r, lit[0] & 0xFFFF); E16(r, lit[0] >> 16);
   E16(r, lit[1] & 0xFFFF); E16(r, lit[1] >> 16);
   Sync(c, r->p);
   PatchB(site, c);
   Sync(site, site + 2);
   (void)pc;
   r->chains++;
}

void V810::Run_Rec(int32 MDFN_FASTCALL (*event_handler)(const v810_timestamp_t timestamp))
{
   V810Rec *r = Rec;
   v810_timestamp_t ts = v810_timestamp;

   if (++r->epoch == 0xFF)
      r->epoch = 0;

   while (Running)
   {
      while (ts < next_event_ts)
      {
         if (!IPendingCache && !Halted && !in_bstr)
         {
            const uint32 pc = GetPC();
            V810Rec::Entry *e = &r->table[(pc >> 1) & ((1 << TABLE_BITS) - 1)];
            if (e->pc != pc || (!e->code && e->maxc != 0xFFFF))
            {
               /* compiled once it runs HOT times in a frame: the rest runs in
                * the interpreter (its code would only push hot code out) */
               if (e->pc != pc || (e->maxc >> 8) != r->epoch)
               {
                  if (e->code)
                     r->uncompilable++;   /* statistics: a block put out by another */
                  e->pc = pc;
                  e->code = 0;
                  e->maxc = r->epoch << 8;
               }
               if ((e->maxc & 0xFF) < REC_HOT)
               {
                  e->maxc++;
                  /* the interpreter, to the end of the block */
                  v810_timestamp = ts;
                  r->steps++; r->st_cold++;
                  Slice_Fast();
                  ts = v810_timestamp;
                  continue;
               }
               uint32 maxc = 0, kind = 0;
               uint16 *code = Compile(r, pc, &maxc, &kind);
               e = &r->table[(pc >> 1) & ((1 << TABLE_BITS) - 1)];
               e->pc = pc;
               e->code = code ? (uint16)(code - r->buf) : 0;
               e->maxc = code ? (uint16)(maxc | kind << 12) : 0xFFFF;
            }
            if (e->code && ts + (int32)(e->maxc & 0xFFF) < next_event_ts)
            {
               uint32 extra = 0;
               switch (e->maxc >> 12)
               {
                  case 1: extra = ExtraLD(0, lastop); break;
                  case 2: extra = ExtraLD(1, lastop); break;
                  case 3: extra = ExtraST(0, lastop); break;
                  case 4: extra = ExtraST(1, lastop); break;
               }
               v810_timestamp = ts;
               r->runs++;
               rec_last_exit = NULL;
               const uint32 next = r->enter(this, (const void *)((uintptr_t)(r->buf + e->code) | 1), extra);
               ts = v810_timestamp;
               SetPC(next & ~1u);
               if (!(next & 1))
               {
                  uint32 *lit = rec_last_exit;
                  if (lit && lit[0] == next)
                  {
                     const V810Rec::Entry *t = &r->table[(next >> 1) & ((1 << TABLE_BITS) - 1)];
                     if (t->pc == next && t->code)
                        Chain(r, lit, r->buf + t->code, t->maxc & 0xFFF, t->maxc >> 12);
                  }
                  continue;
               }
               /* an instruction the recompiler leaves to the interpreter */
               v810_timestamp = ts;
               r->steps++; r->st_unsup++;
               Step_Fast();
               ts = v810_timestamp;
               continue;
            }
         }
         /* no block, or it may not end before the next event */
         v810_timestamp = ts;
         r->steps++;
#ifdef VB_REC_TEST
         { const uint32 pc = GetPC(); V810Rec::Entry *e = &r->table[(pc >> 1) & ((1 << TABLE_BITS) - 1)];
           if (e->pc == pc && e->code) r->st_event++; else r->st_nocode++;
           extern uint32 *rec_slog; extern uint32 rec_slog_n; if (!rec_slog) rec_slog = (uint32 *)calloc(65536, 4);
           if (rec_slog) rec_slog[(pc >> 1) & 0xFFFF]++; }
#endif
         Slice_Fast();
         ts = v810_timestamp;
      }
      next_event_ts = event_handler(ts);
   }
   v810_timestamp = ts;
}

#ifdef VB_REC_TEST
uint32 *rec_log, rec_log_n, *rec_slog, rec_slog_n;
void rec_test_print(V810 *cpu)
{
   V810Rec *r = cpu->Rec;
   printf("tranches : froides %lu, pres d'un evenement %lu, sans code %lu ; pas a pas %lu ; chainages %lu\n", (unsigned long)r->st_cold, (unsigned long)r->st_event, (unsigned long)r->st_nocode, (unsigned long)r->st_unsup, (unsigned long)r->chains);
   if (rec_slog)
   {
      printf("no-code slices by pc:");
      for (int k = 0; k < 12; k++)
      {
         uint32 best = 0, bi = 0;
         for (uint32 i = 0; i < 65536; i++) if (rec_slog[i] > best) { best = rec_slog[i]; bi = i; }
         if (!best) break;
         printf(" %05lx:%lu", (unsigned long)(bi << 1), (unsigned long)best);
         rec_slog[bi] = 0;
      }
      printf("\n");
   }
}
#endif

void V810::RecStats(uint32 out[6])
{
   V810Rec *r = Rec;
   if (!r) { memset(out, 0, 6 * sizeof out[0]); return; }
   out[0] = r->blocks; out[1] = r->flushes; out[2] = r->runs; out[3] = r->steps;
   out[4] = r->bytes; out[5] = r->uncompilable;
}

#else   /* not a Thumb-2 target: no recompiler */

void V810::RecStats(uint32 out[6]) { memset(out, 0, 6 * sizeof out[0]); }

void V810::RecFlush(void) {}
bool V810::RecInit(uint8 *code, uint32 size) { (void)code; (void)size; return false; }
void V810::Run_Rec(int32 MDFN_FASTCALL (*event_handler)(const v810_timestamp_t timestamp)) { Run_Fast(event_handler); }

#endif
