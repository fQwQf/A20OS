#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>

static volatile int g_zero_divisor = 0;

typedef struct {
    volatile LONG *counter;
    volatile DWORD *shared_slots;
    DWORD index;
} worker_arg_t;

__attribute__((noinline))
static int trigger_div_zero(void) {
    return 42 / g_zero_divisor;
}

__attribute__((noinline))
static void trigger_access_violation(void) {
    volatile int *bad = NULL;
    *bad = 0x5A5A;
}

static DWORD WINAPI worker_thread(LPVOID param) {
    worker_arg_t *arg = (worker_arg_t *)param;
    arg->shared_slots[arg->index] = 0xA200U + arg->index;
    InterlockedIncrement(arg->counter);
    return 0;
}

static int test_file_io(void) {
    char tmp_dir[MAX_PATH], path[MAX_PATH];
    DWORD n = GetTempPathA(sizeof(tmp_dir), tmp_dir);
    if (n == 0 || n >= sizeof(tmp_dir)) {
        snprintf(path, sizeof(path), "win64_probe_%lu.tmp",
                 (unsigned long)GetCurrentProcessId());
    } else {
        snprintf(path, sizeof(path), "%swin64_probe_%lu.tmp",
                 tmp_dir, (unsigned long)GetCurrentProcessId());
    }

    HANDLE hf = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) {
        printf("FAIL file CreateFileA err=%lu\n", (unsigned long)GetLastError());
        return 1;
    }

    const char payload[] = "A20OS_WINE64_FILE_IO_OK";
    DWORD written = 0, readn = 0;
    if (!WriteFile(hf, payload, sizeof(payload) - 1, &written, NULL) ||
        written != sizeof(payload) - 1) {
        printf("FAIL file WriteFile err=%lu\n", (unsigned long)GetLastError());
        CloseHandle(hf);
        DeleteFileA(path);
        return 1;
    }

    if (SetFilePointer(hf, 0, NULL, FILE_BEGIN) == INVALID_SET_FILE_POINTER) {
        printf("FAIL file SetFilePointer err=%lu\n", (unsigned long)GetLastError());
        CloseHandle(hf);
        DeleteFileA(path);
        return 1;
    }

    char buf[64] = {0};
    if (!ReadFile(hf, buf, sizeof(payload) - 1, &readn, NULL) ||
        readn != sizeof(payload) - 1 ||
        memcmp(buf, payload, sizeof(payload) - 1) != 0) {
        printf("FAIL file ReadFile/verify err=%lu\n", (unsigned long)GetLastError());
        CloseHandle(hf);
        DeleteFileA(path);
        return 1;
    }

    CloseHandle(hf);
    if (!DeleteFileA(path)) {
        printf("FAIL file DeleteFileA err=%lu\n", (unsigned long)GetLastError());
        return 1;
    }

    printf("OK file_io\n");
    return 0;
}

#ifndef _WIN64
static volatile DWORD g_veh_expected = 0;
static volatile DWORD g_veh_caught = 0;

static LONG CALLBACK probe_veh_handler(PEXCEPTION_POINTERS ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (g_veh_expected && code == g_veh_expected) {
        g_veh_caught = code;
        /* PAGE_GUARD is cleared by the OS on fault; resuming retries the load. */
        if (code == EXCEPTION_GUARD_PAGE)
            return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif

static int test_page_guard_seh(void) {
    volatile DWORD *page = (volatile DWORD *)VirtualAlloc(
        NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!page) {
        printf("FAIL page_guard VirtualAlloc err=%lu\n", (unsigned long)GetLastError());
        return 1;
    }

    page[0] = 0x12345678u;
    DWORD old_prot = 0;
    if (!VirtualProtect((LPVOID)page, 4096, PAGE_READWRITE | PAGE_GUARD, &old_prot)) {
        printf("FAIL page_guard VirtualProtect err=%lu\n", (unsigned long)GetLastError());
        VirtualFree((LPVOID)page, 0, MEM_RELEASE);
        return 1;
    }

    DWORD code = 0;
    volatile DWORD val = 0;
#ifdef _WIN64
    __try {
        val = page[0];
    } __except (GetExceptionCode() == EXCEPTION_GUARD_PAGE
                    ? EXCEPTION_EXECUTE_HANDLER
                    : EXCEPTION_CONTINUE_SEARCH) {
        code = GetExceptionCode();
    }
#else
    g_veh_expected = EXCEPTION_GUARD_PAGE;
    g_veh_caught = 0;
    PVOID vh = AddVectoredExceptionHandler(1, probe_veh_handler);
    val = page[0];
    if (vh) RemoveVectoredExceptionHandler(vh);
    code = g_veh_caught;
    g_veh_expected = 0;
#endif

    if (code != EXCEPTION_GUARD_PAGE || code != STATUS_GUARD_PAGE_VIOLATION) {
        printf("FAIL page_guard code=0x%08lx\n", (unsigned long)code);
        VirtualFree((LPVOID)page, 0, MEM_RELEASE);
        return 1;
    }

    /* Second access must succeed without faulting (one-shot guard cleared). */
    val = page[0];
    page[1] = 0xCAFEBABEu;
    if (val != 0x12345678u || page[1] != 0xCAFEBABEu) {
        printf("FAIL page_guard second_access val=0x%08lx\n", (unsigned long)val);
        VirtualFree((LPVOID)page, 0, MEM_RELEASE);
        return 1;
    }

    VirtualFree((LPVOID)page, 0, MEM_RELEASE);
    printf("OK page_guard_seh\n");
    return 0;
}

static int is_arm64_native_host(void) {
    typedef BOOL (WINAPI *pIsWow64Process2)(HANDLE, USHORT *, USHORT *);
    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    pIsWow64Process2 fn = k32 ? (pIsWow64Process2)GetProcAddress(k32, "IsWow64Process2") : NULL;
    USHORT proc_m = 0, native_m = 0;
    if (fn && fn(GetCurrentProcess(), &proc_m, &native_m) && native_m == 0xAA64)
        return 1;
    return 0;
}

static int test_explicit_seh(void) {
#ifdef _WIN64
    DWORD av_code = 0, div_code = 0, raise_code = 0;

    __try {
        trigger_access_violation();
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION
                    ? EXCEPTION_EXECUTE_HANDLER
                    : EXCEPTION_CONTINUE_SEARCH) {
        av_code = GetExceptionCode();
    }
    if (av_code != EXCEPTION_ACCESS_VIOLATION) {
        printf("FAIL seh_av code=0x%08lx\n", (unsigned long)av_code);
        return 1;
    }

    __try {
        RaiseException(0xE000A201u, 0, 0, NULL);
    } __except (GetExceptionCode() == 0xE000A201u
                    ? EXCEPTION_EXECUTE_HANDLER
                    : EXCEPTION_CONTINUE_SEARCH) {
        raise_code = GetExceptionCode();
    }
    if (raise_code != 0xE000A201u) {
        printf("FAIL seh_raise code=0x%08lx\n", (unsigned long)raise_code);
        return 1;
    }

    if (!is_arm64_native_host()) {
        __try {
            volatile int x = trigger_div_zero();
            (void)x;
        } __except (GetExceptionCode() == EXCEPTION_INT_DIVIDE_BY_ZERO
                        ? EXCEPTION_EXECUTE_HANDLER
                        : EXCEPTION_CONTINUE_SEARCH) {
            div_code = GetExceptionCode();
        }
        if (div_code != EXCEPTION_INT_DIVIDE_BY_ZERO) {
            printf("FAIL seh_divzero code=0x%08lx\n", (unsigned long)div_code);
            return 1;
        }
    }
#else
    (void)is_arm64_native_host;
    (void)trigger_access_violation;
    (void)trigger_div_zero;
#endif

    printf("OK explicit_seh\n");
    return 0;
}

static int test_threads(void) {
    volatile LONG counter = 0;
    volatile DWORD shared_slots[4] = {0, 0, 0, 0};
    worker_arg_t args[4];
    HANDLE threads[4];

    for (DWORD i = 0; i < 4; i++) {
        args[i].counter = &counter;
        args[i].shared_slots = shared_slots;
        args[i].index = i;
        threads[i] = CreateThread(NULL, 0, worker_thread, &args[i], 0, NULL);
        if (!threads[i]) {
            printf("FAIL threads CreateThread(%lu) err=%lu\n",
                   (unsigned long)i, (unsigned long)GetLastError());
            for (DWORD j = 0; j < i; j++) {
                CloseHandle(threads[j]);
            }
            return 1;
        }
    }

    DWORD wr = WaitForMultipleObjects(4, threads, TRUE, INFINITE);
    for (DWORD i = 0; i < 4; i++) {
        CloseHandle(threads[i]);
    }

    if (wr != WAIT_OBJECT_0 || counter != 4) {
        printf("FAIL threads wait=0x%lx counter=%ld\n",
               (unsigned long)wr, (long)counter);
        return 1;
    }

    for (DWORD i = 0; i < 4; i++) {
        if (shared_slots[i] != 0xA200U + i) {
            printf("FAIL threads slot[%lu]=0x%lx\n",
                   (unsigned long)i, (unsigned long)shared_slots[i]);
            return 1;
        }
    }

    printf("OK threads\n");
    return 0;
}

int main(void) {
    if (test_file_io() != 0) return 10;
    if (test_page_guard_seh() != 0) return 20;
    if (test_explicit_seh() != 0) return 30;
    if (test_threads() != 0) return 40;
#ifdef _WIN64
    printf("WIN64_CONSOLE_PROBE: PASS\n");
#else
    printf("WIN32_CONSOLE_PROBE: PASS\n");
#endif
    fflush(stdout);
    return 0;
}
