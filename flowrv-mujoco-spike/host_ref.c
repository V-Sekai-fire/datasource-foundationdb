#define HOST 1
#define _start guest_unused_start
#define main guest_main
#include "guest.c"
#undef main
#include <stdio.h>
int main(void){ printf("REPORTS 3:"); guest_main(); printf("\n"); return 0; }
