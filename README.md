# PCSX-ReARMed for PS3 — Personal Fork (Snapshot)

## About this fork

This is a personal fork of PCSX-ReARMed for PlayStation 3, maintained for my own daily use. It is not an official release, and it is not affiliated with, or endorsed by, the original project.

This snapshot was built from the `ps3` branch. It is provided as-is, as a point-in-time snapshot, without any guarantee of further updates or long-term maintenance.

## A note on authorship

I wish to be clear about the origin of this work. This fork was developed with the assistance of an AI assistant, and I do not claim that the code herein was written solely by me.

The greatest credit belongs to **Calyps0man**, whose work made this fork possible. He built an extraordinarily solid core, and everything that makes this emulator function as it does rests on that foundation — together with the upstream PCSX-ReARMed project and its contributors. My own contribution is modest by comparison.

## What this snapshot adds

The additions include quality-of-life features and renderer work:

- **Separate install (version 1.01 and newer)** — installs as "Another PCSX-ReARMed for PS3" (PCSR00002), coexisting with the upstream build instead of replacing it. Settings, memory cards, and cheat settings from the upstream install do not carry over.
- **Cheat support** — a fullscreen cheat menu with per-game cheat settings. Cheats must first be enabled via the global “Enable cheats” setting in System & Saves (off by default); only then will the cheat menu appear in the quick menu and any cheat apply. A handmade `<serial>.cht` file (dashed serial, e.g. `SCUS-94426.cht`) placed in `PSXISO/cheats` on the internal drive or USB replaces the bundled cheat file for that game whole-file, with no merging; remove it and the bundled cheats come back.
- **Game cover support** — display of game cover artwork in the game list. Covers are looked up next to the game file, in the `USRDIR/covers/` folder (by game file name or serial), then in the webMAN MOD cover pack by serial; the serial is taken from the file name, or read out of the disc image itself when the name carries none.
- **CD speed-up** — CD-ROM reading at Normal, Turbo, or Max (TurboCD) speed.
- **Real-time CPU switching** — switching between the dynamic recompiler (Dynarec) and the interpreter from the quick menu, as a workaround for certain titles that hang under one CPU mode. Live switching can be unstable in some cases; it is provided as a workaround, not as a fix.
- **Disc swapping** — changing discs from the quick menu, for multi-disc titles and boot-disc scenarios. Discs swap both ways between images and the physical disc in the drive.
- **Virtual memory card import** — importing standard PS1 virtual memory cards from the PS3's Memory Card Utility (savedata/vmc/*.VM1) into the imported library, for use via the per-slot memory card picker. One-way: saves made here never return to the XMB card. Memory cards from PSN PSOne Classics are currently not supported.
- **Per-slot memory card picker** — choosing a memory card per slot (Auto first, then imported cards, then None, plus the legacy Default where present), with protection against two slots pointing to the same file. Slot 1 defaults to Auto, slot 2 to None.
- **Boot BIOS entry** — booting into a real BIOS from the game list, for those who need the BIOS menu or memory card manager. The BIOS picker (Auto / Built-in HLE / a file in the system folder / the PS3's own BIOS) is per game; Auto tries a genuine external BIOS first, then `ps1_rom.bin`, then HLE. Before booting, a memory card can be chosen for each slot (from the `.mcd` files in `USRDIR/saves/`). Boot BIOS is blocked when the booting BIOS has no menu (HLE or `ps1_rom.bin`); the game boot logo still shows.
- **Digital pad / analog toggle** — switching between digital and analog pad modes from the quick menu.
- **Widescreen rendering** — a GTE-based 16:9 widescreen hack.
- **Texture filtering** — bilinear texture filtering, including a performance variant, and sprite texture filtering. Both also offer Sharp bilinear: each texel stays a flat square and only the steps between texels are smoothed (a blend zone half a texel wide, at least 4/3 screen pixels; plain bilinear for minified textures).
- **Sharp bilinear picture filter** — the picture scaled to the TV with every source pixel a flat square of the same size and only the screen pixel on the edge between two of them blended: no blur as with bilinear, no uneven pixel sizes as with nearest. Best with RSX 1x, Software, or 2x.
- **Frame interpolation aka Fake frame generation** — a per-game Picture setting (default Off) for 30fps/20fps games. Smooth synthesizes intermediate fields between captured frames; Low-latency extrapolates duplicate fields forward without adding a display field of lag. Motion search runs on an SPU and the RSX warps the frames with occlusion fallback, before the picture filters. In the RSX renderer, sprite/UI pixels are tagged so HUDs stay still while moving sprites can still warp. Native 50–60fps content bypasses automatically once settled, and interpolation pauses during FMV.
- **More picture filters** — Composite (de-dither: neighbours half a PS1 pixel away averaged in only where they are within about two 5-bit steps, so dither patterns blend and edges stay), Scanlines (no mask or curve), CRT-Curve and CRT-Flat (dual-line beam scanlines with an aperture grille), their cheaper CRT-Curve Lite and CRT-Flat Lite variants (the one-tap zfast method), and LCD grid.
- **Colour** — a setting on the Color Correct page: Normal, Vivid, Greyscale, Sepia, and daltonisation for protan, deutan and tritan colour blindness, as a colour matrix on the finished picture. It works with every picture filter and with the Color Correct sliders, together: the picture filter runs first and the colour correction is applied on top of it.
- **PGXP culling correction** — a per-game setting (PGXP page, off by default) that recomputes NCLIP from the same precise positions the renderer draws from, keeping the whole-pixel result when no precise position is recorded. There is no CPU mode, so positions changed by the CPU after the GTE are not covered. It only changes the culling decision, not the drawing, and some gaps may remain.
- **Software (SPU) renderer** — a Renderer setting (`Software (native)` → `Software (SPU)` → `Software (SPU 1.5x)` → `Software (SPU 2x)` → `RSX 1x` …). The software renderer records the polygons, sprites and tiles it is asked to draw and the Cell's SPUs rasterize them into VRAM, so the PPU only emulates. The SPU rasterizer is generated from the software renderer's own routines (`ps3/spu/gen_soft.py` reads `plugins/dfxvideo/soft.c`), so the output matches it; lines, opaque fills and texture-window primitives stay on the PPU, which drains the SPU queue before it touches VRAM. While it runs, FMV decoding and SPU smoothing make do with 2 of the 6 SPUs.
- **Software (SPU 2x)** — the same renderer drawing once at twice the resolution into a 2048x1024 shadow buffer, which the core is handed as its frame (the enhancement mode of `plugins/gpulib`). The polygons are recorded with their 2x coordinates and the SPUs rasterize them there; the native VRAM is not drawn, it is brought up to date lazily for the rects something is about to read (texture pages, CLUTs, sprites, tiles, image transfers). Lines are still drawn natively and upscaled; sprites are now rasterized at 2x by the SPUs. Ported from the PCSX3-ReARMed `hr_*` code.
- **Software (SPU 1.5x)** — the same, at 3/2 the resolution: the SPUs rasterize into the top-left 1536x768 of the same 2048-pixel-stride shadow buffer (768 rows instead of 1024), and the frame handed over is 1536x768. It costs about half the polygons' pixels of 2x, so it is the middle setting for scenes too heavy for 2x.
- **Auto resolution** — a target-height setting (Manual, 480, 600, 720, 960, 1080, 1200; ceiling 1200) with 0.5x renderer steps, so the renderer scales to the chosen height.
- **Live memory card swap** — swapping memory cards mid-game from the quick menu (global gate, off by default); works in the BIOS screen too, and sticks to the next Boot BIOS in the same session.
- **Per-game memory cards** — a card chosen for one game no longer applies to every game; each title keeps its own card, falling back to the global card for older saves.
- **Theme UI** — a settings page to change the menu shape (Mixed/Round/Square), cover style (7 styles), and colour preset (10 presets). Defaults match the old look.
- **Color Correct** — a settings page (Brightness, Contrast, Saturation, Temperature, Gamma; −10 to +10, 0 neutral, per-game; plus Sharpen, 0–10, 0 is off) applied in the final pass when any slider is non-zero.

## Theme UI

![Theme UI](theme-showcase.jpg)

Four home colour presets (Dark, Gray, Yellow/LCD, Green/LCD Green) and the Picture (Software (SPU)), Color Correct, PGXP and Theme UI settings pages, as of v1.06-beta.

## Limitations

I must be forthright about my limitations. Due to my limited knowledge of emulation and programming, I am unable to provide:

- Fixes for core emulation issues.
- Game compatibility updates.
- Fixes for core rendering.
- Any other work relating to core system performance.

For such matters, users are kindly directed to the upstream project and to the wider community, whose expertise far exceeds my own. I apologize in advance for any shortcomings in this fork, and I am grateful for your understanding.

## License

This fork follows the license of the upstream project. The emulator core is distributed under the GNU General Public License, version 2 (see `COPYING` in the repository).

The bundled cheat database, where included, remains the work of its original authors and is included with attribution. The cheat handling code added in this fork is provided under the MIT license.

This software is provided without warranty of any kind, as permitted by the applicable licenses.

## Acknowledgments

My sincere thanks go to Calyps0man, to the PCSX-ReARMed developers and contributors, and to everyone whose work this fork quietly stands upon. Any errors or shortcomings in this snapshot are entirely my responsibility, and not the responsibility of the previous developers. However, I acknowledge that I am unable to provide support, owing to my own personal limitations.
