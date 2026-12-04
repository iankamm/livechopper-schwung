# LiveChopper for Schwung

![LiveChopper chopping a sample across the Move's pads](docs/images/demo.gif)

Chop a sample across your Ableton Move's pads by ear while it plays.

Inspired by the sample chopping workflow from the MPC line, SP-404 MKII and EP-133 K.O. II as well as Ableton Live's Simpler and Drum Sampler instruments.

Dial in your chops, change their settings globally with native effects/filters, then export to a Move drum rack preset (or folder of WAVs) and tune each pad separately.

## Controls

| Control | Function | Shift |
|---------|----------|-------|
| Red pad | Select and play slice | — |
| Blue pad | Chop at playhead | — |
| Jog wheel | Adjust slice start | Fine adjust |
| Jog click | — | Normalize (sets Gain to sample peak) |
| Down / Up | Filter/Setup knobs / Main knobs | — |
| Left / Right | Previous / next slice | — |
| Delete | Delete slice | — |
| Undo | Undo | Redo |
| Record | Export menu | — |
| Play | Play / stop Move set | — |
| Back | Exit menu | — |

---

The knobs follow the two banks of Move's own Drum Sampler with the exceptions of Choke, Filter Velocity, and Pan, and the addition of a Gain knob. If you know the native Drum Kit controls, you know almost all of the knob controls already.

**Main knobs** (Up)

| Knob | Function | Shift |
|------|----------|-------|
| 1 | Transpose | Detune |
| 2 | Slice start | Zoom |
| 3 / 4 | Attack / hold | Fine adjust |
| 5 | Decay | Length (Slice end) |
| 6 | Effect Type | — |
| 7 / 8 | Effect Parameters | Fine adjust |

**Filter & Setup knobs** (Down)

| Knob | Function | Shift |
|------|----------|-------|
| 1 | Filter frequency | Fine adjust |
| 2 | Resonance (Peak: Gain) | Fine adjust |
| 3 | Filter Type | — |
| 4 | Envelope Mode: Trigger / Gate | — |
| 8 | Gain | Fine adjust |

Envelope, gain, transpose, detune, the effect and the filter apply to all pads. In chop mode the effects/filters approximate Move's own so a chop should sound as the exported pad will. Settings can be adjusted per pad after exporting to a native drum preset.

## Requirements

[Schwung](https://github.com/charlesvestal/schwung) 1.7.3 or later installed on your Ableton Move.

LiveChopper 1.1.0 has been tested on a Move running Schwung 1.9.5 with no problems found. CI runs the host tests
against both 1.7.3 and the newest Schwung release.

## Build

```bash
./scripts/test.sh           # host-side tests (gcc, node)
./scripts/build.sh          # aarch64-linux-gnu-gcc if installed, else Docker
./scripts/install-hooks.sh  # once per clone: run the tests on every commit
```

The build produces `dist/live-chopper-module.tar.gz`.

The tests expect [schwung](https://github.com/charlesvestal/schwung) and
[schwung-waveform-editor](https://github.com/charlesvestal/schwung-waveform-editor)
checked out next to this repo. CI runs the same tests and the ARM64 build on
every push and pull request.

## Install

**Module Store (Recommended)**

With Schwung installed on your Move (see: https://schwung.dev/install.html), navigate to the module store at http://move.local:7700/modules, scroll down to Available modules, find LiveChopper, and select Install.

**Manual**

Using built tarball or `live-chopper-module.tar.gz`
from [Releases](https://github.com/iankamm/livechopper-schwung/releases):

- **Web manager:** upload the tarball at http://move.local:7700/modules
  (custom install), then restart Schwung.
- **ssh:** `./scripts/install.sh` (needs SSH enabled at
  http://move.local/development/ssh).

## Using LiveChopper

1. Open LiveChopper from Schwung's Tools menu (Shift + Step 13) and select LiveChopper.
2. Navigate to and select sample to chop.
3. Chop sample using [controls](#controls) shown above.
4. Press Record button to enter export screen, where you can rename and then choose a drum preset or folder of WAV files.

LiveChopper features a 'Keep for later' option upon exiting a sample chopping session, enabling users to make adjustments to their Move set and come back to LiveChopper with the chops still saved. This feature is non-destructive and not implemented with a project file, so upon opening another tool or rebooting the session will be reset.

## Credits

- **Schwung framework**: [Charles Vestal](https://github.com/charlesvestal/schwung)
- Repo layout, build scripts and export approach adapted from
  [schwung-waveform-editor](https://github.com/charlesvestal/schwung-waveform-editor)
  (MIT, Copyright (c) 2025 Charles Vestal)

## AI Disclosure

> "Development is heavily assisted by Claude Code. I do not consider myself a developer, but I have some computer science knowledge and experience with (non-AI-assisted) C/JavaScript/Python/embedded systems development. I understand some of the logic and general development/testing process, but I did not write any source code here by hand or manually review the vast majority of lines. [`docs/PLAN.md`](docs/PLAN.md) contains much of the development process history. Every release was tested by me on my Ableton Move."

\- Human

## License

MIT License. See [LICENSE](LICENSE).
