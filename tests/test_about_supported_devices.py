#!/usr/bin/env python3
"""Regression contract for the supported-devices table on the About page.

Someone deciding whether to flash their device reads this table and acts on it,
so the distinction between confirmed and untested has to survive edits. The
risk is not that the table disappears -- that is obvious -- but that a model
quietly moves into "Confirmed" without anyone having booted LibreEcho on it.

Rows a product adds live in its own web tree, which stage-web copies over web/
for that TARGET. Read the same file the build would stage: the target's
supported-devices.js when it has one, the shared one otherwise.
"""

import os
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TARGET = os.environ.get("TARGET", "radar_puffin")

ROW = re.compile(
    r"\[\s*'([^']*)'\s*,\s*'([^']*)'\s*,\s*'([^']*)'\s*,\s*'([^']*)'\s*\]"
)


def rows_in(path):
    return [m.groups() for m in ROW.finditer(path.read_text(encoding="utf-8"))]


app = (ROOT / "web/js/app.js").read_text(encoding="utf-8")

start = app.index("function aboutPage(")
about = app[start:app.index("\n", start)]

assert "Supported devices" in about, "About page no longer lists supported devices"
assert "globalThis.LIBREECHO_SUPPORTED_DEVICES" in about, (
    "the About page no longer reads the target's supported-devices rows"
)

# The base rows live in the shared page. Confirmed means someone booted it:
# both of these have been run on real hardware.
base = [m.groups() for m in ROW.finditer(about)]
for device, codename in (
    ("Echo (2nd generation)", "radar_puffin"),
    ("Echo Dot (2nd generation)", "biscuit_puffin"),
):
    assert (device, codename, "MT8163", "Confirmed") in base, (
        f"{device} ({codename}) missing or no longer Confirmed"
    )

# A product row ships only in that product's image. The shared list must stay
# empty so no model appears on hardware that was not built for it.
shared = ROOT / "web/js/supported-devices.js"
assert rows_in(shared) == [], (
    "the shared supported-devices list must be empty; a target row belongs in "
    "src/adapter/targets/<target>/web/js/supported-devices.js"
)

overlay = ROOT / "src/adapter/targets" / TARGET / "web/js/supported-devices.js"
extra = rows_in(overlay) if overlay.exists() else []

rows = base + extra

for device, codename, soc, status in extra:
    assert codename == TARGET, (
        f"{codename} row is staged for {TARGET}; a product row may only "
        "describe the product whose image carries it"
    )
    assert status == "Experimental", (
        f"{device} is {status}; a product row stays Experimental until the "
        "hardware acceptance test passes"
    )

confirmed = [(device, codename) for device, codename, _, status in rows
             if status == "Confirmed"]
assert confirmed == [
    ("Echo (2nd generation)", "radar_puffin"),
    ("Echo Dot (2nd generation)", "biscuit_puffin"),
], (
    "exactly two devices are confirmed working; a model has been promoted to "
    "Confirmed without hardware evidence, or a confirmed one was dropped"
)

# Everything else is untested or unsupported, and must say so.
codenames = [row[1] for row in rows]
assert len(codenames) == len(set(codenames)), "a device appears twice in the table"
for codename in ("knight_puffin", "crown_puffin", "pumpkin_puffin", "gemini_puffin"):
    assert codename in codenames, f"{codename} missing from the supported-devices table"

assert "Likely, untested" in about, (
    "untested devices must be labelled untested rather than shown as supported"
)
assert "Nothing outside this list is supported" in about, (
    "the About page no longer warns that other devices have no install path"
)

print(f"about supported-devices contract ({TARGET}): ok")
