#!/usr/bin/env python3
"""PyInstaller entry point for the djAI app.

The turnkey app is a frozen bundle with its own Python interpreter and no
external python on the user's machine. The on-goggles installer (installer.py)
and the PC-side helpers (tools/g3_mirror.py, tools/eyepiece/ep_send.py) are
plain scripts that need an interpreter to run, so the frozen binary doubles as
that interpreter: invoked as

    djAI --run-py <script.py> [args...]

it runs <script.py> with the bundle's interpreter (which carries pyusb/libusb,
PIL, certifi, ...). djai_installer substitutes this form for {PY}/{TOOLPY} when
frozen. This check runs BEFORE importing djai_installer, so the USB-backend
probe and the GUI are never touched on the --run-py path.
"""
import sys


def _run_py() -> None:
    import runpy
    script = sys.argv[2]
    sys.argv = [script] + sys.argv[3:]
    runpy.run_path(script, run_name="__main__")


def main() -> int:
    if len(sys.argv) >= 3 and sys.argv[1] == "--run-py":
        _run_py()
        return 0
    from djai_installer import main as gui_main
    return gui_main()


if __name__ == "__main__":
    raise SystemExit(main())
