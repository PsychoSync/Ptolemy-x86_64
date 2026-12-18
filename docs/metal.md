# How Ptolemy uses Metal

The systems draw through their own graphics drivers, unchanged: ATI's for the Radeons, 3dfx's for the Voodoo 5. Ptolemy
models the cards and does their work with Metal on the Mac's GPU. Metal is used in three places: Optics, the model of
the Radeons' 3D engines; the Voodoo 5's pixel pipeline; and the window that shows the screen. The engine links Apple's
frameworks only: no host OpenGL, no Vulkan layer, no shader cross-compiler (the build checks this).

```mermaid
flowchart LR
  A["ATI's driver<br>(PowerPC code, translated)"] -- "PM4 packets<br>and registers" --> B["Optics command processor<br>(a host thread)"]
  B -- "register state<br>and a draw packet" --> C["draw.c:<br>one draw description"]
  C --> D["Metal executor:<br>pipelines, buffers, textures"]
  D -- "command buffers" --> E["Mac GPU"]
  E -- "finished frames" --> F["Ptolemy window<br>(CAMetalLayer, MetalFX)"]
```

## One Radeon draw, one Metal draw

The driver writes register values and PM4 command packets into a ring in guest memory, as it does on the real card.
Optics' command processor runs the ring on its own thread. Register writes update a model of the card's state; a draw
packet is decoded against that state into one description (`src/optics/draw.c`): where the vertices are and in which
formats, the vertex and fragment programs, the rasterizer, the textures, blending, depth and stencil, and the target.

That description is the R300's (the Radeon 9700's). The older cards are brought to it first:

- **Radeon 9000 (R200).** Its transform and lighting unit and its six texture stages are fixed-function. `r200.c`
  translates the state the driver programmed into a private R300 register image and R300 programs: lighting, texture
  coordinate generation and texture matrices become a vertex program, the combiner stages (and `ATI_fragment_shader`'s
  two passes) a fragment program. The driver's own vertex programs, which this card runs in its TCL unit, are
  translated too.
- **Radeon 7500 and the first Radeon (R100).** Their state is the R200's ancestor: `r100.c` rewrites their register
  file as the R200's and hands the draw to `r200.c`.

From there every card takes the same path. The Metal executor (`src/optics/frontend_metal.mm`,
`src/optics/renderer.mm`) turns the description into one Metal draw. Vertex elements are read from guest memory in the
card's stream formats and passed to the vertex shader in a shared buffer; quads, strips, fans and polygons become
indexed triangles. Primitives the driver writes vertex by vertex into the vertex unit's registers (`glPolygonMode`
wireframe and points) are gathered into the same form. The guest's vertex program runs in the Metal vertex function,
with the viewport transform as its epilogue. When the card generates geometry itself (point sprites, wide lines,
stippled lines), the driver bypasses the vertex program, or the viewport transform is not the standard one, the
vertices are transformed on the CPU and drawn through a pass-through vertex function. Scissor, culling, depth bias,
stencil reference and blend colour are dynamic state of the render pass. Up to 512 draws share one command buffer.

## The card's programs as Metal shaders

The R300 runs two kinds of programs: vertex programs (PVS) and fragment programs (US). Optics decodes both into an
intermediate form (`src/optics/foundation/shader_decode.c`) and writes it out as Metal Shading Language
(`shader_msl.c`). A reference interpreter (`shader_eval.c`) runs the same form on the CPU; the tests compare the two.
Shaders are compiled with `MTLMathModeSafe` and keep the card's rules where they differ from IEEE defaults, such as
the reciprocal of zero. Each program, with the fixed-function state it depends on, is compiled once and cached.

The fixed-function units around the programs become a few lines of the same shaders:

| R300 unit | In the shaders |
|---|---|
| Viewport transform (SE) | Vertex shader epilogue |
| User clip planes | `[[clip_distance]]` |
| Fog (FG): linear, exp, exp2 | Fragment shader, from the fog factor the vertex program writes |
| Alpha test, colour key, stipple | Fragment shader: `discard_fragment` |
| Logic ops | The fragment shader reads the target (`[[color(0)]]`) and combines |
| LOD bias, border colours | Sampling functions |
| Polygon stipple coordinates | Generated from the fragment position |

**First use.** A draw whose shader is not compiled yet waits for it in the command processor, while the guest's CPU,
sound and input go on; the frame comes late, but nothing is missing from it. `OPTICS_ASYNC_SHADERS=N` makes a draw
in a stream of frames wait at most N ms and then skip that frame instead (off by default: a skipped draw is lost for
good where the system redraws only what changed).

**The program store.** Every program Optics prepares is kept, as its inputs, in
`~/Library/Application Support/Ptolemy/optics-programs.bin`. At the next start the engine compiles them again in the
background, so that Metal's own shader cache has them before the guest asks: a game played before does not wait for
its first compiles again, not even after an update of Ptolemy that changes the Metal source. The app ships a seed
store beside the engine (`optics-programs.bin`). `OPTICS_PROGRAM_CACHE=0` turns the store off.

## Textures

Guest texture bytes, in video memory or in AGP memory, are copied into a Metal buffer once. A compute kernel unpacks
the card's formats into RGBA8 textures: 8-, 16- and 32-bit formats, DXT1/3/5, YUV 4:2:2, tiled layouts and the card's
byte swaps, for 2D, cube and 3D textures. Float textures are expanded to RGBA32Float on the CPU. Decoded textures are
kept across draws: by address in video memory, and by content in AGP memory, where the CPU writes unseen. Samplers are
Metal sampler states built from the card's filter, address, mip and anisotropy settings.

## Video memory and render targets

The system's CPU maps the card's video memory and may read or write any of it. A colour buffer that the GPU draws into
lives in a Metal texture that owns that range of video memory. Hypervisor.framework's page protection on the guest's
view of video memory tells Optics when the CPU touches the range:

- a CPU read writes the texture back into video memory first, in the guest's pixel format;
- a CPU write hands the memory back to the CPU, and the next draw imports it again.

The 2D engine's blits and fills work on video memory in the same way: a GPU-owned surface is written back before they
read it. The display is not: when the screen is a GPU-owned surface, the window gets a GPU copy of it.

**Internal resolution.** A colour target with a depth buffer, a 3D scene, can be drawn larger than the guest asked
for: 1.5 or 2 times (`OPTICS_INTERNAL`; the app draws at 1.5 unless the machine's settings say otherwise). The guest
keeps seeing its own size. What it reads back is reduced to that size, its viewport, scissor, point sizes and line
widths are scaled, and depth reads take the texel under each pixel's centre, so depth that went in reads back
unchanged. `src/optics/foundation/internal_scale.h` has the rules every part follows; the window takes such a frame at
its full resolution.

With FSAA (a multisampled OpenGL context), the driver draws into a separate buffer with 2, 4 or 6 samples per pixel and
then asks the card to resolve it into the drawable. Optics makes that buffer a multisampled Metal texture (2 or 4
samples) with its own multisampled depth and stencil, and runs the resolve as a compute kernel that averages the
samples, with gamma 2.2 when the driver asks for it. Depth and stencil live in `Depth32Float_Stencil8` textures. When
the CPU reads a depth buffer (`glReadPixels` of depth, Halo's lens flares), the rows it reads are exported first in
the card's depth format. A target in guest RAM (OpenGL readback) is drawn into a temporary texture and written back
before the draw completes.

## Completion

The driver waits for the card through fences and the command processor's scratch registers. Optics completes them from
Metal's command buffer completion handlers, so the driver sees the GPU finish in the order the real card would.
Occlusion queries (Halo) use a visibility result buffer in counting mode; the counts are written into guest memory
when the command buffer completes.

## The Voodoo 5

The VSA-100 model (`src/vsa100*.c`) collects triangles after setup in batches, with the states they were drawn in
(`src/vsa100_gpu.c`). A batch is one instanced draw: an instance is a triangle, the vertex function spans it, and the
fragment function runs the card's pixel pipeline, `include/pt_vsa100_pipe.h`, which is compiled both into the Metal
shader and into the CPU's reference path, so a pixel gives the same bits either way (the host tests compare them). The
card's memory is a Metal buffer used in place, and the texture units read their texels straight from it. A batch is
drawn while the next one is gathered, and its pixels stay in Metal's memory until anything else reads the card's
memory: the CPU, the 2D engine, a texture download or the display; a 2D fill that only stores a word becomes a record
of the batch instead. Scan-line interleave and both passes of antialiasing are drawn in batches too. A state the GPU
path does not draw (a stipple that rotates as it masks) is drawn by the CPU path.

## The window

The window presents frames through a `CAMetalLayer` when something has changed. A fragment shader turns the guest's
framebuffer into the drawable: 8 bits through the colour table, 16 or 32 bits in either byte order, the GPU copy of a
GPU-owned screen, or a frame drawn at an internal resolution. The same shader draws the hardware cursor, applies the
gamma ramp of Ptolemy's display driver (fades and brightness) and scales the picture to the window or the screen.
Where the picture is shown larger than it is, MetalFX's spatial scaler enlarges it (View > MetalFX Upscaling; the app
turns it on unless a machine's settings say otherwise), except at whole multiples of the guest's size, where every
guest pixel is shown as a whole block.

## What does not use Metal

The CPU: Epicycle translates PowerPC code to ARM64 and runs it under Hypervisor.framework. The 2D engines' blits and
fills run on the host CPU, the Radeons' and the Voodoo's. What the models cover and what they do not cover yet is
listed in [graphics.md](graphics.md).

Metal is a trademark of Apple Inc., registered in the U.S. and other countries and regions.
