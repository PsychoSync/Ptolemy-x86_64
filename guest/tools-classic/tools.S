/* SPDX-License-Identifier: GPL-2.0-or-later
 * Ptolemy Tools Classic, the core: a Mac OS 9 system extension. An 'INIT' resource that is a Mixed Mode routine
 * descriptor in front of a PEF container (mkpef.py), so the system runs this PowerPC code at startup without a line
 * of 68k. It keeps itself loaded, sends the engine a pulse a second and tells it of DebugStr texts and system errors,
 * and it is the frame of the agent (agent.c): it calls agent_init at startup, agent_tick with every pulse and
 * agent_event from the system's event filter, and gives the C code call_tv and engine. When the engine places the
 * cursor (agent_init says so), a second Time Manager task calls agent_pointer once a frame of the display's 60 Hz.
 *
 * The code follows the Code Fragment Manager's conventions: r2 is this fragment's data section (the TOC), functions
 * are entered through transition vectors (code address, TOC), a caller keeps a 24-byte linkage area and 32 bytes for
 * the callee's parameters, and saves its r2 at 20(r1) around a call out. All data is reached from r2 with offsets the
 * assembler computes, so the object has no relocations; mkpef.py builds the loader's from the labels of .data:
 *   imp_NAME  a word the loader fills with InterfaceLib's transition vector of NAME,
 *   tv_NAME   a transition vector of this fragment (tv_main is the entry),
 *   ptr_NAME  a word that holds an address in .data.
 * The engine's call is the Tools agent's (include/pt_agent.h): r0 = 'PTAG', r3 the operation, the instruction 0x5041.
 *
 * agent.c is SVR4 C: it keeps r2 and r13 alone, saves its link register in the caller's frame at 4(r1), where this
 * code has its unused condition register slot, and takes the data section's address (r2) as its argument. */
#include "tables.h"

    .set PULSE, 64      /* r4: the count */
    .set TEXT, 65       /* r4: 0 DebugStr, 1 a note of this extension; r5, r6: the characters */
    .set ERROR, 66      /* r4: the system error */
    .set FRAME, 64
    .set DEBUGSTR, 0xABFF
    .set SYSERROR, 0xA9C9
    .set POINTER_PERIOD, -16667 /* PrimeTime: negative, microseconds - one frame of 60 Hz (ptick) */

    .macro ENGINE op
    li 3, \op
    lis 0, 0x5054
    ori 0, 0, 0x4147
    sync
    .long 0x00005041
    .endm
    .macro CALL slot
    lwz 12, (\slot - toc)(2)
    stw 2, 20(1)
    lwz 0, 0(12)
    lwz 2, 4(12)
    mtctr 0
    bctrl
    lwz 2, 20(1)
    .endm
    .macro NOTE string, length
    li 4, 1
    addi 5, 2, (\string - toc)
    li 6, \length
    ENGINE TEXT
    .endm
    .macro ENTER
    mflr 0
    stw 0, 8(1)
    stwu 1, -FRAME(1)
    .endm
    .macro LEAVE
    addi 1, 1, FRAME
    lwz 0, 8(1)
    mtlr 0
    blr
    .endm

    .text
code:
/* The 'INIT' entry, once at startup. */
main:
    ENTER
    NOTE s_start, 7
    lis 3, 0x494e               /* our resource stays: Get1Resource('INIT', 128), DetachResource */
    ori 3, 3, 0x4954
    li 4, 128
    CALL imp_Get1Resource
    cmpwi 3, 0
    beq 1f
    CALL imp_DetachResource
1:  addi 3, 2, (rd_debugstr - toc)   /* _DebugStr: ours, in place of the debugger that is not there */
    li 4, 0
    ori 4, 4, DEBUGSTR
    CALL imp_SetToolTrapAddress
    addi 3, 2, (s_selftest - toc)   /* through the trap just patched: the engine's log shows the whole path works */
    CALL imp_DebugStr
    li 3, 0                     /* _SysError: ours first, then the system's */
    ori 3, 3, SYSERROR
    CALL imp_GetToolTrapAddress
    stw 3, (old_syserror - toc)(2)
    addi 3, 2, (rd_syserror - toc)
    li 4, 0
    ori 4, 4, SYSERROR
    CALL imp_SetToolTrapAddress
    addi 0, 2, (rd_tick - toc)  /* the pulse: a Time Manager task, a second from now */
    stw 0, (task - toc + 6)(2)
    addi 3, 2, (task - toc)
    CALL imp_InsXTime
    addi 3, 2, (task - toc)
    li 4, 1000
    CALL imp_PrimeTime
    mr 3, 2
    bl agent_init
    cmpwi 3, 0                  /* 1: our cursor device is there, the pointer's task starts */
    beq 2f
    addi 0, 2, (rd_ptick - toc)
    stw 0, (ptask - toc + 6)(2)
    addi 3, 2, (ptask - toc)
    CALL imp_InsXTime
    addi 3, 2, (ptask - toc)
    li 4, POINTER_PERIOD
    CALL imp_PrimeTime
2:  NOTE s_ready, 5
    LEAVE

/* Time Manager task (r3: the task), at interrupt time: counts, tells the engine, asks for the next second. */
tick:
    ENTER
    lwz 4, (count - toc)(2)
    addi 4, 4, 1
    stw 4, (count - toc)(2)
    ENGINE PULSE
    mr 3, 2
    bl agent_tick
    addi 3, 2, (task - toc)
    li 4, 1000
    CALL imp_PrimeTime
    LEAVE

/* The pointer's Time Manager task (r3: the task), at interrupt time: agent_pointer, then again a frame later while it
 * answers 1. -16667: microseconds, primed from the task itself so without drift (InsXTime) - the display's vertical
 * blank comes every 16 666 667 ns of the same guest time, so each frame of the cursor gets one move (at 16 ms, one frame
 * in 24 got two: a hitch every 0.4 s). */
ptick:
    ENTER
    mr 3, 2
    bl agent_pointer
    cmpwi 3, 0
    beq 1f
    addi 3, 2, (ptask - toc)
    li 4, POINTER_PERIOD
    CALL imp_PrimeTime
1:  LEAVE

/* The event filter's native part (rd_event; the 68k part is stub, below): the agent's turn. */
event:
    ENTER
    mr 3, 2
    bl agent_event
    LEAVE

/* For agent.c: W call_tv(W tv, W a, ... W h) calls a Mac OS transition vector with up to seven arguments. */
    .globl call_tv
call_tv:
    mflr 0
    stw 0, 4(1)                 /* SVR4: the caller's frame has the slot */
    stwu 1, -FRAME(1)
    stw 2, 20(1)
    lwz 0, 0(3)
    lwz 2, 4(3)
    mtctr 0
    mr 3, 4
    mr 4, 5
    mr 5, 6
    mr 6, 7
    mr 7, 8
    mr 8, 9
    mr 9, 10
    bctrl
    lwz 2, 20(1)
    addi 1, 1, FRAME
    lwz 0, 4(1)
    mtlr 0
    blr

/* For agent.c: u32 engine(u32 op, u32 token, W a, W b, W c, u32 reply[4]), the agent's call to the engine: the
 * result, and r4-r7 into reply. */
    .globl engine
engine:
    lis 0, 0x5054
    ori 0, 0, 0x4147
    sync
    .long 0x00005041
    stw 4, 0(8)
    stw 5, 4(8)
    stw 6, 8(8)
    stw 7, 12(8)
    blr

/* pascal void DebugStr(ConstStr255Param): the text to the engine's log, and back to the caller. */
debugstr:
    li 4, 0
    lbz 6, 0(3)
    addi 5, 3, 1
    ENGINE TEXT
    blr

/* _SysError (D0: the error): the number to the engine's log, then the system's own handler. */
syserror:
    ENTER
    stw 31, 56(1)
    extsh 31, 3
    mr 4, 31
    ENGINE ERROR
    lwz 3, (old_syserror - toc)(2)
    li 4, 0x1002
    mr 5, 31
    CALL imp_CallUniversalProc
    lwz 31, 56(1)
    LEAVE

    .data
toc:
imp_GetToolTrapAddress: .long 0
imp_SetToolTrapAddress: .long 0
imp_InsXTime:          .long 0
imp_PrimeTime:         .long 0
imp_Get1Resource:      .long 0
imp_DetachResource:    .long 0
imp_CallUniversalProc: .long 0
imp_DebugStr:          .long 0
    .globl imp_GetToolTrapAddress, imp_CallUniversalProc /* agent.c reaches the Cursor Device Manager's trap too */
    .macro IMPORT name          /* for agent.c, which names them itself */
    .globl imp_\name
imp_\name: .long 0
    .endm
    IMPORT NewPtrSysClear
    IMPORT DisposePtr
    IMPORT NewHandleSys
    IMPORT DisposeHandle
    IMPORT FindFolder
    IMPORT FSMakeFSSpec
    IMPORT FSpCreate
    IMPORT FSpOpenDF
    IMPORT FSWrite
    IMPORT FSClose
    IMPORT FSpDelete
    IMPORT FlushVol
    IMPORT ZeroScrap
    IMPORT PutScrap
    IMPORT GetScrap
    IMPORT TEFromScrap
    IMPORT GetFrontProcess
    IMPORT GetCurrentProcess
    IMPORT SameProcess
    IMPORT AECreateDesc
    IMPORT AECreateAppleEvent
    IMPORT AESend
    IMPORT AEDisposeDesc
    IMPORT ShutDwnPower
    IMPORT ShutDwnStart
    IMPORT SetDateTime
    IMPORT GetScriptVariable
    IMPORT GetScriptManagerVariable
    IMPORT FontToScript
    IMPORT FetchFontInfo
    IMPORT FSpOpenRF
    IMPORT HSetFInfo
    IMPORT LaunchApplication
tv_main:               .long main - code, 0
tv_tick:               .long tick - code, 0
tv_debugstr:           .long debugstr - code, 0
tv_syserror:           .long syserror - code, 0
tv_event:              .long event - code, 0
tv_ptick:              .long ptick - code, 0

/* Routine descriptors, so 68k callers reach the code above: _MixedModeMagic, version 7, one routine; its record: the
 * procedure information, PowerPC, flags 4 (native, prepared, absolute), the transition vector. */
    .macro DESCRIPTOR name, procinfo, vector
\name:
    .short 0xAAFE
    .byte 7, 0
    .long 0
    .byte 0, 0
    .short 0
    .long \procinfo
    .byte 0, 1
    .short 4
ptr_\name:
    .long \vector - toc
    .long 0, 0
    .endm
    DESCRIPTOR rd_tick, 0x0000B802, tv_tick           /* register based: A1, four bytes */
    DESCRIPTOR rd_debugstr, 0x000000C0, tv_debugstr   /* pascal, one parameter of four bytes */
    DESCRIPTOR rd_syserror, 0x00001002, tv_syserror   /* register based: D0, two bytes */
    DESCRIPTOR rd_event, 0x00000000, tv_event         /* pascal, no parameters: as this resource's own entry */
    DESCRIPTOR rd_ptick, 0x0000B802, tv_ptick         /* register based: A1, four bytes */

/* The event filter (jGNEFilter), 68k code: the registers a filter is given (A1 the event, D0 the result) are kept
 * around the call into rd_event, then it goes on to the filter that was there before. agent_init stores that one's
 * address behind the rts, or an rts over the move when there was none, and makes stub the filter. */
    .globl stub
stub:
    .short 0x48E7, 0xE0C0       /* movem.l d0-d2/a0-a1,-(sp) */
    .short 0x4E71, 0x4EB9       /* nop; jsr (rd_event).l */
ptr_stub:
    .long rd_event - toc
    .short 0x4CDF, 0x0307       /* movem.l (sp)+,d0-d2/a0-a1 */
    .short 0x2F3A, 0x0004       /* move.l old(pc),-(sp) */
    .short 0x4E75               /* rts */
    .long 0                     /* old */
    .short 0

task:                           /* TMTask: qLink, qType, tmAddr, tmCount, tmWakeUp, tmReserved */
    .long 0
    .short 0
    .short 0                    /* tmAddr, unaligned in the record: main stores rd_tick's address */
    .short 0
    .long 0, 0, 0
    .short 0
ptask:                          /* the pointer's TMTask, as task */
    .long 0
    .short 0
    .short 0
    .short 0
    .long 0, 0, 0
    .short 0
old_syserror:  .long 0
count:         .long 0
s_start:       .ascii "started"
s_ready:       .ascii "ready"
s_selftest:    .byte 23
               .ascii "Ptolemy Tools self-test"
    .balign 4

/* agent.c's data: the address of its state, the words it knows the engine's requests by, and the tables. */
    .globl state, w_pbpaste, w_osascript, w_shutdown, w_restart, w_refusal, w_clipboard, w_launch, sha_k, mac_roman, mac_cyrillic, file_types
state:         .long 0
w_pbpaste:     .byte 7
               .ascii "pbpaste"
w_osascript:   .byte 9
               .ascii "osascript"
w_shutdown:    .byte 9
               .ascii "shut down"
w_restart:     .byte 7
               .ascii "restart"
w_refusal:     .byte 53
               .ascii "Ptolemy Tools Classic: Mac OS 9 has no such command.\n"
w_clipboard:   .byte 9
               .ascii "clipboard"
w_launch:      .byte 15
               .ascii "/Ptolemy/launch"
    .balign 4
sha_k:         .long SHA_K
mac_roman:     .short MAC_ROMAN
mac_cyrillic:  .short MAC_CYRILLIC
file_types:    .long FILE_TYPES
