/* Portable pure-C worker thread dispatch for CPU-bound batch kernels. */
#include "pg_threads.h"
#include <stdlib.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <process.h>

typedef struct {
    void (*fn)(int, void *);
    void *ctx;
    int worker;
} WinWorkerArg;

static unsigned __stdcall win_worker_entry(void *arg)
{
    WinWorkerArg *a = (WinWorkerArg *)arg;
    a->fn(a->worker, a->ctx);
    return 0;
}

int lp_pg_default_workers(void)
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    int n = (int)si.dwNumberOfProcessors;
    if (n < 1) n = 1;
    if (n > 8) n = 8;
    return n;
}

void lp_pg_parallel_run(int nworkers, void (*fn)(int worker, void *ctx), void *ctx)
{
    if (nworkers <= 1) {
        fn(0, ctx);
        return;
    }
    if (nworkers > 16) nworkers = 16;
    HANDLE handles[16];
    WinWorkerArg args[16];
    int spawned = 0;
    for (int w = 1; w < nworkers; w++) {
        args[w].fn = fn;
        args[w].ctx = ctx;
        args[w].worker = w;
        uintptr_t h = _beginthreadex(NULL, 0, win_worker_entry, &args[w], 0, NULL);
        if (h) {
            handles[spawned++] = (HANDLE)h;
        } else {
            /* Fall back inline on thread creation failure so all slices still run. */
            fn(w, ctx);
        }
    }
    fn(0, ctx);
    if (spawned > 0) {
        WaitForMultipleObjects((DWORD)spawned, handles, TRUE, INFINITE);
        for (int i = 0; i < spawned; i++) CloseHandle(handles[i]);
    }
}

#else
#include <pthread.h>
#include <unistd.h>

typedef struct {
    void (*fn)(int, void *);
    void *ctx;
    int worker;
} PosixWorkerArg;

static void *posix_worker_entry(void *arg)
{
    PosixWorkerArg *a = (PosixWorkerArg *)arg;
    a->fn(a->worker, a->ctx);
    return NULL;
}

int lp_pg_default_workers(void)
{
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n < 1) n = 1;
    if (n > 8) n = 8;
    return (int)n;
}

void lp_pg_parallel_run(int nworkers, void (*fn)(int worker, void *ctx), void *ctx)
{
    if (nworkers <= 1) {
        fn(0, ctx);
        return;
    }
    if (nworkers > 16) nworkers = 16;
    pthread_t tids[16];
    PosixWorkerArg args[16];
    int spawned = 0;
    for (int w = 1; w < nworkers; w++) {
        args[w].fn = fn;
        args[w].ctx = ctx;
        args[w].worker = w;
        if (pthread_create(&tids[spawned], NULL, posix_worker_entry, &args[w]) == 0) {
            spawned++;
        } else {
            fn(w, ctx);
        }
    }
    fn(0, ctx);
    for (int i = 0; i < spawned; i++) pthread_join(tids[i], NULL);
}
#endif
