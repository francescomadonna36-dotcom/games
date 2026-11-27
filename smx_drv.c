/* drv/smx_drv.c - driver kernel SmxRing.
 *
 * Device  \Device\SmxRing<N>   symlink \DosDevices\SmxRing
 * Token   HKLM\SYSTEM\SmxRing\RingToken (REG_DWORD volatile)
 * IOCTL   METHOD_BUFFERED, magic 0x3B, struttura DRVCMD
 *
 * 0x3B002404 READ         in DRVCMD, out bytes, Information = size
 * 0x3B002408 BASE         out ULONG_PTR image base del target
 * 0x3B002410 WRITE        in DRVCMD + bytes
 * 0x3B002414 PEB          out ULONG_PTR PEB del target
 * 0x3B002418 REGION       in address, out base/size/state/protect/type
 * 0x3B00241C BATCH        in BATCH_REQ, out dati + flag per item
 * 0x3B002420 HIDE         successo, unlink non implementato
 * 0x3B002424 ALLOC        address = protect, size = size, out ULONG_PTR
 * 0x3B002434 GET_CONTEXT  size = tid, out RR_CTX_WIRE
 */
#include <ntifs.h>

#define SMX_MAX_INDEX 8
#define SMX_SYMLINK   L"\\DosDevices\\SmxRing"
#define SMX_DEVICE    L"\\Device\\SmxRing0"
#define SMX_REG_PATH  L"\\Registry\\Machine\\SYSTEM\\SmxRing"

#define MKCTL(f) ((ULONG)((0x3Bu << 16) | ((f) << 2)))
#define IOCTL_READ        MKCTL(0x901)
#define IOCTL_BASE        MKCTL(0x902)
#define IOCTL_WRITE       MKCTL(0x904)
#define IOCTL_PEB         MKCTL(0x905)
#define IOCTL_REGION      MKCTL(0x906)
#define IOCTL_BATCH       MKCTL(0x907)
#define IOCTL_HIDE        MKCTL(0x908)
#define IOCTL_ALLOC       MKCTL(0x909)
#define IOCTL_GET_CONTEXT MKCTL(0x90D)

#define BATCH_MAX   64
#define SMX_MAX_IO  0x10000u
#define TRAP_SIZE   0x190

typedef struct { ULONG magic_key; ULONG process_id; ULONG_PTR address; SIZE_T size; } DRVCMD;

#pragma pack(push, 1)
typedef struct { ULONG64 address; ULONG size; ULONG offset; } BATCH_ITEM;
typedef struct {
    ULONG   magic_key;
    ULONG   process_id;
    ULONG   count;
    ULONG   total;
    BATCH_ITEM items[BATCH_MAX];
} BATCH_REQ;
typedef struct { ULONG64 rip, rsp, rbp, rflags; ULONG tid, ok; } RR_CTX_WIRE;
#pragma pack(pop)

/* Vista parziale del trap frame x64: servono solo gli offset. */
typedef struct _SMX_TRAP {
    ULONG64 pad[0x1F];
    ULONG64 Rip;
    ULONG64 SegCs;
    ULONG64 EFlags;
    ULONG64 Rsp;
} SMX_TRAP;

static const wchar_t* const g_names[SMX_MAX_INDEX] = {
    L"\\Device\\SmxRing0", L"\\Device\\SmxRing1", L"\\Device\\SmxRing2",
    L"\\Device\\SmxRing3", L"\\Device\\SmxRing4", L"\\Device\\SmxRing5",
    L"\\Device\\SmxRing6", L"\\Device\\SmxRing7"
};

static PDEVICE_OBJECT g_dev = NULL;
static BOOLEAN        g_link = FALSE;
static ULONG          g_token = 0;

static NTSTATUS smx_token_write(void) {
    UNICODE_STRING path, name;
    OBJECT_ATTRIBUTES oa;
    HANDLE key = NULL;
    LARGE_INTEGER t;
    NTSTATUS st;

    RtlInitUnicodeString(&path, SMX_REG_PATH);
    InitializeObjectAttributes(&oa, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);

    st = ZwCreateKey(&key, KEY_ALL_ACCESS, &oa, 0, NULL, REG_OPTION_VOLATILE, NULL);
    if (!NT_SUCCESS(st)) return st;

    KeQuerySystemTime(&t);
    g_token = ((ULONG)(t.LowPart ^ (t.HighPart * 2654435761u))) | 1u;

    RtlInitUnicodeString(&name, L"RingToken");
    st = ZwSetValueKey(key, &name, 0, REG_DWORD, &g_token, sizeof(g_token));
    ZwClose(key);
    return st;
}

static void smx_token_delete(void) {
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES oa;
    HANDLE key = NULL;

    RtlInitUnicodeString(&path, SMX_REG_PATH);
    InitializeObjectAttributes(&oa, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (NT_SUCCESS(ZwOpenKey(&key, DELETE, &oa))) {
        ZwDeleteKey(key);
        ZwClose(key);
    }
}

static NTSTATUS smx_pass(PDEVICE_OBJECT dev, PIRP irp) {
    UNREFERENCED_PARAMETER(dev);
    irp->IoStatus.Status = STATUS_SUCCESS;
    irp->IoStatus.Information = 0;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS smx_ctx(PVOID buf, ULONG outlen, SIZE_T tid, PIRP irp) {
    RR_CTX_WIRE* w = (RR_CTX_WIRE*)buf;
    PETHREAD th = NULL;
    CONTEXT ctx;
    NTSTATUS st;

    if (outlen < sizeof(RR_CTX_WIRE)) return STATUS_BUFFER_TOO_SMALL;
    RtlZeroMemory(w, sizeof(*w));

    st = PsLookupThreadByThreadId((HANDLE)tid, &th);
    if (!NT_SUCCESS(st)) return st;

    RtlZeroMemory(&ctx, sizeof(ctx));
    ctx.ContextFlags = CONTEXT_CONTROL;

    __try { st = PsGetContextThread(th, &ctx, KernelMode); }
    __except (EXCEPTION_EXECUTE_HANDLER) { st = STATUS_UNSUCCESSFUL; }

    if (NT_SUCCESS(st)) {
        w->rip = ctx.Rip;
        w->rsp = ctx.Rsp;
        w->rbp = ctx.Rbp;
        w->rflags = ctx.EFlags;
        w->tid = (ULONG)tid;
        w->ok = 1;
    }

    ObDereferenceObject(th);
    irp->IoStatus.Information = sizeof(*w);
    return STATUS_SUCCESS;
}

static NTSTATUS smx_alloc(PEPROCESS proc, PVOID buf, ULONG outlen, ULONG_PTR protect, SIZE_T size) {
    HANDLE h = NULL;
    PVOID base = NULL;
    SIZE_T want = size;
    NTSTATUS st;

    if (outlen < sizeof(ULONG_PTR) || !size) return STATUS_INVALID_PARAMETER;

    st = ObOpenObjectByPointer(proc, OBJ_KERNEL_HANDLE, NULL, PROCESS_ALL_ACCESS,
                               *PsProcessType, KernelMode, &h);
    if (!NT_SUCCESS(st)) return st;

    st = ZwAllocateVirtualMemory(h, &base, 0, &want, MEM_COMMIT | MEM_RESERVE, (ULONG)protect);
    ZwClose(h);
    if (!NT_SUCCESS(st)) return st;

    *(ULONG_PTR*)buf = (ULONG_PTR)base;
    return STATUS_SUCCESS;
}

static NTSTATUS smx_region(PEPROCESS proc, PVOID buf, ULONG outlen, ULONG_PTR addr, PIRP irp) {
    MEMORY_BASIC_INFORMATION mbi;
    SIZE_T got = 0;
    KAPC_STATE apc;
    NTSTATUS st;

    if (outlen < 32) return STATUS_BUFFER_TOO_SMALL;
    RtlZeroMemory(&mbi, sizeof(mbi));

    KeStackAttachProcess(proc, &apc);
    st = ZwQueryVirtualMemory(ZwCurrentProcess(), (PVOID)addr, MemoryBasicInformation,
                              &mbi, sizeof(mbi), &got);
    KeUnstackDetachProcess(&apc);
    if (!NT_SUCCESS(st)) return st;

    RtlZeroMemory(buf, 32);
    RtlCopyMemory((PUCHAR)buf + 0, &mbi.BaseAddress, 8);
    RtlCopyMemory((PUCHAR)buf + 8, &mbi.RegionSize, 8);
    RtlCopyMemory((PUCHAR)buf + 16, &mbi.State, 4);
    RtlCopyMemory((PUCHAR)buf + 20, &mbi.Protect, 4);
    RtlCopyMemory((PUCHAR)buf + 24, &mbi.Type, 4);
    irp->IoStatus.Information = 32;
    return STATUS_SUCCESS;
}

static NTSTATUS smx_batch(PEPROCESS proc, PVOID buf, ULONG inlen, ULONG outlen, PIRP irp) {
    BATCH_REQ* req = (BATCH_REQ*)buf;
    BATCH_ITEM items[BATCH_MAX];
    ULONG count, off = 0, i;
    PUCHAR data = (PUCHAR)buf;
    PUCHAR flags;

    if (inlen < sizeof(BATCH_REQ) || !req->count || req->count > BATCH_MAX)
        return STATUS_INVALID_PARAMETER;

    count = req->count;
    RtlCopyMemory(items, req->items, count * sizeof(BATCH_ITEM));

    for (i = 0; i < count; i++) off += items[i].size;
    if (outlen < off + count) return STATUS_BUFFER_TOO_SMALL;

    flags = data + off;
    for (i = 0; i < count; i++) {
        SIZE_T moved = 0;
        NTSTATUS s = STATUS_UNSUCCESSFUL;
        if (items[i].size && items[i].size <= SMX_MAX_IO)
            s = MmCopyVirtualMemory(proc, (PVOID)items[i].address, PsGetCurrentProcess(),
                                    data + items[i].offset, items[i].size, KernelMode, &moved);
        flags[i] = (NT_SUCCESS(s) && moved == items[i].size) ? 1 : 0;
    }

    irp->IoStatus.Information = off + count;
    return STATUS_SUCCESS;
}

static NTSTATUS smx_ioctl(PDEVICE_OBJECT dev, PIRP irp) {
    UNREFERENCED_PARAMETER(dev);

    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    PVOID  buf    = irp->AssociatedIrp.SystemBuffer;
    ULONG  inlen  = sp->Parameters.DeviceIoControl.InputBufferLength;
    ULONG  outlen = sp->Parameters.DeviceIoControl.OutputBufferLength;
    ULONG  code   = sp->Parameters.DeviceIoControl.IoControlCode;
    NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;
    PEPROCESS proc = NULL;
    SIZE_T moved = 0;
    DRVCMD* c;

    irp->IoStatus.Information = 0;

    if (!buf || inlen < sizeof(DRVCMD)) { st = STATUS_INVALID_PARAMETER; goto done; }

    c = (DRVCMD*)buf;
    if (c->magic_key != g_token) { st = STATUS_INVALID_PARAMETER; goto done; }

    if (code == IOCTL_HIDE) { st = STATUS_SUCCESS; goto done; }
    if (code == IOCTL_GET_CONTEXT) { st = smx_ctx(buf, outlen, c->size, irp); goto done; }

    if (!c->process_id) { st = STATUS_INVALID_PARAMETER; goto done; }
    st = PsLookupProcessByProcessId((HANDLE)(ULONG_PTR)c->process_id, &proc);
    if (!NT_SUCCESS(st)) goto done;

    switch (code) {
    case IOCTL_READ:
        if (!c->size || c->size > SMX_MAX_IO || outlen < c->size) { st = STATUS_INVALID_PARAMETER; break; }
        st = MmCopyVirtualMemory(proc, (PVOID)c->address, PsGetCurrentProcess(),
                                 buf, c->size, KernelMode, &moved);
        if (NT_SUCCESS(st)) irp->IoStatus.Information = moved;
        break;

    case IOCTL_WRITE: {
        SIZE_T have = inlen - sizeof(DRVCMD);
        if (!c->size || c->size > SMX_MAX_IO || have < c->size) { st = STATUS_INVALID_PARAMETER; break; }
        st = MmCopyVirtualMemory(PsGetCurrentProcess(), (PVOID)((PUCHAR)buf + sizeof(DRVCMD)),
                                 proc, (PVOID)c->address, c->size, KernelMode, &moved);
        break;
    }

    case IOCTL_BASE:
        if (outlen < sizeof(ULONG_PTR)) { st = STATUS_INVALID_PARAMETER; break; }
        *(ULONG_PTR*)buf = (ULONG_PTR)PsGetProcessSectionBaseAddress(proc);
        irp->IoStatus.Information = sizeof(ULONG_PTR);
        st = STATUS_SUCCESS;
        break;

    case IOCTL_PEB:
        if (outlen < sizeof(ULONG_PTR)) { st = STATUS_INVALID_PARAMETER; break; }
        *(ULONG_PTR*)buf = (ULONG_PTR)PsGetProcessPeb(proc);
        irp->IoStatus.Information = sizeof(ULONG_PTR);
        st = STATUS_SUCCESS;
        break;

    case IOCTL_REGION:
        st = smx_region(proc, buf, outlen, c->address, irp);
        break;

    case IOCTL_BATCH:
        st = smx_batch(proc, buf, inlen, outlen, irp);
        break;

    case IOCTL_ALLOC:
        st = smx_alloc(proc, buf, outlen, c->address, c->size);
        if (NT_SUCCESS(st)) irp->IoStatus.Information = sizeof(ULONG_PTR);
        break;

    default:
        st = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    ObDereferenceObject(proc);

done:
    irp->IoStatus.Status = st;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return st;
}

static VOID smx_unload(PDRIVER_OBJECT drv) {
    UNREFERENCED_PARAMETER(drv);
    UNICODE_STRING sym, dev;

    if (g_link) {
        RtlInitUnicodeString(&sym, SMX_SYMLINK);
        RtlInitUnicodeString(&dev, SMX_DEVICE);
        IoDeleteSymbolicLink(&sym);
    }
    if (g_dev) { IoDeleteDevice(g_dev); g_dev = NULL; }
    smx_token_delete();
}

NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING reg) {
    UNREFERENCED_PARAMETER(reg);

    UNICODE_STRING dev, sym;
    NTSTATUS st = STATUS_DEVICE_ALREADY_ATTACHED;
    int i;

    for (i = 0; i < SMX_MAX_INDEX; i++) {
        RtlInitUnicodeString(&dev, (PWSTR)g_names[i]);
        st = IoCreateDevice(drv, 0, &dev, FILE_DEVICE_UNKNOWN,
                            FILE_DEVICE_SECURE_OPEN, FALSE, &g_dev);
        if (NT_SUCCESS(st)) break;
        g_dev = NULL;
    }
    if (!g_dev) return st;

    g_dev->Flags |= DO_BUFFERED_IO;
    g_dev->Flags &= ~DO_DEVICE_INITIALIZING;

    RtlInitUnicodeString(&sym, SMX_SYMLINK);
    if (NT_SUCCESS(IoCreateSymbolicLink(&sym, &dev))) g_link = TRUE;

    st = smx_token_write();
    if (!NT_SUCCESS(st)) { smx_unload(drv); return st; }

    drv->MajorFunction[IRP_MJ_CREATE]         = smx_pass;
    drv->MajorFunction[IRP_MJ_CLOSE]          = smx_pass;
    drv->MajorFunction[IRP_MJ_DEVICE_CONTROL] = smx_ioctl;
    drv->DriverUnload = smx_unload;
    return STATUS_SUCCESS;
}