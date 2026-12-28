"""Raw keyboard input and screen setup for POSIX and Windows, plus line editing."""

from __future__ import annotations

import atexit
import codecs
import os
import signal
import sys
import time
from typing import List, Optional

ENTER_SCREEN = "\x1b[?1049h\x1b[2J\x1b[H"
LEAVE_SCREEN = "\x1b[0m\x1b[?25h\x1b[?1049l"

_SEQUENCES = {
    "[A": "UP", "[B": "DOWN", "[C": "RIGHT", "[D": "LEFT", "[H": "HOME", "[F": "END",
    "OA": "UP", "OB": "DOWN", "OC": "RIGHT", "OD": "LEFT", "OH": "HOME", "OF": "END",
    "[1~": "HOME", "[4~": "END", "[7~": "HOME", "[8~": "END", "[3~": "DELETE",
}
_CONTROLS = {"\r": "ENTER", "\n": "ENTER", "\x7f": "BACKSPACE", "\x08": "BACKSPACE",
             "\x01": "HOME", "\x05": "END", "\x15": "CLEAR", "\x03": "INTERRUPT",
             "\x04": "EOF"}
_WINDOWS_KEYS = {"H": "UP", "P": "DOWN", "K": "LEFT", "M": "RIGHT", "G": "HOME", "O": "END",
                 "S": "DELETE"}


def decode_keys(text: str) -> List[str]:
    """Turns raw terminal input into key names and printable characters."""
    keys: List[str] = []
    index = 0
    while index < len(text):
        char = text[index]
        if char == "\x1b":
            end = index + 1
            if end < len(text) and text[end] in "[O":
                end += 1
                while end < len(text) and not ("@" <= text[end] <= "~"):
                    end += 1
                key = _SEQUENCES.get(text[index + 1 : end + 1])
                if key:
                    keys.append(key)
                index = end + 1
                continue
            keys.append("CLEAR")
        elif char in _CONTROLS:
            keys.append(_CONTROLS[char])
        elif char.isprintable():
            keys.append(char)
        index += 1
    return keys


class LineEditor:
    def __init__(self) -> None:
        self.text = ""
        self.cursor = 0
        self.history: List[str] = []
        self._position = 0
        self._draft = ""

    def key(self, key: str) -> Optional[str]:
        """Applies one key; returns the line when ENTER submits it."""
        text, at = self.text, self.cursor
        if key == "ENTER":
            if text.strip() and self.history[-1:] != [text]:
                self.history.append(text)
            self._position = len(self.history)
            self.text, self.cursor = "", 0
            return text
        if key == "BACKSPACE" and at:
            self.text, self.cursor = text[: at - 1] + text[at:], at - 1
        elif key == "DELETE":
            self.text = text[:at] + text[at + 1 :]
        elif key == "LEFT":
            self.cursor = max(0, at - 1)
        elif key == "RIGHT":
            self.cursor = min(len(text), at + 1)
        elif key == "HOME":
            self.cursor = 0
        elif key == "END":
            self.cursor = len(text)
        elif key == "CLEAR":
            self.text, self.cursor = "", 0
        elif key in ("UP", "DOWN"):
            self._recall(-1 if key == "UP" else 1)
        elif len(key) == 1:
            self.text, self.cursor = text[:at] + key + text[at:], at + 1
        return None

    def _recall(self, step: int) -> None:
        position = self._position + step
        if not 0 <= position <= len(self.history):
            return
        if self._position == len(self.history):
            self._draft = self.text
        self._position = position
        self.text = self.history[position] if position < len(self.history) else self._draft
        self.cursor = len(self.text)


class _PosixConsole:
    """Alternate screen with unbuffered, unechoed input; always restored on exit."""

    def __init__(self) -> None:
        self._fd = sys.stdin.fileno()
        self._saved = None
        self._previous = {}
        self._decoder = codecs.getincrementaldecoder("utf-8")("replace")
        self.redraw = True

    def __enter__(self) -> "_PosixConsole":
        import termios

        self._saved = termios.tcgetattr(self._fd)
        atexit.register(self._restore)
        for name in ("SIGTERM", "SIGHUP", "SIGQUIT"):
            number = getattr(signal, name)
            self._previous[number] = signal.signal(number, self._terminate)
        self._previous[signal.SIGTSTP] = signal.signal(signal.SIGTSTP, self._suspend)
        self._previous[signal.SIGCONT] = signal.signal(signal.SIGCONT, self._resume)
        self._setup()
        return self

    def __exit__(self, *exc: object) -> None:
        self._restore()
        atexit.unregister(self._restore)
        for number, handler in self._previous.items():
            signal.signal(number, handler)

    def _setup(self) -> None:
        import tty

        tty.setcbreak(self._fd)
        sys.stdout.write(ENTER_SCREEN)
        sys.stdout.flush()
        self.redraw = True

    def _restore(self) -> None:
        import termios

        try:
            termios.tcsetattr(self._fd, termios.TCSADRAIN, self._saved)
            sys.stdout.write(LEAVE_SCREEN)
            sys.stdout.flush()
        except (OSError, termios.error, ValueError):
            pass  # the terminal is already gone

    @staticmethod
    def _terminate(number: int, frame: object) -> None:
        raise SystemExit(128 + number)

    def _suspend(self, number: int, frame: object) -> None:
        self._restore()
        signal.signal(signal.SIGTSTP, signal.SIG_DFL)
        os.kill(os.getpid(), signal.SIGTSTP)

    def _resume(self, number: int, frame: object) -> None:
        signal.signal(signal.SIGTSTP, self._suspend)
        self._setup()

    def read_keys(self, timeout: float) -> List[str]:
        import select

        if not select.select([self._fd], [], [], timeout)[0]:
            return []
        data = os.read(self._fd, 1024)
        if not data:
            return ["EOF"]
        return decode_keys(self._decoder.decode(data))


def enable_windows_vt():
    """Turns on ANSI sequences in the Windows console; returns a function that undoes it."""
    import ctypes
    from ctypes import wintypes

    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.GetStdHandle.restype = wintypes.HANDLE
    kernel32.GetConsoleMode.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
    kernel32.SetConsoleMode.argtypes = [wintypes.HANDLE, wintypes.DWORD]
    handle = kernel32.GetStdHandle(-11)  # STD_OUTPUT_HANDLE
    mode = wintypes.DWORD()
    if kernel32.GetConsoleMode(handle, ctypes.byref(mode)):
        # ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING
        if kernel32.SetConsoleMode(handle, mode.value | 0x0001 | 0x0004):
            return lambda: kernel32.SetConsoleMode(handle, mode.value)
    return lambda: None


def use_color() -> bool:
    return ("NO_COLOR" not in os.environ and os.environ.get("TERM") != "dumb"
            and sys.stdout.isatty())


class _WindowsConsole:
    def __init__(self) -> None:
        self._undo_vt = lambda: None
        self.redraw = True

    def __enter__(self) -> "_WindowsConsole":
        self._undo_vt = enable_windows_vt()
        atexit.register(self._restore)
        sys.stdout.write(ENTER_SCREEN)
        sys.stdout.flush()
        return self

    def __exit__(self, *exc: object) -> None:
        self._restore()
        atexit.unregister(self._restore)

    def _restore(self) -> None:
        sys.stdout.write(LEAVE_SCREEN)
        sys.stdout.flush()
        self._undo_vt()

    def read_keys(self, timeout: float) -> List[str]:
        import msvcrt

        deadline = time.monotonic() + timeout
        while not msvcrt.kbhit():
            if time.monotonic() >= deadline:
                return []
            time.sleep(0.01)
        keys: List[str] = []
        while msvcrt.kbhit():
            char = msvcrt.getwch()
            if char in ("\x00", "\xe0"):
                key = _WINDOWS_KEYS.get(msvcrt.getwch())
                if key:
                    keys.append(key)
            elif char == "\x1b":
                keys.append("CLEAR")
            else:
                keys += decode_keys(char)
        return keys


def open_console():
    return _WindowsConsole() if os.name == "nt" else _PosixConsole()
