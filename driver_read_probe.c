#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include "rr_mem.h"

int main(void) {
    uint64_t expected = 0x7A4F3D21B6509C88ULL;
    uint64_t observed = 0;
    g_rr_pid = GetCurrentProcessId();
    if (!rr_drv_open()) {
        puts("DEVICE_OR_SESSION_UNAVAILABLE");
        return 2;
    }
    if (!rr_read((uint64_t)(uintptr_t)&expected, &observed, sizeof(observed))) {
        puts("DRIVER_READ_FAILED");
        rr_drv_close();
        return 3;
    }
    RR_REGION region;
    if (rr_query_region((uint64_t)(uintptr_t)&expected, &region))
        printf("REGION_OK state=0x%X size=%llu\n", region.state,
               (unsigned long long)region.size);
    else
        puts("REGION_FAILED");
    uint64_t image_base = 0;
    uint32_t image_size = 0;
    if (rr_module("driver_read_probe.exe", &image_base, &image_size))
        printf("MODULE_OK size=%u\n", image_size);
    else
        puts("MODULE_FAILED");
    if (rr_module_vad("KERNEL32.dll", &image_base, &image_size))
        printf("VAD_MODULE_OK size=%u\n", image_size);
    else
        puts("VAD_MODULE_FAILED");
    rr_drv_close();
    printf("DRIVER_READ_%s\n", observed == expected ? "OK" : "MISMATCH");
    return observed == expected ? 0 : 4;
}
