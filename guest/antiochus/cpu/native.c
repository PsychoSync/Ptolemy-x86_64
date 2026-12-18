/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Apple GCC build, same frozen section as the standalone image. */
#include <mach-o/getsect.h>
#include <sys/mman.h>
#include <stdio.h>
#include <stdlib.h>
#include "core.h"

int main(void) {
    unsigned long bytes=0;
    const U *p=(const U *)getsectdata("__DATA","__acases",&bytes);
    if (!p || bytes<64 || (bytes&3) || p[7]!=bytes/4) return 2;
    void *addr=(void *)0x18000000;
    U *base=mmap(addr,32768,PROT_READ|PROT_WRITE|PROT_EXEC,MAP_PRIVATE|MAP_ANON,-1,0);
    U *out=malloc(1<<24);
    if (base!=addr || !out) return 3;
    U n=bench(p,base,out,1<<22);
    return !n || fwrite(out,1,n,stdout)!=n || fflush(stdout)!=0;
}
