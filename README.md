<p align="center"><img src="assets/github-social-1280x640.jpg" alt="Ptolemy" width="640"></p>

# Ptolemy (Intel x86_64)

[docs/open_letter.md](docs/open_letter.md): An Open Letter on the Use of AI in the Project · [docs/x86_64.md](docs/x86_64.md): Intel x86_64 & Discrete AMD GPU Port Notes

Ptolemy-x86_64 is an Intel (`x86_64`) Mac port forked from [dadanobel/ptolemy](https://github.com/dadanobel/ptolemy)
(originally built for ARM64 Macs). It runs Mac OS 9.2.2 and Mac OS X from 10.2 Jaguar to 10.5 Leopard for PowerPC,
unmodified, in a window or full screen on an Intel Mac. 10.0 and 10.1 start too, for the curious. The systems keep
their own kernel or nanokernel, drivers, Finder and applications. Their PowerPC code is translated directly to `x86_64`
and runs on the Mac's Intel CPU cores under `Hypervisor.framework` (Intel VT-x + EPT). Their own graphics drivers drive
an emulated ATI Radeon 9700, Radeon 9000 or 3dfx Voodoo 5 5500, and that card's 2D and 3D work runs on the Mac's
discrete AMD Radeon GPU through Metal. This build ships an `x86_64`-only binary (no ARM slice).

**1.0 (Intel x86_64).** A hobby project, made for fun by a human and several frontier models. Most applications and
games have never been tried; reports are welcome.
[Download](#download) · [What it does](#what-it-does) · [How it works](#how-it-works) · [Changes since beta 6](#changes-since-beta-6)

<p align="center"><img src="assets/screenshots/ptolemy-window.png" alt="Ptolemy's window with its machines" width="720"></p>

## What it does

If you miss your Power Mac G4 or PowerBook G4, Ptolemy gives you one back, in a window on your Intel Mac.

- **Your own system, installed as it was.** Make an image of your Mac OS 9.2.2 CD or your Mac OS X CDs or DVD and drop
  it onto Ptolemy's window. Choose the disk size, and the installer runs as it did then. Ptolemy does not include or
  download Apple software.
- **Mac OS 9 on its own.** Mac OS 9.2.2 starts by itself, not as Classic inside Mac OS X. It has sound, the network,
  and 3D on the Radeon 9000 (RAVE and ATI's OpenGL). Optionally, a Voodoo 5 sits beside the Radeon for Glide games.

  **If you miss the OS X Dock in OS 9, try [Ptolemy Dock](https://github.com/dadanobel/ptolemy-dock).**
- **Native Intel VT-x + `x86_64` JIT.** PowerPC G3/G4 code compiles directly to `x86_64` (using MOVBE, SSE4.1, AVX2,
  and 3-operand VEX-128/FMA3) and runs inside Intel VT-x with 4 KiB shadow `CR3` page tables, PCID, and INVPCID —
  matching PowerPC's 4 KiB page size 1:1.
- **3D on your Mac's AMD GPU.** Quartz Extreme, Core Image, OpenGL, RAVE, and Glide execute natively on discrete AMD
  Radeon GPUs via Metal (`MTLGPUFamilyMac2`).
- **At home on today's Mac.** You get:
  - the clipboard both ways, Mac OS 9 included;
  - files dropped onto the window;
  - disk images inserted as USB disks;
  - sound and the network;
  - the Mac's camera in Photo Booth;
  - a web gateway that lets the old Safari open today's HTTPS sites.
- **Several machines.** Each machine has its own settings:
  - its own disk: a sparse bundle, which takes only the space it uses;
  - a processor: G3 750, G4 7400, G4 7455, G4 7447A, or a Dual G4 in Leopard;
  - a graphics card and 512 MB to 2 GB of memory;
  - a **CPU Speed** slider, from a G3 at 233 MHz up to your Intel Mac's full speed, for old games that run too fast.
- **In your language.** Ptolemy's interface is available in English, German, Spanish, Brazilian Portuguese, Russian,
  Japanese and Simplified Chinese.

<p align="center">
  <img src="assets/screenshots/unreal-tournament-mac-os-9.jpg" alt="Unreal Tournament in Mac OS 9 on the Radeon 9000" width="30%">
  <img src="assets/screenshots/halo-tiger.jpg" alt="Halo in Mac OS X Tiger" width="36%">
  <img src="assets/screenshots/doom3-leopard.jpg" alt="Doom 3 in Mac OS X Leopard" width="30%">
</p>
<p align="center"><sub>Unreal Tournament in Mac OS 9 · Halo in Tiger · Doom 3 in Leopard</sub></p>

### Systems

| System | Machine | Graphics | Ptolemy Tools | Status |
|---|---|---|---|---|
| Mac OS 9.2.2 | Power Mac G4 (Sawtooth), G3 or G4 | Radeon 9000; Voodoo 5 5500 beside it or alone | Tools Classic | Supported |
| Mac OS X 10.5 Leopard | PowerBook G4, one or two G4 | Radeon 9700 | Yes | Supported, best tested |
| Mac OS X 10.4 Tiger | PowerBook G4, G3 or G4 | Radeon 9700 (9000 optional) | Yes | Supported, best tested |
| Mac OS X 10.3 Panther | PowerBook G4, G3 or G4 | Radeon 9700 | Yes | Supported |
| Mac OS X 10.2 Jaguar | PowerBook G4, G3 or G4 | Radeon 9000 | Yes | Supported |
| Mac OS X 10.1 Puma, 10.0 Cheetah | PowerBook G4, G3 or G4 7400 | Radeon 7500, the first Radeon | No | For the curious |

<p align="center"><img src="assets/readme/beta6-mac-os-9.jpg" alt="Mac OS 9: Radeon 9000 for the desktop, RAVE and OpenGL; Voodoo 5 5500 for Glide" width="640"></p>

## Download

`Ptolemy-x86_64-1.0.zip` is on the [Releases](https://github.com/PsychoSync/Ptolemy-x86_64/releases) page (`x86_64`-only
app bundle, no ARM slice). You need:

- an **Intel (`x86_64`) Mac** with Intel VT-x (`Hypervisor.framework`), a **discrete AMD Radeon Metal GPU**
  (`MTLGPUFamilyMac2`), and **macOS 15 Sequoia or later**;
- an image of your own install disc:
  - Mac OS 9.2.2 (a retail CD or the 2013 Universal edition);
  - Mac OS X 10.2 or 10.3: CD 1, Ptolemy asks for the next ones;
  - Mac OS X 10.4 or 10.5: the DVD.

Unzip Ptolemy and move Ptolemy.app to Applications. Ptolemy is signed ad hoc (with the `com.apple.security.hypervisor`
entitlement on `ptolemy-engine`), not notarized, so macOS refuses it the first time. Open System Settings → Privacy &
Security and click Open Anyway next to the message about Ptolemy, or run:

```sh
xattr -dr com.apple.quarantine /Applications/Ptolemy.app
```

Then choose your disc image in Ptolemy, or drop it onto the window, set the disk size and start. The installer runs
in the window. When it restarts, Ptolemy puts Ptolemy Tools on the new disk and starts the new system from it. To
update Tiger to 10.4.11, drop Apple's Mac OS X 10.4.11 Combo Update (PPC) onto the window.

**An image of your disc.** With the disc in a drive (Apple's USB SuperDrive will do), open Disk Utility and choose
File → New Image → Image from the disc. Save it as "DVD/CD master" without encryption. Ptolemy takes that `.cdr`, as
well as `.dmg`, `.iso` and `.toast` images. If an image is incomplete or holds no Mac OS, Ptolemy says so.

**Full screen.** Use View → Full Screen; Ctrl+Cmd+F leaves it. In full screen the system's own menu bar works at the
top edge; hold Option there for the Mac's menu bar. While a machine runs, Ptolemy's Machine menu shows, pauses,
restarts and shuts it down, inserts disk images and moves files.

## What has been tried (Intel x86_64 + AMD Radeon Pro 5300)

<p align="center"><img src="assets/screenshots/leopard-dual-g4-cinebench.jpg" alt="Cinebench R10 in Leopard on Dual G4" width="640"></p>

Developed and verified on a **2020 27-inch Intel iMac** (Comet Lake `x86_64` with MOVBE, SSE4.1, AVX2, FMA3, PCID,
INVPCID; **AMD Radeon Pro 5300** discrete GPU) running macOS 15+:

| Area | Verified on Intel x86_64 + AMD Radeon Pro 5300 |
|---|---|
| Tiger 10.4, Leopard 10.5 | Boot and run with Quartz Extreme on discrete AMD Metal; Dual G4 Leopard boots in ~53 s with smooth ~56 FPS desktop compositing and Antiochus verified (`CPU=2511`, `GPU=1056`, `gpu_speed=1667`, `Overall=452`) |
| Discrete AMD Metal contracts | Zero Metal API Validation errors under `MTL_DEBUG_LAYER=1`: ROP ping-pong, R200 fixed-function, RGB565 compute unpack, MetalFX Spatial scaler, 1×/1.5× depth scaling, MSAA+ROP, GPU-resident 2D blits (overlapping self-copy & `SRC_ENDIAN=2` uploads), and 1× Antiochus geometry/scene parity |
| `x86_64` JIT & VT-x differential suite | Bit-for-bit parity against `epicycle/interp.c` and `epicycle/altivec.c` across all 12 modes (userspace, HVF, `PT_MAXBLK=1`, `PT_NOLINK=1`, `PT_X64_LOOP=0`, `PT_NO_FMA3=1`, `PT_NO_PCID=1`, `PT_NO_INVPCID=1`) plus 2-CPU SMP HVF and Ptolemy 1.0 JIT/CPU-pace tests |
| Supported PowerPC systems & 3D | Inherits Ptolemy 1.0's full board, device, and graphics model: Mac OS 9.2.2 (Radeon 9000 RAVE/OpenGL + Voodoo 5 Glide/RAVE/OpenGL), Jaguar 10.2, Panther 10.3, Tiger 10.4, Leopard 10.5, and experimental 10.0/10.1 |

Everything not listed above is untested on Intel/AMD hardware; reports on other Intel Macs and AMD Radeon GPUs are
welcome.

## How it works

Ptolemy is an emulator. Intel `x86_64` Macs cannot run PowerPC code directly, and every part of the PowerPC Mac the
systems see is modelled in software. Its speed comes from where that work runs.

| Part | What it is | Where |
|---|---|---|
| **Epicycle (`x86_64`)** | The processor. Translates PowerPC G3/G4 code directly to `x86_64` (MOVBE, SSE4.1, AVX2, 3-operand VEX-128/FMA3) and runs inside an Intel VT-x/EPT `Hypervisor.framework` vCPU with 4 KiB shadow `CR3` page tables, PCID, and INVPCID (automatic `--no-hvf` userspace fallback). | `epicycle/` |
| **Optics (AMD Metal)** | The ATI Radeon 9700 (R300) and Radeon 9000 (R200), down to the registers and command ring; their 3D and desktop 2D blits run on discrete AMD Radeon GPUs via Metal (`MTLGPUFamilyMac2`). | `src/optics/` |
| **Voodoo 5** | 3dfx's VSA-100 with its command FIFO, 2D engine and triangle setup; triangles are drawn on AMD Metal. | `src/vsa100*.c` |
| **The Macs** | A PowerBook G4 for Mac OS X, a Power Mac G4 for Mac OS 9: UniNorth and AGP, KeyLargo with its interrupt controller and power manager, ATA disk and ATAPI CD/DVD, USB, Ethernet, Screamer sound, NVRAM. | `src/`, `include/` |
| **Firmware** | A fork of [OpenBIOS](https://github.com/openbios/openbios) (Open Firmware). | `firmware/openbios/` |
| **Ptolemy Tools** | Inside Mac OS X 10.2–10.5 and Mac OS 9: display modes, cursor and gamma; the clipboard and files; an orderly restart and shut down; H.264 for QuickTime on the Mac's decoder. They talk to Ptolemy through private calls. | `guest/` |
| **Ptolemy.app** | The `x86_64`-only launcher: installs systems from your images and keeps your machines and their settings. | `product/` |

<p align="center"><img src="assets/readme/beta6-epicycle.jpg" alt="Epicycle: PowerPC to x86_64, block by block" width="640"></p>

**The processor (`x86_64`).** Epicycle compiles PowerPC code directly to `x86_64`, without an intermediate
representation:
- PowerPC GPRs stay in `RBX`/`R14`/`R15`/`R8..R10`, FPRs and AltiVec vectors stay cached in `XMM6..XMM15` (with
  SSE2/SSSE3/SSE4.1/AVX2/FMA3 and 3-operand VEX-128), and hot loops keep register state resident across back-edges;
- a 512 MiB shared JIT cache, 16-entry circular in-guest Return Address Stack (`bl`/`blr`), and 8,192-entry L1 / 4-way
  32,768-set L2 indirect jump caches keep call and virtual-dispatch overhead low;
- floating point keeps PowerPC's rounding and FPSCR rules inline (including double-operand single-precision ops,
  `frsp`, `fcmpu`/`fcmpo`, and `fctiw`/`fctiwz` saturation);
- AltiVec executes in `XMM` registers (including 128-bit `vsl`/`vsr`, `vmaddfp`/`vnmsubfp`, and `vrefp`).

The code runs inside an Intel VT-x `Hypervisor.framework` vCPU with guest RAM mapped via EPT and 64 LRU 4 KiB shadow
`CR3` page tables (using PCID and INVPCID), so a guest load or store is a single `MOVBE` instruction. An interpreter
handles rare instructions and corner cases.

Leopard can run on two G4s. Each runs on its own Intel core with per-vCPU L2 caches and shadow `CR3` pools; Intel
`x86_64` Total Store Ordering (TSO) maps `sync` → `mfence`, `lwsync`/`eieio` → no-op, `isync` → `lfence`, and
`lwarx`/`stwcx.` → `lock cmpxchg`. See [docs/x86_64.md](docs/x86_64.md) and [epicycle/README.md](epicycle/README.md).

<p align="center"><img src="assets/readme/beta6-optics.jpg" alt="Optics: PM4 commands to GPU state to AMD Metal, for the Radeon 9000 and the Radeon 9700" width="640"></p>

**The graphics (discrete AMD Metal).** Optics works at the level of the card's registers and command ring, so ATI's own
drivers run as on the real card across Quartz Extreme, OpenGL and RAVE in Mac OS X and Mac OS 9:
- Every draw becomes one Metal draw on your Mac's discrete AMD Radeon GPU (`MTLGPUFamilyMac2`, without unified memory
  or framebuffer fetch).
- The card's programs, and the Radeon 9000's fixed-function stages, become Metal shaders (with hardware blending and
  ping-pong destination-copy ROPs), kept in a persistent program store across launches.
- Compute kernels unpack packed 16-bit (`B5G6R5`/`BGR5A1`/`ABGR4`), DXT, and YUV textures on the AMD GPU.
- Render targets and depth buffers live in `MTLStorageModePrivate` VRAM; dynamic uploads use pooled 256-byte-aligned
  `MTLStorageModeShared` slabs; GPU-resident 2D blits (including overlapping scrolls and `SRC_ENDIAN`-swapped GART
  uploads) and lock-free CP MMIO/VBL paths keep desktop frames native on the GPU.
- 3D can be drawn at 1.5 or 2 times its size and scaled with MetalFX Spatial (or a bilinear + CAS shader fallback).
- The Voodoo 5's triangles are drawn by a Metal shader on the AMD GPU compiled from the same C as its reference path.

<p align="center"><img src="assets/readme/beta6-metal.jpg" alt="Metal: the guest's 3D on the Mac's AMD GPU, for the Radeon and the Voodoo 5" width="640"></p>

The engine links Apple's frameworks only: no host OpenGL, no Vulkan layer. See [docs/x86_64.md](docs/x86_64.md),
[docs/metal.md](docs/metal.md) and [docs/graphics.md](docs/graphics.md).

**How it differs from QEMU.** QEMU is a general-purpose emulator; Ptolemy is built around the G4 Macs and native
macOS hardware acceleration:
- QEMU translates through its portable code generator in an ordinary process, with a software TLB for every guest
  memory access.
- QEMU's Mac board has a plain frame buffer: no Quartz Extreme, and OpenGL falls back to software.

QEMU, on the other hand, runs on almost any computer and starts many more systems. Every part of Ptolemy's machine is
its own code, written from documentation and from what the systems do. The exceptions are the firmware (OpenBIOS) and
two driver sets the app carries for Mac OS 9: the Voodoo 5's drivers and ROM, which are 3dfx's own from its Macintosh
CD, and ATI's drivers for the Radeon 9000 (Graphics Accelerator 5.6.5, the set an eMac shipped with). See
[THIRD-PARTY.md](THIRD-PARTY.md).

**How it is tested.**
- `MTL_DEBUG_LAYER=1 sh build.sh --test` checks the `x86_64` translator against its own interpreter across userspace
  and Intel VT-x HVF modes, runs 2-CPU SMP VT-x tests, bare-metal PowerPC programs for the MMU and exceptions, every
  device model, and Optics/Voodoo 5 Metal tests under `MTL_DEBUG_LAYER=1` and ThreadSanitizer.
- `MTL_DEBUG_LAYER=1 python3 tools/test-optics-contracts.py` validates every Optics & discrete AMD Metal contract with
  zero Metal API Validation errors.
- `tools/audit-x86_64-parity.py` audits upstream merges to verify zero ARM64 regressions and full `x86_64` / discrete
  AMD parity.
- Antiochus compares 438 OpenGL cases with Apple's software renderer inside Tiger and Leopard.

## Documentation

- [docs/x86_64.md](docs/x86_64.md): Intel `x86_64` VT-x/JIT backend and discrete AMD Metal port notes
- [docs/architecture.md](docs/architecture.md): how the pieces fit together
- [docs/systems.md](docs/systems.md): what each system needed from the emulated Mac, and what went wrong on the way
- [docs/graphics.md](docs/graphics.md): what the Radeon and Voodoo 5 models cover and what they do not cover yet
- [docs/metal.md](docs/metal.md): how Ptolemy uses Metal
- [docs/building.md](docs/building.md): building the engine, the ROM, Ptolemy Tools and Ptolemy.app
- [epicycle/README.md](epicycle/README.md): the CPU engine and its tests
- [THIRD-PARTY.md](THIRD-PARTY.md): the third-party code, and the 3dfx and ATI drivers in the app

## Good to know

- **AMD GPU requirement.** This build targets Intel Macs with discrete AMD Radeon GPUs supporting Metal
  (`MTLGPUFamilyMac2`). Intel integrated GPUs have not been tested and may lack required Metal capabilities or memory
  headroom.
- **Mac OS 9 install media.** Use an Apple CD image or the 2013 Universal edition (MacOS9Lives); Chinese and Japanese
  CDs install too. Only one image tried, an English 9.2.2 Universal edition of 2002 (macos-922-uni.zip), stopped
  in its installer with a read error in five tries of eight; the cause is not found yet.
- **Mac OS 9 disks** are at most 128 GB, the limit of the ATA driver on its CDs. Mac OS X disks go up to 2047 GB.
- **Old installers in Mac OS 9.** Some installers of the 1990s, Zork Nemesis's among them, put their Sound Manager 3.1
  in place of Mac OS 9.2.2's own (3.7.1); newer games then quit with "SoundLib--SoundConverterSetInfo could not be
  found". Copy Mac OS 9.2.2's Sound Manager back into System Folder › Extensions, for instance from the System Folder
  that Classic uses, and restart.
- **Small icons in Mac OS 9.** On the Radeon 9000 a few of them, some in the Apple menu, are drawn on a white box.
- **RAVE on the Radeon 9000 in Mac OS 9.** ATI's RAVE draws no fog.
- **Quake 3 in Mac OS 9** can quit with "an error of type 3" when its video mode changes in the game, with or without
  the Voodoo 5. Quit and restart Quake 3 after changing the mode.
- **Classic** in Tiger needs a Mac OS 9.2.2 System Folder that you bring in a disk image or an archive. Files dropped
  one by one lose their resource forks.
- **Video memory.** Tiger starts with 128 MB (with 256 a fresh Tiger could panic); Leopard with 256.
- **Sleep.** Mac OS X cannot sleep in Ptolemy. In Tiger set Energy Saver to never sleep; in Leopard, Ptolemy Tools
  keep the system awake.
- **Files** dropped onto the window lose their resource forks, type and creator. Insert a disk image to keep them.
- **Mac OS X 10.0 and 10.1** are there so that every PowerPC Mac OS X can start, not for work:
  - they have no Quartz Extreme and no Ptolemy Tools;
  - their drivers know only the Radeon 7500 and the first Radeon;
  - the mouse is captured in the window.
- **Dual G4** is Leopard only: Tiger wakes every processor 100 times a second.
- **Voodoo 5 beside the Radeon.** Icons can move to the Voodoo's second "monitor", where the pointer may misbehave. For
  full stability, use one card or the other.
- **Voodoo 5 SLI and anti-aliasing** run at half the speed of one chip or less. Single Chip Only, which new machines
  start with, gives full speed on the AMD GPU.
- **Not available:** a G5 (planned for 1.1), Mac OS 8, CD audio, game controllers, sound input, incoming network
  connections.

## Building

On an Intel (`x86_64`) Mac with Xcode command line tools and Python 3:

```sh
MTL_DEBUG_LAYER=1 sh build.sh --test                                     # build x86_64 engine and run tests
PT_PRODUCT_ENGINE=build/ptolemy-engine sh tools/build-product.sh --test  # build & self-test Ptolemy.app (x86_64-only)
```

The firmware ROM, Ptolemy Tools and the app have their own steps: see [docs/x86_64.md](docs/x86_64.md) and
[docs/building.md](docs/building.md).

## Special thanks

- dadanobel (upstream Ptolemy), adespoton, startergo, tux-linux
- [OpenBIOS](https://github.com/openbios/openbios), [macos-powerpc](https://github.com/macos-powerpc), Mesa

## Changes since beta 6

- **Ptolemy 1.0 parity on Intel `x86_64` + discrete AMD Metal.** Merged all Ptolemy 1.0 features and fixes while
  preserving the full Intel VT-x/EPT `x86_64` JIT and discrete AMD Radeon Metal backend.
- **Your language.** Ptolemy's interface comes in seven languages. Choose one in Ptolemy › Language; by default it
  follows the Mac.
- **CPU Speed.** Each machine's Settings has a slider that slows its processor to a real G3 or G4 clock rate. It also
  has two steps on the way to your Intel Mac's full speed. Useful for games that run too fast.
- **Mac OS 9.**
  - The installer no longer stops at "About 4 minutes" (#36).
  - Chinese and Japanese CDs install.
  - Newer ATI drivers (Graphics Accelerator 5.6.5) go in with the system.
  - 256 colours draw correctly.
  - The pointer moves smoothly.
  - Memory goes up to 1.5 GB, the system's limit.
  - An OS X-like Dock is offered once after the install.
- **Windows.**
  - A window keeps the system's proportions when you resize it (#25).
  - A window and full screen each offer the other's display mode (#17).
  - The Dock shows the machine's name (#46) and its system's emblem (#29).
- **Colour.** With Mac OS X's own display profile the picture is no longer washed out (#19).
- **Network.** It can be off for a machine (#39). The web gateway for old browsers is a machine setting (#27).
- **Disk images.** Ptolemy says why it refuses an image: incomplete, no Mac OS on it, or a Mac OS it does not run.
- **Graphics (AMD Metal).**
  - On the Radeon 9000, Quake 3's decals no longer flicker and its HUD is whole.
  - In Unreal Tournament 2004 on Leopard, the weapon and the enemies no longer vanish in some places.
  - On the Voodoo 5, 3dfx MacTools' SLI and 2× and 4× anti-aliasing no longer stop Mac OS 9, and they are drawn on
    the Mac's AMD GPU. Quake 3's decals in 32-bit colour no longer break into pieces.
  - GPU-resident 2D blits (overlapping self-scroll & `SRC_ENDIAN`-swapped GART uploads), full-height scanout import,
    and lock-free CP MMIO/VBL paths keep desktop compositing smooth on discrete AMD GPUs.
- **Processor (`x86_64`).**
  - 512 MiB shared JIT cache, 16-entry circular RAS, 8K L1 / 4-way 32K-set L2 indirect jump caches, inline 128-bit
    `vsl`/`vsr`, inline double-operand single-precision FP / `frsp` / `fcmpu` / `fctiw` fast paths, `mtdbat`
    short-circuits, `smp_lock`-free FP VMCALLs, and Ptolemy 1.0 JIT relink/IRQ-flush/code-reuse/CPU-pace parity.
- **Mac OS X 10.0 and 10.1.**
  - Cheetah no longer panics after its welcome movie, and the movie plays in its colours.
  - Puma's movie draws.
  - The sound and clocks of both run at the right speed.
- **Reliability.**
  - A machine's disk is flushed when it closes.
  - A machine runs in one engine at a time.
  - Damaged disk images are refused safely, where one could make Ptolemy crash or write outside a partition.
  - Ptolemy Tools 1.0.
- **Machines without a system.** File › New Machine Without a System… makes a machine with a blank disk, for
  experiments with other PowerPC systems. Like a Mac, it starts from its CD or disk, and without a system shows a
  folder with a question mark over Open Firmware's prompt. Unsupported.
- **Drag and drop.** Automatic mouse capture waits until no button is down, so a drawing stroke is not cut (#40). A
  machine's folder is a package in the Finder (#31).

## License

GPL-2.0-or-later; see [LICENSE](LICENSE). Mac OS X, Metal, Halo, Doom 3 and the other names here are trademarks of
their owners. Ptolemy is not affiliated with Apple or with any of them.
