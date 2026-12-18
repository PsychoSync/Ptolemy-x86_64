/* SPDX-License-Identifier: GPL-2.0-or-later
 * Ptolemy Tools Classic, the agent: what Ptolemy Agent does in Mac OS X (guest/agent), for Mac OS 9, over the same
 * calls to the engine (include/pt_agent.h). It registers, answers the engine's status request by polling, takes a
 * file onto the desktop and text onto the clipboard, gives the clipboard's text, asks the Finder to shut down or
 * restart, and sets the clock by the host's.
 *
 * Mac OS 9 has no processes of its own for this, so the work is done in two places tools.S enters:
 *   agent_event  from the system's event filter (jGNEFilter), in the context of whatever application asked for an
 *                event: the Toolbox may be called here. Work is done in steps of a few ticks, so no application
 *                waits long for its event;
 *   agent_tick   from the Time Manager task, once a second at interrupt time: only a call to the engine that keeps
 *                the registration alive while no application asks for events;
 *   agent_pointer from a second one, once a 60 Hz frame at interrupt time when the engine places the cursor: the cursor to
 *                where the Mac's pointer is, through a cursor device of this extension's own.
 * There are no commands to run: of the engine's command requests it knows the three the window sends (pbpaste, and
 * osascript with "shut down" or "restart") by those words, and answers any other with exit status 127.
 *
 * Built as tools.S's other half: SVR4 C without globals or literals. d is the fragment's data section (r2); what the
 * code needs from it is reached by tools.S's labels, whose addresses are their offsets (the data is linked at 0).
 * test-agent.c compiles this file on the host against stand-ins of the Toolbox and the engine. */
#include "tables.h"
typedef unsigned int u32;
typedef unsigned short u16;
typedef unsigned char u8;
typedef unsigned long W; /* a machine word: an address or a number, as a Toolbox call takes them */

enum { /* include/pt_agent.h */
    PTA_OK,
    PTA_AGAIN,
    PTA_BUSY,
    PTA_INVALID,
    PTA_FAULT,
    PTA_DENIED,
    PTA_CANCELLED,
    PTA_HELLO = 0,
    PTA_POLL,
    PTA_OUTPUT,
    PTA_FINISH,
    PTA_CHECK,
    PTA_BYE,
    PTA_XBEGIN,
    PTA_XCHUNK,
    PTA_XCOMMIT,
    PTA_XDONE,
    PTA_VIDEO_PROBE = 32,
    PTA_CLASSIC_HOST = 67,
    PTA_CLASSIC_POINTER = 68,
    PTA_PROBE_TOOLS = 0x50544300,
    PTA_PROBE_POINTER = 0x50544350, /* PROBE's r7: the engine takes PTA_CLASSIC_POINTER */
    PTA_VERSION = 3,
    PTA_CHUNK = 65536,
    PTA_XHEAD = 8 + 32 + 4 + 4 + 255,
    PTA_PATH_MAX = 1024,
    PTA_CLIP_MAX = 1024 * 1024,
    PTA_XFILE = 0,
    PTA_XCLIPBOARD = 1,
    PTA_XFORKS = 2, /* a file with its forks: Finder information, the resource fork's length and bytes, the data fork */
    PTA_FORKS_HEAD = 36,
    PTA_CAP_FORKS = 8
};
/* The Cursor Device Manager through its trap: 68k code, reached with CallUniversalProc as Apple's glue does (InterfaceLib
 * does not export these names: an extension that imports them is refused, "Code Fragment could not be prepared", b6-125p).
 * D0-dispatched Pascal (8), an OSErr (2 << 4), a four-byte selector (3 << 6), four-byte parameters from 3 << 8 on. */
enum {
    CURSOR_DEVICE_DISPATCH = 0xAADB,
    CDM_NEW_DEVICE = 12, /* CursorDeviceNewDevice(CursorDevicePtr *) */
    CDM_NEW_DEVICE_INFO = 8 | 2 << 4 | 3 << 6 | 3 << 8,
    CDM_MOVE_TO = 1, /* CursorDeviceMoveTo(CursorDevicePtr, long absX, long absY) */
    CDM_MOVE_TO_INFO = 8 | 2 << 4 | 3 << 6 | 3 << 8 | 3 << 10 | 3 << 12
};
enum { /* low memory */
    TICKS = 0x16a,
    TIME = 0x20c,
    JGNEFILTER = 0x29a
};
enum {
    IDLE,
    RECEIVING, /* a file or clipboard text is coming, chunk by chunk */
    PUBLISHING, /* received and confirmed: clipboard text waits for the front application */
    COPYING /* the engine asked for the clipboard's text: waits for the front application */
};
enum {
    STEP = 4, /* ticks of work in one event */
    POLL = 6, /* ticks between polls */
    CLOCK = 3600, /* ticks between looks at the host's clock */
    PROBE = 300, /* and between looks for an agent in the engine while it has none */
    PATIENCE = 600 /* ticks the Finder has to take the shut down request before the system is told directly */
};

#ifndef HOST_TEST
W call_tv(W tv, W a, W b, W c, W e, W f, W g, W h);
u32 engine(u32 op, u32 token, W a, W b, W c, u32 *reply);
extern char state[], stub[], sha_k[], mac_roman[], mac_cyrillic[], file_types[];
extern char w_pbpaste[], w_osascript[], w_shutdown[], w_restart[], w_refusal[], w_clipboard[], w_launch[]; /* Pascal strings */
extern char imp_NewPtrSysClear[], imp_DisposePtr[], imp_NewHandleSys[], imp_DisposeHandle[], imp_FindFolder[],
        imp_FSMakeFSSpec[], imp_FSpCreate[], imp_FSpOpenDF[], imp_FSWrite[], imp_FSClose[], imp_FSpDelete[],
        imp_FlushVol[], imp_ZeroScrap[], imp_PutScrap[], imp_GetScrap[], imp_TEFromScrap[], imp_GetFrontProcess[],
        imp_GetCurrentProcess[], imp_SameProcess[], imp_AECreateDesc[], imp_AECreateAppleEvent[], imp_AESend[],
        imp_AEDisposeDesc[], imp_ShutDwnPower[], imp_ShutDwnStart[], imp_SetDateTime[], imp_GetScriptVariable[],
        imp_GetScriptManagerVariable[], imp_FontToScript[], imp_FetchFontInfo[], imp_FSpOpenRF[], imp_HSetFInfo[],
        imp_LaunchApplication[], imp_GetToolTrapAddress[], imp_CallUniversalProc[];
#define AT(symbol) (d + (u32)(symbol))
#define TB(name, a, b, c, e, f, g, h) \
    call_tv(*(u32 *)AT(imp_##name), (W)(a), (W)(b), (W)(c), (W)(e), (W)(f), (W)(g), (W)(h))
#define LOW(address) (*(volatile u32 *)(address))
#define STATE (*(State **)AT(state))
#endif
#define ERR(name, a, b, c, e, f, g, h) ((short)TB(name, a, b, c, e, f, g, h)) /* an OSErr is 16 bits of the result */

typedef struct {
    u32 h[8], n; /* n: bytes taken */
    u8 block[64];
} Sha;
typedef struct State {
    u32 agent; /* the engine takes the agent's calls (it knows this agent and has a socket for the window) */
    u32 places; /* the engine places the cursor (PROBE's r7) */
    W cdm; /* _CursorDeviceDispatch: the Cursor Device Manager's trap */
    W pointer; /* this extension's cursor device (CursorDeviceNewDevice), 0 none */
    u32 h, v; /* where it put the cursor last */
    u32 token; /* 0: not registered */
    u32 busy; /* inside agent_event */
    u32 next, clock; /* Ticks of the next poll and of the next look at the host's clock */
    u32 phase;
    u32 id, kind, size, off; /* the transfer, or the job in COPYING */
    Sha sha;
    u32 ref; /* the open file's reference number + 1; 0 none */
    u32 rref; /* PTA_XFORKS: its resource fork's, + 1 */
    u32 fork; /* PTA_XFORKS: where the data fork starts in the stream */
    u8 finfo[16]; /* PTA_XFORKS: the file's FInfo (type, creator, flags) */
    u8 spec[70]; /* its FSSpec: vRefNum, parID, name */
    u8 *text; /* clipboard text being received (size bytes) */
    u32 power, power_at; /* 1 shut down, 2 restart: asked for at Ticks power_at */
    u8 head[PTA_XHEAD + 1];
    u8 path[PTA_PATH_MAX];
    u8 buf[PTA_CHUNK];
} State;

static u32 get32(const u8 *p) {
    return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3];
}
/* A big-endian word. */
static void put32(u8 *p, u32 v) {
    p[0] = v >> 24;
    p[1] = v >> 16;
    p[2] = v >> 8;
    p[3] = v;
}

/* SHA-256 (FIPS 180-4); the round constants are tools.S's sha_k. */
static u32 rotr(u32 x, u32 n) {
    return x >> n | x << (32 - n);
}
/* SHA-256 of one 64-byte block into the state (the constants from the data section, AT). */
static void sha_block(u8 *d, Sha *s) {
    const u32 *k = (const u32 *)AT(sha_k);
    u32 w[64], v[8], i, t1, t2;
    (void)d;
    for (i = 0; i < 16; i++)
        w[i] = get32(s->block + 4 * i);
    for (; i < 64; i++)
        w[i] = w[i - 16] + (rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ w[i - 15] >> 3) + w[i - 7] +
               (rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ w[i - 2] >> 10);
    for (i = 0; i < 8; i++)
        v[i] = s->h[i];
    for (i = 0; i < 64; i++) {
        t1 = v[7] + (rotr(v[4], 6) ^ rotr(v[4], 11) ^ rotr(v[4], 25)) + ((v[4] & v[5]) ^ (~v[4] & v[6])) + k[i] + w[i];
        t2 = (rotr(v[0], 2) ^ rotr(v[0], 13) ^ rotr(v[0], 22)) + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
        v[7] = v[6];
        v[6] = v[5];
        v[5] = v[4];
        v[4] = v[3] + t1;
        v[3] = v[2];
        v[2] = v[1];
        v[1] = v[0];
        v[0] = t1 + t2;
    }
    for (i = 0; i < 8; i++)
        s->h[i] += v[i];
}
/* SHA-256's initial state. */
static void sha_init(Sha *s) {
    s->h[0] = 0x6a09e667;
    s->h[1] = 0xbb67ae85;
    s->h[2] = 0x3c6ef372;
    s->h[3] = 0xa54ff53a;
    s->h[4] = 0x510e527f;
    s->h[5] = 0x9b05688c;
    s->h[6] = 0x1f83d9ab;
    s->h[7] = 0x5be0cd19;
    s->n = 0;
}
/* n bytes more for the digest. */
static void sha_update(u8 *d, Sha *s, const u8 *p, u32 n) {
    for (u32 i = 0; i < n; i++) {
        s->block[s->n++ & 63] = p[i];
        if (!(s->n & 63))
            sha_block(d, s);
    }
}
/* The digest; the length is n bytes (a transfer is below 4 GiB). */
static void sha_final(u8 *d, Sha *s, u8 out[32]) {
    u32 n = s->n, i;
    u8 pad = 0x80;
    sha_update(d, s, &pad, 1);
    for (pad = 0; (s->n & 63) != 56;)
        sha_update(d, s, &pad, 1);
    for (i = 0; i < 4; i++)
        s->block[56 + i] = 0;
    put32(s->block + 56, n >> 29);
    put32(s->block + 60, n << 3);
    sha_block(d, s);
    for (i = 0; i < 8; i++)
        put32(out + 4 * i, s->h[i]);
}

/* UTF-8 to a Mac OS 8-bit encoding (table: Unicode of 0x80-0xFF), in place or into out (never longer); out 0 only
 * counts. A character the encoding has not becomes '?' and is counted in *missing (when given); with lines, a line feed
 * becomes Mac OS's return. Returns the length. */
static u32 to_mac(const u16 *table, const u8 *in, u32 n, u8 *out, int lines, u32 *missing) {
    u32 i = 0, m = 0, c, k, extra;
    while (i < n) {
        c = in[i++];
        extra = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
        if (extra) {
            c &= 0x3f >> extra;
            for (; extra && i < n && (in[i] & 0xc0) == 0x80; extra--)
                c = c << 6 | (in[i++] & 0x3f);
        }
        if (c == '\n' && lines)
            c = '\r';
        else if (c >= 0x80) {
            for (k = 0; k < 128 && table[k] != c; k++)
                ;
            if (k == 128 && missing)
                ++*missing;
            c = k < 128 ? 0x80 + k : '?';
        }
        if (out)
            out[m] = c;
        m++;
    }
    return m;
}
static u32 to_roman(u8 *d, const u8 *in, u32 n, u8 *out, int lines) {
    (void)d;
    return to_mac((const u16 *)AT(mac_roman), in, n, out, lines, 0);
}
/* A Mac OS 8-bit encoding to UTF-8: up to 3 bytes for each of in's n; a return becomes a line feed. Returns the length. */
static u32 from_mac(const u16 *table, const u8 *in, u32 n, u8 *out) {
    u32 m = 0, c;
    for (u32 i = 0; i < n; i++) {
        c = in[i] == '\r' ? '\n' : in[i] < 0x80 ? in[i] : table[in[i] - 0x80];
        if (c < 0x80)
            out[m++] = c;
        else if (c < 0x800) {
            out[m++] = 0xc0 | c >> 6;
            out[m++] = 0x80 | (c & 0x3f);
        } else {
            out[m++] = 0xe0 | c >> 12;
            out[m++] = 0x80 | (c >> 6 & 0x3f);
            out[m++] = 0x80 | (c & 0x3f);
        }
    }
    return m;
}

/* The Script Manager (Inside Macintosh: Text, 6-50): the Cyrillic script is there when it is installed and enabled
 * (a Russian Mac OS, or a Cyrillic Language Kit on another); its text is Mac OS Cyrillic. */
enum {
    SM_CYRILLIC = 7,
    SM_SYS_SCRIPT = 18, /* GetScriptManagerVariable */
    SM_SCRIPT_ENABLED = 4, /* GetScriptVariable */
    SM_SCRIPT_APP_FOND_SIZE = 86 /* the script's application font (high word) and size (low word) */
};
static int cyrillic_enabled(u8 *d) {
    (void)d;
    return (u32)TB(GetScriptVariable, SM_CYRILLIC, SM_SCRIPT_ENABLED, 0, 0, 0, 0, 0) != 0;
}
static int cyrillic_system(u8 *d) {
    (void)d;
    return (short)TB(GetScriptManagerVariable, SM_SYS_SCRIPT, 0, 0, 0, 0, 0, 0) == SM_CYRILLIC;
}
static const u16 *script_table(u8 *d, int cyrillic) {
    (void)d;
    return (const u16 *)(cyrillic ? AT(mac_cyrillic) : AT(mac_roman));
}
static u32 get16(const u8 *p) {
    return (u32)p[0] << 8 | p[1];
}
static void put16(u8 *p, u32 v) {
    p[0] = v >> 8;
    p[1] = v;
}

/* 1 when the application that asked for this event is the front one: the clipboard is its. */
static int in_front(u8 *d) {
    u8 front[8], current[8], same = 0;
    (void)d;
    if (ERR(GetFrontProcess, front, 0, 0, 0, 0, 0, 0) || ERR(GetCurrentProcess, current, 0, 0, 0, 0, 0, 0) ||
        ERR(SameProcess, front, current, &same, 0, 0, 0, 0))
        return 1; /* no Process Manager to ask: any application will do */
    return same != 0;
}

/* A file name for the desktop from the engine's (UTF-8, any length): Mac OS Roman, no colon, at most 31 characters
 * with the extension kept; try > 1 puts the number before the extension. A Pascal string. */
static void file_name(u8 *d, const u8 *in, u32 n, u32 try, u8 *out) {
    u8 name[256], number[4];
    u32 m = to_roman(d, in, n > 255 ? 255 : n, name, 0), i, dot, ext, digits = 0, stem;
    for (i = 0; i < m; i++)
        if (name[i] == ':' || name[i] < 32)
            name[i] = '-';
    for (dot = m; dot && name[dot - 1] != '.'; dot--)
        ;
    ext = dot > 1 && m - dot < 8 ? m - dot + 1 : 0; /* the dot and up to 7 characters; not a name that starts with it */
    if (try > 1) {
        number[digits++] = ' ';
        if (try > 99)
            number[digits++] = '0' + try / 100 % 10;
        if (try > 9)
            number[digits++] = '0' + try / 10 % 10;
        number[digits++] = '0' + try % 10;
    }
    stem = m - ext;
    if (stem + digits + ext > 31)
        stem = 31 - digits - ext;
    out[0] = stem + digits + ext;
    for (i = 0; i < stem; i++)
        out[1 + i] = name[i];
    for (i = 0; i < digits; i++)
        out[1 + stem + i] = number[i];
    for (i = 0; i < ext; i++)
        out[1 + stem + digits + i] = name[m - ext + i];
}
/* Creates the transfer's file on the desktop of the startup disk under a free name and opens it. Its type and
 * creator are those of s->finfo, where there are any, else by the name's extension; s->finfo has them afterwards. 0,
 * else the transfer's status: 5 the disk is full, 8 the file cannot be created. */
static u32 file_create(u8 *d, State *s) {
    u8 volume[2], folder[4], name[32], reference[2];
    const u8 *given = s->head + 48, *types = AT(file_types);
    u32 n = get32(s->head + 44), try, i, k, ext = 0, type = 0x3f3f3f3f, creator = 0x3f3f3f3f;
    int e;
    if (ERR(FindFolder, -32768 /* kOnSystemDisk */, 0x6465736b /* 'desk' */, 1, volume, folder, 0, 0))
        return 8;
    for (i = n; i && given[i - 1] != '.'; i--)
        ;
    if (i && n - i <= 4)
        for (k = 0; k < 4; k++) /* the extension in lower case, zero padded */
            ext = ext << 8 | (i + k < n ? given[i + k] | (given[i + k] >= 'A' && given[i + k] <= 'Z' ? 0x20 : 0) : 0);
    for (i = 0; i < FILE_TYPE_COUNT; i++)
        if (ext && get32(types + 12 * i) == ext) {
            type = get32(types + 12 * i + 4);
            creator = get32(types + 12 * i + 8);
        }
    if (get32(s->finfo))
        type = get32(s->finfo);
    if (get32(s->finfo + 4))
        creator = get32(s->finfo + 4);
    put32(s->finfo, type);
    put32(s->finfo + 4, creator);
    for (try = 1; try < 1000; try++) {
        file_name(d, given, n, try, name);
        e = ERR(FSMakeFSSpec, (short)(volume[0] << 8 | volume[1]), get32(folder), name, s->spec, 0, 0, 0);
        if (e == -43) /* fnfErr: the name is free */
            break;
        if (e)
            return 8;
    }
    if (try == 1000)
        return 8;
    e = ERR(FSpCreate, s->spec, creator, type, -1 /* smSystemScript */, 0, 0, 0);
    if (e)
        return e == -34 ? 5 : 8; /* dskFulErr */
    if (ERR(FSpOpenDF, s->spec, 3 /* fsRdWrPerm */, reference, 0, 0, 0, 0)) {
        TB(FSpDelete, s->spec, 0, 0, 0, 0, 0, 0);
        return 8;
    }
    s->ref = (u32)(u16)(reference[0] << 8 | reference[1]) + 1;
    return 0;
}
/* Closes the transfer's file; unless it is to be kept, deletes it. */
static void file_close(u8 *d, State *s, int keep) {
    (void)d;
    if (!s->ref)
        return;
    if (s->rref)
        TB(FSClose, (short)(s->rref - 1), 0, 0, 0, 0, 0, 0);
    TB(FSClose, (short)(s->ref - 1), 0, 0, 0, 0, 0, 0);
    s->ref = s->rref = 0;
    if (!keep)
        TB(FSpDelete, s->spec, 0, 0, 0, 0, 0, 0);
    TB(FlushVol, 0, (short)(s->spec[0] << 8 | s->spec[1]), 0, 0, 0, 0, 0);
}

/* Tells the engine how the transfer ended (0: published, with where) and ends it here. */
static void transfer_done(u8 *d, State *s, u32 status) {
    u32 r[4], i, n;
    if (status) {
        file_close(d, s, 0);
        s->path[0] = 0;
    }
    if (s->text) {
        TB(DisposePtr, s->text, 0, 0, 0, 0, 0, 0);
        s->text = 0;
    }
    engine(PTA_XDONE, s->token, s->id, status, (W)s->path, r);
    for (i = 0, n = sizeof s->path; i < n; i++)
        s->path[i] = 0;
    s->phase = IDLE;
}
/* The engine has a file or text for us: checks its header and prepares the place. */
static void transfer_begin(u8 *d, State *s, u32 id) {
    u32 n = get32(s->head + 44), i;
    s->id = id;
    s->kind = get32(s->head + 40);
    s->size = get32(s->head + 4);
    s->off = 0;
    s->phase = RECEIVING;
    s->fork = 0;
    for (i = 0; i < 16; i++)
        s->finfo[i] = 0;
    sha_init(&s->sha);
    if (get32(s->head) || s->kind > PTA_XFORKS || !n || n > 255 || (s->kind == PTA_XCLIPBOARD && s->size > PTA_CLIP_MAX) ||
        (s->kind == PTA_XFORKS && s->size < PTA_FORKS_HEAD))
        transfer_done(d, s, 2);
    else if (s->kind == PTA_XCLIPBOARD) {
        s->text = (u8 *)TB(NewPtrSysClear, s->size + 1, 0, 0, 0, 0, 0, 0);
        if (!s->text)
            transfer_done(d, s, 9);
    } else if (s->kind == PTA_XFILE && (i = file_create(d, s))) /* PTA_XFORKS: created when its head has come */
        transfer_done(d, s, i);
}
/* Writes n bytes to an open fork. 0, else the transfer's status. */
static u32 fork_write(u8 *d, u32 ref, const u8 *p, u32 n) {
    u8 count[4];
    int e;
    (void)d;
    put32(count, n);
    e = ERR(FSWrite, (short)(ref - 1), count, p, 0, 0, 0, 0);
    return e == -34 /* dskFulErr */ ? 5 : e || get32(count) != n ? 6 : 0;
}
/* A chunk (n bytes of s->buf at s->off) of a file: all of it data, or for PTA_XFORKS the head (whole in the first
 * chunk: then the file is created, with the head's type and creator), the resource fork's bytes and the data fork's.
 * 0, else the transfer's status. */
static u32 file_chunk(u8 *d, State *s, u32 n) {
    u8 reference[2];
    u32 at = 0, k, e;
    if (s->kind == PTA_XFORKS && !s->off) {
        if (n < PTA_FORKS_HEAD)
            return 4;
        for (k = 0; k < 16; k++)
            s->finfo[k] = s->buf[k];
        s->fork = PTA_FORKS_HEAD + get32(s->buf + 32);
        at = PTA_FORKS_HEAD;
        if ((e = file_create(d, s)))
            return e;
        if (ERR(FSpOpenRF, s->spec, 3 /* fsRdWrPerm */, reference, 0, 0, 0, 0))
            return 8;
        s->rref = (u32)(u16)(reference[0] << 8 | reference[1]) + 1;
    }
    if (s->off + at < s->fork) {
        k = s->fork - (s->off + at) < n - at ? s->fork - (s->off + at) : n - at;
        if ((e = fork_write(d, s->rref, s->buf + at, k)))
            return e;
        at += k;
    }
    return at < n ? fork_write(d, s->ref, s->buf + at, n - at) : 0;
}
/* Text received: onto the clipboard of the front application, and into TextEdit's own copy of it (an application
 * reads the clipboard into that only when it comes to the front, which it does not when the Mac's window does).
 * Mac OS Roman, or Mac OS Cyrillic when the Cyrillic script is there and it keeps more of the text. On a system that
 * is not Cyrillic the text also gets a style ('styl': one run in the Cyrillic script's application font), or a
 * styled application would show its bytes in a Roman font. */
static void publish_text(u8 *d, State *s) {
    u32 roman = 0, cyrillic = 0, n, i, fond;
    int use = 0;
    const u8 *word = AT(w_clipboard);
    u8 style[22];
    short info[4]; /* FontInfo: ascent, descent, widMax, leading */
    to_mac(script_table(d, 0), s->text, s->size, 0, 1, &roman);
    if (roman && cyrillic_enabled(d)) {
        to_mac(script_table(d, 1), s->text, s->size, 0, 1, &cyrillic);
        use = cyrillic < roman;
    }
    n = to_mac(script_table(d, use), s->text, s->size, s->text, 1, 0);
    TB(ZeroScrap, 0, 0, 0, 0, 0, 0, 0);
    if ((int)TB(PutScrap, n, 0x54455854 /* 'TEXT' */, s->text, 0, 0, 0, 0) < 0) {
        transfer_done(d, s, 9);
        return;
    }
    if (use && !cyrillic_system(d)) {
        fond = (u32)TB(GetScriptVariable, SM_CYRILLIC, SM_SCRIPT_APP_FOND_SIZE, 0, 0, 0, 0, 0);
        if (!(fond & 0xffff))
            fond |= 12;
        for (i = 0; i < 4; i++)
            info[i] = 0;
        if (ERR(FetchFontInfo, (short)(fond >> 16), (short)fond, 0, info, 0, 0, 0) || !info[0]) {
            info[0] = (short)(fond & 0xffff) * 3 / 4; /* no metrics: three quarters of the size above the line */
            info[1] = (short)(fond & 0xffff) - info[0];
        }
        for (i = 0; i < sizeof style; i++)
            style[i] = 0; /* scrpNStyles, then the run: start 0, ..., plain, ..., black */
        put16(style, 1);
        put16(style + 6, (u32)(info[0] + info[1] + info[3])); /* scrpHeight */
        put16(style + 8, (u32)info[0]); /* scrpAscent */
        put16(style + 10, fond >> 16); /* scrpFont */
        put16(style + 14, fond & 0xffff); /* scrpSize */
        TB(PutScrap, sizeof style, 0x7374796c /* 'styl' */, style, 0, 0, 0, 0);
    }
    TB(TEFromScrap, 0, 0, 0, 0, 0, 0, 0);
    for (i = 0; i < word[0]; i++)
        s->path[i] = word[1 + i];
    transfer_done(d, s, 0);
}
/* One chunk of the transfer, or its end: the hash is confirmed with the engine before anything is published. */
static void transfer_step(u8 *d, State *s) {
    u32 r[4], n, rc, i;
    u8 got[32];
    if (s->off < s->size) {
        rc = engine(PTA_XCHUNK, s->token, s->id, s->off, (W)s->buf, r);
        n = r[0];
        if (rc || !n || n > PTA_CHUNK || n > s->size - s->off) {
            transfer_done(d, s, rc == PTA_CANCELLED ? 3 : 4);
            return;
        }
        if (s->kind == PTA_XCLIPBOARD)
            for (i = 0; i < n; i++)
                s->text[s->off + i] = s->buf[i];
        else if ((i = file_chunk(d, s, n))) {
            transfer_done(d, s, i);
            return;
        }
        sha_update(d, &s->sha, s->buf, n);
        s->off += n;
        return;
    }
    sha_final(d, &s->sha, got);
    rc = engine(PTA_XCOMMIT, s->token, s->id, (W)got, 0, r); /* the engine compares it with its own */
    if (rc) {
        transfer_done(d, s, rc == PTA_CANCELLED ? 3 : 7);
        return;
    }
    if (s->kind == PTA_XCLIPBOARD) {
        s->phase = PUBLISHING;
        return;
    }
    if (s->kind == PTA_XFORKS) /* the Finder's flags too: an application's bundle bit, a custom icon */
        TB(HSetFInfo, (short)(s->spec[0] << 8 | s->spec[1]), get32(s->spec + 2), s->spec + 6, s->finfo, 0, 0, 0);
    file_close(d, s, 1);
    s->path[0] = 'D'; /* "Desktop:" and the name, for the engine's message (ASCII) */
    s->path[1] = 'e';
    s->path[2] = 's';
    s->path[3] = 'k';
    s->path[4] = 't';
    s->path[5] = 'o';
    s->path[6] = 'p';
    s->path[7] = ':';
    for (i = 0; i < s->spec[6]; i++)
        s->path[8 + i] = s->spec[7 + i] < 0x80 ? s->spec[7 + i] : '?';
    transfer_done(d, s, 0);
}

/* The clipboard's text to the engine as the output of job s->id, then the job's end. Each run of its style ('styl')
 * is read in the encoding of its font's script (Mac OS Cyrillic for the Cyrillic script, else Mac OS Roman); text
 * without a style, in the system script's. */
static void copy_text(u8 *d, State *s) {
    u32 r[4], offset = 0, at, n, k, run = 0, runs = 0, end;
    int length, cyrillic = 0;
    u8 **h = (u8 **)TB(NewHandleSys, 0, 0, 0, 0, 0, 0, 0), **style = (u8 **)TB(NewHandleSys, 0, 0, 0, 0, 0, 0, 0);
    length = h ? (int)TB(GetScrap, h, 0x54455854 /* 'TEXT' */, &offset, 0, 0, 0, 0) : -1;
    if (length > PTA_CLIP_MAX / 3)
        length = PTA_CLIP_MAX / 3; /* the engine keeps 1 MiB of output */
    if (length > 0 && style) {
        int got = (int)TB(GetScrap, style, 0x7374796c /* 'styl' */, &offset, 0, 0, 0, 0);
        runs = got >= 22 ? get16(*style) : 0;
        if (runs > (u32)(got - 2) / 20)
            runs = 0; /* a style shorter than its count says: none */
    }
    if (!runs && length > 0 && cyrillic_enabled(d))
        cyrillic = cyrillic_system(d);
    for (at = 0; length > 0 && at < (u32)length; at += n) {
        while (run < runs && at >= get32(*style + 2 + 20 * run))
            cyrillic = (short)TB(FontToScript, (short)get16(*style + 2 + 20 * run++ + 8), 0, 0, 0, 0, 0, 0) == SM_CYRILLIC;
        end = run < runs && get32(*style + 2 + 20 * run) < (u32)length ? get32(*style + 2 + 20 * run) : (u32)length;
        n = end - at < PTA_CHUNK / 3 ? end - at : PTA_CHUNK / 3;
        k = from_mac(script_table(d, cyrillic), *h + at, n, s->buf);
        if (engine(PTA_OUTPUT, s->token, s->id, (W)s->buf, k, r))
            break;
    }
    if (h)
        TB(DisposeHandle, h, 0, 0, 0, 0, 0, 0);
    if (style)
        TB(DisposeHandle, style, 0, 0, 0, 0, 0, 0);
    engine(PTA_FINISH, s->token, s->id, length < 0 && length != -102 /* noTypeErr: no text */ ? 1 : 0, 0, r);
    s->phase = IDLE;
}

/* 1 when the request's argument (length n) contains the word (a Pascal string). */
static int contains(const u8 *text, u32 n, const u8 *word) {
    u32 i, k;
    for (i = 0; i + word[0] <= n; i++) {
        for (k = 0; k < word[0] && text[i + k] == word[1 + k]; k++)
            ;
        if (k == word[0])
            return 1;
    }
    return 0;
}
/* "/Ptolemy/launch PATH": the application at the full Mac OS path (UTF-8, "Macintosh HD:Folder:Application") is
 * started as the Finder starts it, beside the others; the status is the OSErr's magnitude (fnfErr: 43). For tests and
 * the window: games are started without keys typed into the Finder (u758zzpm onward). */
static u32 launch(u8 *d, const u8 *path, u32 n) {
    u32 spec[18], pb[11], i;
    u8 name[256];
    short e;
    if (!n || n > 255) /* a Mac OS encoding is never longer than the UTF-8 */
        return 35; /* bdNamErr */
    name[0] = (u8)to_roman(d, path, n, name + 1, 0);
    if ((e = ERR(FSMakeFSSpec, 0, 0, name, spec, 0, 0, 0)) != 0)
        return (u32)(-e) & 0xffff;
    for (i = 0; i < 11; i++)
        pb[i] = 0;
    put16((u8 *)pb + 6, 0x4c43); /* extendedBlock */
    put32((u8 *)pb + 8, 32); /* extendedBlockLen */
    put16((u8 *)pb + 14, 0x4800); /* launchContinue | launchNoFileFlags */
    put32((u8 *)pb + 16, (u32)(W)spec);
    e = ERR(LaunchApplication, pb, 0, 0, 0, 0, 0, 0);
    return e ? (u32)(-e) & 0xffff : 0;
}
/* A command request (count, then length and bytes of each argument) in s->buf: the three the window sends and
 * launch are done, the rest refused. */
static void job(u8 *d, State *s, u32 id, u32 n) {
    const u8 *refusal = AT(w_refusal);
    u32 r[4], count = n >= 4 ? get32(s->buf) : 0, at = 4, i, k, seen = 0, path = 0, path_n = 0;
    (void)d;
    for (i = 0; i < count && n - at >= 4; i++) {
        k = get32(s->buf + at);
        at += 4;
        if (k > n - at)
            break;
        seen |= contains(s->buf + at, k, AT(w_pbpaste)) | (i ? 0 : contains(s->buf + at, k, AT(w_osascript)) << 1) |
                contains(s->buf + at, k, AT(w_shutdown)) << 2 | contains(s->buf + at, k, AT(w_restart)) << 3 |
                (i ? 0 : contains(s->buf + at, k, AT(w_launch)) << 4);
        if (i == 1)
            path = at, path_n = k;
        at += k;
    }
    if ((seen & 16) && count == 2 && path) {
        engine(PTA_FINISH, s->token, id, launch(d, s->buf + path, path_n), 0, r);
        return;
    }
    if (seen & 1) {
        s->id = id;
        s->phase = COPYING;
        return;
    }
    if ((seen & 2) && (seen & 12)) {
        s->power = seen & 4 ? 1 : 2;
        s->power_at = LOW(TICKS);
        engine(PTA_FINISH, s->token, id, 0, 0, r);
        return;
    }
    engine(PTA_OUTPUT, s->token, id, (W)(refusal + 1), refusal[0], r);
    engine(PTA_FINISH, s->token, id, 127, 0, r);
}

/* Shut Down or Restart, as the Finder's Special menu does it: the Apple event 'fndr' 'shut' or 'rest' (the Finder's
 * own dictionary names them so) to the Finder, so applications are asked to quit and may ask to save. An application that cannot send it leaves it to the next
 * one; after PATIENCE the system is shut down directly (disks are flushed, applications are not asked). */
static void power(u8 *d, State *s) {
    u8 target[8], event[8], reply[8], finder[4];
    int sent = 0;
    (void)d;
    put32(finder, 0x4d414353); /* 'MACS' */
    if (!ERR(AECreateDesc, 0x7369676e /* 'sign' */, finder, 4, target, 0, 0, 0)) {
        if (!ERR(AECreateAppleEvent, 0x666e6472 /* 'fndr' */, s->power == 1 ? 0x73687574 /* 'shut' */ : 0x72657374,
                 target, -1 /* kAutoGenerateReturnID */, 0 /* kAnyTransactionID */, event, 0)) {
            sent = !ERR(AESend, event, reply, 0x21 /* kAENoReply | kAECanInteract */, 0, -1, 0, 0);
            TB(AEDisposeDesc, event, 0, 0, 0, 0, 0, 0);
        }
        TB(AEDisposeDesc, target, 0, 0, 0, 0, 0, 0);
    }
    if (sent)
        s->power = 0;
    else if (LOW(TICKS) - s->power_at > PATIENCE) {
        u32 how = s->power;
        s->power = 0;
        if (how == 1)
            TB(ShutDwnPower, 0, 0, 0, 0, 0, 0, 0);
        else
            TB(ShutDwnStart, 0, 0, 0, 0, 0, 0, 0);
    }
}

/* What this engine can do, then the host's clock (local time, Mac OS seconds) into the system's when they are 2
 * seconds or more apart. Every engine answers the video probe; one that knows this agent marks its answer in r6 and
 * says there whether the agent's own calls will be taken. An engine that does not is asked nothing more: a call it
 * does not know is an illegal instruction.
 * The clock is set with SetDateTime, which writes the clock chip as well: the engine starts that at the host's
 * universal time (what Mac OS X expects of it), and Mac OS 9 takes the chip's time for local time. */
static void clock_sync(u8 *d, State *s) {
    u32 r[4];
    (void)d;
    s->clock = LOW(TICKS) + PROBE;
    s->agent = 0;
    engine(PTA_VIDEO_PROBE, 0, 0, 0, 0, r);
    if ((r[2] & ~1u) != PTA_PROBE_TOOLS)
        return;
    s->agent = r[2] & 1;
    s->places = r[3] == PTA_PROBE_POINTER;
    if (s->agent)
        s->clock = LOW(TICKS) + CLOCK;
    if (!engine(PTA_CLASSIC_HOST, 0, 0, 0, 0, r) && r[0] && r[0] - LOW(TIME) + 1 > 2)
        TB(SetDateTime, r[0], 0, 0, 0, 0, 0, 0);
}

/* Asks the engine for work: a command, else a transfer. Registers first when it has to (a new engine process, or
 * one that had no window yet). */
static void poll(u8 *d, State *s) {
    u32 r[4], rc;
    if (!s->token) {
        if (!engine(PTA_HELLO, 0, PTA_VERSION, PTA_CAP_FORKS, 0, r))
            s->token = r[0];
        return;
    }
    rc = engine(PTA_POLL, s->token, (W)s->buf, PTA_CHUNK, 0, r);
    if (rc == PTA_OK)
        job(d, s, r[0], r[1]);
    else if (rc == PTA_DENIED)
        s->token = 0;
    else if (rc == PTA_AGAIN && !engine(PTA_XBEGIN, s->token, (W)s->head, 0, 0, r))
        transfer_begin(d, s, r[0]);
}

/* From the event filter. */
void agent_event(u8 *d) {
    State *s = STATE;
    u32 start = LOW(TICKS);
    if (!s || s->busy)
        return;
    s->busy = 1;
    if ((int)(start - s->clock) >= 0)
        clock_sync(d, s);
    if (s->agent) {
        if (s->power)
            power(d, s);
        do {
            if (s->phase == RECEIVING)
                transfer_step(d, s);
            else if (s->phase == PUBLISHING || s->phase == COPYING) {
                if (!in_front(d))
                    break;
                if (s->phase == PUBLISHING)
                    publish_text(d, s);
                else
                    copy_text(d, s);
            } else if ((int)(LOW(TICKS) - s->next) >= 0) {
                s->next = LOW(TICKS) + POLL;
                poll(d, s);
            }
        } while (s->phase != IDLE && LOW(TICKS) - start < STEP);
    }
    s->busy = 0;
}
/* From the Time Manager task, at interrupt time: a call that keeps the registration alive (the engine takes an
 * agent silent for 5 seconds as gone, and a menu held open stops all events). */
void agent_tick(u8 *d) {
    State *s = STATE;
    u32 r[4];
    (void)d;
    if (s && s->token) /* registered: the engine takes these calls */
        engine(PTA_CHECK, s->token, 0, 0, 0, r);
}
/* From the pointer's Time Manager task, once a 60 Hz frame at interrupt time: the cursor to where the engine has the Mac's
 * pointer, when that moved. CursorDeviceMoveTo puts it there at once, as a tablet's driver does: no acceleration, no
 * steps (the engine stops its own while these calls come). 0: there is no cursor device of ours; the task stops. */
u32 agent_pointer(u8 *d) {
    State *s = STATE;
    u32 r[4];
    (void)d;
    if (!s || !s->pointer)
        return 0;
    if (engine(PTA_CLASSIC_POINTER, 0, 0, 0, 0, r) == PTA_OK && (r[0] != s->h || r[1] != s->v)) {
        s->h = r[0];
        s->v = r[1];
        TB(CallUniversalProc, s->cdm, CDM_MOVE_TO_INFO, CDM_MOVE_TO, s->pointer, (int)r[0], (int)r[1], 0);
    }
    return 1;
}
/* At startup: the state, the host's clock, the event filter, and a cursor device when the engine places the cursor.
 * The filter is 68k code in tools.S's data (stub): with the registers a filter is given kept, a jump to subroutine
 * into agent_event's routine descriptor, then on to the filter that was there before, if any. 1: the cursor device is
 * there, and tools.S starts the pointer's task. */
u32 agent_init(u8 *d) {
    State *s = (State *)TB(NewPtrSysClear, sizeof(State), 0, 0, 0, 0, 0, 0);
    u8 *code = AT(stub);
    u32 old = LOW(JGNEFILTER);
    (void)d;
    if (!s)
        return 0;
    STATE = s;
    clock_sync(d, s);
    if (old)
        put32(code + 22, old);
    else {
        code[16] = 0x4e; /* rts in place of the jump on */
        code[17] = 0x75;
    }
    LOW(JGNEFILTER) = (u32)(W)code;
    if (s->places) {
        s->cdm = TB(GetToolTrapAddress, CURSOR_DEVICE_DISPATCH, 0, 0, 0, 0, 0, 0);
        if (!s->cdm || ERR(CallUniversalProc, s->cdm, CDM_NEW_DEVICE_INFO, CDM_NEW_DEVICE, &s->pointer, 0, 0, 0))
            s->pointer = 0;
    }
    return s->pointer != 0;
}
