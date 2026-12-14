# SPDX-License-Identifier: GPL-3.0-or-later
"""Use the same station templates as the native driver tests."""
from pathlib import Path


def board_config(backend):
    board, _, mode = backend.partition("-")
    name = "fartd-rx.ini" if mode == "rx" else "fartd.ini"
    return Path(__file__).resolve().parents[2] / "platform" / board / "configs" / name
