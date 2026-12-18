# Bringing up old Mac systems: notes

Every system in Ptolemy runs its own kernel and its own drivers, unmodified. That is the point of the project, and it is
also where the work went. Each Mac OS expects a particular Mac. Each one found some place where my emulated Mac
behaved differently from a real one. These are my notes on what each system needed and what we ran into on the way.
Most causes were found by disassembling the systems' own drivers and kernels, not by guessing.

## The two Macs

Mac OS X runs on a model of the PowerBook5,8, the 2005 15-inch PowerBook G4: a G4 7447A at 1.67 GHz on a 167 MHz bus.
Mac OS 9 cannot use that machine: it starts from Apple's "Mac OS ROM" file, which knows only the Macs of its day. For
Mac OS 9 the emulated Mac is a Power Mac G4 (Sawtooth) with a G4 7455 and a Radeon 9000, the kind of Mac and card people
actually ran it on. Both Macs start from the same firmware, a fork of OpenBIOS.

## Mac OS 9.2.2

- **The disk needs a driver.** Mac OS 9 reads its startup disk through Apple's ATA driver, and that driver lives on the
  disk itself, in the partition map. Without it the disk is simply not there. Ptolemy takes the driver from Drive
  Setup on your own install CD and writes the partition map with it. It also puts the HFS+ volume inside an HFS
  wrapper with a small System file: without that wrapper the machine showed the blinking question mark.
- **The installer was too fast for itself.** Mac OS Install could stop for good with "About 4 minutes" left. It starts
  helper programs from the CD one after another and waits for each one's first message. A disc image that answers far
  faster than a real drive sometimes lost that race. Ptolemy now reads the installer's CD at the pace of a 52× drive,
  seeks included. Every test install since then finished, in about six and a half minutes.
- **Localized CDs.** Chinese and Japanese CDs name the System Folder and its folders in their own language. Ptolemy
  finds them by the System file's type and its folder resources, not by English names.
- **Idle and sleep.** The nanokernel idles in a branch to itself when it does not nap. Ptolemy waits for an interrupt
  there instead of spinning the Mac's CPU. Energy Saver is turned off after the install: a Mac that runs in a window
  has nothing to sleep for.
- **256 colours.** ATI's 2D engine at 8 bits a pixel (solid fills, host data and transparent blits) had to be modelled
  exactly. Before that, windows in 256 colours came out as a checkerboard.
- **The pointer.** The classic Mac pointer comes from the mouse driver, not from a tablet. Ptolemy Tools Classic places
  the cursor itself, once a frame.
- **Not every image.** Only one image we tried, an English 9.2.2 Universal edition of 2002 (macos-922-uni.zip),
  stopped in its installer in five tries of eight ("Problems were encountered reading the source file Big System
  Morsels"). The cause is not found yet.

## Mac OS X 10.0 Cheetah and 10.1 Puma

- **A clock 10% slow.** These kernels compute the timer frequency as bus ÷ int(bus ÷ timebase). With a 166.67 MHz bus
  and a 25 MHz timebase the division gives 6, so the kernel took 27.78 MHz for 25. Guest time ran 10% slow, and sound
  played with gaps that grew within each turn of the audio ring. Ptolemy tells these two systems the bus runs at
  100 MHz: 100 ÷ 4 is exact. Jaguar computes the same way, but measures its timebase itself: 601 seconds on the Mac
  were 601 seconds in Jaguar.
- **Video memory at address 0.** Cheetah's ATI driver takes the physical address of the video memory from the card's
  CONFIG_APER_0_BASE register. My model read 0 there. The driver mapped its "video memory" at the start of the guest's
  RAM, and the first frame of the Setup Assistant's welcome movie went over the kernel. The kernel panicked a minute
  later in vm_page_lookup. On a real Mac, aperture 0 is linear and the frame buffer sits in aperture 1. Ptolemy now
  reports the apertures that way, and the movie plays in its colours.
- **An odd-width movie.** Puma's welcome movie is a YUV texture of odd width. The model refused every frame (a blank
  window) until it learned to drop the half chroma pair at the edge.
- **2001 hardware.** Their ATI drivers know only the first Radeon (10.0) and the Radeon 7500 (10.1). They have no
  Quartz Extreme, so the emulated G4 composites every window. They have no driver for the USB tablet, so the mouse is
  relative and captured in the window.
- **No Ptolemy Tools yet.** The Tools agent is built for 10.2. On 10.1 it misses three symbols (`pread`, `pwrite` and
  CoreFoundation's constant strings).

## Jaguar 10.2

- **Power manager commands.** Jaguar's PMU driver has its own table of command lengths. One command the model gave an
  argument it does not have, and it ate the command after it: the clock read 1969, and Restart never arrived.
- **Lost clicks.** Jaguar's HID layer treats an absolute pointer as out of range unless the digitizer says In Range.
  The pointer moved, but every click was dropped until the tablet reported the bit.
- **The journal's byte order.** Today's macOS writes an HFS+ journal header little-endian when it attaches a stopped
  machine's disk, for instance to copy Ptolemy Tools onto it. Jaguar's kernel accepts only big-endian ("journal magic is
  bad"), refuses the root volume and panics. Ptolemy rewrites an empty journal header big-endian before Jaguar starts.
- **The screen at 0x8000.** Jaguar's ATI driver takes a CRTC offset of 0 for its own buffer and keeps a screen of
  0 bytes. The firmware puts the frame buffer at 0x8000 in video memory, and the boot screens, the installers and the
  drivers all agree on that address.
- **The network after 5 seconds.** Jaguar's GMAC watchdog resets an idle receiver. The model's reset cleared the
  descriptor ring base, and packets went to page 0. A real GMAC keeps it.
- **Python 2.2.** The Tools installer runs on Jaguar's own Python, so it stays within Python 2.2.

## Panther 10.3

Panther gave the most purely graphical trouble:

- Windows were assembled from garbage until the vertex program data port was modelled.
- Shader register bits the driver sets had to be accepted, not refused.
- BootX and the kernel console drew at a different place in video memory than the driver scanned out.
- On the Radeon 9000 it stopped using the card after about ten seconds.

So Panther runs on the Radeon 9700. Software Update no longer works in Panther: Apple's servers are gone.

## Tiger 10.4

- **Video memory.** With 256 MB of video memory a freshly installed Tiger could panic at startup. Tiger gets 128 MB by
  default.
- **One processor.** Tiger's kernel wakes every processor 100 times a second, idle or not, so a second processor only
  costs. Tiger keeps one.
- **Classic** needs a Mac OS 9 System Folder with its resource forks. Files dropped one by one lose them, so it has to
  come in a disk image or an archive.

## Leopard 10.5

- **Time Machine** said it could not find the built-in network interface. The firmware now marks the emulated
  Ethernet as built-in, as a real Mac's firmware marks its own.
- **Sleep** hangs. Ptolemy Tools keep Leopard from sleeping on its own.
- **Two processors.** Leopard starts the second G4 itself, through KeyLargo, as on a real dual Mac. Apple silicon
  reorders memory more freely than a G4, so while two processors run, the PowerPC's barriers become ARM barriers.

## Not running

- **Mac OS 8.x.** Its Mac OS ROM file asks Open Firmware for RTAS, a firmware service Ptolemy's firmware does not
  provide, and stops with "/rtas not found".
- **The G5.** The multiprocessor Power Mac G5 is planned for 1.1.

## What I took from it

- **Read the code first.** Almost every cause above was found by disassembling the systems' own drivers and kernels.
  Guesses cost more runs than disassembly does.
- **Say what a real Mac says.** Old drivers take register values and firmware properties literally, even the ones
  that look like they cannot matter. The aperture address and the bus frequency are two examples.
- **Too fast is a bug too.** A CD that answers instantly broke Mac OS 9's installer.
