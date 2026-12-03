# LiveChopper plan

Work that isn't built yet. [SPEC.md](SPEC.md) describes what the module does
today; when something here is built, its decisions move into SPEC.md and it
comes off this list.

## Next steps

Nothing queued; pick from the ideas below.

## Other ideas (not committed to)

- Use the right-hand 16 pads, which do nothing today.
- Snap chops to the set's tempo (host->get_bpm(), in the API since 1.7.3).
  Needs a beat grid to snap to: the simplest is a grid in the sample,
  anchored at Pad 1's start, step = 60 / bpm x source rate x pitch ratio
  / division, which assumes the sample is at the set's tempo. Open: the
  division, and whether a snap ahead of the playhead jumps forward or
  waits for it.

## Maintenance

- The weekly CI run is on (2026-11-18, Mondays): watch it for a new
  Schwung release breaking the module.
