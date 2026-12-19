/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_capt_win.h - the manager's Captures window (toolbar button
 * "Captures"), included by src/manager_win.c (one translation unit).
 *
 * The selected VM's screenshots and recordings: the capture folder's
 * .png/.jpg/.jpeg/.mp4/.avi files with a thumbnail, kind, date and size,
 * newest first (a column header sorts by it), and Open, Rename, Delete
 * (to the Recycle Bin) and Show in folder. The rules for names and the
 * folder are in manager_capt.h, tested on Linux.
 *
 * Untrusted: the folder's contents (whoever can write into it). A name is
 * listed only if capt_name_ok() takes it (no control or direction
 * characters, no separators, bounded); every path is the folder plus such a
 * name, built here. Links and other reparse points are never listed, and
 * each action opens the file itself with FILE_FLAG_OPEN_REPARSE_POINT and
 * checks it again: Rename renames that open handle (no second lookup), a
 * thumbnail is decoded from that handle. Delete hands the path to the
 * shell's Recycle Bin right after the check (the shell deletes a link, not
 * its target). The listing stops at CAPT_MAX_FILES files and
 * CAPT_MAX_SEEN entries; thumbnails are made when the list shows a row,
 * only for files up to CAPT_THUMB_BYTES and pictures up to
 * CAPT_THUMB_PIXELS, and at most CAPT_THUMBS are kept (the oldest
 * dropped). Pictures are decoded by Windows' own WIC codecs (what Explorer
 * uses for the same folder); recordings get a drawn icon: no video is
 * decoded here.
 */
#define COBJMACROS
#include <wincodec.h>

#define CAPT_THUMBS       200               /* thumbnails kept in memory */
#define CAPT_THUMB_BYTES  (64u << 20)       /* larger files get the generic icon */
#define CAPT_THUMB_SIDE   16384u
#define CAPT_THUMB_PIXELS (64u << 20)       /* width x height */

/* WIC's identifiers, here so that no import library is needed (values from wincodec.h) */
static const GUID capt_clsid_wic = { 0xcacaf262, 0x9370, 0x4615, { 0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a } };
static const GUID capt_iid_wic = { 0xec5ec8a9, 0xc395, 0x4314, { 0x9c, 0x77, 0x54, 0xd7, 0xa9, 0x35, 0xff, 0x70 } };
static const GUID capt_pbgra = { 0x6fddc324, 0x4e03, 0x4bfe, { 0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x10 } };

typedef struct {
    VmItem *it, item;   /* it = &item, the window's own copy: g_vms is freed by every list_refresh() */
    wchar_t dir[WPATH];
    CaptFile *f;
    int n, cap, more, stopped;    /* more: files past CAPT_MAX_FILES; stopped: CAPT_MAX_SEEN reached */
    int sort_key, sort_desc;
    HIMAGELIST il;
    int tw, th, nslots, next_slot;
    int thumbs_made;              /* --selftest */
} CaptWin;
static CaptWin g_cw;
static IWICImagingFactory *g_wic;

/* the full path of listed file i */
static int capt_path_w(int i, wchar_t *out)
{
    wchar_t w[CAPT_NAME_MAX + 1];
    if (i < 0 || i >= g_cw.n || !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, g_cw.f[i].name, -1, w, CAPT_NAME_MAX + 1)) return 0;
    if (wcslen(g_cw.dir) + wcslen(w) + 2 >= WPATH) return 0;
    join_w(out, g_cw.dir, w);
    return 1;
}
/* Open a listed file without following a link; INVALID_HANDLE_VALUE when
 * it is not a plain file any more (gone, a directory, a reparse point) */
static HANDLE capt_open(const wchar_t *p, DWORD access, uint64_t *size)
{
    HANDLE h = CreateFileW(p, access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (h == INVALID_HANDLE_VALUE) return h;
    BY_HANDLE_FILE_INFORMATION bi;
    if (GetFileType(h) != FILE_TYPE_DISK || !GetFileInformationByHandle(h, &bi) ||
        (bi.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_DEVICE))) {
        CloseHandle(h);
        SetLastError(ERROR_CANT_ACCESS_FILE);
        return INVALID_HANDLE_VALUE;
    }
    if (size) *size = (uint64_t)bi.nFileSizeHigh << 32 | bi.nFileSizeLow;
    return h;
}

/* ------------------------------------------------------------ listing */
static void capt_scan(void)
{
    g_cw.n = g_cw.more = g_cw.stopped = 0;
    wchar_t pat[WPATH];
    if (!g_cw.dir[0] || wcslen(g_cw.dir) + 3 >= WPATH) return;
    join_w(pat, g_cw.dir, L"*");
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(pat, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, 0);
    if (h == INVALID_HANDLE_VALUE) return;
    int seen = 0;
    do {
        if (++seen > CAPT_MAX_SEEN) { g_cw.stopped = 1; break; }
        if (fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE)) continue;
        char u[CAPT_NAME_MAX + 1];
        if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, fd.cFileName, -1, u, sizeof u, NULL, NULL) || !capt_name_ok(u)) continue;
        if (g_cw.n >= CAPT_MAX_FILES) { g_cw.more++; continue; }
        if (g_cw.n == g_cw.cap) {
            int nc = g_cw.cap ? g_cw.cap * 2 : 64;
            if (nc > CAPT_MAX_FILES) nc = CAPT_MAX_FILES;
            CaptFile *nf = (CaptFile *)realloc(g_cw.f, (size_t)nc * sizeof *nf);
            if (!nf) { g_cw.stopped = 1; break; }
            g_cw.f = nf;
            g_cw.cap = nc;
        }
        CaptFile *c = &g_cw.f[g_cw.n++];
        memcpy(c->name, u, strlen(u) + 1);
        c->mtime = (uint64_t)fd.ftLastWriteTime.dwHighDateTime << 32 | fd.ftLastWriteTime.dwLowDateTime;
        c->size = (uint64_t)fd.nFileSizeHigh << 32 | fd.nFileSizeLow;
        c->kind = capt_kind(u);
        c->thumb = -1;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    capt_sort(g_cw.f, g_cw.n, g_cw.sort_key, g_cw.sort_desc);
}

/* ------------------------------------------------------------ thumbnails */
/* a tw x th 32-bit top-down DIB section, transparent */
static HBITMAP capt_dib(void **bits)
{
    BITMAPINFO bi;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = g_cw.tw; bi.bmiHeader.biHeight = -g_cw.th;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    HBITMAP b = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, bits, NULL, 0);
    if (b) memset(*bits, 0, (size_t)g_cw.tw * (size_t)g_cw.th * 4);
    return b;
}
/* one of the drawn icons in the middle of a thumbnail */
static HBITMAP capt_generic(int ic)
{
    void *bits = NULL, *ib = NULL;
    HBITMAP b = capt_dib(&bits);
    int px = g_cw.th * 3 / 4;
    HBITMAP icon = ui_icon_bitmap(ic, px, 0);
    BITMAP bm;
    if (b && icon && GetObject(icon, sizeof bm, &bm) && (ib = bm.bmBits) != NULL) {
        int x0 = (g_cw.tw - px) / 2, y0 = (g_cw.th - px) / 2;
        for (int y = 0; y < px; y++) memcpy((uint8_t *)bits + ((size_t)(y0 + y) * (size_t)g_cw.tw + (size_t)x0) * 4, (uint8_t *)ib + (size_t)y * (size_t)px * 4, (size_t)px * 4);
    }
    if (icon) DeleteObject(icon);
    return b;
}
/* listed picture i scaled into a thumbnail, from the handle checked by
 * capt_open(); NULL when it cannot be (too big, not a picture WIC reads) */
static HBITMAP capt_decode(int i)
{
    wchar_t p[WPATH];
    uint64_t size = 0;
    if (!capt_path_w(i, p)) return NULL;
    HANDLE fh = capt_open(p, GENERIC_READ, &size);
    if (fh == INVALID_HANDLE_VALUE) return NULL;
    HBITMAP out = NULL;
    IWICBitmapDecoder *dec = NULL;
    IWICBitmapFrameDecode *fr = NULL;
    IWICBitmapScaler *sc = NULL;
    IWICFormatConverter *cv = NULL;
    UINT w = 0, h = 0;
    if (!g_wic && FAILED(CoCreateInstance(&capt_clsid_wic, NULL, CLSCTX_INPROC_SERVER, &capt_iid_wic, (void **)&g_wic))) g_wic = NULL;
    if (g_wic && size && size <= CAPT_THUMB_BYTES &&
        SUCCEEDED(IWICImagingFactory_CreateDecoderFromFileHandle(g_wic, (ULONG_PTR)fh, NULL, WICDecodeMetadataCacheOnDemand, &dec)) &&
        SUCCEEDED(IWICBitmapDecoder_GetFrame(dec, 0, &fr)) && SUCCEEDED(IWICBitmapFrameDecode_GetSize(fr, &w, &h)) &&
        w && h && w <= CAPT_THUMB_SIDE && h <= CAPT_THUMB_SIDE && (uint64_t)w * h <= CAPT_THUMB_PIXELS) {
        UINT sw = (UINT)g_cw.tw, sh = (UINT)((uint64_t)h * (UINT)g_cw.tw / w);   /* fit, keeping the shape */
        if (sh > (UINT)g_cw.th) { sh = (UINT)g_cw.th; sw = (UINT)((uint64_t)w * (UINT)g_cw.th / h); }
        if (!sw) sw = 1;
        if (!sh) sh = 1;
        void *bits = NULL;
        if (SUCCEEDED(IWICImagingFactory_CreateBitmapScaler(g_wic, &sc)) &&
            SUCCEEDED(IWICBitmapScaler_Initialize(sc, (IWICBitmapSource *)fr, sw, sh, WICBitmapInterpolationModeFant)) &&
            SUCCEEDED(IWICImagingFactory_CreateFormatConverter(g_wic, &cv)) &&
            SUCCEEDED(IWICFormatConverter_Initialize(cv, (IWICBitmapSource *)sc, &capt_pbgra, WICBitmapDitherTypeNone, NULL, 0, WICBitmapPaletteTypeCustom)) &&
            (out = capt_dib(&bits)) != NULL) {
            UINT stride = (UINT)g_cw.tw * 4, x0 = ((UINT)g_cw.tw - sw) / 2, y0 = ((UINT)g_cw.th - sh) / 2;
            WICRect r = { 0, 0, (INT)sw, (INT)sh };
            if (FAILED(IWICFormatConverter_CopyPixels(cv, &r, stride, stride * (sh - 1) + sw * 4, (BYTE *)bits + (size_t)y0 * stride + (size_t)x0 * 4))) {
                DeleteObject(out);
                out = NULL;
            }
        }
    }
    if (cv) IWICFormatConverter_Release(cv);
    if (sc) IWICBitmapScaler_Release(sc);
    if (fr) IWICBitmapFrameDecode_Release(fr);
    if (dec) IWICBitmapDecoder_Release(dec);
    CloseHandle(fh);
    return out;
}
/* the image list index for listed file i: its thumbnail, made now if
 * there is none yet; 0 / 1 the generic picture / video */
static int capt_image(int i)
{
    CaptFile *c = &g_cw.f[i];
    if (!capt_is_picture(c->kind)) return 1;
    if (c->thumb >= 0) return 2 + c->thumb;
    if (c->thumb == -2) return 0;
    HBITMAP b = capt_decode(i);
    if (!b) { c->thumb = -2; return 0; }
    int s;
    if (g_cw.nslots < CAPT_THUMBS) {
        if (ImageList_Add(g_cw.il, b, NULL) < 0) { DeleteObject(b); c->thumb = -2; return 0; }
        s = g_cw.nslots++;
    } else {
        s = g_cw.next_slot;   /* the oldest: its file makes it again when shown */
        g_cw.next_slot = (g_cw.next_slot + 1) % CAPT_THUMBS;
        for (int k = 0; k < g_cw.n; k++) if (g_cw.f[k].thumb == s) g_cw.f[k].thumb = -1;
        ImageList_Replace(g_cw.il, 2 + s, b, NULL);
    }
    DeleteObject(b);
    c->thumb = s;
    g_cw.thumbs_made++;
    return 2 + s;
}

/* ------------------------------------------------------------ the window */
static int capt_sel(HWND d) { int i = ListView_GetNextItem(GetDlgItem(d, IDC_CA_LIST), -1, LVNI_SELECTED); return i < g_cw.n ? i : -1; }
static void capt_update(HWND d)
{
    int i = capt_sel(d);
    EnableWindow(GetDlgItem(d, IDC_CA_OPEN), i >= 0);
    EnableWindow(GetDlgItem(d, IDC_CA_RENAME), i >= 0);
    EnableWindow(GetDlgItem(d, IDC_CA_DELETE), i >= 0);
    char dir8[WPATH * 3], t[WPATH * 3 + 200];
    w2u(g_cw.dir, dir8, sizeof dir8);
    int o = !g_cw.dir[0] ? snprintf(t, sizeof t, "The capture folder's path is too long.")
          : !dir_exists_w(g_cw.dir) ? snprintf(t, sizeof t, "No captures yet: %s does not exist. Screenshot and Record (VM running) save there.", dir8)
          : snprintf(t, sizeof t, "%d file%s in %s", g_cw.n, g_cw.n == 1 ? "" : "s", dir8);
    if (o > 0 && (size_t)o < sizeof t && (g_cw.more || g_cw.stopped))
        snprintf(t + o, sizeof t - (size_t)o, g_cw.stopped ? " (the folder has too many entries: the rest is not shown)" : " (%d more not shown: at most %d)", g_cw.more, CAPT_MAX_FILES);
    set_text8(d, IDC_CA_STATUS, t);
}
/* list again, keeping the file named keep (or the selected one) selected */
static void capt_fill(HWND d, const char *keep)
{
    HWND lv = GetDlgItem(d, IDC_CA_LIST);
    char k[CAPT_NAME_MAX + 1] = "";
    int s = capt_sel(d);
    if (keep) snprintf(k, sizeof k, "%s", keep);
    else if (s >= 0) snprintf(k, sizeof k, "%s", g_cw.f[s].name);
    if (g_cw.il) ImageList_Remove(g_cw.il, -1);   /* every thumbnail is made again for the new list */
    g_cw.nslots = g_cw.next_slot = 0;
    HBITMAP g0 = capt_generic(IC_SHOT), g1 = capt_generic(IC_REC);
    if (g0) { ImageList_Add(g_cw.il, g0, NULL); DeleteObject(g0); }
    if (g1) { ImageList_Add(g_cw.il, g1, NULL); DeleteObject(g1); }
    capt_scan();
    ListView_SetItemState(lv, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
    ListView_SetItemCountEx(lv, g_cw.n, 0);
    for (int i = 0; k[0] && i < g_cw.n; i++)
        if (!strcmp(g_cw.f[i].name, k)) { ListView_SetItemState(lv, i, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED); ListView_EnsureVisible(lv, i, FALSE); break; }
    InvalidateRect(lv, NULL, TRUE);
    capt_update(d);
}
static void capt_dispinfo(NMLVDISPINFOW *di)
{
    int i = di->item.iItem;
    if (i < 0 || i >= g_cw.n) return;
    const CaptFile *c = &g_cw.f[i];
    if (di->item.mask & LVIF_IMAGE) di->item.iImage = capt_image(i);
    if (!(di->item.mask & LVIF_TEXT) || !di->item.pszText || di->item.cchTextMax <= 0) return;
    char t[CAPT_NAME_MAX + 1];
    switch (di->item.iSubItem) {
    case 0: snprintf(t, sizeof t, "%s", c->name); break;
    case 1: snprintf(t, sizeof t, "%s", capt_kind_names[c->kind]); break;
    case 2: {
        FILETIME ft = { (DWORD)c->mtime, (DWORD)(c->mtime >> 32) };
        SYSTEMTIME u, l;
        if (FileTimeToSystemTime(&ft, &u) && SystemTimeToTzSpecificLocalTime(NULL, &u, &l))
            snprintf(t, sizeof t, "%04u-%02u-%02u %02u:%02u", l.wYear, l.wMonth, l.wDay, l.wHour, l.wMinute);
        else t[0] = 0;
        break; }
    default: capt_size_text(c->size, t, sizeof t); break;
    }
    u2w(t, di->item.pszText, di->item.cchTextMax);
}

static void capt_open_file(HWND d)
{
    int i = capt_sel(d);
    wchar_t p[WPATH];
    if (i < 0 || !capt_path_w(i, p)) return;
    HANDLE h = capt_open(p, FILE_READ_ATTRIBUTES, NULL);
    if (h == INVALID_HANDLE_VALUE) { ask(d, MB_ICONWARNING, "\"%s\" is not there any more (or is not a plain file).", g_cw.f[i].name); capt_fill(d, NULL); return; }
    CloseHandle(h);
    if (g_selftest) { say("captures: open %s", g_cw.f[i].name); return; }
    if ((INT_PTR)ShellExecuteW(d, L"open", p, NULL, g_cw.dir, SW_SHOWNORMAL) <= 32)
        ask(d, MB_ICONWARNING, "Windows has no program to open \"%s\".", g_cw.f[i].name);
}
static void capt_show_folder(HWND d)
{
    int i = capt_sel(d);
    wchar_t p[WPATH];
    if (!dir_exists_w(g_cw.dir)) { ask(d, MB_ICONINFORMATION, "The capture folder does not exist yet."); return; }
    if (g_selftest) { say("captures: show in folder"); return; }
    if (i >= 0 && capt_path_w(i, p)) {
        LPITEMIDLIST pl = ILCreateFromPathW(p);
        HRESULT r = pl ? SHOpenFolderAndSelectItems(pl, 0, NULL, 0) : E_FAIL;
        if (pl) ILFree(pl);
        if (SUCCEEDED(r)) return;
    }
    ShellExecuteW(d, L"open", g_cw.dir, NULL, NULL, SW_SHOWNORMAL);
}
/* Rename listed file i to want (as typed); 1 = done. The file is opened
 * once, checked, and that handle renamed, never replacing a file. */
static int capt_rename_to(HWND d, int i, const char *want)
{
    char nn[CAPT_NAME_MAX + 1], why[300];
    wchar_t from[WPATH], wn[CAPT_NAME_MAX + 1];
    if (!capt_path_w(i, from)) return 0;
    if (!capt_rename_check(g_cw.f[i].name, want, nn, sizeof nn, why, sizeof why)) { ask(d, MB_ICONWARNING, "%s", why); return 0; }
    if (!strcmp(nn, g_cw.f[i].name)) return 1;
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, nn, -1, wn, CAPT_NAME_MAX + 1) || wcslen(g_cw.dir) + wcslen(wn) + 2 >= WPATH) return 0;
    wchar_t to[WPATH];
    join_w(to, g_cw.dir, wn);
    HANDLE h = capt_open(from, DELETE | FILE_READ_ATTRIBUTES, NULL);
    if (h == INVALID_HANDLE_VALUE) { ask(d, MB_ICONWARNING, "\"%s\" cannot be renamed: it is not there any more, is in use, or is not a plain file.", g_cw.f[i].name); return 0; }
    size_t tl = wcslen(to) * sizeof(wchar_t), sz = sizeof(FILE_RENAME_INFO) + tl;
    FILE_RENAME_INFO *ri = (FILE_RENAME_INFO *)calloc(1, sz);
    BOOL ok = FALSE;
    DWORD e = ERROR_NOT_ENOUGH_MEMORY;
    if (ri) {
        ri->ReplaceIfExists = FALSE;
        ri->FileNameLength = (DWORD)tl;
        memcpy(ri->FileName, to, tl);
        ok = SetFileInformationByHandle(h, FileRenameInfo, ri, (DWORD)sz);
        e = ok ? 0 : GetLastError();
        free(ri);
    }
    CloseHandle(h);
    if (!ok) {
        if (e == ERROR_ALREADY_EXISTS || e == ERROR_FILE_EXISTS) ask(d, MB_ICONWARNING, "There is already a file named \"%s\".", nn);
        else ask(d, MB_ICONWARNING, "\"%s\" cannot be renamed (error %lu).", g_cw.f[i].name, e);
        return 0;
    }
    capt_fill(d, nn);
    return 1;
}
static INT_PTR CALLBACK capt_ren_proc(HWND d, UINT m, WPARAM w, LPARAM l)
{
    static char *name;
    switch (m) {
    case WM_INITDIALOG: {
        name = (char *)l;
        set_text8(d, IDC_CA_NAME, name);
        SendDlgItemMessageW(d, IDC_CA_NAME, EM_LIMITTEXT, CAPT_NAME_MAX, 0);
        size_t stem = strlen(name) - strlen(capt_ext(name));   /* the name selected without its extension, as Explorer does */
        wchar_t ws[CAPT_NAME_MAX + 1];
        char s8[CAPT_NAME_MAX + 1];
        snprintf(s8, sizeof s8, "%.*s", (int)stem, name);
        u2w(s8, ws, CAPT_NAME_MAX + 1);
        SendDlgItemMessageW(d, IDC_CA_NAME, EM_SETSEL, 0, (LPARAM)wcslen(ws));
        SetFocus(GetDlgItem(d, IDC_CA_NAME));
        return FALSE;
    }
    case WM_COMMAND:
        if (LOWORD(w) == IDOK) { get_text8(d, IDC_CA_NAME, name, CAPT_NAME_MAX + 1); EndDialog(d, IDOK); return TRUE; }
        if (LOWORD(w) == IDCANCEL) { EndDialog(d, IDCANCEL); return TRUE; }
        break;
    }
    return FALSE;
}
static void capt_rename(HWND d)
{
    int i = capt_sel(d);
    if (i < 0) return;
    char t[CAPT_NAME_MAX + 1];
    snprintf(t, sizeof t, "%s", g_cw.f[i].name);
    while (DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_CAPTREN), d, capt_ren_proc, (LPARAM)t) == IDOK && !capt_rename_to(d, i, t)) {}
}
/* Delete listed file i to the Recycle Bin, after asking; 1 = done */
static int capt_delete(HWND d, int i)
{
    wchar_t p[WPATH + 1];
    if (i < 0 || !capt_path_w(i, p)) return 0;
    if (ask(d, MB_YESNO | MB_ICONQUESTION, "Move \"%s\" to the Recycle Bin?", g_cw.f[i].name) != IDYES) return 0;
    HANDLE h = capt_open(p, FILE_READ_ATTRIBUTES, NULL);
    if (h == INVALID_HANDLE_VALUE) { ask(d, MB_ICONWARNING, "\"%s\" is not there any more (or is not a plain file): nothing deleted.", g_cw.f[i].name); capt_fill(d, NULL); return 0; }
    CloseHandle(h);
    p[wcslen(p) + 1] = 0;   /* SHFileOperation's list ends in two NULs */
    SHFILEOPSTRUCTW op;
    memset(&op, 0, sizeof op);
    op.hwnd = d;
    op.wFunc = FO_DELETE;
    op.pFrom = p;
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
    if (!g_selftest) op.fFlags |= FOF_WANTNUKEWARNING;   /* asks before a delete that cannot go to the Recycle Bin (no dialog in a test run) */
    int r = SHFileOperationW(&op);
    if (r || op.fAnyOperationsAborted) { ask(d, MB_ICONWARNING, "\"%s\" could not be moved to the Recycle Bin (error %d).", g_cw.f[i].name, r); return 0; }
    capt_fill(d, "");
    return 1;
}

static void capt_layout(HWND d)
{
    RECT rc;
    GetClientRect(d, &rc);
    int m = ui_px(d, 10), bw = ui_px(d, 90), bh = ui_px(d, 26), w = rc.right, h = rc.bottom, sh = ui_px(d, 34);
    MoveWindow(GetDlgItem(d, IDC_CA_LIST), m, m, w - 2 * m, h - 3 * m - bh - sh, TRUE);
    MoveWindow(GetDlgItem(d, IDC_CA_STATUS), m, h - 2 * m - bh - sh, w - 2 * m, sh, TRUE);
    static const int ids[] = { IDC_CA_OPEN, IDC_CA_RENAME, IDC_CA_DELETE, IDC_CA_FOLDER, IDC_CA_REFRESH };
    int x = m;
    for (int k = 0; k < 5; k++) {
        int bwk = ids[k] == IDC_CA_FOLDER ? bw * 5 / 4 : bw;
        MoveWindow(GetDlgItem(d, ids[k]), x, h - m - bh, bwk, bh, TRUE);
        x += bwk + m / 2;
    }
    MoveWindow(GetDlgItem(d, IDCANCEL), w - m - bw, h - m - bh, bw, bh, TRUE);
}
static void capt_columns(HWND d)
{
    HWND lv = GetDlgItem(d, IDC_CA_LIST);
    static const wchar_t *const names[] = { L"Name", L"Kind", L"Date", L"Size" };
    static const int px[] = { 300, 100, 120, 80 };
    ListView_SetExtendedListViewStyle(lv, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
    ui_explorer_theme(lv);
    for (int i = 0; i < 4; i++) {
        LVCOLUMNW c;
        memset(&c, 0, sizeof c);
        c.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;
        c.fmt = i == 3 ? LVCFMT_RIGHT : LVCFMT_LEFT;
        c.cx = ui_px(d, px[i]);
        c.pszText = (wchar_t *)names[i];
        ListView_InsertColumn(lv, i, &c);
    }
    g_cw.tw = ui_px(d, 96);
    g_cw.th = ui_px(d, 64);
    g_cw.il = ImageList_Create(g_cw.tw, g_cw.th, ILC_COLOR32, 16, 16);
    ListView_SetImageList(lv, g_cw.il, LVSIL_SMALL);
}
static INT_PTR CALLBACK capt_proc(HWND d, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_INITDIALOG: {
        free(g_cw.f);
        memset(&g_cw, 0, sizeof g_cw);
        g_cw.item = *(const VmItem *)l;
        g_cw.it = &g_cw.item;
        g_cw.sort_key = CAPT_BY_DATE;
        g_cw.sort_desc = 1;
        char d8[MGR_PATH], fname[MGR_NAME * 3], t[MGR_NAME * 3 + 40];
        wchar_t wd[WPATH];
        if (capt_dir(&g_cw.it->vm, g_cw.it->dir8, d8, sizeof d8) && u2w(d8, wd, WPATH) && GetFullPathNameW(wd, WPATH, g_cw.dir, NULL) - 1u >= WPATH - 1u)
            g_cw.dir[0] = 0;
        w2u(vm_folder_name(g_cw.it), fname, sizeof fname);
        snprintf(t, sizeof t, "Captures of %s", g_cw.it->vm.name[0] ? g_cw.it->vm.name : fname);
        wchar_t wt[MGR_NAME * 3 + 40];
        u2w(t, wt, MGR_NAME * 3 + 40);
        SetWindowTextW(d, wt);
        capt_columns(d);
        capt_layout(d);
        capt_fill(d, NULL);
        return TRUE;
    }
    case WM_SIZE: capt_layout(d); return TRUE;
    case WM_GETMINMAXINFO: {
        MINMAXINFO *mm = (MINMAXINFO *)l;
        mm->ptMinTrackSize.x = ui_px(d, 620); mm->ptMinTrackSize.y = ui_px(d, 320);
        return TRUE;
    }
    case WM_NOTIFY: {
        NMHDR *h = (NMHDR *)l;
        if (h->idFrom != IDC_CA_LIST) break;
        if (h->code == LVN_GETDISPINFOW) { capt_dispinfo((NMLVDISPINFOW *)l); return TRUE; }
        if (h->code == LVN_ITEMCHANGED) capt_update(d);
        else if (h->code == NM_DBLCLK) capt_open_file(d);
        else if (h->code == LVN_COLUMNCLICK) {
            static const int keys[] = { CAPT_BY_NAME, CAPT_BY_KIND, CAPT_BY_DATE, CAPT_BY_SIZE };
            int c = ((NMLISTVIEW *)l)->iSubItem, k = keys[c >= 0 && c < 4 ? c : 2];
            g_cw.sort_desc = k == g_cw.sort_key ? !g_cw.sort_desc : (k == CAPT_BY_DATE || k == CAPT_BY_SIZE);
            g_cw.sort_key = k;
            capt_fill(d, NULL);
        } else if (h->code == LVN_KEYDOWN) {
            WORD vk = ((NMLVKEYDOWN *)l)->wVKey;
            if (vk == VK_DELETE) capt_delete(d, capt_sel(d));
            else if (vk == VK_F2) capt_rename(d);
            else if (vk == VK_F5) capt_fill(d, NULL);
        }
        return TRUE;
    }
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case IDOK: if (GetFocus() == GetDlgItem(d, IDC_CA_LIST)) capt_open_file(d); return TRUE;   /* Enter */
        case IDC_CA_OPEN: capt_open_file(d); return TRUE;
        case IDC_CA_RENAME: capt_rename(d); return TRUE;
        case IDC_CA_DELETE: capt_delete(d, capt_sel(d)); return TRUE;
        case IDC_CA_FOLDER: capt_show_folder(d); return TRUE;
        case IDC_CA_REFRESH: capt_fill(d, NULL); return TRUE;
        case IDCANCEL: EndDialog(d, IDCANCEL); return TRUE;
        }
        break;
    case WM_DESTROY:
        if (g_cw.il) ImageList_Destroy(g_cw.il);
        g_cw.il = NULL;
        free(g_cw.f);
        g_cw.f = NULL;
        g_cw.n = g_cw.cap = 0;
        break;
    }
    return FALSE;
}
static void do_captures(void)
{
    int i = selected();
    if (i < 0) return;
    if (!vm_load(&g_vms[i])) { ask(g_main, MB_ICONWARNING, "%s", g_vms[i].err); return; }
    DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_CAPTS), g_main, capt_proc, (LPARAM)&g_vms[i]);
}
