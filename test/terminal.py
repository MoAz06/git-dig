"""Runs a program as if somebody started it on a terminal."""
import os
import subprocess
import sys
import threading
import uuid

if sys.platform == "win32":
    import _winapi
    import msvcrt
else:
    import fcntl
    import pty
    import struct
    import termios


def run(command, env, rows):
    """On a terminal with this many lines. Gives the exit status and the bytes that appeared there."""
    return (on_git_bash if sys.platform == "win32" else on_pty)(command, env, rows)


def on_pty(command, env, rows):
    terminal, end = pty.openpty()
    fcntl.ioctl(end, termios.TIOCSWINSZ, struct.pack("HHHH", rows, 100, 0, 0))
    program = subprocess.Popen(command, env=env, stdin=end, stdout=end, stderr=end, start_new_session=True)

    # A Mac throws away what was not read yet when this end is closed. So it stays open, and a zero byte comes last.
    def mark_the_end():
        program.wait()
        os.write(end, b"\0")

    threading.Thread(target=mark_the_end).start()
    seen = b""
    while not seen.endswith(b"\0"):
        seen += os.read(terminal, 65536)
    os.close(end)
    os.close(terminal)
    return program.wait(), seen[:-1].replace(b"\r\n", b"\n")


def on_git_bash(command, env, rows):
    """A pseudoconsole of Windows draws the screen again in its own way. The terminal of Git Bash is a pipe
    with a special name, so there we see every byte. It does not have a size: git-dig always starts the
    pager, and for a large terminal that is cat."""
    name = rf"\\.\pipe\msys-{uuid.uuid4().hex[:16]}-pty0-to-master"
    duplex, access = _winapi.PIPE_ACCESS_DUPLEX, _winapi.GENERIC_READ | _winapi.GENERIC_WRITE
    terminal = _winapi.CreateNamedPipe(name, duplex, 0, 1, 65536, 65536, 0, _winapi.NULL)
    end = msvcrt.open_osfhandle(_winapi.CreateFile(name, access, 0, _winapi.NULL, _winapi.OPEN_EXISTING, 0, _winapi.NULL), 0)
    program = subprocess.Popen(command, env=dict(env, GIT_PAGER="cat") if rows >= 100 else env, stdin=end, stdout=end, stderr=end)
    os.close(end)
    seen = b""
    try:
        while True:
            seen += _winapi.ReadFile(terminal, 65536)[0]
    except BrokenPipeError:  # every program that had it is gone
        _winapi.CloseHandle(terminal)
    return program.wait(), seen
