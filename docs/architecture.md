# Architecture

Ptolemy is two programs.

- **Ptolemy.app** (`product/`, Swift) is the launcher. It recognises an install disc, prepares a machine's disk,
  installs Ptolemy Tools, keeps the machines' settings and starts the engine.
- **`ptolemy-engine`** (C, Objective-C, Metal) is the machine. One engine process runs one machine; it opens its own
  window and has its own item in the Dock, "Ptolemy Engine".

The app hands the engine everything as command-line arguments and environment variables (`arguments` and `environment`
in `product/InstallCore.swift`), so the engine can also be run by hand ([building.md](building.md)).

```mermaid
flowchart LR
  subgraph Guest["Mac OS 9 or Mac OS X (PowerPC, unmodified)"]
    K["kernel, drivers, apps"]
    T["Ptolemy Tools"]
  end
  K -- "PowerPC code" --> E["Epicycle<br>(JIT to ARM64, in a Hypervisor.framework vCPU)"]
  E -- "device accesses" --> D["device models<br>(board, disk, USB, network, sound)"]
  E -- "registers, command rings" --> G["Optics (Radeons)<br>VSA-100 (Voodoo 5)"]
  G -- "draws" --> M["Metal"]
  M --> W["the engine's window"]
  T -- "private calls" --> H["host services<br>(clipboard, files, video, web)"]
```

## The machines

One board model serves every system: a G4 Mac of the UniNorth and KeyLargo generation. What a system sees as its Mac
is set in Open Firmware just before it boots: the PowerBook5,8 (a 2005 15-inch PowerBook G4) for Mac OS X
(`pt_board_boot` in `src/board.c`), and a Power Mac G4 (PowerMac3,1, Sawtooth) for Mac OS 9, whose Mac OS ROM file
does not know the PowerBook5,8 (`os9Compatible` in `product/InstallCore.swift`).

| System | Processors | Graphics card | Network |
|---|---|---|---|
| Mac OS 9.2.2 | G3 750, G4 7400, G4 7455 | Radeon 9000; Voodoo 5 5500 beside it or alone | GMAC |
| Mac OS X 10.0, 10.1 | G4 7400, G3 750 | first Radeon (10.0), Radeon 7500 (10.1) | GMAC |
| Mac OS X 10.2 Jaguar | G3 750, G4 7400, G4 7447A, G4 7455 | Radeon 9000 | GMAC |
| Mac OS X 10.3 Panther | G3 750, G4 7400, G4 7455 | Radeon 9700 | RTL8139 |
| Mac OS X 10.4 Tiger | G3 750, G4 7400, G4 7447A | Radeon 9700 | RTL8139 |
| Mac OS X 10.5 Leopard | G4 7400, G4 7447A, two G4 7447A | Radeon 9700 | RTL8139 |

The lists are `cpuChoices` and `gpuChoices` in `product/InstallCore.swift`: what each system boots to its desktop
on. Settings opened with Option held also offer the Radeon 9000 to Tiger and Panther, for troubleshooting.

| Part | Model | Source |
|---|---|---|
| CPU | Epicycle (below) | `epicycle/` |
| PCI/AGP host | UniNorth: configuration space, BAR assignment, AGP GART | `src/board.c`, `src/firmware.c` |
| MacIO | KeyLargo: OpenPIC, VIA and PMU (power, clock), DBDMA, Screamer sound, I2C | `src/platform.c`, `src/pmu.c`, `src/dma.c`, `src/audio.c`, `src/i2c.c` |
| Wiring | Which interrupt each device raises, its DBDMA channels, when it starts | `src/devices.c` |
| Storage | ATA disk with 48-bit addresses, ATAPI CD/DVD-RW (SCSI/MMC commands), USB mass storage | `src/ata.c`, `src/atapi.c`, `src/scsi.c`, `src/usb_msc.c`, `src/block.c` |
| USB | OHCI: keyboard, absolute tablet, relative mouse (HID); the Mac's camera as a UVC camera | `src/ohci.c`, `src/hid.c`, `src/input.c`, `src/usb_uvc.c`, `src/camera_macos.m` |
| Network | RTL8139 and the GMAC of UniNorth 2; user-mode NAT (no privileges) or vmnet | `src/net_rtl.c`, `src/net_gem.c`, `src/net_user.c`, `src/net_macos.m` |
| NVRAM | Core99 flash, two banks, saved next to the disk | `src/nvram.c` |
| Radeons | Optics: Radeon 9700 (R300), Radeon 9000 (RV250), Radeon 7500 (RV200), the first Radeon (R100) | `src/optics/` |
| Voodoo 5 5500 | Two VSA-100 chips in one slot; 3dfx's own Mac OS 9 drivers drive it | `src/vsa100*.c`, `include/pt_vsa100*.h` |
| Voodoo Graphics | The original SST-1: an engine option (`--voodoo`) for Mac OS 9 that the app does not use | `src/voodoo1.c` |

A machine without a system (File › New Machine Without a System…) gets the same board with a blank disk. Like a Mac,
it starts from its CD or disk, and without a system shows a folder with a question mark over Open Firmware's prompt.

Disks are sparse bundles, so a copy is an APFS clone that costs almost no space. `--overlay` keeps the guest's
writes in memory instead (tests). CD and DVD images are inserted from the window's Media menu.

## Threads

The engine is a handful of threads with clear owners:

- **The main thread** runs AppKit: the window, its menus and the presentation of frames with Metal.
- **The machine thread** (`machine_thread` in `src/stand_window_macos.m`) runs the CPU. Device models run on it, when
  the CPU touches them. A Dual G4 adds a second CPU thread; the two share one engine lock (`epicycle/smp.h`), so the
  translator and the device models are only ever used by one thread at a time.
- **The ticker** wakes a CPU for its next timer deadline.
- **The command processor** of the Radeon model (`cp_main` in `src/optics/frontend.c`) runs the driver's command ring
  beside the CPU.
- **Workers** do the slow I/O: disk (`src/block.c`), NVRAM (`src/nvram.c`), user-mode network (`src/net_user.c`) and
  the development bridge (`src/agent.c`). Sound plays from a lock-free FIFO in Core Audio's callback (`src/audio.c`).

## Epicycle: the CPU

Epicycle translates PowerPC code to ARM64 one block at a time and runs it inside a Hypervisor.framework vCPU. The
Mac's MMU does the PowerPC's address translation through page tables that mirror the system's (BATs, segment
registers, the hashed page table), so a guest load or store is an ARM64 load or store and a byte swap. Translated
code checks its assumptions and leaves for the interpreter for rare instructions and corner cases. Floating point
follows PowerPC rounding and FPSCR rules; AltiVec runs on NEON. Device accesses leave the vCPU as stage-2 faults or
hypercalls and are handled on the host. A machine's CPU Speed setting paces the processor to a real G3 or G4 clock
without slowing its clocks (`include/cpu_pace.h`). [`epicycle/README.md`](../epicycle/README.md) has the details.

## Graphics

**Optics** (`src/optics/`) models ATI's Radeons at the level of their registers and command rings, so ATI's own
drivers run unchanged. The Radeon 9700 (R300) is the reference path: each 3D draw is decoded into one description
(`draw.c`) that the Metal executor draws. The Radeon 9000 (R200) has no programmable shaders; its fixed-function
transform, lighting and texture stages are translated into an R300 register image (`r200.c`), and the same decoder,
executor and shaders take it from there. The first Radeon and the Radeon 7500 (R100) are rewritten as the R200's
register file (`r100.c`). [metal.md](metal.md) describes the Metal side; [graphics.md](graphics.md) lists what is
covered.

The **Voodoo 5** model (`src/vsa100*.c`) takes 3dfx's command FIFO, 2D engine and triangle setup as the card does.
Triangles are drawn in batches by a Metal shader compiled from the same C as the CPU's reference path
(`include/pt_vsa100_pipe.h`).

## Firmware and boot

The ROM is Ptolemy's fork of OpenBIOS ([firmware/README.md](../firmware/README.md)). The engine describes the board
through a configuration port and sets the Open Firmware `boot-command`, which names the machine and boots the
system's loader: BootX for Mac OS X, the Mac OS ROM file for Mac OS 9.

Ptolemy's display driver, an NDRV built from `guest/ndrv/display.c`, is placed in the boot display's node: one build
for Mac OS X and one for Mac OS 9 (`src/display_ndrv.inc`, `src/display_ndrv_classic.inc`). It gives display modes up
to the window's size at 8, 16 and 32 bits, a colour table, a 64 × 64 hardware cursor and gamma, and talks to the
engine by hypercall.

## Inside the systems: Ptolemy Tools

Ptolemy Tools (`guest/`) talk to the engine through a private instruction (`PTA_INSN` in `include/pt_agent.h`); the
engine checks every guest buffer page by page before it reads or answers (`src/agent_guest.c`).

- **Ptolemy Agent** (`guest/agent/`), in the menu bar of Mac OS X 10.2 to 10.5: clipboard, files both ways, orderly
  restart and shut down, and in Leopard a guard against sleep.
- **Ptolemy Video** (`guest/video/`), a QuickTime codec that hands H.264 to the Mac's decoder (`src/video_macos.c`).
- **The DrawSprocket shim** (`guest/dsp/`), which lets full-screen games of the Mac OS 9 era show their windows.
- **Ptolemy Tools Classic** (`guest/tools-classic/`), an extension for Mac OS 9: clipboard, files and shut down.

Ptolemy.app installs them with each machine and updates them when a newer Ptolemy starts the machine. A new Mac OS 9
also gets ATI's drivers for the Radeon 9000 and, with the card, 3dfx's for the Voodoo 5 ([THIRD-PARTY.md](../THIRD-PARTY.md)).
The app and the engine's menus speak seven languages (`product/Resources/*.lproj`). Tests drive
the systems through the same channel: `tools/agentctl.py` talks to the engine's development bridge (`src/agent.c`),
which runs commands in Mac OS X once its user allows it in the agent's menu.

## The Mac's side

- **The window** (`src/stand_window_macos.m`, `src/guest_window_macos.m`, `src/input_macos.m`) shows the guest's
  frames through a `CAMetalLayer` when something changed. One fragment shader draws the hardware cursor, applies the
  gamma ramp and scales the picture; MetalFX enlarges it when it is shown larger than it is. The mouse is an absolute
  tablet unless a game captures it.
- **Sound**: the Screamer's output goes to Core Audio (`src/audio.c`, `src/audio_macos.c`).
- **Network**: user-mode NAT by default, with no privileges (`src/net_user.c`); vmnet on request
  (`--network-shared`).
- **The web gateway** (`src/web.c`, `src/web_macos.m`) answers the guest's plain-HTTP connections: the Mac fetches the
  page over HTTPS and rewrites it for old browsers. **Antikythera** (`src/antikythera_macos.m`, `src/antikythera/`)
  goes further: the Mac's WebKit lays the page out, and the old browser gets it back as HTML 4 and CSS 2.
- **Files** from the guest are written only when complete, with a matching SHA-256 and under a name no other file has
  (`src/export.c`).
