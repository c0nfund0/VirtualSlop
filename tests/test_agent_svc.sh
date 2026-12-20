#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: tools/guest-agent/vslop-agent.c tools/guest-tools/windows/install.ps1
# The Windows guest agent's service-mode policy without a hypervisor:
# build/vslop-agent.exe --selftest under Wine checks the pipe allow-list
# (clipboard/file frames only; INFO/POWER/TIME_SET never relayed), the
# pipe SDDL (service + active-session user ACEs, no interactive users), the
# relay byte caps and the client image-path rules. install.ps1 gets a
# bracket/string/comment sanity parse (full PowerShell checks run on the
# Windows bench).
set -e
cd "$(dirname "$0")/.."
B=build/agent-svc-test
rm -rf $B; mkdir -p $B
if ! command -v x86_64-w64-mingw32-gcc >/dev/null; then echo "SKIP: agent service selftest (no MinGW-w64)"; exit 0; fi
make build/vslop-agent.exe >/dev/null
if command -v wine >/dev/null; then
    wine build/vslop-agent.exe --selftest >$B/log 2>&1 || { cat $B/log; echo "FAIL: agent service selftest under Wine"; exit 1; }
    grep -q "^PASS" $B/log || { cat $B/log; echo "FAIL: no PASS line"; exit 1; }
    echo "PASS: agent service selftest under Wine: $(tail -n 1 $B/log)"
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
