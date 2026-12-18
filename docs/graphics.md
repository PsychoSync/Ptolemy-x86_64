# Graphics

Ptolemy's graphics cards are models close enough to the real ones for the systems' own drivers: ATI's for the
Radeons (Optics, `src/optics/`), 3dfx's for the Voodoo 5 (`src/vsa100*.c`). Their 3D runs on Metal
([metal.md](metal.md) describes how). This page lists what each model covers, what it does not cover yet, and how it
is checked.

## The cards

| Card | PCI ID | Systems | Engine option |
|---|---|---|---|
| ATI Radeon 9700 (R300) | `1002:4e44` | Panther, Tiger, Leopard | the default |
| ATI Radeon 9000 (RV250, an R200) | `1002:4966` | Mac OS 9, Jaguar; Tiger and Panther for troubleshooting | `--radeon-id 4966` |
| ATI Radeon 7500 (RV200, an R100) | `1002:5157` | Mac OS X 10.1 | `--radeon-id 5157` |
| ATI Radeon (R100) | `1002:5144` | Mac OS X 10.0 | `--radeon-id 5144` |
| 3dfx Voodoo 5 5500 (two VSA-100) | `121a:0009` | Mac OS 9, beside the Radeon 9000 or alone | `--voodoo5`, `--voodoo5-second` |

The Radeon 9700 is the complete path, with programmable vertex and fragment shaders. The Radeon 9000 is translated into
it, and the R100 cards into the Radeon 9000.

## Display

- **Boot display.** The firmware's FCode for the Radeon (`firmware/openbios/drivers/ptolemy-radeon.fs`): a linear
  32-bit screen that the engine sets up, starting 32 KiB into video memory (Jaguar's driver takes an offset of 0 for
  its own buffer). Apple's diagnostics (Apple Hardware Test, Apple Service Diagnostic) draw in 8 bits; the screen turns
  to 8-bit indexed pixels when they load their colours.
- **Ptolemy's display driver** (`guest/ndrv/display.c`, one build for Mac OS X and one for Mac OS 9): the firmware's
  mode, which is the window's or the screen's size, and those of 17 sizes from 640 × 480 to 3840 × 2160 (4:3, 16:10,
  16:9 and 3440 × 1440) that fit inside it; each at 8 bits (colour table), 16 bits and 32 bits. A 64 × 64 ARGB hardware
  cursor, gamma tables (fades and brightness) and the vertical blanking service.
- **The Voodoo 5's own display**, from 3dfx's driver: its modes, its hardware cursor and the video overlay. With two
  cards in Mac OS 9 it is a second monitor.

## Radeon 9700 (R300)

### Covered

- 2D: blits and solid fills, including the multi-rectangle blits the window server uses.
- Vertex input: arrays and immediate vertices in the R300 stream formats, index buffers, and primitives written vertex
  by vertex into the vertex unit's registers (how the driver sends polygon modes).
- Vertex programs (PVS), including relative addressing and the EXP, LOG, POW, SIN and COS operations.
- Fragment programs (US), translated to Metal shaders; up to 8 varyings.
- Primitives: triangles, strips, fans, quads, quad strips and polygons; lines of any width with stipple; points of
  any size, also per vertex and indexed, and point sprites; flat and smooth shading; polygon stipple; polygon modes
  (`glPolygonMode`: wireframe and points, also a different mode per face, with edge flags).
- Fixed-function stages the driver programs in hardware: fog (all three GL modes), user clip planes, logic ops,
  alpha test, colour key on textures.
- Textures: the packed formats (332, 4444, 1555, 565, 8888, 2101010), luminance, alpha, intensity, 16 bits per
  channel, DXT1/3/5 (a DXT1 texel the block marks transparent keeps alpha 0 where the driver selects ONE for alpha:
  SimCity 4's trees and buildings need it), YUV 4:2:2 (also Apple's client storage and rectangle textures), 16-bit
  and 32-bit float, cube maps, 3D textures, mip levels down to 1 × 1 as the driver stores them (also of 3D and float
  textures), anisotropic filtering, LOD bias and border colours. Textures in AGP memory are recognised by content. A
  fragment program that samples a disabled texture unit reads (0, 0, 0, 1), as `ARB_fragment_program` specifies.
- Multisampling (FSAA in games, multisampled OpenGL contexts): 2 and 4 samples, resolved on the GPU with the gamma and
  alpha settings the driver asks for.
- Render targets in ARGB8888, half-float ARGB16161616, 2:10:10:10 and the narrow formats (1555, 565, 4444, I8, UV88);
  in video memory and in guest RAM (OpenGL readback, `glReadPixels`); drawn at the guest's size or larger
  (internal resolution, [metal.md](metal.md)).
- Depth and stencil, also read by the CPU (`glReadPixels` of depth, lens flares): a CPU read of a depth buffer
  exports the rows it reads first.
- Blending with constant colours, and the blender's discard of unchanged pixels (only while blending, as on the R300:
  Halo's shadow blur draws with it set and blending off); face culling, polygon offset, scissor.
- Occlusion queries (Halo), fences and the command processor's scratch registers.

### Not covered yet

| Feature | Effect |
|---|---|
| The R300's 3- and 6-sample modes and its sample positions | Drawn with 4 samples; Metal's own sample positions where the R300's cannot be set exactly |
| CPU reads of a multisampled depth buffer | Exported only for 2 samples (the tiled D24S8 layout Leopard's driver reads, as in Chess); other sample counts are not exported and the CPU sees the bytes in video memory |

Signed texture components (`TX_FORMAT1` SIGNED bits) are read as unsigned. Tiger's OpenGL on this card offers no
signed texture format: no extension in its list provides one (`gl-features` prints the list), so a program cannot
make such a texture.

A draw Optics cannot express exactly is refused, with a reason, except for a few states it draws approximately and
counts (`OPTICS_APPROX_*` in `src/optics/draw.h`): mip levels it does not model, mirror-once to a border, an
anisotropy above 16:1, micro- and macro-tiled texels read as linear, YUV 4:2:2 converted with BT.601 coefficients,
colour targets other than ARGB8888 drawn at 8 bits per channel and 16- and 10-bit texture channels held at 8, and
texture components flagged signed. The session log counts both, and `/Ptolemy/optics status` in Mac OS X (with
Ptolemy Tools) shows them while the system runs.

## Radeon 9000 (R200)

`src/optics/r200.c` translates the R200's state into the R300's. Covered:

- the transform and lighting unit: position and texture matrices, lighting with directional and local lights (with
  GL's attenuation), materials from the face's material or vertex colour 0, two-sided lighting, texture coordinate generation, user clip
  planes and fog;
- the driver's own vertex programs (`ARB_vertex_program`, which this card runs in its TCL unit);
- six texture units and their combiner stages (MADD, LERP, DOT3, the constant `TFACTOR`), and `ATI_fragment_shader`'s
  two passes, up to 64 instructions;
- vertices with a position, a normal, a point size, fog, colours 0 and 1 and up to six texture sets; points, lines and
  polygon modes, stipple, logic ops, alpha test, blending, depth and stencil;
- the texture formats its driver uses, compressed (DXT) and micro-tiled ones included.

Refused, each with its reason: vertex blending, spot lights and a finite range cutoff, a local viewer in model space,
other material sources, two-sided lighting with both faces drawn, some texture coordinate generation modes, combiner
operations other than the three above, vertex programs with relative addressing, fog, clip planes, a point size input
or parameters past c200, and a partial plane mask. Mac OS X's driver for this card offers no float textures, point
sprites or fragment programs (`ATI_texture_float`, `ARB_point_sprite`, `ARB_fragment_program`).

In Mac OS 9, ATI's RAVE and OpenGL drive the card with the drivers an eMac shipped with (ATI Graphics Accelerator
5.6.5), which Ptolemy puts into a new Mac OS 9: the sets on Mac OS 9.2.2's CDs leave the Radeon 9000 to software. Its
2D engine draws QuickDraw for ATI's drivers at 8, 16 and 32 bits a pixel (`src/optics/gui2d.c`); a few small icons, some
in the Apple menu, come out on a white box.

## Radeon 7500 and the first Radeon (R100)

Mac OS X 10.0 and 10.1 have 3D drivers only for these cards. `src/optics/r100.c` rewrites their register file as the
R200's and hands each draw to `r200.c`. Refused: combiner arguments and operations without an R200 equivalent, and
vertex formats with a second position or normal, blend weights, a fourth texture set, or both a packed and a float
colour. Tuned less than any other path: these systems are in Ptolemy so that every PowerPC Mac OS X can start.

## Voodoo 5 5500 (VSA-100)

The board is two VSA-100 chips in one PCI slot, 32 MB each, written from 3dfx's Napalm specification and from what
3dfx's Mac drivers do:

- the command FIFOs and the PCI frame-buffer FIFOs; the 2D engine; triangle setup and the raster walk;
- the pixel pipeline and the texture units, with palettes and NCC tables;
- the linear frame buffers, scan-line interleave between the two chips and the two passes of antialiasing;
- the display, its hardware cursor and the video overlay.

3dfx's own drivers from its Voodoo 5 CD for Macintosh drive it: Glide, RAVE and OpenGL. The app takes them from the
user's image of that CD (`tools/pack-3dfx-classic.py`), with 3dfx's OpenGL renderer patched for Mac OS 9.2.2.

Not covered yet: the overlay's capture, stereo and interlaced modes, a scaled overlay over line-interleaved memory, and
some forms of the board's picture with scan-line interleave. 3dfx's OpenGL in a window is foggy, as it is on the real
card. With the Radeon 9000 beside it, the Voodoo's screen is a second monitor without a menu bar, where the pointer may
not work properly; for full stability a Mac OS 9 machine uses one card or the other.

3dfx MacTools chooses how the two chips share the work: Single Chip Only, scan-line interleave (Fastest Performance) or
2× and 4× antialiasing. All of them draw on the Mac's GPU, but here one chip is not the limit: scan-line interleave and
antialiasing run at half the speed of one chip or less, and Single Chip Only, which new machines start with, is the
fastest. Two approximations, both described where the code makes them (`include/pt_vsa100_pipe.h`,
`src/vsa100_3d.c`): a 24-bit W depth keeps 16 bits of precision, since the card's own layout of it is not in our
documents; and Z keeps 12 fraction bits at 32 bits a pixel, where the card's registers take 4, because 3dfx's OpenGL
offsets Quake 3's marks by 3 units of the 24-bit depth and with 4 bits the marks broke into pieces.

## The original Voodoo Graphics (SST-1)

`src/voodoo1.c` models the first Voodoo: one FBI and one TREX, 2 MB of frame buffer and 2 MB of texture memory. It is an
engine option (`--voodoo`) for Mac OS 9 that the app does not use.

## How it is checked

**gl-features** (`guest/tests/gl-features.c`) runs inside Tiger. It draws small scenes twice, with Tiger's ATI driver on
the Radeon model and with Apple's software renderer in the same Tiger, reads both back and compares them case by case:
readback of colour and depth, geometry, fog, clip planes, lines, points, shading, polygon modes and stipple, logic ops,
LOD bias, border colours, 3D, float, mipmapped and copied textures, every texture format above, every mip level of 8-,
16-, 32-bit and DXT textures, and edge flags. A pixel matches when the other image has one within the case's tolerance
at the same place or one pixel away. It runs on either Radeon the driver accepts, at the guest's own resolution
(`OPTICS_INTERNAL=1`).

In the last regression runs before the release of Ptolemy 1.0 (16 December 2026):

- **Radeon 9700:** all 102 compared cases match. The 4 DXT format cases are skipped: the software renderer has no S3TC
  to compare with (the DXT mip cases give it the same colours uncompressed).
- **Radeon 9000:** all 96 compared cases match. 6 more are skipped: they need `ARB_point_sprite`,
  `ARB_fragment_program` or `ATI_texture_float`, which its driver does not offer.
- No draw or packet refused on either card.

Tiger's own conversion of RGBA bytes to RGB5_A1 (libGLImage, two texels at a time) carries the first texel's alpha bit
into the second, on a real Mac too; the software renderer does not show it, so the cases that use it model it in the
reference image. `gl-features --msaa` draws into full-screen contexts with 2, 4 and 6 samples (the software renderer
has none to compare with) and checks that the edges come out antialiased.

**Antiochus**, in the Ptolemy Tools menu, compares 438 OpenGL cases with Apple's software renderer in Tiger and
Leopard. **The Voodoo 5's** host tests (`tests/vsa100-*.c`) compare the Metal path with the CPU's reference pixel by
pixel, and traces recorded from games are replayed against the model frame by frame.

Every session log ends with the frame pacing (frames while streaming, gaps by length, the longest), the device
accesses that waited for the command processor, the shaders that took 50 ms or more to compile, and the draws and
packets refused. What has been run in which system, and how fast, is in the README's "What has been tried".

## Classic (Mac OS 9 inside Tiger)

Classic reaches the graphics card only through Mac OS X, as it does on a real Mac. The OpenGL library that Mac OS X puts
into Classic's System Folder passes its contexts and drawing to Mac OS X's OpenGL, through Classic's Blue Abstraction
Layer (`BAL_AGL_Dispatch` in `TruBlueEnvironment`, which links `OpenGL.framework`). RAVE goes through Apple's Classic
RAVE engine, which draws with that OpenGL, and full-screen games capture the display through Mac OS X as well. So in
Tiger, 3D in Classic should be drawn by the Radeon model, as Tiger's own OpenGL is; that has not been checked with a
game yet. Classic RAVE implements an older RAVE than some games ask for, and Glide, which talks to the card itself, does
not run in Classic. For the 3D games of that era a Mac OS 9 machine has the Radeon 9000 and the Voodoo 5.
