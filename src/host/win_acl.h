/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * win_acl.h - owner-only access lists for files that hold secrets, on
 * Windows (review D24, S9). Header-only, shared by src/host/host_win.c
 * (host_file_private(): the -tpm state file), src/vslop.c's
 * host_save_file() (a replaced file keeps its access list) and
 * vslop-manager (the VM's folder, so vm.cfg with its control token,
 * manager.cfg, console.log and the TPM state are not readable by other
 * users when the library sits in a folder they can read, such as D:\VMs).
 *
 * "Owner-only" is the access list attach_win.h gives its pipe and shared
 * memory: SYSTEM, Administrators and this process's user, each full
 * access, inheritance from the parent folder cut (protected), plus one
 * more SID if given (-attach-owner: the VM's owner when vslop runs as a
 * service account). Of the grants set on the object itself (not
 * inherited) only those of a service's or a VM's own account are kept
 * (wacl_known_sid(): the manager's service grants, Hyper-V's access for
 * the VM) and the object's owner's; a grant to anyone else goes (security
 * review R1, 2027-01-02: it used to stay, and the object counted as
 * private). Denies stay. Making something private again changes nothing.
 *
 * Needs <windows.h> first; links advapi32. Every function returns 0 or a
 * Win32 error code.
 */
#ifndef VSLOP_HOST_WIN_ACL_H
#define VSLOP_HOST_WIN_ACL_H
#include <sddl.h>
#include <aclapi.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#if defined(__GNUC__)
#define WACL_MAYBE_UNUSED __attribute__((unused))
#else
#define WACL_MAYBE_UNUSED
#endif

/* this process's user as a SID (LocalFree() it) */
WACL_MAYBE_UNUSED static DWORD wacl_self_sid(PSID *out)
{
    HANDLE tok;
    union { TOKEN_USER tu; BYTE b[256]; } u;
    DWORD n = 0, e = 0;
    *out = NULL;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return GetLastError();
    if (!GetTokenInformation(tok, TokenUser, &u, sizeof u, &n)) e = GetLastError();
    CloseHandle(tok);
    if (e) return e;
    DWORD l = GetLengthSid(u.tu.User.Sid);
    PSID s = (PSID)LocalAlloc(LMEM_FIXED, l);
    if (!s) return ERROR_NOT_ENOUGH_MEMORY;
    if (!CopySid(l, s, u.tu.User.Sid)) { e = GetLastError(); LocalFree(s); return e; }
    *out = s;
    return 0;
}

/* An account that stands for one program, not for a person: a service's
 * virtual account (NT SERVICE\\NAME, S-1-5-80-...: manager_service_win.h
 * grants it the VM's folder) or one Hyper-V VM's (S-1-5-83-1-...:
 * HcsGrantVmAccess(), hcs_read_access()); not the group of all VMs
 * (S-1-5-83-0) or of all services (S-1-5-80-0). */
WACL_MAYBE_UNUSED static int wacl_known_sid(PSID s)
{
    static const SID_IDENTIFIER_AUTHORITY nt = SECURITY_NT_AUTHORITY;
    if (!IsValidSid(s) || memcmp(GetSidIdentifierAuthority(s), &nt, sizeof nt)) return 0;
    DWORD n = *GetSidSubAuthorityCount(s), a = n ? *GetSidSubAuthority(s, 0) : 0;
    if (a == 80) return n == 6;
    return a == 83 && n == 6 && *GetSidSubAuthority(s, 1) == 1;
}

/* May the explicit ACE h stay on something private? A deny; an allow for
 * a known account (above) or for own, the object's owner (may be NULL:
 * an owner can change the list anyway). Other kinds of allow: no. */
WACL_MAYBE_UNUSED static int wacl_ace_stays(ACE_HEADER *h, PSID own)
{
    if (h->AceType == ACCESS_DENIED_ACE_TYPE) return 1;
    if (h->AceType != ACCESS_ALLOWED_ACE_TYPE) return 0;
    PSID s = (PSID)&((ACCESS_ALLOWED_ACE *)h)->SidStart;
    return wacl_known_sid(s) || (own && EqualSid(s, own));
}

/* The owner-only DACL, followed by the explicit (not inherited) ACEs of
 * `old` (may be NULL) that may stay (wacl_ace_stays()) and whose SID is
 * not one of ours. Deny ACEs from `old` go first, as Windows' canonical
 * order wants. own: the object's owner or NULL. dir: our ACEs are
 * inherited by what the folder holds. *acl: LocalFree() it. */
WACL_MAYBE_UNUSED static DWORD wacl_build(PACL old, PSID own, const char *extra_sid, int dir, PACL *acl)
{
    PSID sid[4] = { NULL, NULL, NULL, NULL };
    int ns = 0;
    DWORD e = 0;
    BYTE sy[SECURITY_MAX_SID_SIZE], ba[SECURITY_MAX_SID_SIZE];
    DWORD l1 = sizeof sy, l2 = sizeof ba;
    *acl = NULL;
    if (!CreateWellKnownSid(WinLocalSystemSid, NULL, sy, &l1) || !CreateWellKnownSid(WinBuiltinAdministratorsSid, NULL, ba, &l2))
        return GetLastError();
    sid[ns++] = sy; sid[ns++] = ba;
    PSID self = NULL, extra = NULL;
    if ((e = wacl_self_sid(&self))) return e;
    sid[ns++] = self;
    if (extra_sid && *extra_sid) {
        if (strncmp(extra_sid, "S-1-", 4) || !ConvertStringSidToSidA(extra_sid, &extra)) { LocalFree(self); return ERROR_INVALID_SID; }
        if (!EqualSid(extra, self)) sid[ns++] = extra;
    }
    DWORD size = sizeof(ACL);
    for (int i = 0; i < ns; i++) size += sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD) + GetLengthSid(sid[i]);
    ACL_SIZE_INFORMATION si = { 0 };
    if (old && GetAclInformation(old, &si, sizeof si, AclSizeInformation)) size += si.AclBytesInUse;
    else si.AceCount = 0;
    size = (size + 3) & ~3u;
    PACL a = (PACL)LocalAlloc(LMEM_FIXED | LMEM_ZEROINIT, size);
    if (!a) { e = ERROR_NOT_ENOUGH_MEMORY; goto out; }
    if (!InitializeAcl(a, size, ACL_REVISION)) { e = GetLastError(); goto out; }
    /* old explicit denies, ours, old explicit allows (and the rest) */
    for (int pass = 0; pass < 3 && !e; pass++) {
        if (pass == 1) {
            DWORD fl = dir ? (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE) : 0;
            for (int i = 0; i < ns; i++)
                if (!AddAccessAllowedAceEx(a, ACL_REVISION, fl, GENERIC_ALL, sid[i])) { e = GetLastError(); break; }
            continue;
        }
        for (DWORD i = 0; i < si.AceCount; i++) {
            ACE_HEADER *h;
            if (!GetAce(old, i, (void **)&h) || (h->AceFlags & INHERITED_ACE) || !wacl_ace_stays(h, own)) continue;
            int deny = h->AceType == ACCESS_DENIED_ACE_TYPE;
            if ((pass == 0) != deny) continue;
            if (h->AceType == ACCESS_ALLOWED_ACE_TYPE) {
                PSID s = (PSID)&((ACCESS_ALLOWED_ACE *)h)->SidStart;
                int ours = 0;
                for (int k = 0; k < ns; k++) if (EqualSid(s, sid[k])) ours = 1;
                if (ours) continue;
            }
            if (!AddAce(a, ACL_REVISION, MAXDWORD, h, h->AceSize)) { e = GetLastError(); break; }
        }
    }
out:
    if (e && a) { LocalFree(a); a = NULL; }
    LocalFree(self);
    if (extra) LocalFree(extra);
    *acl = a;
    return e;
}

/* Make the file or folder at `path` owner-only (see the top). */
WACL_MAYBE_UNUSED static DWORD wacl_make_private(const wchar_t *path, const char *extra_sid, int dir)
{
    PACL old = NULL, acl = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    PSID own = NULL;
    DWORD e = GetNamedSecurityInfoW(path, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &own, NULL, &old, NULL, &sd);
    if (e) return e;
    e = wacl_build(old, own, extra_sid, dir, &acl);
    if (!e) e = SetNamedSecurityInfoW((LPWSTR)path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                                      NULL, NULL, acl, NULL);
    if (acl) LocalFree(acl);
    LocalFree(sd);
    return e;
}

/* The same for a file open with READ_CONTROL | WRITE_DAC: this file,
 * whatever its path leads to by now. */
WACL_MAYBE_UNUSED static DWORD wacl_make_private_h(HANDLE h, const char *extra_sid)
{
    PACL old = NULL, acl = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    PSID own = NULL;
    DWORD e = GetSecurityInfo(h, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &own, NULL, &old, NULL, &sd);
    if (e) return e;
    e = wacl_build(old, own, extra_sid, 0, &acl);
    if (!e) e = SetSecurityInfo(h, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, NULL, NULL, acl, NULL);
    if (acl) LocalFree(acl);
    LocalFree(sd);
    return e;
}

/* Is the folder or file's access list cut from its parent's? 1 = yes */
WACL_MAYBE_UNUSED static int wacl_is_protected(const wchar_t *path)
{
    PSECURITY_DESCRIPTOR sd = NULL;
    PACL d = NULL;
    SECURITY_DESCRIPTOR_CONTROL c = 0;
    DWORD rev = 0;
    if (GetNamedSecurityInfoW(path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, &d, NULL, &sd)) return 0;
    int p = GetSecurityDescriptorControl(sd, &c, &rev) && (c & SE_DACL_PROTECTED);
    LocalFree(sd);
    return p;
}

/* Does the list d grant access to nobody but SYSTEM, Administrators, this
 * user, extra_sid (or NULL), own (the object's owner) and the known
 * accounts? expl: only what is set on the object itself is looked at, not
 * what it inherits. No list at all (NULL) grants everyone everything. */
WACL_MAYBE_UNUSED static int wacl_list_private(PACL d, PSID own, const char *extra_sid, int expl)
{
    BYTE sy[SECURITY_MAX_SID_SIZE], ba[SECURITY_MAX_SID_SIZE];
    DWORD l1 = sizeof sy, l2 = sizeof ba;
    PSID self = NULL, extra = NULL;
    ACL_SIZE_INFORMATION si = { 0 };
    int r = 0;
    if (!d || !GetAclInformation(d, &si, sizeof si, AclSizeInformation)) return 0;
    if (!CreateWellKnownSid(WinLocalSystemSid, NULL, sy, &l1) || !CreateWellKnownSid(WinBuiltinAdministratorsSid, NULL, ba, &l2)) return 0;
    if (wacl_self_sid(&self)) return 0;
    if (extra_sid && *extra_sid && !ConvertStringSidToSidA(extra_sid, &extra)) goto out;
    for (DWORD i = 0; i < si.AceCount; i++) {
        ACE_HEADER *h;
        if (!GetAce(d, i, (void **)&h)) goto out;
        if ((expl && (h->AceFlags & INHERITED_ACE)) || wacl_ace_stays(h, own)) continue;
        if (h->AceType != ACCESS_ALLOWED_ACE_TYPE) goto out;
        PSID s = (PSID)&((ACCESS_ALLOWED_ACE *)h)->SidStart;
        if (!EqualSid(s, sy) && !EqualSid(s, ba) && !EqualSid(s, self) && !(extra && EqualSid(s, extra))) goto out;
    }
    r = 1;
out:
    LocalFree(self);
    if (extra) LocalFree(extra);
    return r;
}

/* Is the folder or file at `path` private: its list cut from its parent's
 * and granting nobody else anything? 0 also when it cannot be read. */
WACL_MAYBE_UNUSED static int wacl_is_private(const wchar_t *path, const char *extra_sid)
{
    PSECURITY_DESCRIPTOR sd = NULL;
    PACL d = NULL;
    PSID own = NULL;
    SECURITY_DESCRIPTOR_CONTROL c = 0;
    DWORD rev = 0;
    if (GetNamedSecurityInfoW(path, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &own, NULL, &d, NULL, &sd)) return 0;
    int p = GetSecurityDescriptorControl(sd, &c, &rev) && (c & SE_DACL_PROTECTED) && wacl_list_private(d, own, extra_sid, 0);
    LocalFree(sd);
    return p;
}

/* The files directly in the private folder `dir`: one that grants someone
 * else access by itself (the folder's list does not take that away) is
 * made private. Folders in it and links are left alone. 0 = all fine;
 * else the error, and the file's name in who. */
WACL_MAYBE_UNUSED static DWORD wacl_dir_files_private(const wchar_t *dir, char *who, size_t whon)
{
    wchar_t p[1100];
    WIN32_FIND_DATAW fd;
    DWORD e = 0;
    size_t l = wcslen(dir);
    who[0] = 0;
    if (l + 3 >= 1100) return ERROR_FILENAME_EXCED_RANGE;
    wmemcpy(p, dir, l);
    wcscpy(p + l, L"\\*");
    HANDLE f = FindFirstFileW(p, &fd);
    if (f == INVALID_HANDLE_VALUE) return GetLastError();
    do {
        if (fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        PSECURITY_DESCRIPTOR sd = NULL;
        PACL d = NULL;
        PSID own = NULL;
        size_t k = wcslen(fd.cFileName);
        if (l + 1 + k >= 1100) e = ERROR_FILENAME_EXCED_RANGE;
        else {
            wmemcpy(p + l + 1, fd.cFileName, k + 1);
            e = GetNamedSecurityInfoW(p, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &own, NULL, &d, NULL, &sd);
            if (e == ERROR_FILE_NOT_FOUND) { e = 0; continue; }   /* gone meanwhile */
            if (!e && !wacl_list_private(d, own, NULL, 1)) e = wacl_make_private(p, NULL, 0);
            if (sd) LocalFree(sd);
        }
        if (e) {
            WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, who, (int)whon, NULL, NULL);
            who[whon - 1] = 0;
        }
    } while (!e && FindNextFileW(f, &fd));
    FindClose(f);
    return e;
}

/* Does the volume holding `path` keep access lists (NTFS, ReFS; not FAT,
 * exFAT)? 1 also when it cannot tell. */
WACL_MAYBE_UNUSED static int wacl_volume_keeps_acls(const wchar_t *path)
{
    wchar_t vol[MAX_PATH + 1];
    DWORD fl = 0;
    if (!GetVolumePathNameW(path, vol, MAX_PATH) || !GetVolumeInformationW(vol, NULL, 0, NULL, NULL, &fl, NULL, 0)) return 1;
    return (fl & FILE_PERSISTENT_ACLS) != 0;
}

/* Is `path` owned by another user's account (not this user, and not a
 * group such as Administrators or SYSTEM)? An owner may always change the
 * access list again, so a folder another user owns cannot be kept
 * private. 1 = yes, its name in who; 0 = no, or the SID names no account
 * (a user of an older Windows installation). */
WACL_MAYBE_UNUSED static int wacl_owner_other_user(const wchar_t *path, char *who, size_t whon)
{
    PSECURITY_DESCRIPTOR sd = NULL;
    PSID own = NULL, self = NULL;
    int r = 0;
    who[0] = 0;
    if (GetNamedSecurityInfoW(path, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &own, NULL, NULL, NULL, &sd) || !own) goto out;
    if (wacl_self_sid(&self) || EqualSid(own, self)) goto out;
    {
        wchar_t name[256], dom[256];
        DWORD nl = 256, dl = 256;
        SID_NAME_USE use;
        if (LookupAccountSidW(NULL, own, name, &nl, dom, &dl, &use) && use == SidTypeUser) {
            r = 1;
            WideCharToMultiByte(CP_UTF8, 0, name, -1, who, (int)whon, NULL, NULL);
            who[whon - 1] = 0;
        }
    }
out:
    if (self) LocalFree(self);
    if (sd) LocalFree(sd);
    return r;
}

/* A VM's folder before vslop runs what it holds (vm.cfg, manager.cfg),
 * audit AUD-07: made owner-only if it is not yet (it inherits the
 * library's list: a folder from an older manager, or one copied in; or it
 * grants someone else access), and so the files directly in it; on a
 * volume without access lists there is nothing to do. 1 = fine to use;
 * 0 = refused, why in err: another user owns the folder, or a list
 * could not be made private. sim_err: a Win32 error to act as if making
 * it private had failed with (the manager's self-test), else 0. */
WACL_MAYBE_UNUSED static int wacl_vm_dir_secure(const wchar_t *dir, DWORD sim_err, char *err, size_t errn)
{
    char who[256];
    if (!wacl_volume_keeps_acls(dir)) return 1;
    if (wacl_owner_other_user(dir, who, sizeof who)) {
        snprintf(err, errn, "the VM's folder belongs to another user (%s), who could read its control token or change its settings; "
                 "take ownership of the folder first", who);
        return 0;
    }
    DWORD e = sim_err ? sim_err : wacl_is_private(dir, NULL) ? 0 : wacl_make_private(dir, NULL, 1);
    if (e && (sim_err || !wacl_is_private(dir, NULL))) {
        snprintf(err, errn, "the VM's folder cannot be made private (error %lu): other users might read its control token or "
                 "change its settings", (unsigned long)e);
        return 0;
    }
    if ((e = wacl_dir_files_private(dir, who, sizeof who)) != 0) {
        snprintf(err, errn, "the file %s in the VM's folder grants another user access, or its access list cannot be read, and it cannot "
                 "be made private (error %lu)", who[0] ? who : "list", (unsigned long)e);
        return 0;
    }
    return 1;
}

/* A file about to replace `from` (atomic save: write "X.new", rename over
 * X) gets the access list X has, if X has one of its own (protected): a
 * private file stays private across saves, and the service grants on it
 * survive. `to` is open with WRITE_DAC. 0 also when there is nothing to
 * copy (no file, or an ordinary inherited list). */
WACL_MAYBE_UNUSED static DWORD wacl_copy_protected(const wchar_t *from, HANDLE to)
{
    PSECURITY_DESCRIPTOR sd = NULL;
    PACL d = NULL;
    SECURITY_DESCRIPTOR_CONTROL c = 0;
    DWORD rev = 0;
    DWORD e = GetNamedSecurityInfoW(from, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, &d, NULL, &sd);
    if (e) return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND ? 0 : e;
    if (GetSecurityDescriptorControl(sd, &c, &rev) && (c & SE_DACL_PROTECTED) && d)
        e = SetSecurityInfo(to, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, NULL, NULL, d, NULL);
    LocalFree(sd);
    return e;
}

/* UTF-8 path to UTF-16 (vslop's paths are UTF-8: its manifest sets the
 * process code page). 0 = too long or not UTF-8. */
WACL_MAYBE_UNUSED static int wacl_wpath(const char *p, wchar_t *w, int wn)
{
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, p, -1, w, wn) > 0;
}
#endif /* VSLOP_HOST_WIN_ACL_H */
