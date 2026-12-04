# sousctl

Run an Inkbird sous vide cooker from the command line, over your own
network, with no cloud: ramps, holds and pauses chained SoX-style, and
the cooker powered off when the chain ends or is stopped.

    sousctl ramp 25C 50C 30:00 hold 50C 30:00

sousctl was written at a cheese vat, to step an Emmentaler's milk
through its temperatures and walk away.  It is the model client of
[seatuya](https://github.com/moebiusV/seatuya), the C library for Tuya
devices it talks through, and was part of seatuya until December 2026.

## What it does

- **status**, **peek**, **read**: the cooker's state, read only.
- **temp**, **ramp**, **hold**, **pause**, **off**: set a target, move
  it linearly over a time, hold it, wait, power off.
- Every target is read back from the cooker and sent again until it is
  confirmed; if it never is, sousctl raises an ALARM and powers off.
- Guards against windup: the target never leads the water by more than
  1.0 °C, and in a hold the heater is turned off while the water is
  0.5 °C over.
- One sousctl per cooker, by a lock file; `peek` reads past it.
- The cooker's faults (dp 107: E2 low water and the rest) are decoded,
  and recovered from when the water comes back.
- ^C, kill or a closed terminal stop the chain and power the cooker
  off, confirmed by reading it back.

It is tested on the ISV-300W (Tuya protocol 3.5).  The man page,
sousctl(1), has every command and option; UNBOXING.md goes from a new
cooker to its first ramp.

## Building

sousctl needs seatuya installed.  Then

    ./configure && make && make check && make install

INSTALL has the details.  `make check` needs no cooker and no network:
it runs sousctl against a pretend cooker on this machine.

## Status

Version 0.9.0, the first release on its own.  Its behaviour is that of
seatuya's sousctl as of 2026-12-03, now pinned by tests.  Known faults
are being fixed one at a time, each with a test (sousctl(1), BUGS; NEWS).

## Licence

ISC: see COPYING.  `research/` keeps earlier versions of sousctl as they
were found.
