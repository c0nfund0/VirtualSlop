/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * service_win.h - -service NAME: vslop as a Windows service, started by the
 * Service Control Manager (vslop-manager.exe installs it; see README.md
 * "VMs as Windows services"). The VM runs headless (as -display none);
 * -attach shows it in a viewer.
 *
 *   start     the SCM starts "vslop.exe -service NAME -config DIR\vm.cfg
 *             -display none -attach NAME ...". vslop reports RUNNING once
 *             the machine is set up; its working folder becomes the folder
 *             of the -config file (the SCM starts services in System32),
 *             and stdout/stderr go to service.log there (the old one kept
 *             as service.log.old: two runs at most, never growing past
 *             SVC_LOG_MAX - this is written on the user's disk for as long
 *             as the VM runs).
 *   stop      SERVICE_CONTROL_STOP, and PRESHUTDOWN when Windows itself
 *             shuts down: the guest agent, else the ACPI power button
 *             (ctl/agent.h agent_clean_shutdown()), so the guest shuts
 *             down cleanly; if it has not switched
 *             itself off within -service-timeout SECONDS (default 120),
 *             vslop switches it off. STOP_PENDING is reported with a
 *             moving checkpoint meanwhile, so the SCM does not give up.
 *   the end   however vslop ends - the guest powered off, an error - it
 *             reports STOPPED (with the exit code) before the process
 *             goes: vslop.c's vslop_exit() calls svc_exit() first.
 *
 * The COM1 console is not written to the log unless -serial tcp: gives it
 * a port (a Windows guest's EMS console would fill it).
 */

#include <io.h>

#define SVC_LOG_MAX (8u << 20)
#ifndef SERVICE_ACCEPT_PRESHUTDOWN       /* Vista and later; older MinGW headers want _WIN32_WINNT for them */
#define SERVICE_ACCEPT_PRESHUTDOWN  0x00000100
#endif
#ifndef SERVICE_CONTROL_PRESHUTDOWN
#define SERVICE_CONTROL_PRESHUTDOWN 0x0000000F
#endif

static struct {
    int on;
    wchar_t name[ATT_NAME_MAX + 1];
    SERVICE_STATUS_HANDLE h;
    SERVICE_STATUS st;
    unsigned timeout;            /* -service-timeout: seconds the guest gets to shut down */
    volatile LONG stopping;
    int argc;
    char **argv;
    int (*main_fn)(int, char **);
} svc = { 0, { 0 }, NULL, { 0 }, 120, 0, 0, NULL, NULL };

static void svc_report(DWORD state, DWORD exit_code, DWORD wait_ms)
{
    if (!svc.h) return;
    svc.st.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    svc.st.dwCurrentState = state;
    svc.st.dwControlsAccepted = state == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_PRESHUTDOWN : 0;
    svc.st.dwWin32ExitCode = exit_code ? ERROR_SERVICE_SPECIFIC_ERROR : NO_ERROR;
    svc.st.dwServiceSpecificExitCode = exit_code;
    svc.st.dwWaitHint = wait_ms;
    if (state == SERVICE_RUNNING || state == SERVICE_STOPPED) svc.st.dwCheckPoint = 0;
    else svc.st.dwCheckPoint++;
    SetServiceStatus(svc.h, &svc.st);
}

/* vslop_exit()'s hook: the process is about to end. */
static void svc_exit(unsigned code)
{
    if (!svc.on) return;
    fflush(stdout); fflush(stderr);
    svc_report(SERVICE_STOPPED, code, 0);
}

/* While stopping: keep telling the SCM that it is going on. */
static DWORD WINAPI svc_pending_thread(LPVOID unused)
{
    (void)unused;
    for (;;) {
        svc_report(SERVICE_STOP_PENDING, 0, 10000);
        Sleep(3000);
    }
    return 0;
}

static DWORD WINAPI svc_handler(DWORD ctl, DWORD type, LPVOID data, LPVOID ctx)
{
    (void)type; (void)data; (void)ctx;
    switch (ctl) {
    case SERVICE_CONTROL_INTERROGATE: return NO_ERROR;
    case SERVICE_CONTROL_STOP:
    case SERVICE_CONTROL_PRESHUTDOWN:
    case SERVICE_CONTROL_SHUTDOWN:
        if (!InterlockedExchange(&svc.stopping, 1)) {
            fprintf(stderr, "vslop: service %s: shutting the guest down (its agent, else the power button); switching off in %u s unless the guest does first\n",
                    ctl == SERVICE_CONTROL_STOP ? "stop" : "shutdown", svc.timeout);
            svc_report(SERVICE_STOP_PENDING, 0, 10000);
            CreateThread(NULL, 0, svc_pending_thread, NULL, 0, NULL);
            agent_clean_shutdown(svc.timeout, NULL);   /* waits up to AGENT_REPLY_MS for the agent */
        }
        return NO_ERROR;
    default:
        return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

/* stdout and stderr to service.log in the working folder (the last run's,
 * or the part before a restart at SVC_LOG_MAX, kept as service.log.old). */
static void svc_log_open(void)
{
    fflush(stdout); fflush(stderr);
    if (freopen("NUL", "w", stderr)) _dup2(_fileno(stderr), _fileno(stdout));   /* let go of the old file */
    MoveFileExW(L"service.log", L"service.log.old", MOVEFILE_REPLACE_EXISTING);
    if (!_wfreopen(L"service.log", L"w", stderr)) return;
    setvbuf(stderr, NULL, _IONBF, 0);
    _dup2(_fileno(stderr), _fileno(stdout));
    setvbuf(stdout, NULL, _IONBF, 0);
    HANDLE h = (HANDLE)_get_osfhandle(_fileno(stderr));
    SetStdHandle(STD_ERROR_HANDLE, h);
    SetStdHandle(STD_OUTPUT_HANDLE, h);
}
/* Called from the timer thread now and then: a log past SVC_LOG_MAX starts
 * again (the earlier part kept as .old). */
static void svc_log_check(void)
{
    if (!svc.on) return;
    long n = ftell(stderr);
    if (n >= 0 && (unsigned long)n > SVC_LOG_MAX) svc_log_open();
}

/* The config file's folder: the service's working folder. */
static void svc_chdir(int argc, char **argv)
{
    for (int i = 1; i + 1 < argc; i++)
        if (!strcmp(argv[i], "-config")) {
            wchar_t w[MAX_PATH * 2];
            if (MultiByteToWideChar(CP_UTF8, 0, argv[i + 1], -1, w, MAX_PATH * 2) <= 0) return;
            wchar_t *s = wcsrchr(w, L'\\');
            if (s) { *s = 0; SetCurrentDirectoryW(w); }
            return;
        }
}

static VOID WINAPI svc_main(DWORD n, LPWSTR *args)
{
    (void)n; (void)args;
    svc.h = RegisterServiceCtrlHandlerExW(svc.name, svc_handler, NULL);
    if (!svc.h) return;
    svc_report(SERVICE_START_PENDING, 0, 30000);
    svc_chdir(svc.argc, svc.argv);
    svc_log_open();
    fprintf(stderr, "vslop: service %ls starting\n", svc.name);
    svc.main_fn(svc.argc, svc.argv);   /* returns only through vslop_exit() */
}

/* Called first thing in main(): with -service NAME, hand the process to the
 * SCM, which calls svc_main() on its own thread; vslop's main runs there.
 * Returns -1 if this is not a service start (main goes on as usual), else
 * the exit code. -service-timeout SEC is read here too. */
static int svc_dispatch(int argc, char **argv, int (*main_fn)(int, char **))
{
    const char *name = NULL;
    for (int i = 1; i + 1 < argc; i++) {
        if (!strcmp(argv[i], "-service")) name = argv[i + 1];
        if (!strcmp(argv[i], "-service-timeout")) {
            long t = strtol(argv[i + 1], NULL, 10);
            svc.timeout = t >= 5 && t <= 3600 ? (unsigned)t : 120;
        }
    }
    if (!name) return -1;
    if (!att_name_ok(name)) { fprintf(stderr, "vslop: -service NAME: letters, digits, - _ . (at most %d)\n", ATT_NAME_MAX); return 1; }
    MultiByteToWideChar(CP_UTF8, 0, name, -1, svc.name, ATT_NAME_MAX + 1);
    svc.on = 1;
    svc.argc = argc; svc.argv = argv; svc.main_fn = main_fn;
    SERVICE_TABLE_ENTRYW t[2] = { { svc.name, svc_main }, { NULL, NULL } };
    if (!StartServiceCtrlDispatcherW(t)) {
        DWORD e = GetLastError();
        fprintf(stderr, "vslop: -service: %s (%lu)\n", e == ERROR_FAILED_SERVICE_CONTROLLER_CONNECT ?
                "not started by the Service Control Manager; install the service with vslop-manager" : "the SCM refused", e);
        return 1;
    }
    return 0;
}
