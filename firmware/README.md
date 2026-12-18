# Firmware

`openbios/` is Ptolemy's fork of [OpenBIOS](https://github.com/openbios/openbios), the free implementation of
IEEE 1275 Open Firmware, licensed GPL-2.0. The fork starts from upstream commit
`e5ac46dd24e6216c36aa80462af25457e7029440` (29 June 2026). Ptolemy is not affiliated with the OpenBIOS project.

## Changes from upstream

| File | Change |
|---|---|
| `Makefile.target`, `config/scripts/ptolemy-build-date.py` | The banner's build date comes from `SOURCE_DATE_EPOCH`, so builds are reproducible |
| `arch/ppc/qemu/init.c` | The board signature `PTOL`; a 1.25 GiB PCI memory window (the Radeon's 256 MiB VRAM BAR fits); the 7447A's L2 cache node; `altivec` and `data-streams` on the G4 cpu node, as Apple's firmware has them (Classic compares them with Gestalt) |
| `arch/ppc/qemu/init.c` | A second G4's cpu node (`reg` 1, `state` `stopped`) when the board reports two CPUs (`FW_CFG_NB_CPUS`); with one, the tree is as before |
| `drivers/macio.c` | The Screamer sound node Tiger's audio driver expects |
| `drivers/pmu.c` | The VIA handshake is left as Apple's firmware leaves it before the OS starts |
| `drivers/pci.c` | The RTL8139 Ethernet node is marked `built-in`, as Apple's firmware marks on-board Ethernet: Mac OS X makes it the primary interface, which Time Machine needs |
| `drivers/ide.c`, `drivers/ide.h`, `config/examples/ppc_config.xml` | Disks past 28-bit addresses (more than 137 GB): `CONFIG_IDE_LBA48` is on, the size comes from IDENTIFY DEVICE words 100–103, a 48-bit read is written to the drive once, as its tasklet (upstream wrote the task file a second time after it), and the `keylargo-ata` node has the `lba-48` property, without which Mac OS X's driver for it stays with 28 bits |
| `drivers/pci.c`, `drivers/pci_database.c` | The Radeon 9700 (`1002:4e44`, `ATY,R300`) gets the boot display FCode below |
| `drivers/ptolemy-radeon.fs`, `drivers/build.xml`, `arch/ppc/build.xml`, `arch/ppc/ppc.fs` | Boot display FCode for the Radeon model: a linear 32-bit framebuffer set up by the host, and the ATI identity properties Tiger's Radeon driver reads |
| `forth/admin/banner.fs` | The banner names the fork |
| `arch/ppc/qemu/init.c`, `forth/system/ciface.fs` | The start-up log names the fork, PtolemyBIOS (attribution kept); the client interface's `milliseconds` is defined once (the C one in `methods.c`), so the start no longer prints "milliseconds isn't unique" |
| `arch/ppc/qemu/init.c`, `arch/ppc/qemu/ofmem.c`, `drivers/macio.c`, `drivers/pci.c`, `libopenbios/bindings.c` | An experimental PowerPC 970MP/U3 board description for future G5 work; unused by Ptolemy 1.0, which runs G3/G4 Macs only |
| `arch/ppc/qemu/init.c` | Beta 6: the G4 7455's cpu node with its 256 KiB L2 (as in the Power Mac G4 Mirrored Drive Doors); the UniNorth node ahead of the PCI bridge, as on Apple's G4s; `/memory` with each module's SPD bytes (`slot-names`, `dimm-info`), read through UniNorth's I2C cell (`drivers/ptolemy-spd.h`) |
| `drivers/pmu.c`, `drivers/pmu.h` | Beta 6: Apple Open Firmware's clock words (`get-rtc`, `get-time`, `set-time`, `mac-secs->ansi`, `ansi->mac-secs`) |
| `drivers/pci.c`, `drivers/pci_database.c` | Beta 6: the Radeon 9000 Pro (`1002:4966`), the Radeon 7500 (`1002:5157`) and the first Radeon (`1002:5144`) get the boot display FCode, with the NDRV memory properties Mac OS X 10.0 and 10.1 read; beside a Voodoo 5 the Radeon stays the boot display; the built-in Ethernet's alias, which Apple Hardware Test looks for; UniNorth 2's GMAC (`106b:0032`) |
| `drivers/ptolemy-radeon.fs` | Beta 6: the screen starts 32 KiB into video memory (Jaguar's driver takes an offset of 0 for its own buffer); `set-colors` turns it to 8-bit indexed pixels for Apple's diagnostics, which draw a byte per pixel |
| `drivers/ptolemy-vsa100.fs`, `drivers/ptolemy-vsa100.h` | Beta 6: the Voodoo 5's node, with the room and address entries 3dfx's Mac FCode and NDRV expect |
| `drivers/usbhid.c`, `drivers/usbohci.c`, `drivers/ptolemy-pointer.h` | Beta 6: the machine's absolute pointer as Open Firmware's mouse (`get-event`) |
| `drivers/macio.c` | Beta 6: the sound properties Mac OS 9's sound drivers read |
| `drivers/ide.c` | Beta 6: adjacent short reads from a read-only ATA medium are buffered |
| `forth/admin/devices.fs`, `forth/admin/iocontrol.fs`, `arch/ppc/qemu/qemu.fs` | Beta 6: words and aliases of Apple's Open Firmware that Apple Hardware Test and Apple Service Diagnostic interpret; the `screen` alias beside a Voodoo 5 |
| `fs/hfs/hfs_fs.c`, `fs/hfsplus/hfsp_fs.c` | Beta 6: a failed open releases its volume and descriptor |
| `libopenbios/ofmem_common.c`, `arch/ppc/qemu/ofmem.c` | Beta 6: allocator fixes (an inverted free-list test, a wrap past the top); the exception vectors stay reserved, as Apple's diagnostics expect |
| `arch/ppc/qemu/context.c`, `libopenbios/xcoff_load.c` | Beta 6: r2 (the TOC) for XCOFF client programs |
| `arch/build.xml`; 389 files removed | Reduced to what the PowerPC build reads: the other architectures (`arch/` and `include/arch/`), the other PowerPC boards, documentation, utilities and the drivers, file systems and Forth sources no PowerPC configuration builds. `arch/build.xml` includes `ppc` only. The ROM is byte for byte the same as before (every object of the build is) |

## Building the ROM

On Linux (tested on Ubuntu 24.04 with `powerpc-linux-gnu-gcc` 13.3.0, `toke` 1.0.2 from fcode-utils and `xsltproc`
with libxml 2.9.14):

```sh
sudo apt install gcc-powerpc-linux-gnu fcode-utils xsltproc make python3
cd firmware/openbios
config/scripts/switch-arch ppc
SOURCE_DATE_EPOCH=1792972800 make
```

The ROM is `obj-ppc/openbios-qemu.elf`. With that epoch and toolchain its SHA-256 is
`31e616d290e636209276e5d73e6d3af673f68d65d5c4f1050dbb1d1ad4195921`, the ROM of Ptolemy 1.0 and of beta 6. Earlier betas
carried `6fd4f3bf753324de355a465c87a9435548585be373b0d6f10d475d79cccaea91` (beta 3),
`288c1874bc849d5cad6c19ccc7ef4671582a79a1c26e445a44cecccd4f1c95a8` (beta 2) and
`cf9e57a70b6c9df10a4019d5d5df64e537fa157fa88bd26fb041b6db73229bda` (beta 1, before the cpu node's AltiVec properties).
The engine loads it with `--rom`; Ptolemy.app carries it as `openbios-ppc` and, for Mac OS 9 machines, as
`openbios-ppc-v5`.
