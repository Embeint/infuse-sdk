#!/usr/bin/env python3
# Copyright (c) 2026 Embeint Holdings Pty Ltd
# SPDX-License-Identifier: FSL-1.1-ALv2

"""Physical layout of a grid of devices with LEDs.

A layout file maps each device to a cell in a grid, so that control scripts can address devices
by position. The same file can describe a grid of real devices, or be passed to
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

Physical devices can be given by their WiFi MAC address instead of their Infuse ID, as the MAC
address is usually what is known about each board::

    {"mac": "02:00:5e:10:00:01", "x": 2, "y": 0}

The Infuse ID of a device given by MAC address is unknown until the device is seen, so the
control script binds it with ``Layout.bind(mac, device_id)`` once it has read the MAC address
from the device. Until then, the cell has no device ID. ``led_grid.py`` does not run instances
for cells without a device ID.

Usage from a control script::

    sys.path.append("infuse-sdk/scripts/led_grid")
    from led_layout import Layout

    layout = Layout.load("grid.json")
    for device in layout.devices:
        print(f"{layout.device_id(device)} at ({device.x}, {device.y})")
    corner = layout.id_at(0, 0)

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


def normalise_mac(mac: str) -> str:
    """MAC address as lower case hex octets separated by ``:``

    Accepts ``:``, ``-`` or ``.`` separators, or none at all.
    """
    digits = "".join(c for c in mac.strip() if c not in ":-.").lower()
    if len(digits) != 12 or any(c not in "0123456789abcdef" for c in digits):
        raise ValueError(f"Invalid MAC address '{mac}'")
    return ":".join(digits[i : i + 2] for i in range(0, 12, 2))


@dataclasses.dataclass(frozen=True)
class Device:
    """A device at a grid position, given by its device ID, its MAC address, or both"""

    id: int | None
    x: int
    y: int
    mac: str | None = None

    def name(self) -> str:
        return f"{self.id:#x}" if self.id is not None else f"MAC {self.mac}"


class Layout:
    """Devices arranged in a grid of ``cols`` x ``rows`` cells"""

    def __init__(self, cols: int, rows: int, devices: list[Device]):
        if cols <= 0 or rows <= 0:
            raise ValueError(f"Invalid grid size {cols}x{rows}")
        self.cols = cols
        self.rows = rows
        # Ordered row by row, then column
        self.devices = sorted(devices, key=lambda d: (d.y, d.x))
        by_id: dict[int, Device] = {}
        self._by_mac: dict[str, Device] = {}
        self._by_pos: dict[tuple[int, int], Device] = {}
        for device in self.devices:
            if device.id is None and device.mac is None:
                raise ValueError(f"Device at ({device.x}, {device.y}) needs an 'id' or a 'mac'")
            if not (0 <= device.x < cols and 0 <= device.y < rows):
                raise ValueError(f"Device {device.name()} at ({device.x}, {device.y}) is outside the grid")
            if device.id is not None:
                if device.id in by_id:
                    raise ValueError(f"Device {device.id:#x} appears multiple times")
                by_id[device.id] = device
            if device.mac is not None:
                if device.mac in self._by_mac:
                    raise ValueError(f"MAC address {device.mac} appears multiple times")
                self._by_mac[device.mac] = device
            if (device.x, device.y) in self._by_pos:
                other = self._by_pos[(device.x, device.y)]
                raise ValueError(f"Devices {other.name()} and {device.name()} share ({device.x}, {device.y})")
            self._by_pos[(device.x, device.y)] = device
        # Device IDs, including the IDs bound to MAC addresses. Replaced rather than modified,
        # so that other threads can read it while bind() runs.
        self._by_id = by_id

    @classmethod
    def sequential(cls, cols: int, rows: int, base_id: int) -> "Layout":
        """Fill every cell, with device IDs incrementing row by row from ``base_id``"""
        devices = [Device(base_id + y * cols + x, x, y) for y in range(rows) for x in range(cols)]
        return cls(cols, rows, devices)

    @classmethod
    def from_dict(cls, data: dict[str, Any]) -> "Layout":
        def parse_id(raw: int | str | None) -> int | None:
            if raw is None:
                return None
            return raw if isinstance(raw, int) else int(raw, 0)

        def parse_mac(raw: str | None) -> str | None:
            return None if raw is None else normalise_mac(str(raw))

        devices = [
            Device(parse_id(d.get("id")), int(d["x"]), int(d["y"]), parse_mac(d.get("mac"))) for d in data["devices"]
        ]
        return cls(int(data["cols"]), int(data["rows"]), devices)

    @classmethod
    def load(cls, path: str | pathlib.Path) -> "Layout":
        with open(path) as f:
            return cls.from_dict(json.load(f))

    def to_dict(self) -> dict[str, Any]:
        def entry(d: Device) -> dict[str, Any]:
            e: dict[str, Any] = {}
            if d.id is not None:
                e["id"] = f"{d.id:#x}"
            if d.mac is not None:
                e["mac"] = d.mac
            return {**e, "x": d.x, "y": d.y}

        return {
            "cols": self.cols,
            "rows": self.rows,
            "devices": [entry(d) for d in self.devices],
        }

    def dumps(self) -> str:
        """JSON representation, one device per line to keep large grids readable"""
        data = self.to_dict()
        devices = ",\n".join(f"    {json.dumps(d)}" for d in data["devices"])
        return f'{{\n  "cols": {self.cols},\n  "rows": {self.rows},\n  "devices": [\n{devices}\n  ]\n}}\n'

    def save(self, path: str | pathlib.Path) -> None:
        pathlib.Path(path).write_text(self.dumps())

    def bind(self, mac: str, device_id: int) -> Device | None:
        """Give the device ID of the layout entry with a MAC address

        Returns the entry, or ``None`` if no entry without a device ID has the MAC address.
        A device ID that is in the layout file is never replaced.
        """
        device = self._by_mac.get(normalise_mac(mac))
        if device is None or device.id is not None:
            return None
        current = self._by_id.get(device_id)
        if current is device:
            return device
        if current is not None and current.id is not None:
            return None
        # A cell holds one device ID, and a device ID is in one cell
        by_id = {i: d for i, d in self._by_id.items() if d is not device}
        by_id[device_id] = device
        self._by_id = by_id
        return device

    def device_id(self, device: Device) -> int | None:
        """Device ID of an entry, ``None`` for a MAC address that is not bound yet"""
        if device.id is not None:
            return device.id
        for device_id, d in self._by_id.items():
            if d is device:
                return device_id
        return None

    def at(self, x: int, y: int) -> Device | None:
        """Device at a grid position, ``None`` if the cell is empty"""
        return self._by_pos.get((x, y))

    def id_at(self, x: int, y: int) -> int | None:
        """Device ID at a grid position, ``None`` if the cell is empty or not bound yet"""
        device = self.at(x, y)
        return None if device is None else self.device_id(device)

    def ids(self) -> dict[tuple[int, int], int]:
        """Device ID of each cell with a known device ID"""
        return {(d.x, d.y): i for i, d in self._by_id.items()}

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
        description="Generate a layout file with sequential device IDs, numbered row by row",
        allow_abbrev=False,
    )
    parser.add_argument("--rows", type=int, required=True, help="Grid rows")
    parser.add_argument("--cols", type=int, required=True, help="Grid columns")
    parser.add_argument(
        "--base-id",
        type=lambda x: int(x, 0),
        default=0x01000000,
        help="Device ID of the top left cell",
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
