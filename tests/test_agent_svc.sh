#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: tools/guest-agent/vslop-agent.c tests/test_agent_svc_e2e.c src/ctl/agent_proto.c tools/guest-tools/windows/install.ps1 tests/test_install_upgrade.ps1
# The Windows guest agent's service-mode policy without a hypervisor:
# build/vslop-agent.exe --selftest under Wine checks the pipe allow-list
# (clipboard/file frames only; INFO/POWER/TIME_SET never relayed), the
# pipe SDDL, the sessions let in, the relay byte caps and the relay itself.
# Then the real thing end to end (test_agent_svc_e2e.c): the service and the
# user's agent as two processes, and a stand-in for the host. Not shown by
# Wine: real accounts and sessions (Wine has one user). install.ps1 gets a
# bracket/string/comment sanity parse (full PowerShell checks run on the
# Windows bench).
set -e
cd "$(dirname "$0")/.."
TIDY="build/agent-svc-test"; . tests/tidy.sh
B=build/agent-svc-test
rm -rf $B; mkdir -p $B
if ! command -v x86_64-w64-mingw32-gcc >/dev/null; then echo "SKIP: agent service selftest (no MinGW-w64)"; exit 0; fi
make build/vslop-agent.exe >/dev/null
if command -v wine >/dev/null; then
    wine build/vslop-agent.exe --selftest >$B/log 2>&1 || { cat $B/log; echo "FAIL: agent service selftest under Wine"; exit 1; }
    grep -q "^PASS" $B/log || { cat $B/log; echo "FAIL: no PASS line"; exit 1; }
    echo "PASS: agent service selftest under Wine: $(tail -n 1 $B/log)"
    M="x86_64-w64-mingw32-gcc -std=gnu11 -O1 -Wall -Wextra -Isrc -municode -s"
    $M -mwindows -DAGENT_PORT_PATH='L"\\\\.\\pipe\\vslop-test-port"' -o $B/vslop-agent.exe tools/guest-agent/vslop-agent.c src/ctl/agent_proto.c \
        -lole32 -luuid -lshell32 -liphlpapi -lwtsapi32 -ladvapi32
    $M -o $B/host.exe tests/test_agent_svc_e2e.c src/ctl/agent_proto.c -ladvapi32
    # its own prefix: a service is installed, and the clipboard is set
    (
        WINEPREFIX=$PWD/$B/wp; WINEDEBUG=-all; WINEDLLOVERRIDES='mscoree=;mshtml='
        export WINEPREFIX WINEDEBUG WINEDLLOVERRIDES
        trap 'wineserver -k 2>/dev/null || true' EXIT
        wine wineboot -i >/dev/null 2>&1 || true
        wineserver -w   # Wine's own services have started and ended
        mkdir -p $WINEPREFIX/drive_c/vsa; cp $B/vslop-agent.exe $B/host.exe $WINEPREFIX/drive_c/vsa/
        wine sc create vslop-agent-svc binPath= 'C:\vsa\vslop-agent.exe --service' start= demand >/dev/null 2>&1
        timeout 110 wine 'C:\vsa\host.exe' 'C:\vsa\vslop-agent.exe' 'C:\vsa' >$B/e2e.log 2>&1 && grep "^PASS" $B/e2e.log && exit 0
        cat $B/e2e.log
        find $WINEPREFIX -name 'vslop-agent*.log' | while read -r f; do echo "== $f"; tail -n 30 "$f"; done
        echo "FAIL: agent service end to end under Wine"; exit 1
    ) || exit 1
else
    echo "SKIP: agent service selftest (no wine)"
fi
python3 - <<'EOF' || { echo "FAIL: install.ps1 sanity parse"; exit 1; }
import sys
src = open('tools/guest-tools/windows/install.ps1', encoding='utf-8-sig').read()
out = []
i, n = 0, len(src)
while i < n:
    c = src[i]
    if c == '#':
        while i < n and src[i] != '\n': i += 1
    elif c == '@' and i + 1 < n and src[i + 1] in "'\"":   # here-string @' ... '@ / @" ... "@
        q = src[i + 1]; i += 2
        while i < n:
            if src[i] == '\n' and i + 2 < n and src[i + 1] == q and src[i + 2] == '@':
                i += 3; break
            i += 1
    elif c in "'\"":
        q = c; i += 1
        while i < n:
            if src[i] == '`' and i + 1 < n: i += 2; continue
            if src[i] == q:
                if q == "'" and i + 1 < n and src[i + 1] == "'": i += 2; continue
                i += 1; break
            i += 1
    elif c == '<' and i + 1 < n and src[i + 1] == '#':
        i += 2
        while i + 1 < n and not (src[i] == '#' and src[i + 1] == '>'): i += 1
        i += 2
    else:
        out.append(c); i += 1
s = ''.join(out)
for a, b in [('{', '}'), ('(', ')'), ('[', ']')]:
    if s.count(a) != s.count(b):
        print("FAIL: install.ps1: unbalanced %s%s: %d vs %d" % (a, b, s.count(a), s.count(b)))
        sys.exit(1)
print("PASS: install.ps1 brackets balanced (strings/comments stripped)")
EOF
# Regressions from a Windows 11 guest (Windows PowerShell 5.1), 2026-12-29:
# 1. sc.exe create with binPath= "`"$exe`" --service": 5.1 re-quotes an
#    argument with a space outside its quotes without escaping the inner
#    quotes, so sc.exe saw binPath= C:\Program plus a stray argument (1639).
#    No sc.exe call may pass a quoted path followed by more text.
# 2. A fresh port has no SPDRP_SECURITY_SDS (setupapi: ERROR_INVALID_DATA);
#    it read as "cannot read" and was skipped silently in standalone mode.
# 3. The service SID can only be looked up once the service exists.
python3 - <<'EOF' || { echo "FAIL: install.ps1 agent install checks"; exit 1; }
import re, sys
src = open('tools/guest-tools/windows/install.ps1', encoding='utf-8-sig').read()
code = '\n'.join(l for l in src.splitlines() if not l.lstrip().startswith('#'))
bad = [l.strip() for l in code.splitlines()
       if re.search(r'sc\.exe\s', l) and re.search(r'"`"[^"]*`"\s+[^"]', l)]
if bad:
    print("FAIL: sc.exe argument with a quoted path and more text (breaks under PowerShell 5.1):", bad); sys.exit(1)
if re.search(r'sc\.exe\s+create\s+\$svcName', code):
    print("FAIL: the agent service is made with sc.exe create again"); sys.exit(1)
if 'New-Service -Name $svcName -BinaryPathName $svcPath' not in code or 'Test-AgentService' not in code:
    print("FAIL: the agent service is not made with New-Service and verified"); sys.exit(1)
if not re.search(r'if \(e == 13\) \{ sddl = ""; return 0; \}', src):
    print("FAIL: GetSddl does not take a missing SDDL (ERROR_INVALID_DATA) as none"); sys.exit(1)
if 'b == null ? 0 : b.Length' not in src:
    print("FAIL: SetSddl cannot delete the SDDL (rollback of a fresh port)"); sys.exit(1)
i_new = code.find('New-Service -Name $svcName')
i_sid = code.find('$svcSid = (New-Object Security.Principal.NTAccount(')
if i_new < 0 or i_sid < 0 or i_sid < i_new:
    print("FAIL: the service SID is looked up before the service is made"); sys.exit(1)
if "'D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GWGR;;;IU)'" not in code:
    print("FAIL: standalone port SDDL changed (SYSTEM, Administrators, interactive users read/write)"); sys.exit(1)
var_colon = [l.strip() for l in code.splitlines()
             if re.search(r'"[^"]*\$(?!env:|script:|global:)[A-Za-z_]\w*:[^\w\\]', l)]
if var_colon:
    print('FAIL: "$name:" in a string is a parse error in PowerShell (write ${name}:):', var_colon); sys.exit(1)
print("PASS: install.ps1: agent service made without sc.exe create quoting, fresh-port SDDL read, SID after create")
EOF
# The real PowerShell parser, where pwsh is installed
if command -v pwsh >/dev/null; then
    pwsh -NoProfile -NonInteractive -Command '$t = $null; $e = $null; [void][System.Management.Automation.Language.Parser]::ParseFile((Resolve-Path "tools/guest-tools/windows/install.ps1"), [ref]$t, [ref]$e); $e | ForEach-Object { "$($_.Extent.StartLineNumber): $($_.Message)" }; exit $e.Count' \
        || { echo "FAIL: install.ps1 does not parse (pwsh)"; exit 1; }
    echo "PASS: install.ps1 parses (pwsh)"
    # the old agent still runs, or its file is locked, while the tools are installed
    pwsh -NoProfile -NonInteractive -File tests/test_install_upgrade.ps1 tools/guest-tools/windows/install.ps1 \
        || { echo "FAIL: install.ps1 upgrading a running agent"; exit 1; }
else
    echo "SKIP: install.ps1 PowerShell parse and upgrade test (no pwsh)"
fi
