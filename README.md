<p align="center"><img src="assets/github-social-1280x640.jpg" alt="Ptolemy" width="640"></p>

# Ptolemy (Intel x86_64)

[docs/open_letter.md](docs/open_letter.md): An Open Letter on the Use of AI in the Project · [docs/x86_64.md](docs/x86_64.md): Intel x86_64 & Discrete AMD GPU Port Notes

Ptolemy-x86_64 is an Intel (`x86_64`) Mac port forked from [dadanobel/ptolemy](https://github.com/dadanobel/ptolemy)
(originally built for ARM64 Macs). It runs Mac OS 9.2.2 and Mac OS X from 10.0 to Leopard 10.5 for PowerPC, unmodified
(their own kernel or nanokernel, drivers, Finder and applications), in a window or full screen on an Intel Mac. The
PowerPC code is translated directly to `x86_64` and runs on the Mac's Intel CPU cores under `Hypervisor.framework`
(Intel VT-x + EPT); the systems' own graphics drivers drive an emulated ATI Radeon 9700, Radeon 9000 or 3dfx Voodoo 5
5500, whose 2D and 3D work runs on the Mac's discrete AMD Radeon GPU through Metal. This release ships an
`x86_64`-only binary (no ARM slice).

**1.0 beta 6 (Intel x86_64)** — a hobby project, made for fun by a human and several frontier models. Expect rough
edges: most applications and games have never been tried.
[Download it](#download) · [what's new](#whats-new-in-beta-6-intel-x86_64) · [how it works](#how-it-works) · [build it](#building)

<p align="center"><img src="assets/screenshots/ptolemy-window.png" alt="Ptolemy's window with its machines" width="720"></p>

## In short

If you miss your Power Mac G4 or PowerBook G4, Ptolemy gives you one back, in a window on your Intel Mac.

- **Your own Mac OS.** Make an image of your Mac OS 9.2.2 CD or your Mac OS X CDs or DVD, drop it onto Ptolemy's
  window, choose the disk size, and the installer runs as it did then. Ptolemy does not include or download Apple
  software.
- **Mac OS 9 on its own.** Not Classic inside Mac OS X: Mac OS 9.2.2 starts by itself, with sound, the network, 3D on
  the Radeon 9000 (RAVE and OpenGL) and, if you choose it, Glide on a Voodoo 5 beside it.
- **Native Intel VT-x + `x86_64` JIT.** PowerPC G3/G4 code compiles directly to `x86_64` (using MOVBE, SSE4.1, AVX2,
  and FMA3/VEX-128) and runs inside Intel VT-x with 4 KiB shadow `CR3` page tables, PCID, and INVPCID — matching
  PowerPC's 4 KiB page size 1:1.
- **3D on your Mac's AMD GPU.** Emulated Radeon 9700, Radeon 9000, and Voodoo 5 5500 workloads execute natively on
  discrete AMD Radeon GPUs via Metal (`MTLGPUFamilyMac2`): Quartz Extreme, Core Image, OpenGL, RAVE, and Glide.
- **At home on today's Mac.** The clipboard both ways (in Mac OS 9 too), files dropped onto the window, disk images
  inserted as USB disks, sound, the network and the Mac's camera in Photo Booth.
- **Several machines.** Each has its own disk, processor (G3 750, G4 7400, G4 7455, G4 7447A, Dual G4 for Leopard),
  graphics card and memory. Disks are sparse bundles: they take only the space they use.

## What's new in beta 6 (Intel x86_64)

<p align="center"><img src="assets/readme/beta6-mac-os-9.jpg" alt="Mac OS 9: Radeon 9000 for the desktop, RAVE and OpenGL; Voodoo 5 5500 for Glide" width="640"></p>

- **Native Intel `x86_64` VT-x + JIT backend (`epicycle/hvf_x86_64.c`, `epicycle/jit_x86_64.c`).** Dedicated `x86_64`
  dynamic binary translator with a 512 MiB shared JIT cache, 16-entry circular in-guest Return Address Stack (`bl`/`blr`),
  8,192-entry L1 and 4-way 32,768-set L2 indirect jump caches, resident self-loops, 3-operand VEX-128 FP/VMX codegen,
  PCID/INVPCID lazy TLB management, stride-gated `#PF` prefetching, and automatic `--no-hvf` userspace JIT fallback.
- **Discrete AMD Radeon Metal renderer (`MTLGPUFamilyMac2`).** Built for discrete AMD GPUs without unified memory or
  framebuffer fetch (tested on AMD Radeon Pro 5300 / Navi 14): private render/depth targets, pooled `Shared` upload and
  readback staging buffers, GPU compute kernels for packed 16-bit texture formats, ping-pong ROP blending, GPU-resident
  2D blits (including `SRC_ENDIAN`-swapped GART uploads and overlapping scrolls), and lock-free CP MMIO/VBL paths.
- **Mac OS 9.2.2.** Ptolemy installs it from your CD onto a disk it prepares with Apple's own driver from that CD, and
  starts it on a Power Mac G4 (Sawtooth) with a G4 7455 and a Radeon 9000. Sound, the network (DHCP), the Radeon's
  RAVE and ATI OpenGL work; display modes and the cursor come from Ptolemy's display driver for Mac OS 9.

  **If you miss the OS X Dock in OS 9, try [Ptolemy Dock](https://github.com/dadanobel/ptolemy-dock).**
- **Ptolemy Tools Classic**, in Mac OS 9's Extensions: the clipboard both ways (Cyrillic too, with the Cyrillic
  Language Kit installed), files to and from the Mac, an orderly shut down from Ptolemy's window.
- **3dfx Voodoo 5 5500.** A model of the VSA-100 for 3dfx's own Mac drivers: Glide games (Unreal, Unreal Tournament,
  Carmageddon 2, F/A-18 Korea) and 3dfx's RAVE and OpenGL. A Mac OS 9 machine has the Radeon 9000 by default; in its
  Settings (Graphics) it can take the Voodoo 5 beside the Radeon, as people had it, or the Voodoo 5 alone. With both,
  the Voodoo's picture appears when a game uses it, or with View › Voodoo5 Screen (Ctrl+Cmd+5). Its triangles are
  drawn on the Mac's AMD GPU through Metal, in batches.
- **Radeon 9000.** The R200 family's 3D (vertex processing, texture units, fog, stipple) translated to Metal on AMD, for
  Jaguar, Mac OS 9 and, as an option, Tiger.
- **Jaguar 10.2 and Panther 10.3** install from their CDs and run with Ptolemy Tools: Jaguar on the Radeon 9000 (the
  only card its ATI driver knows), Panther on the Radeon 9700.
- **Processors by system**, as they boot to the desktop: Mac OS 9 and Panther on the G3, G4 7400 and G4 7455; Jaguar on
  all single processors; Tiger on the G3, G4 7400 and G4 7447A; Leopard on the G4 7400 and G4 7447A, one or two.
- **Hardware-accelerated AltiVec on `x86_64`.** Epicycle keeps up to 10 AltiVec registers live in `XMM6..XMM15` using
  SSE2, SSSE3, SSE4.1, and FMA3/VEX-128, including 128-bit `vsl`/`vsr`, `vmaddfp`/`vnmsubfp`, and `vrefp`, passing
  differential tests bit for bit against `epicycle/altivec.c`.
- **Apple Hardware Test** and Apple Service Diagnostic pass on the processor, floating point, AltiVec, caches and
  memory; tests that need hardware Ptolemy does not have (FireWire, a modem) fail with that reason.
- **Disks larger than 128 GiB** (LBA48).
- **Mac OS X 10.0 and 10.1, for the curious.** They install from their CDs and start on a Radeon 7500 (10.1) or the
  first Radeon (10.0). Not tuned and not for everyday use: see [Mac OS X 10.0 and 10.1](#mac-os-x-100-and-101).
- **Doom 3 `_currentRender` optimization in Leopard.** A frame sampled as a larger texture no longer forces a GPU
  read-back every frame.
- **Textures with perspective on the Radeon 9000 in Mac OS 9.** ATI's RAVE sends vertices already in screen
  coordinates with their 1/W; they are now interpolated with it, as the card does.
- **ATI's OpenGL in Mac OS 9 without the stalls.** The emulated Radeon reports 2D/3D engine idle-clean status so ATI's
  OpenGL renderer does not stall polling before pixel readbacks.
- **Finer texture coordinates & bulk LFB writes on the Voodoo 5.** S and T iterate with 32 fraction bits like W, and
  direct 3D frame-buffer writes are batched cleanly into Metal.
- **Machines on an external disk.** File › Machines Folder… chooses the folder whose machines Ptolemy lists and where
  it makes new ones; it can be on an external disk.
- **System emblem in the Dock.** The running machine shows its booted guest OS emblem in the Dock.
- **Fixed:**
  - Time Machine in Leopard recognizes the emulated Ethernet interface as built-in so Time Machine backs up.

## Emulated, translated, native

Ptolemy is an emulator: Intel `x86_64` Macs cannot run PowerPC code directly, and every part of the PowerPC Macs the
systems see is modelled in software. What makes it fast is where that work runs.

- **Emulated: the machine.** The board, disk, CD/DVD, USB, network, sound and the graphics cards (Radeon 9700,
  Radeon 9000, Voodoo 5) are models written for Ptolemy, close enough to the real hardware for the systems' own drivers.
- **Translated: the processor.** Epicycle compiles the systems' PowerPC code, kernels and Mac OS 9's nanokernel
  included, to `x86_64` one block at a time and keeps the translations in a 512 MiB shared cache; an interpreter
  handles rare instructions and corner cases.
- **On the Intel Mac's hardware.** The translated code runs on the Mac's Intel CPU cores inside a `Hypervisor.framework`
  VT-x vCPU. The Intel MMU does the PowerPC's address translation through 4 KiB shadow `CR3` page tables (with PCID and
  INVPCID) backed by EPT, so a guest load or store is a single `x86_64` `MOVBE` instruction. The graphics cards' drawing
  runs on the Mac's discrete AMD GPU: their vertex and fragment work becomes native Metal shaders.
- **Added to the systems.** Ptolemy's display drivers for Mac OS X and Mac OS 9 (modes up to the window's size,
  cursor, gamma), which the firmware hands to the system, and Ptolemy Tools / Ptolemy Tools Classic in Mac OS 9
  (clipboard, file transfer, shut down), which Ptolemy.app installs with each machine. They talk to Ptolemy through
  private calls instead of emulated hardware. The systems' own files are not changed.

`Hypervisor.framework` gives the translated code a hardware memory management unit (4 KiB shadow `CR3` + EPT) and
isolation; it does not run PowerPC code natively the way a VM runs a guest of the same architecture. Rather, Epicycle
translates a whole PowerPC Mac — kernel, MMU, and drivers included — directly to `x86_64` on emulated hardware.

## How it differs from other emulators

Ptolemy is a PowerPC Mac emulator written from scratch, and this fork brings its entire processor translator and
Metal graphics stack natively to Intel `x86_64` Macs with discrete AMD GPUs. The processor translator, the PowerBook G4
and Power Mac G4 boards with their disk, CD/DVD, USB, network and sound, the Radeon 9700, Radeon 9000 and Voodoo 5, and
the tools inside the systems are Ptolemy's own code; no code from other emulators is included. The borrowed parts are
the firmware (a fork of OpenBIOS) and the Voodoo 5's drivers and ROM from 3dfx's Macintosh CD (see
[THIRD-PARTY.md](THIRD-PARTY.md)).

Compared with general-purpose emulators such as QEMU/UTM:

- **Processor.** Epicycle generates `x86_64` machine code directly, without an intermediate representation: PowerPC GPRs
  stay in `RBX`/`R14`/`R15`/`R8..R10`, FPRs and AltiVec vectors stay cached in `XMM6..XMM15` (with SSE4.1, AVX2, and
  3-operand VEX-128/FMA3), blocks link by direct branches plus a 16-entry in-guest Return Address Stack and 8K L1 / 4-way
  32K-set L2 jump caches, and guest memory accesses execute as single `MOVBE` instructions inside an Intel VT-x vCPU
  with native 4 KiB shadow `CR3` page tables (matching PowerPC's 4 KiB pages 1:1).
- **Graphics on AMD Metal.** Ptolemy's Radeons are close enough to the real cards for the systems' own ATI drivers, and
  its Voodoo 5 for 3dfx's: their command processors and 2D engines are modelled, and their 3D becomes native Metal
  shaders running on your Intel Mac's discrete AMD Radeon GPU (`MTLGPUFamilyMac2`). Quartz Extreme, Core Image, OpenGL,
  RAVE and Glide run on the AMD GPU, with 3D optionally drawn at 1.5× internal resolution.
- **Two processors.** Leopard runs on a Dual G4 with two concurrent Intel VT-x vCPU threads, per-vCPU L2 caches and
  shadow `CR3` pools, and native `x86_64` TSO memory ordering.
- **At home on macOS.** A native launcher, sound through Core Audio, H.264 on the Mac's decoder through a QuickTime
  codec, the Mac's camera as a USB camera, the clipboard both ways, files dropped onto the window, and a web gateway
  that lets Safari open today's HTTPS sites.
- **Checked against the real thing.** The `x86_64` translator is verified instruction by instruction against
  `epicycle/interp.c` and `epicycle/altivec.c` across 12 differential modes (userspace, HVF, `PT_MAXBLK=1`,
  `PT_NOLINK=1`, `PT_X64_LOOP=0`, `PT_NO_FMA3=1`, `PT_NO_PCID=1`, `PT_NO_INVPCID=1`) plus 2-CPU SMP tests; Antiochus
  and discrete Metal contract suites verify pixel accuracy under `MTL_DEBUG_LAYER=1` with zero Metal API Validation
  errors.

## How it works

### The machines

For Mac OS X, Ptolemy emulates a 2005 15-inch PowerBook G4 (PowerBook5,8) with a 1.67 GHz G4 7447A,
a 167 MHz bus and up to 2 GB of memory.

The `Mac OS ROM` file that Mac OS 9 loads at startup doesn't recognize this PowerBook model.
To boot Mac OS 9, Ptolemy emulates an older Power Mac G4 (PowerMac3,1, Sawtooth) upgraded with
a G4 7455 processor card and a Radeon 9000 Mac Edition.

| Part | Model | Source |
|---|---|--- |
| CPU | Epicycle (`x86_64` VT-x + JIT): G3 750, G4 7400, G4 7455, G4 7447A, two 7447A | `epicycle/` |
| PCI/AGP host | UniNorth: configuration space, BAR assignment, AGP GART | `src/board.c`, `src/firmware.c` |
| MacIO | KeyLargo: OpenPIC, VIA and PMU, DBDMA, Screamer sound | `src/platform.c`, `src/pmu.c`, `src/dma.c`, `src/audio.c` |
| Storage | ATA disk (LBA48), ATAPI CD/DVD-RW, USB mass storage | `src/ata.c`, `src/atapi.c`, `src/scsi.c`, `src/usb_msc.c` |
| USB | OHCI with HID keyboard, tablet and mouse; the Mac's camera as a UVC camera | `src/ohci.c`, `src/hid.c`, `src/input.c`, `src/usb_uvc.c` |
| Network | RTL8139 (Mac OS X), GMAC (Mac OS 9), user-mode NAT | `src/net_rtl.c`, `src/net_gem.c`, `src/net_user.c` |
| Graphics | Optics (discrete AMD Metal): ATI Radeon 9700 (R300) and Radeon 9000 (RV250); 3dfx Voodoo 5 5500 (VSA-100) | `src/optics/`, `src/vsa100*.c` |
| Firmware | A fork of OpenBIOS (Open Firmware) | `firmware/openbios/` |

### Epicycle: the processor (`x86_64`)

<p align="center"><img src="assets/readme/beta6-epicycle.jpg" alt="Epicycle: PowerPC to x86_64, block by block" width="640"></p>

Epicycle translates PowerPC code directly to `x86_64` one block at a time, without an intermediate representation: a
6-slot GPR cache and 10-slot `XMM` FPR/VMX cache per block, resident self-loops, blocks linked by direct jumps, a
16-entry circular in-guest Return Address Stack for `bl`/`blr`, 8,192-entry L1 and 4-way 32,768-set L2 indirect jump
caches, and CR-in-RAX compare/branch fusion. It runs inside an Intel VT-x `Hypervisor.framework` vCPU with guest RAM
mapped via EPT and 64 LRU 4 KiB shadow `CR3` address spaces using hardware PCID and INVPCID (plus an automatic
`--no-hvf` userspace JIT fallback). The PowerPC MMU (BATs, segment registers, hashed page table) is modelled in `mmu.c`
with stride-gated `#PF` prefetching and inline `mtdbat` short-circuits; device accesses leave the vCPU via EPT
violations or `VMCALL`s. Floating point follows PowerPC rounding and FPSCR rules with 3-operand VEX-128/FMA3 codegen
(and SSE2 fallback via `PT_NO_FMA3=1`), and AltiVec executes in `XMM` registers using SSE2/SSSE3/SSE4.1/FMA3. See
[docs/x86_64.md](docs/x86_64.md) and [epicycle/README.md](epicycle/README.md) for full technical details.

### Optics: graphics on AMD Metal

<p align="center"><img src="assets/readme/beta6-optics.jpg" alt="Optics: PM4 commands to GPU state to AMD Metal, for the Radeon 9000 and the Radeon 9700" width="640"></p>

Optics, the Radeon model, works at the level of the card's registers and command ring, so ATI's own drivers for
Mac OS X and Mac OS 9, OpenGL, RAVE and Quartz Extreme run as they would on the real card. The Radeon 9000 (R200)
translates its fixed-function transform, lighting and texture stages into the same Metal shaders as the Radeon 9700's
programs (`src/optics/r200.c`). On discrete AMD Radeon GPUs (`MTLGPUFamilyMac2`, without unified memory or framebuffer
fetch), Optics executes each draw natively on the AMD GPU:

- the card's vertex and fragment programs compile to Metal shaders with fog, clip planes, hardware blending, and
  ping-pong destination-copy ROP (`GL_LOGIC_OP`) built in; compiled program stores persist across launches;
- compute kernels decode packed 16-bit (`B5G6R5`/`BGR5A1`/`ABGR4`), DXT, and YUV textures directly on the AMD GPU;
- render targets and depth buffers live in `MTLStorageModePrivate` VRAM on the AMD GPU, dynamic vertex/index uploads
  share pooled 256-byte-aligned `MTLStorageModeShared` slabs, and managed resources explicitly synchronize across the
  PCIe bus;
- EPT page protection (`hv_vm_protect`) tracks CPU/VRAM coherency while GPU-resident 2D blits (surface copies,
  overlapping scrolls, `SRC_ENDIAN`-swapped GART uploads, and solid fills) keep desktop compositing frames native on
  the AMD GPU without synchronous readbacks;
- lock-free `CP_RB_WPTR` doorbells, `RBBM_STATUS` polls, and leaf-locked `GEN_INT_STATUS`/VBL paths eliminate CP lock
  stalls on the vCPU threads;
- the window presents through a `CAMetalLayer` at 60 Hz, using MetalFX Spatial upscaling when supported by the AMD GPU
  (with a bilinear + CAS Metal shader fallback).

The engine links Apple's frameworks only: no host OpenGL, no Vulkan layer, no shader cross-compiler.
[docs/x86_64.md](docs/x86_64.md), [docs/metal.md](docs/metal.md), and [docs/graphics.md](docs/graphics.md) describe
the discrete AMD Metal architecture and graphics coverage in detail.

### The Voodoo 5

<p align="center"><img src="assets/readme/beta6-metal.jpg" alt="Metal: the guest's 3D on the Mac's AMD GPU, for the Radeon and the Voodoo 5" width="640"></p>

The VSA-100 model takes 3dfx's command FIFO, its 2D engine and its triangle setup as the card does. Triangles are
collected in batches and drawn by a Metal shader on the AMD GPU compiled from the same C as the CPU's reference path,
so each pixel gives the same bits either way (the host tests compare them). A batch keeps its pixels in GPU memory until
anything else reads the card's memory - the CPU, the 2D engine, a texture download, the display - so the guest rarely
waits for the GPU. What the CPU writes straight into the Voodoo's 3D frame buffer goes into memory of its own and
reaches the card in bulk, before anything else touches it.

### Two processors (Dual G4)

<p align="center"><img src="assets/screenshots/leopard-dual-g4-cinebench.jpg" alt="Cinebench R10 in Leopard on Dual G4" width="640"></p>

A Leopard machine can have two G4 7447A processors, as in a dual-processor Power Mac G4. Each processor runs on its own
host thread with its own Intel VT-x vCPU, L2 jump cache, and shadow `CR3` pool, and guest code on both runs in parallel
on two of the Intel Mac's cores.

- **One engine lock.** A processor's thread holds it whenever it is outside guest code: translating, handling shared
  exits, running a device model, walking page tables (CPU-private FP/conversion VMCALLs bypass the lock). A change the
  other processor must not run across (code flushes, timebase updates) stops it cleanly at a block boundary.
- **Leopard starts the second processor itself**, as on the real machine: it is held in reset until the kernel
  releases it through KeyLargo. The OpenPIC delivers interrupts and inter-processor interrupts to both via
  `hv_vcpu_interrupt`. Both read one monotonic timebase; each has its own decrementer.
- **Memory order.** Intel `x86_64` provides Total Store Ordering (TSO), which is stronger than PowerPC's memory model.
  PowerPC barriers map directly to `x86_64`: `sync` is `mfence`, `lwsync`/`eieio` are no-ops under TSO, `isync` is
  `lfence`, and `lwarx`/`stwcx.` use `lock cmpxchg`. SMP correctness tests (atomic counters, Dekker store buffering,
  cross-CPU `tlbie`/`tlbsync` shootdowns, and lazy INVPCID flushes) pass with zero violations.
- **Idle.** An idle processor naps via `MSR.POW`, and its thread polls briefly before sleeping so quick hand-overs
  between CPUs avoid wake-up latency.

Tiger keeps one processor: its kernel wakes every processor 100 times a second, idle or not.

### Inside the systems: Ptolemy Tools

Ptolemy Tools run inside Mac OS X 10.2 to 10.5 and talk to the engine through private calls instead of emulated
hardware. The display driver, which the firmware hands to Mac OS X, gives display modes up to the window's size, a
hardware cursor and gamma. Ptolemy Agent, in the menu bar, carries the clipboard and files, restarts and shuts down the
system in order and, in Leopard, keeps the system from sleeping on its own. Ptolemy Video, a QuickTime codec, hands
H.264 to the Mac's decoder, and a small DrawSprocket helper lets full-screen games of the Mac OS 9 era show their
windows. Ptolemy.app installs the Tools into every new machine and updates them on machines made with an earlier beta;
Tools someone else put in that place are left alone. In Mac OS 9, Ptolemy Tools Classic (in the Extensions folder) carry
the clipboard both ways and files and shut the system down in order, and Ptolemy's display driver for Mac OS 9 gives its
display modes and cursor. The systems' own files are not changed.

### How it is tested

- `MTL_DEBUG_LAYER=1 sh build.sh --test` builds the `x86_64` engine and runs its test suite: the `x86_64` JIT against
  the interpreter (userspace and Intel VT-x HVF), 2-CPU SMP VT-x tests, bare-metal PowerPC programs for MMU/exceptions,
  each device model, and Optics/Voodoo 5 Metal tests under `MTL_DEBUG_LAYER=1` and ThreadSanitizer.
- `MTL_DEBUG_LAYER=1 python3 tools/test-optics-contracts.py` validates every Optics & discrete AMD Metal contract with
  zero Metal API Validation errors.
- **Antiochus**, in the Ptolemy Tools menu, runs CPU and GPU cases inside Mac OS X and compares every GPU image with
  Apple's software renderer.
- Apple Hardware Test and Apple Service Diagnostic run inside the machines; Voodoo 5 traces recorded from games are
  replayed frame by frame against the model.

## Components

| Name | What it is | Where |
|---|---|--- |
| **Epicycle (`x86_64`)** | PowerPC G3/G4 to `x86_64` JIT + Intel VT-x/EPT `Hypervisor.framework` backend (MOVBE, SSE4.1, AVX2, FMA3/VEX-128, PCID, INVPCID) | `epicycle/` |
| **Optics (AMD Metal)** | ATI Radeon 9700 (R300) and Radeon 9000 (R200) model tailored for discrete AMD Radeon Metal GPUs (`MTLGPUFamilyMac2`): command processor, GPU-resident 2D engine, vertex/fragment programs and R200 fixed-function stages translated to Metal | `src/optics/` |
| **Voodoo 5** | 3dfx VSA-100 model: command FIFO, 2D engine, triangle setup and pixel pipeline, triangles drawn on AMD Metal; 3dfx's own Mac OS 9 drivers (Glide, RAVE, OpenGL) drive it | `src/vsa100*.c` |
| **Harmonics** | Screamer sound and its DBDMA channels, played through Core Audio | `src/audio.c`, `src/audio_macos.c` |
| Machine | PowerBook5,8 for Mac OS X and Power Mac G4 (PowerMac3,1) for Mac OS 9: G4 7447A or 7455, up to 2 GB, MacIO, PMU, ATA disk, ATAPI CD/DVD, USB keyboard, tablet, mouse and storage, RTL8139 and GMAC Ethernet with user-mode networking, NVRAM | `src/`, `include/` |
| Firmware | A fork of [OpenBIOS](https://github.com/openbios/openbios) (Open Firmware), built reproducibly | `firmware/openbios/` |
| Ptolemy Tools | Run inside Mac OS X 10.2 to 10.5: display driver (modes, hardware cursor, gamma), clipboard, file transfer, orderly restart and shut down, H.264 for QuickTime on the Mac's decoder, DrawSprocket games. Ptolemy Tools Classic and a display driver for Mac OS 9 | `guest/` |
| Ptolemy.app | Intel `x86_64`-only launcher: installs Mac OS 9.2.2 and Mac OS X from your own disc images, keeps several machines in a folder you choose, sets disk size, processor, graphics card and memory | `product/` |

Apart from the firmware and the Voodoo 5's drivers and ROM, which are 3dfx's own and come from its Macintosh CD,
everything in the machine was written for Ptolemy. Ptolemy contains no Apple software.
[THIRD-PARTY.md](THIRD-PARTY.md) lists every outside component, including test-only ones.

## Download

`Ptolemy-x86_64-1.0b6.zip` on the [Releases](https://github.com/PsychoSync/Ptolemy-x86_64/releases) page (`x86_64`-only
app bundle, no ARM slice). You need:

- An **Intel (`x86_64`) Mac** with Intel VT-x (`Hypervisor.framework` support), a **discrete AMD Radeon Metal GPU**
  (`MTLGPUFamilyMac2`), and **macOS 15 Sequoia or later**.
- An image of your own install disc: Mac OS 9.2.2 (a retail or universal CD), Mac OS X Jaguar 10.2 or Panther 10.3
  (CD 1; Ptolemy asks for the next ones), Tiger 10.4 or Leopard 10.5 (DVD). Ptolemy does not include or download Apple
  software.

Unzip it and move Ptolemy.app to Applications. Ptolemy is signed ad hoc (with the `com.apple.security.hypervisor`
entitlement on `ptolemy-engine`), not notarized by Apple, so macOS refuses to open it the first time. Open System
Settings → Privacy & Security and click Open Anyway next to the message about Ptolemy, or remove the quarantine in
Terminal:

```sh
xattr -dr com.apple.quarantine /Applications/Ptolemy.app
```

Then choose your disc image in Ptolemy (or drop it onto the window), set the disk size and start. The installer runs
in the window; when it restarts, Ptolemy copies Ptolemy Tools onto the new disk and starts the new system from it. For
Jaguar and Panther, Ptolemy asks for the next CD when the installer wants it. To update Tiger to 10.4.11, drop Apple's
Mac OS X 10.4.11 Combo Update (PPC) onto the window: it arrives on Tiger's desktop.

**Full screen.** View → Full Screen; Ctrl+Cmd+F leaves it. In full screen the top and bottom edges belong to the
system inside, so its own menu bar works as on a real Mac; hold Option at the top edge to bring up the Mac's menu bar.
While a machine runs, the Machine menu of Ptolemy's main window has its commands too - show it, pause, restart, shut
down, insert or eject a disk image, send and get files, full screen on or off - for when it is full screen on another
desktop.

### An image of your install disc

You need the disc and a CD/DVD drive, such as Apple's USB SuperDrive.

1. Insert the disc and open Disk Utility (Applications → Utilities).
2. Select the disc in the sidebar and choose File → New Image → Image from the disc (for example "Mac OS X Install
   DVD").
3. Choose the format DVD/CD master, no encryption, and save.

Ptolemy takes the resulting `.cdr` file, as well as `.dmg`, `.iso` and `.toast` images. A Mac OS 9 CD may be a plain HFS
disc; Disk Utility makes its image the same way. We do not recommend the Mac OS 9 image called
[macos-922-uni.zip](https://www.macintoshrepository.org/download.php?id=2102), nor install CDs made for one particular
Mac model.

## What has been tried (Intel x86_64 + AMD Radeon Pro 5300)

Developed and verified on a **2020 27-inch Intel iMac** (Comet Lake `x86_64` with MOVBE, SSE4.1, AVX2, FMA3, PCID,
INVPCID; **AMD Radeon Pro 5300** discrete GPU) running macOS 15+:

| Area | Verified on Intel x86_64 + AMD Radeon Pro 5300 |
|---|--- |
| Mac OS X Tiger 10.4 | Boots from DVD/disk to desktop with Quartz Extreme on AMD Metal |
| Mac OS X Leopard 10.5 (1 & 2 CPUs) | Boots in ~53 s on Dual G4 with Quartz Extreme desktop up to ~56 FPS, smooth Dock/WindowServer compositing, and Antiochus verified (`CPU=2511`, `GPU=1056`, `gpu_speed=1667`, `Overall=452`) |
| Discrete AMD Metal contracts | Zero Metal API Validation errors under `MTL_DEBUG_LAYER=1`: ROP ping-pong, R200 fixed-function, RGB565 compute unpack, MetalFX Spatial scaler, 1×/1.5× depth scaling, MSAA+ROP, GPU-resident 2D blits (overlapping self-copy & `SRC_ENDIAN=2` uploads), and 1× Antiochus geometry/scene parity |
| `x86_64` JIT & VT-x differential suite | Bit-for-bit parity against `epicycle/interp.c` and `epicycle/altivec.c` across all 12 modes (userspace, HVF, `PT_MAXBLK=1`, `PT_NOLINK=1`, `PT_X64_LOOP=0`, `PT_NO_FMA3=1`, `PT_NO_PCID=1`, `PT_NO_INVPCID=1`) plus 2-CPU SMP HVF tests |
| Supported PowerPC systems & 3D | Inherits Ptolemy 1.0 beta 6's full board/device/graphics model: Mac OS 9.2.2 (Radeon 9000 RAVE/OpenGL + Voodoo 5 Glide/RAVE/OpenGL), Jaguar 10.2, Panther 10.3, Tiger 10.4, Leopard 10.5, and experimental 10.0/10.1 |

Everything else is untested on Intel/AMD hardware. Bug reports and test results on other Intel Macs and AMD Radeon
GPUs are welcome.

## Mac OS X 10.0 and 10.1

They are in Ptolemy so that every PowerPC Mac OS X can start, not for work. Ptolemy creates such a machine with a note
saying so. Why:

- **10.0 was hardly finished.** Apple sold Cheetah in March 2001 for $129, after a public beta. At launch it could not
  play DVDs or burn discs (audio CDs came with 10.0.2, two months later), its interface responded slowly, kernel panics
  were common, printer support was thin and few applications ran natively. New Macs still started Mac OS 9 by default.
  It is often called a paid beta, and not unfairly.
- **Apple said as much with 10.1.** Puma came six months later, in September 2001, as a free update for every 10.0
  owner, with DVD playback, easier burning and a faster interface. Even 10.1 lacks much that later software expects.
- **Window compositing on the CPU.** Quartz Extreme, which hands the compositing to the graphics card, came with 10.2.
  On 10.0/10.1 the emulated G4 composites every window in software, so the Mac's AMD GPU helps far less than elsewhere.
- **Drivers and a machine of 2001.** Their ATI drivers know only the cards of that time and use the old NDRV display
  path; Ptolemy gives them a Radeon 7500 (10.1) or the first Radeon (10.0) as a thin layer over its Radeon 9000 model,
  untuned. Their kernels predate the G4 7447A (they run on the 7400 or 750 profile), and they have no driver for the USB
  tablet or the RTL8139: a relative mouse, captured in the window, and the GMAC network.
- **No Ptolemy Tools.** The oldest Tools are built for 10.2: no shared clipboard and no file transfer.

For real use: Tiger or Leopard, which are the best tested, or Mac OS 9.2.2. Jaguar and Panther work, but have not been
tuned in detail either.

## Classic Environment

You can download a Mac OS 9.2.2 System Folder for Mac OS X Tiger from the Internet (for example, the “Classic folder”
archive from Macintosh Repository) and install it:

1. Unpack the archive on your Mac with The Unarchiver or StuffIt Expander. They keep the files’ resource forks, which
   Mac OS 9 needs.
2. In Finder, Control-click the unpacked folder and choose Compress. Finder’s zip keeps the resource forks.
3. In Ptolemy, choose Media › Insert Disk Image… and select the zip. Tiger shows it as a disk with the zip’s name.
4. In Tiger, drag the System Folder from that disk onto Tiger’s disk.
5. Open System Preferences › Classic, select that System Folder and click Start.

Don’t drag Mac OS 9 files onto Ptolemy’s window: that copy loses their resource forks.

## Known limitations

- **AMD GPU requirement.** This build targets Intel Macs with discrete AMD Radeon GPUs supporting Metal
  (`MTLGPUFamilyMac2`). Intel integrated GPUs have not been tested and may lack required Metal capabilities or memory
  headroom.
- **Voodoo 5.** Glide and RAVE are complete enough for supported games; 3dfx's OpenGL in a window is foggy, as on the
  real card. SLI is modelled, but no game we tried turns it on. With the Radeon 9000 and the Voodoo 5 together in
  Mac OS 9, icons can move to the Voodoo's second "monitor", where the pointer may not work properly. For full
  stability use one card or the other. Also, two paths can freeze Mac OS 9: Glide drawing with a 24-bit W buffer
  in 32-bit colour, and 3dfx's OpenGL drawing with two textures at once. Reading back what the Voodoo has drawn can
  return the previous picture.
- **RAVE on the Radeon 9000 in Mac OS 9.** ATI's RAVE draws no fog, and textures in windowed RAVE contexts come out
  black; full-screen RAVE textures are correct.
- **Quake 3 in Mac OS 9.** Quake 3 Arena can quit with "an error of type 3" when its video mode changes in the game,
  with either recommended install CD and with or without the Voodoo 5. Quit and restart Quake 3 after changing the
  mode. Quake 3 for Mac OS X runs well (tested in Jaguar).
- **Graphics.** Every case of the OpenGL comparison test matches Apple's software renderer, but some details are
  approximate: edge flags in wireframe mode (every edge is drawn), the R300's 3- and 6-sample FSAA modes (drawn with
  4 samples) and its exact sample positions. See [docs/graphics.md](docs/graphics.md) and [docs/x86_64.md](docs/x86_64.md).
- **Video memory.** Tiger gets 128 MB of video memory by default: with 256 MB a freshly installed Tiger can stop at
  startup with a kernel panic. Tiger and Leopard can choose 128 or 256 MB in a machine's Settings (Video Memory);
  Leopard has 256 by default.
- **Mac OS 9 disk size.** A Mac OS 9 machine's disk is at most 128 GB. Its disk driver comes from your install CD,
  and these drivers are not known to address more (28-bit ATA); Mac OS 9.2.2 also cannot start up from a volume
  larger than about 190 GB. Mac OS X machines go up to 2047 GB.
- **Sleep.** Mac OS X cannot sleep in Ptolemy: Tiger stops, Leopard hangs; Mac OS 9 has no Energy Saver. In Tiger, set
  Energy Saver to never put the computer to sleep; in Leopard, Ptolemy Tools keep the system from sleeping on its own.
- **Classic.** Classic (Mac OS 9 inside Tiger) needs a Mac OS 9.2.2 System Folder that you bring into Tiger yourself,
  in a disk image or a StuffIt archive (files dropped one by one lose their resource forks); Ptolemy does not include
  one. The first start takes about two minutes. Glide does not run in Classic. Mac OS 9 itself runs as its own machine.
- **Jaguar and Panther** work, with Ptolemy Tools, the keyboard, the tablet and the network, but are not tuned in detail
  as Tiger and Leopard are.
- **Machines on an external disk.** Keep that disk connected while its machines run. Duplicate and disk resizing
  copy the whole disk on Mac OS Extended volumes (on APFS they are instant).
- **NVRAM.** Mac OS X's NVRAM is emulated as the Core99 flash it expects. The first start of a machine made with an
  earlier beta converts its NVRAM file once and keeps the original next to it as `nvram.bin.legacy`. Ptolemy chooses
  the startup disk itself, so Startup Disk has no effect.
- **Files.** Files dropped onto the window arrive without resource forks, type and creator. One file can be up to 4 GB.
- **Dual G4.** Leopard only (Tiger wakes every processor 100 times a second, which costs a second processor its idle
  time). Threads that hand one lock back and forth are slower than on one processor, and software that shares memory
  without PowerPC barriers can misbehave.
- **Video.** Ptolemy Video decodes H.264 for QuickTime; other codecs run on the emulated G4 as before.
- **Mouse in games.** When a game switches the display mode, Ptolemy captures the mouse: Ctrl+Option or Cmd+Tab
  releases it, a click captures it again. A captured mouse can feel fast; lower the game's own mouse sensitivity.
- **Not available:** two CPUs in Tiger, a G5, CD audio, game controllers, sound input, incoming network connections.

## Building

On an Intel (`x86_64`) Mac with Xcode command line tools and Python 3:

```sh
MTL_DEBUG_LAYER=1 sh build.sh --test                             # build engine (build/ptolemy-engine) and run tests
PT_PRODUCT_ENGINE=build/ptolemy-engine sh tools/build-product.sh --test  # build & self-test Ptolemy.app (x86_64-only)
```

See [docs/x86_64.md](docs/x86_64.md) and [docs/building.md](docs/building.md) for details on building the engine, ROM,
Ptolemy Tools, and `Ptolemy.app`.

## Documentation

- [docs/x86_64.md](docs/x86_64.md): Intel `x86_64` VT-x/JIT backend and discrete AMD Metal port notes
- [docs/architecture.md](docs/architecture.md): how the pieces fit together
- [docs/building.md](docs/building.md): building the engine, the ROM, Ptolemy Tools and Ptolemy.app
- [docs/metal.md](docs/metal.md): how Ptolemy uses Metal
- [docs/graphics.md](docs/graphics.md): what the Radeon and Voodoo models cover and what they do not cover yet
- [epicycle/README.md](epicycle/README.md): the CPU engine and its tests

## License

GPL-2.0-or-later. See [LICENSE](LICENSE). Mac OS X, Metal, Halo, Doom 3 and the other names above are trademarks of
their owners; Ptolemy is not affiliated with Apple or with any of them.
