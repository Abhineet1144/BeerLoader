#!/usr/bin/env python3
"""Verify private X11 connectivity without exposing host display sockets.

Requires a running Wayland session, Xwayland, xauth, xdpyinfo and bubblewrap.
This is a host capability probe, not a Beer launcher or a Windows sandbox.
"""

import errno
import os
from pathlib import Path
import secrets
import select
import shutil
import socket
import subprocess
import sys
import tempfile


DISPLAY_NUMBER = 9876  # No server-created pathname or abstract X11 listener.
DISPLAY = f":{DISPLAY_NUMBER}"
TIMEOUT = 8


def find_command(name):
    path = shutil.which(name)
    if path is None:
        raise RuntimeError(f"missing host dependency: {name}")
    return path


def make_authority(xauth, path):
    path.touch(mode=0o600, exist_ok=False)
    # Keep the cookie out of argv and logs. Use the same hostname for the
    # server and namespace client so Xlib resolves the FamilyLocal entry.
    subprocess.run([xauth, "-q", "-f", path],
                   input=f"add {DISPLAY} . {secrets.token_hex(16)}\n", text=True,
                   check=True, timeout=TIMEOUT)


def check_socket_denied(bwrap, sandbox, address, expected_errno):
    code = """import socket, sys
with socket.socket(socket.AF_UNIX) as s:
    address = ('\\0' + sys.argv[1][1:]) if sys.argv[1].startswith('@') else sys.argv[1]
    try:
        s.connect(address)
    except OSError as error:
        if error.errno != int(sys.argv[2]):
            raise
    else:
        sys.exit('namespace client reached a host Unix socket')
"""
    subprocess.run([bwrap, *sandbox, "/usr/bin/python3", "-c", code, address,
                    str(expected_errno)], check=True, timeout=TIMEOUT)


def probe():
    xwayland, xauth, bwrap, xdpyinfo = map(find_command,
                                         ("Xwayland", "xauth", "bwrap", "xdpyinfo"))
    if not os.environ.get("WAYLAND_DISPLAY"):
        raise RuntimeError("WAYLAND_DISPLAY is not set")

    with tempfile.TemporaryDirectory(prefix="beer-display-") as tmp:
        directory = Path(tmp)
        auth, wrong = directory / "auth", directory / "wrong"
        listener, canary = directory / "private-x11", directory / "host-canary"
        abstract = "beer-display-" + secrets.token_hex(16)
        make_authority(xauth, auth)
        make_authority(xauth, wrong)
        with (socket.socket(socket.AF_UNIX) as private,
              socket.socket(socket.AF_UNIX) as host_path,
              socket.socket(socket.AF_UNIX) as host_abstract,
              (directory / "xwayland.log").open("w+") as log):
            private.bind(str(listener))
            host_path.bind(str(canary))
            host_abstract.bind("\0" + abstract)
            for endpoint in (private, host_path, host_abstract):
                endpoint.listen()
            # Positive controls: both host sockets really accept connections
            # outside the namespace.
            for address in (str(canary), "\0" + abstract):
                with socket.socket(socket.AF_UNIX) as client:
                    client.connect(address)

            read_fd, write_fd = os.pipe()
            try:
                server = subprocess.Popen(
                    [xwayland, DISPLAY, "-rootless", "-shm", "-nolisten", "tcp",
                     "-nolisten", "unix", "-nolisten", "local", "-listenfd",
                     str(private.fileno()), "-displayfd", str(write_fd), "-auth", auth],
                    pass_fds=(private.fileno(), write_fd), stdout=log, stderr=log,
                    env={key: os.environ[key] for key in ("PATH", "XDG_RUNTIME_DIR",
                                                          "WAYLAND_DISPLAY") if key in os.environ})
            except BaseException:
                os.close(read_fd)
                raise
            finally:
                os.close(write_fd)
            private.close()

            try:
                with os.fdopen(read_fd, "rb", buffering=0) as ready:
                    if not select.select([ready], [], [], TIMEOUT)[0] or ready.read(64) != f"{DISPLAY_NUMBER}\n".encode():
                        log.seek(0)
                        raise RuntimeError(f"private Xwayland did not become ready: {log.read().strip()}")

                sandbox = ["--unshare-user", "--unshare-net", "--unshare-pid",
                           "--unshare-ipc", "--disable-userns", "--die-with-parent",
                           "--clearenv", "--ro-bind", "/usr", "/usr"]
                for library in ("/lib", "/lib64"):
                    if Path(library).is_dir():
                        sandbox.extend(["--ro-bind", library, library])
                sandbox.extend(["--proc", "/proc", "--dev", "/dev", "--tmpfs", "/tmp",
                                "--dir", "/tmp/.X11-unix", "--ro-bind", listener,
                                f"/tmp/.X11-unix/X{DISPLAY_NUMBER}", "--chdir", "/tmp",
                                "--setenv", "DISPLAY", DISPLAY])

                check_socket_denied(bwrap, sandbox, str(canary), errno.ENOENT)
                check_socket_denied(bwrap, sandbox, "@" + abstract, errno.ECONNREFUSED)
                for authority, allowed in ((wrong, False), (auth, True)):
                    result = subprocess.run(
                        [bwrap, *sandbox, "--ro-bind", authority, "/authority", "--setenv",
                         "XAUTHORITY", "/authority", xdpyinfo], capture_output=True,
                        text=True, timeout=TIMEOUT)
                    if allowed and (result.returncode or "vendor string:" not in result.stdout):
                        raise RuntimeError(f"private display connection failed: {result.stderr.strip()}")
                    denied = any(message in result.stderr.lower() for message in
                                 ("authorization", "invalid mit-magic-cookie-1 key"))
                    if not allowed and (not result.returncode or not denied):
                        raise RuntimeError(f"wrong-cookie check did not reject authorization: {result.stderr.strip()}")
            finally:
                server.terminate()
                try:
                    server.wait(timeout=TIMEOUT)
                except subprocess.TimeoutExpired:
                    server.kill()
                    server.wait()


if __name__ == "__main__":
    try:
        probe()
    except (OSError, RuntimeError, subprocess.SubprocessError) as error:
        sys.exit(f"private display probe failed: {error}")
    print("private X11 reachable only with its cookie; host pathname and abstract sockets blocked")