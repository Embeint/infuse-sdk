#!/usr/bin/env python3
# Copyright (c) 2026 Embeint Holdings Pty Ltd
# SPDX-License-Identifier: FSL-1.1-ALv2

"""Run a grid of native_sim application instances and display their emulated LEDs.

Works with any Infuse-IoT application built for ``native_sim`` that drives LEDs through the
``embeint,led-native-sim`` LED controller. Each instance is started with a fixed device ID
(``-infuse_id``), and the ``@LED <node> <index> <red> <green> <blue>`` lines that the driver
prints to stdout are rendered as coloured LEDs in that instance's cell. Instances with multiple
LEDs (on one or more controllers) display them all, in the order they are first reported. All
other output of each instance is written to a per-instance log file.

Instances are either numbered row by row from ``--base-id``, or positioned according to a
``--layout`` file (see ``led_layout.py``). A layout file allows the same device IDs and positions
to be used by control scripts for both the emulated grid and a grid of real devices. Cells that a
layout file gives only by MAC address (a physical device whose ID is not known yet) are shown as
placeholders, without an instance.

Example:

    infuse-sdk/scripts/led_grid/led_grid.py --exe build/zephyr/zephyr.exe --rows 4 --cols 4
    infuse-sdk/scripts/led_grid/led_grid.py --exe build/zephyr/zephyr.exe --layout grid.json
"""

import argparse
import math
import pathlib
import queue
import re
import signal
import subprocess
import sys
import threading
import time

from led_layout import Device, Layout

LED_LINE = re.compile(r"@LED (\S+) (\d+) (\d+) (\d+) (\d+)")


class Instance:
    """A single native_sim process"""

    def __init__(self, idx: int, infuse_id: int, x: int, y: int, cmd: list[str], log_path: pathlib.Path):
        self.idx = idx
        self.infuse_id = infuse_id
        self.x = x
        self.y = y
        # LED colours keyed by (node, index), in the order they were first reported
        self.leds: dict[tuple[str, int], tuple[int, int, int]] = {}
        self.last_update: float | None = None
        self.exit_code: int | None = None
        self.proc: subprocess.Popen | None = None
        self._cmd = cmd
        self._log_path = log_path

    def start(self, events: queue.Queue) -> None:
        """Start the process and the thread that reads its output"""
        self._log = self._log_path.open("w", buffering=1)
        self.proc = subprocess.Popen(
            self._cmd,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            errors="replace",
            bufsize=1,
        )
        threading.Thread(target=self._reader, args=(events,), daemon=True).start()

    def _reader(self, events: queue.Queue) -> None:
        """Forward LED changes to the event queue, everything else to the log file"""
        assert self.proc is not None and self.proc.stdout is not None
        for line in self.proc.stdout:
            self._log.write(line)
            m = LED_LINE.search(line)
            if m is None:
                continue
            key = (m.group(1), int(m.group(2)))
            rgb = (int(m.group(3)), int(m.group(4)), int(m.group(5)))
            events.put((self.idx, "led", (key, rgb)))
        events.put((self.idx, "exit", self.proc.wait()))
        self._log.close()

    def stop(self) -> None:
        if self.proc is not None and self.proc.poll() is None:
            self.proc.terminate()

    def kill(self) -> None:
        if self.proc is not None and self.proc.poll() is None:
            self.proc.kill()


class Grid:
    """Collection of instances arranged in rows and columns"""

    def __init__(self, layout: Layout, args: argparse.Namespace):
        self.rows = layout.rows
        self.cols = layout.cols
        self.events: queue.Queue = queue.Queue()
        self.instances: list[Instance] = []
        # Cells given only by MAC address, which have no device ID to start an instance with
        self.placeholders: list[Device] = [d for d in layout.devices if d.id is None]
        self._stagger = args.stagger
        self._started = 0
        self._next_start = time.monotonic()

        args.log_dir.mkdir(parents=True, exist_ok=True)
        for idx, device in enumerate(d for d in layout.devices if d.id is not None):
            cmd = [str(args.exe), f"-infuse_id={device.id:#x}", *args.extra]
            log_path = args.log_dir / f"{device.id:016x}.log"
            self.instances.append(Instance(idx, device.id, device.x, device.y, cmd, log_path))
        self.by_position = {(inst.x, inst.y): inst for inst in self.instances}
        self.placeholder_position = {(d.x, d.y): d for d in self.placeholders}

    def start_pending(self) -> bool:
        """Start instances that are due, returns True if any were started.

        Instances are started from the display loop rather than up front, so the grid is
        displayed immediately. Starts are staggered to avoid all instances connecting at
        the same instant.
        """
        started = False
        now = time.monotonic()
        while self._started < len(self.instances) and now >= self._next_start:
            self.instances[self._started].start(self.events)
            self._started += 1
            self._next_start += self._stagger
            started = True
        return started

    def process_events(self) -> bool:
        """Apply pending events to the instance state, returns True if anything changed"""
        changed = False
        while True:
            try:
                idx, kind, value = self.events.get_nowait()
            except queue.Empty:
                return changed
            inst = self.instances[idx]
            if kind == "led":
                key, rgb = value
                inst.leds[key] = rgb
                inst.last_update = time.monotonic()
            else:
                inst.exit_code = value
            changed = True

    def all_exited(self) -> bool:
        return all(inst.exit_code is not None for inst in self.instances)

    def poll(self) -> bool:
        """Start due instances and apply pending events, returns True if anything changed"""
        started = self.start_pending()
        return self.process_events() or started

    def shutdown(self) -> None:
        _ignore_signals()
        for inst in self.instances:
            inst.stop()
        deadline = time.monotonic() + 2.0
        for inst in self.instances:
            if inst.proc is None:
                continue
            try:
                inst.proc.wait(max(0.0, deadline - time.monotonic()))
            except subprocess.TimeoutExpired:
                inst.kill()


def _hex(rgb: tuple[int, int, int]) -> str:
    return "#{:02x}{:02x}{:02x}".format(*rgb)


def _short_mac(device: Device) -> str:
    """Last three octets of a MAC address, enough to identify a board in a cell label"""
    assert device.mac is not None
    return device.mac[-8:]


def _text_leds(colours: list[tuple[int, int, int]], width: int) -> str:
    """Render LEDs as coloured blocks sharing ``width`` terminal columns"""
    colours = colours[:width]
    each = width // len(colours)
    out = ""
    for i, rgb in enumerate(colours):
        # Last LED absorbs the remainder, so cells stay aligned
        w = each if i < len(colours) - 1 else width - each * (len(colours) - 1)
        out += "\x1b[48;2;{};{};{}m".format(*rgb) + " " * w
    return out + "\x1b[0m"


def run_tk(grid: Grid, cell: int) -> None:
    import tkinter as tk

    pad = cell // 8
    label_h = 18
    root = tk.Tk()
    root.title(f"LED grid ({grid.rows}x{grid.cols})")
    canvas = tk.Canvas(
        root,
        width=grid.cols * cell,
        height=grid.rows * (cell + label_h),
        background="#202020",
        highlightthickness=0,
    )
    canvas.pack()

    # Cells without an instance, drawn once as an outline and the MAC address
    for device in grid.placeholders:
        x0 = device.x * cell + pad
        y0 = device.y * (cell + label_h) + pad
        canvas.create_rectangle(x0, y0, x0 + cell - 2 * pad, y0 + cell - 2 * pad, outline="#404040", dash=(4, 4))
        canvas.create_text(
            device.x * cell + cell // 2,
            device.y * (cell + label_h) + cell + label_h // 2,
            text=f"MAC {_short_mac(device)}",
            fill="#808080",
            font=("TkFixedFont", 9),
        )

    # Canvas items for the LEDs of each cell, recreated when the number of LEDs changes
    leds: list[list[int]] = [[] for _ in grid.instances]
    labels = []
    for inst in grid.instances:
        labels.append(
            canvas.create_text(
                inst.x * cell + cell // 2,
                inst.y * (cell + label_h) + cell + label_h // 2,
                fill="#c0c0c0",
                font=("TkFixedFont", 9),
            )
        )

    def layout(inst: Instance, count: int) -> list[int]:
        """Create ``count`` LEDs, arranged in a square sub-grid within the cell"""
        per_row = math.ceil(math.sqrt(count))
        size = (cell - pad) // per_row
        items = []
        for i in range(count):
            sr, sc = divmod(i, per_row)
            x0 = inst.x * cell + pad + sc * size
            y0 = inst.y * (cell + label_h) + pad + sr * size
            items.append(canvas.create_oval(x0, y0, x0 + size - pad, y0 + size - pad, width=2))
        return items

    def redraw() -> None:
        for inst in grid.instances:
            colours = [_hex(rgb) for rgb in inst.leds.values()] or ["#000000"]
            if inst.exit_code is not None:
                outline = "#ff00ff"
                text = f"{inst.infuse_id:#010x} exit {inst.exit_code}"
            elif inst.proc is None:
                colours, outline = ["#202020"], "#404040"
                text = f"{inst.infuse_id:#010x} waiting"
            elif not inst.leds:
                outline = "#606060"
                text = f"{inst.infuse_id:#010x} booting"
            else:
                outline = "#606060"
                text = f"{inst.infuse_id:#010x}"
            if len(leds[inst.idx]) != len(colours):
                for item in leds[inst.idx]:
                    canvas.delete(item)
                leds[inst.idx] = layout(inst, len(colours))
            for item, colour in zip(leds[inst.idx], colours, strict=True):
                canvas.itemconfigure(item, fill=colour, outline=outline)
            canvas.itemconfigure(labels[inst.idx], text=text)

    def poll() -> None:
        if closing.is_set():
            root.destroy()
            return
        if grid.poll():
            redraw()
        root.after(50, poll)

    redraw()
    # Start the first instances as soon as the window is displayed
    root.after(0, poll)
    root.protocol("WM_DELETE_WINDOW", root.destroy)

    # Allow Ctrl+C or termination from the terminal to close the window
    closing = threading.Event()

    def close(_signum, _frame) -> None:
        # Signal handlers can run in the middle of a redraw, so only flag the request and let
        # the poll loop destroy the window.
        _ignore_signals()
        closing.set()

    signal.signal(signal.SIGINT, close)
    signal.signal(signal.SIGTERM, close)
    root.mainloop()


def run_text(grid: Grid) -> None:
    """Render the grid in the terminal with 24-bit colour escape sequences"""
    first = True
    try:
        while True:
            if grid.poll() or first:
                if not first:
                    # Move the cursor back to the top of the grid
                    sys.stdout.write(f"\x1b[{grid.rows * 2}A")
                first = False
                for r in range(grid.rows):
                    blocks = []
                    ids = []
                    for c in range(grid.cols):
                        inst = grid.by_position.get((c, r))
                        placeholder = grid.placeholder_position.get((c, r))
                        if placeholder is not None:
                            blocks.append(" (no sim) ")
                            ids.append(f" {_short_mac(placeholder)} ")
                            continue
                        if inst is None:
                            # Empty cell
                            blocks.append("          ")
                            ids.append("          ")
                            continue
                        if inst.exit_code is not None:
                            blocks.append(" XXXXXXXX ")
                        elif inst.proc is None:
                            blocks.append("          ")
                        elif not inst.leds:
                            blocks.append(" ........ ")
                        else:
                            blocks.append(" " + _text_leds(list(inst.leds.values()), 8) + " ")
                        ids.append(f" {inst.infuse_id & 0xFFFFFFFF:08x} ")
                    sys.stdout.write("".join(blocks) + "\x1b[K\n" + "".join(ids) + "\x1b[K\n")
                sys.stdout.flush()
            if grid.all_exited():
                return
            time.sleep(0.05)
    except KeyboardInterrupt:
        pass


def _ignore_signals() -> None:
    signal.signal(signal.SIGINT, signal.SIG_IGN)
    signal.signal(signal.SIGTERM, signal.SIG_IGN)


def _interrupt(_signum, _frame) -> None:
    # Signals are commonly delivered to the whole process group (e.g. Ctrl+C or `timeout`),
    # ignore any repeats so that they cannot interrupt the cleanup of the instances.
    _ignore_signals()
    raise KeyboardInterrupt


def main() -> None:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter, allow_abbrev=False
    )
    parser.add_argument("--exe", type=pathlib.Path, required=True, help="native_sim zephyr.exe")
    parser.add_argument("--rows", type=int, help="Grid rows (default 4)")
    parser.add_argument("--cols", type=int, help="Grid columns (default 4)")
    parser.add_argument(
        "--base-id",
        type=lambda x: int(x, 0),
        help="Device ID of the top left instance, IDs increment row by row (default 0x01000000)",
    )
    parser.add_argument(
        "--layout",
        type=pathlib.Path,
        help="Layout file with the ID and position of each instance (see led_layout.py), "
        "instead of --rows, --cols and --base-id",
    )
    parser.add_argument(
        "--log-dir",
        type=pathlib.Path,
        default=pathlib.Path("led_grid_logs"),
        help="Directory for per-instance console output",
    )
    parser.add_argument("--cell", type=int, default=100, help="Cell size in pixels")
    parser.add_argument("--stagger", type=float, default=0.05, help="Delay between starting instances (seconds)")
    parser.add_argument("--text", action="store_true", help="Render the grid in the terminal instead of a window")
    parser.add_argument("extra", nargs="*", help="Extra arguments for each instance (after `--`)")
    args = parser.parse_args()

    if not args.exe.is_file():
        parser.error(f"{args.exe} does not exist")
    # Absolute path, as a bare file name would otherwise be searched for in PATH
    args.exe = args.exe.resolve()

    if args.layout is not None:
        if args.rows is not None or args.cols is not None or args.base_id is not None:
            parser.error("--layout cannot be combined with --rows, --cols or --base-id")
        try:
            layout = Layout.load(args.layout)
        except (OSError, ValueError, KeyError, TypeError) as e:
            parser.error(f"Invalid layout {args.layout}: {e!r}")
    else:
        layout = Layout.sequential(
            args.cols if args.cols is not None else 4,
            args.rows if args.rows is not None else 4,
            args.base_id if args.base_id is not None else 0x01000000,
        )

    # Treat termination like Ctrl+C, so that all instances are stopped
    signal.signal(signal.SIGINT, _interrupt)
    signal.signal(signal.SIGTERM, _interrupt)

    if all(device.id is None for device in layout.devices):
        parser.error(f"Layout {args.layout} has no device IDs to run instances for")

    grid = Grid(layout, args)
    print(f"Starting {len(grid.instances)} instances, logs in {args.log_dir}/", flush=True)
    for device in grid.placeholders:
        print(f"No instance for MAC {device.mac} at ({device.x}, {device.y}), it has no device ID", flush=True)
    try:
        if args.text:
            run_text(grid)
        else:
            run_tk(grid, args.cell)
    finally:
        grid.shutdown()


if __name__ == "__main__":
    main()
