/* The Virtual Boy machine (src/vb_machine.cpp) on a PC: runs a ROM, writes
 * the left eye at the asked frames (PGM, the shade scaled by the frame's
 * brightness) and the sound (WAV), and the time it took.
 *   vb_host rom.vb outdir "f1 f2 ..." [width] [start-press frames...]   */
#ifdef VB_FBSTATS
extern "C" unsigned long vip_fb_reads[2];
#endif
#ifdef VB_EVSTATS
extern unsigned long vb_ev_count[4];
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <vector>
#include "vb_machine.h"
#ifdef VB_OPSTATS
unsigned long vbop_count[256], vbop_region[8];
#endif
#ifdef VB_STATS
extern unsigned long vbst_poll, vbst_same, vbst_regdiff, vbst_skip, vbst_noskip;
extern uint32_t vbst_diffmask; extern int vbst_trace;
#endif

int main(int argc, char **argv)
{
   if (argc < 4) { fprintf(stderr, "vb_host rom.vb outdir \"frames\" [width] [start frames...]\n"); return 1; }
   FILE *f = fopen(argv[1], "rb");
   if (!f) { perror(argv[1]); return 1; }
   fseek(f, 0, SEEK_END); long n = ftell(f); rewind(f);
   std::vector<uint8_t> rom(n);
   if (fread(rom.data(), 1, n, f) != (size_t)n) return 1;
   fclose(f);
   int width = argc > 4 ? atoi(argv[4]) : 384;
   std::vector<int> shots, starts;
   { char *s = strdup(argv[3]); for (char *t = strtok(s, " "); t; t = strtok(NULL, " ")) shots.push_back(atoi(t)); }
   for (int i = 5; i < argc; i++) starts.push_back(atoi(argv[i]));
   int last = 0; for (int s : shots) if (s > last) last = s;

   if (!vb_load(rom.data(), rom.size(), 32000)) { fprintf(stderr, "not a VB ROM\n"); return 1; }
#ifdef VB_REC_TEST
   /* away from the data (QEMU translates again pages that are written) */
   uint8_t *rec_code = (uint8_t *)0x00380000;
   printf("recompiler: %s\n", vb_rec_init(rec_code, 64 * 1024) ? "on" : "NOT AVAILABLE");
#endif
   static uint8_t pix[384 * 224];
   vb_set_output(pix, 384, width);
   static int16_t snd[2048 * 2];
   std::vector<int16_t> wav;
   clock_t t0 = clock();
   for (int fr = 1; fr <= last; fr++) {
      uint16_t pad = 0;
      for (int s : starts) if (fr >= s && fr < s + 6) pad |= VB_PAD_START;
      { static int a = -1; if (a < 0) { const char *e = getenv("VB_A"); a = e ? atoi(e) : 0; }
        if (a && fr >= a && (fr / 8) % 2) pad |= VB_PAD_A | VB_PAD_START;
        const char *r = getenv("VB_RIGHT"); if (r && fr >= atoi(r)) pad |= VB_PAD_LR; }
#ifdef VB_STATS
      if (fr == 1400) vbst_trace = 60;
#endif
      int k = vb_frame(pad, snd, 2048);
#ifdef VB_SRAMSTATS
      if (fr % 50 == 0) { int f = fr;
         static uint32_t last; static int changes, checks; size_t n; const uint8_t *q = vb_sram(&n);
         uint32_t h = 2166136261u; for (size_t i = 0; i < n; i++) h = (h ^ q[i]) * 16777619u;
         checks++; if (h != last) changes++; last = h;
         if (f % 1000 == 0) printf("frame %d: sram %u bytes, changed at %d of %d checks\n", f, (unsigned)n, changes, checks);
      }
#endif
#ifdef VB_STATS
      if (fr % 100 == 0) {
         printf("fr %5d poll %7lu same %7lu skip %6lu noskip %5lu regdiff mask %08x\n", fr, vbst_poll, vbst_same, vbst_skip, vbst_noskip, (unsigned)vbst_diffmask);
         vbst_poll = vbst_same = vbst_skip = vbst_noskip = 0; vbst_diffmask = 0;
      }
#endif
      wav.insert(wav.end(), snd, snd + 2 * k);
      for (int s : shots) if (s == fr) {
         int br[4]; vb_brightness(br);
         char p[512]; snprintf(p, sizeof p, "%s/vb_%05d.pgm", argv[2], fr);
         FILE *o = fopen(p, "wb"); fprintf(o, "P5\n%d 224\n255\n", width);
         for (int y = 0; y < 224; y++) for (int x = 0; x < width; x++) fputc(br[pix[y * 384 + x] & 3], o);
         fclose(o);
      }
   }
   double sec = (double)(clock() - t0) / CLOCKS_PER_SEC;
#ifdef VB_OPSTATS
   { FILE *o = fopen("opstats.txt", "a"); fprintf(o, "%s", argv[1]); for (int i = 0; i < 256; i++) fprintf(o, " %lu", vbop_count[i]); for (int i = 0; i < 8; i++) fprintf(o, " %lu", vbop_region[i]); fprintf(o, "\n"); fclose(o); }
#endif
   printf("%d frames in %.2f s: %.1f x real time\n", last, sec, last / VB_FPS / sec);
   char p[512]; snprintf(p, sizeof p, "%s/vb.wav", argv[2]);
   FILE *o = fopen(p, "wb");
   uint32_t bytes = wav.size() * 2, v;
   fwrite("RIFF", 1, 4, o); v = 36 + bytes; fwrite(&v, 4, 1, o); fwrite("WAVEfmt ", 1, 8, o);
   v = 16; fwrite(&v, 4, 1, o); uint16_t h[2] = { 1, 2 }; fwrite(h, 2, 2, o);
   v = 32000; fwrite(&v, 4, 1, o); v = 32000 * 4; fwrite(&v, 4, 1, o); h[0] = 4; h[1] = 16; fwrite(h, 2, 2, o);
   fwrite("data", 1, 4, o); fwrite(&bytes, 4, 1, o); fwrite(wav.data(), 2, wav.size(), o); fclose(o);
#ifdef VB_REC_TEST
   { snprintf(p, sizeof p, "%s/rec.bin", argv[2]); FILE *o = fopen(p, "wb"); fwrite(rec_code, 1, 64 * 1024, o); fclose(o);
     extern uint32_t *rec_log, rec_log_n;
     snprintf(p, sizeof p, "%s/reclog.bin", argv[2]); o = fopen(p, "wb"); fwrite(rec_log, 4, rec_log_n, o); fclose(o);
     uint32_t st[6]; vb_rec_stats(st);
     printf("blocks %lu flushes %lu runs %lu steps %lu code %lu collisions %lu\n", (unsigned long)st[0], (unsigned long)st[1], (unsigned long)st[2], (unsigned long)st[3], (unsigned long)st[4], (unsigned long)st[5]); }
#endif
#ifdef VB_VIPSTATS
   { extern unsigned long vip_acc[2][128]; for (int w = 0; w < 2; w++) { printf(w ? "ecritures:" : "lectures:"); for (int i = 0; i < 128; i++) if (vip_acc[w][i] > 100000) printf(" %05x:%lu", i << 12, vip_acc[w][i]); printf("\n"); } }
#endif
#ifdef VB_EVSTATS
   printf("events %lu: vip %lu timer %lu input %lu\n", vb_ev_count[0], vb_ev_count[1], vb_ev_count[2], vb_ev_count[3]);
#endif
#ifdef VB_FBSTATS
   { printf("FB reads: left %lu right %lu\n", vip_fb_reads[0], vip_fb_reads[1]); }
#endif
   vb_unload();
   return 0;
}

/* the console's allocator (main_vb.c): plain calloc here */
extern "C" void *vb_alloc(size_t size) { return calloc(1, size); }
