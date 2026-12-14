#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Run the bladerf bench checks with the shared profile 8 receiver tests."""
from qualify_rx import main


if __name__ == "__main__":
    main("bladerf-rx")
