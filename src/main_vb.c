/*
 * Virtual Boy core for Retro-Go SD: the platform layer.
 *
 * The machine is Beetle VB (Mednafen, GPL v2) behind src/vb_machine.h. Here:
 *
 *   the ROM     cached in the external flash by the firmware, and mapped
 *               from there (it is only read)
 *   the RAM     the VB's 64 KB of work RAM and 64 KB of cartridge RAM in the
 *               LUT8 bonus (vb_alloc); the VIP's 256 KB in RAM_EMU
 *   the screen  8-bit indexed (LUT8): the VIP writes the left eye's shades
 *               (0-3) straight into the frame buffer, 384 -> 320 wide (one
 *               column in six left out), 224 lines centred; the 4 palette
 *               entries follow the VIP's brightness every frame
 *   the sound   the VSU's stereo, mixed to mono, one frame at a time
 *   the saves   /data/vb/<game>.sav (the cartridge RAM), written a second
 *               after the game last changed it; save states in Mednafen's
 *               format, written straight to the file
 *
 * Games: /roms/vb/, .vb files. Buttons: the d-pad is the left d-pad, A and B are
 * A and B, GAME is START, TIME is SELECT; on the Zelda console START and
 * SELECT are the R and L triggers.
 */
#include <odroid_system.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>

#include "main.h"
#include "stm32h7xx.h"
#include "gw_lcd.h"
#include "gw_malloc.h"
#include "common.h"
#include "rom_manager.h"
#include "odroid_settings.h"
#include "appid.h"
#include "rg_storage.h"
#include "gw_core_bridge.h"

#include "vb_machine.h"

bool get_ofw_is_mario(void);

#define AUDIO_RATE   32000
#define AUDIO_FRAME  640                     /* samples a frame: 32000 / 50 */
#define BLIP_RATE    32170                   /* AUDIO_FRAME * 50.27: a frame's worth */
#define SAVE_DIR     "/data/vb"

static bool isZelda;
static odroid_gamepad_state_t joystick;

/* ------------------------------------------------------------------ */
/* memory                                                              */
/* ------------------------------------------------------------------ */

/* The LUT8 bonus first (what the frame buffers left of their pool), then
 * RAM_EMU. Zeroed, never freed. */
static uint8_t *bonus;
static size_t bonus_left;

void *vb_alloc(size_t size)
{
  size = (size + 7) & ~7u;
  void *p = NULL;
  if (bonus && size <= bonus_left) {
    p = bonus;
    memset(p, 0, size);
    bonus += size;
    bonus_left -= size;
  }
  if (!p && size <= ram_get_free_size()) p = ram_calloc(1, size);
  if (!p) printf("VB: out of memory (%u bytes)\n", (unsigned)size);
  return p;
}

/* ------------------------------------------------------------------ */
/* the cartridge RAM                                                   */
/* ------------------------------------------------------------------ */

static char sav_path[300];
static uint32_t sav_hash;
static int sav_countdown;

static uint32_t sram_hash(void)
{
  size_t n;
  const uint8_t *p = vb_sram(&n);
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
  return h;
}

static void sram_load(void)
{
  const char *name = strrchr(ACTIVE_FILE->path, '/');
  name = name ? name + 1 : ACTIVE_FILE->path;
  snprintf(sav_path, sizeof sav_path, SAVE_DIR "/%s", name);
  char *dot = strrchr(sav_path, '.');
  if (dot && dot > strrchr(sav_path, '/')) *dot = 0;
  strncat(sav_path, ".sav", sizeof sav_path - strlen(sav_path) - 1);

  size_t n;
  uint8_t *p = vb_sram(&n);
  FILE *f = fopen(sav_path, "rb");
  if (f) {
    size_t got = fread(p, 1, n, f);
    fclose(f);
    printf("VB: %s, %u bytes\n", sav_path, (unsigned)got);
  }
  sav_hash = sram_hash();
}

static void sram_save(void)
{
  uint32_t h = sram_hash();
  if (h == sav_hash) return;
  size_t n;
  const uint8_t *p = vb_sram(&n);
  rg_storage_mkdir(SAVE_DIR);
  FILE *f = fopen(sav_path, "wb");
  if (!f) return;
  bool ok = fwrite(p, 1, n, f) == n;
  if (fclose(f)) ok = false;
  if (ok) sav_hash = h;
}

/* every 50 frames: a changed RAM is written once it has stayed the same
 * for a second, or at the latest a minute after it first changed (some
 * games, Wario Land, change it all the time while playing: a write takes
 * ~130 ms). The firmware also saves it when the game is left. */
static uint32_t sav_last;

static void sram_frame(unsigned frame)
{
  if (frame % 50) return;
  uint32_t h = sram_hash();
  if (h == sav_hash) { sav_countdown = 0; sav_last = h; return; }
  bool stable = h == sav_last;
  sav_last = h;
  if (stable || ++sav_countdown >= 60) { sram_save(); sav_countdown = 0; }
}

/* ------------------------------------------------------------------ */
/* screen                                                              */
/* ------------------------------------------------------------------ */

#define TOP 8                                /* (240 - 224) / 2 */
#define BLACK 4                              /* the borders' index */
static uint32_t clut[8];

static void vb_palette(void)
{
  int br[4];
  vb_brightness(br);
  for (int i = 0; i < 4; i++) clut[i] = (uint32_t)br[i] << 16;   /* red */
  clut[BLACK] = 0;
  lcd_set_clut(clut, 8);
}

static void vb_borders(uint8_t *fb)
{
  memset(fb, BLACK, 320 * TOP);
  memset(fb + 320 * (TOP + 224), BLACK, 320 * (240 - TOP - 224));
}

/* the last picture again (the menu draws over the active buffer) */
static void vb_repaint(void)
{
  lcd_clone();
  vb_palette();
  common_ingame_overlay();
}

static void *vb_screenshot(void)
{
  lcd_clone();
  vb_palette();
  return lcd_get_active_buffer();
}

/* ------------------------------------------------------------------ */
/* input, sound                                                        */
/* ------------------------------------------------------------------ */

static uint16_t vb_pad(const odroid_gamepad_state_t *j)
{
  uint16_t p = 0;
  if (j->values[ODROID_INPUT_UP])    p |= VB_PAD_LU;
  if (j->values[ODROID_INPUT_DOWN])  p |= VB_PAD_LD;
  if (j->values[ODROID_INPUT_LEFT])  p |= VB_PAD_LL;
  if (j->values[ODROID_INPUT_RIGHT]) p |= VB_PAD_LR;
  if (j->values[ODROID_INPUT_A])     p |= VB_PAD_A;
  if (j->values[ODROID_INPUT_B])     p |= VB_PAD_B;
  if (j->values[ODROID_INPUT_START]) p |= VB_PAD_START;
  if (j->values[ODROID_INPUT_SELECT]) p |= VB_PAD_SELECT;
  if (isZelda) {
    if (j->values[ODROID_INPUT_X]) p |= VB_PAD_R;
    if (j->values[ODROID_INPUT_Y]) p |= VB_PAD_L;
  }
  return p;
}

static int16_t snd[1024 * 2];

static void vb_sound(int n)
{
  int16_t *out = audio_get_active_buffer();
  int len = audio_get_buffer_length();
  if (common_emu_sound_loop_is_muted()) {
    memset(out, 0, len * sizeof(int16_t));
    return;
  }
  int32_t vol = common_emu_sound_get_volume();
  int16_t last = 0;
  for (int i = 0; i < len; i++) {
    if (i < n) {
      int32_t s = ((snd[2 * i] + snd[2 * i + 1]) / 2 * vol) >> 8;
      last = s > 32767 ? 32767 : s < -32768 ? -32768 : s;
    }
    out[i] = last;                           /* (a frame short: the last sample again) */
  }
}

/* ------------------------------------------------------------------ */
/* save states, menu                                                   */
/* ------------------------------------------------------------------ */

static bool vb_save_state(const char *path)
{
  if (!path) return false;
  sram_save();
  FILE *f = fopen(path, "wb");
  if (!f) return false;
  bool ok = vb_state_save(f);
  if (fclose(f)) ok = false;
  printf("VB: state %s %s\n", path, ok ? "written" : "NOT WRITTEN");
  return ok;
}

static bool vb_load_state(const char *path)
{
  if (!path) return false;
  FILE *f = fopen(path, "rb");
  if (!f) return false;
  fseek(f, 0, SEEK_END);
  long size = ftell(f);
  fseek(f, 0, SEEK_SET);
  bool ok = vb_state_load(f, size);
  fclose(f);
  if (!ok) vb_reset();                       /* half of it may be in */
  printf("VB: state %s %s\n", path, ok ? "read" : "NOT READ");
  return ok;
}

/* the speed over the last 2 seconds (100 frames), shown in the menu */
static char speed_str[16] = "-";
static uint32_t speed_t0;

static void speed_frame(unsigned frame)
{
  if (frame % 100) return;
  uint32_t t = HAL_GetTick();
  if (speed_t0 && t > speed_t0)
    snprintf(speed_str, sizeof speed_str, "%lu%%", (unsigned long)(100u * 2000u / (t - speed_t0)));
  speed_t0 = t;
}

static bool vb_menu_speed(odroid_dialog_choice_t *option, odroid_dialog_event_t event, uint32_t repeat)
{
  (void)option; (void)event; (void)repeat;
  return false;
}

static bool vb_menu_reset(odroid_dialog_choice_t *option, odroid_dialog_event_t event, uint32_t repeat)
{
  (void)option; (void)repeat;
  if (event == ODROID_DIALOG_ENTER) vb_reset();
  return event == ODROID_DIALOG_ENTER;
}

static void vb_sleep_wake_up(void)
{
  if (odroid_settings_cpu_oc_level_get() == 0) {
    SystemClock_Config(2);
    odroid_audio_init(odroid_audio_sample_rate_get());
    audio_start_playing_full_length(audio_get_buffer_full_length());
  }
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

int app_main_vb(uint8_t load_state, uint8_t start_paused, int8_t save_slot)
{
  printf("VB start\n");
  /* as the Mega-CD core: the CPU's top stock-safe clock when none is set */
  if (odroid_settings_cpu_oc_level_get() == 0)
    SystemClock_Config(2);

  odroid_system_init(APPID_CORE, AUDIO_RATE);
  odroid_system_emu_init(&vb_load_state, &vb_save_state, &vb_screenshot, NULL,
                         &vb_sleep_wake_up, &sram_save, NULL);
  if (start_paused) {
    common_emu_state.pause_after_frames = 2;
    odroid_audio_mute(true);
  } else {
    common_emu_state.pause_after_frames = 0;
  }
  isZelda = !get_ofw_is_mario();

  lcd_setup_framebuffers(LCD_MODE_LUT8);
  lcd_clear_buffers();
  {
    size_t size = 0;
    lcd_get_bonus_pool(&bonus, &size);
    bonus_left = size;
    printf("VB: free: LUT8 bonus %u KB, RAM_EMU %u KB, AHB %u KB\n", (unsigned)(size >> 10),
           (unsigned)(ram_get_free_size() >> 10), (unsigned)(ahb_get_free_size() >> 10));
  }

  uint32_t size = 0;
  const uint8_t *rom = odroid_overlay_cache_file_in_flash(ACTIVE_FILE->path, &size, false);
  if (!rom || !vb_load(rom, size, BLIP_RATE)) {
    printf("VB: %s is not a Virtual Boy game (%u bytes)\n", ACTIVE_FILE->path, (unsigned)size);
    odroid_system_switch_app(0);
    return 0;
  }
  sram_load();
  {
    /* the V810 recompiler: its code in the ITCM (64 KB, free in SD builds).
     * The pool may start at address 0: a first word set aside keeps the
     * code off it. */
    size_t n = itc_get_free_size();
    uint8_t *code = NULL;
    if (n >= 16 * 1024) {
      (void)itc_malloc(8);
      n = itc_get_free_size() & ~7u;
      code = itc_malloc(n);
    }
    printf("VB: recompiler %s (%u KB at %p)\n", code && vb_rec_init(code, n) ? "on" : "off",
           (unsigned)(n >> 10), (void *)code);
  }
  printf("VB: left: bonus %u, RAM_EMU %u, AHB %u\n", (unsigned)bonus_left,
         (unsigned)ram_get_free_size(), (unsigned)ahb_get_free_size());

  common_emu_state.frame_time_10us = (uint16_t)(100000 / 50);
  audio_start_playing(AUDIO_FRAME);

  if (load_state) odroid_system_emu_load_state(save_slot);

  odroid_dialog_choice_t options[] = {
    {300, "Reset", NULL, 1, &vb_menu_reset},
    {301, "Speed", speed_str, 0, &vb_menu_speed},
    ODROID_DIALOG_CHOICE_LAST
  };
  unsigned frame = 0;

  while (true) {
    wdog_refresh();
    bool drawFrame = common_emu_frame_loop();
    odroid_input_read_gamepad(&joystick);
    common_emu_input_loop(&joystick, options, &vb_repaint);
    common_emu_input_loop_handle_turbo(&joystick);

    /* the VIP writes the last frame's picture while this one runs */
    uint8_t *fb = drawFrame ? lcd_get_active_buffer() : NULL;
    if (fb) vb_borders(fb);
    vb_set_output(fb ? fb + 320 * TOP : NULL, 320, 320);
    int n = vb_frame(vb_pad(&joystick), snd, 1024);
    vb_sound(n);

    if (fb) {
      vb_palette();
      common_ingame_overlay();
      lcd_swap();
    }
    sram_frame(++frame);
    speed_frame(frame);
    common_emu_sound_sync(false);
  }
  return 0;
}
