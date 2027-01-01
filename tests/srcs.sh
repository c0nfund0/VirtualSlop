# SPDX-License-Identifier: GPL-3.0-or-later
# Sourced by the test scripts that build the machine without a hypervisor:
# where its modules are (docs/CODING.md "Layout"). Run from the repository
# root.
#   MACHINE_SRCS   every module of the portable machine (src/core, bios,
#                  dev, net, disk) and the guest agent's host side
#                  (src/ctl/agent*.c: the snapshot check asks it)
#   CTL_SRCS       the control port, GDB stub and COM1 over TCP (src/ctl):
#                  tests/control_stub.h builds them in
#   HOST_POSIX     the Linux host contract (sockets, threads, -share's file
#                  system); HOST_FS_POSIX is the file system part alone
#   HOST_WIN, HOST_FS_WIN   the same for the Windows build (MinGW, Wine)
#   srcs_except F...  MACHINE_SRCS without the files named (a test that
#                  builds one module itself, with its own compile-time knobs)
AGENT_HOST_SRCS="src/ctl/agent.c src/ctl/agent_proto.c src/ctl/agent_stream.c"
MACHINE_SRCS="$(ls src/core/*.c src/bios/*.c src/dev/*.c src/net/*.c src/disk/*.c) $AGENT_HOST_SRCS"
CTL_SRCS=$(ls src/ctl/*.c | grep -v '/agent')
HOST_FS_POSIX=src/host/host_fs_posix.c
HOST_POSIX="src/host/host_posix.c src/host/sandbox_posix.c $HOST_FS_POSIX"
HOST_FS_WIN=src/host/host_fs_win.c
HOST_WIN="src/host/host_win.c $HOST_FS_WIN"
srcs_except() {
    for f in $MACHINE_SRCS; do
        case " $* " in *" $f "*) ;; *) printf '%s ' "$f" ;; esac
    done
}
