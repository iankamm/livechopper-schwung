/*
 * LiveChopper DSP Plugin
 *
 * Real-time sample chopping across pads. See docs/SPEC.md.
 *
 * V2 API only. Every entry point below runs on the SPI audio callback
 * (see plugin_api_v1.h): no malloc/free, no file I/O, no logging, no locks,
 * no unbounded loops. create_instance/destroy_instance for an overtake tool
 * run on the shim worker, so allocation and thread start/join are allowed
 * there and only there.
 *
 * Loading: set_param("file_path") copies the path and bumps a sequence
 * number. A SCHED_OTHER worker thread (pinned off core 3) notices, reads the
 * WAV into an interleaved stereo int16 buffer, and hands it to the audio
 * thread through the `incoming` pointer. The audio thread swaps it in at the
 * top of a block and passes the old buffer back through `retired` for the
 * worker to free. Neither side ever blocks on the other.
 *
 * Chopping: the DSP owns the slice list and the playhead. A note-on for the
 * blue pad (the first unused one) splits the slice that is playing at the
 * current playhead, inserts the new slice right after it, and playback
 * carries on into the new slice without a gap. Pads stay in time order.
 * One voice at a time: every pad chokes every other. Playback is one-shot
 * unless gated (below).
 *
 * Fine-tuning: chop points are shared. Moving the start of slice N also
 * moves the end of slice N-1, so slices never gap or overlap. Only slice
 * 1's start and the last slice's end trim the sample.
 *
 * Slice export: set_param("export_slices", "<path prefix>") snapshots the
 * slice list and the gain and bumps a sequence number. The worker copies
 * each slice's frames from the source file (same format, bit depth and
 * channel count; scaled by the gain unless it is 0 dB) into
 * "<prefix> 01.wav", "<prefix> 02.wav", ... and publishes how many it
 * wrote; get_param("export_result") reports it.
 *
 * Resume: "Keep for later" hides the tool and leaves this instance running,
 * so the slices, undo history and settings are still here when the UI
 * reconnects. set_param("ui_state") keeps a short opaque string for the UI
 * (zoom, unexported flag) and set_param("stop") fades out any
 * voice before the pads go back to Move.
 *
 * Waveform: the worker builds three levels of peak tables at load time, so
 * get_param("wave ...") reads a bounded number of values per column.
 *
 * Sound: one global attack/hold/decay envelope and one global transpose
 * plus detune (repitch: changes speed and pitch together) apply to every
 * slice. A chop does not retrigger the envelope, so playback stays
 * seamless. Gated mode (set_param("gate", "1")) is Move's A-S-R: full
 * level while the pad that started the voice is held, then Decay is the
 * release, and Hold does nothing. One-shot (the default) is A-H-D.
 * Switched to gated after the pad was let go, the voice releases from the
 * level it has; a release under way runs on if switched back. Attack rises
 * linearly; Decay and the release fall in a straight line in dB, -84 dB
 * at their time, then silence (Move's, Set 35). Attack, Hold and Decay
 * follow the pitch, as Move's Envelope Follows Pitch does (on in every
 * preset LiveChopper exports): at +12 st each takes half its time. The
 * release doesn't (Set 47). When
 * a pad cuts off another, the old voice fades out over DECLICK_FRAMES.
 *
 * Delete: set_param("delete") removes a slice by merging it into the
 * previous one, i.e. it removes a chop point. Deleting Pad 1 instead trims
 * its audio off the start of the sample.
 *
 * Undo: Undo only changes which chop points exist. Each chop and delete
 * pushes a step onto a fixed stack (no allocation): the chop point it
 * added or removed, by id. set_param("undo") pops it and removes that
 * point, or puts it back where it was; every other chop point and the
 * sample's start and end stay where they have been moved since. When the
 * stack is full the oldest step is dropped.
 *
 * Redo: undo pushes the step onto a redo stack, and set_param("redo")
 * does it again (pushing it back onto the undo stack). A new chop or
 * delete clears the redo stack; moving a chop point doesn't.
 *
 * Gain: one global gain, set_param("gain_db10") in tenths of a dB (-70 to
 * +24 dB, Move's drum sampler range), ramped over a block so changes don't
 * click. The loader also finds the file's peak at full precision, and
 * get_param("normalize_gain") is the gain that puts it at 0 dBFS, so
 * Normalize is just a gain setting. Slice export applies the gain.
 *
 * Level: Move's envelope (docs/NOTES.md "Move's dry level and end fade",
 * Set 55) peaks at PEAK_LEVEL (0.9333) of the sample, and its Attack stops
 * short of the peak: on its last whole frame, at floor(A x 44100) / (A x
 * 44100) of it on the envelope's clock (0.8465 at 0.1 ms). The output is
 * env_gain x PEAK_LEVEL, so a chop plays as loud as the exported pad does
 * on Move. set_param("level_ref", "dry") instead scales it so the Attack's
 * dry level at 0 st under Hold Inf is unity, as fxlab levels Move's takes
 * (by their dry pads at the same Attack): the host tools
 * (tests/dsp_test.c, tools/fxlab/fx_render.c) render that way, so the
 * Move references keep their level; "move" is the default.
 *
 * Channels: set_param("convert_channels", "mono" | "left" | "right") asks
 * the worker to rewrite the playing file as a 1-channel WAV (the mean of
 * the channels, or just the first or second) in its own format and bit
 * depth, keeping its other chunks. It writes "<file>.convert-tmp" next to
 * it with the original's owner and permissions, loads that, and only then
 * renames it over the original, so a failure leaves the sample and the
 * playing audio as they were. The buffer is published with conv_seq set:
 * the frame count is the same, so the audio thread swaps it in without
 * touching slices, undo or the voice (and status never says "loading"),
 * and only then marks the request done. A conversion of a file that was
 * replaced meanwhile is dropped. get_param("convert_result") reports it.
 *
 * Crush: set_param("crush_hz"), 0 = off or 1000-30000 Hz, the range of the
 * drum sampler's 8-Bit effect, which the exported preset sets. Playback
 * follows Move's (docs/NOTES.md "8-Bit"): each voice is sampled and held
 * at that rate times the pitch ratio, so the hold follows Transpose, each
 * held value read between frames where the instant falls; it is cut to 8
 * bits of A-law (A = 87.6, truncated toward zero) and goes through a
 * two-pole low-pass (k = 2.18, a little past Q 0.5) at 20 kHz, before the
 * envelope. The rate isn't rounded: Move's knob values aren't whole. Slice
 * export leaves it out, like the envelope and transpose.
 *
 * Effect: the drum sampler's other playback effects, which the exported
 * preset sets. set_param("effect") 0-8 in Move's order: Stretch, Loop,
 * Pitch Env, Punch, 8-Bit, FM, Ring Mod, Sub Osc, Noise; "fx" "<a> <b>" the
 * selected effect's two settings (Knobs 7 and 8) in the preset's units,
 * clamped to the effect's ranges. 8-Bit keeps "crush_hz" (above) for its
 * rate, and "crush_decay" in seconds is its Decay (5.0, the top, is Off).
 * Each voice plays the effect before the filter, following Move's
 * measured curves (docs/NOTES.md, under their names). Punch:
 * a makeup of 1 + Amount^3 with a duck under it, the duck's target
 * 1 - Amount x (1 - (t/L)^n) floored at 0.15 and smoothed in dB by two
 * one-poles of 10.4 ms, so the transient keeps the makeup and the duck
 * is back by about the Release (L and n follow the Release); Pitch Env
 * bends the pitch by Amount x 48 semitones, falling to 1/1000 at its
 * Decay; FM adds Amount x 10 x a parabolic sine at its Frequency to the
 * playback rate (backwards at the troughs), fading to 1% over the global
 * Decay + 50 ms from the note on, Hold or not; Ring Mod multiplies by
 * (1 + b/4) x (1 - b x |that parabolic sine|), b = Amount^2, the depth
 * falling 30 dB over the same time; Sub Osc adds a sine of its own after
 * the envelope and the filter, decaying over Decay / 2 pi from the note on
 * whatever the envelope does, so it sounds on after the voice (a new note
 * or "stop" fades it out); Noise adds band-passed noise at its Color,
 * following the sound's level, falling 20 dB over the global Decay + 50 ms
 * from the note on (a Gate pad's from the note off);
 * 8-Bit's Decay closes the crush's low-pass from 20 kHz towards 300 Hz,
 * exponentially, 1/1000 of the way left at the Decay; it runs in output
 * time, so it doesn't follow Transpose. Stretch is Move's (Sets 52, 54):
 * grains of floor(Grain Size x 44100 x pitch) source frames (so H = ceil
 * of that / pitch output frames), back to back, grain k read at the pitch
 * from the playhead k x H x pitch / Factor, each with linear fades over
 * 1 ms of source that reach 0 at both ends (the voice's first
 * grain starts at full level), under a 10 ms S-shaped fade at the slice's
 * end; Factor 1.00 is plain playback. Loop is Move's (Set 52): it plays from the
 * slice's start, and when the read reaches Offset (of the slice) + Length
 * (in source time) a new read starts at Offset while the old one plays on
 * past the loop's end, the two crossfading linearly over 9 ms of source
 * time; past the slice's end it reads silence. It repeats until the
 * envelope ends.
 * Slice export leaves the effect out.
 *
 * Filter: the drum sampler's filter, which the exported preset sets.
 * set_param("filter_type") 0-3 = Low-Pass 12, Low-Pass 24 (the default),
 * High-Pass 24, Peak; "filter_hz10" the cutoff in tenths of a Hz (30 Hz to
 * 22 kHz), "filter_res" the resonance in thousandths (0-900, Move's 0-0.9)
 * and "filter_peak_db10" the Peak type's gain in tenths of a dB (+-12 dB).
 * Playback runs each voice through Move's filter after the crush (Sets
 * 57-58): a TPT state-variable filter (Simper's SVF, bilinear) at the set
 * cutoff; the 24 dB types add a second stage, and Peak is a bell of fixed
 * width that ignores the resonance. The cutoff
 * glides (~10 ms, in octaves) and the coefficients are recomputed every
 * FILTER_COEF_FRAMES. A low-pass type fully open (22 kHz, Move's default)
 * skips the filter, so playback is bit-identical to no filter at all.
 */

#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include <stdatomic.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <math.h>
#include <pwd.h>
#include <unistd.h>
#include <limits.h>
#include <sys/stat.h>

#include "plugin_api_v1.h"

#define PAD_NOTE_MIN 68
#define PAD_NOTE_MAX 99
#define MAX_SLICES 16
/* Slice pads are the left 4x4 block, Pad 1 bottom-left. */
#define PAD_COLS 4
#define PAD_ROW_STRIDE 8
/* Chops closer than this to a slice edge are ignored (~1.5 ms). */
#define MIN_SLICE_FRAMES 64
#define PATH_MAX_LEN 512
#define ERROR_MAX_LEN 64
#define UI_STATE_MAX_LEN 512

/* 10 minutes of stereo int16 at 44.1 kHz is ~106 MB. */
#define MAX_SOURCE_FRAMES (44100 * 60 * 10)
#define WORKER_POLL_NS (20 * 1000 * 1000)
#define READ_CHUNK_BYTES (64 * 1024)

/* Peak levels: max |sample| per block of 64, 1024 and 16384 frames. */
#define PEAK_LEVELS 3
static const int PEAK_BLOCK[PEAK_LEVELS] = { 64, 1024, 16384 };
#define WAVE_MAX_COLS 128

/* Envelope and pitch */
#define HOLD_FULL (-1)              /* hold until the slice ends */
#define DEFAULT_DECAY_US 50000
/* Move's envelope peak, of the sample: its 0.1 ms dry level (0.84649,
 * Sets 28 and 55) over that Attack's 4 / 4.41 (Set 55: 0.9333 at 20 ms
 * and under Gate). */
#define PEAK_LEVEL 0.933255f
#define ATTACK_MIN_US 100            /* Move's minimum Attack, the default (what the export writes for less) */
#define END_FADE_DRY 441.0          /* Move's end fade at 0 st, output frames (Set 55) */
#define MAX_ENV_US 60000000         /* 60 s: Move's Hold and Decay maximum */
#define TRANSPOSE_MIN (-48)        /* semitones, as on Move's drum sampler */
#define TRANSPOSE_MAX 48
#define DETUNE_MIN (-50)            /* cents */
#define DETUNE_MAX 50
#define GAIN_DB10_MIN (-700)        /* -70 dB, as on Move's drum sampler */
#define GAIN_DB10_MAX 240           /* +24 dB */
#define NORM_GAIN_SILENT (-32768)   /* normalize_gain of an all-zero file */
#define DECLICK_FRAMES 64           /* ~1.5 ms fade on a choked voice */
#define CRUSH_HZ_MIN 1000           /* the drum sampler's 8-Bit Resampling Rate range */
#define CRUSH_HZ_MAX 30000
#define CRUSH_DECAY_MIN 0.01f       /* 8-Bit Decay, seconds */
#define CRUSH_DECAY_OFF 5.0f        /* its top: Move shows "Off" */

/* Playback effects, in Move's order (Knob 6) */
enum { FX_STRETCH = 0, FX_LOOP, FX_PITCH_ENV, FX_PUNCH, FX_8BIT, FX_FM, FX_RING_MOD, FX_SUB_OSC, FX_NOISE, FX_COUNT };
/* Each effect's two settings: { a lo, a hi, b lo, b hi }, the preset's units */
static const float FX_RANGE[FX_COUNT][4] = {
    { 1.0f, 20.0f, 0.005f, 0.3f },      /* Stretch: factor, grain (s) */
    { 0.0f, 1.0f, 0.01f, 0.5f },        /* Loop: offset, length (s) */
    { -1.0f, 1.0f, 0.005f, 2.0f },      /* Pitch Env: amount, decay (s) */
    { 0.0f, 1.0f, 0.06f, 1.0f },        /* Punch: amount, release (s) */
    { 1000.0f, 30000.0f, 0.01f, 5.0f }, /* 8-Bit: rate (Hz), decay (s); via crush_* */
    { 0.0f, 1.0f, 10.0f, 4500.0f },     /* FM: amount, frequency (Hz) */
    { 0.0f, 1.0f, 1.0f, 5000.0f },      /* Ring Mod: amount, frequency (Hz) */
    { 0.0f, 1.0f, 30.0f, 120.0f },      /* Sub Osc: amount, frequency (Hz) */
    { 0.0f, 1.0f, 180.0f, 15000.0f },   /* Noise: amount, color (Hz) */
};
static const float FX_DEFAULT[FX_COUNT][2] = {
    { 1.0f, 0.1f }, { 0.0f, 0.3f }, { 0.0f, 0.3f }, { 0.0f, 0.12016f }, { 14080.0f, 5.0f },
    { 0.0f, 1000.0f }, { 0.0f, 1000.0f }, { 0.0f, 60.0f }, { 0.0f, 10000.0f },
};
#define FX_DECAY_K 4.6f             /* a decay reaches 1% at its time: ln 100 */
/* The volume envelope's Decay and Gate release, fitted to Move's (Set 35:
 * Decays 30 ms to 10 s and three releases, within 0.01 dB rms): -84 dB
 * over the Decay, from Attack + Hold or from the note off, then 0. */
#define ENV_DECAY_K 9.6712847f      /* 84 dB: 84 ln 10 / 20 */
/* Punch, fitted to Move's gain curves (Sets 29 and 30: 14 pads, rms 0.06 dB,
 * worst 0.9 dB): see fx_punch_settings and fx_frame. */
#define PUNCH_FLOOR 0.15f           /* the duck's floor, against the makeup */
#define PUNCH_SMOOTH_K 0.00217089f  /* a 10.434 ms one-pole at 44.1 kHz */
#define PUNCH_LEN_C 35.65f          /* release length: R - 35.65 R^-0.308 (ms) */
#define PUNCH_LEN_E (-0.308f)
#define PUNCH_N0 3.975f             /* release shape: n = 3.975 + 0.555 ln R (s) */
#define PUNCH_N1 0.555f
/* Pitch Env, fitted to Move's pitch curves (Set 32): 48 semitones at 100%,
 * linear in Amount on both sides, decaying exponentially in semitones to
 * 1/1000 at Decay, already one frame in on the first frame. Decay doesn't
 * follow Transpose. */
#define PITCH_ENV_SEMIS 48.0f
#define PITCH_ENV_DECAY_K 6.9077553f /* ln 1000 */
/* FM, fitted to Move's read position (Set 34: 4 position_ramp pads within
 * 1.2 ms, the 1 kHz sine pads' waveforms within -53 dB): the rate is
 * 1 + Amount x 10 x a parabolic sine (third harmonic 1/27, so not
 * sinf), its depth falling as a decay to 1% over the global Decay + 50 ms
 * from the note on. Hold doesn't delay it. */
#define FM_DEPTH 9.995f
#define FM_DECAY_PAD_S 0.05f
/* Ring Mod, fitted to Move's multiplier (Set 38: position_ramp pads
 * divided by their dry render, within 0.0003 rms): the sound times
 * (1 + b/4) x (1 - b x depth x |parabolic sine|), b = Amount squared, so
 * at 100 % it dips to silence twice a cycle and the decayed sound sits
 * at 1.25 x dry. The depth falls 30 dB over FM's global Decay + 50 ms,
 * from the note on; Hold doesn't delay it. */
#define RING_MOD_MAKEUP 0.25f
#define RING_MOD_DECAY_K 3.4538776f  /* 30 dB: 1.5 ln 10 */
/* Sub Osc, fitted to Move's tone (Set 41: 2-6 LSB rms on every pad): a
 * sine of its own, added after the volume envelope and untouched by it,
 * Attack or Hold, so it outlives the sample: SUB_OSC_LEVEL x
 * 10^(-3.5 (1 - Amount)) (-70 dB at 0, which is off) x exp(-2 pi t /
 * Decay), at a damped resonator's sqrt(w^2 - (2 pi / Decay)^2), through
 * a first-order 11 Hz high-pass, from half a frame before the frame after
 * the note on. The level is Move's 27265 over its envelope peak
 * (PEAK_LEVEL): fitted as 32209.5 over the 0.1 ms dry level, x 4 / 4.41. */
#define SUB_OSC_LEVEL 29215.3f
#define SUB_OSC_AMOUNT_DB 70.0f
#define SUB_OSC_HP_HZ 11.0f
/* Noise, fitted to Move's (Sets 41, 42 and 45): white noise through
 * (1 + z^-1)^2 / 4 and a bilinear band-pass at Color (Q 1.25), scaled by a
 * follower of the sound's level (|x|, attack 3.5 ms, release 6 ms: a
 * one-frame click barely moves it, a sine sits at 0.71 of its peak) and by
 * Amount's gain, linear in dB through -70 dB at 0+, -30 dB at 30 % and
 * 0 dB at 100 % (0 is off), falling 20 dB over the global
 * Decay + 50 ms from the note on, or a Gate pad's note off
 * (noise_decay_pos). The gain makes a sine's noise 0.568 of its peak at
 * 100 % and 1 kHz (0.706 follower x 0.2255 band-pass rms per unit white,
 * the uniform generator's sqrt 3), set on Set 41's bands. */
#define NOISE_Q 1.25f
#define NOISE_GAIN (3.571f * 1.7320508f)
#define NOISE_ATTACK_K 0.0064581f   /* 1 - exp(-1 / 3.5 ms) */
#define NOISE_RELEASE_K 0.0037721f  /* 1 - exp(-1 / 6 ms) */
#define NOISE_AMOUNT_FLOOR_DB -70.0f /* Amount's gain just above 0 */
#define NOISE_AMOUNT_KNEE 0.3f       /* where its slope changes */
#define NOISE_AMOUNT_KNEE_DB -30.0f  /* and its gain there */
#define NOISE_DECAY_K 2.3025851f    /* 20 dB: ln 10 */
/* 8-Bit, measured on Move (docs/NOTES.md "8-Bit", Set 49) */
#define CRUSH_ALAW_A 87.6f          /* the A-law's A: 8 bits, 128 codes a sign */
#define CRUSH_ALAW_CODES 128.0f
#define CRUSH_LP_K 2.18f            /* its low-pass: two real poles (Sets 49, 50) */
#define CRUSH_LP_OPEN_HZ 20000.0f   /* with Decay Off, and where a Decay starts */
#define CRUSH_LP_FLOOR_HZ 300.0f    /* where a Decay heads */
#define CRUSH_LP_DECAY_K 6.9077553f /* 1/1000 of the way left at the Decay: ln 1000 */
#define LOOP_MIN_S 0.01f            /* shortest loop: Loop Length's minimum */
#define LOOP_XF_S 0.009             /* Loop's crossfade at a wrap, in source time (Set 52: 396.9 frames) */
#define GRAIN_FADE_S 0.001f         /* Stretch: each grain's linear fades, in source time (44.1 frames) */
#define END_FADE_S 0.01             /* Stretch: Move's fade at the slice's end, in source time (441 frames) */

/* Filter, in the drum sampler's ranges */
enum { FILTER_LP12 = 0, FILTER_LP24 = 1, FILTER_HP24 = 2, FILTER_PEAK = 3 };
#define FILTER_HZ10_MIN 300         /* 30 Hz */
#define FILTER_HZ10_MAX 220000      /* 22 kHz: fully open */
#define FILTER_RES_MAX 900          /* thousandths: Move's 0.9 */
#define FILTER_PEAK_DB10_MAX 120    /* +-12 dB */
#define FILTER_COEF_FRAMES 16       /* coefficients recomputed this often */
#define FILTER_GLIDE 0.0356f        /* per update: ~10 ms one-pole glide */
#define FILTER_NYQUIST_FRAC 0.45f   /* cutoff clamp, as a fraction of the rate */
#define FILTER_PEAK_K (5.0f / 3.0f) /* Peak's bell: Q 0.6 at any gain (Move's, Sets 57-58) */

/* convert_channels modes, and convert_result status */
enum { CONV_MONO_MIX = 0, CONV_LEFT = 1, CONV_RIGHT = 2 };
enum {
    CONV_FAILED = 0,
    CONV_OK = 1,
    CONV_ALREADY_MONO = 2,  /* 1-channel file: nothing written */
    CONV_LINKED = 3         /* the file has other hard links: nothing written */
};

enum {
    LOAD_NONE = 0,
    LOAD_BUSY = 1,
    LOAD_FAILED = 2
};

typedef struct {
    int16_t *data;      /* interleaved stereo */
    int frames;
    int sample_rate;    /* rate of the source file */
    char path[PATH_MAX_LEN]; /* source file, for slice export */
    uint8_t *peaks[PEAK_LEVELS];  /* 0-255, max of |L| and |R| per block */
    int peak_len[PEAK_LEVELS];
    int norm_gain_db10; /* gain putting the peak at 0 dBFS, or NORM_GAIN_SILENT */
    int channels;       /* in the file */
    unsigned conv_seq;  /* nonzero: the converted current file, for request conv_seq */
} sample_buf_t;

/* An undo step: one chop point added (a chop) or removed (a delete),
 * known by its id. Undo and redo only add or remove that point; every
 * other chop point, and the sample's start and end, stay where they are
 * now, so moving chop points is never undone. */
enum { STEP_ADDED = 0, STEP_REMOVED = 1 };
typedef struct {
    int kind;           /* STEP_ADDED .. STEP_REMOVED: what the edit did */
    int id;             /* the chop point */
    int pos;            /* where it was the last time it was removed */
    int first;          /* removed by deleting Pad 1: it became the sample's start */
    int trim;           /* first: the sample's start before that */
} undo_step_t;

#define UNDO_DEPTH 32

/* Per-voice crush state: phase counts up by crush_hz x the pitch ratio
 * each output frame and a new value is held from the first frame after it
 * passes MOVE_SAMPLE_RATE (a negative phase: at once, as at the note-on);
 * the last frame read, to read between frames; the low-pass's two
 * integrators per channel. */
typedef struct {
    double phase;
    float l, r;         /* held, cut to 8 bits */
    float pl, pr;       /* the previous frame read */
    float ic1[2], ic2[2];
} crush_state_t;

/* Per-voice effect state (all but the crush): an oscillator for FM and
 * Ring Mod, Noise's generator, filters and level follower, Stretch's
 * grain and whether Loop has wrapped. */
typedef struct {
    double phase;       /* oscillator, 0..1 */
    uint32_t rng;
    float pre1, pre2;   /* Noise: the last two generator values */
    float bp_z1, bp_z2; /* Noise: its band-pass */
    float follow;
    double grain_pos;   /* Stretch: the grain's read, in source frames */
    int grain_age;      /* ... output frames into the grain */
    int grain_on;       /* ... a grain is playing (the voice's *pos is the playhead) */
    int grain_full;     /* ... it starts at full level (the voice's first, no fade in) */
    double loop_old;    /* Loop: the read from before the last wrap, fading out */
    double loop_xf;     /* ... source frames since that wrap; < 0 when done */
    float punch_ln[2];  /* Punch's two smoothing stages, ln of the gain */
} fx_state_t;

/* Sub Osc's tone, which sounds on after its voice: a resonator's impulse
 * response, w0 e^(-at) sin(wd t) / wd, wd = sqrt(w0^2 - a^2), a = 2 pi /
 * Decay; past critical damping (a > w0), w0 e^(-at) sinh(bt) / b, b =
 * sqrt(a^2 - w0^2), at it w0 t e^(-at). */
enum { SUB_UNDER = 0, SUB_OVER, SUB_CRITICAL };
typedef struct {
    int on;
    int wait;           /* the note-on frame: the tone starts on the next */
    int mode;           /* SUB_UNDER .. SUB_CRITICAL */
    double phase;       /* cycles */
    float env, env2;    /* e^(-at); overdamped: e^(-(a - b)t), e^(-(a + b)t) */
    float k, k2;        /* their decay per frame */
    float t;            /* frames, from half a frame before the first */
    float gain;         /* Amount's gain x the level x w0 / wd (or w0 / 2b, or w0) */
    double inc;         /* cycles per frame: the damped frequency */
    float hp_b, hp_a;   /* the 11 Hz high-pass's coefficients */
    float hp_x, hp_y;   /* and its state */
    int fade;           /* frames left of a declick fade, or -1 */
} sub_state_t;

/* Per-voice filter state: two SVF stages, two integrators per channel. */
typedef struct {
    float ic1[2][2];    /* [stage][L/R] */
    float ic2[2][2];
} filter_state_t;

/* Filter coefficients for each stage: out = m0 * in + m1 * band + m2 * low.
 * stages = 0 is bypass. */
typedef struct {
    int stages;
    float a1[2], a2[2], a3[2];
    float m0[2], m1[2], m2[2];
} filter_coef_t;

typedef struct {
    /* --- audio thread only --- */
    sample_buf_t *current;
    int playing;
    double play_pos;    /* in source frames */
    int play_start;     /* the playing slice, [start, end) */
    int play_end;
    int env_pos;        /* output frames since the voice was triggered */
    double env_clock;   /* the envelope's own time: pitch_ratio a frame, so its
                         * Attack, Hold and Decay follow Transpose and Detune
                         * (Move's Envelope Follows Pitch, Set 47) */
    int gate_note;      /* pad note that started the voice; -1 once released */
    int release_pos;    /* gated: frames since release, -1 while held */
    float release_gain; /* gated: level when the release began */
    crush_state_t crush;
    fx_state_t fx;
    filter_state_t filter;

    /* Choke tail: the voice that was cut off, fading out */
    int tail_active;
    double tail_pos;
    int tail_start;
    int tail_end;
    float tail_gain;
    int tail_left;
    int tail_env_pos;
    crush_state_t tail_crush;
    fx_state_t tail_fx;
    filter_state_t tail_filter;

    /* Global sound settings */
    int attack_us, hold_us, decay_us;           /* as set; hold may be HOLD_FULL */
    int attack_frames, hold_frames, decay_frames;
    int transpose;                              /* semitones */
    int detune;                                 /* cents */
    int gated;                                  /* 1 = A-S-R, 0 = one-shot A-H-D */
    double pitch_ratio;                         /* 2^((transpose*100 + detune)/1200) */
    int gain_db10;                              /* tenths of a dB, -700 to 240 */
    float gain_target;                          /* linear, from gain_db10 */
    float gain_cur;                             /* linear, ramps to gain_target */
    int level_dry;                              /* level_ref "dry": the tools' unity (above) */
    float crush_hz;                             /* 0 = off, else CRUSH_HZ_MIN-MAX; not
                                                 * rounded: Move's knob values aren't whole */
    float crush_decay;                          /* 8-Bit Decay, s; CRUSH_DECAY_OFF = off */
    int effect;                                 /* FX_STRETCH .. FX_NOISE */
    float fx_a, fx_b;                           /* its two settings, clamped */
    float punch_len, punch_n;                   /* Punch's release, from fx_b */
    float noise_amt;                            /* Noise: Amount's gain, from fx_a */
    float noise_b0, noise_a1, noise_a2;         /* Noise: band-pass at Color (b2 = -b0) */
    sub_state_t sub, sub_tail;                  /* Sub Osc: the tone, and the one fading out */
    int filter_type;                            /* FILTER_LP12 .. FILTER_PEAK */
    int filter_hz10;                            /* cutoff, tenths of a Hz */
    int filter_res;                             /* thousandths, 0 to FILTER_RES_MAX */
    int filter_peak_db10;                       /* Peak gain, tenths of a dB */
    float filter_k;                             /* SVF damping from the resonance */
    float filter_peak_g;                        /* Peak's gain at the cutoff, 10^(dB/20) */
    float filter_oct_target;                    /* log2 of the cutoff in Hz */
    float filter_oct;                           /* glides to filter_oct_target */
    filter_coef_t filter_coef;

    /* Slices, in time order. Pad i plays slice i. */
    int slice_start[MAX_SLICES];
    int slice_end[MAX_SLICES];
    int slice_id[MAX_SLICES]; /* the chop point at each slice's start (slice 0's: none) */
    int next_id;
    int slice_count;
    int playing_slice;  /* -1 when silent */
    int selected_slice; /* slice being fine-tuned */
    uint32_t chop_count; /* bumped on every chop, for the UI */
    uint32_t undo_count; /* bumped on every undo, for the UI */
    uint32_t delete_count; /* bumped on every delete, for the UI */
    uint32_t redo_count; /* bumped on every redo, for the UI */

    char ui_state[UI_STATE_MAX_LEN]; /* opaque to the DSP; kept for a resumed UI */

    undo_step_t undo_stack[UNDO_DEPTH];
    int undo_depth;
    undo_step_t redo_stack[UNDO_DEPTH];
    int redo_depth;

    /* --- handoff between audio thread and worker --- */
    char req_path[PATH_MAX_LEN];
    atomic_uint req_seq;
    _Atomic(sample_buf_t *) incoming;
    _Atomic(sample_buf_t *) retired;
    atomic_int load_state;
    char load_error[ERROR_MAX_LEN];

    /* --- slice export: audio thread requests, worker writes --- */
    char export_src[PATH_MAX_LEN];
    char export_prefix[PATH_MAX_LEN];
    int export_start[MAX_SLICES];
    int export_end[MAX_SLICES];
    int export_count;
    float export_gain;          /* linear gain at the time of the request */
    atomic_uint export_req_seq;
    atomic_uint export_done_seq;
    atomic_int export_written;  /* slices written by the last finished export */

    /* --- channel conversion: audio thread requests, worker writes and loads --- */
    char conv_src[PATH_MAX_LEN];
    int conv_mode;
    atomic_uint conv_req_seq;
    atomic_uint conv_done_seq;
    atomic_int conv_status;

    /* --- worker --- */
    pthread_t worker;
    int worker_started;
    atomic_int worker_quit;
} live_chopper_t;

static const host_api_v1_t *g_host = NULL;

/* ============================================================================
 * WAV loading (worker thread only)
 * ============================================================================ */

static uint16_t rd_u16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr_u16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr_u32(uint8_t *p, uint32_t v) { wr_u16(p, v & 0xFFFF); wr_u16(p + 2, v >> 16); }

/* One sample at p as a fraction of full scale (-1 to just under 1 for PCM).
 * fmt: 1 = PCM int, 3 = IEEE float, at the source's full precision. */
static double read_native(const uint8_t *p, int fmt, int bits) {
    if (fmt == 3) {
        if (bits == 32) {
            float v;
            memcpy(&v, p, 4);
            return v;
        }
        double d;
        memcpy(&d, p, 8);
        return d;
    }
    switch (bits) {
    case 8:  return ((int)p[0] - 128) / 128.0;
    case 16: return (int16_t)rd_u16(p) / 32768.0;
    case 24: {
        int32_t v = (int32_t)((uint32_t)p[0] << 8 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 24) >> 8;
        return v / 8388608.0;
    }
    default: return (int32_t)rd_u32(p) / 2147483648.0;
    }
}

/* Inverse of read_native, rounding and clipping PCM to its range. */
static void write_native(uint8_t *p, double v, int fmt, int bits) {
    if (fmt == 3) {
        if (bits == 32) {
            float f = (float)v;
            memcpy(p, &f, 4);
        } else {
            memcpy(p, &v, 8);
        }
        return;
    }
    double scale = (double)(1LL << (bits - 1));
    double q = floor(v * scale + 0.5);
    if (q > scale - 1) q = scale - 1;
    if (q < -scale) q = -scale;
    int64_t i = (int64_t)q;
    switch (bits) {
    case 8:  p[0] = (uint8_t)(i + 128); break;
    case 16: wr_u16(p, (uint32_t)(i & 0xFFFF)); break;
    case 24: p[0] = (uint8_t)i; p[1] = (uint8_t)(i >> 8); p[2] = (uint8_t)(i >> 16); break;
    default: wr_u32(p, (uint32_t)i); break;
    }
}

/* Round to nearest and clip. */
static int16_t clamp16(float v) {
    if (v > 32767.0f) return 32767;
    if (v < -32768.0f) return -32768;
    return (int16_t)lrintf(v);
}

/* Convert one sample at p to int16. fmt: 1 = PCM int, 3 = IEEE float. */
static int16_t decode_sample(const uint8_t *p, int fmt, int bits) {
    if (fmt == 3) {
        if (bits == 32) {
            float f;
            memcpy(&f, p, 4);
            return clamp16(f * 32768.0f);
        }
        double d;
        memcpy(&d, p, 8);
        return clamp16((float)(d * 32768.0));
    }
    switch (bits) {
    case 8:  return (int16_t)(((int)p[0] - 128) << 8);
    case 16: return (int16_t)rd_u16(p);
    case 24: return (int16_t)rd_u16(p + 1);     /* top 16 of 24 bits */
    default: return (int16_t)rd_u16(p + 2);     /* top 16 of 32 bits */
    }
}

/* Gain in tenths of a dB that puts `peak` (fraction of full scale) at
 * 0 dBFS: PCM full scale is the top code, one step under 1.0. Rounded down
 * so normalizing never clips. */
static int normalize_gain_db10(double peak, int fmt, int bits) {
    if (peak <= 0.0) return NORM_GAIN_SILENT;
    double full = fmt == 3 ? 1.0 : 1.0 - 1.0 / (double)(1LL << (bits - 1));
    double g = floor(200.0 * log10(full / peak) + 1e-9);
    if (g > GAIN_DB10_MAX) g = GAIN_DB10_MAX;
    if (g < GAIN_DB10_MIN) g = GAIN_DB10_MIN;
    return (int)g;
}

/* Returns a new buffer, or NULL with err filled in. */
static sample_buf_t *load_wav(const char *path, char *err, size_t err_len) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        snprintf(err, err_len, "Can't open file");
        return NULL;
    }

    uint8_t hdr[12];
    if (fread(hdr, 1, 12, f) != 12 || memcmp(hdr, "RIFF", 4) != 0 || memcmp(hdr + 8, "WAVE", 4) != 0) {
        fclose(f);
        snprintf(err, err_len, "Not a WAV file");
        return NULL;
    }

    int fmt = 0, channels = 0, rate = 0, bits = 0, have_fmt = 0;
    uint32_t data_bytes = 0;
    int have_data = 0;

    /* Walk chunks until "data", picking up "fmt " on the way. */
    for (;;) {
        uint8_t ch[8];
        if (fread(ch, 1, 8, f) != 8) break;
        uint32_t len = rd_u32(ch + 4);
        if (memcmp(ch, "fmt ", 4) == 0) {
            uint8_t fb[40];
            uint32_t n = len < sizeof(fb) ? len : (uint32_t)sizeof(fb);
            if (n < 16 || fread(fb, 1, n, f) != n) break;
            fmt = rd_u16(fb);
            channels = rd_u16(fb + 2);
            rate = (int)rd_u32(fb + 4);
            bits = rd_u16(fb + 14);
            if (fmt == 0xFFFE && n >= 26) fmt = rd_u16(fb + 24); /* EXTENSIBLE subformat */
            have_fmt = 1;
            if (fseek(f, (long)(len - n + (len & 1)), SEEK_CUR) != 0) break;
        } else if (memcmp(ch, "data", 4) == 0) {
            data_bytes = len;
            have_data = 1;
            break;
        } else {
            if (fseek(f, (long)(len + (len & 1)), SEEK_CUR) != 0) break;
        }
    }

    if (!have_fmt || !have_data) {
        fclose(f);
        snprintf(err, err_len, "Bad WAV header");
        return NULL;
    }
    int ok_fmt = (fmt == 1 && (bits == 8 || bits == 16 || bits == 24 || bits == 32)) ||
                 (fmt == 3 && (bits == 32 || bits == 64));
    if (!ok_fmt || channels < 1 || rate < 1000 || rate > 384000) {
        fclose(f);
        snprintf(err, err_len, "Unsupported WAV format");
        return NULL;
    }

    int bytes_per_sample = bits / 8;
    int block_align = bytes_per_sample * channels;
    long frames = (long)(data_bytes / (uint32_t)block_align);
    if (frames <= 0) {
        fclose(f);
        snprintf(err, err_len, "Empty WAV file");
        return NULL;
    }
    if (frames > MAX_SOURCE_FRAMES) {
        fclose(f);
        snprintf(err, err_len, "File too long");
        return NULL;
    }

    sample_buf_t *s = (sample_buf_t *)calloc(1, sizeof(sample_buf_t));
    int16_t *out = (int16_t *)malloc((size_t)frames * 2 * sizeof(int16_t));
    uint8_t *chunk = (uint8_t *)malloc(READ_CHUNK_BYTES);
    if (!s || !out || !chunk) {
        free(s); free(out); free(chunk);
        fclose(f);
        snprintf(err, err_len, "Out of memory");
        return NULL;
    }

    int frames_per_chunk = READ_CHUNK_BYTES / block_align;
    long done = 0;
    double peak = 0.0;          /* at full precision, every channel, for Normalize */
    while (done < frames) {
        long want = frames - done;
        if (want > frames_per_chunk) want = frames_per_chunk;
        size_t got = fread(chunk, (size_t)block_align, (size_t)want, f);
        for (size_t i = 0; i < got; i++) {
            const uint8_t *fp = chunk + i * (size_t)block_align;
            int16_t l = decode_sample(fp, fmt, bits);
            int16_t r = channels > 1 ? decode_sample(fp + bytes_per_sample, fmt, bits) : l;
            out[(done + (long)i) * 2] = l;
            out[(done + (long)i) * 2 + 1] = r;
            for (int c = 0; c < channels; c++) {
                double v = fabs(read_native(fp + c * bytes_per_sample, fmt, bits));
                if (v > peak) peak = v;
            }
        }
        done += (long)got;
        if ((long)got < want) break; /* truncated file: keep what we have */
    }
    free(chunk);
    fclose(f);

    if (done <= 0) {
        free(out); free(s);
        snprintf(err, err_len, "Empty WAV file");
        return NULL;
    }

    s->data = out;
    s->frames = (int)done;
    s->sample_rate = rate;
    s->channels = channels;
    s->norm_gain_db10 = normalize_gain_db10(peak, fmt, bits);
    return s;
}

static void free_sample(sample_buf_t *s) {
    if (!s) return;
    for (int l = 0; l < PEAK_LEVELS; l++) free(s->peaks[l]);
    free(s->data);
    free(s);
}

static uint8_t frame_peak(const int16_t *d, int i) {
    int l = d[i * 2] < 0 ? -d[i * 2] : d[i * 2];
    int r = d[i * 2 + 1] < 0 ? -d[i * 2 + 1] : d[i * 2 + 1];
    int m = l > r ? l : r;
    return (uint8_t)(m >> 7);
}

/* Worker only. Returns 0 on allocation failure. */
static int build_peaks(sample_buf_t *s) {
    for (int l = 0; l < PEAK_LEVELS; l++) {
        int bs = PEAK_BLOCK[l];
        int n = (s->frames + bs - 1) / bs;
        uint8_t *pk = (uint8_t *)malloc((size_t)n);
        if (!pk) return 0;
        for (int b = 0; b < n; b++) {
            uint8_t m = 0;
            if (l == 0) {
                int end = (b + 1) * bs < s->frames ? (b + 1) * bs : s->frames;
                for (int i = b * bs; i < end; i++) {
                    uint8_t v = frame_peak(s->data, i);
                    if (v > m) m = v;
                }
            } else {
                /* Each level is built from the one below (16 blocks each). */
                int ratio = bs / PEAK_BLOCK[l - 1];
                int end = (b + 1) * ratio < s->peak_len[l - 1] ? (b + 1) * ratio : s->peak_len[l - 1];
                for (int i = b * ratio; i < end; i++) {
                    if (s->peaks[l - 1][i] > m) m = s->peaks[l - 1][i];
                }
            }
            pk[b] = m;
        }
        s->peaks[l] = pk;
        s->peak_len[l] = n;
    }
    return 1;
}

/* The shim runs as root but Move's own UI runs as ableton, so hand new
 * files over to it or Move can't manage them. Worker only. */
static void chown_to_ableton(const char *path) {
    struct passwd *pw = getpwnam("ableton");
    if (pw && chown(path, pw->pw_uid, pw->pw_gid) != 0) { /* best effort */ }
}

#define FMT_MAX_BYTES 64

/* Find the fmt chunk (copied into fmt) and the data chunk of an open WAV.
 * fmt_len stays 0 or data_off -1 when they are missing. Worker only. */
static void read_wav_layout(FILE *f, uint8_t *fmt, uint32_t *fmt_len, long *data_off, uint32_t *data_bytes) {
    uint8_t hdr[12];
    if (fread(hdr, 1, 12, f) != 12 || memcmp(hdr, "RIFF", 4) != 0 || memcmp(hdr + 8, "WAVE", 4) != 0) return;
    for (;;) {
        uint8_t ch[8];
        if (fread(ch, 1, 8, f) != 8) break;
        uint32_t len = rd_u32(ch + 4);
        if (memcmp(ch, "fmt ", 4) == 0) {
            if (len < 16 || len > FMT_MAX_BYTES || fread(fmt, 1, len, f) != len) break;
            *fmt_len = len;
            if ((len & 1) && fseek(f, 1, SEEK_CUR) != 0) break;
        } else if (memcmp(ch, "data", 4) == 0) {
            *data_bytes = len;
            *data_off = ftell(f);
            break;
        } else if (fseek(f, (long)(len + (len & 1)), SEEK_CUR) != 0) {
            break;
        }
    }
}

/* RIFF header, the given fmt chunk and a data chunk header for `bytes` of
 * audio. Returns 1 on success. Worker only. */
static int write_wav_header(FILE *o, const uint8_t *fmt, uint32_t fmt_len, uint32_t bytes) {
    uint8_t h[12 + 8 + FMT_MAX_BYTES + 1 + 8];
    int n;
    memcpy(h, "RIFF", 4);
    wr_u32(h + 4, 4 + (8 + fmt_len + (fmt_len & 1)) + (8 + bytes + (bytes & 1)));
    memcpy(h + 8, "WAVE", 4);
    memcpy(h + 12, "fmt ", 4);
    wr_u32(h + 16, fmt_len);
    memcpy(h + 20, fmt, fmt_len);
    n = 20 + (int)fmt_len;
    if (fmt_len & 1) h[n++] = 0;
    memcpy(h + n, "data", 4);
    wr_u32(h + n + 4, bytes);
    n += 8;
    return fwrite(h, 1, (size_t)n, o) == (size_t)n;
}

/* Write each slice of src as its own WAV in the source's format. At unity
 * gain the frames are copied as they are; otherwise each sample is scaled
 * (PCM clips at full scale). Returns the number of files written. Worker
 * only. */
static int write_slices(const char *src, const char *prefix,
                        const int *starts, const int *ends, int count, float gain) {
    FILE *f = fopen(src, "rb");
    if (!f) return 0;

    uint8_t fmt[FMT_MAX_BYTES];
    uint32_t fmt_len = 0, data_bytes = 0;
    long data_off = -1;
    read_wav_layout(f, fmt, &fmt_len, &data_off, &data_bytes);
    int block_align = fmt_len ? rd_u16(fmt + 12) : 0;
    int tag = fmt_len ? rd_u16(fmt) : 0;
    int bits = fmt_len ? rd_u16(fmt + 14) : 0;
    if (tag == 0xFFFE && fmt_len >= 26) tag = rd_u16(fmt + 24);   /* EXTENSIBLE subformat */
    int scale = gain != 1.0f;
    int ok_fmt = (tag == 1 && (bits == 8 || bits == 16 || bits == 24 || bits == 32)) ||
                 (tag == 3 && (bits == 32 || bits == 64));
    int bps = bits / 8;
    uint8_t *buf = (uint8_t *)malloc(READ_CHUNK_BYTES);
    if (!fmt_len || data_off < 0 || block_align <= 0 || !buf ||
        (scale && (!ok_fmt || block_align % bps != 0))) {
        free(buf);
        fclose(f);
        return 0;
    }
    /* Whole frames per read, so scaling never splits a sample. */
    uint32_t chunk = (uint32_t)(READ_CHUNK_BYTES - READ_CHUNK_BYTES % block_align);
    long total_frames = (long)(data_bytes / (uint32_t)block_align);

    int written = 0;
    for (int i = 0; i < count; i++) {
        long a = starts[i], b = ends[i];
        if (b > total_frames) b = total_frames;
        if (a < 0 || b <= a) continue;
        uint32_t bytes = (uint32_t)((b - a) * block_align);
        uint32_t pad = bytes & 1;

        char path[PATH_MAX_LEN + 16];
        snprintf(path, sizeof(path), "%s %02d.wav", prefix, i + 1);
        FILE *o = fopen(path, "wb");
        if (!o) continue;

        int ok = write_wav_header(o, fmt, fmt_len, bytes) &&
                 fseek(f, data_off + a * block_align, SEEK_SET) == 0;
        uint32_t left = bytes;
        while (ok && left > 0) {
            size_t want = left < chunk ? left : chunk;
            ok = fread(buf, 1, want, f) == want;
            for (size_t k = 0; ok && scale && k < want; k += (size_t)bps) {
                write_native(buf + k, read_native(buf + k, tag, bits) * gain, tag, bits);
            }
            ok = ok && fwrite(buf, 1, want, o) == want;
            left -= (uint32_t)want;
        }
        if (ok && pad) ok = fputc(0, o) != EOF;
        if (fclose(o) != 0) ok = 0;
        if (ok) {
            chown_to_ableton(path);
            written++;
        } else {
            remove(path);
        }
    }
    free(buf);
    fclose(f);
    return written;
}

/* Chunks with an entry per channel: dropped from a 1-channel copy, where
 * they would be wrong. */
static int per_channel_chunk(const uint8_t *id) {
    return memcmp(id, "PEAK", 4) == 0 || memcmp(id, "chna", 4) == 0;
}

/* Copy n bytes from f to o. Returns 1 on success. Worker only. */
static int copy_bytes(FILE *f, FILE *o, uint8_t *buf, uint32_t n) {
    while (n > 0) {
        size_t want = n < READ_CHUNK_BYTES ? n : READ_CHUNK_BYTES;
        if (fread(buf, 1, want, f) != want || fwrite(buf, 1, want, o) != want) return 0;
        n -= (uint32_t)want;
    }
    return 1;
}

/* Write src as a 1-channel WAV dest in the same format: the mean of all
 * channels (CONV_MONO_MIX), or channel 0 or 1. Every other chunk (cue
 * points, loops, LIST and so on) is copied as it is, except per-channel
 * ones. A data chunk that runs past the end of the file is cut to the
 * frames there, as load_wav does. Returns a CONV_* status. Fails rather
 * than overwrite dest. Worker only. */
static int write_channels(const char *src, const char *dest, int mode) {
    FILE *f = fopen(src, "rb");
    if (!f) return CONV_FAILED;
    struct stat fst;
    long size = fstat(fileno(f), &fst) == 0 ? (long)fst.st_size : 0;
    uint8_t fmt[FMT_MAX_BYTES];
    uint32_t fmt_len = 0, data_bytes = 0;
    long data_off = -1;
    read_wav_layout(f, fmt, &fmt_len, &data_off, &data_bytes);
    int tag = fmt_len ? rd_u16(fmt) : 0;
    int ext = tag == 0xFFFE;
    int channels = fmt_len ? rd_u16(fmt + 2) : 0;
    int bits = fmt_len ? rd_u16(fmt + 14) : 0;
    if (ext && fmt_len >= 26) tag = rd_u16(fmt + 24);   /* EXTENSIBLE subformat */
    int ok_fmt = (tag == 1 && (bits == 8 || bits == 16 || bits == 24 || bits == 32)) ||
                 (tag == 3 && (bits == 32 || bits == 64));
    int bps = bits / 8;
    int block_align = fmt_len ? rd_u16(fmt + 12) : 0;
    if (ok_fmt && data_off >= 0 && channels == 1) {
        fclose(f);
        return CONV_ALREADY_MONO;
    }
    uint8_t *in = (uint8_t *)malloc(READ_CHUNK_BYTES);
    uint8_t *out = (uint8_t *)malloc(READ_CHUNK_BYTES);
    if (!ok_fmt || data_off < 0 || channels < 2 || block_align != channels * bps || !in || !out) {
        free(in); free(out);
        fclose(f);
        return CONV_FAILED;
    }
    long frames = (long)(data_bytes / (uint32_t)block_align);
    long in_file = (size - data_off) / block_align;
    int truncated = frames > in_file;
    if (truncated) frames = in_file;
    if (frames <= 0) {
        free(in); free(out);
        fclose(f);
        return CONV_FAILED;
    }
    uint32_t bytes = (uint32_t)(frames * bps);

    /* Same fmt chunk, one channel. */
    uint32_t rate = rd_u32(fmt + 4);
    wr_u16(fmt + 2, 1);
    wr_u32(fmt + 8, rate * (uint32_t)bps);
    wr_u16(fmt + 12, (uint32_t)bps);
    if (ext && fmt_len >= 24) wr_u32(fmt + 20, 0x4);     /* SPEAKER_FRONT_CENTER */

    FILE *o = fopen(dest, "wbx");
    if (!o) {
        free(in); free(out);
        fclose(f);
        return CONV_FAILED;
    }
    /* RIFF size is filled in at the end. */
    uint8_t h[12];
    memcpy(h, "RIFF", 4);
    wr_u32(h + 4, 0);
    memcpy(h + 8, "WAVE", 4);
    int ok = fwrite(h, 1, 12, o) == 12;
    int wrote_fmt = 0, wrote_data = 0;
    long pos = 12;
    while (ok && (!wrote_data || !truncated)) {
        uint8_t ch[8];
        if (fseek(f, pos, SEEK_SET) != 0 || fread(ch, 1, 8, f) != 8) break;
        uint32_t len = rd_u32(ch + 4);
        long body = pos + 8;
        pos = body + (long)len + (long)(len & 1);
        if (body == data_off) {
            uint8_t dh[8];
            memcpy(dh, "data", 4);
            wr_u32(dh + 4, bytes);
            ok = wrote_fmt && fwrite(dh, 1, 8, o) == 8;
            int pick = mode == CONV_RIGHT ? 1 : 0;
            long per_chunk = READ_CHUNK_BYTES / block_align;
            long left = frames;
            while (ok && left > 0) {
                long n = left < per_chunk ? left : per_chunk;
                ok = fread(in, (size_t)block_align, (size_t)n, f) == (size_t)n;
                for (long i = 0; ok && i < n; i++) {
                    const uint8_t *fp = in + i * block_align;
                    double v;
                    if (mode == CONV_MONO_MIX) {
                        v = 0.0;
                        for (int c = 0; c < channels; c++) v += read_native(fp + c * bps, tag, bits);
                        v /= channels;
                    } else {
                        v = read_native(fp + pick * bps, tag, bits);
                    }
                    write_native(out + i * bps, v, tag, bits);
                }
                ok = ok && fwrite(out, (size_t)bps, (size_t)n, o) == (size_t)n;
                left -= n;
            }
            if (ok && (bytes & 1)) ok = fputc(0, o) != EOF;
            wrote_data = 1;
        } else if (memcmp(ch, "fmt ", 4) == 0) {
            if (wrote_fmt) continue;
            uint8_t fh[8];
            memcpy(fh, "fmt ", 4);
            wr_u32(fh + 4, fmt_len);
            ok = fwrite(fh, 1, 8, o) == 8 && fwrite(fmt, 1, fmt_len, o) == fmt_len &&
                 (!(fmt_len & 1) || fputc(0, o) != EOF);
            wrote_fmt = 1;
        } else if (body + (long)len > size) {
            break;                  /* runs past the end of the file: drop it */
        } else if (!per_channel_chunk(ch)) {
            ok = fwrite(ch, 1, 8, o) == 8 && copy_bytes(f, o, in, len) &&
                 (!(len & 1) || fputc(0, o) != EOF);
        }
    }
    long total = ftell(o);
    ok = ok && wrote_data && total > 8 && total - 8 <= (long)UINT32_MAX;
    if (ok) {
        wr_u32(h + 4, (uint32_t)(total - 8));
        ok = fseek(o, 4, SEEK_SET) == 0 && fwrite(h + 4, 1, 4, o) == 4;
    }
    if (fclose(o) != 0) ok = 0;
    free(in); free(out);
    fclose(f);
    if (!ok) {
        remove(dest);
        return CONV_FAILED;
    }
    return CONV_OK;
}

#ifdef LIVE_CHOPPER_TEST
static int test_fail_convert_load;  /* tests: the converted file won't load */
#endif

/* Rewrite the WAV at src as 1 channel (see write_channels) and load it
 * into *out. A symlink's target is rewritten, keeping the link. The new
 * file is written next to the original as "<file>.convert-tmp", given its
 * owner and permissions, and loaded before it is renamed over the
 * original, so on any failure the original is left as it was and *out is
 * NULL. A file with other hard links is refused: renaming would split it
 * from them. Returns a CONV_* status. Worker only. */
static int convert_file(const char *src, int mode, sample_buf_t **out) {
    *out = NULL;
    char real[PATH_MAX], tmp[PATH_MAX];
    struct stat st;
    if (!realpath(src, real) || stat(real, &st) != 0) return CONV_FAILED;
    if (snprintf(tmp, sizeof(tmp), "%s.convert-tmp", real) >= (int)sizeof(tmp)) return CONV_FAILED;
    remove(tmp);                    /* left over from a crash */
    int status = write_channels(real, tmp, mode);
    if (status != CONV_OK) return status;
    if (st.st_nlink > 1) {
        remove(tmp);
        return CONV_LINKED;
    }
    if (chown(tmp, st.st_uid, st.st_gid) != 0) { /* best effort */ }
    chmod(tmp, st.st_mode & 07777);
    char err[ERROR_MAX_LEN] = "";
    sample_buf_t *s = load_wav(tmp, err, sizeof(err));
#ifdef LIVE_CHOPPER_TEST
    if (test_fail_convert_load) {
        free_sample(s);
        s = NULL;
    }
#endif
    if (s && !build_peaks(s)) {
        free_sample(s);
        s = NULL;
    }
    if (!s || rename(tmp, real) != 0) {
        free_sample(s);
        remove(tmp);
        return CONV_FAILED;
    }
    memcpy(s->path, src, PATH_MAX_LEN);
    *out = s;
    return CONV_OK;
}

static void worker_demote(void) {
    struct sched_param sp = { .sched_priority = 0 };
    sched_setscheduler(0, SCHED_OTHER, &sp);
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(0, &set);
    CPU_SET(1, &set);
    CPU_SET(2, &set);
    sched_setaffinity(0, sizeof(set), &set);
}

static void *worker_main(void *arg) {
    live_chopper_t *inst = (live_chopper_t *)arg;
    unsigned seen_seq = 0;
    worker_demote();

    while (!atomic_load(&inst->worker_quit)) {
        /* Free whatever the audio thread has let go of. */
        sample_buf_t *old = atomic_exchange(&inst->retired, NULL);
        if (old) free_sample(old);

        unsigned seq = atomic_load_explicit(&inst->req_seq, memory_order_acquire);
        if (seq != seen_seq && atomic_load(&inst->incoming) == NULL) {
            char path[PATH_MAX_LEN];
            memcpy(path, inst->req_path, PATH_MAX_LEN);
            path[PATH_MAX_LEN - 1] = '\0';
            /* A newer request landed mid-copy: take it next time round. */
            if (atomic_load_explicit(&inst->req_seq, memory_order_acquire) == seq) {
                seen_seq = seq;
                atomic_store(&inst->load_state, LOAD_BUSY);
                char err[ERROR_MAX_LEN] = "";
                sample_buf_t *s = path[0] ? load_wav(path, err, sizeof(err)) : NULL;
                if (s) memcpy(s->path, path, PATH_MAX_LEN);
                if (s && !build_peaks(s)) {
                    free_sample(s);
                    s = NULL;
                    snprintf(err, sizeof(err), "Out of memory");
                }
                if (s) {
                    atomic_store(&inst->incoming, s);
                    atomic_store(&inst->load_state, LOAD_NONE);
                } else {
                    memcpy(inst->load_error, err, ERROR_MAX_LEN);
                    atomic_store(&inst->load_state, LOAD_FAILED);
                    if (g_host && g_host->log) {
                        char msg[PATH_MAX_LEN + ERROR_MAX_LEN + 16];
                        snprintf(msg, sizeof(msg), "live-chopper: %s: %s", err, path);
                        g_host->log(msg);
                    }
                }
                continue;
            }
        }

        unsigned eseq = atomic_load_explicit(&inst->export_req_seq, memory_order_acquire);
        if (eseq != atomic_load(&inst->export_done_seq)) {
            char src[PATH_MAX_LEN], prefix[PATH_MAX_LEN];
            int starts[MAX_SLICES], ends[MAX_SLICES];
            memcpy(src, inst->export_src, PATH_MAX_LEN);
            memcpy(prefix, inst->export_prefix, PATH_MAX_LEN);
            memcpy(starts, inst->export_start, sizeof(starts));
            memcpy(ends, inst->export_end, sizeof(ends));
            int count = inst->export_count;
            float gain = inst->export_gain;
            /* A newer request landed mid-copy: take it next time round. */
            if (atomic_load_explicit(&inst->export_req_seq, memory_order_acquire) == eseq) {
                src[PATH_MAX_LEN - 1] = '\0';
                prefix[PATH_MAX_LEN - 1] = '\0';
                if (count < 0 || count > MAX_SLICES) count = 0;
                int written = write_slices(src, prefix, starts, ends, count, gain);
                atomic_store(&inst->export_written, written);
                atomic_store_explicit(&inst->export_done_seq, eseq, memory_order_release);
                continue;
            }
        }

        /* Converting waits for any loaded buffer to be taken first, since it
         * publishes one of its own. */
        unsigned cseq = atomic_load_explicit(&inst->conv_req_seq, memory_order_acquire);
        if (cseq != atomic_load(&inst->conv_done_seq) && atomic_load(&inst->incoming) == NULL) {
            char src[PATH_MAX_LEN];
            memcpy(src, inst->conv_src, PATH_MAX_LEN);
            int mode = inst->conv_mode;
            /* A newer request landed mid-copy: take it next time round. */
            if (atomic_load_explicit(&inst->conv_req_seq, memory_order_acquire) == cseq) {
                src[PATH_MAX_LEN - 1] = '\0';
                sample_buf_t *s = NULL;
                int status = convert_file(src, mode, &s);
                atomic_store(&inst->conv_status, status);
                if (s) {
                    s->conv_seq = cseq;     /* done once the audio thread takes it */
                    atomic_store(&inst->incoming, s);
                } else {
                    atomic_store_explicit(&inst->conv_done_seq, cseq, memory_order_release);
                }
                continue;
            }
        }

        struct timespec ts = { 0, WORKER_POLL_NS };
        nanosleep(&ts, NULL);
    }
    return NULL;
}

/* ============================================================================
 * Playback (audio thread)
 * ============================================================================ */

enum { ADOPT_LOAD, ADOPT_SWAP, ADOPT_DROP };

/* What taking s does: a converted copy of the current file normally has
 * the same frames and goes in under the slices, undo and the voice
 * (SWAP); one of a file that has since been replaced is thrown away
 * (DROP); anything else starts over (LOAD). Audio thread only. */
static int adopt_kind(const live_chopper_t *inst, const sample_buf_t *s) {
    const sample_buf_t *c = inst->current;
    if (!s->conv_seq) return ADOPT_LOAD;
    if (!c || strcmp(s->path, c->path) != 0) return ADOPT_DROP;
    return s->frames == c->frames ? ADOPT_SWAP : ADOPT_LOAD;
}

/* Take a newly loaded buffer if the worker has published one and the
 * previous retired buffer has been collected. */
static void adopt_incoming(live_chopper_t *inst) {
    sample_buf_t *s = atomic_load(&inst->incoming);
    if (!s || atomic_load(&inst->retired) != NULL) return;
    int kind = adopt_kind(inst, s);
    /* Mark a conversion done before the worker can see the slot free, or
     * it would run the same request again. */
    if (s->conv_seq) atomic_store_explicit(&inst->conv_done_seq, s->conv_seq, memory_order_release);
    atomic_store(&inst->incoming, NULL);
    if (kind == ADOPT_DROP) {
        atomic_store(&inst->retired, s);
        return;
    }
    sample_buf_t *old = inst->current;
    inst->current = s;
    if (kind == ADOPT_SWAP) {
        atomic_store(&inst->retired, old);
        return;
    }
    inst->playing = 0;
    inst->tail_active = 0;
    inst->playing_slice = -1;
    inst->selected_slice = 0;
    inst->slice_start[0] = 0;
    inst->slice_end[0] = s->frames;
    inst->slice_id[0] = 0;
    inst->next_id = 0;
    inst->slice_count = 1;
    inst->chop_count = 0;
    inst->undo_count = 0;
    inst->undo_depth = 0;
    inst->delete_count = 0;
    inst->redo_count = 0;
    inst->redo_depth = 0;
    if (old) atomic_store(&inst->retired, old);
}

/* Returns 0-15 for a slice pad note, -1 otherwise. */
static int note_to_pad(int note) {
    int off = note - PAD_NOTE_MIN;
    if (off < 0 || note > PAD_NOTE_MAX) return -1;
    int col = off % PAD_ROW_STRIDE;
    if (col >= PAD_COLS) return -1;
    int idx = (off / PAD_ROW_STRIDE) * PAD_COLS + col;
    return idx < MAX_SLICES ? idx : -1;
}

/* The Attack in envelope-clock frames, unfloored (0.1 ms: 4.41). */
static double attack_f(const live_chopper_t *inst) {
    return inst->attack_us * (MOVE_SAMPLE_RATE / 1e6);
}

/* Where Move's Attack stops, of the peak (Set 55): its last frame on the
 * clock, which steps by the pitch ratio r, at or under af (Set 56: every
 * pitch from -24 to +24 st to 4 digits). Under one step (0.1 ms above
 * +25.7 st) Move plays at the peak, not at the first frame's 0 (Set 56,
 * +36): at least one step counts. */
static double attack_end_level(double af, double r) {
    if (af <= 0.0) return 1.0;
    double k = floor(af / r + 1e-9);
    double l = (k < 1.0 ? 1.0 : k) * r / af;
    return l > 1.0 ? 1.0 : l;
}

/* Envelope gain for the main voice at its current position, of Move's
 * peak (Set 55): the Attack a line from 0 that stops on its last frame
 * (attack_end_level); under Hold Inf it stays there, over a finite Hold
 * it climbs in a line to the peak, then the Decay from the peak; gated,
 * the peak right after the Attack. A release under way runs on in either
 * mode, so switching back to Trigger mid-release doesn't bring the voice
 * back. */
static float env_gain(const live_chopper_t *inst) {
    double p = inst->env_clock;
    double af = attack_f(inst);
    if (inst->release_pos >= 0) {
        if (inst->release_pos >= inst->decay_frames) return 0.0f;
        return inst->release_gain * expf(-ENV_DECAY_K * (float)inst->release_pos / (float)inst->decay_frames);
    }
    if (inst->gated) {
        if (af > 0.0 && p <= af) return (float)(p / af);
        return 1.0f;
    }
    if (af > 0.0 && p <= af) return (float)(p / af);
    p -= inst->attack_frames;
    if (inst->hold_frames == HOLD_FULL || p < inst->hold_frames) {
        double l = attack_end_level(af, inst->pitch_ratio);
        if (inst->hold_frames == HOLD_FULL) return (float)l;
        return (float)(l + (1.0 - l) * (p > 0.0 ? p : 0.0) / inst->hold_frames);
    }
    p -= inst->hold_frames;
    if (p >= inst->decay_frames) return 0.0f;
    return expf(-ENV_DECAY_K * (float)p / (float)inst->decay_frames);
}

static int env_finished(const live_chopper_t *inst) {
    if (inst->release_pos >= 0) return inst->release_pos >= inst->decay_frames;
    if (inst->gated) return 0;
    if (inst->hold_frames == HOLD_FULL) return 0;
    return inst->env_clock >= inst->attack_frames + inst->hold_frames + inst->decay_frames;
}

/* Gated: start the release from wherever the envelope is now. */
static void release_voice(live_chopper_t *inst) {
    if (!inst->playing || inst->release_pos >= 0) return;
    inst->release_gain = env_gain(inst);
    inst->release_pos = 0;
}

static int us_to_frames(int us) {
    return (int)((int64_t)us * MOVE_SAMPLE_RATE / 1000000);
}

static int clamp_us(int us) {
    if (us < 0) return 0;
    if (us > MAX_ENV_US) return MAX_ENV_US;
    return us;
}

static void set_noise_color(live_chopper_t *inst);

/* Move's effect frequencies follow the pitch (FM, Ring Mod, Sub Osc,
 * Noise's Color: Set 47), so Noise's band-pass follows it too. */
static void update_pitch_ratio(live_chopper_t *inst) {
    inst->pitch_ratio = pow(2.0, (inst->transpose * 100 + inst->detune) / 1200.0);
    set_noise_color(inst);
}

static void set_transpose(live_chopper_t *inst, int semis) {
    if (semis < TRANSPOSE_MIN) semis = TRANSPOSE_MIN;
    if (semis > TRANSPOSE_MAX) semis = TRANSPOSE_MAX;
    inst->transpose = semis;
    update_pitch_ratio(inst);
}

/* Tenths of a dB, clamped to -70..+24 dB. The audio ramps to it over the
 * next block. */
static void set_gain(live_chopper_t *inst, int db10) {
    if (db10 > GAIN_DB10_MAX) db10 = GAIN_DB10_MAX;
    if (db10 < GAIN_DB10_MIN) db10 = GAIN_DB10_MIN;
    inst->gain_db10 = db10;
    inst->gain_target = (float)pow(10.0, db10 / 200.0);
}

static void set_detune(live_chopper_t *inst, int cents) {
    if (cents < DETUNE_MIN) cents = DETUNE_MIN;
    if (cents > DETUNE_MAX) cents = DETUNE_MAX;
    inst->detune = cents;
    update_pitch_ratio(inst);
}

/* 0 is off; anything else is clamped to the 8-Bit effect's range. */
static void set_crush(live_chopper_t *inst, float hz) {
    if (!(hz > 0.0f)) hz = 0.0f;
    else if (hz < CRUSH_HZ_MIN) hz = CRUSH_HZ_MIN;
    else if (hz > CRUSH_HZ_MAX) hz = CRUSH_HZ_MAX;
    inst->crush_hz = hz;
}

static void svf_stage(filter_coef_t *c, int s, float g, float k, float m0, float m1, float m2);
static float svf_tick(const filter_coef_t *c, int s, float *ic1, float *ic2, float v0);

/* 8 bits of A-law: the code is 128 (1 + ln A|x|) / (1 + ln A) of full
 * scale (A|x| / (1 + ln A) below 1/A), truncated toward zero, and the
 * value is the code's. Bounded: one logf and one expf. */
static float alaw8(float v) {
    const float c = 1.0f + logf(CRUSH_ALAW_A);
    float a = fabsf(v) / 32768.0f, y, x;
    if (a > 1.0f) a = 1.0f;
    y = a < 1.0f / CRUSH_ALAW_A ? CRUSH_ALAW_A * a / c : (1.0f + logf(CRUSH_ALAW_A * a)) / c;
    y = floorf(y * CRUSH_ALAW_CODES) * c / CRUSH_ALAW_CODES;
    x = y < 1.0f ? y / CRUSH_ALAW_A : expf(y - 1.0f) / CRUSH_ALAW_A;
    return copysignf(x * 32768.0f, v);
}

/* Move's 8-Bit on one voice's frame, t output frames into the voice: the
 * hold, the cut and the low-pass. An instant that falls exactly on a frame
 * is held from the next one, as Move's are (Set 49 pad 6: a click on an
 * instant holds 3 frames at 14.08 kHz, not 4). Off keeps the phase
 * negative, so turning crush on takes a fresh frame at once, and keeps
 * the low-pass settled on the input. Bounded: one floor, the cut, one expf
 * and one tanf. */
static void crush_frame(const live_chopper_t *inst, crush_state_t *c, int t, float *l, float *r) {
    float hz = inst->crush_hz;
    if (hz <= 0.0f) {
        c->phase = -1.0;
        c->pl = *l;
        c->pr = *r;
        c->ic1[0] = c->ic1[1] = 0.0f;
        c->ic2[0] = *l;
        c->ic2[1] = *r;
        return;
    }
    double inc = (double)hz * inst->pitch_ratio;
    if (c->phase > MOVE_SAMPLE_RATE || c->phase < 0.0) {
        /* The instant was this many frames ago, between the last frame
         * read and this one. */
        /* floor, not fmod: the Move's glibc (2.35) lacks fmod@GLIBC_2.38. */
        c->phase = c->phase < 0.0 ? 0.0
                 : c->phase - MOVE_SAMPLE_RATE * floor(c->phase / MOVE_SAMPLE_RATE);
        float back = (float)(c->phase / inc);
        c->l = alaw8(*l + back * (c->pl - *l));
        c->r = alaw8(*r + back * (c->pr - *r));
    }
    c->phase += inc;
    c->pl = *l;
    c->pr = *r;

    float fc = CRUSH_LP_OPEN_HZ;
    if (inst->crush_decay < CRUSH_DECAY_OFF) {
        fc = CRUSH_LP_FLOOR_HZ + (CRUSH_LP_OPEN_HZ - CRUSH_LP_FLOOR_HZ)
             * expf(-CRUSH_LP_DECAY_K * (float)t / (inst->crush_decay * MOVE_SAMPLE_RATE));
    }
    filter_coef_t k;
    svf_stage(&k, 0, tanf((float)M_PI * fc / MOVE_SAMPLE_RATE), CRUSH_LP_K, 0.0f, 0.0f, 1.0f);
    *l = svf_tick(&k, 0, &c->ic1[0], &c->ic2[0], c->l);
    *r = svf_tick(&k, 0, &c->ic1[1], &c->ic2[1], c->r);
}

static int clamp_int(int v, int lo, int hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static float clamp_f(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static void set_crush_decay(live_chopper_t *inst, float s) {
    inst->crush_decay = clamp_f(s, CRUSH_DECAY_MIN, CRUSH_DECAY_OFF);
}

/* The effect's two settings, clamped to its ranges. */
static void set_fx(live_chopper_t *inst, float a, float b) {
    const float *r = FX_RANGE[inst->effect];
    inst->fx_a = clamp_f(a, r[0], r[1]);
    inst->fx_b = clamp_f(b, r[2], r[3]);
    if (inst->effect == FX_PUNCH) {
        /* The release ends a little before Release (10 ms at 60 ms, 4 ms
         * at 1 s) and is steeper the longer it is. */
        float ms = inst->fx_b * 1000.0f;
        inst->punch_len = (ms - PUNCH_LEN_C * powf(ms, PUNCH_LEN_E)) * (MOVE_SAMPLE_RATE / 1000.0f);
        inst->punch_n = PUNCH_N0 + PUNCH_N1 * logf(inst->fx_b);
    }
    if (inst->effect == FX_NOISE) {
        float a = inst->fx_a;
        float db = a < NOISE_AMOUNT_KNEE
            ? NOISE_AMOUNT_FLOOR_DB + (NOISE_AMOUNT_KNEE_DB - NOISE_AMOUNT_FLOOR_DB) * a / NOISE_AMOUNT_KNEE
            : NOISE_AMOUNT_KNEE_DB * (1.0f - a) / (1.0f - NOISE_AMOUNT_KNEE);
        inst->noise_amt = a > 0.0f ? powf(10.0f, db / 20.0f) : 0.0f;
        set_noise_color(inst);
    }
}

/* Noise's band-pass at Color times the pitch, kept under Nyquist. */
static void set_noise_color(live_chopper_t *inst) {
    if (inst->effect != FX_NOISE) return;
    float hz = inst->fx_b * (float)inst->pitch_ratio;
    if (hz > FILTER_NYQUIST_FRAC * MOVE_SAMPLE_RATE) hz = FILTER_NYQUIST_FRAC * MOVE_SAMPLE_RATE;
    float k = tanf((float)M_PI * hz / MOVE_SAMPLE_RATE), d = 1.0f + k / NOISE_Q + k * k;
    inst->noise_b0 = k / NOISE_Q / d;
    inst->noise_a1 = 2.0f * (k * k - 1.0f) / d;
    inst->noise_a2 = (1.0f - k / NOISE_Q + k * k) / d;
}

/* Sub Osc's tone, one frame. Its settings are taken at the note on. */
static float sub_frame(sub_state_t *s) {
    if (!s->on) return 0.0f;
    float x = 0.0f;
    if (s->wait) {
        s->wait = 0;
    } else {
        if (s->mode == SUB_UNDER) {
            x = s->gain * s->env * sinf(2.0f * (float)M_PI * (float)s->phase);
            s->phase += s->inc;
            if (s->phase >= 1.0) s->phase -= 1.0;
        } else if (s->mode == SUB_OVER) {
            x = s->gain * (s->env - s->env2);
            s->env2 *= s->k2;
        } else {
            x = s->gain * s->t * s->env;
        }
        s->env *= s->k;
        s->t += 1.0f;
    }
    float y = s->hp_b * (x - s->hp_x) - s->hp_a * s->hp_y;
    s->hp_x = x;
    s->hp_y = y;
    if (s->fade >= 0) {
        y *= (float)s->fade / (float)DECLICK_FRAMES;
        if (--s->fade < 0) s->on = 0;
    } else if (s->gain * s->env * (s->mode == SUB_CRITICAL ? s->t + 1.0f : 1.0f) < 0.05f && fabsf(y) < 0.05f
               && !s->wait) {
        s->on = 0;
    }
    return y;
}

/* Hand the tone to the fading slot. */
static void fade_out_sub(live_chopper_t *inst) {
    if (!inst->sub.on) return;
    inst->sub_tail = inst->sub;
    if (inst->sub_tail.fade < 0) inst->sub_tail.fade = DECLICK_FRAMES;
    inst->sub.on = 0;
}

/* A note starts a new tone (if Sub Osc is on), fading out the last. */
static void start_sub(live_chopper_t *inst) {
    fade_out_sub(inst);
    if (inst->effect != FX_SUB_OSC || inst->fx_a <= 0.0f) return;
    sub_state_t *s = &inst->sub;
    double dec = inst->decay_frames > 1 ? inst->decay_frames : 1;   /* frames */
    double w = 2.0 * M_PI * inst->fx_b * inst->pitch_ratio / MOVE_SAMPLE_RATE, al = 2.0 * M_PI / dec;
    float hk = tanf((float)M_PI * SUB_OSC_HP_HZ / MOVE_SAMPLE_RATE);
    double g = pow(10.0, -SUB_OSC_AMOUNT_DB * (1.0 - inst->fx_a) / 20.0) * SUB_OSC_LEVEL;
    double d = w * w - al * al, b = sqrt(fabs(d));
    memset(s, 0, sizeof *s);
    s->on = 1;
    s->wait = 1;
    s->t = 0.5f;
    if (b < 1e-4 * al) {                /* critical: the limit of both */
        s->mode = SUB_CRITICAL;
        s->gain = (float)(g * w);
        s->k = (float)exp(-al);
        s->env = (float)exp(-0.5 * al);
    } else if (d > 0) {
        s->mode = SUB_UNDER;
        s->gain = (float)(g * w / b);
        s->k = (float)exp(-al);
        s->env = (float)exp(-0.5 * al);
        s->inc = b / (2.0 * M_PI);
        s->phase = 0.5 * s->inc;
    } else {
        s->mode = SUB_OVER;
        s->gain = (float)(g * w / (2.0 * b));
        s->k = (float)exp(-(al - b));
        s->k2 = (float)exp(-(al + b));
        s->env = (float)exp(-0.5 * (al - b));
        s->env2 = (float)exp(-0.5 * (al + b));
    }
    s->hp_b = 1.0f / (1.0f + hk);
    s->hp_a = (hk - 1.0f) / (1.0f + hk);
    s->fade = -1;
}

/* Switching effect starts its settings at Move's defaults until "fx" says
 * otherwise. */
static void set_effect(live_chopper_t *inst, int fx) {
    inst->effect = clamp_int(fx, 0, FX_COUNT - 1);
    set_fx(inst, FX_DEFAULT[inst->effect][0], FX_DEFAULT[inst->effect][1]);
}

/* A parabolic sine, -1..1, starting at 0 and rising (Move's FM). */
static float fx_para(fx_state_t *x, float hz) {
    float p = (float)x->phase;
    float v = p < 0.5f ? 16.0f * p * (0.5f - p) : -16.0f * (p - 0.5f) * (1.0f - p);
    x->phase += hz / MOVE_SAMPLE_RATE;
    if (x->phase >= 1.0) x->phase -= 1.0;
    return v;
}

/* The playback rate multiplier for this frame, t frames into the voice:
 * Pitch Env and FM bend it, the others leave it at 1. */
static double fx_rate(const live_chopper_t *inst, fx_state_t *x, int t) {
    if (inst->effect == FX_PITCH_ENV && inst->fx_a != 0.0f)
        return exp2f(inst->fx_a * PITCH_ENV_SEMIS / 12.0f
                     * expf(-PITCH_ENV_DECAY_K * ((float)t + 1.0f) / (inst->fx_b * MOVE_SAMPLE_RATE)));
    if (inst->effect == FX_FM && inst->fx_a > 0.0f) {
        float depth = expf(-FX_DECAY_K * (float)t
                           / ((float)inst->decay_frames + FM_DECAY_PAD_S * MOVE_SAMPLE_RATE));
        /* Freq follows the pitch, the swing doesn't: Move reads at
         * pitch + Amount x 10 x ..., not pitch x (1 + ...) (Set 47). */
        return 1.0 + (double)(inst->fx_a * FM_DEPTH * depth * fx_para(x, inst->fx_b * (float)inst->pitch_ratio))
                     / inst->pitch_ratio;
    }
    return 1.0;
}

/* Frames into Noise's decay, t frames into the voice: from the note on,
 * or for a Gate pad from the note off (Set 42 pad 15: it holds while the
 * pad is held). Under a finite Hold Move's noise sits between (Set 42 pad
 * 7, NOTES "Sub Osc and Noise"). */
static int noise_decay_pos(const live_chopper_t *inst, int t) {
    if (inst->gated || inst->release_pos >= 0) return inst->release_pos > 0 ? inst->release_pos : 0;
    return t;
}

/* The signal effects on one voice's frame (after the crush, before the
 * filter), t frames into the voice. */
static void fx_frame(const live_chopper_t *inst, fx_state_t *x, int t, float *l, float *r) {
    float a = inst->fx_a, v, n;
    switch (inst->effect) {
    case FX_PUNCH:
        if (a > 0.0f) {
            float x_ = (float)t / inst->punch_len;
            float u = 1.0f - a * (x_ >= 1.0f ? 0.0f : 1.0f - powf(x_, inst->punch_n));
            n = logf(u > PUNCH_FLOOR ? u : PUNCH_FLOOR);
            x->punch_ln[0] += PUNCH_SMOOTH_K * (n - x->punch_ln[0]);
            x->punch_ln[1] += PUNCH_SMOOTH_K * (x->punch_ln[0] - x->punch_ln[1]);
            v = (1.0f + a * a * a) * expf(x->punch_ln[1]);
            *l *= v;
            *r *= v;
        }
        break;
    case FX_RING_MOD:
        if (a > 0.0f) {
            float b = a * a;
            float depth = b * expf(-RING_MOD_DECAY_K * (float)t
                                   / ((float)inst->decay_frames + FM_DECAY_PAD_S * MOVE_SAMPLE_RATE));
            v = (1.0f + RING_MOD_MAKEUP * b)
                * (1.0f - depth * fabsf(fx_para(x, inst->fx_b * (float)inst->pitch_ratio)));
            *l *= v;
            *r *= v;
        }
        break;
    case FX_NOISE:
        if (a > 0.0f) {
            v = 0.5f * (fabsf(*l) + fabsf(*r));
            x->follow += (v > x->follow ? NOISE_ATTACK_K : NOISE_RELEASE_K) * (v - x->follow);
            x->rng = x->rng * 1664525u + 1013904223u;
            n = (float)(int32_t)x->rng / 2147483648.0f;
            float w = 0.25f * (n + 2.0f * x->pre1 + x->pre2), y = inst->noise_b0 * w + x->bp_z1;
            x->pre2 = x->pre1;
            x->pre1 = n;
            x->bp_z1 = x->bp_z2 - inst->noise_a1 * y;
            x->bp_z2 = -inst->noise_b0 * w - inst->noise_a2 * y;
            v = inst->noise_amt * NOISE_GAIN * x->follow * y
                * expf(-NOISE_DECAY_K * (float)noise_decay_pos(inst, t)
                       / ((float)inst->decay_frames + FM_DECAY_PAD_S * MOVE_SAMPLE_RATE));
            *l += v;
            *r += v;
        }
        break;
    case FX_8BIT:
        break;          /* the crush (crush_frame) is all of it */
    default:
        break;          /* Stretch and Loop act on the read (voice_frame) */
    }
}

static void set_filter_type(live_chopper_t *inst, int type) {
    inst->filter_type = clamp_int(type, FILTER_LP12, FILTER_PEAK);
}

/* The cutoff glides there from wherever it is. */
static void set_filter_hz10(live_chopper_t *inst, int hz10) {
    inst->filter_hz10 = clamp_int(hz10, FILTER_HZ10_MIN, FILTER_HZ10_MAX);
    inst->filter_oct_target = log2f(inst->filter_hz10 / 10.0f);
}

/* Move's resonance (Sets 57-58): Q = 0.5 + 2 r / (1 - r) for r = 0 to 0.9,
 * so Resonance 0 is critically damped (Q 0.5) and 0.9 is Q 18.5. */
static void set_filter_res(live_chopper_t *inst, int res) {
    inst->filter_res = clamp_int(res, 0, FILTER_RES_MAX);
    float r = inst->filter_res / 1000.0f;
    inst->filter_k = 1.0f / (0.5f + 2.0f * r / (1.0f - r));
}

static void set_filter_peak(live_chopper_t *inst, int db10) {
    inst->filter_peak_db10 = clamp_int(db10, -FILTER_PEAK_DB10_MAX, FILTER_PEAK_DB10_MAX);
    inst->filter_peak_g = powf(10.0f, inst->filter_peak_db10 / 200.0f);
}

/* One SVF stage's coefficients for a given g = tan(pi * fc / rate). */
static void svf_stage(filter_coef_t *c, int s, float g, float k, float m0, float m1, float m2) {
    c->a1[s] = 1.0f / (1.0f + g * (g + k));
    c->a2[s] = g * c->a1[s];
    c->a3[s] = g * c->a2[s];
    c->m0[s] = m0;
    c->m1[s] = m1;
    c->m2[s] = m2;
}

/* Glide the cutoff one step and recompute the coefficients. The 24 dB types
 * add a second stage of damping 1 + k / 2 after the resonant one (Move's,
 * Set 57); Peak is a bell of fixed width whose gain at the cutoff is the
 * Peak gain, boost or cut alike. A low-pass type that has
 * reached the top is bypassed, with its state cleared for when it comes
 * back. Bounded: one tan per call. */
static void filter_update(live_chopper_t *inst) {
    filter_coef_t *c = &inst->filter_coef;
    float d = inst->filter_oct_target - inst->filter_oct;
    inst->filter_oct = fabsf(d) < 1e-4f ? inst->filter_oct_target : inst->filter_oct + d * FILTER_GLIDE;
    int type = inst->filter_type;
    if (type != FILTER_HP24 && type != FILTER_PEAK && inst->filter_hz10 == FILTER_HZ10_MAX &&
        inst->filter_oct == inst->filter_oct_target) {
        c->stages = 0;
        memset(&inst->filter, 0, sizeof inst->filter);
        memset(&inst->tail_filter, 0, sizeof inst->tail_filter);
        return;
    }
    float hz = exp2f(inst->filter_oct);
    if (hz > FILTER_NYQUIST_FRAC * MOVE_SAMPLE_RATE) hz = FILTER_NYQUIST_FRAC * MOVE_SAMPLE_RATE;
    float g = tanf((float)M_PI * hz / MOVE_SAMPLE_RATE);
    float k = inst->filter_k;
    if (type == FILTER_PEAK) {
        svf_stage(c, 0, g, FILTER_PEAK_K, 1.0f, FILTER_PEAK_K * (inst->filter_peak_g - 1.0f), 0.0f);
        c->stages = 1;
    } else if (type == FILTER_HP24) {
        float k2 = 1.0f + 0.5f * k;
        svf_stage(c, 0, g, k, 1.0f, -k, -1.0f);
        svf_stage(c, 1, g, k2, 1.0f, -k2, -1.0f);
        c->stages = 2;
    } else {
        float k2 = 1.0f + 0.5f * k;
        svf_stage(c, 0, g, k, 0.0f, 0.0f, 1.0f);
        svf_stage(c, 1, g, k2, 0.0f, 0.0f, 1.0f);
        c->stages = type == FILTER_LP24 ? 2 : 1;
    }
    if (c->stages < 2) {
        /* Clear the unused stage so a later 24 dB type starts it clean. */
        for (int ch = 0; ch < 2; ch++) {
            inst->filter.ic1[1][ch] = inst->filter.ic2[1][ch] = 0.0f;
            inst->tail_filter.ic1[1][ch] = inst->tail_filter.ic2[1][ch] = 0.0f;
        }
    }
}

static float svf_tick(const filter_coef_t *c, int s, float *ic1, float *ic2, float v0) {
    float v3 = v0 - *ic2;
    float v1 = c->a1[s] * *ic1 + c->a2[s] * v3;
    float v2 = *ic2 + c->a2[s] * *ic1 + c->a3[s] * v3;
    *ic1 = 2.0f * v1 - *ic1;
    *ic2 = 2.0f * v2 - *ic2;
    return c->m0[s] * v0 + c->m1[s] * v1 + c->m2[s] * v2;
}

/* Run one voice's frame through the filter (nothing when bypassed). */
static void filter_frame(const filter_coef_t *c, filter_state_t *f, float *l, float *r) {
    for (int s = 0; s < c->stages; s++) {
        *l = svf_tick(c, s, &f->ic1[s][0], &f->ic2[s][0], *l);
        *r = svf_tick(c, s, &f->ic1[s][1], &f->ic2[s][1], *r);
    }
}

/* Linear-interpolated stereo frame at a fractional source position. */
static void read_frame(const sample_buf_t *s, double pos, float *l, float *r) {
    int idx = (int)pos;
    float frac = (float)(pos - idx);
    int nxt = idx < s->frames - 1 ? idx + 1 : idx;
    const int16_t *d = s->data;
    *l = d[idx * 2] + (d[nxt * 2] - d[idx * 2]) * frac;
    *r = d[idx * 2 + 1] + (d[nxt * 2 + 1] - d[idx * 2 + 1]) * frac;
}

/* Loop's region, in source frames, as Move has it (Set 52): from Offset
 * of the way into the slice [start, end) to Length past that (at least
 * LOOP_MIN_S), both left fractional from the float knob values. Every
 * frame up to the end is read, so 300 ms loops 13231 frames (+12: 6616
 * output frames), and Offset 0.9 of 88200 starts at 79379.998, read
 * between frames. It may run past the slice's end (pad 16). */
static void loop_bounds(const live_chopper_t *inst, const sample_buf_t *s, int start, int end,
                        double *ls, double *le) {
    int span = end - start;
    if (span < 1) span = 1;
    double len = inst->fx_b > LOOP_MIN_S ? inst->fx_b : LOOP_MIN_S;
    *ls = start + (double)inst->fx_a * span;
    *le = *ls + len * s->sample_rate;
}

/* Loop's read: silent past the slice's end, from 2 frames before it (Set
 * 52 pad 16: Move drops the slice's last frame, and a read between its
 * last two). */
static void loop_frame(const sample_buf_t *s, double pos, int end, float *l, float *r) {
    if (pos > end - 2) {
        *l = *r = 0.0f;
        return;
    }
    read_frame(s, pos, l, r);
}

/* A grain's frame, under Move's fade at the slice's end (Set 52 pad 7,
 * to 3e-5): two parabolas over END_FADE_S of source time, 0 from the
 * slice's last frame on. Move's dry read fades the same way at 0 st
 * (dry_frame). */
static void grain_frame(const sample_buf_t *s, double pos, int end, float *l, float *r) {
    double u = (end - 1 - pos) / (END_FADE_S * s->sample_rate);
    if (u <= 0.0) {
        *l = *r = 0.0f;
        return;
    }
    read_frame(s, pos, l, r);
    if (u < 1.0) {
        float g = (float)(u < 0.5 ? 2.0 * u * u : 1.0 - 2.0 * (1.0 - u) * (1.0 - u));
        *l *= g;
        *r *= g;
    }
}

/* A dry read under Move's fade at the slice's end (Sets 55, 56): grain_frame's
 * two parabolas, from 441 output frames before the end at any pitch,
 * falling as if over 441 x r of them (r the pitch ratio): u = tau / (441 r)
 * + 1 - 1 / r, tau the output frames left to the slice's last frame. So
 * transposed up the voice stops partway down (at +12 halfway), down it
 * reaches 0 441 (1 - r) frames early; at 0 st it is 441 frames to 0 on the
 * last frame. Fits Move from -24 to +36 st. */
static void dry_frame(const sample_buf_t *s, double pos, int end, double r, float *l, float *rt) {
    double step = r * s->sample_rate / MOVE_SAMPLE_RATE;
    double u = (end - 1 - pos) / (step * END_FADE_DRY * r) + 1.0 - 1.0 / r;
    if (u <= 0.0) {
        *l = *rt = 0.0f;
        return;
    }
    read_frame(s, pos, l, rt);
    if (u < 1.0) {
        float g = (float)(u < 0.5 ? 2.0 * u * u : 1.0 - 2.0 * (1.0 - u) * (1.0 - u));
        *l *= g;
        *rt *= g;
    }
}

/* One frame of a voice, the playing one or the choke tail: read the slice
 * [start, end) at *pos (through Stretch's grains or Loop's wrap), then the
 * 8-Bit crush, the effect and the filter, and advance *pos. t: output
 * frames since the voice started. Bounded: two reads and one sinf. */
static void voice_frame(live_chopper_t *inst, const sample_buf_t *s, double step, double *pos,
                        int start, int end, int t, crush_state_t *c, fx_state_t *x,
                        filter_state_t *f, float *l, float *r) {
    int stretch = inst->effect == FX_STRETCH && inst->fx_a > 1.0f;
    int loop = inst->effect == FX_LOOP;
    float grain_f = 0.0f;
    int grain = 0;
    double ls = 0.0, le = 0.0;
    if (stretch) {
        /* Move's grains (Sets 52, 54): back to back, each floor(Grain x
         * 44100 x pitch) source frames long, so ceil of that / pitch output
         * frames (floor(Grain x 44100) at pitch 1); read at the pitch from
         * the playhead, with linear fades over its first and last
         * GRAIN_FADE_S of source that reach 0 at both ends; the fade out
         * counts from the unfloored length (5 ms is 220.5). The voice's
         * first grain starts at full level. */
        grain_f = inst->fx_b * (float)MOVE_SAMPLE_RATE;
        double src_len = floor((double)grain_f * step);
        grain = (int)ceil(src_len / step - 1e-9);
        if (grain < 2) grain = 2;
        if (!x->grain_on) {
            /* The voice's start, or a stretch beginning mid-voice: a grain
             * at the read, at full level. */
            x->grain_on = 1;
            x->grain_full = 1;
            x->grain_age = 0;
            x->grain_pos = *pos;
        } else if (x->grain_age >= grain) {
            /* A shorter grain turned in mid-grain: the next one now. */
            *pos += grain * step / inst->fx_a;
            x->grain_full = 0;
            x->grain_age = 0;
            x->grain_pos = *pos;
        }
        const float fade = GRAIN_FADE_S * (float)MOVE_SAMPLE_RATE;
        float into = (float)(x->grain_age * step);     /* source frames into the grain */
        float w = ((float)(grain_f * step) - 1.0f - into) / fade;
        if (!x->grain_full) {
            float in = into / fade;
            if (in < w) w = in;
        }
        if (w > 1.0f) w = 1.0f;
        if (w < 0.0f) w = 0.0f;
        grain_frame(s, x->grain_pos, end, l, r);
        *l *= w;
        *r *= w;
    } else {
        if (x->grain_on) {
            /* A stretch ending mid-voice: play on from the grain's read. */
            *pos = x->grain_pos;
            x->grain_on = 0;
        }
        if (loop) {
            loop_bounds(inst, s, start, end, &ls, &le);
            loop_frame(s, *pos, end, l, r);
            if (x->loop_xf >= 0.0) {
                /* The read from before the wrap fades out as this one fades in. */
                float a = (float)(x->loop_xf / (LOOP_XF_S * s->sample_rate));
                if (a > 1.0f) a = 1.0f;
                float ol, or_;
                loop_frame(s, x->loop_old, end, &ol, &or_);
                *l = *l * a + ol * (1.0f - a);
                *r = *r * a + or_ * (1.0f - a);
            }
        } else {
            dry_frame(s, *pos, end, inst->pitch_ratio, l, r);
        }
    }
    crush_frame(inst, c, t, l, r);
    fx_frame(inst, x, t, l, r);
    filter_frame(&inst->filter_coef, f, l, r);

    if (stretch) {
        x->grain_pos += step;
        if (++x->grain_age >= grain) {
            /* The next grain, from the playhead a grain on at 1/Factor. */
            *pos += grain * step / inst->fx_a;
            x->grain_full = 0;
            x->grain_age = 0;
            x->grain_pos = *pos;
        }
    } else if (loop) {
        if (x->loop_xf >= 0.0) {
            x->loop_old += step;
            x->loop_xf += step;
            if (x->loop_xf >= LOOP_XF_S * s->sample_rate) x->loop_xf = -1.0;
        }
        if (*pos + step > le) {
            /* Move's wrap, once the last frame within the end is read:
             * back to the loop's start, the fraction dropped, while the
             * old read plays on past the end and fades out. */
            x->loop_old = *pos + step;
            x->loop_xf = 0.0;
            *pos = ls;
        } else {
            *pos += step;
        }
    } else {
        *pos += step * fx_rate(inst, x, t);
    }
}

/* Hand the playing voice to the tail so it fades instead of clicking. */
static void fade_out_voice(live_chopper_t *inst) {
    inst->tail_active = 1;
    inst->tail_pos = inst->play_pos;
    inst->tail_start = inst->play_start;
    inst->tail_end = inst->play_end;
    inst->tail_gain = env_gain(inst);
    inst->tail_left = DECLICK_FRAMES;
    inst->tail_crush = inst->crush;
    inst->tail_fx = inst->fx;
    inst->tail_env_pos = inst->env_pos;
    inst->tail_filter = inst->filter;
}

/* Start a slice from its beginning. Cuts off whatever was playing. */
static void play_slice(live_chopper_t *inst, int idx, int note) {
    sample_buf_t *s = inst->current;
    if (!s || idx < 0 || idx >= inst->slice_count) return;
    if (inst->playing) fade_out_voice(inst);
    inst->play_pos = inst->slice_start[idx];
    inst->play_start = inst->slice_start[idx];
    inst->play_end = inst->slice_end[idx];
    inst->env_pos = 0;
    inst->env_clock = 0.0;
    inst->gate_note = note;
    inst->release_pos = -1;
    memset(&inst->crush, 0, sizeof inst->crush);
    inst->crush.phase = -1.0;               /* hold the slice's first frame */
    uint32_t rng = inst->fx.rng;
    memset(&inst->fx, 0, sizeof inst->fx);
    inst->fx.rng = rng ? rng : 22222u;
    inst->fx.loop_xf = -1.0;
    memset(&inst->filter, 0, sizeof inst->filter);
    start_sub(inst);
    inst->playing_slice = idx;
    inst->selected_slice = idx;
    inst->playing = 1;
}

/* Push a step onto a stack, dropping the oldest when full. Bounded: at
 * worst one shift of the stack. */
static void push_step(undo_step_t *stack, int *depth, const undo_step_t *u) {
    if (*depth == UNDO_DEPTH) {
        memmove(&stack[0], &stack[1], sizeof(undo_step_t) * (UNDO_DEPTH - 1));
        (*depth)--;
    }
    stack[(*depth)++] = *u;
}

/* Record a new chop or delete. A new edit ends the redo chain; moving a
 * chop point is not an edit here. */
static void push_undo(live_chopper_t *inst, int kind, int id, int pos, int first, int trim) {
    undo_step_t u = { kind, id, pos, first, trim };
    push_step(inst->undo_stack, &inst->undo_depth, &u);
    inst->redo_depth = 0;
}

static void clamp_selected(live_chopper_t *inst) {
    if (inst->selected_slice >= inst->slice_count) inst->selected_slice = inst->slice_count - 1;
}

/* The slice whose start is chop point id, or -1. */
static int find_point(const live_chopper_t *inst, int id) {
    for (int i = 1; i < inst->slice_count; i++) {
        if (inst->slice_id[i] == id) return i;
    }
    return -1;
}

/* Remove the chop point at the start of slice i (1 or more): slice i
 * merges into the one before it. Returns where the point was. Bounded: at
 * most MAX_SLICES moves. */
static int remove_point(live_chopper_t *inst, int i) {
    int pos = inst->slice_start[i];
    inst->slice_end[i - 1] = inst->slice_end[i];
    for (int k = i; k < inst->slice_count - 1; k++) {
        inst->slice_start[k] = inst->slice_start[k + 1];
        inst->slice_end[k] = inst->slice_end[k + 1];
        inst->slice_id[k] = inst->slice_id[k + 1];
    }
    inst->slice_count--;
    return pos;
}

/* Remove slice 0: its audio is trimmed off and the chop point after it
 * becomes the sample's start. Returns the old start. */
static int remove_first(live_chopper_t *inst) {
    int trim = inst->slice_start[0];
    for (int k = 0; k < inst->slice_count - 1; k++) {
        inst->slice_start[k] = inst->slice_start[k + 1];
        inst->slice_end[k] = inst->slice_end[k + 1];
        inst->slice_id[k] = inst->slice_id[k + 1];
    }
    inst->slice_id[0] = 0;
    inst->slice_count--;
    return trim;
}

/* Put chop point id back at pos, splitting the slice that holds it. Chop
 * points moved since may leave pos outside the sample or too near a
 * neighbour: it is moved in until both slices are MIN_SLICE_FRAMES long.
 * Returns 0 when there is no room (or no free pad). */
static int insert_point(live_chopper_t *inst, int pos, int id) {
    int n = inst->slice_count;
    if (n >= MAX_SLICES) return 0;
    if (pos < inst->slice_start[0]) pos = inst->slice_start[0];
    if (pos >= inst->slice_end[n - 1]) pos = inst->slice_end[n - 1] - 1;
    int j = 0;
    while (j < n - 1 && pos >= inst->slice_end[j]) j++;
    int lo = inst->slice_start[j] + MIN_SLICE_FRAMES, hi = inst->slice_end[j] - MIN_SLICE_FRAMES;
    if (lo > hi) return 0;
    if (pos < lo) pos = lo;
    if (pos > hi) pos = hi;
    for (int k = n; k > j + 1; k--) {
        inst->slice_start[k] = inst->slice_start[k - 1];
        inst->slice_end[k] = inst->slice_end[k - 1];
        inst->slice_id[k] = inst->slice_id[k - 1];
    }
    inst->slice_start[j + 1] = pos;
    inst->slice_end[j + 1] = inst->slice_end[j];
    inst->slice_end[j] = pos;
    inst->slice_id[j + 1] = id;
    inst->slice_count++;
    return 1;
}

/* Put a deleted Pad 1 back: the sample starts at trim again and the
 * current start becomes chop point id. If Pad 1's start has been moved
 * down since, trim moves down with it, to keep the new Pad 1 at least
 * MIN_SLICE_FRAMES long. Returns 0 when there is no room. */
static int insert_first(live_chopper_t *inst, int trim, int id) {
    int n = inst->slice_count, s0 = inst->slice_start[0];
    if (n >= MAX_SLICES || s0 < MIN_SLICE_FRAMES) return 0;
    if (trim > s0 - MIN_SLICE_FRAMES) trim = s0 - MIN_SLICE_FRAMES;
    for (int k = n; k > 0; k--) {
        inst->slice_start[k] = inst->slice_start[k - 1];
        inst->slice_end[k] = inst->slice_end[k - 1];
        inst->slice_id[k] = inst->slice_id[k - 1];
    }
    inst->slice_start[0] = trim;
    inst->slice_end[0] = s0;
    inst->slice_id[0] = 0;
    inst->slice_id[1] = id;
    inst->slice_count++;
    return 1;
}

/* Do a step's edit again (redo), or take it back (undo). Returns 0 when
 * it can't be done. Bounded: one search and one shift of the slices. */
static int apply_step(live_chopper_t *inst, undo_step_t *u, int undo) {
    int add = (u->kind == STEP_ADDED) != undo;     /* put the point (back) in */
    if (add) {
        return u->first ? insert_first(inst, u->trim, u->id) : insert_point(inst, u->pos, u->id);
    }
    int i = find_point(inst, u->id);
    if (i < 1) return 0;
    if (u->first) {
        if (i != 1) return 0;
        u->trim = remove_first(inst);
    } else {
        u->pos = remove_point(inst, i);
    }
    return 1;
}

/* After the slice list changes under a playing voice, keep playing in
 * whichever slice now holds the playhead. */
static void relocate_playhead(live_chopper_t *inst) {
    if (!inst->playing) return;
    int pos = (int)inst->play_pos;
    for (int i = 0; i < inst->slice_count; i++) {
        if (pos >= inst->slice_start[i] && pos < inst->slice_end[i]) {
            inst->playing_slice = i;
            inst->play_start = inst->slice_start[i];
            inst->play_end = inst->slice_end[i];
            return;
        }
    }
    /* The playhead's audio was removed (Pad 1 deleted): fade it out. */
    fade_out_voice(inst);
    inst->playing = 0;
    inst->playing_slice = -1;
}

/* Split the playing slice at the playhead. The new slice goes right after
 * it, later slices move up one pad, and playback continues into the new
 * slice. Bounded: at most MAX_SLICES moves. */
static void chop_at_playhead(live_chopper_t *inst) {
    int p = inst->playing_slice;
    if (!inst->playing || p < 0 || inst->slice_count >= MAX_SLICES) return;

    int t = (int)inst->play_pos;
    if (t - inst->slice_start[p] < MIN_SLICE_FRAMES ||
        inst->slice_end[p] - t < MIN_SLICE_FRAMES) return;

    int id = ++inst->next_id;
    push_undo(inst, STEP_ADDED, id, t, 0, 0);

    for (int i = inst->slice_count; i > p + 1; i--) {
        inst->slice_start[i] = inst->slice_start[i - 1];
        inst->slice_end[i] = inst->slice_end[i - 1];
        inst->slice_id[i] = inst->slice_id[i - 1];
    }
    inst->slice_start[p + 1] = t;
    inst->slice_end[p + 1] = inst->slice_end[p];
    inst->slice_end[p] = t;
    inst->slice_id[p + 1] = id;
    inst->slice_count++;
    inst->chop_count++;

    /* Same position, same end: the playhead's slice now starts here. */
    inst->playing_slice = p + 1;
    inst->play_start = t;
    inst->selected_slice = p + 1;
}

/* Move a slice's start (side 0) or end (side 1) by delta source frames.
 * Interior chop points are shared with the neighbor, so they are clamped
 * to keep both slices at least MIN_SLICE_FRAMES long. Undo and redo
 * leave it alone (undo_step_t). */
static void nudge_marker(live_chopper_t *inst, int idx, int side, int delta) {
    sample_buf_t *s = inst->current;
    if (!s || idx < 0 || idx >= inst->slice_count || delta == 0) return;
    int last = inst->slice_count - 1;

    if (side == 0 && idx == 0) {
        int pos = inst->slice_start[0] + delta;
        int hi = inst->slice_end[0] - MIN_SLICE_FRAMES;
        if (pos > hi) pos = hi;
        if (pos < 0) pos = 0;
        inst->slice_start[0] = pos;
    } else if (side == 1 && idx == last) {
        int pos = inst->slice_end[last] + delta;
        int lo = inst->slice_start[last] + MIN_SLICE_FRAMES;
        if (pos < lo) pos = lo;
        if (pos > s->frames) pos = s->frames;
        inst->slice_end[last] = pos;
    } else {
        /* Chop point k sits between slice k-1 and slice k. */
        int k = side == 0 ? idx : idx + 1;
        int pos = inst->slice_start[k] + delta;
        int lo = inst->slice_start[k - 1] + MIN_SLICE_FRAMES;
        int hi = inst->slice_end[k] - MIN_SLICE_FRAMES;
        if (pos < lo) pos = lo;
        if (pos > hi) pos = hi;
        inst->slice_start[k] = pos;
        inst->slice_end[k - 1] = pos;
    }

    if (inst->playing && inst->playing_slice >= 0) {
        inst->play_start = inst->slice_start[inst->playing_slice];
        inst->play_end = inst->slice_end[inst->playing_slice];
    }
}

/* Parse a decimal int at *p and advance past it. RT-safe: no locale. */
static int parse_int(const char **p) {
    const char *c = *p;
    int sign = 1, v = 0;
    while (*c == ' ') c++;
    if (*c == '-') { sign = -1; c++; }
    while (*c >= '0' && *c <= '9') { v = v * 10 + (*c - '0'); c++; }
    *p = c;
    return sign * v;
}

/* Fill buf with cols two-hex-digit peaks covering source frames [a, b).
 * Bounded: each column reads at most ~32 peak entries or 128 frames. */
static int render_wave(live_chopper_t *inst, int a, int b, int cols, char *buf, int buf_len) {
    sample_buf_t *s = inst->current;
    static const char hex[] = "0123456789abcdef";
    if (!s || cols <= 0 || cols > WAVE_MAX_COLS || buf_len < cols * 2 + 1) return -1;
    if (a < 0) a = 0;
    if (b > s->frames) b = s->frames;
    if (b <= a) b = a + 1;

    double span = (double)(b - a) / cols;
    for (int c = 0; c < cols; c++) {
        int f0 = a + (int)(span * c);
        int f1 = a + (int)(span * (c + 1));
        if (f1 <= f0) f1 = f0 + 1;
        if (f0 >= s->frames) f0 = s->frames - 1;
        if (f1 > s->frames) f1 = s->frames;
        int n = f1 - f0;
        uint8_t m = 0;

        int level = -1;
        for (int l = PEAK_LEVELS - 1; l >= 0; l--) {
            if (PEAK_BLOCK[l] * 2 <= n) { level = l; break; }
        }
        if (level < 0) {
            for (int i = f0; i < f1; i++) {
                uint8_t v = frame_peak(s->data, i);
                if (v > m) m = v;
            }
        } else {
            int bs = PEAK_BLOCK[level];
            int b0 = f0 / bs, b1 = (f1 + bs - 1) / bs;
            if (b1 > s->peak_len[level]) b1 = s->peak_len[level];
            for (int i = b0; i < b1; i++) {
                if (s->peaks[level][i] > m) m = s->peaks[level][i];
            }
        }
        buf[c * 2] = hex[m >> 4];
        buf[c * 2 + 1] = hex[m & 15];
    }
    buf[cols * 2] = '\0';
    return cols * 2;
}

/* Take back the last chop (remove its chop point) or delete (put the
 * point back), leaving every chop point moved since where it is. If
 * something is playing, it carries on in whichever slice holds the
 * playhead. A step that no longer fits (moved chop points left no room
 * for it) is dropped. */
static void undo_last_chop(live_chopper_t *inst) {
    if (inst->undo_depth <= 0) return;
    undo_step_t u = inst->undo_stack[--inst->undo_depth];
    if (!apply_step(inst, &u, 1)) return;
    push_step(inst->redo_stack, &inst->redo_depth, &u);
    clamp_selected(inst);
    inst->undo_count++;
    relocate_playhead(inst);
}

/* Do the last undone chop or delete again. */
static void redo_last_undo(live_chopper_t *inst) {
    if (inst->redo_depth <= 0) return;
    undo_step_t u = inst->redo_stack[--inst->redo_depth];
    if (!apply_step(inst, &u, 0)) return;
    push_step(inst->undo_stack, &inst->undo_depth, &u);
    clamp_selected(inst);
    inst->redo_count++;
    relocate_playhead(inst);
}

/* Merge slice idx into the previous one, removing the chop point between
 * them. Pad 1 has no previous slice, so deleting it trims its audio off
 * the start and Pad 2 becomes Pad 1. Later slices move down one pad. */
static void delete_slice(live_chopper_t *inst, int idx) {
    if (!inst->current || inst->slice_count < 2 || idx < 0 || idx >= inst->slice_count) return;
    if (idx > 0) {
        push_undo(inst, STEP_REMOVED, inst->slice_id[idx], inst->slice_start[idx], 0, 0);
        remove_point(inst, idx);
    } else {
        push_undo(inst, STEP_REMOVED, inst->slice_id[1], inst->slice_start[1], 1, inst->slice_start[0]);
        remove_first(inst);
    }
    inst->delete_count++;
    inst->selected_slice = idx == 0 ? 0 : idx - 1;
    relocate_playhead(inst);
}

/* ============================================================================
 * Plugin API
 * ============================================================================ */

static void *create_instance(const char *module_dir, const char *json_defaults) {
    (void)module_dir;
    (void)json_defaults;
    live_chopper_t *inst = (live_chopper_t *)calloc(1, sizeof(live_chopper_t));
    if (!inst) return NULL;
    atomic_init(&inst->req_seq, 0);
    atomic_init(&inst->incoming, NULL);
    atomic_init(&inst->retired, NULL);
    atomic_init(&inst->load_state, LOAD_NONE);
    atomic_init(&inst->worker_quit, 0);
    atomic_init(&inst->export_req_seq, 0);
    atomic_init(&inst->export_done_seq, 0);
    atomic_init(&inst->export_written, 0);
    atomic_init(&inst->conv_req_seq, 0);
    atomic_init(&inst->conv_done_seq, 0);
    atomic_init(&inst->conv_status, CONV_FAILED);
    inst->playing_slice = -1;
    inst->gate_note = -1;
    inst->release_pos = -1;
    inst->attack_us = ATTACK_MIN_US;
    inst->attack_frames = us_to_frames(ATTACK_MIN_US);
    inst->hold_us = HOLD_FULL;
    inst->hold_frames = HOLD_FULL;
    inst->decay_us = DEFAULT_DECAY_US;
    inst->decay_frames = us_to_frames(DEFAULT_DECAY_US);
    set_transpose(inst, 0);
    set_gain(inst, 0);
    inst->gain_cur = inst->gain_target;
    set_filter_type(inst, FILTER_LP24);
    set_filter_hz10(inst, FILTER_HZ10_MAX);
    set_filter_res(inst, 0);
    set_filter_peak(inst, 0);
    inst->filter_oct = inst->filter_oct_target;
    set_crush_decay(inst, CRUSH_DECAY_OFF);
    set_effect(inst, FX_STRETCH);
    inst->fx.rng = 22222u;
    if (pthread_create(&inst->worker, NULL, worker_main, inst) == 0) {
        inst->worker_started = 1;
    }
    return inst;
}

static void destroy_instance(void *instance) {
    live_chopper_t *inst = (live_chopper_t *)instance;
    if (!inst) return;
    if (inst->worker_started) {
        atomic_store(&inst->worker_quit, 1);
        pthread_join(inst->worker, NULL);
    }
    free_sample(inst->current);
    free_sample(atomic_load(&inst->incoming));
    free_sample(atomic_load(&inst->retired));
    free(inst);
}

static void on_midi(void *instance, const uint8_t *msg, int len, int source) {
    live_chopper_t *inst = (live_chopper_t *)instance;
    (void)source;
    if (!inst || len < 3) return;

    uint8_t type = msg[0] & 0xF0;
    uint8_t note = msg[1];
    uint8_t vel = msg[2];

    if (!inst->current) return;
    if (type == 0x80 || (type == 0x90 && vel == 0)) {
        /* Letting go of the pad that started the voice ends the gate. A
         * chop keeps the voice, so the original pad still holds it. */
        if (note == inst->gate_note) {
            inst->gate_note = -1;
            if (inst->gated) release_voice(inst);
        }
        return;
    }
    if (type != 0x90) return;

    int pad = note_to_pad(note);
    if (pad < 0) return;
    if (pad < inst->slice_count) {
        play_slice(inst, pad, note);
    } else if (pad == inst->slice_count) {
        chop_at_playhead(inst);
    }
}

static void set_param(void *instance, const char *key, const char *val) {
    live_chopper_t *inst = (live_chopper_t *)instance;
    if (!inst || !key || !val) return;

    if (strcmp(key, "delete") == 0) {
        const char *p = val;
        delete_slice(inst, parse_int(&p));
        return;
    }
    if (strcmp(key, "undo") == 0) {
        undo_last_chop(inst);
        return;
    }
    if (strcmp(key, "redo") == 0) {
        redo_last_undo(inst);
        return;
    }
    if (strcmp(key, "nudge") == 0) {
        /* "<slice> <side> <delta>" */
        const char *p = val;
        int idx = parse_int(&p);
        int side = parse_int(&p);
        int delta = parse_int(&p);
        nudge_marker(inst, idx, side, delta);
        return;
    }
    if (strcmp(key, "attack_us") == 0) {
        const char *p = val;
        inst->attack_us = clamp_us(parse_int(&p));
        inst->attack_frames = us_to_frames(inst->attack_us);
        return;
    }
    if (strcmp(key, "hold_us") == 0) {
        const char *p = val;
        int us = parse_int(&p);
        if (us < 0) {
            inst->hold_us = HOLD_FULL;
            inst->hold_frames = HOLD_FULL;
        } else {
            inst->hold_us = clamp_us(us);
            inst->hold_frames = us_to_frames(inst->hold_us);
        }
        return;
    }
    if (strcmp(key, "decay_us") == 0) {
        const char *p = val;
        inst->decay_us = clamp_us(parse_int(&p));
        inst->decay_frames = us_to_frames(inst->decay_us);
        return;
    }
    if (strcmp(key, "ui_state") == 0) {
        strncpy(inst->ui_state, val, UI_STATE_MAX_LEN - 1);
        inst->ui_state[UI_STATE_MAX_LEN - 1] = '\0';
        return;
    }
    if (strcmp(key, "stop") == 0) {
        if (inst->playing) fade_out_voice(inst);
        fade_out_sub(inst);
        inst->playing = 0;
        inst->playing_slice = -1;
        inst->gate_note = -1;
        return;
    }
    if (strcmp(key, "gate") == 0) {
        int on = val[0] == '1';
        /* Switched to gated after the pad was let go: release now, from
         * the level the voice has (read before the mode changes, or a
         * one-shot voice would jump to the peak first). */
        if (on && inst->gate_note < 0) release_voice(inst);
        inst->gated = on;
        return;
    }
    if (strcmp(key, "transpose") == 0) {
        const char *p = val;
        set_transpose(inst, parse_int(&p));
        return;
    }
    if (strcmp(key, "detune") == 0) {
        const char *p = val;
        set_detune(inst, parse_int(&p));
        return;
    }
    if (strcmp(key, "select") == 0) {
        const char *p = val;
        int idx = parse_int(&p);
        if (idx >= 0 && idx < inst->slice_count) inst->selected_slice = idx;
        return;
    }
    if (strcmp(key, "export_slices") == 0) {
        /* "<path prefix>": the worker writes "<prefix> 01.wav", ... */
        if (!inst->current) return;
        memcpy(inst->export_src, inst->current->path, PATH_MAX_LEN);
        strncpy(inst->export_prefix, val, PATH_MAX_LEN - 1);
        inst->export_prefix[PATH_MAX_LEN - 1] = '\0';
        memcpy(inst->export_start, inst->slice_start, sizeof(inst->export_start));
        memcpy(inst->export_end, inst->slice_end, sizeof(inst->export_end));
        inst->export_count = inst->slice_count;
        inst->export_gain = inst->gain_target;
        atomic_fetch_add_explicit(&inst->export_req_seq, 1, memory_order_release);
        return;
    }
    if (strcmp(key, "convert_channels") == 0) {
        /* "mono" | "left" | "right": the worker rewrites the file as 1 channel */
        if (!inst->current) return;
        int mode = strcmp(val, "left") == 0 ? CONV_LEFT : strcmp(val, "right") == 0 ? CONV_RIGHT :
                   strcmp(val, "mono") == 0 ? CONV_MONO_MIX : -1;
        if (mode < 0) return;
        memcpy(inst->conv_src, inst->current->path, PATH_MAX_LEN);
        inst->conv_mode = mode;
        atomic_fetch_add_explicit(&inst->conv_req_seq, 1, memory_order_release);
        return;
    }
    if (strcmp(key, "gain_db10") == 0) {
        const char *p = val;
        set_gain(inst, parse_int(&p));
        return;
    }
    if (strcmp(key, "level_ref") == 0) {
        inst->level_dry = strcmp(val, "dry") == 0;
        return;
    }
    if (strcmp(key, "crush_hz") == 0) {
        set_crush(inst, strtof(val, NULL));
        return;
    }
    if (strcmp(key, "crush_decay") == 0) {
        set_crush_decay(inst, strtof(val, NULL));
        return;
    }
    if (strcmp(key, "effect") == 0) {
        const char *p = val;
        set_effect(inst, parse_int(&p));
        return;
    }
    if (strcmp(key, "fx") == 0) {
        char *end;
        float a = strtof(val, &end);
        set_fx(inst, a, strtof(end, NULL));
        return;
    }
    if (strcmp(key, "filter_type") == 0) {
        const char *p = val;
        set_filter_type(inst, parse_int(&p));
        return;
    }
    if (strcmp(key, "filter_hz10") == 0) {
        const char *p = val;
        set_filter_hz10(inst, parse_int(&p));
        return;
    }
    if (strcmp(key, "filter_res") == 0) {
        const char *p = val;
        set_filter_res(inst, parse_int(&p));
        return;
    }
    if (strcmp(key, "filter_peak_db10") == 0) {
        const char *p = val;
        set_filter_peak(inst, parse_int(&p));
        return;
    }
    if (strcmp(key, "file_path") == 0) {
        strncpy(inst->req_path, val, PATH_MAX_LEN - 1);
        inst->req_path[PATH_MAX_LEN - 1] = '\0';
        atomic_store(&inst->load_state, LOAD_BUSY);
        atomic_fetch_add_explicit(&inst->req_seq, 1, memory_order_release);
    }
}

static int get_param(void *instance, const char *key, char *buf, int buf_len) {
    live_chopper_t *inst = (live_chopper_t *)instance;
    if (!inst || !key || !buf || buf_len <= 0) return -1;

    if (strcmp(key, "file_path") == 0) {
        return snprintf(buf, (size_t)buf_len, "%s", inst->req_path);
    }
    if (strcmp(key, "channels") == 0) {
        if (!inst->current) return -1;
        return snprintf(buf, (size_t)buf_len, "%d", inst->current->channels);
    }
    if (strcmp(key, "convert_result") == 0) {
        /* "<requested seq> <finished seq> <status>" */
        return snprintf(buf, (size_t)buf_len, "%u %u %d",
                        atomic_load(&inst->conv_req_seq), atomic_load(&inst->conv_done_seq),
                        atomic_load(&inst->conv_status));
    }
    if (strcmp(key, "normalize_gain") == 0) {
        /* Gain (tenths of a dB) that puts the peak at 0 dBFS, or "silent" */
        if (!inst->current) return -1;
        if (inst->current->norm_gain_db10 == NORM_GAIN_SILENT) return snprintf(buf, (size_t)buf_len, "silent");
        return snprintf(buf, (size_t)buf_len, "%d", inst->current->norm_gain_db10);
    }
    if (strcmp(key, "status") == 0) {
        /* "<state> <frames> <rate> <playing> <pos>"
         * state: loading | ready | error | none */
        int ls = atomic_load(&inst->load_state);
        sample_buf_t *s = inst->current;
        const char *state = "none";
        sample_buf_t *in = atomic_load(&inst->incoming);
        /* A converted copy swapped in under the slices is not a load. */
        if (ls == LOAD_BUSY || (in && adopt_kind(inst, in) == ADOPT_LOAD)) state = "loading";
        else if (ls == LOAD_FAILED) state = "error";
        else if (s) state = "ready";
        return snprintf(buf, (size_t)buf_len, "%s %d %d %d %d", state,
                        s ? s->frames : 0, s ? s->sample_rate : 0,
                        inst->playing, (int)inst->play_pos);
    }
    if (strcmp(key, "slices") == 0) {
        /* "<chop_count> <undo_count> <delete_count> <undo_depth> <redo_count>
         *  <redo_depth> <playing_slice> <selected_slice> <count> <start0> <end0> ..." */
        int n = snprintf(buf, (size_t)buf_len, "%u %u %u %d %u %d %d %d %d",
                         inst->chop_count, inst->undo_count, inst->delete_count, inst->undo_depth,
                         inst->redo_count, inst->redo_depth,
                         inst->playing ? inst->playing_slice : -1,
                         inst->selected_slice, inst->slice_count);
        for (int i = 0; i < inst->slice_count && n > 0 && n < buf_len; i++) {
            n += snprintf(buf + n, (size_t)(buf_len - n), " %d %d",
                          inst->slice_start[i], inst->slice_end[i]);
        }
        return n;
    }
    if (strcmp(key, "settings") == 0) {
        /* "<attack_us> <hold_us, -1 = full> <decay_us> <transpose> <gated> <detune>
         *  <gain_db10> <crush_hz> <filter_type> <filter_hz10> <filter_res>
         *  <filter_peak_db10> <effect> <fx_a> <fx_b> <crush_decay>" */
        return snprintf(buf, (size_t)buf_len, "%d %d %d %d %d %d %d %d %d %d %d %d %d %.9g %.9g %.9g",
                        inst->attack_us, inst->hold_us, inst->decay_us, inst->transpose, inst->gated,
                        inst->detune, inst->gain_db10, (int)lrintf(inst->crush_hz), inst->filter_type,
                        inst->filter_hz10, inst->filter_res, inst->filter_peak_db10,
                        inst->effect, inst->fx_a, inst->fx_b, inst->crush_decay);
    }
    if (strncmp(key, "wave ", 5) == 0) {
        /* "wave <start> <end> <cols>" -> cols * 2 hex digits */
        const char *p = key + 5;
        int a = parse_int(&p);
        int b = parse_int(&p);
        int cols = parse_int(&p);
        return render_wave(inst, a, b, cols, buf, buf_len);
    }
    if (strcmp(key, "ui_state") == 0) {
        return snprintf(buf, (size_t)buf_len, "%s", inst->ui_state);
    }
    if (strcmp(key, "export_result") == 0) {
        /* "<requested seq> <finished seq> <slices written by the last finished>" */
        return snprintf(buf, (size_t)buf_len, "%u %u %d",
                        atomic_load(&inst->export_req_seq), atomic_load(&inst->export_done_seq),
                        atomic_load(&inst->export_written));
    }
    if (strcmp(key, "error") == 0) {
        if (atomic_load(&inst->load_state) != LOAD_FAILED) return snprintf(buf, (size_t)buf_len, "%s", "");
        return snprintf(buf, (size_t)buf_len, "%s", inst->load_error);
    }
    return -1;
}

static int get_error(void *instance, char *buf, int buf_len) {
    live_chopper_t *inst = (live_chopper_t *)instance;
    if (!inst || atomic_load(&inst->load_state) != LOAD_FAILED) return 0;
    return snprintf(buf, (size_t)buf_len, "%s", inst->load_error);
}

static void render_block(void *instance, int16_t *out, int frames) {
    live_chopper_t *inst = (live_chopper_t *)instance;
    memset(out, 0, (size_t)frames * 2 * sizeof(int16_t));
    if (!inst) return;

    adopt_incoming(inst);

    sample_buf_t *s = inst->current;
    /* Gain ramps linearly to its target across the block; the level
     * scales both ends. */
    float level = inst->level_dry ? (float)(1.0 / attack_end_level(attack_f(inst), 1.0)) : PEAK_LEVEL;
    float g0 = inst->gain_cur * level, g1 = inst->gain_target * level;
    inst->gain_cur = inst->gain_target;
    /* Sub Osc's tone stops when the effect does. */
    if (inst->effect != FX_SUB_OSC) fade_out_sub(inst);
    if (!s || (!inst->playing && !inst->tail_active && !inst->sub.on && !inst->sub_tail.on)) {
        /* Nothing to hear the cutoff glide: the next note starts on it. */
        inst->filter_oct = inst->filter_oct_target;
        return;
    }

    double step = (double)s->sample_rate / (double)MOVE_SAMPLE_RATE * inst->pitch_ratio;
    for (int i = 0; i < frames; i++) {
        float l = 0.0f, r = 0.0f, vl, vr;
        if (i % FILTER_COEF_FRAMES == 0) filter_update(inst);

        if (inst->playing) {
            /* A loop may run past the slice's end into silence (Set 52). */
            if (((int)inst->play_pos >= inst->play_end && inst->effect != FX_LOOP) || env_finished(inst)) {
                inst->playing = 0;
                inst->playing_slice = -1;
            } else {
                float g = env_gain(inst);
                voice_frame(inst, s, step, &inst->play_pos, inst->play_start, inst->play_end,
                            inst->env_pos, &inst->crush, &inst->fx, &inst->filter, &vl, &vr);
                l += vl * g;
                r += vr * g;
                inst->env_pos++;
                inst->env_clock += inst->pitch_ratio;
                /* Gate's release runs in output time: it doesn't follow
                 * the pitch (Set 47 pad 7). */
                if (inst->release_pos >= 0) inst->release_pos++;
            }
        }

        if (inst->tail_active) {
            if ((int)inst->tail_pos >= inst->tail_end || inst->tail_left <= 0) {
                inst->tail_active = 0;
            } else {
                float g = inst->tail_gain * (float)inst->tail_left / (float)DECLICK_FRAMES;
                voice_frame(inst, s, step, &inst->tail_pos, inst->tail_start, inst->tail_end,
                            inst->tail_env_pos, &inst->tail_crush, &inst->tail_fx,
                            &inst->tail_filter, &vl, &vr);
                l += vl * g;
                r += vr * g;
                inst->tail_env_pos++;
                inst->tail_left--;
            }
        }

        /* Sub Osc's tone: after the envelope, sounding on past the voice */
        float sub = sub_frame(&inst->sub) + sub_frame(&inst->sub_tail);
        l += sub;
        r += sub;

        float gain = g0 + (g1 - g0) * (float)(i + 1) / (float)frames;
        out[i * 2] = clamp16(l * gain);
        out[i * 2 + 1] = clamp16(r * gain);
    }
}

static plugin_api_v2_t s_plugin_api = {
    .api_version = MOVE_PLUGIN_API_VERSION_2,
    .create_instance = create_instance,
    .destroy_instance = destroy_instance,
    .on_midi = on_midi,
    .set_param = set_param,
    .get_param = get_param,
    .get_error = get_error,
    .render_block = render_block,
};

plugin_api_v2_t *move_plugin_init_v2(const host_api_v1_t *host_api) {
    g_host = host_api;
    return &s_plugin_api;
}
