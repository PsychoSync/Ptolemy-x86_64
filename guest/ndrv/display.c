/* SPDX-License-Identifier: GPL-2.0-or-later
 * Ptolemy's display driver for Tiger, a PEF "NDRV" that the engine places in the boot display's
 * Open Firmware node ("driver,AAPL,MacOS,PowerPC"; mkpef.py builds the container). It answers like the boot driver
 * Tiger uses without one (one mode with the firmware's geometry) and adds a 64x64 ARGB hardware cursor that it hands
 * to the host by hypercall, so WindowServer no longer draws the pointer into VRAM (each draw read the scanout back).
 * Several modes and depths. Mode 100 is the firmware's geometry; 101-117 are the catalogue below (4:3, 16:10, 16:9 up
 * to UHD and the 21:9 ultrawide: the sizes Mac users' displays have), each offered when it fits inside the firmware's and is not it; each in 8 bits indexed (depth mode 128), 16 bits 1555 (129) and 32 bits (130). A switch and
 * the colour table go to the engine by hypercall (ops 3 and 4), which programs the CRTC, the aperture swap and the DAC; the
 * switch returns the framebuffer's address (8 and 16 bits lie in aperture 1: Tiger's driver swaps aperture 0 for 32 bits).
 * Vertical blanking: at open it creates the VSL 'vbl ' service and installs an interrupt handler on the device's
 * interrupt (driver-ist) that acknowledges CRTC_VBLANK and runs the service - IOFramebuffer's VBL clients (Panther's
 * display fades) wait on it; without the service their registration fails.
 * Kernel code: clang, powerpc SVR4, no globals or literals. r2 (the PEF TOC) is the data section, given to C as d.
 *
 * -DCLASSIC builds the same driver for Mac OS 9 (mkpef.py: src/display_ndrv_classic.inc), whose Device Manager and
 * Display Manager ask more of a display driver than IONDRV does. The set of requests is the one Apple's own Open
 * Firmware frame buffer driver in the Mac OS ROM answers (disassembled), and so are these rules:
 *   - a request that is not immediate ends with IOCommandIsComplete, results are OSErr;
 *   - the driver runs in user state, so the engine takes its hypercalls from a classic Mac OS in that state;
 *   - vertical blanking is a Time Manager task 16626 microseconds apart that runs the VSL 'vbl ' service (which moves
 *     the pointer), not the card's interrupt;
 *   - VSLPrepareCursorForHardwareCursor converts to colour encodings, one per entry of the cursor's colour table
 *     (up to 256; with none, as IOFramebuffer takes it, it refuses every cursor), and returns their colours: the
 *     driver turns them into the ARGB pixels the engine shows;
 *   - one more mode, the Mac's own screen (the engine tells its size), which may be larger than the boot mode; for
 *     Mac OS X the other display profile's mode (a window's for a full screen, a full screen's for a window: GitHub #17);
 *   - the engine keeps 8 and 16 bits in the card's other aperture, so the framebuffer's address depends on the depth,
 *     and the ROM (disassembled) takes it two ways. The startup code sets depth mode 128 and makes cscSetMode's
 *     csBaseAddr the screen's base. QuickDraw's InitGDevice builds the PixMap before it sets a depth: its base is
 *     cscGetCurMode's csBaseAddr at that moment plus cscGetVideoParameters' vpBaseOffset for the depth to come, and
 *     what cscSetMode returns is not read. So every base address reported is the current framebuffer's, and
 *     vpBaseOffset is the way from it to the framebuffer of the depth asked about. */
typedef unsigned int u32;
typedef unsigned char u8;

enum {
#ifdef CLASSIC
    UNSUPPORTED = 1, /* becomes controlErr or statusErr in ndrv_io */
    BAD_ARGUMENT = -50, /* paramErr */
    CONTROL_ERR = -17,
    STATUS_ERR = -18,
#else
    UNSUPPORTED = (int)0xe00002c7,
    BAD_ARGUMENT = (int)0xe00002c2,
#endif
    HOST_MODE = 118, /* the size the engine tells (PT_HOST_SCREEN): the Mac's screen, the other profile's mode */
    LAST_MODE = 118,
    BOOT_MODE = 100,
    DEPTH8 = 128,
    DEPTH32 = 130
};

/* The data section. mkpef.py writes the initialized part (up to entry) and the loader relocations: tv gets the code
 * and data addresses, prepare to instint the imports (in the order of mkpef.py's libraries). The rest is zero filled. */
struct Data {
    u32 tv[2]; /*   0 DoDriverIO TVector (export) */
    u8 desc[128]; /*   8 TheDriverDescription (export) */
    u32 prepare, vnew, vdo; /* 136 imports: VSLPrepareCursorForHardwareCursor, VSLNewInterruptService, VSLDoInterruptService */
    u32 get; /* 148 RegistryPropertyGet */
    u32 getint, instint; /* 152 GetInterruptFunctions, InstallInterruptFunctions */
    char name[5][12]; /* 160 the display node's "address", "linebytes", "width", "height", "depth" */
    u32 hw[25]; /* 220 HardwareCursorDescriptor: 64x64, 32 bits, inverting pixel 0x00ffffff */
#ifdef CLASSIC
    u32 complete, instime, primetime; /* 320 imports: IOCommandIsComplete, InsXTime, PrimeTime */
#endif
    u32 entry[4]; /* 320 RegEntryID of the display node */
    u32 geo[5]; /* 336 the five properties */
    u32 info[11]; /* 356 HardwareCursorInfo */
    u32 image[64 * 64]; /* 400 cursor pixels, filled by IOFramebuffer */
    u32 mode, depth; /* 16784 current mode and depth mode; 0 until the first switch: BOOT_MODE, DEPTH32 */
    u32 pal[256]; /* 16792 colour table, 0x00RRGGBB */
    u32 base; /* 17816 the framebuffer's address from the engine; 0 until the first switch: geo[0] */
    u32 gamma[256]; /* 17820 output per input level, 0x00RRGGBB (all zero until the first cscSetGamma: linear) */
    u8 gtab[12 + 768]; /* 18844 the same as a GammaTbl (3 channels, 256 entries, 8 bits) for cscGetGamma */
    u32 nmap; /* 19624 ranges in map (0 until both properties were read) */
    u32 logical[16]; /* 19628 AAPL,address: where IONDRVSupport mapped each range of the device */
    u32 assigned[80]; /* 19692 assigned-addresses: 5 words per range (phys.hi, .mid, .lo, size.hi, .lo) */
    char prop[20]; /* 20012 a property name, written at run time (no literals) */
    u32 vbl; /* 20032 the VBL service; 0 without one */
    u32 mmio; /* 20036 logical address of the registers (BAR 0x18), 0 until found */
    u32 isr[2]; /* 20040 the interrupt handler's TVector: isr_entry, this data section */
    u32 ist[6]; /* 20048 driver-ist: the interrupt set member records (set, member), the first one is ours */
    u32 host; /* 20072 HOST_MODE's size, width << 16 | height; 0 when the engine does not tell */
#ifdef CLASSIC
    u32 delta; /* the framebuffer of 8 and 16 bits lies this far from the one of 32 bits */
    u32 opened; /* the Time Manager task is installed */
    u32 running; /* open: the task primes itself again */
    u32 int_off, gray, sync, power, clut; /* what cscSetInterrupt, SetGray, SetSync, SetPowerState, SetClutBehavior set */
    u32 pref_mode, pref_depth; /* cscSavePreferredConfiguration; 0: the boot mode, 32 bits */
    u32 cursor_set, cx, cy, cvisible; /* for cscGetHardwareCursorDrawState */
    u32 tick[2]; /* the task's TVector: tick_entry, this data section */
    u8 rd[32]; /* its routine descriptor (what tmAddr points to) */
    u8 task[24]; /* TMTask */
    u32 enc[256]; /* colour encodings for VSLPrepareCursorForHardwareCursor: 0x80000000 | entry */
    u8 cmap[8 + 256 * 8]; /* the ColorTable it fills: the colour of each encoding */
    u32 rm[4]; /* ATI's Resource Manager: Control 80h's routine and refcon, Control 84h's routine and index */
#endif
};
#ifdef CLASSIC
_Static_assert(__builtin_offsetof(struct Data, complete) == 320 && __builtin_offsetof(struct Data, entry) == 332 &&
                       sizeof(struct Data) == 20072 + 12 + 15 * 4 + 8 + 32 + 24 + 1024 + 2056 + 16,
               "mkpef.py layout");
#else
_Static_assert(__builtin_offsetof(struct Data, prepare) == 136 && __builtin_offsetof(struct Data, get) == 148 &&
                       __builtin_offsetof(struct Data, name) == 160 && __builtin_offsetof(struct Data, hw) == 220 &&
                       __builtin_offsetof(struct Data, entry) == 320 && __builtin_offsetof(struct Data, image) == 400 &&
                       __builtin_offsetof(struct Data, gamma) == 17820 &&
                       sizeof(struct Data) == 17820 + 1024 + 780 + 4 + 64 + 320 + 20 + 40 + 4,
               "mkpef.py layout");
#endif

/* Entry (code offset 0): DoDriverIO(space, id, contents, code, kind) with the data section as sixth argument.
 * call_tv calls a Mac OS TVector with up to six arguments: 64-byte frame (24 linkage + 32 parameter area), r2 saved
 * above both. isr_entry is the interrupt handler's code (its TVector: isr): (set, member, refCon, count), the data
 * section as fifth argument. The .text is linked at 0, so isr_entry's address is its offset in the code section. */
u32 call_tv(u32 tv, u32 a, u32 b, u32 c, u32 e, u32 f, u32 g);
extern char isr_entry[];
__asm__(".section .text.entry,\"ax\",@progbits\n"
        "  mr 8, 2\n  b ndrv_io\n"
        ".text\n"
        "call_tv:\n"
        "  stwu 1, -64(1)\n  mflr 0\n  stw 0, 68(1)\n  stw 2, 56(1)\n"
        "  lwz 0, 0(3)\n  lwz 2, 4(3)\n  mtctr 0\n"
        "  mr 3, 4\n  mr 4, 5\n  mr 5, 6\n  mr 6, 7\n  mr 7, 8\n  mr 8, 9\n  bctrl\n"
        "  lwz 2, 56(1)\n  lwz 0, 68(1)\n  mtlr 0\n  addi 1, 1, 64\n  blr\n"
#ifdef CLASSIC
        "tick_entry:\n" /* the Time Manager task: (TMTask), the data section as second argument */
        "  mr 4, 2\n  b tick\n"
#else
        "isr_entry:\n"
        "  mr 7, 2\n  b isr\n"
#endif
);
#ifdef CLASSIC
extern char tick_entry[];
typedef unsigned short u16;
#endif

/* Engine hypercall (firmware.c cursor_call): r0 'PTCU', r3 op, r4-r6 arguments. */
static u32 host(u32 op, u32 a, u32 b, u32 c) {
    register u32 r0 __asm__("r0") = 0x50544355, r3 __asm__("r3") = op, r4 __asm__("r4") = a, r5 __asm__("r5") = b,
                    r6 __asm__("r6") = c;
    __asm__ volatile(".long 0x00005043" : "+r"(r3) : "r"(r0), "r"(r4), "r"(r5), "r"(r6) : "memory");
    return r3;
}

/* Mac OS records are 2-byte packed (mac68k): byte access. */
static u32 get(const u8 *p) {
    return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3];
}
/* Stores a big-endian word, byte by byte. */
static void put(u8 *p, u32 v) {
    p[0] = v >> 24;
    p[1] = v >> 16;
    p[2] = v >> 8;
    p[3] = v;
}
/* Stores a big-endian halfword. */
static void put16(u8 *p, u32 v) {
    p[0] = v >> 8;
    p[1] = v;
}
/* Loads a big-endian halfword. */
static u32 get16(const u8 *p) {
    return (u32)p[0] << 8 | p[1];
}

/* kInitializeCommand: keeps the display node's RegEntryID and reads the firmware's geometry (address, linebytes,
 * width, height, depth). */
static int init(struct Data *d, const u8 *info) {
    for (int i = 0; i < 4; i++)
        d->entry[i] = get(info + 2 + 4 * i); /* DriverInitInfo: refNum, RegEntryID */
    for (int i = 0; i < 5; i++) {
        u32 size = 4;
        int err = call_tv(d->get, (u32)d->entry, (u32)d->name[i], (u32)&d->geo[i], (u32)&size, 0, 0);
        if (err)
            return err;
    }
    return 0;
}

/* Mode geometry; 0 when the mode does not exist. */
static int mode_size(const struct Data *d, u32 mode, u32 *w, u32 *h) {
    u32 size;
    switch (mode) {
    case BOOT_MODE:
        *w = d->geo[2];
        *h = d->geo[3];
        return 1;
    /* width << 16 | height. A width is a whole number of 8-pixel CRTC units, so 1360 stands for 1366x768. */
    case 101: /* 4:3 */
        size = 640 << 16 | 480;
        break;
    case 102:
        size = 800 << 16 | 600;
        break;
    case 103:
        size = 1024 << 16 | 768;
        break;
    case 104:
        size = 1280 << 16 | 960;
        break;
    case 105:
        size = 1600 << 16 | 1200;
        break;
    case 106: /* 16:10 */
        size = 1280 << 16 | 800;
        break;
    case 107:
        size = 1440 << 16 | 900;
        break;
    case 108:
        size = 1680 << 16 | 1050;
        break;
    case 109:
        size = 1920 << 16 | 1200;
        break;
    case 110:
        size = 2560 << 16 | 1600;
        break;
    case 111: /* 16:9 */
        size = 1280 << 16 | 720;
        break;
    case 112:
        size = 1360 << 16 | 768;
        break;
    case 113:
        size = 1600 << 16 | 900;
        break;
    case 114:
        size = 1920 << 16 | 1080;
        break;
    case 115:
        size = 2560 << 16 | 1440;
        break;
    case 116: /* 21:9 */
        size = 3440 << 16 | 1440;
        break;
    case 117: /* 16:9, UHD */
        size = 3840 << 16 | 2160;
        break;
    case HOST_MODE: /* a size the engine takes: at least 320x200, a width of whole 8-pixel CRTC units */
        *w = d->host >> 16;
        *h = d->host & 0xffff;
        return *w >= 320 && *h >= 200 && !(*w & 7) && (*w != d->geo[2] || *h != d->geo[3]);
    default:
        return 0;
    }
    *w = size >> 16;
    *h = size & 0xffff;
    u32 hw, hh; /* up to the larger of the boot mode and HOST_MODE, and neither of them */
    if (mode_size(d, HOST_MODE, &hw, &hh))
        return *w <= (hw > d->geo[2] ? hw : d->geo[2]) && *h <= (hh > d->geo[3] ? hh : d->geo[3]) &&
               (*w != hw || *h != hh) && (*w != d->geo[2] || *h != d->geo[3]);
    return *w <= d->geo[2] && *h <= d->geo[3] && (*w < d->geo[2] || *h < d->geo[3]);
}
/* Bits per pixel of a depth mode (128, 129, 130); 0 for any other. */
static u32 bits(u32 depth_mode) {
    return depth_mode == DEPTH8 ? 8 : depth_mode == DEPTH8 + 1 ? 16 : depth_mode == DEPTH32 ? 32 : 0;
}
/* The firmware's pitch for its own mode, else rows of whole 256-byte units, as Tiger's ATI driver lays out the
 * framebuffer it draws into (16 bits at 1472 wide: 3072 bytes); the engine programs the same. */
static u32 row_bytes(const struct Data *d, u32 mode, u32 w, u32 b) {
    return mode == BOOT_MODE && b == 32 ? d->geo[1] : (w * (b / 8) + 255) / 256 * 256;
}
/* The current mode: the firmware's until the first switch. */
static u32 cur_mode(const struct Data *d) {
    return d->mode ? d->mode : BOOT_MODE;
}
/* The current depth mode: 32 bits until the first switch. */
static u32 cur_depth(const struct Data *d) {
    return d->depth ? d->depth : DEPTH32;
}
/* The framebuffer's address for IOFramebuffer. The firmware ("address") and the engine give physical addresses; Leopard
 * needs the address the kernel mapped it at (pmap_find_phys of it, a panic when unmapped), which Tiger also takes (it
 * looks it up among the device's mappings, else uses it as physical). IONDRVSupport publishes AAPL,address, the
 * logical address of each assigned-addresses range: the physical address is translated through them, or kept when
 * they are missing. */
static void name_of(char *p, u32 w0, u32 w1, u32 w2, u32 w3, u32 w4) {
    put((u8 *)p, w0);
    put((u8 *)p + 4, w1);
    put((u8 *)p + 8, w2);
    put((u8 *)p + 12, w3);
    put((u8 *)p + 16, w4);
}
/* Logical address of the frame buffer: the AAPL,address property or the memory BAR in assigned-addresses. */
static u32 logical(struct Data *d, u32 phys) {
    u32 i, size, n;
    if (!d->nmap) {
        name_of(d->prop, 0x4141504c, 0x2c616464, 0x72657373, 0, 0); /* "AAPL,address" */
        size = sizeof d->logical;
        if (call_tv(d->get, (u32)d->entry, (u32)d->prop, (u32)d->logical, (u32)&size, 0, 0))
            return phys;
        n = size / 4;
        name_of(d->prop, 0x61737369, 0x676e6564, 0x2d616464, 0x72657373, 0x65730000); /* "assigned-addresses" */
        size = sizeof d->assigned;
        if (call_tv(d->get, (u32)d->entry, (u32)d->prop, (u32)d->assigned, (u32)&size, 0, 0))
            return phys;
        if (size / 20 < n)
            n = size / 20;
        if (n > 16)
            n = 16;
        d->nmap = n;
    }
    for (i = 0; i < d->nmap; i++) {
        const u32 *a = d->assigned + 5 * i;
        if ((a[0] >> 24 & 3) >= 2 && !a[1] && !a[3] && phys - a[2] < a[4])
            return d->logical[i] + (phys - a[2]); /* memory space */
    }
    return phys;
}
/* The current framebuffer's logical address: the engine's after a switch, the firmware's before. */
static u32 cur_base(struct Data *d) {
    return logical(d, d->base ? d->base : d->geo[0]);
}

/* cscSetGamma: a GammaTbl (version, type, formula size, channels 1 or 3, entries, bits per entry, then the formula and
 * channel after channel of entries of whole bytes; nil = linear) becomes 256 output levels per channel for the engine,
 * which applies them to the displayed image (the hardware's output gamma ramp). */
static int set_gamma(struct Data *d, const u8 *g) {
    u32 ch = 3, cnt = 256, width = 8, bytes = 1, i, c, k, v, out;
    const u8 *t = 0;
    if (g) {
        ch = get16(g + 6);
        cnt = get16(g + 8);
        width = get16(g + 10);
        bytes = (width + 7) / 8;
        if ((ch != 1 && ch != 3) || !cnt || width < 8 || bytes > 2)
            return BAD_ARGUMENT;
        t = g + 12 + get16(g + 4);
    }
    for (i = 0; i < 256; i++) {
        out = 0;
        for (c = 0; c < 3; c++) {
            k = i * cnt / 256;
            if (!t)
                v = i;
            else {
                const u8 *e = t + ((ch == 3 ? c : 0) * cnt + k) * bytes;
                v = bytes == 1 ? e[0] : ((u32)e[0] << 8 | e[1]) >> (width - 8);
            }
            out = out << 8 | (v & 255);
            d->gtab[12 + c * 256 + i] = v;
        }
        d->gamma[i] = out;
    }
    put16(d->gtab, 0);
    put16(d->gtab + 2, 0);
    put16(d->gtab + 4, 0);
    put16(d->gtab + 6, 3);
    put16(d->gtab + 8, 256);
    put16(d->gtab + 10, 8);
    return host(5, (u32)d->gamma, 0, 256) ? BAD_ARGUMENT : 0;
}

/* Asks the engine for a mode and depth; on success it is the current one, with the framebuffer address the engine
 * chose. */
static int set_mode(struct Data *d, u32 mode, u32 depth_mode) {
    u32 w, h, b = bits(depth_mode), one = 0;
    if (!b || !mode_size(d, mode, &w, &h))
        return BAD_ARGUMENT;
#ifndef CLASSIC
    /* IONDRVSupport 1.1 (Mac OS X 10.0, 10.1) publishes the memory BAR's physical address as AAPL,address and takes the
     * base reported here as a kernel address: aperture 1's physical address came out on aperture 0 (u758zzqz). There the
     * engine keeps every depth in aperture 0, with its swap. */
    logical(d, 0);
    for (u32 i = 0; i < d->nmap; i++)
        if ((d->assigned[5 * i] & 0xff) == 0x10 && d->logical[i] == d->assigned[5 * i + 2])
            one = 0x100;
#endif
    u32 base = host(3, w, h, b | one); /* the engine picks the aperture: 8 and 16 bits are not in the 32-bit swap one */
    if (!base)
        return BAD_ARGUMENT;
    d->mode = mode;
    d->depth = depth_mode;
    d->base = base;
    return 0;
}

/* Display driver control calls: set mode and depth, switch mode, palette entries, gamma and the hardware cursor. */
static int control(struct Data *d, u32 code, u8 *p) {
    u32 n, start, i, k, e;
    const u8 *t;
    switch (code) {
    case 2: /* cscSetMode: depth for the current mode */
        e = set_mode(d, cur_mode(d), get16(p));
        if (!e)
            put(p + 8, cur_base(d));
        return e;
    case 10: /* cscSwitchMode: VDSwitchInfoRec */
        e = set_mode(d, get(p + 2), get16(p));
        if (!e)
            put(p + 8, cur_base(d));
        return e;
    case 3: /* cscSetEntries: ColorSpecs, start -1 = by their value */
        t = (const u8 *)get(p);
        start = get16(p + 4);
        n = get16(p + 6) + 1;
        for (i = 0; i < n && i < 256; i++, t += 8) {
            k = start == 0xffff ? t[1] : start + i;
            if (k < 256)
                d->pal[k] = (u32)t[2] << 16 | (u32)t[4] << 8 | t[6];
        }
        return host(4, (u32)d->pal, 0, 256) ? BAD_ARGUMENT : 0;
    case 4:
        return set_gamma(d, (const u8 *)get(p)); /* cscSetGamma: VDGammaRecord */
    case 22: /* cscSetHardwareCursor: IOFramebuffer converts the image */
        d->info[0] = 0x00010000;
        d->info[3] = 0;
        d->info[4] = (u32)d->image;
        if (!(u8)call_tv(d->prepare, get(p), (u32)d->hw, (u32)d->info, 0, 0, 0)) {
            host(1, 0, 0, 0);
            return UNSUPPORTED;
        }
        host(1, (u32)d->image, d->info[2], d->info[1]);
        return 0;
    case 23: /* cscDrawHardwareCursor: top-left x, y, visible */
        host(2, get(p), get(p + 4), get(p + 8));
        return 0;
    }
    return UNSUPPORTED;
}

/* Display driver status calls: current mode, mode timing, the resolution list, video parameters and gamma. */
static int status(struct Data *d, u32 code, u8 *p) {
    u32 prev, mode, w, h, b;
    u8 *vp;
    switch (code) {
    case 10: /* cscGetCurMode */
        put16(p, cur_depth(d));
        put(p + 2, cur_mode(d));
        put16(p + 6, 1);
        put(p + 8, cur_base(d));
        return 0;
    case 13: /* cscGetModeTiming: valid, safe; the firmware's mode is the default */
        mode = get(p);
        if (!mode_size(d, mode, &w, &h))
            return BAD_ARGUMENT;
        put(p + 8, 0x6465636c);
        put(p + 12, 0);
        put(p + 16, mode == BOOT_MODE ? 7 : 3);
        return 0;
    case 17: /* cscGetNextResolution */
        prev = get(p);
        if (prev == 0xfffffffe || prev == 0)
            mode = BOOT_MODE;
        else if (!mode_size(d, prev, &w, &h))
            return BAD_ARGUMENT;
        else
            mode = prev + 1;
        while (mode <= LAST_MODE && !mode_size(d, mode, &w, &h))
            mode++;
        if (mode > LAST_MODE) {
            put(p + 4, 0xfffffffd);
            return 0;
        }
        put(p + 4, mode);
        put(p + 8, w);
        put(p + 12, h);
        put(p + 16, 0);
        put16(p + 20, DEPTH32);
        return 0;
    case 18: /* cscGetVideoParameters: VPBlock */
        mode = get(p);
        b = bits(p[4] << 8 | p[5]);
        if (!b || !mode_size(d, mode, &w, &h))
            return BAD_ARGUMENT;
        vp = (u8 *)get(p + 6);
        put(vp, 0);
        put16(vp + 4, row_bytes(d, mode, w, b));
        put16(vp + 6, 0);
        put16(vp + 8, 0);
        put16(vp + 10, h);
        put16(vp + 12, w);
        put16(vp + 14, 0);
        put16(vp + 16, 0);
        put(vp + 18, 0);
        put(vp + 22, 72 << 16);
        put(vp + 26, 72 << 16);
        put16(vp + 30, b == 8 ? 0 : 16);
        put16(vp + 32, b);
        put16(vp + 34, b == 8 ? 1 : 3);
        put16(vp + 36, b == 16 ? 5 : 8);
        put(vp + 38, 0);
        return 0;
    case 8: /* cscGetGamma: VDGammaRecord */
        if (!d->gtab[7])
            set_gamma(d, 0);
        put(p, (u32)d->gtab);
        return 0;
    case 22: /* cscSupportsHardwareCursor */
        put(p, 1);
        return 0;
    }
    return UNSUPPORTED;
}

/* The Radeon's registers are little-endian: byte-reversed loads and stores, ordered. */
static u32 rd(u32 a) {
    u32 v;
    __asm__ volatile("lwbrx %0, 0, %1\n  eieio" : "=r"(v) : "r"(a) : "memory");
    return v;
}
static void wr(u32 a, u32 v) {
    __asm__ volatile("stwbrx %0, 0, %1\n  eieio" : : "r"(v), "r"(a) : "memory");
}
#ifndef CLASSIC
enum {
    GEN_INT_CNTL = 0x40,
    GEN_INT_STATUS = 0x44,
    CRTC_VBLANK = 1
};
/* The interrupt handler (isr_entry): a pending CRTC_VBLANK is acknowledged and the VBL service run. Returns
 * kIsrIsComplete. */
u32 isr(u32 set, u32 member, u32 refcon, u32 count, struct Data *d) {
    (void)set;
    (void)member;
    (void)refcon;
    (void)count;
    if (d->mmio && rd(d->mmio + GEN_INT_STATUS) & CRTC_VBLANK) {
        wr(d->mmio + GEN_INT_STATUS, CRTC_VBLANK);
        if (d->vbl)
            call_tv(d->vdo, d->vbl, 0, 0, 0, 0, 0);
    }
    return 0;
}
/* At open: the VBL service, the handler on the first member of driver-ist (the device's interrupt 0), its default
 * enabler (IONDRVSupport's: registers with the PCI device and enables), then CRTC_VBLANK in GEN_INT_CNTL. Any step that
 * fails leaves the display without VBL, as before. */
static void vbl_open(struct Data *d) {
    u32 i, size = sizeof d->ist, refcon, handler, enabler, disabler;
    if (d->vbl)
        return;
    logical(d, 0); /* reads AAPL,address and assigned-addresses */
    for (i = 0; i < d->nmap && !d->mmio; i++)
        if ((d->assigned[5 * i] & 0xff) == 0x18 && d->logical[i] != d->assigned[5 * i + 2])
            d->mmio = d->logical[i]; /* BAR 2, the register aperture, where the kernel mapped it: IONDRVSupport 1.1
                                      * (Mac OS X 10.0, 10.1) publishes the unmapped physical address - no VBL there */
    name_of(d->prop, 0x64726976, 0x65722d69, 0x73740000, 0, 0); /* "driver-ist" */
    if (!d->mmio || call_tv(d->get, (u32)d->entry, (u32)d->prop, (u32)d->ist, (u32)&size, 0, 0) || size < 8)
        return;
    if (call_tv(d->getint, d->ist[0], d->ist[1], (u32)&refcon, (u32)&handler, (u32)&enabler, (u32)&disabler) || !enabler)
        return;
    d->isr[0] = d->tv[0] + (u32)isr_entry;
    d->isr[1] = (u32)d;
    if (call_tv(d->vnew, (u32)d->entry, 0x76626c20 /* 'vbl ' */, (u32)&d->vbl, 0, 0, 0)) {
        d->vbl = 0;
        return;
    }
    if (call_tv(d->instint, d->ist[0], d->ist[1], (u32)d, (u32)d->isr, 0, 0))
        return;
    wr(d->mmio + GEN_INT_STATUS, CRTC_VBLANK);
    wr(d->mmio + GEN_INT_CNTL, rd(d->mmio + GEN_INT_CNTL) | CRTC_VBLANK);
    call_tv(enabler, d->ist[0], d->ist[1], (u32)d, 0, 0, 0);
}
#endif

#ifdef CLASSIC
/* Status 80h. ATI's Resource Manager (3.1.6, Mac OS 9.2.2) works only with a screen whose driver has one of ATI's
 * names (the classic build is named .Display_RADEON) and first asks it for the card in a record of 4Ch bytes, which
 * this fills as ATI's own .Display_RADEON and .Display_DualHead drivers do (disassembled): +08h aperture 0, +0Ch the
 * VRAM, +18h the frame's aperture, +1Ch the registers (the manager then reads CONFIG_MEMSIZE itself), +24h the
 * frame's VRAM offset and +28h its address, +2Ch row bytes, +30h bits, +34h width, +38h height, +44h 201h and +48h
 * the PCI device ID, by which the manager picks the chip. Addresses are logical. Before answering it puts the VRAM at
 * its PCI address in the GPU's space (MC_FB_LOCATION), as a Mac's Open Firmware leaves the card: the manager reads it
 * next, and ATI's RAVE engine addresses VRAM by PCI address (u717: faults at af803000). */
static int ati_device(struct Data *d, u8 *p) {
    u32 i, n = get(p), aper = 0, vram, frame, w, h, b = bits(cur_depth(d)), id = 0, size = 4, r[19];
    logical(d, 0); /* reads AAPL,address and assigned-addresses */
    for (i = 0; i < d->nmap; i++) {
        if ((d->assigned[5 * i] & 0xff) == 0x18) /* BAR 2, the registers */
            d->mmio = d->logical[i];
        if ((d->assigned[5 * i] & 0xff) == 0x10) /* BAR 0, both CPU apertures of the VRAM */
            aper = d->assigned[5 * i + 2];
    }
    if (!d->mmio || !aper || !mode_size(d, cur_mode(d), &w, &h))
        return UNSUPPORTED;
    name_of(d->prop, 0x64657669, 0x63652d69, 0x64000000, 0, 0); /* "device-id" */
    call_tv(d->get, (u32)d->entry, (u32)d->prop, (u32)&id, (u32)&size, 0, 0);
    vram = rd(d->mmio + 0x108); /* CONFIG_APER_SIZE: each aperture holds all of the VRAM */
    wr(d->mmio + 0x148, ((aper + vram - 1) & 0xffff0000) | aper >> 16); /* MC_FB_LOCATION */
    frame = d->base ? d->base : d->geo[0];
    for (i = 0; i < 19; i++)
        r[i] = 0;
    r[0] = 0x4c;
    r[1] = 1;
    r[2] = logical(d, aper);
    r[3] = rd(d->mmio + 0xf8); /* CONFIG_MEMSIZE */
    r[6] = logical(d, vram && frame >= aper ? aper + (frame - aper) / vram * vram : aper);
    r[7] = d->mmio;
    r[9] = cur_base(d) - r[6]; /* the frame's VRAM offset, then its address (ATI: wherever the mode put it) */
    r[10] = cur_base(d);
    r[11] = row_bytes(d, cur_mode(d), w, b);
    r[12] = b;
    r[13] = w;
    r[14] = h;
    r[17] = 0x201;
    r[18] = id;
    for (i = 0; i < 19 && 4 * i + 4 <= n; i++)
        put(p + 4 * i, r[i]);
    return 0;
}
/* The task (tick_entry): runs the VBL service unless cscSetInterrupt turned it off, then primes itself again. */
void tick(u32 task, struct Data *d) {
    (void)task;
    if (d->vbl && !d->int_off)
        call_tv(d->vdo, d->vbl, 0, 0, 0, 0, 0);
    if (d->running)
        call_tv(d->primetime, (u32)d->task, (u32)-16626, 0, 0, 0, 0);
}
/* kOpenCommand. The first one asks the engine for the Mac's screen and sets the boot mode through it, in 8 bits and
 * back in 32: that gives the two framebuffer addresses the engine uses (not the firmware's "address") and their
 * distance. Then a linear gamma, the VBL service and its task: a routine descriptor (TimerProc: the task in A1, native code by TVector) and a TMTask whose qLink is
 * 'eada', as Apple's frame buffer driver sets it before InsXTime. */
static int open9(struct Data *d) {
    if (!d->opened) {
        d->host = host(6, 0, 0, 0); /* an engine without the call answers 1, which is no size (mode_size) */
        u32 other = set_mode(d, BOOT_MODE, DEPTH8) ? 0 : d->base;
        set_mode(d, BOOT_MODE, DEPTH32);
        d->delta = other ? other - d->base : 0;
        set_gamma(d, 0);
        if (call_tv(d->vnew, (u32)d->entry, 0x76626c20 /* 'vbl ' */, (u32)&d->vbl, 0, 0, 0))
            d->vbl = 0;
        d->tick[0] = d->tv[0] + (u32)tick_entry;
        d->tick[1] = (u32)d;
        put16(d->rd, 0xaafe); /* _MixedModeMagic */
        d->rd[2] = 7; /* version */
        put(d->rd + 12, 0xb802); /* procInfo: register based, a 4-byte parameter in A1 */
        d->rd[17] = 1; /* PowerPC */
        put16(d->rd + 18, 4); /* native, the procDescriptor is an address */
        put(d->rd + 20, (u32)d->tick);
        put(d->task, 0x65616461); /* 'eada' */
        put(d->task + 6, (u32)d->rd); /* tmAddr */
        call_tv(d->instime, (u32)d->task, 0, 0, 0, 0, 0);
        d->opened = 1;
    }
    if (!d->running) {
        d->running = 1;
        call_tv(d->primetime, (u32)d->task, (u32)-16626, 0, 0, 0, 0);
    }
    return 0;
}
/* cscGrayPage: the 50 % pattern of Apple's driver, pixels of all zeros and all ones in a checkerboard. */
static void gray_page(struct Data *d) {
    u32 w, h, x, y, v, b = bits(cur_depth(d));
    u8 *row = (u8 *)cur_base(d);
    if (!mode_size(d, cur_mode(d), &w, &h))
        return;
    for (y = 0; y < h; y++, row += row_bytes(d, cur_mode(d), w, b))
        for (x = 0; x < w; x++) {
            v = (x ^ y) & 1 ? 0xffffffff : 0;
            if (b == 8)
                row[x] = v;
            else if (b == 16)
                ((u16 *)row)[x] = v;
            else
                ((u32 *)row)[x] = v;
        }
}
/* cscSetHardwareCursor. Each colour of the cursor's table gets the encoding 0x80000000 | its index; the pixels come
 * back as encodings (transparent 0 and inverting 0x00ffffff as they are) and become opaque ARGB by the colour table
 * VSLPrepareCursorForHardwareCursor filled. */
static int set_cursor(struct Data *d, u32 ref) {
    u32 i, p, n;
    const u8 *c;
    for (i = 0; i < 256; i++)
        d->enc[i] = 0x80000000 | i;
    d->hw[5] = 256; /* numColors */
    d->hw[6] = (u32)d->enc; /* colorEncodings */
    d->info[0] = 0x00010000;
    d->info[3] = (u32)d->cmap;
    d->info[4] = (u32)d->image;
    d->cursor_set = 0;
    if (!(u8)call_tv(d->prepare, ref, (u32)d->hw, (u32)d->info, 0, 0, 0) || d->info[1] > 64 || d->info[2] > 64) {
        host(1, 0, 0, 0);
        return CONTROL_ERR; /* the system draws this cursor itself */
    }
    n = d->info[1] * d->info[2];
    for (i = 0; i < n; i++) {
        p = d->image[i];
        if (p & 0x80000000) {
            c = d->cmap + 8 + 8 * (p & 255); /* ColorSpec: value, red, green, blue of 16 bits */
            d->image[i] = 0xff000000 | (u32)c[2] << 16 | (u32)c[4] << 8 | c[6];
        }
    }
    host(1, (u32)d->image, d->info[2], d->info[1]);
    d->cursor_set = 1;
    return 0;
}
/* Control requests of Mac OS 9; what control() already answers the same way goes on to it. */
static int control9(struct Data *d, u32 code, u8 *p) {
    u32 direct = bits(cur_depth(d)) != 8;
    switch (code) {
    case 1: /* cscKillIO */
        return 0;
    case 2: /* cscSetMode */
    case 10: /* cscSwitchMode: one page */
        if (get16(p + 6))
            return BAD_ARGUMENT;
        d->cursor_set = 0; /* the cursor is to be set again after a mode change */
        break;
    case 3: /* cscSetEntries: indexed depths only */
        if (direct)
            return CONTROL_ERR;
        break;
    case 5: /* cscGrayPage */
        if (get16(p + 6))
            return BAD_ARGUMENT;
        gray_page(d);
        return 0;
    case 6: /* cscSetGray: luminance mapping, of indexed depths */
        d->gray = !direct && p[0];
        p[0] = d->gray;
        return 0;
    case 7: /* cscSetInterrupt: 0 on, 1 off */
        d->int_off = p[0];
        return 0;
    case 8: /* cscDirectSetEntries: ponytail: taken and ignored in direct depths (fades by cscSetGamma work); the
             * entries would go into the engine's ramp if a program needs it */
        return direct ? 0 : CONTROL_ERR;
    case 11: /* cscSetSync: the bits csFlags selects */
        d->sync = (d->sync & ~p[1]) | (p[0] & p[1]);
        return 0;
    case 16: /* cscSavePreferredConfiguration. ponytail: kept until restart only; the system's own display
              * preferences switch to the user's mode at startup. NVRAM (a "gprf" property, as Apple's driver) if
              * the first screens should already be in that mode */
        d->pref_depth = get16(p);
        d->pref_mode = get(p + 2);
        return 0;
    case 22: /* cscSetHardwareCursor */
        return set_cursor(d, get(p));
    case 23: /* cscDrawHardwareCursor */
        d->cx = get(p);
        d->cy = get(p + 4);
        d->cvisible = get(p + 8);
        break;
    case 25: /* cscSetPowerState */
        d->power = get(p);
        return 0;
    case 29: /* cscSetClutBehavior */
        d->clut = get(p);
        return 0;
    case 4: /* cscSetGamma */
        break;
    case 0x80: /* ATI's Resource Manager: a routine (TVector) and its refcon, and */
        d->rm[0] = get(p);
        d->rm[1] = get(p + 4);
        return 0;
    case 0x84: /* a 14h-byte record: size, routine, index, 0, index; routine 0 takes it back */
        if (get(p) != 0x14)
            return BAD_ARGUMENT;
        d->rm[2] = get(p + 4);
        d->rm[3] = get(p + 8);
        return 0;
    default: /* cscReset and cscSetDefaultMode too, as Apple's driver */
        return UNSUPPORTED;
    }
    int e = control(d, code, p);
    if (!e && (code == 2 || code == 10)) { /* ATI's drivers after cscSetMode and cscSwitchMode: both routines get the
        * card's record (Status 80h) of the new mode, the refcon or index, and event 0. Without it ATI RAVE and the
        * graphics accelerator keep the old pitch (u731: UT's swap to 640x480x16 aimed at rows of 4096 bytes) */
        u8 rec[0x4c];
        put(rec, sizeof rec);
        if (!ati_device(d, rec))
            for (u32 i = 0; i < 4; i += 2)
                if (d->rm[i])
                    call_tv(d->rm[i], (u32)rec, d->rm[i + 1], 0, 0, 0, 0);
    }
    return e;
}
/* Status requests of Mac OS 9; what status() already answers the same way goes on to it. */
static int status9(struct Data *d, u32 code, u8 *p) {
    u32 n, start, i, k, e;
    u8 *t;
    switch (code) {
    case 2: /* cscGetMode */
        put16(p, cur_depth(d));
        put16(p + 6, 0);
        put(p + 8, cur_base(d));
        return 0;
    case 3: /* cscGetEntries: ColorSpecs, start -1 = by their value */
        t = (u8 *)get(p);
        start = get16(p + 4);
        n = get16(p + 6) + 1;
        for (i = 0; i < n && i < 256; i++, t += 8) {
            k = start == 0xffff ? t[1] : start + i;
            if (k > 255)
                return BAD_ARGUMENT;
            put16(t + 2, (d->pal[k] >> 16 & 255) * 0x101);
            put16(t + 4, (d->pal[k] >> 8 & 255) * 0x101);
            put16(t + 6, (d->pal[k] & 255) * 0x101);
        }
        return 0;
    case 4: /* cscGetPages */
        if (!bits(get16(p)))
            return BAD_ARGUMENT;
        put16(p + 6, 1);
        return 0;
    case 5: /* cscGetBaseAddr */
        if (get16(p + 6))
            return BAD_ARGUMENT;
        put(p + 8, cur_base(d));
        return 0;
    case 6: /* cscGetGray */
        p[0] = d->gray;
        return 0;
    case 7: /* cscGetInterrupt */
        p[0] = d->int_off;
        return 0;
    case 11: /* cscGetSync: 0xff asks what can be switched off (nothing: a window has no sync lines) */
        p[0] = p[0] == 0xff ? 0 : d->sync;
        p[1] = 0;
        return 0;
    case 12: /* cscGetConnection: kUnknownConnect; every mode valid and safe, tagging reported and not standard */
        put16(p, 1);
        p[2] = p[3] = 0;
        put(p + 4, 1 | 2 | 4 | 0x40);
        put(p + 8, 0);
        put(p + 12, 0);
        return 0;
    case 16: /* cscGetPreferredConfiguration */
        put16(p, d->pref_depth ? d->pref_depth : DEPTH32);
        put(p + 2, d->pref_mode ? d->pref_mode : BOOT_MODE);
        return 0;
    case 20: /* cscGetGammaInfoList: no tables of its own */
        if (get(p) != 0xfffffffe)
            return BAD_ARGUMENT;
        put(p + 4, 0xfffffffd);
        return 0;
    case 23: /* cscGetHardwareCursorDrawState */
        put(p, d->cx);
        put(p + 4, d->cy);
        put(p + 8, d->cvisible);
        put(p + 12, d->cursor_set);
        return 0;
    case 25: /* cscGetPowerState */
        put(p, d->power);
        put(p + 4, 0);
        return 0;
    case 29: /* cscGetClutBehavior */
        put(p, d->clut);
        return 0;
    case 17: /* cscGetNextResolution: after 0 (kDisplayModeIDCurrentMode) comes the current mode itself */
        if (!get(p)) {
            u32 w, h;
            mode_size(d, cur_mode(d), &w, &h);
            put(p + 4, cur_mode(d));
            put(p + 8, w);
            put(p + 12, h);
            put(p + 16, 0);
            put16(p + 20, DEPTH32);
            put(p + 22, 0);
            return 0;
        }
        break;
    case 8: /* cscGetGamma */
    case 10: /* cscGetCurMode */
    case 13: /* cscGetModeTiming */
    case 18: /* cscGetVideoParameters */
    case 22: /* cscSupportsHardwareCursor */
        break;
    case 0x80: /* ATI's Resource Manager: the card */
        return ati_device(d, p);
    default: /* cscGetDefaultMode, cscRetrieveGammaTable, cscGetDDCBlock and the rest */
        return UNSUPPORTED;
    }
    e = status(d, code, p);
    if (!e && code == 10)
        put16(p + 6, 0); /* csPage */
    if (!e && code == 17 && get(p + 4) != 0xfffffffd)
        put(p + 22, 0); /* csResolutionFlags */
    if (!e && code == 18) {
        put((u8 *)get(p + 6), /* vpBaseOffset: from the current framebuffer to this depth's */
            (bits(get16(p + 4)) == 32 ? 0 : d->delta) - (bits(cur_depth(d)) == 32 ? 0 : d->delta));
        put(p + 10, 1); /* csPageCount */
        put(p + 14, bits(get16(p + 4)) == 8 ? 0 : 2); /* csDeviceType: clutType or directType */
    }
    return e;
}
/* The NDRV's DoDriverIO entry for Mac OS 9. A request that is not immediate (kind 4) is ended with
 * IOCommandIsComplete, whose result is DoDriverIO's. */
int ndrv_io(u32 space, u32 id, u8 *contents, u32 code, u32 kind, struct Data *d) {
    int e;
    (void)space;
    switch (code) {
    case 0:
        e = open9(d);
        break;
    case 1:
        d->running = 0; /* close: the task ends at its next turn */
        e = 0;
        break;
    case 2:
    case 3:
    case 8:
    case 10:
        e = 0; /* read, write (as Apple's driver), finalize, superseded */
        break;
    case 7:
    case 9:
        e = init(d, contents); /* initialize, replace */
        break;
    case 4:
        e = control9(d, contents[0x1a] << 8 | contents[0x1b], (u8 *)get(contents + 0x1c));
        if (e == UNSUPPORTED)
            e = CONTROL_ERR;
        break;
    case 5:
        e = status9(d, contents[0x1a] << 8 | contents[0x1b], (u8 *)get(contents + 0x1c));
        if (e == UNSUPPORTED)
            e = STATUS_ERR;
        break;
    default:
        e = CONTROL_ERR;
    }
    return kind & 4 ? e : (int)call_tv(d->complete, id, (u32)e, 0, 0, 0, 0);
}
#else
/* The NDRV's DoDriverIO entry: initialize/open/close/finalize, then control and status requests. */
int ndrv_io(u32 space, u32 id, u8 *contents, u32 code, u32 kind, struct Data *d) {
    (void)space;
    (void)id;
    (void)kind;
    switch (code) {
    case 0:
        d->host = host(6, 0, 0, 0); /* HOST_MODE's size; an engine without the call answers 1, no size (mode_size) */
        vbl_open(d);
        return 0; /* open */
    case 1:
        if (d->mmio)
            wr(d->mmio + GEN_INT_CNTL, rd(d->mmio + GEN_INT_CNTL) & ~CRTC_VBLANK);
        return 0; /* close: the service stays, its interrupt off */
    case 8:
    case 10:
        return 0; /* finalize, superseded */
    case 7:
    case 9:
        return init(d, contents); /* initialize, replace */
    case 4:
        return control(d, contents[0x1a] << 8 | contents[0x1b], (u8 *)get(contents + 0x1c));
    case 5:
        return status(d, contents[0x1a] << 8 | contents[0x1b], (u8 *)get(contents + 0x1c));
    }
    return UNSUPPORTED;
}
#endif
