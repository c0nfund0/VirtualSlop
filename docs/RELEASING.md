# Releasing VirtualSlop

How a numbered version is made. Only the owner tags and publishes a
release; agents prepare the commit and stop there (AGENTS.md rule 4,
docs/CODING.md 10).

## Version numbers

`MAJOR.MINOR.PATCH` ([Semantic Versioning](https://semver.org)). Before
1.0: MINOR for new features or anything incompatible (options, config,
snapshot or `-tpm` state formats, guest-visible hardware), PATCH for fixes
only. The number lives in one place, `src/version.h`
(`VSLOP_VERSION_NUM`); every program prints it (`vslop -version`,
`vslop-agent --version`, the window titles, vslop-manager's title). Builds
from a git checkout add the commit, `0.1.0 (v0.1.0-3-g1234abcd56)`, and a
`-dirty` suffix when the tree had uncommitted changes; a release build
must show neither (it is built from the tag). Until a `vX.Y.Z` tag
exists, `tools/version_info.sh` (and build.bat) count from the commit that
last changed the `#define VSLOP_VERSION_NUM` line and write the same form,
`v0.1.0-113-g2373ce10c0`. `-version`'s third line is the build date
(`SOURCE_DATE_EPOCH` sets it for a reproducible build), and the Windows
programs' VERSIONINFO (src/versioninfo.rc) carries `X,Y,Z,N` - N the
commits since the tag, 0 for a release - and the same text.

## Steps

1. **Prepare the release commit** (on a branch, like any change):
   - `src/version.h`: the new number.
   - `CHANGELOG.md`: move the lines under "Unreleased" to a new
     `## [X.Y.Z] - YYYY-MM-DD` heading, leave "Unreleased" empty, update
     the compare links at the bottom.
   - AGENTS.md and `docs/status.js` if the state they describe changed.
2. **Test it.**
   - Linux: `make clean && make && make test` - every test passes or skips
     with a reason; `tests/test_hardening.sh` is part of it.
   - CI green on the commit: the Linux tests and the MSVC build.
   - On WHP (the bench, docs/AGENT_HANDOFF.md): at least one Windows 11
     and one Linux guest boot with the MSVC `vslop.exe` from CI and with
     the MinGW one; vslop-manager starts a VM.
3. **Tag** (owner): after the release commit is merged into `bootstrap`,

       git tag -s vX.Y.Z -m "VirtualSlop X.Y.Z"
       git push origin vX.Y.Z

   A signed tag (`-s`) if the owner has a signing key set up; otherwise
   `-a`.
4. **Build the artifacts from the tag**, in a clean checkout
   (`git clone --branch vX.Y.Z ...`), so the version shows no `-dirty`:
   - Linux: `make` gives `build/vslop` and `build/vslop-agent`
     (static). `vslop` links the build machine's glibc, OpenSSL and SDL2
     dynamically: say which distribution it was built on.
   - Windows, MinGW (with TPM): `tools/build_mingw_tpm.sh`, then `make`
     gives `build/vslop.exe`, `build/vslop-manager.exe` and
     `build/vslop-agent.exe`.
   - Windows, MSVC (no TPM): the `vslop-windows` artifact of the CI run on
     the tag, or `build.bat` in a VS x64 Native Tools prompt.
   - The guest tools disc: `python3 tools/make_guest_tools.py` (pinned and
     hash-checked downloads, `tools/guest-tools.lock`).
5. **Check the artifacts.**
   - `python3 tools/check_hardening.py --require default build/vslop
     build/vslop-agent build/*.exe`; for the MSVC files add `--msvc` (CFG,
     CET compatibility and /GS cookies must be there too). Runs on Windows
     too for the PE files (Python only).
   - `vslop -version` and `vslop.exe -version` print exactly `X.Y.Z (vX.Y.Z)`
     on the first line, and `features: tpm` (plus `sdl` on Linux) on the second.
   - `sha256sum` of every file into `SHA256SUMS`.
6. **Publish** (owner): a GitHub release for the tag, with the CHANGELOG
   section as its text, the files and `SHA256SUMS`, e.g.

       gh release create vX.Y.Z --title "VirtualSlop X.Y.Z" --notes-file NOTES.md \
           vslop-X.Y.Z-linux-x86_64.tar.gz vslop-X.Y.Z-windows-x64.zip \
           vslop-tools-X.Y.Z.iso SHA256SUMS

## Licences in a release

- vslop itself is GPL-2.0-or-later. A build linked with libtpms and
  OpenSSL 3 (any `vslop` with TPM) is distributed under GPLv3 as a whole
  (README.md "Licences of linked libraries"); the release text says
  which files have the TPM.
- Binary releases need the corresponding source: the tag is it, plus the
  exact versions of what was linked in (`tools/build_mingw_tpm.sh` and
  `tools/fetch_*.sh` pin them). Name them in the release text.
- The guest tools disc carries virtio-win drivers and WinFsp under their
  own licences (`tools/guest-tools/README*`).

## What is not automated yet

No release workflow builds or uploads anything; steps 4-6 are by hand.
A workflow for it changes `.github/workflows/`, which needs the owner's
review (docs/CODING.md 10).
