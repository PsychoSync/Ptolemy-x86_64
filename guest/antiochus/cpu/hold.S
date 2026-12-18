/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Darwin ABI. Keep a distinct integer, exact double and VMX pattern live across sched_yield. */
.text
.align 2
.globl _hold
_hold:
    mflr r0
    stw r0,8(r1)
    stwu r1,-192(r1)
    stmw r25,144(r1)
    stfd f30,128(r1)
    mr r25,r3
    mr r26,r4
    mr r27,r5
    li r28,0
    mr r29,r25
    lis r0,0x3ff0
    stw r0,64(r1)
    stw r25,68(r1)
    stw r25,72(r1)
    stw r25,76(r1)
    lfd f30,64(r1)
    cmpwi r27,0
    beq 1f
    mfspr r30,256
    ori r0,r30,2
    mtspr 256,r0
    li r31,96
    stvx v30,r1,r31
    li r31,64
    lvx v30,r1,r31
1:
    bl _sched_yield
    cmpw r29,r25
    bne 4f
    lfd f0,64(r1)
    fcmpu cr0,f30,f0
    bne 4f
    cmpwi r27,0
    beq 3f
    li r31,80
    stvx v30,r1,r31
    li r31,64
2:
    lwzx r0,r1,r31
    addi r9,r31,16
    lwzx r9,r1,r9
    cmpw r9,r0
    bne 4f
    addi r31,r31,4
    cmpwi r31,80
    blt 2b
3:
    addic. r26,r26,-1
    bne 1b
    b 5f
4:
    li r28,1
5:
    cmpwi r27,0
    beq 6f
    li r31,96
    lvx v30,r1,r31
    mtspr 256,r30
6:
    mr r3,r28
    lfd f30,128(r1)
    lmw r25,144(r1)
    addi r1,r1,192
    lwz r0,8(r1)
    mtlr r0
    blr
