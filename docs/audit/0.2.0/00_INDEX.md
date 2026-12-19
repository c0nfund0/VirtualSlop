# Independent Security Audit — VirtualSlop v0.2.0

## Document control

| Field | Value |
|---|---|
| Report ID | VS-AUDIT-2026-0.2.0 |
| Project | VirtualSlop — a small PC virtual machine for Windows (Windows Hypervisor Platform) and Linux (KVM) |
| Repository | https://github.com/c0nfund0/VirtualSlop |
| Product version under review | **0.2.0** (`src/version.h`: `VSLOP_VERSION_NUM "0.2.0"`; `CHANGELOG.md [0.2.0] - 2026-12-19`) |
| **Commit under review (pinned)** | **`dafe81f595affee5a0d006ca67687c65daa2b901`** |
| Branch | `bootstrap` (remote `HEAD` at review time; the commit CI was building/testing for the 0.2.0 release) |
| Commit date | 2026-12-19 13:14:45 +0200 (author c0nfund0) |
| Review date | 2026-12-19 |
| Reviewer | Independent security review (Mistral Vibe, AI-assisted manual source audit) |
| Classification | Public (intended for storage in git, e.g. under `docs/audit/`) |
| Codebase size | ~56,161 LOC in `src/` (C/H/Rust/asm); ~26,505 LOC in device emulators alone; 18 fuzz targets in `tests/fuzz/` |

### Commit pinning note

The review was performed on the tree at `dafe81f595affee5a0d006ca67687c65daa2b901`. When the review
started, the remote `HEAD` was `90c6b13bbddf4f55da2ebec452e6f2c258806905`; the only delta between
those two commits is 3 CI workflow files (`.github/workflows/{fuzz,linux-tests,release-build}.yml`,
+12 lines), so **every source-code finding below is identical for both commits**. To reproduce the
review exactly:

```sh
git clone https://github.com/c0nfund0/VirtualSlop.git && cd VirtualSlop
git checkout dafe81f595affee5a0d006ca67687c65daa2b901
```

Both security-fix branches (`security/sec-004-009-012-fixes`, `security/sec-007-008-fixes`)
are merged into the reviewed commit (`git merge-base --is-ancestor` = yes for both).

## Contents

1. [01 Executive summary](01_executive_summary.md)
2. [02 Scope, threat model, methodology, limitations](02_scope_methodology.md)
3. [03 Findings — High severity](03_findings_high.md)
4. [04 Findings — Medium severity](04_findings_medium.md)
5. [05 Findings — Low and Info severity](05_findings_low_info.md)
6. [06 Verification of previously reported findings (SEC-001…013 etc.)](06_prior_fixes.md)
7. [07 Secure design decisions observed](07_secure_design.md)
8. [08 Code quality assessment](08_code_quality.md)
9. [09 Recommendations and remediation priorities](09_recommendations.md)
10. [10 Appendix: severity rubric, files reviewed, stats](10_appendix.md)
