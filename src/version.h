// SPDX-License-Identifier: GPL-2.0-or-later
// The release number of vslop, vslop-manager and vslop-agent. Changed only
// when a release is made (docs/RELEASING.md), together with CHANGELOG.md.
// The Makefile adds the git commit (VSLOP_GIT, from `git describe`) when it
// builds from a checkout; a build without git shows the number alone.
#ifndef VSLOP_VERSION_H
#define VSLOP_VERSION_H

#define VSLOP_VERSION_NUM "0.1.0"

#ifdef VSLOP_GIT
#define VSLOP_VERSION VSLOP_VERSION_NUM " (" VSLOP_GIT ")"
#else
#define VSLOP_VERSION VSLOP_VERSION_NUM
#endif

#endif
