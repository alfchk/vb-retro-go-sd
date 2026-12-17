#ifdef VB_TSLOG
#include <stdio.h>
extern "C" { int vb_tslog_on; }
static int fr_ts;
#endif
/*
 * The Virtual Boy as a machine (vb_machine.h): Beetle VB's libretro.cpp
 * without libretro. Mednafen - Multi-system Emulator, GPL v2 or later (see
 * COPYING). vb-retro-go-sd: no settings, cheats, 3D modes or VR; the ROM is
 * mapped where the caller has it (in flash on the console), not copied.
 */
#include <stdlib.h>
#include <string.h>

#include "mednafen/vb/vb.h"
#include "mednafen/vb/timer.h"
#include "mednafen/vb/vsu.h"
#include "mednafen/vb/vip.h"
#include "mednafen/vb/input.h"
#include "mednafen/hw_cpu/v810/v810_cpu.h"
#include "mednafen/masmem.h"
#include "mednafen/git.h"
#include "mednafen/state_helpers.h"
#include "vb_machine.h"

static Blip_Buffer sbuf[2];

static uint8 *WRAM = NULL;
static uint8 *GPRAM = NULL;
static uint32 GPRAM_Mask;
static uint8 *GPROM = NULL;
static uint8 *GPROM_copy = NULL;   /* a ROM under 64 KB, mirrored */
static uint32 GPROM_Mask;

V810 *VB_V810 = NULL;

static uint32 VSU_CycleFix;
static uint8 WCR;
static int32 next_vip_ts, next_timer_ts, next_input_ts;
static uint32 IRQ_Asserted;
static uint16 pad_now;
static uint8 low_battery;

static INLINE void RecalcIntLevel(void)
{
   int i, ilevel = -1;

   for(i = 4; i >= 0; i--)
   {
      if(IRQ_Asserted & (1 << i))
      {
         ilevel = i;
         break;
      }
   }

   VB_V810->SetInt(ilevel);
}

extern "C" void VBIRQ_Assert(int source, bool assert)
{
   IRQ_Asserted &= ~(1 << source);

   if(assert)
      IRQ_Asserted |= 1 << source;

   RecalcIntLevel();
}

static uint8 HWCTRL_Read(v810_timestamp_t &timestamp, uint32 A)
{
   if(A & 0x3)
      return 0;

   switch(A & 0xFF)
   {
      case 0x18:
      case 0x1C:
      case 0x20:
         return TIMER_Read(timestamp, A);
      case 0x24:
         return WCR | 0xFC;
      case 0x10:
      case 0x14:
      case 0x28:
         return VBINPUT_Read(timestamp, A);
   }

   return 0;
}

static void HWCTRL_Write(v810_timestamp_t &timestamp, uint32 A, uint8 V)
{
   if(A & 0x3)
      return;

   switch(A & 0xFF)
   {
      case 0x18:
      case 0x1C:
      case 0x20:
         TIMER_Write(timestamp, A, V);
         break;
      case 0x24:
         WCR = V & 0x3;
         break;
      case 0x10:
      case 0x14:
      case 0x28:
         VBINPUT_Write(timestamp, A, V);
         break;
   }
}

uint8 MDFN_FASTCALL MemRead8(v810_timestamp_t &timestamp, uint32 A)
{
   A &= (1 << 27) - 1;

   switch(A >> 24)
   {
      case 0:
         return VIP_Read8(timestamp, A);
      case 2:
         return HWCTRL_Read(timestamp, A);
      case 5:
         return WRAM[A & 0xFFFF];
      case 6:
         if(GPRAM)
            return GPRAM[A & GPRAM_Mask];
         break;
      case 7:
         return GPROM[A & GPROM_Mask];
   }
   return 0;
}

/* Idle-loop skip (from Beetle VB, widened by vb-retro-go-sd): a loop that
 * reads XPSTTS again and again until the VIP is done has no effect but time,
 * so the clock is moved on by whole turns, up to the next event.
 * A turn may also count: some registers change by the same amount every
 * turn, and at most one direct memory write a turn, always at the same place,
 * changing it by the same amount (Wario Land: [0x0501b968]++). Once two turns
 * in a row have shown the same changes, skipping n turns adds n times them. */
static bool IdleSkip;
uint32 MemWriteCount;   /* vb-retro-go-sd : aussi compté par le recompilateur (RecSlowWrite) */
static struct
{
   bool valid;
   int seen;                         /* turns in a row with the same changes */
   uint32 pc, writes, dwrites, mwrites;
   uint16 value;
   v810_timestamp_t ts, period;
   uint32 regs[32], delta[32];
   uint8 *wptr; uint8 wsize;         /* the counter's place (dwrites == 1) */
   uint32 wval, wdelta;
} IdlePoll;

static void IdlePollReset(void)
{
   IdlePoll.valid = false;
}

static INLINE uint32 IdleMemGet(const uint8 *p, unsigned size)
{
   return size == 1 ? p[0] : size == 2 ? LoadU16_LE((const uint16 *)p) : LoadU32_LE((const uint32 *)p);
}

static INLINE void IdleMemSet(uint8 *p, unsigned size, uint32 v)
{
   if (size == 1) p[0] = v;
   else if (size == 2) StoreU16_LE((uint16 *)p, v);
   else StoreU32_LE((uint32 *)p, v);
}

#ifdef VB_STATS
#include <stdio.h>
unsigned long vbst_poll, vbst_same, vbst_regdiff, vbst_skip, vbst_noskip;
uint32 vbst_diffmask; int vbst_trace;
#endif

static NO_INLINE uint16 ReadXPSTTS(v810_timestamp_t &timestamp, uint32 A)
{
   const uint16 value  = VIP_Read16(timestamp, A);
   const uint32 pc     = VB_V810->GetPC();
   const uint32 writes = MemWriteCount + VB_V810->DataFastWrites;
   uint32 *regs        = VB_V810->GetPRArrayW();
   uint8 *wptr         = VB_V810->LastFastW;
   const uint8 wsize   = VB_V810->LastFastWSize;
   const uint32 dw     = writes - IdlePoll.writes;
   const v810_timestamp_t period = timestamp - IdlePoll.ts;
   bool same;
   int i;

#ifdef VB_STATS
   vbst_poll++;
   if (vbst_trace > 0) { vbst_trace--; printf("poll pc %08x val %04x ts %ld w %u\n", pc, value, (long)timestamp, writes); }
#endif
   if (!IdlePoll.valid || IdlePoll.pc != pc || IdlePoll.value != value || dw > 1
       || MemWriteCount != IdlePoll.mwrites              /* only direct RAM writes */
       || (dw == 1 && (!wptr || wptr != IdlePoll.wptr || wsize != IdlePoll.wsize))
       || period <= 0 || period >= 256)
   {
      IdlePoll.valid = true;
      IdlePoll.seen  = 0;
      goto keep;
   }

   /* the changes of this turn, compared with the turn before */
   same = IdlePoll.seen > 0 && dw == IdlePoll.dwrites && period == IdlePoll.period;
   for (i = 1; i < 32; i++)
   {
      const uint32 d = regs[i] - IdlePoll.regs[i];
      if (d != IdlePoll.delta[i]) same = false;
      IdlePoll.delta[i] = d;
   }
   if (dw == 1)
   {
      const uint32 d = IdleMemGet(wptr, wsize) - IdlePoll.wval;
      if (d != IdlePoll.wdelta) same = false;
      IdlePoll.wdelta = d;
   }
   IdlePoll.dwrites = dw;
   IdlePoll.period  = period;
   IdlePoll.seen    = same ? IdlePoll.seen + 1 : 1;
#ifdef VB_STATS
   vbst_same++;
#endif

   if (IdlePoll.seen >= 2)
   {
      v810_timestamp_t limit = VB_V810->GetEventNT();
      const int32 sbout = VIP_PollLimit(timestamp);

      if (sbout < limit)
         limit = sbout;
      if (limit > timestamp)
      {
         const int32 n = (limit - 1 - timestamp) / period;
         if (n > 0)
         {
            timestamp += n * period;
            for (i = 1; i < 32; i++)
               regs[i] += (uint32)n * IdlePoll.delta[i];
            if (dw == 1)
               IdleMemSet(wptr, wsize, IdleMemGet(wptr, wsize) + (uint32)n * IdlePoll.wdelta);
         }
#ifdef VB_STATS
         if (n > 0) vbst_skip++; else vbst_noskip++;
#endif
      }
   }

keep:
   IdlePoll.pc     = pc;
   IdlePoll.value  = value;
   IdlePoll.writes = writes;
   IdlePoll.mwrites = MemWriteCount;
   IdlePoll.ts     = timestamp;
   memcpy(IdlePoll.regs, regs, sizeof(IdlePoll.regs));
   IdlePoll.wptr   = wptr;
   IdlePoll.wsize  = wsize;
   if (wptr)
      IdlePoll.wval = IdleMemGet(wptr, wsize);
   return value;
}

uint16 MDFN_FASTCALL MemRead16(v810_timestamp_t &timestamp, uint32 A)
{
   A &= (1 << 27) - 1;

   switch(A >> 24)
   {
      case 0:
         if (IdleSkip && (A & 0x7FFFF) == 0x5F840)
            return ReadXPSTTS(timestamp, A);
         return VIP_Read16(timestamp, A);
      case 2:
         return HWCTRL_Read(timestamp, A);
      case 5:
         return LoadU16_LE((uint16 *)&WRAM[A & 0xFFFF]);
      case 6:
         if(GPRAM)
            return LoadU16_LE((uint16 *)&GPRAM[A & GPRAM_Mask]);
         break;
      case 7:
         return LoadU16_LE((uint16 *)&GPROM[A & GPROM_Mask]);
   }

   return 0;
}

void MDFN_FASTCALL MemWrite8(v810_timestamp_t &timestamp, uint32 A, uint8 V)
{
   MemWriteCount++;
   A &= (1 << 27) - 1;

   switch(A >> 24)
   {
      case 0:
         VIP_Write8(timestamp, A, V);
         break;
      case 1:
         VSU_Write((timestamp + VSU_CycleFix) >> 2, A, V);
         break;
      case 2:
         HWCTRL_Write(timestamp, A, V);
         break;
      case 5:
         WRAM[A & 0xFFFF] = V;
         break;
      case 6:
         if(GPRAM)
            GPRAM[A & GPRAM_Mask] = V;
         break;
   }
}

void MDFN_FASTCALL MemWrite16(v810_timestamp_t &timestamp, uint32 A, uint16 V)
{
   MemWriteCount++;
   A &= (1 << 27) - 1;

   switch(A >> 24)
   {
      case 0:
         VIP_Write16(timestamp, A, V);
         break;
      case 1:
         VSU_Write((timestamp + VSU_CycleFix) >> 2, A, V);
         break;
      case 2:
         HWCTRL_Write(timestamp, A, V);
         break;
      case 5:
         StoreU16_LE((uint16 *)&WRAM[A & 0xFFFF], V);
         break;
      case 6:
         if(GPRAM)
            StoreU16_LE((uint16 *)&GPRAM[A & GPRAM_Mask], V);
         break;
   }
}

static void FixNonEvents(void)
{
   if(next_vip_ts & 0x40000000)
      next_vip_ts   = VB_EVENT_NONONO;
   if(next_timer_ts & 0x40000000)
      next_timer_ts = VB_EVENT_NONONO;
   if(next_input_ts & 0x40000000)
      next_input_ts = VB_EVENT_NONONO;
}

static void EventReset(void)
{
   next_vip_ts   = VB_EVENT_NONONO;
   next_timer_ts = VB_EVENT_NONONO;
   next_input_ts = VB_EVENT_NONONO;
}

static INLINE int32 CalcNextTS(void)
{
   int32 next_timestamp = next_vip_ts;

   if(next_timestamp > next_timer_ts)
      next_timestamp  = next_timer_ts;
   if(next_timestamp > next_input_ts)
      next_timestamp  = next_input_ts;

   return next_timestamp;
}

static void RebaseTS(const v810_timestamp_t timestamp)
{
   next_vip_ts   -= timestamp;
   next_timer_ts -= timestamp;
   next_input_ts -= timestamp;
}

/* vb-retro-go-sd: the VIP column steps and the timer ticks are no longer events
 * (vip.c, timer.c), but a bit-string instruction still stops where it stopped
 * when they were: at the first of them after the instruction began. Its
 * resumption costs other cycles, so this keeps the timing identical. */
int32 VB_BstrLimit(int32 ts)
{
   int32 l = VIP_ColumnAfter(ts);
   const int32 t = TIMER_TickAfter(ts);
   if(t < l)
      l = t;
   return l;
}

extern "C" void VB_SetEvent(const int type, const v810_timestamp_t next_timestamp)
{
   if      (type == VB_EVENT_VIP)
      next_vip_ts = next_timestamp;
   else if (type == VB_EVENT_TIMER)
      next_timer_ts = next_timestamp;
   else if (type == VB_EVENT_INPUT)
      next_input_ts = next_timestamp;

   if(next_timestamp < VB_V810->GetEventNT())
      VB_V810->SetEventNT(next_timestamp);
}

#ifdef VB_EVSTATS
unsigned long vb_ev_count[4];
#endif
static int32 MDFN_FASTCALL EventHandler(const v810_timestamp_t timestamp)
{
#ifdef VB_EVSTATS
   vb_ev_count[0]++;
   if (timestamp >= next_vip_ts) vb_ev_count[1]++;
   if (timestamp >= next_timer_ts) vb_ev_count[2]++;
   if (timestamp >= next_input_ts) vb_ev_count[3]++;
#endif
   if (timestamp >= next_vip_ts)
      next_vip_ts = VIP_Update(timestamp);
   if (timestamp >= next_timer_ts)
      next_timer_ts = TIMER_Update(timestamp);
   if (timestamp >= next_input_ts)
      next_input_ts = VBINPUT_Update(timestamp);

   return CalcNextTS();
}

static void ForceEventUpdates(const v810_timestamp_t timestamp)
{
   next_vip_ts   = VIP_Update(timestamp);
   next_timer_ts = TIMER_Update(timestamp);
   next_input_ts = VBINPUT_Update(timestamp);

   VB_V810->SetEventNT(CalcNextTS());
}

static void VB_Power(void)
{
   int y;

   IdlePollReset();
   memset(WRAM, 0, 65536);

   VIP_Power();
   VSU_Power();
   TIMER_Power();
   VBINPUT_Power();

   for(y = 0; y < 2; y++)
      Blip_Buffer_clear(&sbuf[y], 1);

   EventReset();
   IRQ_Asserted = 0;
   RecalcIntLevel();
   VB_V810->Reset();

   VSU_CycleFix = 0;
   WCR = 0;

   ForceEventUpdates(0);
}

extern "C" void VB_ExitLoop(void)
{
   VB_V810->Exit();
}

/* One page of the map in each 128 MB mirror is enough: the CPU masks to 27
 * bits (v810_cpu.cpp, vb-retro-go-sd). */
static void map_region(unsigned region, uint32 length, uint8 **mem, uint8 *ext)
{
   uint32 addrs[256];
   unsigned n = 0;

   for(uint64 sub_A = (uint64)region << 24; sub_A < ((uint64)region + 1) << 24 && n < 256; sub_A += length)
      addrs[n++] = (uint32)sub_A;
   if(ext)
      VB_V810->SetFastMapExt(addrs, length, n, ext);
   else
      *mem = VB_V810->SetFastMap(addrs, length, n, NULL);
}

extern "C" int vb_load(const uint8_t *data, size_t size, int sample_rate)
{
   if(size != 256 && (size & (size - 1)))
      return 0;
   if(size < 256 || size > (1 << 24))
      return 0;

   VB_V810 = new V810();
   VB_V810->Init(V810_EMU_MODE_FAST, true);
   IdleSkip = true;

   VB_V810->SetMemReadHandlers(MemRead8, MemRead16, NULL);
   VB_V810->SetMemWriteHandlers(MemWrite8, MemWrite16, NULL);
   VB_V810->SetIOReadHandlers(MemRead8, MemRead16, NULL);
   VB_V810->SetIOWriteHandlers(MemWrite8, MemWrite16, NULL);

   for(int i = 0; i < 256; i++)
   {
      VB_V810->SetMemReadBus32(i, false);
      VB_V810->SetMemWriteBus32(i, false);
   }

   map_region(5, 65536, &WRAM, NULL);
   if(!WRAM)
      return 0;

   GPROM_Mask = (size < 65536) ? (65536 - 1) : (size - 1);
   if(size < 65536)
   {
      GPROM_copy = (uint8 *)malloc(65536);
      if(!GPROM_copy)
         return 0;
      for(size_t i = 0; i < 65536; i += size)
         memcpy(GPROM_copy + i, data, size);
      GPROM = GPROM_copy;
   }
   else
      GPROM = (uint8 *)data;
   map_region(7, GPROM_Mask + 1, NULL, GPROM);

   GPRAM_Mask = 0xFFFF;
   map_region(6, GPRAM_Mask + 1, &GPRAM, NULL);
   if(GPRAM)
      memset(GPRAM, 0, GPRAM_Mask + 1);

   VIP_Init();
   VSU_Init(&sbuf[0], &sbuf[1]);
   VBINPUT_Init();
   VIP_Set3DMode(VB3DMODE_SIDEBYSIDE, false, 1, 0);
   VIP_SetParallaxDisable(false);
   VIP_SetDefaultColor(0xFF0000);
   VIP_SetInstantDisplayHack(false);
   VIP_SetAllowDrawSkip(true);
   VBINPUT_SetInstantReadHack(false);

   VBINPUT_SetInput(0, "gamepad", &pad_now);
   VBINPUT_SetInput(1, "gamepad", &low_battery);

   for(int y = 0; y < 2; y++)
   {
      Blip_Buffer_set_sample_rate(&sbuf[y], sample_rate, 50);
      Blip_Buffer_set_clock_rate(&sbuf[y], (long)(VB_MASTER_CLOCK / 4));
      Blip_Buffer_bass_freq(&sbuf[y], 20);
   }

   VB_Power();

   /* loads and stores of WRAM, cartridge RAM and ROM go straight to memory */
   for (unsigned r = 0; r < 8; r++)
      VB_V810->SetDataFast(r, NULL, 0, false);
   VB_V810->DataFastWrites = 0;
   VB_V810->SetDataFast(5, WRAM, 0xFFFF, true);
   VB_V810->SetDataFast(7, GPROM, GPROM_Mask, false);
   if (GPRAM)
      VB_V810->SetDataFast(6, GPRAM, GPRAM_Mask, true);
   return 1;
}

/* vb-retro-go-sd: the V810 recompiler, its code in `code` (executable RAM) */
extern "C" int vb_rec_init(uint8_t *code, uint32_t size)
{
   return VB_V810 && VB_V810->RecInit(code, size);
}

#ifdef VB_REC_TEST
void rec_test_print(V810 *cpu);
#endif
extern "C" void vb_rec_stats(uint32_t out[6])
{
   VB_V810->RecStats(out);
#ifdef VB_REC_TEST
   rec_test_print(VB_V810);
#endif
}

extern "C" void vb_unload(void)
{
   if(VB_V810)
   {
      VB_V810->Kill();
      delete VB_V810;
      VB_V810 = NULL;
   }
   free(GPROM_copy);
   GPROM_copy = NULL;
}

/* save states (Mednafen's format, state.c) */
extern "C" int StateAction(StateMem *sm, int load, int data_only)
{
   IdlePollReset();
   const v810_timestamp_t timestamp = VB_V810->v810_timestamp;
   int ret = 1;

   SFORMAT StateRegs[] =
   {
      SFARRAY(WRAM, 65536),
      SFARRAY(GPRAM, GPRAM_Mask ? (GPRAM_Mask + 1) : 0),
      SFVARN(WCR, "WCR"),
      SFVARN(IRQ_Asserted, "IRQ_Asserted"),
      SFVARN(VSU_CycleFix, "VSU_CycleFix"),
      SFEND
   };

   ret &= MDFNSS_StateAction(sm, load, data_only, StateRegs, "MAIN", false);
   ret &= VB_V810->StateAction(sm, load, data_only);
   ret &= VSU_StateAction(sm, load, data_only);
   ret &= TIMER_StateAction(sm, load, data_only);
   ret &= VBINPUT_StateAction(sm, load, data_only);
   ret &= VIP_StateAction(sm, load, data_only);

   if(load)
   {
      VSU_CycleFix &= 3;
      ForceEventUpdates(timestamp);
   }
   return ret;
}

extern "C" int vb_state_save(void *file)
{
   StateMem st;
   memset(&st, 0, sizeof(st));
   st.file = file;
   return MDFNSS_SaveSM(&st, 0, 0, NULL, NULL, NULL);
}

extern "C" int vb_state_load(void *file, long size)
{
   StateMem st;
   memset(&st, 0, sizeof(st));
   st.file = file;
   st.len  = (uint32)size;
   return MDFNSS_LoadSM(&st, 0, 0);
}

extern "C" void vb_reset(void)
{
   VB_Power();
}

extern "C" void vb_set_output(uint8_t *pixels, int pitch, int width)
{
   VIP_SetGWOutput(pixels, pitch, width);
}

extern "C" void vb_brightness(int out[4])
{
   VIP_GetBrightness(out);
}

extern "C" uint8_t *vb_sram(size_t *size)
{
   *size = GPRAM ? GPRAM_Mask + 1 : 0;
   return GPRAM;
}

extern "C" int vb_frame(uint16_t pad, int16_t *sound, int max)
{
   EmulateSpecStruct espec;
   v810_timestamp_t v810_timestamp;
   int n = 0;

   memset(&espec, 0, sizeof(espec));
   pad_now = pad;
   low_battery = 0;

   VBINPUT_Frame();
   VIP_StartFrame(&espec);

   v810_timestamp = VB_V810->Run(EventHandler);
#ifdef VB_TSLOG
   { vb_tslog_on = fr_ts + 1 >= 4 && fr_ts + 1 <= 4; static int fr; fr = fr_ts++; uint32 h = 0; const uint32 *r = VB_V810->GetPRArrayW(); for (int i = 0; i < 32; i++) h = h * 31 + r[i];
     for (int i = 0; i < 65536; i += 4) h = h * 31 + *(uint32 *)(WRAM + i);
     printf("F%d ts %ld pc %08x h %08x\n", fr, (long)v810_timestamp, VB_V810->GetPC(), h); }
#endif

   FixNonEvents();
   ForceEventUpdates(v810_timestamp);

   VSU_EndFrame((v810_timestamp + VSU_CycleFix) >> 2);

   for(int y = 0; y < 2; y++)
   {
      Blip_Buffer_end_frame(&sbuf[y], (v810_timestamp + VSU_CycleFix) >> 2);
      if(sound)
         n = Blip_Buffer_read_samples(&sbuf[y], sound + y, max);
      else
         Blip_Buffer_clear(&sbuf[y], 0);
   }

   VSU_CycleFix = (v810_timestamp + VSU_CycleFix) & 3;

   TIMER_ResetTS();
   VBINPUT_ResetTS();
   VIP_ResetTS();

   RebaseTS(v810_timestamp);

   VB_V810->ResetTS(0);
   IdlePollReset();
   return n;
}
