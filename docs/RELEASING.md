# Releasing VirtualSlop

How versions are made and published. The workflows build and upload
everything. Since 2026-12-19 the owner lets the agent start the Release
workflow, which makes the tag and a **draft**; only the owner presses
**Publish release**, after the Windows checks (AGENTS.md rules 4 and 10).

## Channels

| Channel | What | How it is published | vslop-manager offers it |
|---|---|---|---|
| Stable | tag `vX.Y.Z` | a normal GitHub release, published by the owner after the gate below | on every channel (the default: Stable) |
| Release candidate | tag `vX.Y.Z-rcN` | a GitHub **pre-release**, published by the owner | on "Release candidates" and "Development builds" |
| Development build | tag `dev`, moved to each commit | the pre-release "Development build", replaced automatically after every push to `bootstrap` whose Linux tests and Windows build pass | on "Development builds" only, with a warning |

Development builds are never run on WHP before they are published. GitHub's
"latest release" is always the newest stable one (pre-releases never are).

## How to make a release (owner, on the GitHub website, no git needed)

1. **The commit to release is `bootstrap`'s head** (no release commit is
   needed: version.h already holds the milestone, below) and its CI is
   green: on the repository page, the commit's check mark,
   or Actions > "Linux tests" and "Windows build" for it. A push to
   `bootstrap` runs only a smoke test; the whole suite runs nightly and
   again in the release run (step 4). To see it before tagging: Actions >
   "Linux tests" > Run workflow on `bootstrap` (mode `full`).
2. **The WHP checks** (the gate, below) pass with the `vslop-windows` and
   `vslop-windows-mingw-0` artifacts of that CI run.
3. **Start the release:** Actions > **Release** (left list) > **Run
   workflow** (right). "Use workflow from": `bootstrap`. "Tag": `v0.2.0`
   (or `v0.2.0-rc1` for a release candidate). Press the green **Run
   workflow**. The run releases the commit at `bootstrap`'s head when it
   starts: it checks that the tag matches `src/version.h`, runs the whole
   test suite on that commit, and only when it passes makes the tag there
   and builds. To release an older commit of `bootstrap`, push a tag on
   it instead (below).
4. **Wait** for the run (about 20-25 minutes: the whole test suite, about
   15 minutes in four jobs side by side; then the build, about 5 minutes).
   It ends with a **draft** release. If a test fails, no tag is made and
   nothing is built: fix the cause through a pull request and start
   again.
5. **Review the draft:** Code > Releases (right column) > the draft
   "VirtualSlop 0.2.0". Check the notes (the CHANGELOG section) and the
   files: two Windows zips, the Linux tarball, the tools ISO, `SHA256SUMS`.
   Edit the text if needed.
6. **Publish:** the pencil (Edit) > **Publish release**. For a release
   candidate leave "Set as a pre-release" ticked. Users of vslop-manager
   on that channel see it within a day.

With git instead of step 3 (the tag push starts the same workflow):

    git fetch origin && git checkout origin/bootstrap
    git tag -s v0.2.0 -m "VirtualSlop 0.2.0"     # -a if there is no signing key
    git push origin v0.2.0

Do **not** start with Releases > "Draft a new release" on the website: a
draft made there creates its tag only when it is published, so nothing is
built for it. If a release was published on the website with a new tag
anyway, the tag's creation starts the workflow (GitHub sends a tag push
event for it; not tried here yet) and the files are added to that
published release, with a warning in the run.

If a run fails after making the tag (in the build or publish job), and
the cause was outside the commit (a download, a runner): press **Re-run
failed jobs** on that run. Run workflow with the same tag works too while
`bootstrap`'s head is still the tagged commit; once it moved on, the run
refuses (the tag is on another commit). If the commit has to change,
delete the tag first (Code > Tags > the tag > Delete; a published release
of it, too).

## The path to a stable release (owner, 2026-12-20)

Each milestone (0.4, 0.5, ...) reaches users in two steps, so it is used
for a few days before every user is offered it:

1. **Release candidate:** `vX.Y.0-rc1` (Release > Run workflow with that
   tag), a pre-release offered only on the "Release candidates" and
   "Development builds" channels. The owner runs the bench list and uses
   it on real VMs. A bug found goes into a fix and `-rc2`, and so on.
2. **Stable:** `vX.Y.0` on the commit of the last candidate (or a later
   one with fixes only), when the last candidate has been in use for a few
   days (3-5) with no new bug. Then the owner publishes it.

Fixes to a published stable version come out as patch releases
(`vX.Y.1`) whenever needed, without new features.

## Version numbers and the CHANGELOG: no bump at release time

- `src/version.h` holds the milestone being worked on from its **first**
  commit: when 0.4 work starts, `VSLOP_VERSION_NUM` becomes `0.4.0`.
  Every candidate (`v0.4.0-rc1`, `-rc2`) and the stable tag `v0.4.0` are
  made from that number; the release check accepts a tag `vX.Y.Z` or
  `vX.Y.Z-rcN` whose X.Y.Z is version.h's. A patch release's first fix
  sets `0.4.1`.
- What a build reports is the git description (`v0.3.0-12-gabc1234`):
  a development build of 0.4 is older than `v0.4.0-rc1` for the update
  check, as it should be.
- `CHANGELOG.md`: new work goes under "Unreleased", and the release notes
  of a candidate and of the stable release are that section (the release
  tool takes `## [X.Y.Z]` if present, else "Unreleased"). The first commit
  of the **next** milestone moves those lines to `## [X.Y.Z] - DATE` (the
  stable release's publication date) and updates the compare links at the
  bottom, in the same commit that sets the next version in version.h.
- Compatibility fixtures: the first commit of the next milestone also
  adds `tests/compat/X.Y/` for the release just published, written by
  that release's own build with `tests/compat/make_fixtures.sh`, so
  `tests/test_compat.sh` keeps loading what every release wrote
  (docs/CONTROL_API.md and docs/VM_FORMAT.md "Stable since 0.4").
- So the release itself needs no commit: tag, test, build, publish.
  AGENTS.md and `docs/status.js` describe the state as each change lands.

## The gate (before a stable release)

- Linux: the full `make clean && make && make test`, every test passing or
  skipping with a reason (`tests/test_hardening.sh` included).
- CI green on the commit: Linux tests and Windows build of its push to
  `bootstrap` (a smoke test), the last nightly run, and the CodeQL gate
  (no open Critical or High alert; the release's first job checks it
  again and stops otherwise). The release itself then runs the whole
  suite on the commit before it tags or builds anything.
- On WHP (the bench, docs/AGENT_HANDOFF.md): at least one Windows 11 and
  one Linux guest boot with the MSVC `vslop.exe` from CI and with the MinGW
  one; vslop-manager starts a VM.

A release candidate needs CI only; the WHP checks are what it is for.

## What the workflows do

`.github/workflows/release.yml` (tag push or Run workflow):

1. **check** (read-only, makes nothing): no open Critical or High CodeQL
   alert on `bootstrap`, nor one fixed there only after the released
   commit, which CodeQL must have analysed (`tools/codeql_gate.sh`); the name must be
   `vX.Y.Z` or `vX.Y.Z-rcN` and match `src/version.h`; the commit must be
   on `bootstrap` and be the run's own commit (`github.sha`: the pushed
   tag's commit, or the head of the branch Run workflow started from;
   the tests check out exactly that); a tag of that name on another
   commit is refused.
2. **tests** (`linux-tests.yml` called with `mode: full`, read-only):
   the whole suite on that commit, the same jobs as the nightly run
   (four make-test jobs, sanitizers, windows-native, workflow-lint),
   about 15 minutes.
3. **tag**, after the tests passed: on Run workflow it creates the tag
   (a lightweight tag made with the workflow's token, which starts no
   second run; refused if the name appeared on another commit meanwhile).
   A pushed tag exists already.
4. **build** (`release-build.yml`, read-only), from clean checkouts of the
   commit:
   - Ubuntu 24.04: `build/vslop` (glibc 2.39; libtpms static from
     `tools/fetch_libtpms.sh`, the system's OpenSSL 3 and SDL2 dynamic)
     and the static `build/vslop-agent`; with MinGW-w64 and the pinned
     OpenSSL + libtpms + TRE (`tools/build_mingw_tpm.sh`): `vslop.exe`
     with the TPM, `vslop-manager.exe`, `vslop-agent.exe`; the guest tools
     disc (`tools/make_guest_tools.py`) and licence texts from the pinned
     tarballs (`tools/release_tool.py licences`).
     `SOURCE_DATE_EPOCH` is the commit's time.
   - Ubuntu 22.04: build OVMF from pinned EDK2 with Secure Boot and TPM 2.0
     using `tools/make_ovmf_release.sh`. Verify the VARS templates against
     `tools/ovmf.lock`, check the enrolled keys and Secure Boot setting,
     and record the firmware hashes for packaging.
   - Windows: `build.bat` with MSVC (no TPM).
   - Checks: the version every program carries is exactly `X.Y.Z (vTAG)`
     (`tools/release_tool.py check-version`; no `-dirty`), `vslop
     -version` says so and lists `tpm`, `tools/check_hardening.py
     --require default` (MSVC: `--msvc` too), the checkout unchanged by
     the build.
   - **sign**: the hook for Authenticode signing (below); skipped today.
   - **package**: `vslop-X.Y.Z-windows-x64.zip` (MinGW + TPM programs,
     README, LICENSE, CHANGES.md = the CHANGELOG section, bootdemo.img, vslbench64.iso, NOTICE.txt on
     GPLv3 and the sources, `licences/`), `vslop-X.Y.Z-windows-x64-msvc.zip`,
     and `vslop-X.Y.Z-linux-x86_64.tar.gz`. All three include
     `vslop-tools.iso` beside vslop, identical to the standalone
     `vslop-tools-X.Y.Z.iso`. The guest's programs (`vslop-agent`, the screen
     service) are only on that disc, not beside vslop. The Windows ZIPs include OVMF beside the
     programs, and the Linux tarball includes it under `firmware/`.
     The four firmware files, `OVMF-BUILD-INFO.txt` and `NOTICE-ovmf.txt`
     are also standalone release assets. `SHA256SUMS` covers the archives and standalone files.
     Fixed file times make packaging reproducible from the same build outputs.
5. **publish**: GitHub artifact attestations (build provenance, Sigstore)
   for every file, then `gh release create TAG --draft` (`--prerelease`
   for `-rc`) with the CHANGELOG section and a list of the files as notes.
   Never published by the workflow. Permissions: `contents: write`,
   `id-token: write`, `attestations: write`, in this job only.

`.github/workflows/dev-build.yml` follows "Linux tests" and "Windows
build" (`workflow_run`). When both passed for the same push to
`bootstrap` of this repository, and that commit is still `bootstrap`'s
tip, it runs the same build with the label `dev`, moves the tag `dev`
there, deletes the old "Development build" pre-release and makes a new
one (fresh date) with the files, attestations and notes that say it is
untested on WHP. The line `vslop-build: v0.2.0-5-gabcdef1234` in the notes
is what vslop-manager compares. Runs caused by pull requests or forks are
ignored by the gate.

## Checking downloaded files

    sha256sum -c SHA256SUMS
    gh attestation verify vslop-0.2.0-windows-x64.zip -R c0nfund0/VirtualSlop

The attestation says which workflow run on which commit built the file.

## Signing the Windows programs (hook, not set up)

Windows SmartScreen warns about unsigned programs. Signing is undecided
(SignPath Foundation's free programme for open source, Azure Artifact
Signing, or an OV certificate in a cloud HSM such as Certum or SSL.com
eSigner). `release-build.yml` has a `sign` job between the builds and
packaging for it:

- It runs only when the repository variable `SIGNING` (Settings > Secrets
  and variables > Actions > Variables) is `signpath`, `azure` or
  `certificate`; today it then fails on purpose, since no signing step
  exists. Leave `SIGNING` unset.
- To add one: in that job, download `rel-windows-mingw` and
  `rel-windows-msvc`, sign every `.exe` (timestamped), verify (`signtool
  verify /pa`), and upload them again under the same names with
  `overwrite: true`. Packaging, `SHA256SUMS` and the attestations come
  after it, so they cover the signed files.
- Credentials go into a GitHub **environment** (Settings > Environments)
  with the owner as required reviewer, used only by the `sign` job, never
  into the repository. The change to the workflow is reviewed by the
  owner (AGENTS.md rule 10).

## Version numbers

`MAJOR.MINOR.PATCH` ([Semantic Versioning](https://semver.org)). Before
1.0: MINOR for new features or anything incompatible (options, config,
snapshot or `-tpm` state formats, guest-visible hardware), PATCH for fixes
only. The number lives in one place, `src/version.h`
(`VSLOP_VERSION_NUM`); every program prints it (`vslop -version`,
`vslop-agent --version`, the window titles, vslop-manager's title). Builds
from a git checkout add the commit, `0.2.0 (v0.2.0-3-g1234abcd56)`, and a
`-dirty` suffix when the tree had uncommitted changes; a release build
shows neither (it is built from the tag: `0.2.0 (v0.2.0)`, a release
candidate `0.2.0 (v0.2.0-rc1)`). Until a `vX.Y.Z` tag exists,
`tools/version_info.sh` (and build.bat) count from the commit that last
changed the `#define VSLOP_VERSION_NUM` line and write the same form.
`-version`'s third line is the build date (`SOURCE_DATE_EPOCH` sets it for
a reproducible build), and the Windows programs' VERSIONINFO
(src/versioninfo.rc) carries `X,Y,Z,N` - N the commits since the tag, 0
for a release - and the same text.

vslop-manager orders versions as MAJOR.MINOR.PATCH, then a release above
its candidates (`-rc1` < `-rc2` < the release), then the commits since
the tag (`git describe`'s `-N-`). A release candidate and the release
should not be tagged on the same commit (git describe could name either).

## Licences in a release

- vslop is GPL-3.0-or-later (since 2026-12-19); libtpms (BSD-style) and
  OpenSSL 3 (Apache-2.0) are compatible with it (README.md "Licences of
  linked libraries"); `NOTICE.txt` in the packages lists them and which
  files have the TPM.
- Binary releases need the corresponding source: the tag is it, plus the
  exact versions of what was linked in (`tools/third_party.lock`, named
  in the release notes); their licence texts are in `licences/`.
- The guest tools disc carries virtio-win drivers and WinFsp under their
  own licences (`tools/guest-tools/README*`).
- The OVMF firmware files are built from the pinned EDK2 commit
  (`tools/ovmf.lock` also pins the certificate downloads and the VARS
  template hashes); edk2 is BSD-2-Clause-Patent, the Microsoft certificates are
  public under the Microsoft UEFI CA program, and `NOTICE-ovmf.txt` in each
  package says so with the full license text and URLs.
