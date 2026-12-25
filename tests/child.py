"""Starts a program that ends when the test ends, even if somebody kills the test."""
import ctypes
import signal
import subprocess

PR_SET_PDEATHSIG = 1
libc = ctypes.CDLL(None)


def start(args, **more):
    return subprocess.Popen([str(a) for a in args], preexec_fn=lambda: libc.prctl(PR_SET_PDEATHSIG, signal.SIGKILL), **more)
