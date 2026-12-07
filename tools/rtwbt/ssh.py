"""ssh into harness VMs (root, harness key, localhost-forwarded port)."""

import subprocess
import time

from . import config


def _base(port):
    return ["ssh", "-i", config.SSH_KEY, "-p", str(port),
            "-o", "StrictHostKeyChecking=no",
            "-o", "UserKnownHostsFile=/dev/null",
            "-o", "LogLevel=ERROR",
            "-o", "ConnectTimeout=5",
            "-o", "ServerAliveInterval=5",
            "root@127.0.0.1"]


def run(port, cmd, check=True, capture=False, input=None, timeout=None):
    """Run a shell command in the guest."""
    r = subprocess.run(_base(port) + [cmd], input=input, timeout=timeout,
                       capture_output=capture, check=False)
    if check and r.returncode != 0:
        err = r.stderr.decode(errors="replace") if capture and r.stderr else ""
        raise RuntimeError(f"guest command failed ({r.returncode}): {cmd}\n{err}")
    return r


def wait_up(port, timeout=180):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        r = subprocess.run(_base(port) + ["true"], capture_output=True)
        if r.returncode == 0:
            return
        time.sleep(1)
    raise TimeoutError(f"ssh on port {port} not up after {timeout}s")


def push_tree(port, local_dir, remote_dir):
    """Copy a directory tree into the guest, preserving mtimes (so make
    rebuilds only what changed)."""
    tar = subprocess.Popen(["tar", "-C", local_dir, "-cf", "-", "."],
                           stdout=subprocess.PIPE)
    run(port, f"mkdir -p {remote_dir} && tar -C {remote_dir} -xpf -",
        input=tar.stdout.read())
    tar.wait()


def fetch(port, remote_path, local_path):
    with open(local_path, "wb") as f:
        r = subprocess.run(_base(port) + [f"cat {remote_path}"], stdout=f)
    if r.returncode != 0:
        raise RuntimeError(f"fetch {remote_path} failed")
