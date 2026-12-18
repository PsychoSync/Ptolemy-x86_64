/* SPDX-License-Identifier: GPL-2.0-or-later */
/* F-01: the text call of Ptolemy Tools Classic (pt_classic_hypercall, PTA_CLASSIC_TEXT) with a text that ends at the top
 * of the address space, ea + n == 2^32. Its pages must be validated like any other text's: here no RAM is there, so the
 * call must answer PTA_FAULT. Before the fix the 32-bit end wrapped to 0, no page was translated, and the text was read
 * through two words of uninitialised stack - a host read anywhere in the 4 GiB behind the guest's RAM.
 * A text inside RAM, also one crossing a page, still arrives. */
#include "ppc.h"
#include "pt_agent.h"
#include "pt_video.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
enum { RAM = 1 << 20 };
static unsigned translated;
uint32_t pt_xlate(CPU *c, uint32_t ea, int acc, int pr, uint32_t *ra, int *wr) { /* real mode: an address is itself */
    (void)c, (void)acc, (void)pr;
    translated++;
    *ra = ea;
    *wr = 1;
    return 0;
}
/* the agent's and the video's calls are not this test's */
int pt_agent_register_caps(PtAgent *a, uint32_t v, uint32_t caps, uint32_t *t) { (void)a, (void)v, (void)caps, (void)t; return PTA_DENIED; }
int pt_agent_pull(PtAgent *a, uint32_t t, void *b, uint32_t cap, uint32_t *id, uint32_t *n, uint32_t *ms) { (void)a, (void)t, (void)b, (void)cap, (void)id, (void)n, (void)ms; return PTA_DENIED; }
int pt_agent_output(PtAgent *a, uint32_t t, uint32_t id, const void *b, uint32_t n) { (void)a, (void)t, (void)id, (void)b, (void)n; return PTA_DENIED; }
int pt_agent_finish(PtAgent *a, uint32_t t, uint32_t id, uint32_t s) { (void)a, (void)t, (void)id, (void)s; return PTA_DENIED; }
int pt_agent_check(PtAgent *a, uint32_t t, uint32_t id, uint32_t *x) { (void)a, (void)t, (void)id, (void)x; return PTA_DENIED; }
int pt_agent_input(PtAgent *a, uint32_t t, unsigned s) { (void)a, (void)t, (void)s; return PTA_DENIED; }
int pt_agent_pointer(PtAgent *a, uint32_t t, const uint8_t w[24]) { (void)a, (void)t, (void)w; return PTA_DENIED; }
int pt_agent_unregister(PtAgent *a, uint32_t t) { (void)a, (void)t; return PTA_DENIED; }
int pt_agent_xbegin(PtAgent *a, uint32_t t, uint8_t h[PTA_XHEAD], uint32_t *id) { (void)a, (void)t, (void)h, (void)id; return PTA_DENIED; }
int pt_agent_xchunk(PtAgent *a, uint32_t t, uint32_t id, uint32_t o, uint8_t out[PTA_CHUNK], uint32_t *n) { (void)a, (void)t, (void)id, (void)o, (void)out, (void)n; return PTA_DENIED; }
int pt_agent_xcommit(PtAgent *a, uint32_t t, uint32_t id, const uint8_t s[32]) { (void)a, (void)t, (void)id, (void)s; return PTA_DENIED; }
int pt_agent_xdone(PtAgent *a, uint32_t t, uint32_t id, uint32_t s, const char *p) { (void)a, (void)t, (void)id, (void)s, (void)p; return PTA_DENIED; }
int pt_agent_export_begin(PtAgent *a, uint32_t t, uint32_t j, uint64_t s) { (void)a, (void)t, (void)j, (void)s; return PTA_DENIED; }
int pt_agent_export_chunk(PtAgent *a, uint32_t t, uint32_t j, uint64_t o, const void *b, unsigned n) { (void)a, (void)t, (void)j, (void)o, (void)b, (void)n; return PTA_DENIED; }
int pt_agent_export_commit(PtAgent *a, uint32_t t, uint32_t j, const uint8_t s[32]) { (void)a, (void)t, (void)j, (void)s; return PTA_DENIED; }
int pt_agent_optics_status(PtAgent *a, uint32_t t, void *b) { (void)a, (void)t, (void)b; return PTA_DENIED; }
int pt_video_enabled(void) { return 0; }
int pt_video_open(const uint8_t *a, uint32_t n, uint32_t w, uint32_t h, uint32_t *s) { (void)a, (void)n, (void)w, (void)h, (void)s; return PTA_DENIED; }
int pt_video_decode(uint32_t s, uint32_t f, const uint8_t *d, uint32_t n) { (void)s, (void)f, (void)d, (void)n; return PTA_DENIED; }
int pt_video_fetch(uint32_t s, uint32_t f, PtVideoWrite w, void *c) { (void)s, (void)f, (void)w, (void)c; return PTA_DENIED; }
int pt_video_drop(uint32_t s, uint32_t f) { (void)s, (void)f; return PTA_DENIED; }
int pt_video_close(uint32_t s) { (void)s; return PTA_DENIED; }

static CPU *c;
static uint32_t note(uint32_t ea, uint32_t n, char line[PTA_CLASSIC_LINE]) {
    c->gpr[0] = PTA_MAGIC, c->gpr[3] = PTA_CLASSIC_TEXT, c->gpr[4] = 1, c->gpr[5] = ea, c->gpr[6] = n;
    translated = 0;
    assert(pt_classic_hypercall(c, PTA_INSN, line));
    return c->gpr[3];
}
int main(void) {
    char line[PTA_CLASSIC_LINE];
    c = calloc(1, sizeof *c);
    uint8_t *ram = malloc(RAM);
    assert(c && ram);
    memset(ram, 'x', RAM);
    c->sys = 2;
    c->preg[0] = (PRegion){0, RAM, ram, 0};
    c->npreg = 1;
    memcpy(ram + 4090, "Ptolemy Tools", 13); /* crosses a page */
    assert(note(4090, 13, line) == PTA_OK && translated == 2 && !strcmp(line, "note: Ptolemy Tools"));
    assert(note(RAM - 4, 4, line) == PTA_OK && translated == 1 && !strcmp(line, "note: xxxx")); /* RAM's last bytes */
    assert(note(RAM - 4, 5, line) == PTA_FAULT);                                               /* one past them */
    for (uint32_t n = 1; n <= 255; n += 127) { /* the top of the address space: every length that ends at 2^32 */
        uint32_t rc = note(0u - n, n, line);
        if (rc != PTA_FAULT || !translated) {
            printf("classic-text-top: FAIL: %u bytes at %08x answered %u after %u translations (expected PTA_FAULT)\n", n,
                   0u - n, rc, translated);
            return 1;
        }
    }
    assert(note(0xffffff80u, 255, line) == PTA_FAULT); /* past the top: refused as before */
    puts("classic-text-top ok");
    return 0;
}
