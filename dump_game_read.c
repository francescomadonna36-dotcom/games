#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "rr_mem.h"

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    if (!rr_drv_open() || !rr_attach("ROB RUN.exe")) return 3;
    for (int n = 1; n < argc; n++) {
        uint64_t address = _strtoui64(argv[n], NULL, 16);
        RR_REGION region;
        unsigned char bytes[0x120];
        printf("address=%016llX ", (unsigned long long)address);
        if (rr_query_region(address, &region))
            printf("region=%016llX type=%X protect=%X ",
                   (unsigned long long)region.base, region.type, region.protect);
        if (!rr_read(address, bytes, sizeof bytes)) { puts("READ_FAILED"); continue; }
        puts("");
        for (unsigned i = 0; i < sizeof bytes; i += 16) {
            printf("%016llX  ", (unsigned long long)(address + i));
            for (unsigned j = 0; j < 16; j++) printf("%02X ", bytes[i + j]);
            puts("");
        }
    }
    rr_drv_close();
    return 0;
}
