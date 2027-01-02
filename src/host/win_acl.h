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

/* Only the explicit ACEs of `old` that may stay, and this user's own (where
 * nothing comes from the folder an empty list would shut the user out): for
 * a file that gets the rest from its folder. *acl: LocalFree() it. */
WACL_MAYBE_UNUSED static DWORD wacl_keep(PACL old, PSID own, PACL *acl)
{
    ACL_SIZE_INFORMATION si = { 0 };
    PSID self = NULL;
    DWORD e = wacl_self_sid(&self);
    *acl = NULL;
    if (e) return e;
    DWORD size = sizeof(ACL) + sizeof(ACCESS_ALLOWED_ACE) + GetLengthSid(self);
    if (old && GetAclInformation(old, &si, sizeof si, AclSizeInformation)) size += si.AclBytesInUse;
    else si.AceCount = 0;
    size = (size + 3) & ~3u;
    PACL a = (PACL)LocalAlloc(LMEM_FIXED | LMEM_ZEROINIT, size);
    if (!a) { LocalFree(self); return ERROR_NOT_ENOUGH_MEMORY; }
    if (!InitializeAcl(a, size, ACL_REVISION)) goto bad;
    for (int pass = 0; pass < 2; pass++)   /* denies first */
        for (DWORD i = 0; i < si.AceCount; i++) {
            ACE_HEADER *h;
            if (!GetAce(old, i, (void **)&h) || (h->AceFlags & INHERITED_ACE) || !wacl_ace_stays(h, own)) continue;
            if ((pass == 0) != (h->AceType == ACCESS_DENIED_ACE_TYPE)) continue;
            if (!AddAce(a, ACL_REVISION, MAXDWORD, h, h->AceSize)) goto bad;
        }
    if (!AddAccessAllowedAce(a, ACL_REVISION, FILE_ALL_ACCESS, self)) goto bad;
    LocalFree(self);
    *acl = a;
    return 0;
bad:
    e = GetLastError();
    LocalFree(self);
    LocalFree(a);
    return e ? e : ERROR_INVALID_ACL;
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
 * accounts? No list at all (NULL) grants everyone everything. */
WACL_MAYBE_UNUSED static int wacl_list_private(PACL d, PSID own, const char *extra_sid)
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
        if (wacl_ace_stays(h, own)) continue;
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
    int p = GetSecurityDescriptorControl(sd, &c, &rev) && (c & SE_DACL_PROTECTED) && wacl_list_private(d, own, extra_sid);
    LocalFree(sd);
    return p;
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

/* What a SID's look-up may say of an owner that is no user's account:
 * groups only; anything else counts as another user. */
WACL_MAYBE_UNUSED static int wacl_group_type(SID_NAME_USE use)
{
    return use == SidTypeAlias || use == SidTypeGroup || use == SidTypeWellKnownGroup;
}

/* Is own, the owner of a file or folder (wacl_owner_other_user(): of
 * `path`), another user's account (not this user, and not a
 * group such as Administrators or SYSTEM)? An owner may always change the
 * access list again, so a folder another user owns cannot be kept
 * private. 1 = yes, or it cannot be told (no owner, a failed look-up), its
 * name or SID in who; 2 = the SID names no account: a user of an older
 * Windows installation, or one of a domain that cannot be asked now;
 * 0 = no. */
WACL_MAYBE_UNUSED static int wacl_sid_other_user(PSID own, char *who, size_t whon)
{
    PSID self = NULL;
    int r = 0;
    snprintf(who, whon, "an unknown account");
    if (!own || wacl_self_sid(&self)) return 1;
    if (EqualSid(own, self) || wacl_known_sid(own)) { who[0] = 0; goto out; }   /* a service's or a VM's account is no user */
    {
        wchar_t name[256], dom[256];
        DWORD nl = 256, dl = 256;
        SID_NAME_USE use;
        if (!LookupAccountSidW(NULL, own, name, &nl, dom, &dl, &use)) {
            char *sid = NULL;
            r = GetLastError() == ERROR_NONE_MAPPED ? 2 : 1;
            if (ConvertSidToStringSidA(own, &sid)) { snprintf(who, whon, "%s", sid); LocalFree(sid); }
        } else if (!wacl_group_type(use)) {   /* a user; or a deleted or unknown account: cannot be told */
            r = 1;
            WideCharToMultiByte(CP_UTF8, 0, name, -1, who, (int)whon, NULL, NULL);
            who[whon - 1] = 0;
        } else who[0] = 0;
    }
out:
    if (self) LocalFree(self);
    return r;
}
WACL_MAYBE_UNUSED static int wacl_owner_other_user(const wchar_t *path, char *who, size_t whon)
{
    PSECURITY_DESCRIPTOR sd = NULL;
    PSID own = NULL;
    who[0] = 0;
    if (GetNamedSecurityInfoW(path, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &own, NULL, NULL, NULL, &sd)) return 0;
    int r = wacl_sid_other_user(own, who, whon) == 1;
    if (sd) LocalFree(sd);
    return r;
}

/* A link (symbolic link, junction) in a private folder: what it leads to is
 * the user's choice if this user made it; one another user made would have
 * them choose the VM's settings or disk. Looked at is the link itself. */
WACL_MAYBE_UNUSED static DWORD wacl_link_owner(const wchar_t *path)
{
    PSECURITY_DESCRIPTOR sd = NULL;
    PSID own = NULL;
    char who[256];
    HANDLE h = CreateFileW(path, READ_CONTROL, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND ? 0 : e;
    }
    DWORD e = GetSecurityInfo(h, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &own, NULL, NULL, NULL, &sd);
    CloseHandle(h);
    if (e) return e;
    if (wacl_sid_other_user(own, who, sizeof who) == 1) e = ERROR_INVALID_OWNER;
    if (sd) LocalFree(sd);
    return e;
}

/* The files the HCS engine makes and looks at itself before each use
 * (hcs_win.c: hcs_state_owner(), wacl_make_private()): only these may
 * have a list this user cannot read. */
WACL_MAYBE_UNUSED static int wacl_hcs_state_name(const wchar_t *path)
{
    size_t n = wcslen(path);
    return n > 5 && (!_wcsicmp(path + n - 5, L".vmgs") || !_wcsicmp(path + n - 5, L".vmrs"));
}

/* Does the list of `path`, inherited or its own, grant nobody else
 * anything? 0 = so; ERROR_ACCESS_DENIED = it does; else why it cannot be read. */
WACL_MAYBE_UNUSED static DWORD wacl_path_list_private(const wchar_t *path)
{
    PSECURITY_DESCRIPTOR sd = NULL;
    PACL d = NULL;
    PSID own = NULL;
    DWORD e = GetNamedSecurityInfoW(path, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &own, NULL, &d, NULL, &sd);
    if (e) return e;
    if (!wacl_list_private(d, own, NULL)) e = ERROR_ACCESS_DENIED;
    LocalFree(sd);
    return e;
}

/* Can this user read or write what is in the file (or list the folder)?
 * Only a plain refusal counts as no. */
WACL_MAYBE_UNUSED static int wacl_opens(const wchar_t *path)
{
    static const DWORD want[] = { FILE_READ_DATA, FILE_WRITE_DATA };
    for (int i = 0; i < 2; i++) {
        HANDLE h = CreateFileW(path, want[i], FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                               FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
        if (h != INVALID_HANDLE_VALUE) { CloseHandle(h); return 1; }
        if (GetLastError() != ERROR_ACCESS_DENIED) return 1;
    }
    return 0;
}

/* Do two files or folders have the same owner? No, when it cannot be read. */
WACL_MAYBE_UNUSED static int wacl_same_owner(const wchar_t *a, const wchar_t *b)
{
    PSECURITY_DESCRIPTOR sa = NULL, sb = NULL;
    PSID oa = NULL, ob = NULL;
    int r = !GetNamedSecurityInfoW(a, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &oa, NULL, NULL, NULL, &sa) &&
            !GetNamedSecurityInfoW(b, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &ob, NULL, NULL, NULL, &sb) && oa && ob && EqualSid(oa, ob);
    if (sa) LocalFree(sa);
    if (sb) LocalFree(sb);
    return r;
}

/* Is own the account with the SID string sid? */
WACL_MAYBE_UNUSED static int wacl_sid_is(PSID own, const char *sid)
{
    PSID want = NULL;
    if (!own || !ConvertStringSidToSidA(sid, &want)) return 0;
    int r = EqualSid(own, want) != 0;
    LocalFree(want);
    return r;
}

/* Whose state file is `path` (hcs_state_owner())? Its owner is read once:
 * a second look could be answered with an error, or differently, by the
 * very user it is about. 0 = this user's, a system account's, the account
 * `sid`'s (or NULL) or the folder's owner's; ERROR_INVALID_OWNER: another
 * user's, or an account Windows does not know now, the name in who; else
 * why it cannot be read. */
WACL_MAYBE_UNUSED static DWORD wacl_state_owner(const wchar_t *path, const wchar_t *dir, const char *sid, char *who, size_t whon)
{
    PSECURITY_DESCRIPTOR sd = NULL, ds = NULL;
    PSID own = NULL, down = NULL;
    who[0] = 0;
    DWORD e = GetNamedSecurityInfoW(path, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &own, NULL, NULL, NULL, &sd);
    if (e) return e;
    if (!own) e = ERROR_INVALID_OWNER;
    else if (wacl_sid_other_user(own, who, whon) && !(sid && wacl_sid_is(own, sid)) &&
             (GetNamedSecurityInfoW(dir, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &down, NULL, NULL, NULL, &ds) ||
              !down || !EqualSid(own, down)))
        e = ERROR_INVALID_OWNER;
    if (sd) LocalFree(sd);
    if (ds) LocalFree(ds);
    return e;
}

/* One file or folder in a private folder: nobody else may be granted
 * anything, by its own list or by entries left from a folder it was moved
 * out of. What is wrong goes: the grants that may stay (wacl_ace_stays())
 * are kept, and the rest comes from the folder again - so a service
 * granted the folder keeps its access to the file. A list cut from the
 * folder's (protected) stays cut. ERROR_INVALID_OWNER: another user owns
 * it, who could change the list at any time. A list this user may not
 * read is refused: its owner could hide it only for this look. The one
 * exception: the state files of an HCS run with an administrator's account,
 * which looks at them itself, while their contents are out of reach too. */
WACL_MAYBE_UNUSED static DWORD wacl_child_private(const wchar_t *path, int dir)
{
    PSECURITY_DESCRIPTOR sd = NULL;
    PACL d = NULL, n = NULL;
    PSID own = NULL;
    SECURITY_DESCRIPTOR_CONTROL c = 0;
    DWORD rev = 0;
    char who[256];
    DWORD e = GetNamedSecurityInfoW(path, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &own, NULL, &d, NULL, &sd);
    if (e == ERROR_ACCESS_DENIED) return dir || !wacl_hcs_state_name(path) || wacl_opens(path) ? e : 0;
    if (e) return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND ? 0 : e;
    if (wacl_sid_other_user(own, who, sizeof who) == 1) { LocalFree(sd); return ERROR_INVALID_OWNER; }   /* the owner just read, not a second look */
    if (wacl_list_private(d, own, NULL)) { LocalFree(sd); return 0; }
    if (!GetSecurityDescriptorControl(sd, &c, &rev)) { e = GetLastError(); LocalFree(sd); return e; }
    if (c & SE_DACL_PROTECTED) { LocalFree(sd); e = wacl_make_private(path, NULL, dir); }
    else {
        e = wacl_keep(d, own, &n);
        if (!e) e = SetNamedSecurityInfoW((LPWSTR)path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION | UNPROTECTED_DACL_SECURITY_INFORMATION,
                                          NULL, NULL, n, NULL);
        if (n) LocalFree(n);
        LocalFree(sd);
    }
    /* and looked at again. Where a folder's list does not reach its files
     * (some file servers) the file gets a private one of its own. That one
     * counts when the system says it is set, as the folder's does: Wine
     * says so and keeps no lists (the self-test looks, on real Windows). */
    if (!e && !wacl_path_list_private(path)) return 0;
    return e ? e : wacl_make_private(path, NULL, dir);
}

/* What the private folder `dir` holds, and its folders (snapshots) down to
 * `depth` more levels: wacl_child_private() each. Links are not followed;
 * one another user made is refused (wacl_link_owner()).
 * The folder for files from and to the guest is the user's to share: left
 * alone. 0 = all fine; else the error, and the name in who. */
WACL_MAYBE_UNUSED static DWORD wacl_dir_files_private(const wchar_t *dir, int depth, char *who, size_t whon)
{
    WIN32_FIND_DATAW fd;
    DWORD e = 0;
    size_t l = wcslen(dir);
    who[0] = 0;
    if (l + 3 >= 1100) return ERROR_FILENAME_EXCED_RANGE;
    wchar_t *p = (wchar_t *)LocalAlloc(LMEM_FIXED, 1100 * sizeof *p);
    if (!p) return ERROR_NOT_ENOUGH_MEMORY;
    wmemcpy(p, dir, l);
    wcscpy(p + l, L"\\*");
    HANDLE f = FindFirstFileW(p, &fd);
    if (f == INVALID_HANDLE_VALUE) { e = GetLastError(); LocalFree(p); return e; }
    do {
        int sub = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        size_t k = wcslen(fd.cFileName);
        /* a link leads to another name; other reparse points (a OneDrive
         * or deduplicated file) are the file itself, looked at like any */
        int link = (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && IsReparseTagNameSurrogate(fd.dwReserved0);
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        if (sub && !link && (depth <= 0 || !_wcsicmp(fd.cFileName, L"vslop-transfer"))) continue;
        if (l + 1 + k >= 1100) e = ERROR_FILENAME_EXCED_RANGE;
        else {
            wmemcpy(p + l + 1, fd.cFileName, k + 1);
            e = link ? wacl_link_owner(p) : wacl_child_private(p, sub);
            if (!e && sub && !link) e = wacl_dir_files_private(p, depth - 1, who, whon);
        }
        if (e && !who[0]) {
            WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, who, (int)whon, NULL, NULL);
            who[whon - 1] = 0;
        }
    } while (!e && FindNextFileW(f, &fd));
    FindClose(f);
    LocalFree(p);
    return e;
}

/* One look at a VM's folder: its owner and its list from the same read, so
 * nobody can change one between two looks. 0, and in *priv 2: private;
 * 1: the list gives nobody else access, but takes over the parent's
 * grants; 0: someone else has access. ERROR_INVALID_OWNER: another user's, the name in who; else why
 * it cannot be read. */
WACL_MAYBE_UNUSED static DWORD wacl_dir_look(const wchar_t *dir, int *priv, char *who, size_t whon)
{
    PSECURITY_DESCRIPTOR sd = NULL;
    PACL d = NULL;
    PSID own = NULL;
    SECURITY_DESCRIPTOR_CONTROL c = 0;
    DWORD rev = 0;
    *priv = 0;
    who[0] = 0;
    DWORD e = GetNamedSecurityInfoW(dir, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &own, NULL, &d, NULL, &sd);
    if (e) return e;
    if (wacl_sid_other_user(own, who, whon) == 1) e = ERROR_INVALID_OWNER;
    else if (wacl_list_private(d, own, NULL)) *priv = GetSecurityDescriptorControl(sd, &c, &rev) && (c & SE_DACL_PROTECTED) ? 2 : 1;
    LocalFree(sd);
    return e;
}

/* The answer once a folder was made private: me, what that said; priv, the
 * look after it (wacl_dir_look()). "Done", and someone else still has
 * access: put back by who had the folder open, or a file server that keeps
 * no lists. Refused. Not a missing "protected" mark alone: some file servers
 * do not keep it. Wine says "done" and keeps no lists: wine = 1. */
WACL_MAYBE_UNUSED static DWORD wacl_dir_verdict(DWORD me, int priv, int wine)
{
    if (me) return priv == 2 ? 0 : me;
    return priv || wine ? 0 : ERROR_ACCESS_DENIED;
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
    int priv = 0;
    DWORD e = wacl_dir_look(dir, &priv, who, sizeof who);
    if (!e && (sim_err || priv < 2)) {   /* made private, and looked at again */
        DWORD me = sim_err ? sim_err : wacl_make_private(dir, NULL, 1);
        e = wacl_dir_look(dir, &priv, who, sizeof who);
        if (!e) e = sim_err ? sim_err : wacl_dir_verdict(me, priv, GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") != NULL);
    }
    if (e == ERROR_INVALID_OWNER) {
        snprintf(err, errn, "the VM's folder belongs to another user (%s), who could read its control token or change its settings; "
                 "take ownership of the folder first", who);
        return 0;
    }
    if (e) {
        snprintf(err, errn, "the VM's folder cannot be made private (error %lu): other users might read its control token or "
                 "change its settings", (unsigned long)e);
        return 0;
    }
    if ((e = wacl_dir_files_private(dir, 3, who, sizeof who)) != 0) {
        if (e == ERROR_INVALID_OWNER)
            snprintf(err, errn, "%s in the VM's folder belongs to another user, who could read or change it; take ownership of it first", who);
        else snprintf(err, errn, "%s in the VM's folder gives another user access, and that cannot be taken back (error %lu)",
                      who[0] ? who : "something", (unsigned long)e);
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
