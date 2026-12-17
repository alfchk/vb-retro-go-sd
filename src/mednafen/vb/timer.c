/* Mednafen - Multi-system Emulator
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */

#include "vb.h"
#include "timer.h"

#include "../state_helpers.h"

#define TC_TENABLE	0x01
#define TC_ZSTAT	   0x02
#define TC_ZSTATCLR	0x04
#define TC_TIMZINT	0x08
#define TC_TCLKSEL	0x10

static uint8 TimerControl;
static uint16 TimerReloadValue;
static uint16 TimerCounter;
static int32 TimerDivider;
static v810_timestamp_t TimerLastTS;
static bool TimerStatus, TimerStatusShadow;
static bool ReloadPending;

/* vb-retro-go-sd: the next time the timer needs an event. Between ticks
 * nothing the CPU sees changes but the counter, which TIMER_Read catches up
 * exactly; the interrupt only changes on the tick where the counter reaches
 * zero (TimerStatus becomes true). So the event is that tick, and none while
 * TimerStatus is already set (each tick asserts the same level again). The
 * original asked for an event at every tick (every 400 or 2000 cycles). */
static v810_timestamp_t TIMER_NextTS(v810_timestamp_t timestamp)
{
   const int32 period = (TimerControl & TC_TCLKSEL) ? 400 : 2000;
   uint32 c = TimerCounter;
   uint32 ticks;

   if(!(TimerControl & TC_TENABLE))
      return VB_EVENT_NONONO;
   if(TimerStatus && TimerStatusShadow)
      return VB_EVENT_NONONO;
   if(TimerStatus)                   /* cleared while at 0: the next tick sets the shadow again */
      return timestamp + TimerDivider;
   if(!c || ReloadPending)
      c = TimerReloadValue;
   ticks = c ? c : 1;                /* the tick where the counter reaches 0 */
   if(ticks > 0x8000)                /* far away: an event on the way (timestamps stay small) */
      ticks = 0x8000;
   return timestamp + TimerDivider + (int32)(ticks - 1) * period;
}

v810_timestamp_t TIMER_Update(v810_timestamp_t timestamp)
{
   int32 run_time = timestamp - TimerLastTS;

   if(TimerControl & TC_TENABLE)
   {
      TimerDivider -= run_time;
      while(TimerDivider <= 0)
      {
         if(!TimerCounter || ReloadPending)
         {
            TimerCounter = TimerReloadValue;
            ReloadPending = false;
         }

         if(TimerCounter)
            TimerCounter--;

         if(!TimerCounter || TimerStatus)
         {
            TimerStatusShadow = TimerStatus = true;
         }

         VBIRQ_Assert(VBIRQ_SOURCE_TIMER, TimerStatusShadow && (TimerControl & TC_TIMZINT));
         TimerDivider += (TimerControl & TC_TCLKSEL) ? 400 : 2000;
      }
   }

   TimerLastTS = timestamp;

   return TIMER_NextTS(timestamp);
}

/* the first timer tick after ts (see VB_BstrLimit) */
int32 TIMER_TickAfter(int32 ts)
{
   const int32 period = (TimerControl & TC_TCLKSEL) ? 400 : 2000;
   int32 b = TimerLastTS + TimerDivider;
   if(!(TimerControl & TC_TENABLE))
      return VB_EVENT_NONONO;
   if(ts >= b)
      b += ((ts - b) / period + 1) * period;
   return b;
}

void TIMER_ResetTS(void)
{
   TimerLastTS = 0;
}

uint8 TIMER_Read(const v810_timestamp_t timestamp, uint32 A)
{
   TIMER_Update(timestamp);

   switch(A & 0xFF)
   {
      case 0x18:
         return TimerCounter;
      case 0x1C:
         return TimerCounter >> 8;
      case 0x20:
         return TimerControl | (0xE0 | TC_ZSTATCLR) | (TimerStatus ? TC_ZSTAT : 0);
   }

   return 0;
}

void TIMER_Write(const v810_timestamp_t timestamp, uint32 A, uint8 V)
{
   if(A & 0x3)
      return;

   TIMER_Update(timestamp);

   switch(A & 0xFF)
   {
      case 0x18:
         TimerReloadValue &= 0xFF00;
         TimerReloadValue |= V;
         ReloadPending = true;
         break;

      case 0x1C:
         TimerReloadValue &= 0x00FF;
         TimerReloadValue |= V << 8;
         ReloadPending = true;
         break;

      case 0x20:
         if(V & TC_ZSTATCLR)
         {
            /* Faulty Z-Stat-Clr */
            if((TimerControl & TC_TENABLE) && TimerCounter == 0) { }
            else
               TimerStatus = false;
            TimerStatusShadow = false;
         }
         if((V & TC_TENABLE) && !(TimerControl & TC_TENABLE))
            TimerDivider = (V & TC_TCLKSEL) ? 400 : 2000;
         TimerControl = V & (0x10 | 0x08 | 0x01);

         if(!(TimerControl & TC_TIMZINT))
            TimerStatus = TimerStatusShadow = false;

         VBIRQ_Assert(VBIRQ_SOURCE_TIMER, TimerStatusShadow && (TimerControl & TC_TIMZINT));

         break;
   }
   /* a new reload value or control: the zero tick moves */
   VB_SetEvent(VB_EVENT_TIMER, TIMER_NextTS(timestamp));
}

void TIMER_Power(void)
{
   TimerLastTS       = 0;

   TimerCounter      = 0xFFFF;
   TimerReloadValue  = 0xFFFF;
   TimerDivider      = 2000;

   TimerStatus       = false;
   TimerStatusShadow = false;
   TimerControl      = 0;

   ReloadPending     = false;

   VBIRQ_Assert(VBIRQ_SOURCE_TIMER, false);
}

int TIMER_StateAction(StateMem *sm, int load, int data_only)
{
   SFORMAT StateRegs[] =
   {
      SFVARN(TimerCounter, "TimerCounter"),
      SFVARN(TimerReloadValue, "TimerReloadValue"),
      SFVARN(TimerDivider, "TimerDivider"),
      SFVARN_BOOL(TimerStatus, "TimerStatus"),
      SFVARN_BOOL(TimerStatusShadow, "TimerStatusShadow"),
      SFVARN(TimerControl, "TimerControl"),
      SFVARN_BOOL(ReloadPending, "ReloadPending"),
      SFEND
   };

   return MDFNSS_StateAction(sm, load, data_only, StateRegs, "TIMER", false);
}

uint32 TIMER_GetRegister(const unsigned int id, char *special, const uint32 special_len)
{
   switch(id)
   {
      case TIMER_GSREG_TCR:
         return TimerControl;
      case TIMER_GSREG_DIVCOUNTER:
         return TimerDivider;
      case TIMER_GSREG_RELOAD_VALUE:
         return TimerReloadValue;
      case TIMER_GSREG_COUNTER:
         return TimerCounter;
   }

   return 0xDEADBEEF;
}

void TIMER_SetRegister(const unsigned int id, const uint32 value)
{
   switch(id)
   {
      case TIMER_GSREG_TCR:
         TimerControl = value & (TC_TENABLE | TC_TIMZINT | TC_TCLKSEL);
         break;

      case TIMER_GSREG_DIVCOUNTER:
         TimerDivider = value % ((TimerControl & TC_TCLKSEL) ? 400 : 2000);
         break;

      case TIMER_GSREG_RELOAD_VALUE:
         TimerReloadValue = value;
         break;

      case TIMER_GSREG_COUNTER:
         TimerCounter = value;
         break;

   }
}
