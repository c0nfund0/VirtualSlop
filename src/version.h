// SPDX-License-Identifier: GPL-3.0-or-later
// The release number of vslop, vslop-manager and vslop-agent. Changed only
// when a release is made (docs/RELEASING.md), together with CHANGELOG.md.
// A build from a checkout says which commit it is: the Makefile and
// build.bat write build/gen/vslop_build.h (tools/version_info.sh) and
// define VSLOP_BUILD_INFO for the files that print the version; it gives
// VSLOP_GIT (`git describe`, e.g. v0.1.0-96-gd906b1fb3f, -dirty with
// uncommitted changes), VSLOP_BUILD_DATE and the VERSIONINFO values
// (src/versioninfo.rc). A build without git shows the number alone.
#ifndef VSLOP_VERSION_H
#define VSLOP_VERSION_H

#define VSLOP_VERSION_NUM "0.4.3"

#ifdef VSLOP_BUILD_INFO
#include "vslop_build.h"
#endif

#ifdef VSLOP_GIT
#define VSLOP_VERSION VSLOP_VERSION_NUM " (" VSLOP_GIT ")"
#else
#define VSLOP_VERSION VSLOP_VERSION_NUM
#endif
#ifndef VSLOP_BUILD_DATE
#define VSLOP_BUILD_DATE "unknown"
#endif

#endif
