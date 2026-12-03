#!/usr/bin/env python3
# Copyright (c) 2026 Embeint Holdings Pty Ltd
# SPDX-License-Identifier: FSL-1.1-ALv2

"""Physical layout of a grid of devices with LEDs.

A layout file maps each device ID to a cell in a grid, so that control scripts can address
devices by position. The same file can describe a grid of real devices, or be passed to
``led_grid.py --layout`` to run matching ``native_sim`` instances. ``x`` is the column and ``y``
the row, with ``(0, 0)`` the top left cell. Cells without a device are empty.

File format (device IDs as hexadecimal strings or integers)::

    {
      "cols": 18,
      "rows": 6,
      "devices": [
        {"id": "0x1000030", "x": 0, "y": 0},
        {"id": "0x1000017", "x": 1, "y": 0}
      ]
    }

Usage from a control script::

    sys.path.append("infuse-sdk/scripts/led_grid")
    from led_layout import Layout

    layout = Layout.load("grid.json")
    for device in layout.devices:
        print(f"{device.id:#x} at ({device.x}, {device.y})")
    corner = layout.at(0, 0)

Generate a layout with sequential device IDs, numbered row by row::

    infuse-sdk/scripts/led_grid/led_layout.py --rows 6 --cols 18 --base-id 0x1000000 -o grid.json
"""

import argparse
import dataclasses
import json
import pathlib
import sys
from collections.abc import Iterator
from typing import Any


@dataclasses.dataclass(frozen=True)
class Device:
    """A device at a grid position"""

    id: int
    x: int
    y: int


class Layout:
    """Devices arranged in a grid of ``cols`` x ``rows`` cells"""

    def __init__(self, cols: int, rows: int, devices: list[Device]):
        if cols <= 0 or rows <= 0:
            raise ValueError(f"Invalid grid size {cols}x{rows}")
        self.cols = cols
        self.rows = rows
        # Ordered row by row, then column
        self.devices = sorted(devices, key=lambda d: (d.y, d.x))
        self._by_id: dict[int, Device] = {}
        self._by_pos: dict[tuple[int, int], Device] = {}
        for device in self.devices:
            if not (0 <= device.x < cols and 0 <= device.y < rows):
                raise ValueError(f"Device {device.id:#x} at ({device.x}, {device.y}) is outside the grid")
            if device.id in self._by_id:
                raise ValueError(f"Device {device.id:#x} appears multiple times")
            if (device.x, device.y) in self._by_pos:
                other = self._by_pos[(device.x, device.y)]
                raise ValueError(f"Devices {other.id:#x} and {device.id:#x} share ({device.x}, {device.y})")
            self._by_id[device.id] = device
            self._by_pos[(device.x, device.y)] = device

    @classmethod
    def sequential(cls, cols: int, rows: int, base_id: int) -> "Layout":
        """Fill every cell, with device IDs incrementing row by row from ``base_id``"""
        devices = [Device(base_id + y * cols + x, x, y) for y in range(rows) for x in range(cols)]
        return cls(cols, rows, devices)

    @classmethod
    def from_dict(cls, data: dict[str, Any]) -> "Layout":
        def parse_id(raw: int | str) -> int:
            return raw if isinstance(raw, int) else int(raw, 0)

        devices = [Device(parse_id(d["id"]), int(d["x"]), int(d["y"])) for d in data["devices"]]
        return cls(int(data["cols"]), int(data["rows"]), devices)

    @classmethod
    def load(cls, path: str | pathlib.Path) -> "Layout":
        with open(path) as f:
            return cls.from_dict(json.load(f))

    def to_dict(self) -> dict[str, Any]:
        return {
            "cols": self.cols,
            "rows": self.rows,
            "devices": [{"id": f"{d.id:#x}", "x": d.x, "y": d.y} for d in self.devices],
        }

    def dumps(self) -> str:
        """JSON representation, one device per line to keep large grids readable"""
        data = self.to_dict()
        devices = ",\n".join(f"    {json.dumps(d)}" for d in data["devices"])
        return f'{{\n  "cols": {self.cols},\n  "rows": {self.rows},\n  "devices": [\n{devices}\n  ]\n}}\n'

    def save(self, path: str | pathlib.Path) -> None:
        pathlib.Path(path).write_text(self.dumps())

    def at(self, x: int, y: int) -> Device | None:
        """Device at a grid position, ``None`` if the cell is empty"""
        return self._by_pos.get((x, y))

    def position(self, device_id: int) -> tuple[int, int]:
        """Grid position ``(x, y)`` of a device, raises ``KeyError`` if not in the layout"""
        device = self._by_id[device_id]
        return device.x, device.y

    def __contains__(self, device_id: int) -> bool:
        return device_id in self._by_id

    def __iter__(self) -> Iterator[Device]:
        return iter(self.devices)

    def __len__(self) -> int:
        return len(self.devices)


def main() -> None:
    parser = argparse.ArgumentParser(
        description="Generate a layout file with sequential device IDs, numbered row by row", allow_abbrev=False
    )
    parser.add_argument("--rows", type=int, required=True, help="Grid rows")
    parser.add_argument("--cols", type=int, required=True, help="Grid columns")
    parser.add_argument(
        "--base-id", type=lambda x: int(x, 0), default=0x01000000, help="Device ID of the top left cell"
    )
    parser.add_argument("--output", "-o", type=pathlib.Path, help="Output file (default stdout)")
    args = parser.parse_args()

    layout = Layout.sequential(args.cols, args.rows, args.base_id)
    if args.output is None:
        sys.stdout.write(layout.dumps())
    else:
        layout.save(args.output)


if __name__ == "__main__":
    main()
