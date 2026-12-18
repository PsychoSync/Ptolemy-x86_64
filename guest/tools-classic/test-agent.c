/* SPDX-License-Identifier: GPL-2.0-or-later
 * Host test of the agent's logic (agent.c is compiled in here): stand-ins for the Toolbox (memory, a desktop folder
 * in memory, the clipboard, the Process Manager, Apple events, shutdown) and for the engine's side of the protocol
 * as src/agent.c keeps it (one job or one transfer at a time, chunks in order, the hash confirmed before DONE).
 *   cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined test-agent.c -o test-agent && ./test-agent
 * It checks what the code decides, not that Mac OS 9 takes the calls the way the stand-ins do. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define HOST_TEST
typedef unsigned long W;
static unsigned char lowmem[0x400];
typedef struct {
    unsigned int v;
} __attribute__((packed)) Unaligned; /* Ticks is at 0x16a */
#define LOW(address) (((Unaligned *)(lowmem + (address)))->v)
#define AT(symbol) ((unsigned char *)(symbol))
#define TB(name, a, b, c, e, f, g, h) tb_##name((W)(a), (W)(b), (W)(c), (W)(e), (W)(f), (W)(g), (W)(h))
#define STATE state_pointer
#define T(name) static W tb_##name(W a, W b, W c, W e, W f, W g, W h)
#define UNUSED (void)a, (void)b, (void)c, (void)e, (void)f, (void)g, (void)h
#include "tables.h"
static const unsigned int sha_k[64] = {SHA_K};
static const unsigned short mac_roman[128] = {MAC_ROMAN}, mac_cyrillic[128] = {MAC_CYRILLIC};
static const unsigned int file_type_words[] = {FILE_TYPES};
static unsigned char file_types[sizeof file_type_words], stub[28] = {0x48, 0xe7, 0xe0, 0xc0, 0x4e, 0x71, 0x4e, 0xb9, 0, 0, 0, 0, 0x4c, 0xdf, 3, 7, 0x2f, 0x3a, 0, 4, 0x4e, 0x75};
static const unsigned char w_pbpaste[] = "\7pbpaste", w_osascript[] = "\11osascript", w_shutdown[] = "\11shut down",
                           w_restart[] = "\7restart", w_refusal[] = "\21not in Mac OS 9\n\0", w_clipboard[] = "\11clipboard",
                           w_launch[] = "\17/Ptolemy/launch";
struct State;
static struct State *state_pointer;
static unsigned int engine(unsigned int op, unsigned int token, W a, W b, W c, unsigned int *reply);

/* The Toolbox. */
static unsigned allocations, flushes, te_from_scrap, front = 1, ae_fail, ae_sent, ae_class, ae_id, ae_target, ae_mode,
                shut_power, shut_start, full_after = ~0u, no_desktop;
T(NewPtrSysClear) {
    UNUSED;
    allocations++;
    return (W)calloc(1, a);
}
T(DisposePtr) {
    UNUSED;
    allocations--;
    free((void *)a);
    return 0;
}
static struct File {
    unsigned char name[32], finfo[16];
    unsigned type, creator, n, open, exists, rn, ropen, info_set;
    unsigned char *data, *rsrc;
} files[8];
static struct File *find(const unsigned char *name) {
    for (unsigned i = 0; i < 8; i++)
        if (files[i].exists && !memcmp(files[i].name, name, name[0] + 1u))
            return &files[i];
    return NULL;
}
static void be16(unsigned char *p, int v) {
    p[0] = (unsigned char)(v >> 8);
    p[1] = (unsigned char)v;
}
static void be32(unsigned char *p, unsigned v) {
    be16(p, (int)(v >> 16));
    be16(p + 2, (int)v);
}
T(FindFolder) {
    UNUSED;
    assert((int)a == -32768 && b == 0x6465736b && c == 1);
    be16((unsigned char *)e, -7);
    be32((unsigned char *)f, 0x1234);
    return no_desktop ? (W)-35 & 0xffff : 0; /* the high half of an OSErr's register is not the caller's to trust */
}
static unsigned char launched[256], *last_spec;
static unsigned launch_flags, launches;
T(FSMakeFSSpec) {
    UNUSED;
    unsigned char *spec = (unsigned char *)e, *name = (unsigned char *)c;
    if (!a && !b) { /* a full path: /Ptolemy/launch */
        memcpy(spec + 6, name, name[0] + 1u);
        last_spec = spec;
        return memcmp(name + 1, "Macintosh HD:", 13) ? 0xabcd0000 | (unsigned short)-43 : 0xabcd0000;
    }
    assert((int)a == -7 && b == 0x1234 && name[0] && name[0] <= 31);
    be16(spec, -7);
    be32(spec + 2, 0x1234);
    memcpy(spec + 6, name, name[0] + 1u);
    return find(name) ? 0xabcd0000 : 0xabcd0000 | (unsigned short)-43;
}
T(FSpCreate) {
    UNUSED;
    unsigned char *spec = (unsigned char *)a;
    assert((int)e == -1 && !find(spec + 6));
    if (!full_after)
        return (unsigned short)-34;
    for (unsigned i = 0; i < 8; i++)
        if (!files[i].exists) {
            files[i] = (struct File){.type = (unsigned)c, .creator = (unsigned)b, .exists = 1};
            memcpy(files[i].name, spec + 6, spec[6] + 1u);
            return 0;
        }
    return (unsigned short)-33;
}
static unsigned char device[64], cdm[4]; /* a cursor device's record; the trap's code */
static unsigned devices, moves;
static int moved_h, moved_v;
T(GetToolTrapAddress) {
    UNUSED;
    assert(a == 0xAADB && "_CursorDeviceDispatch");
    return (W)cdm;
}
T(CallUniversalProc) { /* the Cursor Device Manager's trap, D0-dispatched Pascal: selector, then the parameters */
    UNUSED;
    assert(a == (W)cdm);
    if (c == 12) { /* CursorDeviceNewDevice */
        assert(b == (8 | 2 << 4 | 3 << 6 | 3 << 8));
        devices++;
        *(W *)e = (W)device;
        return 0xabcd0000; /* noErr in the low half */
    }
    assert(c == 1 && b == (8 | 2 << 4 | 3 << 6 | 3 << 8 | 3 << 10 | 3 << 12) && e == (W)device); /* CursorDeviceMoveTo */
    moves++;
    moved_h = (int)f;
    moved_v = (int)g;
    return 0;
}
T(LaunchApplication) {
    UNUSED;
    unsigned char *pb = (unsigned char *)a, *spec = last_spec; /* the block holds its low 32 bits on this host */
    assert(pb[6] == 0x4c && pb[7] == 0x43 && pb[11] == 32);
    assert((unsigned)(pb[16] << 24 | pb[17] << 16 | pb[18] << 8 | pb[19]) == (unsigned)(W)spec);
    launch_flags = (unsigned)(pb[14] << 8 | pb[15]);
    memcpy(launched, spec + 6, spec[6] + 1u);
    launches++;
    return 0xabcd0000;
}
T(FSpOpenDF) {
    UNUSED;
    struct File *x = find((unsigned char *)a + 6);
    assert(x && !x->open && b == 3);
    x->open = 1;
    be16((unsigned char *)c, 100 + (int)(x - files));
    return 0;
}
T(FSpOpenRF) { /* the resource fork's reference numbers are 200 and up */
    UNUSED;
    struct File *x = find((unsigned char *)a + 6);
    assert(x && !x->ropen && b == 3);
    x->ropen = 1;
    be16((unsigned char *)c, 200 + (int)(x - files));
    return 0;
}
T(FSWrite) {
    UNUSED;
    int rsrc = (int)a >= 200;
    struct File *x = &files[(int)a - (rsrc ? 200 : 100)];
    unsigned n = ((unsigned char *)b)[0] << 24 | ((unsigned char *)b)[1] << 16 | ((unsigned char *)b)[2] << 8 | ((unsigned char *)b)[3];
    assert(rsrc ? x->ropen : x->open);
    if (x->n + x->rn + n > full_after) {
        be32((unsigned char *)b, 0);
        return (unsigned short)-34;
    }
    unsigned char **to = rsrc ? &x->rsrc : &x->data;
    unsigned *len = rsrc ? &x->rn : &x->n;
    *to = realloc(*to, *len + n);
    memcpy(*to + *len, (void *)c, n);
    *len += n;
    return 0;
}
T(FSClose) {
    UNUSED;
    int rsrc = (int)a >= 200;
    struct File *x = &files[(int)a - (rsrc ? 200 : 100)];
    assert(rsrc ? x->ropen : x->open);
    *(rsrc ? &x->ropen : &x->open) = 0;
    return 0;
}
T(FSpDelete) {
    UNUSED;
    struct File *x = find((unsigned char *)a + 6);
    assert(x && !x->open && !x->ropen);
    free(x->data);
    free(x->rsrc);
    memset(x, 0, sizeof *x);
    return 0;
}
T(HSetFInfo) {
    UNUSED;
    struct File *x = find((unsigned char *)c);
    assert((int)a == -7 && b == 0x1234 && x);
    memcpy(x->finfo, (void *)e, 16);
    x->info_set++;
    return 0;
}
T(FlushVol) {
    UNUSED;
    assert(!a && (int)b == -7);
    flushes++;
    return 0;
}
static unsigned char scrap[65536];
static int scrap_n = -102; /* noTypeErr: no text */
static unsigned char style_scrap[256];
static int style_n = -102;
static unsigned scrap_zeroed;
T(ZeroScrap) {
    UNUSED;
    scrap_n = style_n = -102;
    scrap_zeroed++;
    return 0;
}
T(PutScrap) {
    UNUSED;
    assert((b == 0x54455854 || b == 0x7374796c) && front);
    if (b == 0x7374796c) {
        assert(scrap_n >= 0 && a <= sizeof style_scrap && "a style follows its text");
        memcpy(style_scrap, (void *)c, a);
        style_n = (int)a;
        return 0;
    }
    assert(a <= sizeof scrap);
    memcpy(scrap, (void *)c, a);
    scrap_n = (int)a;
    return 0;
}
/* The Script Manager and the Font Manager: a Cyrillic script that is enabled or not, the system's script, fonts
 * 300-399 in the Cyrillic script. */
static int cyrillic_on, system_script, metrics_fail;
T(GetScriptVariable) {
    UNUSED;
    assert(a == 7 && (b == 4 || b == 86));
    return !cyrillic_on ? 0 : b == 4 ? 0xff : (W)(321u << 16 | 10u); /* enabled; application font 321, 10 point */
}
T(GetScriptManagerVariable) {
    UNUSED;
    assert(a == 18);
    return (W)system_script;
}
T(FontToScript) {
    UNUSED;
    return (short)a >= 300 && (short)a < 400 ? 7 : 0;
}
T(FetchFontInfo) {
    UNUSED;
    short *info = (short *)e;
    assert((short)a == 321 && (short)b == 10 && !c);
    if (metrics_fail)
        return (W)-1; /* fontNotDeclared */
    info[0] = 9, info[1] = 3, info[2] = 11, info[3] = 1;
    return 0;
}
T(NewHandleSys) {
    UNUSED;
    unsigned char **handle = calloc(1, sizeof *handle);
    allocations++;
    return (W)handle;
}
T(GetScrap) {
    UNUSED;
    unsigned char **handle = (unsigned char **)a;
    int n = b == 0x7374796c ? style_n : scrap_n;
    assert((b == 0x54455854 || b == 0x7374796c) && front);
    if (n > 0) {
        *handle = malloc((size_t)n);
        memcpy(*handle, b == 0x7374796c ? style_scrap : scrap, (size_t)n);
    }
    return (W)(unsigned)n;
}
T(DisposeHandle) {
    UNUSED;
    free(*(unsigned char **)a);
    free((void *)a);
    allocations--;
    return 0;
}
T(TEFromScrap) {
    UNUSED;
    te_from_scrap++;
    return 0;
}
T(GetFrontProcess) {
    UNUSED;
    memset((void *)a, 0, 8);
    return 0;
}
T(GetCurrentProcess) {
    UNUSED;
    memset((void *)a, 0, 8);
    return 0;
}
T(SameProcess) {
    UNUSED;
    *(unsigned char *)c = (unsigned char)front;
    return 0xffff0000; /* noErr in the low half */
}
T(AECreateDesc) {
    UNUSED;
    assert(a == 0x7369676e && c == 4);
    memcpy(&ae_target, (void *)b, 4);
    allocations++;
    return 0;
}
T(AECreateAppleEvent) {
    UNUSED;
    ae_class = (unsigned)a;
    ae_id = (unsigned)b;
    assert((int)e == -1 && !f);
    allocations++;
    return 0;
}
T(AESend) {
    UNUSED;
    ae_mode = (unsigned)c;
    assert(!e && (int)f == -1 && !g && !h);
    if (ae_fail)
        return (unsigned short)-903;
    ae_sent++;
    return 0;
}
T(AEDisposeDesc) {
    UNUSED;
    allocations--;
    return 0;
}
T(ShutDwnPower) {
    UNUSED;
    shut_power++;
    return 0;
}
T(ShutDwnStart) {
    UNUSED;
    shut_start++;
    return 0;
}
static unsigned clock_sets;
T(SetDateTime) {
    UNUSED;
    LOW(0x20c) = (unsigned)a; /* Time */
    clock_sets++;
    return 0;
}

#include "agent.c"
#define from_roman(d, in, n, out) ((void)(d), from_mac(mac_roman, in, n, out))

/* The engine: src/agent.c's rules for one guest. */
static struct {
    unsigned old, present, token, hellos, checks, calls, time;
    unsigned places, nowhere; /* PROBE's r7 says it places the cursor; POINTER answers PTA_AGAIN */
    int h, v; /* where the Mac's pointer is */
    /* a job */
    unsigned char request[4096], output[1 << 20];
    unsigned job, request_n, delivered, output_n, finished, status;
    /* a transfer */
    unsigned char *data, sha[32], name[256], path[PTA_PATH_MAX];
    unsigned x, kind, size, name_n, begun, served, committed, done, done_status, cancel, corrupt;
} E = {.present = 1, .time = 3000000000u};
static unsigned int engine(unsigned int op, unsigned int token, W a, W b, W c, unsigned int *r) {
    LOW(TICKS) += 1; /* a call takes a tick here, so the agent's time limit is seen at work */
    r[0] = token, r[1] = (unsigned)a, r[2] = (unsigned)b, r[3] = (unsigned)c; /* registers the engine leaves alone */
    if (op == PTA_VIDEO_PROBE) { /* every engine answers this one */
        r[0] = 1;
        r[1] = 0;
        if (!E.old)
            r[2] = PTA_PROBE_TOOLS | E.present;
        if (E.places)
            r[3] = PTA_PROBE_POINTER;
        return PTA_OK;
    }
    assert(!E.old && "a call an engine of before does not know is an illegal instruction in Mac OS 9");
    if (op == PTA_CLASSIC_POINTER) {
        assert(E.places && "asked only of an engine that said it places the cursor");
        if (E.nowhere)
            return PTA_AGAIN;
        r[0] = (unsigned)E.h;
        r[1] = (unsigned)E.v;
        return PTA_OK;
    }
    if (op == PTA_CLASSIC_HOST) {
        r[0] = E.time;
        return PTA_OK;
    }
    assert(E.present && "so is an agent call to an engine without an agent");
    E.calls++;
    if (op == PTA_HELLO) {
        assert(a == PTA_VERSION && b == PTA_CAP_FORKS && "it takes files with their forks");
        E.hellos++;
        if (E.token)
            return PTA_BUSY;
        r[0] = E.token = 0x51ab0000 + E.hellos;
        r[1] = PTA_VERSION;
        return PTA_OK;
    }
    if (!token || token != E.token)
        return PTA_DENIED;
    switch (op) {
    case PTA_CHECK:
        E.checks++;
        return PTA_DENIED;
    case PTA_POLL:
        assert(b == PTA_CHUNK);
        if (!E.job || E.delivered)
            return PTA_AGAIN;
        memcpy((void *)a, E.request, E.request_n);
        r[0] = E.job;
        r[1] = E.request_n;
        r[2] = 30000;
        E.delivered = 1;
        return PTA_OK;
    case PTA_OUTPUT:
        if (a != E.job || E.finished)
            return PTA_DENIED;
        assert(c && c <= 65536 && E.output_n + c <= sizeof E.output);
        memcpy(E.output + E.output_n, (void *)b, c);
        E.output_n += (unsigned)c;
        return PTA_OK;
    case PTA_FINISH:
        if (a != E.job || E.finished)
            return PTA_DENIED;
        E.finished = 1;
        E.status = (unsigned)b;
        return PTA_OK;
    case PTA_XBEGIN: {
        unsigned char *head = (unsigned char *)a;
        if (!E.x || E.begun)
            return PTA_AGAIN;
        memset(head, 0, PTA_XHEAD);
        be32(head + 4, E.size);
        memcpy(head + 8, E.sha, 32);
        be32(head + 40, E.kind);
        be32(head + 44, E.name_n);
        memcpy(head + 48, E.name, E.name_n);
        E.begun = 1;
        r[0] = E.x;
        return PTA_OK;
    }
    case PTA_XCHUNK: {
        unsigned n = E.size - (unsigned)b < PTA_CHUNK ? E.size - (unsigned)b : PTA_CHUNK;
        if (a != E.x || !E.begun || E.done)
            return PTA_DENIED;
        if (E.cancel)
            return PTA_CANCELLED;
        if (b != E.served || !n)
            return PTA_INVALID; /* the agent reads in order, once */
        memcpy((void *)c, E.data + b, n);
        if (E.corrupt && b <= E.corrupt && E.corrupt < b + n)
            ((unsigned char *)c)[E.corrupt - b] ^= 1;
        E.served += n;
        r[0] = n;
        return PTA_OK;
    }
    case PTA_XCOMMIT:
        if (a != E.x || E.served != E.size || memcmp((void *)b, E.sha, 32))
            return PTA_INVALID;
        E.committed = 1;
        return PTA_OK;
    case PTA_XDONE:
        if (a != E.x || E.done)
            return PTA_DENIED;
        assert(memchr((void *)c, 0, PTA_PATH_MAX));
        E.done = 1;
        E.done_status = (unsigned)b;
        strcpy((char *)E.path, (char *)c);
        return PTA_OK;
    }
    assert(!"an operation the agent has no business with");
    return PTA_INVALID;
}
static unsigned char *d = NULL; /* the data section: not used on the host */
static void events(unsigned n) {
    for (unsigned i = 0; i < n; i++) {
        LOW(TICKS) += 10;
        agent_event(d);
    }
}
static void digest(const unsigned char *p, unsigned n, unsigned char out[32]) {
    Sha s;
    sha_init(&s);
    sha_update(d, &s, p, n);
    sha_final(d, &s, out);
}
static void send(unsigned kind, const char *name, const unsigned char *data, unsigned n) {
    static unsigned id = 40;
    free(E.data);
    E.data = malloc(n ? n : 1);
    memcpy(E.data, data, n);
    digest(data, n, E.sha);
    E.x = ++id;
    E.kind = kind;
    E.size = n;
    E.name_n = (unsigned)strlen(name);
    memcpy(E.name, name, E.name_n);
    E.begun = E.served = E.committed = E.done = E.done_status = E.cancel = E.corrupt = 0;
    E.path[0] = 0;
}
static void ask(unsigned argc, ...) {
    static unsigned id = 7;
    __builtin_va_list ap;
    unsigned char *p = E.request;
    be32(p, argc);
    p += 4;
    __builtin_va_start(ap, argc);
    for (unsigned i = 0; i < argc; i++) {
        const char *s = __builtin_va_arg(ap, const char *);
        be32(p, (unsigned)strlen(s));
        memcpy(p + 4, s, strlen(s));
        p += 4 + strlen(s);
    }
    __builtin_va_end(ap);
    E.request_n = (unsigned)(p - E.request);
    E.job = ++id;
    E.delivered = E.finished = E.output_n = 0;
    E.status = 999;
}
static void hex(const unsigned char *p, char out[65]) {
    for (unsigned i = 0; i < 32; i++)
        sprintf(out + 2 * i, "%02x", p[i]);
}
static const char *named(const char *in, unsigned try) {
    static char out[64];
    unsigned char p[32];
    file_name(d, (const unsigned char *)in, (unsigned)strlen(in), try, p);
    memcpy(out, p + 1, p[0]);
    out[p[0]] = 0;
    return out;
}

int main(void) {
    unsigned char sum[32], buffer[1024], *big;
    char text[65];
    unsigned i, n;
    for (i = 0; i < sizeof file_types; i += 4)
        be32(file_types + i, file_type_words[i / 4]);

    /* SHA-256: the standard's examples, and a million of 'a' in pieces of 1000 */
    digest((const unsigned char *)"abc", 3, sum);
    hex(sum, text);
    assert(!strcmp(text, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    digest((const unsigned char *)"", 0, sum);
    hex(sum, text);
    assert(!strcmp(text, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    digest((const unsigned char *)"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 56, sum);
    hex(sum, text);
    assert(!strcmp(text, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));
    {
        Sha s;
        memset(buffer, 'a', 1000);
        sha_init(&s);
        for (i = 0; i < 1000; i++)
            sha_update(d, &s, buffer, 1000);
        sha_final(d, &s, sum);
        hex(sum, text);
        assert(!strcmp(text, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
    }

    /* text: every Mac OS Roman byte survives the way out and back; what Mac OS Roman has not becomes '?' */
    {
        unsigned char all[256], utf[768], back[768];
        for (i = 0; i < 256; i++)
            all[i] = (unsigned char)(i == '\n' ? ' ' : i);
        n = from_roman(d, all, 256, utf);
        assert(to_roman(d, utf, n, back, 1) == 256 && !memcmp(all, back, 256));
        n = to_roman(d, (const unsigned char *)"caf\xc3\xa9 \xe2\x80\x93 \xe2\x82\xac\n\xd0\x9f\xf0\x9f\x98\x80!", 22, back, 1);
        assert(n == 13 && !memcmp(back, "caf\x8e \xd0 \xdb\r?" "?" "!", 13));
        assert(to_roman(d, (const unsigned char *)"a\nb", 3, back, 0) == 3 && back[1] == '\n');
        n = from_roman(d, (const unsigned char *)"\xa5 one\rtwo \xf0", 11, utf);
        assert(n == 15 && !memcmp(utf, "\xe2\x80\xa2 one\ntwo \xef\xa3\xbf", 15));
    }
    /* file names: 31 characters, the extension kept, a number before it, no colon */
    assert(!strcmp(named("notes.txt", 1), "notes.txt") && !strcmp(named("notes.txt", 2), "notes 2.txt"));
    assert(!strcmp(named("a:b", 1), "a-b") && !strcmp(named("noext", 12), "noext 12"));
    assert(!strcmp(named("The Quick Brown Fox Jumps Over The Lazy Dog.sit", 1), "The Quick Brown Fox Jumps O.sit"));
    assert(!strcmp(named("The Quick Brown Fox Jumps Over The Lazy Dog.sit", 345), "The Quick Brown Fox Jum 345.sit"));
    assert(!strcmp(named("archive.tar.gz", 1), "archive.tar.gz") && !strcmp(named(".hidden", 2), ".hidden 2"));
    assert(!strcmp(named("r\xc3\xa9sum\xc3\xa9.pdf", 1), "r\x8esum\x8e.pdf"));
    assert(strlen(named("0123456789012345678901234567890123456789.toolongext", 3)) == 31);

    /* an engine of before this agent: asked the video probe and nothing else, ever */
    E.old = 1;
    LOW(TIME) = E.time - 100;
    LOW(JGNEFILTER) = 0x00123456;
    agent_init(d);
    events(20);
    LOW(TICKS) += CLOCK;
    events(20);
    agent_tick(d);
    assert(state_pointer && LOW(TIME) == E.time - 100 && !state_pointer->agent);
    /* an engine without a socket for the agent: the clock is set, the agent's calls are not made */
    E.old = E.present = 0;
    LOW(TICKS) += PROBE;
    events(1);
    assert(LOW(TIME) == E.time && clock_sets == 1 && "the clock is the host's");
    assert(LOW(JGNEFILTER) == (unsigned)(W)stub && !memcmp(stub + 16, "\x2f\x3a\0\4\x4e\x75\0\x12\x34\x56", 10));
    events(50);
    agent_tick(d);
    assert(!E.calls);
    /* the engine gets its socket (a window opens): registered by the next look at the clock */
    E.present = 1;
    LOW(TICKS) += PROBE;
    LOW(TIME) = E.time + 1; /* a second apart is left alone */
    events(3);
    assert(E.hellos == 1 && state_pointer->token == E.token && LOW(TIME) == E.time + 1 && clock_sets == 1);
    agent_tick(d);
    assert(E.checks == 1);

    /* a file: 200000 bytes onto the desktop, type and creator by the extension, then the same name again */
    big = malloc(200000);
    for (i = 0; i < 200000; i++)
        big[i] = (unsigned char)(i * 7 + (i >> 9));
    send(0, "Notes.TXT", big, 200000);
    events(1);
    assert(E.begun && !E.done && E.served && E.served < 200000 && "a step, not the whole file, in one event");
    events(20);
    assert(E.committed && E.done && !E.done_status && !strcmp((char *)E.path, "Desktop:Notes.TXT"));
    assert(files[0].exists && !files[0].open && files[0].n == 200000 && !memcmp(files[0].data, big, 200000));
    assert(files[0].type == 0x54455854 && files[0].creator == 0x74747874 && flushes == 1);
    send(0, "Notes.TXT", big, 70000);
    events(20);
    assert(!E.done_status && !strcmp((char *)E.path, "Desktop:Notes 2.TXT") && files[1].n == 70000);
    send(0, "\xd0\x9f\xd1\x80\xd0\xb8.bin", big, 1); /* a name Mac OS Roman has not; one byte */
    events(20);
    assert(!E.done_status && !strcmp((char *)E.path, "Desktop:???.bin") && files[2].n == 1 && files[2].type == 0x42494e41);
    send(0, "unknown.xyz", big, 0); /* empty, no known extension */
    events(20);
    assert(!E.done_status && files[3].exists && !files[3].n && files[3].type == 0x3f3f3f3f);
    /* what goes wrong leaves no file: a byte changed on the way, the disk full, cancelled, no desktop */
    send(0, "bad.sit", big, 150000);
    E.corrupt = 140000;
    events(20);
    assert(E.done && E.done_status == 7 && !E.committed && !find((const unsigned char *)"\7bad.sit"));
    send(0, "full.sit", big, 150000);
    full_after = 100000;
    events(20);
    assert(E.done_status == 5 && !find((const unsigned char *)"\10full.sit"));
    full_after = 0;
    send(0, "full.sit", big, 10);
    events(20);
    assert(E.done_status == 5);
    full_after = ~0u;
    send(0, "gone.sit", big, 150000);
    events(1);
    E.cancel = 1;
    events(20);
    assert(E.done_status == 3 && !find((const unsigned char *)"\10gone.sit"));
    no_desktop = 1;
    send(0, "nowhere", big, 10);
    events(20);
    assert(E.done_status == 8);
    no_desktop = 0;
    send(3, "kind", big, 10);
    events(20);
    assert(E.done_status == 2 && "a kind of transfer this agent does not know");
    for (i = 0; i < 4; i++)
        assert(files[i].exists && !files[i].open);
    assert(!files[4].exists && state_pointer->phase == IDLE);

    /* a file with its forks (PTA_XFORKS): Finder information, a resource fork of 100000 bytes, a data fork of 50000,
     * so the head and both borders between the parts fall inside chunks. An application: type, creator, bundle bit */
    {
        static unsigned char stream[36 + 100000 + 50000];
        struct File *x;
        memcpy(stream, "APPLTEST\x20\0", 10);
        memset(stream + 16, 0xee, 12); /* FXInfo: not a classic Mac OS call's business here */
        be32(stream + 32, 100000);
        for (i = 0; i < 150000; i++)
            stream[36 + i] = (unsigned char)(i * 13 + (i >> 7) + (i >= 100000 ? 99 : 0));
        send(2, "Game", stream, sizeof stream);
        events(20);
        x = find((const unsigned char *)"\4Game");
        assert(!E.done_status && !strcmp((char *)E.path, "Desktop:Game") && x && !x->open && !x->ropen);
        assert(x->rn == 100000 && !memcmp(x->rsrc, stream + 36, 100000) && "the resource fork, to the byte");
        assert(x->n == 50000 && !memcmp(x->data, stream + 36 + 100000, 50000) && "the data fork, to the byte");
        assert(x->type == 0x4150504c && x->creator == 0x54455354 && x->info_set == 1);
        assert(!memcmp(x->finfo, "APPLTEST\x20\0\0\0\0\0\0\0", 16) && "type, creator and the Finder's flags");
        /* no type in the Finder information: by the extension, as a plain file; the flags are kept */
        memcpy(stream, "\0\0\0\0\0\0\0\0\x04\0", 10);
        be32(stream + 32, 7);
        send(2, "tool.sit", stream, 36 + 7 + 5);
        events(20);
        x = find((const unsigned char *)"\10tool.sit");
        assert(!E.done_status && x && x->rn == 7 && x->n == 5 && !memcmp(x->data, stream + 43, 5));
        assert(x->type == 0x53495444 && !memcmp(x->finfo, "SITDSIT!\x04\0", 10));
        /* Finder information alone: an empty file of that type, no resource fork opened */
        memcpy(stream, "TEXTttxt\0\0", 10);
        be32(stream + 32, 0);
        send(2, "empty note", stream, 36);
        events(20);
        x = find((const unsigned char *)"\12empty note");
        assert(!E.done_status && x && !x->n && !x->rn && !x->rsrc && x->type == 0x54455854 && x->info_set == 1);
        /* the disk fills inside the resource fork: nothing is left; a stream shorter than its head is refused */
        memcpy(stream, "APPLTEST\x20\0", 10);
        be32(stream + 32, 100000);
        full_after = 80000;
        send(2, "Lost", stream, sizeof stream);
        events(20);
        assert(E.done_status == 5 && !find((const unsigned char *)"\4Lost"));
        full_after = ~0u;
        send(2, "short", stream, 10);
        events(20);
        assert(E.done_status == 2 && !find((const unsigned char *)"\5short"));
        for (i = 4; i < 7; i++) { /* the three kept: out of the way of what follows */
            free(files[i].data);
            free(files[i].rsrc);
            memset(&files[i], 0, sizeof files[i]);
        }
        assert(state_pointer->phase == IDLE);
    }

    /* text for the clipboard waits for the front application, then is there in Mac OS Roman with returns */
    front = 0;
    send(1, "clipboard", (const unsigned char *)"na\xc3\xafve\nline 2", 13);
    events(20);
    assert(E.committed && !E.done && scrap_n == -102);
    front = 1;
    events(1);
    assert(E.done && !E.done_status && !strcmp((char *)E.path, "clipboard"));
    assert(scrap_n == 12 && !memcmp(scrap, "na\x95ve\rline 2", 12) && te_from_scrap == 1 && scrap_zeroed == 1);
    /* and back: the engine's pbpaste request gets the clipboard's text in UTF-8 */
    ask(3, "/bin/sh", "-c", "LANG=en_US.UTF-8 exec /usr/bin/pbpaste");
    front = 0;
    events(5);
    assert(E.delivered && !E.finished);
    front = 1;
    events(1);
    assert(E.finished && !E.status && E.output_n == 13 && !memcmp(E.output, "na\xc3\xafve\nline 2", 13));
    scrap_n = -102; /* nothing on the clipboard: empty output, no error */
    ask(3, "/bin/sh", "-c", "exec /usr/bin/pbpaste");
    events(5);
    assert(E.finished && !E.status && !E.output_n);
    memset(scrap, 0xa5, 4096); /* 4096 bullets: three bytes each */
    scrap_n = 4096;
    ask(3, "/bin/sh", "-c", "exec /usr/bin/pbpaste");
    events(5);
    assert(E.finished && E.output_n == 3 * 4096 && !memcmp(E.output + 3 * 4095, "\xe2\x80\xa2", 3));
    { /* 60000 characters: more than one piece of output, in order */
        static unsigned char whole[180000];
        for (i = 0; i < 60000; i++)
            scrap[i] = (unsigned char)(32 + i % 211 + (i >> 8) % 13);
        scrap_n = 60000;
        n = from_roman(d, scrap, 60000, whole);
        ask(3, "/bin/sh", "-c", "exec /usr/bin/pbpaste");
        events(5);
        assert(E.finished && !E.status && E.output_n == n && !memcmp(E.output, whole, n));
    }

    /* Cyrillic: every Mac OS Cyrillic byte survives the way out and back */
    {
        unsigned char all[256], utf[768], back[768];
        unsigned missing = 0;
        for (i = 0; i < 256; i++)
            all[i] = (unsigned char)(i == '\r' ? '\n' : i);
        n = from_mac(mac_cyrillic, all, 256, utf);
        assert(to_mac(mac_cyrillic, utf, n, back, 0, &missing) == 256 && !missing && !memcmp(all, back, 256));
        assert(from_mac(mac_cyrillic, (const unsigned char *)"\x8f\xe0\xa2\xb6\xdd\xde\xdf\xff", 8, utf) == 17 &&
               !memcmp(utf, "\xd0\x9f\xd0\xb0\xd2\x90\xd2\x91\xd0\x81\xd1\x91\xd1\x8f\xe2\x82\xac", 17));
    }
    /* Russian text without the Cyrillic script: Mac OS Roman, '?' for each letter, no style */
    cyrillic_on = 0;
    send(1, "clipboard", (const unsigned char *)"\xd0\x9f\xd1\x80\xd0\xb8\xd0\xb2\xd0\xb5\xd1\x82\n", 13);
    events(20);
    assert(E.done && !E.done_status && scrap_n == 7 && !memcmp(scrap, "??????\r", 7) && style_n == -102);
    /* with a Cyrillic Language Kit on a Roman system: Mac OS Cyrillic and a style in the script's font */
    cyrillic_on = 1;
    send(1, "clipboard", (const unsigned char *)"\xd0\x9f\xd1\x80\xd0\xb8\xd0\xb2\xd0\xb5\xd1\x82, caf\xc3\xa9\n", 20);
    events(20);
    assert(E.done && !E.done_status && scrap_n == 13 && !memcmp(scrap, "\x8f\xf0\xe8\xe2\xe5\xf2, caf?\r", 13));
    assert(style_n == 22 && !memcmp(style_scrap, "\0\1" "\0\0\0\0" "\0\x0d" "\0\x09" "\x01\x41" "\0\0" "\0\x0a" "\0\0\0\0\0\0", 22));
    /* and back, both ways of reading: a run in a Cyrillic font, then one in a Roman font */
    memcpy(scrap, "\x8f\xf0\xe8\xe2\xe5\xf2 caf\x8e", 11);
    scrap_n = 11;
    memset(style_scrap, 0, sizeof style_scrap);
    style_scrap[1] = 2; /* two runs */
    style_scrap[2 + 8] = 321 >> 8, style_scrap[2 + 9] = 321 & 255; /* run 0 at 0: font 321 (Cyrillic) */
    style_scrap[22 + 3] = 7, style_scrap[22 + 9] = 3; /* run 1 at 7: font 3 (Roman) */
    style_n = 42;
    ask(3, "/bin/sh", "-c", "exec /usr/bin/pbpaste");
    events(5);
    assert(E.finished && !E.status && E.output_n == 18 &&
           !memcmp(E.output, "\xd0\x9f\xd1\x80\xd0\xb8\xd0\xb2\xd0\xb5\xd1\x82 caf\xc3\xa9", 18));
    style_scrap[1] = 9; /* a style shorter than its count: none; the Roman system's encoding */
    ask(3, "/bin/sh", "-c", "exec /usr/bin/pbpaste");
    events(5);
    assert(E.finished && E.output_n == 20 && !memcmp(E.output, "\xc3\xa8\xef\xa3\xbf\xc3\x8b\xe2", 8));
    /* a Cyrillic system: its text needs no style, and text without one is read as Mac OS Cyrillic */
    system_script = 7;
    send(1, "clipboard", (const unsigned char *)"\xd0\x81\xd0\xbb\xd0\xba\xd0\xb0", 8);
    events(20);
    assert(E.done && scrap_n == 4 && !memcmp(scrap, "\xdd\xeb\xea\xe0", 4) && style_n == -102);
    ask(3, "/bin/sh", "-c", "exec /usr/bin/pbpaste");
    events(5);
    assert(E.finished && E.output_n == 8 && !memcmp(E.output, "\xd0\x81\xd0\xbb\xd0\xba\xd0\xb0", 8));
    /* no metrics for the font: three quarters of the size above the line */
    system_script = 0, metrics_fail = 1;
    send(1, "clipboard", (const unsigned char *)"\xd1\x8f", 2);
    events(20);
    assert(E.done && scrap_n == 1 && scrap[0] == 0xdf && style_n == 22 && style_scrap[7] == 10 && style_scrap[9] == 7);
    cyrillic_on = 0, metrics_fail = 0;

    /* Shut Down and Restart: the Finder is asked; a command that is none of the three is refused */
    ask(3, "/usr/bin/osascript", "-e", "tell application \"System Events\" to shut down");
    events(3);
    assert(E.finished && !E.status && ae_sent == 1 && ae_class == 0x666e6472 && ae_id == 0x73687574 && ae_mode == 0x21);
    assert(!memcmp(&ae_target, "MACS", 4) && !shut_power && !state_pointer->power);
    ask(3, "/usr/bin/osascript", "-e", "tell application \"System Events\" to restart");
    events(3);
    assert(E.finished && !E.status && ae_sent == 2 && ae_id == 0x72657374);
    ask(2, "/bin/echo", "shut down"); /* the words alone are not the command */
    events(3);
    assert(E.finished && E.status == 127 && ae_sent == 2 && E.output_n == 17 && !memcmp(E.output, "not in Mac OS 9\n", 16));
    /* no application can send the event: after ten seconds the system is told directly, once */
    ae_fail = 1;
    ask(3, "/usr/bin/osascript", "-e", "tell application \"System Events\" to shut down");
    events(30);
    assert(E.finished && !E.status && !shut_power && state_pointer->power == 1);
    events(40);
    assert(shut_power == 1 && !shut_start && !state_pointer->power);
    ask(3, "/usr/bin/osascript", "-e", "tell application \"System Events\" to restart");
    events(80);
    assert(shut_power == 1 && shut_start == 1);
    ae_fail = 0;

    /* launch: the full path in Mac OS Roman ("\xe2\x84\xa2" is 0xaa), started beside the Finder; no such file: 43 */
    ask(2, "/Ptolemy/launch", "Macintosh HD:Bugdom \xe2\x84\xa2 Demo:Bugdom");
    events(3);
    assert(E.finished && !E.status && launches == 1 && launch_flags == 0x4800);
    assert(launched[0] == 33 && !memcmp(launched + 1, "Macintosh HD:Bugdom \xaa Demo:Bugdom", 33));
    ask(2, "/Ptolemy/launch", "Nowhere:App");
    events(3);
    assert(E.finished && E.status == 43 && launches == 1);
    /* a new engine process does not know the token: registered again */
    E.token = 0;
    events(3);
    assert(E.hellos == 2 && state_pointer->token == E.token && E.token);
    /* the clock: the Mac slept for an hour */
    LOW(TICKS) += CLOCK;
    events(1); /* a look at the clock now: the next one is a minute away */
    E.time += 3600;
    LOW(TICKS) += CLOCK - 100;
    events(1);
    assert(LOW(TIME) == E.time - 3599 && clock_sets == 1 && "a minute between looks while the agent is registered");
    LOW(TICKS) += 100;
    events(1);
    assert(LOW(TIME) == E.time && clock_sets == 2);

    for (i = 0; i < 8; i++)
        free(files[i].data);
    free(big);
    free(E.data);
    assert(allocations == 1 && "the state is all that stays allocated");
    free(state_pointer);
    LOW(JGNEFILTER) = 0; /* no filter before ours: ours returns instead of jumping on */
    assert(!agent_init(d) && !devices && "no cursor device of ours from an engine that does not place the cursor");
    assert(stub[16] == 0x4e && stub[17] == 0x75);
    assert(!agent_pointer(d) && !moves);
    free(state_pointer);
    /* an engine that places the cursor (PTA_PROBE_POINTER): a cursor device, and the cursor moved where the engine has
     * the Mac's pointer each time that changes - not when it stays, not when the engine has nowhere to go */
    E.places = 1;
    E.h = 300, E.v = 200;
    assert(agent_init(d) == 1 && devices == 1 && state_pointer->pointer == (W)device);
    assert(agent_pointer(d) == 1 && moves == 1 && moved_h == 300 && moved_v == 200);
    assert(agent_pointer(d) == 1 && moves == 1);
    E.h = 301;
    assert(agent_pointer(d) == 1 && moves == 2 && moved_h == 301 && moved_v == 200);
    E.nowhere = 1;
    E.h = 900;
    assert(agent_pointer(d) == 1 && moves == 2);
    E.nowhere = 0;
    E.v = -5; /* the second screen can be above the first: global coordinates are signed */
    assert(agent_pointer(d) == 1 && moves == 3 && moved_h == 900 && moved_v == -5);
    free(state_pointer);
    puts("PASS");
    return 0;
}
