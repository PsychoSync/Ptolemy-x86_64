# Building

Ptolemy is built in parts: the engine, the firmware ROM, the display drivers, Ptolemy Tools for Mac OS X, Ptolemy
Tools Classic for Mac OS 9, and the app that carries them all. The engine and the app are built on the Mac; the ROM
and the guest pieces need a PowerPC compiler, so they are built elsewhere and the app takes them as inputs.

| Part | Built with | Where | Result |
|---|---|---|---|
| Engine | Xcode command line tools | Mac with Apple silicon | `build/ptolemy-engine` |
| ROM | `powerpc-linux-gnu-gcc`, `toke` | Linux | `openbios-qemu.elf` |
| Display drivers (NDRV) | clang and ld.lld with the PowerPC target | Linux | `src/display_ndrv*.inc`, in the repository |
| Ptolemy Tools | GCC 4.0 from your own Xcode for Tiger | inside Tiger | `PtolemyTools.dmg`, `PtolemyTools-legacy.dmg` |
| Ptolemy Tools Classic | zig, or clang and ld.lld with the PowerPC target | anywhere | `PtolemyToolsClassic.rsrc` |
| Ptolemy.app | Xcode command line tools | Mac with Apple silicon | `build/Ptolemy.app` |

## The engine

On a Mac with Apple silicon, the Xcode command line tools and Python 3:

```sh
sh build.sh            # build/ptolemy-engine and the unit tests
sh build.sh --test     # the same, then runs the tests
```

`build.sh` builds the CPU, device and Voodoo unit tests, then `tools/build-optics.sh`, which builds the engine
itself (Epicycle, Optics, the Voodoo 5, the devices and the window), signs it with the hypervisor entitlement
(`epicycle/hv.entitlements`), runs the device and graphics tests (`OPTICS_NO_TESTS=1` skips them) and checks that the
engine links Apple's frameworks only. The deployment target is macOS 15.

## Running a machine from the command line

```sh
build/ptolemy-engine --rom openbios-ppc --disk Tiger.sparsebundle --nvram nvram.bin --cpu 7447a --ram-mb 2048 \
    --radeon-fast --audio --network-user --of 'auto-boot?=true' --window --seconds 0
```

`--seconds 0` runs until the system shuts down. The engine prints its options when given one it does not know.
What the app passes for each system is `arguments` in `product/InstallCore.swift`. The main options:

| Option | What it does |
|---|---|
| `--cpu 750\|7400\|7447a\|7455` | The processor; `PT_CPUS=2` with `7447a` makes a Dual G4 (Leopard) |
| `--ram-mb N` | Memory, 512 to 2048 MB |
| `--radeon-fast`, `--vram-mb 64\|128\|256` | The Radeon model and its memory |
| `--radeon-id 4966\|5157\|5144` | Radeon 9000, Radeon 7500 or the first Radeon instead of the Radeon 9700 |
| `--voodoo5 Voodoo5.ndrv`, `--voodoo5-second` | Mac OS 9: the Voodoo 5 5500, alone or beside the Radeon |
| `--network-user`, `--network-shared` | User-mode NAT, or vmnet's shared mode |
| `--network-gmac` | The GMAC instead of the RTL8139 (Mac OS 9, 10.0 to 10.2) |
| `--pointer-as-mouse` | The tablet reports as a mouse (Mac OS X 10.0 to 10.2) |
| `--cd IMAGE`, `--boot-cd` | Insert a CD or DVD image; start from it |
| `--overlay` | Keep the disk's writes in memory (tests) |
| `--shots DIR SECONDS`, `--input-script FILE` | A screenshot every SECONDS; scripted input (tests) |

Environment variables named `PT_*` (the engine and Epicycle) and `OPTICS_*` (graphics) are diagnostic switches and
A/B controls; the code describes each where it reads it.

## The firmware ROM

On Linux, from `firmware/openbios` (tested on Ubuntu 24.04 with `powerpc-linux-gnu-gcc` 13.3.0, `toke` 1.0.2 and
`xsltproc`):

```sh
sudo apt install gcc-powerpc-linux-gnu fcode-utils xsltproc make python3
config/scripts/switch-arch ppc
SOURCE_DATE_EPOCH=1792972800 make
```

The ROM is `obj-ppc/openbios-qemu.elf`, built byte for byte the same every time. The ROM of Ptolemy 1.0, the same as
beta 6's, has
SHA-256 `31e616d290e636209276e5d73e6d3af673f68d65d5c4f1050dbb1d1ad4195921`; the app carries it as `openbios-ppc` and,
for Mac OS 9 machines, as `openbios-ppc-v5`. [firmware/README.md](../firmware/README.md) lists what the fork changes.

## The display drivers

`python3 guest/ndrv/mkpef.py` builds `guest/ndrv/display.c` twice, for Mac OS X and for Mac OS 9 (`-DCLASSIC`), into PEF
containers and writes them as `src/display_ndrv.inc` and `src/display_ndrv_classic.inc`, which the engine compiles in.
It needs clang, ld.lld and llvm-objcopy with the PowerPC target (Xcode's have none), so the generated files are in the
repository.

## Ptolemy Tools

Ptolemy Agent, Ptolemy Video and the DrawSprocket shim are compiled inside Tiger with the GCC 4.0 and Mac OS X 10.4 SDK
from your own copy of Xcode 2 for Tiger; neither is part of Ptolemy.

1. Extract the compiler on the Mac from the Xcode installer's `Packages` folder:
   `python3 tools/extract-tiger-toolchain.py /Volumes/Xcode\ Tools devkit`
2. Make a local development medium that carries the compiler and Ptolemy's guest sources:
   `python3 tools/build-guest-media.py --devkit devkit --out dev-tools.dmg`
3. Insert it in a running Tiger machine (Media menu) and open its `install.command`. It unpacks the sources and the
   compiler into `~/Library/Application Support/Ptolemy/develop.XXXXXX` (`source` and `devkit`), builds the Tools for
   Tiger and Leopard with `guest/build-tiger.sh` into `source/build/tiger` and installs them.
4. For Jaguar and Panther, run `sh source/guest/build-legacy.sh` in that folder with `PT_TIGER_CC` set to its
   `devkit/bin/ppc-cc`; it builds into `source/build/legacy`.
5. Copy both builds back to the Mac and make the release media, which contain no Apple files:
   `python3 tools/build-guest-media.py --binaries build/tiger --out PtolemyTools.dmg` and
   `python3 tools/build-guest-media.py --binaries build/legacy --legacy --out PtolemyTools-legacy.dmg`.
   `--antiochus`, `--rosettast` and `--antiochus-sums` add the Antiochus test programs, built from `guest/antiochus`.

The development medium contains Apple's compiler: keep it to yourself.

## Ptolemy Tools Classic

```sh
sh guest/tools-classic/build.sh OUT
python3 guest/tools-classic/add-icon.py "OUT/Ptolemy Tools.rsrc" assets/tools-classic-icon.rsrc PtolemyToolsClassic.rsrc
```

`build.sh` compiles the extension for a 32-bit big-endian PowerPC with zig (`pip install ziglang`) or with a clang
and ld.lld that have the PowerPC target, wraps it as PEF (`mkpef.py` checks its own output) and runs the agent's host
test. `add-icon.py` adds the Finder icon.

## Ptolemy.app

```sh
PT_PRODUCT_ENGINE=build/ptolemy-engine PT_PRODUCT_ROM=openbios-ppc \
PT_PRODUCT_TOOLS=PtolemyTools.dmg PT_PRODUCT_TOOLS_LEGACY=PtolemyTools-legacy.dmg \
PT_PRODUCT_TOOLS_CLASSIC=PtolemyToolsClassic.rsrc PT_PRODUCT_V5_OPENBIOS=openbios-ppc \
PT_PRODUCT_V5_CD=3dfx_Voodoo_5_for_Macintosh.toast PT_PRODUCT_ATI_IMAGE=emac-ati-drivers.img \
PT_PRODUCT_DOCK=PtolemyDock.bin PT_PRODUCT_SEED=optics-programs.bin \
    sh tools/build-product.sh --test
```

The app is `build/Ptolemy.app`, signed ad hoc; `--test` runs its self-test (`product/SelfTest.swift`), `--snapshot
DIR` draws the launcher's states into PNG files. Each input is optional, and an app without the engine, ROM and Tools
cannot start a machine.

- `PT_PRODUCT_TOOLS_CLASSIC` brings Mac OS 9 with it, and then two more inputs are needed: the ROM for Mac OS 9
  machines and an image of 3dfx's Voodoo 5 CD for Macintosh. `tools/pack-3dfx-classic.py` checks the CD against
  known hashes and takes 3dfx's drivers, ROM and NDRV from it (`3dfx-drivers.plist`, `Voodoo5.rom`,
  `Voodoo5.ndrv`); they are 3dfx's, so they are not in the repository.
- `PT_PRODUCT_ATI_IMAGE` is the eMac's ATI driver image: `tools/pack-ati-classic.py` checks it by SHA-256 and takes
  ATI's Mac OS 9 drivers for the Radeon 9000 (`ati-drivers.plist`), which a new Mac OS 9 gets in place of the older set
  of its CD. They are ATI's, so they are not in the repository either.
- `PT_PRODUCT_DOCK` is Ptolemy Dock for Mac OS 9 ([its own repository](https://github.com/dadanobel/ptolemy-dock)),
  as MacBinary: a new Mac OS 9 offers it once.
- `PT_PRODUCT_SEED` is a program store the engine writes as it runs
  (`~/Library/Application Support/Ptolemy/optics-programs.bin`): shipped with the app, its shaders are compiled at a
  machine's first start, before the systems ask for them.
- `PT_PRODUCT_LABEL` puts a build label ("rc1") into the launcher's title.

The app needs macOS 15 Sequoia or later.

## Tests

- `sh build.sh` builds and runs the engine's checks in `tools/build-optics.sh`: the export, input, network, web and
  product tests (`tools/check_R1.sh`), the device contracts (`tools/check_S4.py`), the Optics tests (draw decoding,
  fences, the command processor's thread and the CPU's view of video memory, some under ThreadSanitizer), the two-CPU
  lock and the link audit.
- `sh build.sh --test` adds the Optics and Metal contracts (`tools/test-optics-contracts.py`), the NVRAM, Classic and
  Leopard checks, and the unit tests `build.sh` built: devices, block I/O, memory, input, the CPU models (G4 system
  registers, the 7455, the 750 without AltiVec, AltiVec), the PowerPC and 68k disassemblers and the Voodoo models.
  `PT_G5_TESTS=1` also runs the experimental G5 core's checks.
- `sh tools/build-perf.sh --run-unit` runs the JIT fixtures: the real block translator's code for FP, AltiVec,
  branches and the MMU against the interpreter, bit for bit. [epicycle/README.md](../epicycle/README.md) describes
  these and the CPU's other tests.
- Inside the systems: `guest/tests/gl-features.c` compares the Radeon model with Apple's software renderer in Tiger
  ([graphics.md](graphics.md)), and Antiochus (`guest/antiochus`) runs CPU and GPU cases from the Ptolemy Tools menu.

## Code style

C and Objective-C follow `.clang-format` (`clang-format -i FILE`), and the Metal source inside their strings is
written in the same style. The app's Swift follows `.swift-format` (`xcrun swift-format format -i product/*.swift`),
the Python tools follow black as configured in `pyproject.toml`; the Python 2.3 scripts that run inside Tiger
(`guest/tools/`) are formatted by hand. `firmware/openbios/` and `tests/epicycle/coremark/` keep their upstream style.
