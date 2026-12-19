/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * attach_win.h - -attach NAME: this vslop's screen and input for a viewer in
 * another process (vslop-manager.exe's "Open screen"), so a VM running
 * headless (-display none, or as a Windows service) can be looked at and
 * used, and the viewer closed again, while the VM runs on. The protocol is
 * src/attach.h; this file is its Windows transport:
 *
 *   \\.\pipe\vslop-attach-NAME    one viewer at a time: vslop sends an
 *                                 AttHello, the viewer sends AttMsg input
 *   Global\vslop-screen-NAME      the screen (shared memory, attach.h's
 *   (or Local\ ...)               layout); its name is in the AttHello.
 *                                 Global\ when vslop may create global
 *                                 objects (a service, an administrator),
 *                                 so a viewer in the user's session finds a
 *                                 service's screen in session 0; else Local\
 *
 * Who may attach: both objects get an access list with only SYSTEM, the
 * Administrators and the VM's owner - -attach-owner SID (the manager passes
 * the installing user's when it makes a service), or the user vslop runs
 * as. A viewer can do what a keyboard and a mouse at this VM could do, and
 * read its screen; nothing else (attach.h checks every message).
 * The pipe is made with FILE_FLAG_FIRST_PIPE_INSTANCE and the section must
 * not exist yet: if another process already holds either name, -attach is
 * refused (stderr) rather than shared with it. Remote pipe clients are
 * rejected.
 *
 * Threads: the pipe has its own thread (input goes in through the same
 * locked entry points as the window's and the control port's); the screen
 * is published from timer_thread() (att_step(), every 1 ms, at most 60
 * pictures a second, only while a viewer is connected).
 */
#include "attach.h"
#include <sddl.h>

static struct {
    int on;
    char name[ATT_NAME_MAX + 1];
    const char *owner;            /* -attach-owner SID, or NULL: this process's user */
    HANDLE sect, pipe;
    void *block;
    AttPub pub;
    wchar_t sect_name[96];
    volatile LONG viewer;         /* a viewer is connected */
    volatile LONG full;           /* publish the whole picture next time */
    uint8_t held[2][128];         /* keys this viewer holds down: released when it goes */
    uint8_t mods;                 /* Shift/Ctrl/Alt held, for the BIOS key word */
    int mx, my;                   /* last pointer position in screen pixels (PS/2: relative moves) */
    int tx, ty;                   /* ... and as the tablet's 0-32767 */
} att;

static void *att_grow(void *p, size_t n) { return realloc(p, n); }
static int att_dbg(void) { static int seen = -1, on; return debug_on("attach", &seen, &on); }

/* -attach NAME: 1 = ok */
static int att_parse_name(const char *s)
{
    if (!att_name_ok(s)) return 0;
    strcpy(att.name, s);
    att.on = 1;
    return 1;
}

/* The access list: SYSTEM, Administrators, the owner. *sd: LocalFree() it. */
static int att_security(SECURITY_ATTRIBUTES *sa, PSECURITY_DESCRIPTOR *sd)
{
    wchar_t owner[200];
    if (att.owner) {
        PSID sid = NULL;
        if (MultiByteToWideChar(CP_UTF8, 0, att.owner, -1, owner, 200) <= 0 ||
            wcsncmp(owner, L"S-1-", 4) || !ConvertStringSidToSidW(owner, &sid)) {
            fprintf(stderr, "vslop: -attach-owner: not a SID (S-1-...): %s\n", att.owner);
            return 0;
        }
        LocalFree(sid);
    } else {
        HANDLE tok;
        union { TOKEN_USER tu; uint8_t b[256]; } u;
        DWORD n = 0;
        wchar_t *s = NULL;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return 0;
        int ok = GetTokenInformation(tok, TokenUser, &u, sizeof u, &n) && ConvertSidToStringSidW(u.tu.User.Sid, &s);
        CloseHandle(tok);
        if (!ok) return 0;
        wcsncpy(owner, s, 199); owner[199] = 0;
        LocalFree(s);
    }
    wchar_t sddl[320];
    _snwprintf(sddl, 319, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;%ls)", owner);
    sddl[319] = 0;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, sd, NULL)) return 0;
    sa->nLength = sizeof *sa;
    sa->lpSecurityDescriptor = *sd;
    sa->bInheritHandle = FALSE;
    return 1;
}

static DWORD WINAPI att_pipe_thread(LPVOID unused);

/* After option parsing: make the section and the pipe. 0 = -attach is off
 * (the reason went to stderr); the VM runs anyway. */
static int att_start(void)
{
    if (!att.on) return 1;
    att.on = 0;
    SECURITY_ATTRIBUTES sa;
    PSECURITY_DESCRIPTOR sd = NULL;
    if (!att_security(&sa, &sd)) { fprintf(stderr, "vslop: -attach: cannot build the access list (%lu)\n", GetLastError()); return 0; }
    const wchar_t *ns[2] = { L"Global\\", L"Local\\" };
    for (int i = 0; i < 2 && !att.sect; i++) {
        _snwprintf(att.sect_name, 95, L"%lsvslop-screen-%hs", ns[i], att.name);
        att.sect_name[95] = 0;
        HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, (DWORD)((uint64_t)ATT_SECTION_SIZE >> 32),
                                      (DWORD)ATT_SECTION_SIZE, att.sect_name);
        DWORD e = GetLastError();
        if (h && e == ERROR_ALREADY_EXISTS) {
            CloseHandle(h);
            fprintf(stderr, "vslop: -attach %s: %ls already exists (another vslop with this name?): no attaching\n", att.name, att.sect_name);
            LocalFree(sd);
            return 0;
        }
        if (h) att.sect = h;
    }
    if (!att.sect) { fprintf(stderr, "vslop: -attach: cannot make the screen's shared memory (%lu)\n", GetLastError()); LocalFree(sd); return 0; }
    att.block = MapViewOfFile(att.sect, FILE_MAP_WRITE, 0, 0, ATT_SECTION_SIZE);
    if (!att.block) { fprintf(stderr, "vslop: -attach: cannot map the screen (%lu)\n", GetLastError()); LocalFree(sd); return 0; }
    att_pub_init(&att.pub, att.block);
    wchar_t pn[96];
    _snwprintf(pn, 95, L"\\\\.\\pipe\\vslop-attach-%hs", att.name);
    pn[95] = 0;
    att.pipe = CreateNamedPipeW(pn, PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                1, 4096, 4096, 0, &sa);
    LocalFree(sd);
    if (att.pipe == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "vslop: -attach %s: cannot make %ls (%lu%s): no attaching\n", att.name, pn, GetLastError(),
                GetLastError() == ERROR_ACCESS_DENIED ? ": in use by another process" : "");
        return 0;
    }
    att.on = 1;
    CreateThread(NULL, 0, att_pipe_thread, NULL, 0, NULL);
    fprintf(stderr, "vslop: -attach %s: screen %ls, input \\\\.\\pipe\\vslop-attach-%s\n", att.name, att.sect_name, att.name);
    return 1;
}

/* ---- input from the viewer */
static void att_key(uint8_t sc, int ext, int down)
{
    att.held[ext][sc] = (uint8_t)down;
    uint8_t bit = sc == 0x2A || sc == 0x36 ? 1 : sc == 0x1D ? 2 : sc == 0x38 ? 4 : 0;
    if (bit) att.mods = (uint8_t)(down ? att.mods | bit : att.mods & ~bit);
    if (input_kbd_active()) { input_kbd_scan(sc, ext, down); return; }
    if (!down) input_kbd_release(sc, ext);              /* went down there: comes up there too */
    kbd_raw(sc, ext, down, down ? ctl_key_word(sc, ext, att.mods) : 0);
}
static void att_release_all(void)
{
    for (int e = 0; e < 2; e++)
        for (int s = 1; s < 128; s++)
            if (att.held[e][s]) att_key((uint8_t)s, e, 0);
    if (input_tablet_present()) input_tablet_event(att.tx, att.ty, 0, 0);
    ATOM_XCHG(&m_btn, 0);
    kick();
}
static void att_input(const AttMsg *m)
{
    if (!att_msg_ok(m)) return;
    switch (m->type) {
    case ATT_KEY: att_key(m->a, m->b, m->c); break;
    case ATT_RELEASE: att_release_all(); break;
    case ATT_POWER: pm_power_button(); break;
    case ATT_POINTER:
        if (input_tablet_active()) {
            input_tablet_event(m->x, m->y, m->a, (int8_t)m->b);
        } else {   /* the PS/2 mouse: relative moves, from the last position */
            int sw, sh;
            ctl_screen_size(&sw, &sh);
            int x = (int)((int64_t)m->x * (sw - 1) / 32767), y = (int)((int64_t)m->y * (sh - 1) / 32767);
            ATOM_XCHG(&acc_dx, ATOM_XCHG(&acc_dx, 0) + (x - att.mx));
            ATOM_XCHG(&acc_dy, ATOM_XCHG(&acc_dy, 0) + (y - att.my));
            ATOM_XCHG(&m_btn, m->a);
            kick();
            att.mx = x; att.my = y;
            return;
        }
        att.tx = m->x; att.ty = m->y;
        break;
    }
}

static DWORD WINAPI att_pipe_thread(LPVOID unused)
{
    (void)unused;
    for (;;) {
        if (!ConnectNamedPipe(att.pipe, NULL) && GetLastError() != ERROR_PIPE_CONNECTED) { Sleep(200); continue; }
        AttHello hi;
        memset(&hi, 0, sizeof hi);
        hi.magic = ATT_MAGIC; hi.version = ATT_VERSION; hi.section_size = (uint32_t)ATT_SECTION_SIZE;
        for (int i = 0; i < 95 && att.sect_name[i]; i++) hi.section[i] = (uint16_t)att.sect_name[i];
        DWORD n;
        if (WriteFile(att.pipe, &hi, sizeof hi, &n, NULL) && n == sizeof hi) {
            memset(att.held, 0, sizeof att.held);
            att.mods = 0;
            InterlockedExchange(&att.full, 1);
            InterlockedExchange(&att.viewer, 1);
            att.pub.hdr->viewer = 1;
            if (att_dbg()) fprintf(stderr, "attach: a viewer connected\n");
            for (;;) {
                AttMsg m;
                if (!ReadFile(att.pipe, &m, sizeof m, &n, NULL) || n != sizeof m) break;   /* gone, or not our protocol */
                att_input(&m);
            }
            InterlockedExchange(&att.viewer, 0);
            att.pub.hdr->viewer = 0;
            att_release_all();
            if (att_dbg()) fprintf(stderr, "attach: the viewer left\n");
        }
        FlushFileBuffers(att.pipe);
        DisconnectNamedPipe(att.pipe);
    }
    return 0;
}

/* ---- the screen, from timer_thread(): every 1 ms */
static void att_step(void)
{
    static uint64_t next, beat;
    if (!att.on) return;
    uint64_t t = host_ns();
    if (t >= beat) { att.pub.hdr->heartbeat++; beat = t + 100000000ull; }
    if (!att.viewer || t < next) return;
    next = t + 1000000000ull / 60;
    int w, h;
    display_size(&w, &h);
    uint32_t *buf = att_pub_buffer(&att.pub, w, h, att_grow);
    if (!buf) return;
    display_render(buf, w, h, GetTickCount() | 1);
    if (InterlockedExchange(&att.full, 0)) att.pub.pw = att.pub.ph = 0;   /* a new viewer: everything */
    att_pub_commit(&att.pub, w, h, input_tablet_active());
}

/* vslop is ending: tell a viewer. */
static void att_end(void)
{
    if (att.on && att.pub.hdr) att.pub.hdr->state = ATT_ENDED;
}
