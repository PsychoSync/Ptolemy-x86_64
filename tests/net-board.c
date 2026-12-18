/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "net.h"
#include "board.h"
#include "pci_address.h"
#include "pt_voodoo1.h"
#include "pt_vsa100_pair.h"
#include "pt_vsa100_gpu.h"
#include <unistd.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
typedef struct {
    unsigned slot, reg;
    uint32_t size, flags, base;
    int probe;
    unsigned region;
} PtBar;
static PtBar bars[7];
static unsigned nbars;
static uint64_t guest_ram_bytes = 2ull << 30, pci_window_end = 0xd0000000ull;
static PtBus bus;
static PtAgp agp;
static PtNetRtl network;
static PtNetGem network_gem;
static int network_gmac;
static int devices_enabled = 1, radeon_enabled, network_enabled = 1, vram_remap, cpu970;
static uint8_t config[32][256], cfgmask[32][256];
static uint32_t cfg_index[3];
static void *radeon;
static const char *radeon_id; /* --radeon-id (b6-0023); pci_init reads it */
static PtVoodoo1 voodoo;
static uint8_t voodoo_frame[PT_V1_RAM], voodoo_texture[PT_V1_RAM];
static int voodoo_enabled;
static unsigned voodoo_region;
static uint64_t fake_ns; /* voodoo_line went into voodoo1.c with pt_voodoo1_clock (b6-a0022) */
static FILE *voodoo_log;
static unsigned voodoo_logged;
static uint64_t now_ns(void) {
    return fake_ns += 20000; /* every access is 20 us after the last */
}
static unsigned configured, unexpected_ports, last_port;
static void pt_radeon_config(void *p, const uint8_t *c, const PtAgp *a) {
    (void)p;
    (void)c;
    (void)a;
    configured++;
}
static int pt_radeon_mmio(void *p, unsigned o, uint8_t *b, unsigned n, int w) {
    (void)p;
    (void)b;
    (void)n;
    (void)w;
    unexpected_ports++;
    last_port = o;
    return 0;
}
static int pt_radeon_port(void *p, unsigned o, uint8_t *b, unsigned n, int w) {
    return pt_radeon_mmio(p, o, b, n, w);
}
static int absent(void *p, uint32_t o, uint8_t *b, unsigned n, int w) {
    (void)p;
    (void)o;
    (void)b;
    (void)n;
    (void)w;
    return -1;
}
static void fatal(const char *why) {
    fprintf(stderr, "%s\n", why);
    abort();
}
static int isa_access(void *, uint32_t, uint8_t *, unsigned, int);
static int network_access(void *, uint32_t, uint8_t *, unsigned, int);
static void radeon_configure(void);
static void gpu_soon(void) {} /* dg4-09: isa_access tells the Radeon service a register was written; no service here */
/* b6-0070: pci_access moves the Voodoo5's view after a configuration write; the view is memory of the guest under
 * the hypervisor, and there is none in this host test (the model's side of it is tests/vsa100-view.c). */
static void vsa_view_update(void) {}
/* b6-c377: nor the Voodoo5's 3D LFB as memory of the guest - no granule is ever open to close. */
static void vsa_lfb3d_close(void) {}
/* No Metal in this host test: add_vsa_regions finds no backend and the model walks every triangle. */
int pt_vsa100_metal(PtVsaGpuBackend *backend) {
    (void)backend;
    return 0;
}
#include "network-board-functions.inc"
static uint32_t cfg_fn(unsigned slot, unsigned fn, unsigned reg, unsigned size, int write, uint32_t value) {
    uint32_t port = cpu970 ? 0xf0800000 : 0xf2800000;
    uint8_t b[4];
    pt_write_le(b, 4, 0x80000000u | slot << 11 | fn << 8 | (reg & ~3u));
    assert(pci_access(port, b, 4, 1));
    pt_write_le(b, size, value);
    assert(pci_access(port + 0x400000 + (reg & 3), b, size, write));
    return (uint32_t)pt_read_le(b, size);
}
static uint32_t cfg(unsigned slot, unsigned reg, unsigned size, int write, uint32_t value) {
    return cfg_fn(slot, 0, reg, size, write, value);
}
static void vsa_board(const uint8_t mac[6], int gem) {
    uint8_t b[8];
    const uint32_t size[2] = {640 | (480u << 12), 800 | (600u << 12)};
    const uint32_t mmio[2] = {0x90000000, 0x98000000}, lfb[2] = {0xa0000000, 0xa8000000};
    const uint32_t port[2] = {0x5000, 0x6000};
    memset(&bus, 0, sizeof bus);
    memset(bars, 0, sizeof bars);
    nbars = 2;
    bars[0] = (PtBar){12, 0x10, 0x80000, 0, 0x80000000, 0, 0};
    bars[1] = (PtBar){13, 0x10, 0x100, 0, 0x80080000, 0, 1};
    assert(!pt_bus_add(&bus, (PtRegion){0x80000000, 0x80000, absent, NULL, "macio"}));
    assert(!pt_bus_add(&bus, (PtRegion){0x80080000, 0x100, absent, NULL, "usb"}));
    network_gmac = gem;
    vsa_enabled = radeon_enabled = 1;
    radeon = (void *)1; /* Window presenter. */
    memcpy(vsa_rom, "TEST", 4);
    vsa_rom_size = 4;
    pci_init();
    add_network_regions();
    add_vsa_regions();

    assert(cfg(14, 0, 4, 0, 0) == UINT32_MAX);
    assert(cfg(15, 0, 4, 0, 0) == (gem ? 0x0032106bu : 0x813910ecu));
    assert(cfg_fn(16, 2, 0, 4, 0, 0) == UINT32_MAX);
    assert(cfg(16, 0x0e, 1, 0, 0) & 0x80);
    for (unsigned fn = 0; fn < 2; fn++) {
        assert(cfg_fn(16, fn, 0, 4, 0, 0) == 0x0009121a);
        assert(cfg_fn(16, fn, 8, 4, 0, 0) >> 8 == (fn ? 0x040000u : 0x030000u));
        cfg_fn(16, fn, 0x10, 4, 1, UINT32_MAX);
        assert(cfg_fn(16, fn, 0x10, 4, 0, 0) == 0xf8000000);
        cfg_fn(16, fn, 0x10, 4, 1, mmio[fn]);
        cfg_fn(16, fn, 0x14, 4, 1, lfb[fn]);
        cfg_fn(16, fn, 0x18, 4, 1, port[fn] | 1);
        assert(pt_bus_access(&bus, mmio[fn] + 0x98, b, 4, 0) && pt_read_le(b, 4) == UINT32_MAX);
        cfg_fn(16, fn, 4, 2, 1, 3);
        pt_write_le(b, 4, size[fn]);
        assert(!pt_bus_access(&bus, mmio[fn] + 0x98, b, 4, 1));
        pt_write_le(b, 4, 0xfedcba98u + fn);
        assert(!pt_bus_access(&bus, lfb[fn], b, 4, 1));
    }
    for (unsigned fn = 0; fn < 2; fn++) {
        assert(!pt_bus_access(&bus, 0xf2000098u + port[fn], b, 4, 0) && pt_read_le(b, 4) == size[fn]);
        assert(!pt_bus_access(&bus, lfb[fn], b, 4, 0) && pt_read_le(b, 4) == 0xfedcba98u + fn);
    }
    /* OS 9 doubleword moves carry two independent PCI words, in byte order. */
    const uint8_t pattern[] = {1, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef};
    memcpy(b, pattern, sizeof b);
    assert(!pt_bus_access(&bus, lfb[0] + 8, b, 8, 1));
    assert(!pt_bus_access(&bus, lfb[0] + 8, b, 4, 0) && pt_read_le(b, 4) == 0x67452301);
    assert(!pt_bus_access(&bus, lfb[0] + 12, b, 4, 0) && pt_read_le(b, 4) == 0xefcdab89);
    memset(b, 0, sizeof b);
    assert(!pt_bus_access(&bus, lfb[0] + 8, b, 8, 0) && !memcmp(b, pattern, 8));
    /* A status poll on the 3D page must give the reader the same service
     * as one on page zero. Neither may consume unpublished data. */
    const unsigned ports[] = {0x200000, 0x100000, 0x300000, 0};
    for (unsigned i = 0; i < sizeof ports / sizeof ports[0]; ++i) {
        const uint32_t setup[][2] = {{0x80024, 0}, {0x80020, 2}, {0x8002c, 0x2000},
                                     {0x80034, 0x1ffc}, {0x8003c, 0x1ffc}, {0x80024, 0x100}};
        for (unsigned k = 0; k < sizeof setup / sizeof setup[0]; ++k) {
            pt_write_le(b, 4, setup[k][1]);
            assert(!pt_bus_access(&bus, mmio[0] + setup[k][0], b, 4, 1));
        }
        pt_write_le(b, 4, 2 | (1u << 3)); /* packet 2, clip0Min */
        assert(!pt_bus_access(&bus, lfb[0] + 0x2000, b, 4, 1));
        unsigned busy = ports[i] == 0x300000 ? 0x20000 : 0x200;
        assert(!pt_bus_access(&bus, mmio[0] + ports[i], b, 4, 0) && (pt_read_le(b, 4) & busy));
        assert(vsa_chip[0].cmd[11] == 0x2000 && vsa_chip[0].cmd[17] == 1);
        pt_write_le(b, 4, 0x1234 + i);
        assert(!pt_bus_access(&bus, lfb[0] + 0x2004, b, 4, 1));
        assert(!pt_bus_access(&bus, mmio[0] + ports[i], b, 4, 0) && !(pt_read_le(b, 4) & busy));
        assert(vsa_chip[0].cmd[11] == 0x2008 && vsa_chip[0].cmd[17] == 0);
        assert(!pt_bus_access(&bus, mmio[0] + 0x100008, b, 4, 0) && pt_read_le(b, 4) == 0x1234 + i);
    }
    pt_write_le(b, 4, 0);
    assert(!pt_bus_access(&bus, mmio[0] + 0x80024, b, 4, 1));
    cfg_fn(16, 1, 4, 2, 1, 1); /* Slave memory off, I/O on. */
    assert(pt_bus_access(&bus, mmio[1] + 0x98, b, 4, 0) && pt_read_le(b, 4) == UINT32_MAX);
    assert(!pt_bus_access(&bus, 0xf2000098u + port[1], b, 4, 0) && pt_read_le(b, 4) == size[1]);
    assert(!pt_bus_access(&bus, mmio[0] + 0x98, b, 4, 0) && pt_read_le(b, 4) == size[0]);
    cfg_fn(16, 1, 4, 2, 1, 2); /* Slave I/O off, memory on. */
    assert(pt_bus_access(&bus, 0xf2000098u + port[1], b, 4, 0) && pt_read_le(b, 4) == UINT32_MAX);
    cfg_fn(16, 1, 0x10, 4, 1, 0xb8000000);
    assert(pt_bus_access(&bus, mmio[1] + 0x98, b, 4, 0) && pt_read_le(b, 4) == UINT32_MAX);
    assert(!pt_bus_access(&bus, 0xb8000098, b, 4, 0) && pt_read_le(b, 4) == size[1]);

    cfg_fn(16, 1, 0x30, 4, 1, UINT32_MAX);
    assert(!cfg_fn(16, 1, 0x30, 4, 0, 0));
    cfg(16, 0x30, 4, 1, 0xb0000001);
    assert(!pt_bus_access(&bus, 0xb0000000, b, 4, 0) && !memcmp(b, "TEST", 4));
    cfg(16, 0x30, 4, 1, 0xb0000000);
    assert(pt_bus_access(&bus, 0xb0000000, b, 4, 0) && pt_read_le(b, 4) == UINT32_MAX);

    /* Move the network BAR inside the master's aperture. Its MAC still answers first. */
    unsigned netbar = gem ? 0x10 : 0x14, macreg = gem ? 0x6080 : 0;
    uint32_t previous = cfg(15, netbar, 4, 0, 0);
    cfg(15, netbar, 4, 1, 0x90200000);
    cfg(15, 4, 2, 1, 7);
    assert(cfg(15, netbar, 4, 0, 0) == 0x90200000);
    assert(!pt_bus_access(&bus, 0x90200000 + macreg, b, 4, 0));
    assert(pt_read_le(b, 4) == (gem ? (uint32_t)(mac[4] << 8 | mac[5]) : pt_read_le(mac, 4)));
    assert(pt_bus_access(&bus, previous + macreg, b, 4, 0) && pt_read_le(b, 4) == UINT32_MAX);
    if (!gem) {
        cfg(15, 0x10, 4, 1, port[0] | 1);
        assert(!pt_bus_access(&bus, 0xf2000000 + port[0], b, 4, 0) && !memcmp(b, mac, 4));
    }
    assert(!pt_bus_access(&bus, mmio[0] + 0x98, b, 4, 0) && pt_read_le(b, 4) == size[0]);
    printf("PASS: Voodoo5 dual-function PCI, doubleword LFB, MMIO/I/O/ROM decode and %s priority\n",
           gem ? "GMAC" : "RTL8139");
    if (gem) {
        vsa_diagnostics = 1;
        pt_write_le(b, 4, 0x01234567);
        assert(pt_bus_access(&bus, mmio[0] + 0xb0, b, 4, 1));
        assert(cfg_fn(16, 1, 0xd8, 4, 0, 0) == UINT32_MAX);
        assert(pt_bus_access(&bus, 0xc0000000, b, 4, 0)); /* Unclaimed addresses have no rejection record. */
        assert(vsa_reported[0] == 1 && vsa_reported[1] == 1);
    }
    vsa_region = UINT32_MAX;
    vsa_enabled = network_gmac = radeon_enabled = 0;
    radeon = NULL;
}
int main(void) {
    uint8_t mac[] = {2, 1, 2, 3, 4, 5}, b[4];
    pt_net_rtl_init(&network, (PtRam){0}, mac, (PtNetIo){0}, NULL, NULL);
    for (unsigned gpu = 0; gpu < 2; gpu++) {
        memset(&bus, 0, sizeof bus);
        memset(bars, 0, sizeof bars);
        radeon_enabled = gpu;
        radeon = gpu ? (void *)1 : NULL;
        nbars = gpu ? 5 : 2;
        bars[0] = (PtBar){12, 0x10, 0x80000, 0, 0x80000000, 0, 0};
        bars[1] = (PtBar){13, 0x10, 0x100, 0, 0x80080000, 0, 1};
        assert(!pt_bus_add(&bus, (PtRegion){0x80000000, 0x80000, absent, NULL, "macio"}));
        assert(!pt_bus_add(&bus, (PtRegion){0x80080000, 0x100, absent, NULL, "usb"}));
        if (gpu) {
            bars[2] = (PtBar){14, 0x10, 0x10000000, 8, 0x90000000, 0, 2};
            bars[3] = (PtBar){14, 0x18, 0x10000, 0, 0x80090000, 0, 3};
            bars[4] = (PtBar){14, 0x14, 0x100, 1, 0x1000, 0, UINT32_MAX};
        }
        pci_init();
        add_network_regions();
        assert(nbars == (gpu ? 7 : 4));
        assert(cfg(15, 0, 4, 0, 0) == 0x813910ec);
        assert(cfg(15, 0x3c, 2, 0, 0) == 0x011e);
        unsigned before = configured;
        cfg(15, 0x10, 4, 1, UINT32_MAX);
        assert(cfg(15, 0x10, 4, 0, 0) == 0xffffff01);
        cfg(15, 0x10, 4, 1, 0x3001);
        assert(cfg(15, 0x10, 4, 0, 0) == 0x3001);
        assert(configured == before);
        cfg(15, 0x14, 4, 1, UINT32_MAX);
        assert(cfg(15, 0x14, 4, 0, 0) == 0xffffff00);
        cfg(15, 0x14, 4, 1, 0x800b0000);
        cfg(15, 4, 2, 1, 7);
        assert(!isa_access(NULL, 0x3000, b, 4, 0) && !memcmp(b, mac, 4) && !unexpected_ports);
        assert(!pt_bus_access(&bus, 0x800b0000, b, 4, 0) && !memcmp(b, mac, 4));
        cfg(15, 4, 2, 1, 4);
        assert(isa_access(NULL, 0x3000, b, 4, 0) == -1 || gpu);
        assert(pt_bus_access(&bus, 0x800b0000, b, 4, 0) == -1);
        cfg(15, 4, 2, 1, 7);
        cfg(15, 0x14, 4, 1, 0x80080000);
        assert(!(config[15][4] & 2) && cfg(15, 0x14, 4, 0, 0) == 0x800b0000);
        assert(!vram_remap);
        if (gpu) {
            cfg(15, 4, 2, 1, 7);
            cfg(15, 0x10, 4, 1, 0x1000);
            assert(!(config[15][4] & 1) && cfg(15, 0x10, 4, 0, 0) == 0x3001);
            radeon_configure();
            assert(pt_read_le(config[14] + 0x10, 4) == 0x90000008 && pt_read_le(config[14] + 0x14, 4) == 0x1001);
        }
    }
    /* PT_NET_GMAC=1: the GMAC in the same slot, with its one 2 MiB memory BAR. */
    network_gmac = 1;
    pt_net_gem_init(&network_gem, (PtRam){0}, mac, (PtNetIo){0}, NULL, NULL);
    memset(&bus, 0, sizeof bus);
    memset(bars, 0, sizeof bars);
    radeon_enabled = 0;
    radeon = NULL;
    nbars = 2;
    bars[0] = (PtBar){12, 0x10, 0x80000, 0, 0x80000000, 0, 0};
    bars[1] = (PtBar){13, 0x10, 0x100, 0, 0x80080000, 0, 1};
    assert(!pt_bus_add(&bus, (PtRegion){0x80000000, 0x80000, absent, NULL, "macio"}));
    assert(!pt_bus_add(&bus, (PtRegion){0x80080000, 0x100, absent, NULL, "usb"}));
    pci_init();
    add_network_regions();
    assert(nbars == 3 && cfg(15, 0, 4, 0, 0) == 0x0032106b && cfg(15, 0x10, 4, 0, 0) == 0x80200000);
    cfg(15, 0x10, 4, 1, UINT32_MAX);
    assert(cfg(15, 0x10, 4, 0, 0) == 0xffe00000);
    cfg(15, 0x10, 4, 1, 0x80400000);
    cfg(15, 4, 2, 1, 6);
    assert(!pt_bus_access(&bus, 0x80406080, b, 4, 0) && pt_read_le(b, 4) == (uint32_t)(mac[4] << 8 | mac[5]));
    assert(pt_bus_access(&bus, 0x80206080, b, 4, 0));
    cfg(15, 4, 2, 1, 4);
    assert(pt_bus_access(&bus, 0x80406080, b, 4, 0) == -1);
    network_gmac = 0;
    /* Voodoo Graphics in device 16: absent without the switch; with it, the card's own configuration space, its BAR
     * moved by the firmware with the bus region following, and registers through the bus in PCI byte order. */
    assert(cfg(16, 0, 4, 0, 0) == UINT32_MAX);
    voodoo_enabled = 1;
    add_voodoo_region();
    assert(cfg(16, 0, 4, 0, 0) == 0x0001121a && cfg(16, 0x10, 4, 0, 0) == 0x84000000);
    cfg(16, 0x10, 4, 1, UINT32_MAX);
    assert(cfg(16, 0x10, 4, 0, 0) == 0xff000000 && bus.regions[voodoo_region].base == 0x84000000);
    cfg(16, 0x10, 4, 1, 0x86000000);
    assert(bus.regions[voodoo_region].base == 0x86000000);
    cfg(16, 0x10, 4, 1, 0x80000000); /* over mac-io: the region stays where it was */
    assert(bus.regions[voodoo_region].base == 0x86000000);
    cfg(16, 0x10, 4, 1, 0x86000000);
    assert(pt_bus_access(&bus, 0x86000000, b, 4, 0)); /* memory decoding is still off */
    cfg(16, 4, 2, 1, 2);
    cfg(16, 0x40, 4, 1, 3); /* initEnable: the init registers may be written */
    assert(!pt_bus_access(&bus, 0x86000000, b, 4, 0)); /* status */
    pt_write_le(b, 4, 480u << 16 | 639);
    assert(!pt_bus_access(&bus, 0x8600020c, b, 4, 1) && !pt_bus_access(&bus, 0x8600020c, b, 4, 0));
    assert(pt_read_le(b, 4) == (480u << 16 | 639) && voodoo.fbi[0x20c / 4] == (480u << 16 | 639));
    pt_write_le(b, 4, 0x411); /* fbiInit0: the card takes the monitor */
    assert(!pt_bus_access(&bus, 0x86000210, b, 4, 1));
    assert(!voodoo_shows()); /* a frame size, but the video timing is still in reset */
    pt_write_le(b, 4, 10u << 4 | 8); /* fbiInit1: the video timing out of reset */
    assert(!pt_bus_access(&bus, 0x86000214, b, 4, 1));
    assert(voodoo_shows());
    pt_write_le(b, 4, 10u << 4 | 8 | 0x1000); /* blanked, as the guest's library leaves it when the Mac has the monitor */
    assert(!pt_bus_access(&bus, 0x86000214, b, 4, 1) && !voodoo_shows());
    pt_write_le(b, 4, 10u << 4 | 8);
    assert(!pt_bus_access(&bus, 0x86000214, b, 4, 1) && voodoo_shows());
    pt_write_le(b, 4, 0x410); /* the monitor goes back to the Mac */
    assert(!pt_bus_access(&bus, 0x86000210, b, 4, 1) && !voodoo_shows());
    unsigned seen = 0; /* the vertical retrace comes and goes with the machine clock */
    for (unsigned i = 0; i < 2000; i++) {
        assert(!pt_bus_access(&bus, 0x86000000, b, 4, 0));
        seen |= pt_read_le(b, 4) & 64 ? 1 : 2;
    }
    assert(seen == 3);
    unsigned retraces = voodoo.retraces; /* and no retrace is lost when the guest looks only now and then */
    for (unsigned i = 0; i < 10; i++) {
        fake_ns += 5000000;
        assert(!pt_bus_access(&bus, 0x86000000, b, 4, 0));
    }
    assert(voodoo.retraces >= retraces + 2);
    voodoo_enabled = 0;
    assert(cfg(16, 0, 4, 0, 0) == UINT32_MAX);
    vsa_board(mac, 0);
    vsa_board(mac, 1);
    network_enabled = 0;
    pci_init();
    assert(cfg(15, 0, 4, 0, 0) == UINT32_MAX);
    assert(cfg(11, 0, 4, 0, 0) == 0x001f106b);
    cpu970 = 1;
    pci_init();
    assert(cfg(11, 0, 4, 0, 0) == 0x004b106b);
    pt_write_le(b, 4, 0x80005800);
    assert(pci_access(0xf2800000, b, 4, 1));
    assert(pci_access(0xf2c00000, b, 4, 0) && pt_read_le(b, 4) == UINT32_MAX);
    assert(cfg(12, 0, 4, 0, 0) == 0x0022106b);
    memset(&bus, 0, sizeof bus);
    assert(!pt_bus_add(&bus, (PtRegion){0xf0000510, 3, absent, NULL, "fw_cfg"}));
    add_pci_io_region();
    radeon = (void *)1;
    config[14][4] |= 1;
    bars[4].base = 0x1000;
    bars[4].size = 0x100;
    unsigned ports = unexpected_ports;
    assert(!pt_bus_access(&bus, 0xf0001040, b, 4, 0) && last_port == 0x40 && unexpected_ports == ports + 1);
    assert(pt_bus_access(&bus, 0xf0000510, b, 1, 0) && unexpected_ports == ports + 1);
    assert(!pt_bus_access(&bus, 0xf0000040, b, 1, 0) && last_port == 0x40);
    assert(pt_bus_access(&bus, 0xf0010000, b, 1, 0));
    puts("PASS: exact product PCI enumeration, BAR probes/relocation/overlap, I/O and MMIO decode, Radeon isolation and network-off rollback");
}
