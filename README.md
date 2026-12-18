# Virtual Boy for the Game & Watch (Retro-Go SD)

A Virtual Boy core for Retro-Go SD, based on Beetle VB (Mednafen).
The Virtual Boy's NEC V810 CPU runs through a recompiler that translates it to
Thumb-2 code, with exactly the same results as the original interpreter.
All 26 tested games run at full speed on the console.

## Usage

- **The core:** `vb.bin` in `/cores/`.
- **The games:** `.vb` files in `/roms/vb/`. No BIOS needed: the Virtual Boy has none.
- **The screen:** the left eye, in red as on the original console, scaled from
  384 to 320 pixels wide. One column in six is merged into the previous one
  (the brighter pixel is kept), so one-pixel-wide lines are not lost.
- **The buttons:**
  - the D-pad is the Virtual Boy's left D-pad;
  - A and B are A and B;
  - GAME is START, TIME is SELECT;
  - on the Zelda console, START and SELECT are the R and L triggers.
  - The right D-pad is not mapped yet.
- **Saves:** the cartridge RAM goes to `/data/vb/<game>.sav` once it has stayed
  unchanged for a second (at most once a minute while a game keeps changing it),
  and when leaving the game.
- **Retro-Go states** (Save & Continue, Reload…) are supported.
- **The menu:** "Reset", and "Speed": the speed over the last two seconds
  (100 % = full speed).

## Speed

- **V810 recompiler** (`src/mednafen/hw_cpu/v810/v810_rec.cpp`): hot code is
  compiled to Thumb-2 into the free ITCM, with exact cycle timing; cold code and
  unsupported instructions go through the interpreter.
- **Fewer events:** the VIP and the timer only stop the CPU when something the
  game can see changes, instead of every screen column (50 times fewer events).
- **Drawing:** only the eye shown on the screen is drawn (both eyes again as soon
  as a game reads back the hidden one); sprites are sorted once per 8-line block.
- **Direct access** from compiled code to the VIP's DRAM and character memory.

On the PC and in QEMU, pictures and sound are identical to the original
Beetle VB for all 26 tested games.

## Building

    make            # vb.bin (arm-none-eabi-gcc in the PATH)
    make host       # host/vb_host: the same machine on the PC

`host/vb_host game.vb folder "300 600" [384|320] [frames where START is pressed...]`
writes the left eye at the requested frames (PGM) and the sound (WAV).

## Where the code comes from

- `src/mednafen/`: Beetle VB (libretro/beetle-vb-libretro, commit 3d8052c),
  GPL v2 (see `COPYING`). Changes are marked `vb-retro-go-sd` / `VB_GW`:
  the V810 memory map reduced to 27 address bits (8 KB instead of 256 KB),
  the ROM used in place (in flash), 8-bit output for the console's screen,
  no anaglyph (260 KB of tables), states written directly to the file,
  plus the recompiler and the speed changes above.
- `src/vb_machine.cpp`: Beetle VB's `libretro.cpp` without libretro.
- `src/main_vb.c`: the console side.
- `sdk/`: the megacd-retro-go-sd SDK (see `SDK_VERSION`).
