#pragma once
#ifndef RR_DRIVER_H
#define RR_DRIVER_H
#include <windows.h>

#define RR_DRV_UNKNOWN 0
#define RR_DRV_ABSENT  1
#define RR_DRV_STOPPED 2
#define RR_DRV_RUNNING 3
#define RR_DRV_NOADMIN 4
#define RR_DRV_NODEVICE 5

#ifdef __cplusplus
extern "C" {
#endif

int         rr_driver_state(void);
const char* rr_driver_text(int st, char* buf, DWORD n);
void        rr_driver_cmd(const char* arg, void (*send)(const char*));

#ifdef __cplusplus
}
#endif
#endif