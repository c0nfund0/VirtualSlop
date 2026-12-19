# SPDX-License-Identifier: GPL-3.0-or-later
# free_port: a TCP port on 127.0.0.1 that nothing listens on now, from the
# OS (bind to port 0). Sourced by the guest tests that give vslop a
# -control/-serial port: ports made from $$ collided when tests ran side by
# side (two agents' runs at once), and the control port then failed to listen.
free_port() {
    python3 -c 'import socket; s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])'
}
