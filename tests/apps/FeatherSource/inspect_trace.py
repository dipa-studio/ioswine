"""Summarize one Feather 076-style direct-touch trace without reading field text."""

import argparse
import re
from collections import Counter
from pathlib import Path


# Coordinates in the guest log are UIKit points, not presenter pixels.
POINTS = {(332, 30): "plus", (100, 146): "field", (325, 48): "save"}
DOWN = re.compile(r"^\[touch\] down x=(\d+) y=(\d+) id=0$")
HIT = re.compile(r"^\[touch\] hit window=([^@ ]+)@\d+ leaf.window=same .*? chain=([^> ]+)")
EDIT = re.compile(r"^\[keyboard-observe\] editing-(began|changed) class=UITextField firstResponder=1$")
GET = re.compile(r"GET / status=200 bytes=\d+ host=loopback ua=(?:other|Feather) cfnetwork=[01]")


def target(window, leaf):
    if "PresentationHostingController" in leaf:
        return "sheet-host"
    if "BarItemHost" in leaf:
        return "toolbar-item"
    if leaf == "UITextField":
        return "UITextField"
    if window == "UITextEffectsWindow":
        return "text-effects-window"
    return "other"


def inspect(lines):
    hits = {step: Counter() for step in ("plus", "field", "key-area", "save")}
    pending = None
    form_active = False
    observer_ready = False
    notifications = Counter()
    for line in lines:
        line = line.rstrip("\r\n")
        if line == "[keyboard-observe] ready":
            observer_ready = True
        edit = EDIT.match(line)
        if form_active and edit:
            notifications[edit[1]] += 1
        down = DOWN.match(line)
        if down:
            x, y = int(down[1]), int(down[2])
            pending = POINTS.get((x, y))
            if pending == "field":
                form_active = True
            elif pending == "save":
                form_active = False
            elif form_active and y in (612, 666, 720, 774):
                pending = "key-area"
            if pending:
                hits[pending]["no-hit-record"] += 1
        elif pending and line.startswith("[touch] hit window="):
            hit = HIT.match(line)
            hits[pending]["no-hit-record"] -= 1
            hits[pending][target(*hit.groups()) if hit else "unresolved"] += 1
            pending = None
    for step, counts in hits.items():
        summary = ", ".join(f"{key}={v}" for key, v in counts.items() if v)
        print(f"{step} down target: {summary or 'no recorded tap'}")
    if observer_ready or notifications:
        print(f"editing observer ready: {observer_ready}; field notifications before Save: "
              f"began={notifications['began']}, changed={notifications['changed']}")
    else:
        print("editing observer: no ready marker or editing notifications; counts unavailable")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("guest_log", type=Path)
    parser.add_argument("--receipts", type=Path, help="receipts from this same private run")
    args = parser.parse_args()
    with args.guest_log.open(errors="replace") as log:
        inspect(log)
    if args.receipts:
        with args.receipts.open(errors="replace") as receipts:
            count = sum(bool(GET.fullmatch(line.rstrip("\r\n"))) for line in receipts)
        print(f"completed loopback GET / receipts (whole run): {count}")


if __name__ == "__main__":
    main()
