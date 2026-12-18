# Third-party components

Ptolemy's own code is licensed GPL-2.0-or-later (SPDX headers; the GPLv2 text is in `LICENSE`).

## Included

| Component | Where | Use | License |
|---|---|---|---|
| [OpenBIOS](https://github.com/openbios/openbios) | `firmware/openbios/` | The machine's Open Firmware, as Ptolemy's fork, reduced to what the PowerPC build uses (see `firmware/README.md`) | GPL-2.0 |
| [CoreMark](https://github.com/eembc/coremark) | `tests/epicycle/coremark/` | A CPU benchmark for the engine's tests; not part of the engine | EEMBC CoreMark license, `tests/epicycle/coremark/LICENSE.md` |

The notices are in `THIRD-PARTY-NOTICES.txt`.

## Used by tests only, not included

- [Unicorn](https://www.unicorn-engine.org/) and [Capstone](https://www.capstone-engine.org/) (Python packages):
  the instruction tests `tests/epicycle/lab.py` and `tests/altivec-compare.py` compare the engine with Unicorn.
- [Zig](https://ziglang.org/): assembles the bare-metal PowerPC tests.

## Written from specifications

All device models are Ptolemy's own, written from hardware and protocol documentation and from Tiger's observed
behaviour; no code from other emulators is included. Sources consulted include the OpenPIC Register Interface
Specification 1.2 (AMD 19725), the USB HID Usage Tables 1.12, AMD's R3xx/R5xx documentation and the register
definitions of the Linux and Mesa Radeon drivers (`radeon_reg.h`, `r300_reg.h`), Apple's IOGraphics and
Designing PCI Cards and Drivers, Motorola/Freescale's MPC7450 and AltiVec manuals, and the battery reply format
in Linux `drivers/macintosh/via-pmu.c`. No source code was copied from them.

## In the application, not in the repository

The Voodoo 5's Mac OS 9 drivers are 3dfx Interactive's: 3Dfx Rave, the Glide 2.x and 3.x libraries, the 3dfx
Graphics Accelerator extension, 3dfx MacTools, the OpenGL renderer, and the board's ROM image with its display driver.
The application build takes them from the Macintosh Voodoo 5 CD (`tools/pack-3dfx-classic.py`, verified by SHA-256).
They are proprietary 3dfx software, included by the maintainer's decision: no other driver runs the card. Five
instructions of the OpenGL renderer are changed so that it works with the OpenGL of Mac OS 9.2.2
(`tools/extract-3dfx-driver.py`).

3dfx's license on the CD lets you install this software on one computer for personal use with 3dfx products. It does
not allow passing copies on or changing them, so shipping them here goes beyond that license. 3dfx Interactive no
longer exists; if whoever now holds the rights asks us to, we will take the files out of the application. Rest in
peace, 3dfx: you are in our hearts.

The Radeon 9000's Mac OS 9 drivers are ATI Technologies': ATI Graphics Accelerator 5.6.5, ATI Driver Update 2.4.4,
ATI Radeon 3D Accelerator 6.4.7, ATI 8500 3D Accelerator 7.0.7, ATI Resource Manager 3.1.6, ATI 3D Accelerator,
ATI Rage 128 3D Accelerator, ATI MPP Manager and ATI Video Accelerator: the set the eMac (ATI) shipped with. The
application build takes them from that driver image (`tools/pack-ati-classic.py`, verified by SHA-256), and Ptolemy
puts them into a new Mac OS 9 in place of the older set its CD installs; a set as new or newer is left alone. They are
proprietary ATI software, included by the maintainer's decision: with the sets on Mac OS 9.2.2's CDs the Radeon 9000
has no hardware OpenGL or RAVE. If AMD, which now holds ATI's rights, asks us to, we will take them out of the
application.

## Not included

Ptolemy contains no Apple software: no Mac OS, ROMs, kernel extensions, drivers, OpenGL or SDKs. Mac OS X and
Mac OS 9, their updates and Xcode come from the user; for Mac OS 9 Ptolemy also takes Apple's ATA driver from the
user's CD. The `tests/epicycle/ref/sys*.bin` files are outputs of Ptolemy's own CPU tests.
