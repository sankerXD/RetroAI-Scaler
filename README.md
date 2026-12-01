<div align="center">

# RetroAI-Scaler

</div>

---

<div align="center">

<img src="pictures/icon.png" width="200" alt="RetroAI-Scaler">

**Real-time AI picture enhancement for RetroArch on Android handhelds**

[English](README.md) · [简体中文](README.zh-CN.md)

</div>

Retro games were drawn for tiny screens. On a modern handheld they get stretched
to fill a 1280×960 panel and end up soft and smeared. RetroAI-Scaler takes
RetroArch's picture at its **original resolution**, renders it with AI, and
paints the result back over the screen.

![Untouched, HD-2D and ESPCN compared](pictures/comparison.png)

## The app

![The main screen and the floating menu](pictures/ui.en.png)

The main screen is where you set things up and start the engine. The floating
menu is where you change how the picture looks — it rides over RetroArch while
you play, and **everything on it takes effect on the next frame**. Nothing needs
restarting.

## Features

### AI engines

| Engine | Best for | Cost |
| --- | --- | --- |
| **Pixel Edge Reconstruction** | 2D sprite art — GBA, GBC, FC, SFC, MD | free |
| **HD-2D Lighting** | 2D sprite art you want to look modernised | +1 frame |
| **ESPCN Fast / HQ** | PS1, 3D, gradients and dithering | +1 frame |
| **ESPCN Ultra** | flagship handhelds only | +1 frame |
| **GPU Sharpen** | a harder, more raw look | free |

Pixel Edge Reconstruction spots where a staircase of pixels was meant to be a
diagonal and rebuilds it as one, leaving flat areas and single-pixel details
alone. It costs nothing and is the right default for pixel art.

HD-2D leaves the artist's pixels exactly as they are and lights the scene from a
depth map it estimates — it makes a flat 2D game read as a lit diorama.

The ESPCN engines run a neural network on the picture. Pick the reconstruction
factor (1× to 6×) to match how large your screen draws the game; the menu shows
which one that is.

### Sharp at any size

The picture is always drawn at a **whole multiple** of the console's own
resolution. One game pixel lands on a whole number of screen pixels, so edges
stay crisp instead of being smeared across pixel boundaries. You do not have to
set this — it is worked out for your screen.

### CRT feel

Two sliders: **scanline strength** and **mask strength**. Both are off by
default. Turn them up as far as you like — the picture does not get darker or
muddier as you do, so "how much CRT" is purely a matter of taste rather than a
trade against brightness.

### Optional masks

The mask is the texture of the glass in front of the picture. Pick one under
**Mask type** in the floating menu, then set how strong it is.

| Mask | What it looks like | Suits |
| --- | --- | --- |
| **Off** | nothing | clean, modern |
| **Aperture** | fine vertical stripes, Trinitron style | most consoles |
| **Shadow** | staggered dots, a classic CRT tube | FC, SFC, MD |
| **Slot** | coarser brick-shaped slots | PS1, arcade |
| **Game Boy** | the chunky green dot matrix, with the drop shadow that makes those pixels look raised | GB |
| **Game Boy Color** | a finer colour cell grid and the washed-out look of a screen with no backlight | GBC, GBA |

### Everything is remembered per console

Engine, reconstruction factor, mask and every slider are saved separately for
each console. Switching from Game Boy to PS1 and back never means setting it up
again.

## Requirements

- Android 11 or newer, arm64
- **RetroArch** installed
- **Pegasus** as your frontend — games are launched from it
- Handheld class: Helio G90T and up (ESPCN Ultra needs a flagship GPU)

## Getting started

**1. Install and grant permissions**

Install the APK, open it, and grant the three permissions it lists: **overlay**,
**usage access** and **all files access**. The app tells you which are still
missing.

**2. One-time setup**

Open the **First-time setup** card and work through its two buttons:

- **1 · Install the core** — follow the on-screen instructions. In RetroArch:
  *Load Core → Install or Restore a Core*, pick the file it names, then
  *Load Core* again and select the entry ending in **(RetroAI)** so RetroArch
  registers it.
- **2 · Rewrite Pegasus entries** — press it and the app points your launcher's
  entries at the new core.

You only do this once. The card then shows how many consoles are set up, and
**Undo** puts everything back — the launcher entries and any RetroArch settings
this app wrote.

**3. Play**

Once setup is done, start the AI engine. It keeps working in the background —
you never need to turn it off, and it reconfigures itself when you switch
console.

> If anything ever goes wrong, `adb shell am force-stop com.retroai.scaler`
> clears it, and so does rebooting — the service never starts on its own.

## Consoles that need screen recording

A few cores draw their picture on the GPU (Dreamcast's Flycast, hardware-rendered
PS1 and Saturn cores). There is nothing to read from inside those, so the app
offers **screen-recording mode** instead, and tells you when that is the case.

Some platforms cannot be helped at all — Dreamcast, PSP, GameCube, Wii, DS and
3DS have native resolutions too large to fit an enhanced copy on the same screen.
The app says so and stops rather than leaving you with a broken layout.

## Settings

**Language** follows your system and can be overridden in the app.
**Check for updates** asks GitHub whether a newer release exists and opens the
release page in your browser if there is one. Nothing is downloaded or installed
behind your back.

## Building

```bash
./setup_toolchain.sh          # Android SDK / NDK / CMake / ncnn
./gradlew assembleDebug
```

## How it works

[AGENT.md](AGENT.md) is the engineering account: why each piece is built the way
it is, and — mostly — what happens when it is built the other way. Nearly every
section exists because something was measured and turned out wrong, so the
failed attempts are written up next to the fixes, with the numbers that decided
them.

The models, their training and the offline pipeline live in
[RetroAI-Model](https://github.com/sankerXD/RetroAI-Model).

## Credits

- [ncnn](https://github.com/Tencent/ncnn) — Tencent, BSD 3-Clause
- CRT mask geometry after Timothy Lottes' public-domain mask work
- Scale2x / AdvMAME2x edge rules by Andrea Mazzoleni
- Reflective LCD panel: illumination model after hunterk's `frontlit-reflective`
  (public domain), cell geometry measured by fishku in `authentic_gbc` (CC0),
  Game Boy Color colour matrix by Pokefan531 and hunterk (public domain) — all
  from [libretro/slang-shaders](https://github.com/libretro/slang-shaders)

## License

[GNU General Public License v3.0](LICENSE).

The libretro shim loads RetroArch's cores at runtime through `dlopen` and copies
no code from them, so the two stay separable — but this project ships under the
GPL in its own right, and any binary built from it must come with its source.

All app code and ESPCN models remain under GPL-3.0; the bundled
`retrodepth_base` depth weights (`app/src/main/assets/models/retrodepth_base.param`
and `.bin`) are distilled from `Depth-Anything-V2-Large` and distributed under
**CC-BY-NC-4.0** (non-commercial use only).
