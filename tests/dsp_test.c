/*
 * Host-side test for src/dsp/plugin.c: compiles the plugin in, loads WAVs
 * through the real worker thread, and drives pads/params like the host.
 *
 *   gcc -std=c11 -g -fsanitize=address,undefined -Isrc/dsp \
 *       tests/dsp_test.c -o build/dsp_test -lm -lpthread && build/dsp_test
 */
#define LIVE_CHOPPER_TEST
#include "../src/dsp/plugin.c"

#include <math.h>
#include <unistd.h>
#include <sys/stat.h>

static int failures = 0;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static plugin_api_v2_t *api;
static int16_t out[MOVE_FRAMES_PER_BLOCK * 2];

static void wr16(FILE *f, int v) { fputc(v & 255, f); fputc((v >> 8) & 255, f); }
static void wr32(FILE *f, int v) { wr16(f, v & 0xFFFF); wr16(f, (v >> 16) & 0xFFFF); }

/* Ramp WAV: sample i of channel c = (i * 3 + c * 1000) % 30000, scaled to bits. */
static void write_wav(const char *path, int frames, int channels, int rate, int bits) {
    FILE *f = fopen(path, "wb");
    int bps = bits / 8, data = frames * channels * bps;
    fwrite("RIFF", 1, 4, f); wr32(f, 36 + data); fwrite("WAVE", 1, 4, f);
    fwrite("fmt ", 1, 4, f); wr32(f, 16); wr16(f, 1); wr16(f, channels);
    wr32(f, rate); wr32(f, rate * channels * bps); wr16(f, channels * bps); wr16(f, bits);
    fwrite("data", 1, 4, f); wr32(f, data);
    for (int i = 0; i < frames; i++) {
        for (int c = 0; c < channels; c++) {
            int v = (i * 3 + c * 1000) % 30000;
            if (bits == 16) wr16(f, v);
            else { fputc(0x5A, f); wr16(f, v); }   /* 24-bit: low byte is noise */
        }
    }
    fclose(f);
}

static uint8_t *read_file(const char *path, long *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    *len = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc((size_t)*len);
    if (fread(b, 1, (size_t)*len, f) != (size_t)*len) *len = -1;
    fclose(f);
    return b;
}

/* Sine WAV at `amp` of full scale: fmt 1 = PCM, 3 = float. Channel c is
 * phase-shifted so the channels differ. amp 0 writes silence. */
static void write_sine(const char *path, int frames, int channels, int bits, int fmt, double amp) {
    FILE *f = fopen(path, "wb");
    int bps = bits / 8, data = frames * channels * bps;
    fwrite("RIFF", 1, 4, f); wr32(f, 36 + data); fwrite("WAVE", 1, 4, f);
    fwrite("fmt ", 1, 4, f); wr32(f, 16); wr16(f, fmt); wr16(f, channels);
    wr32(f, 44100); wr32(f, 44100 * channels * bps); wr16(f, channels * bps); wr16(f, bits);
    fwrite("data", 1, 4, f); wr32(f, data);
    uint8_t b[8];
    for (int i = 0; i < frames; i++) {
        for (int c = 0; c < channels; c++) {
            write_native(b, amp * sin(i * 0.05 + c), fmt, bits);
            fwrite(b, 1, (size_t)bps, f);
        }
    }
    fclose(f);
}

/* Largest |sample| in a canonical 44-byte-header WAV, as a fraction of full scale. */
static double file_peak(const char *path, int fmt, int bits) {
    long len = 0;
    uint8_t *b = read_file(path, &len);
    double peak = -1;
    if (b && len > 44) {
        peak = 0;
        for (long i = 44; i + bits / 8 <= len; i += bits / 8) {
            double v = fabs(read_native(b + i, fmt, bits));
            if (v > peak) peak = v;
        }
    }
    free(b);
    return peak;
}

static int ramp(int i, int c) { return (i * 3 + c * 1000) % 30000; }

/* Mono 16-bit 44.1 kHz sine at hz, amp of full scale. */
static void write_tone(const char *path, int frames, double hz, double amp) {
    FILE *f = fopen(path, "wb");
    int data = frames * 2;
    fwrite("RIFF", 1, 4, f); wr32(f, 36 + data); fwrite("WAVE", 1, 4, f);
    fwrite("fmt ", 1, 4, f); wr32(f, 16); wr16(f, 1); wr16(f, 1);
    wr32(f, 44100); wr32(f, 44100 * 2); wr16(f, 2); wr16(f, 16);
    fwrite("data", 1, 4, f); wr32(f, data);
    for (int i = 0; i < frames; i++) wr16(f, (int)lrint(amp * 32767 * sin(2 * M_PI * hz * i / 44100)));
    fclose(f);
}

static void render(void *inst, int blocks) {
    for (int b = 0; b < blocks; b++) api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
}

static void note(void *inst, int n) {
    uint8_t m[3] = { 0x90, (uint8_t)n, 100 };
    api->on_midi(inst, m, 3, MOVE_MIDI_SOURCE_INTERNAL);
}

static void note_off(void *inst, int n) {
    uint8_t m[3] = { 0x80, (uint8_t)n, 0 };
    api->on_midi(inst, m, 3, MOVE_MIDI_SOURCE_INTERNAL);
}

static void param(void *inst, const char *k, const char *v) { api->set_param(inst, k, v); }

static void get(void *inst, const char *k, char *buf, int len) {
    if (api->get_param(inst, k, buf, len) < 0) buf[0] = 0;
}

static void *load(const char *path) {
    void *inst = api->create_instance(".", NULL);
    /* At the sample's own level, as fx_render renders; the "Level" case
     * checks the default. */
    param(inst, "level_ref", "dry");
    param(inst, "attack_us", "0");          /* the raw sample from frame 0 (the default is 0.1 ms) */
    param(inst, "file_path", path);
    char st[256];
    for (int t = 0; t < 400; t++) {
        render(inst, 1);
        get(inst, "status", st, sizeof st);
        if (strncmp(st, "ready", 5) == 0 || strncmp(st, "error", 5) == 0) break;
        usleep(5000);
    }
    return inst;
}

/* Ask for a channel conversion and wait until it is done (swapped in, when
 * it worked). Returns the status. */
static int convert(void *inst, const char *mode) {
    char res[64];
    unsigned req = 0, r = 0, d = 0;
    int status = -1;
    get(inst, "convert_result", res, sizeof res);
    sscanf(res, "%u", &req);
    param(inst, "convert_channels", mode);
    for (int t = 0; t < 400; t++) {
        render(inst, 1);
        get(inst, "convert_result", res, sizeof res);
        sscanf(res, "%u %u %d", &r, &d, &status);
        if (d == req + 1) return status;
        usleep(5000);
    }
    return -1;
}

static int exists(const char *path) { return access(path, F_OK) == 0; }

/* Slices as "count:s-e,s-e,..." */
static const char *slices(void *inst) {
    static char res[512];
    char raw[1024];
    get(inst, "slices", raw, sizeof raw);
    unsigned chop, undo, del, redo; int depth, redo_depth, playing, sel, count;
    int n = 0, off = 0;
    sscanf(raw, "%u %u %u %d %u %d %d %d %d%n", &chop, &undo, &del, &depth, &redo, &redo_depth,
           &playing, &sel, &count, &off);
    n = snprintf(res, sizeof res, "%d:", count);
    const char *p = raw + off;
    for (int i = 0; i < count; i++) {
        int s, e, used;
        sscanf(p, "%d %d%n", &s, &e, &used);
        p += used;
        n += snprintf(res + n, sizeof res - (size_t)n, "%s%d-%d", i ? "," : "", s, e);
    }
    return res;
}

static int field(void *inst, int i) {
    char raw[1024];
    get(inst, "slices", raw, sizeof raw);
    const char *p = raw;
    int v = 0;
    for (int k = 0; k <= i; k++) v = parse_int(&p);
    return v;
}
#define F_UNDO_DEPTH 3
#define F_REDO_DEPTH 5
#define F_PLAYING 6
#define F_SELECTED 7

/* Render until nothing is playing (and the choke tail is gone). */
static void until_silent(void *inst) {
    for (int i = 0; i < 2000 && field(inst, F_PLAYING) != -1; i++) render(inst, 1);
    render(inst, 1);
}

/* Play Pad 1 from silence and keep the left channel's first frames. */
static void capture(void *inst, int16_t *dst, int frames) {
    until_silent(inst);
    note(inst, 68);
    for (int at = 0; at < frames; at += MOVE_FRAMES_PER_BLOCK) {
        api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
        for (int i = 0; i < MOVE_FRAMES_PER_BLOCK && at + i < frames; i++) dst[at + i] = out[i * 2];
    }
}

/* Stop, set the filter while silent, play Pad 1 and return the RMS of the
 * left output over 20 blocks after 10 to settle. */
static double filtered_rms(void *inst, int type, int hz10, int res, int peak_db10) {
    char v[16];
    param(inst, "stop", "1");
    render(inst, 2);
    snprintf(v, sizeof v, "%d", type); param(inst, "filter_type", v);
    snprintf(v, sizeof v, "%d", hz10); param(inst, "filter_hz10", v);
    snprintf(v, sizeof v, "%d", res); param(inst, "filter_res", v);
    snprintf(v, sizeof v, "%d", peak_db10); param(inst, "filter_peak_db10", v);
    render(inst, 1);
    note(inst, 68);
    render(inst, 10);
    double sum = 0;
    for (int b = 0; b < 20; b++) {
        api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
        for (int i = 0; i < MOVE_FRAMES_PER_BLOCK; i++) sum += (double)out[i * 2] * out[i * 2];
    }
    return sqrt(sum / (20 * MOVE_FRAMES_PER_BLOCK));
}

/* Gain of the filter on a tone file, in dB against the default (bypassed). */
static double filter_db(const char *path, int type, int hz10, int res, int peak_db10) {
    void *inst = load(path);
    double ref = filtered_rms(inst, FILTER_LP24, FILTER_HZ10_MAX, 0, 0);
    double v = filtered_rms(inst, type, hz10, res, peak_db10);
    api->destroy_instance(inst);
    return 20 * log10(v / ref);
}

/* Largest jump between neighbouring left output frames in one block. */
/* Play Pad 1 until it stops (at most max_blocks): the blocks it sounded
 * for, and the left channel's upward zero crossings in *crossings. */
static int play_count(void *inst, int max_blocks, int *crossings) {
    int blocks = 0, up = 0, prev = 0;
    note(inst, 68);
    for (; blocks < max_blocks && field(inst, F_PLAYING) != -1; blocks++) {
        api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
        for (int i = 0; i < MOVE_FRAMES_PER_BLOCK; i++) {
            if (prev < 0 && out[i * 2] >= 0) up++;
            prev = out[i * 2];
        }
    }
    *crossings = up;
    return blocks;
}

/* The loudest sample of the last block (left channel). */
static int max_abs(void) {
    int worst = 0;
    for (int i = 0; i < MOVE_FRAMES_PER_BLOCK; i++)
        if (abs(out[i * 2]) > worst) worst = abs(out[i * 2]);
    return worst;
}

static int max_step(void) {
    int worst = 0;
    for (int i = 1; i < MOVE_FRAMES_PER_BLOCK; i++) {
        int d = abs(out[i * 2] - out[(i - 1) * 2]);
        if (d > worst) worst = d;
    }
    return worst;
}

/* Sub Osc and Noise: a note with effect e and settings v, and the same
 * note dry (fx dry), from a silent start, into a and b. */
#define FX_RUN_BLOCKS 517                       /* 1.5 s */
static int16_t fx_a_buf[FX_RUN_BLOCKS * MOVE_FRAMES_PER_BLOCK * 2], fx_b_buf[FX_RUN_BLOCKS * MOVE_FRAMES_PER_BLOCK * 2];
static void fx_record(void *inst, const char *e, const char *v, int16_t *buf, int blocks) {
    param(inst, "stop", "1"); until_silent(inst);
    param(inst, "effect", e); param(inst, "fx", v);
    note(inst, 68);
    for (int b = 0; b < blocks; b++) api->render_block(inst, buf + b * MOVE_FRAMES_PER_BLOCK * 2, MOVE_FRAMES_PER_BLOCK);
}
static void fx_pair(void *inst, const char *e, const char *dry, const char *v, int blocks) {
    fx_record(inst, e, dry, fx_a_buf, blocks);
    fx_record(inst, e, v, fx_b_buf, blocks);
}

/* Noise's rms (the note less its dry run) over frames [from, to), with
 * its decay over dec_s + 50 ms divided out. */
static double noise_rms(void *inst, const char *v, int from, int to, double dec_s) {
    fx_pair(inst, "8", "0 1000", v, (to + MOVE_FRAMES_PER_BLOCK - 1) / MOVE_FRAMES_PER_BLOCK);
    double s = 0;
    for (int t = from; t < to; t++) {
        double d = (fx_b_buf[t * 2] - fx_a_buf[t * 2]) / pow(10, -t / 44100.0 / (dec_s + 0.05));
        s += d * d;
    }
    return sqrt(s / (to - from));
}

static int lc_sub_on(void *inst) { return ((live_chopper_t *)inst)->sub.on || ((live_chopper_t *)inst)->sub_tail.on; }

/* Move's 8-Bit as measured (docs/NOTES.md "8-Bit", Set 49), in double:
 * 8 bits of A-law, A = 87.6, truncated toward zero... */
static double ref_alaw8(double v) {
    double c = 1 + log(87.6), a = fmin(fabs(v) / 32768, 1);
    double y = a < 1 / 87.6 ? 87.6 * a / c : (1 + log(87.6 * a)) / c;
    y = floor(y * 128) * c / 128;
    return copysign((y < 1 ? y / 87.6 : exp(y - 1) / 87.6) * 32768, v);
}

/* ...held at hz x ratio from the first frame after each instant (the
 * note-on's at once), read between frames at the instant, then a TPT
 * low-pass with k = 2.18 at 20 kHz, or with a Decay (s, under 5) heading
 * to 300 Hz, 1/1000 of the way left at it, from the note-on. */
static void ref_crush(const double *in, int n, double hz, double ratio, double decay_s, double *y) {
    double phase = -1, prev = 0, held = 0, ic1 = 0, ic2 = 0, inc = hz * ratio;
    for (int t = 0; t < n; t++) {
        if (phase > 44100 || phase < 0) {
            phase = phase < 0 ? 0 : fmod(phase, 44100);
            held = ref_alaw8(in[t] + phase / inc * (prev - in[t]));
        }
        phase += inc;
        prev = in[t];
        double fc = decay_s >= 5 ? 20000 : 300 + 19700 * exp(-log(1000) * t / (decay_s * 44100));
        double g = tan(M_PI * fc / 44100), a1 = 1 / (1 + g * (g + 2.18)), a2 = g * a1, a3 = g * a2;
        double v3 = held - ic2, v1 = a1 * ic1 + a2 * v3, v2 = ic2 + a2 * ic1 + a3 * v3;
        ic1 = 2 * v1 - ic1;
        ic2 = 2 * v2 - ic2;
        y[t] = v2;
    }
}

/* The left channel's rms over frames [from, to) of Pad 1, from a silent start. */
static double note_rms(void *inst, int from, int to) {
    static int16_t buf[MOVE_FRAMES_PER_BLOCK * 2];
    param(inst, "stop", "1");
    until_silent(inst);
    note(inst, 68);
    double s = 0;
    for (int b = 0; b * MOVE_FRAMES_PER_BLOCK < to; b++) {
        api->render_block(inst, buf, MOVE_FRAMES_PER_BLOCK);
        for (int i = 0; i < MOVE_FRAMES_PER_BLOCK; i++) {
            int t = b * MOVE_FRAMES_PER_BLOCK + i;
            if (t >= from && t < to) s += (double)buf[i * 2] * buf[i * 2];
        }
    }
    return sqrt(s / (to - from));
}

int main(void) {
    api = move_plugin_init_v2(NULL);
    mkdir("build", 0755);
    write_wav("build/t16.wav", 44100, 1, 44100, 16);
    write_wav("build/t24.wav", 4800, 2, 48000, 24);

    /* ---- Load + plain playback ---- */
    void *inst = load("build/t16.wav");
    char st[256];
    get(inst, "status", st, sizeof st);
    CHECK(strncmp(st, "ready 44100 44100", 17) == 0, "status after load: %s", st);
    CHECK(strcmp(slices(inst), "1:0-44100") == 0, "initial slices %s", slices(inst));

    note(inst, 68);
    api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
    int exact = 1;
    for (int i = 0; i < MOVE_FRAMES_PER_BLOCK; i++)
        if (out[i * 2] != ramp(i, 0) || out[i * 2 + 1] != ramp(i, 0)) exact = 0;
    CHECK(exact, "mono 16-bit plays back sample-exact on both channels");

    /* ---- Chop at the playhead: block-accurate ---- */
    render(inst, 9);                       /* playhead at 10 blocks = 1280 */
    note(inst, 69);                        /* Pad 2 is blue */
    CHECK(strcmp(slices(inst), "2:0-1280,1280-44100") == 0, "first chop %s", slices(inst));
    CHECK(field(inst, F_PLAYING) == 1 && field(inst, F_SELECTED) == 1, "playback moved to new slice");
    api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
    CHECK(out[0] == ramp(1280, 0), "playback continues seamlessly at the chop: %d vs %d", out[0], ramp(1280, 0));

    /* ---- Middle split (spec example) ---- */
    note(inst, 68); render(inst, 5);       /* Pad 1 at 640 */
    note(inst, 70);                        /* Pad 3 is blue */
    CHECK(strcmp(slices(inst), "3:0-640,640-1280,1280-44100") == 0, "middle split %s", slices(inst));
    CHECK(field(inst, F_PLAYING) == 1, "plays the new Pad 2");

    /* Blue pad while silent does nothing; pads past blue do nothing */
    render(inst, 50);
    note(inst, 71);
    CHECK(strcmp(slices(inst), "3:0-640,640-1280,1280-44100") == 0, "blue pad while silent");

    /* ---- Undo ---- */
    param(inst, "undo", "1");
    CHECK(strcmp(slices(inst), "2:0-1280,1280-44100") == 0, "undo %s", slices(inst));
    param(inst, "undo", "1");
    CHECK(strcmp(slices(inst), "1:0-44100") == 0, "undo to start %s", slices(inst));
    param(inst, "undo", "1");
    CHECK(strcmp(slices(inst), "1:0-44100") == 0, "undo with nothing left");

    /* ---- Delete merges into previous ---- */
    note(inst, 68); render(inst, 10); note(inst, 69);      /* 0-1280 | 1280-end */
    note(inst, 69); render(inst, 10); note(inst, 70);      /* 1280-2560 | 2560-end */
    CHECK(strcmp(slices(inst), "3:0-1280,1280-2560,2560-44100") == 0, "setup for delete %s", slices(inst));
    param(inst, "delete", "1");
    CHECK(strcmp(slices(inst), "2:0-2560,2560-44100") == 0, "delete Pad 2 merges into Pad 1: %s", slices(inst));
    CHECK(field(inst, F_SELECTED) == 0, "selection moves to the merged pad");
    param(inst, "undo", "1");
    CHECK(strcmp(slices(inst), "3:0-1280,1280-2560,2560-44100") == 0, "undo delete %s", slices(inst));
    param(inst, "delete", "0");
    CHECK(strcmp(slices(inst), "2:1280-2560,2560-44100") == 0, "delete Pad 1 trims it, Pad 2 becomes Pad 1: %s", slices(inst));
    CHECK(field(inst, F_SELECTED) == 0, "Pad 1 still selected after deleting it");
    param(inst, "undo", "1");
    CHECK(strcmp(slices(inst), "3:0-1280,1280-2560,2560-44100") == 0, "undo Pad 1 delete %s", slices(inst));
    param(inst, "delete", "1");
    param(inst, "delete", "1");
    CHECK(strcmp(slices(inst), "1:0-44100") == 0, "delete down to one %s", slices(inst));
    param(inst, "delete", "0");
    CHECK(strcmp(slices(inst), "1:0-44100") == 0, "can't delete the only slice");

    /* Delete Pad 1 while it plays: its audio is gone, so it stops */
    note(inst, 68); render(inst, 10); note(inst, 69);
    note(inst, 68); render(inst, 2);
    param(inst, "delete", "0");
    CHECK(field(inst, F_PLAYING) == -1, "deleting playing Pad 1 stops it (got %d)", field(inst, F_PLAYING));
    param(inst, "undo", "1");
    param(inst, "delete", "1");
    CHECK(strcmp(slices(inst), "1:0-44100") == 0, "back to one slice %s", slices(inst));

    /* Delete the playing slice: playback continues in the merged slice */
    note(inst, 68); render(inst, 10); note(inst, 69);
    render(inst, 2);
    param(inst, "delete", "1");
    CHECK(field(inst, F_PLAYING) == 0, "playing slice deleted: plays on in merged Pad 1");

    /* ---- Redo ---- */
    note(inst, 68); render(inst, 10); note(inst, 69);      /* 0-1280 | 1280-end */
    param(inst, "delete", "0");                            /* 1280-end */
    CHECK(strcmp(slices(inst), "1:1280-44100") == 0, "setup for redo %s", slices(inst));
    CHECK(field(inst, F_REDO_DEPTH) == 0, "nothing to redo yet");
    param(inst, "redo", "1");
    CHECK(strcmp(slices(inst), "1:1280-44100") == 0, "redo with nothing to redo %s", slices(inst));
    param(inst, "undo", "1");
    param(inst, "undo", "1");
    CHECK(strcmp(slices(inst), "1:0-44100") == 0, "two undos %s", slices(inst));
    CHECK(field(inst, F_REDO_DEPTH) == 2, "two redos available");
    param(inst, "redo", "1");
    CHECK(strcmp(slices(inst), "2:0-1280,1280-44100") == 0, "redo the chop %s", slices(inst));
    param(inst, "redo", "1");
    CHECK(strcmp(slices(inst), "1:1280-44100") == 0, "redo the delete %s", slices(inst));
    CHECK(field(inst, F_REDO_DEPTH) == 0, "redo stack used up");
    param(inst, "undo", "1");
    CHECK(strcmp(slices(inst), "2:0-1280,1280-44100") == 0, "undo after redo %s", slices(inst));
    param(inst, "nudge", "1 0 100");                       /* move the chop point: not an edit for undo */
    CHECK(strcmp(slices(inst), "2:0-1380,1380-44100") == 0, "nudged %s", slices(inst));
    CHECK(field(inst, F_REDO_DEPTH) == 1, "a nudge keeps redo");
    param(inst, "undo", "1");
    CHECK(strcmp(slices(inst), "1:0-44100") == 0, "undo removes the moved chop point %s", slices(inst));
    param(inst, "redo", "1");
    CHECK(strcmp(slices(inst), "2:0-1380,1380-44100") == 0, "redo puts it back where it was moved %s", slices(inst));
    param(inst, "undo", "1");                              /* back to 1:0-44100 */
    param(inst, "delete", "0");                            /* nothing to delete: no new edit */
    CHECK(field(inst, F_REDO_DEPTH) == 2, "a refused delete keeps redo");
    note(inst, 68); render(inst, 10); note(inst, 69);
    CHECK(field(inst, F_REDO_DEPTH) == 0, "a chop clears redo");
    param(inst, "delete", "1");
    CHECK(strcmp(slices(inst), "1:0-44100") == 0, "back to one slice %s", slices(inst));
    until_silent(inst);

    /* ---- Undo history is bounded and keeps working past 32 steps ---- */
    for (int i = 0; i < 40; i++) {
        note(inst, 68); render(inst, 3); note(inst, 69);
        param(inst, "delete", "1");
    }
    int undos = 0;
    for (int i = 0; i < 100 && field(inst, F_UNDO_DEPTH) > 0; i++) { param(inst, "undo", "1"); undos++; }
    CHECK(undos == 32, "undo history holds 32 steps (got %d)", undos);

    /* ---- Linked nudge ---- */
    api->destroy_instance(inst);
    inst = load("build/t16.wav");
    note(inst, 68); render(inst, 10); note(inst, 69);
    param(inst, "nudge", "1 0 100");
    CHECK(strcmp(slices(inst), "2:0-1380,1380-44100") == 0, "nudge start moves previous end %s", slices(inst));
    param(inst, "nudge", "0 1 -2000");
    CHECK(strcmp(slices(inst), "2:0-64,64-44100") == 0, "nudge clamps at min length %s", slices(inst));
    param(inst, "nudge", "0 0 500");
    CHECK(strcmp(slices(inst), "2:0-64,64-44100") == 0, "can't push start past end %s", slices(inst));
    param(inst, "nudge", "1 1 -100");
    CHECK(strcmp(slices(inst), "2:0-64,64-44000") == 0, "trim last end %s", slices(inst));

    /* ---- Undo only adds or removes chop points: moves stay ---- */
    {
        void *keep = inst;                     /* the tests after this go on with it */
        inst = load("build/t16.wav");
        note(inst, 68); render(inst, 10); note(inst, 69);      /* 0-1280 | 1280-end */
        render(inst, 10); note(inst, 70);                      /* ... 1280-2560 | 2560-end */
        until_silent(inst);
        param(inst, "nudge", "1 0 100");                       /* chop point 1 to 1380 */
        param(inst, "nudge", "2 1 -100");                      /* the sample's end to 44000 */
        param(inst, "nudge", "0 0 10");                        /* its start to 10 */
        CHECK(strcmp(slices(inst), "3:10-1380,1380-2560,2560-44000") == 0, "moved %s", slices(inst));
        param(inst, "undo", "1");
        CHECK(strcmp(slices(inst), "2:10-1380,1380-44000") == 0, "undo removes the last chop, keeping the moves %s", slices(inst));
        param(inst, "undo", "1");
        CHECK(strcmp(slices(inst), "1:10-44000") == 0, "and the moved one before it %s", slices(inst));
        param(inst, "redo", "1"); param(inst, "redo", "1");
        CHECK(strcmp(slices(inst), "3:10-1380,1380-2560,2560-44000") == 0, "redo puts both back %s", slices(inst));
        param(inst, "delete", "1");                            /* removes the point at 1380 */
        param(inst, "nudge", "1 0 -60");                       /* the point at 2560 to 2500 */
        CHECK(strcmp(slices(inst), "2:10-2500,2500-44000") == 0, "deleted and moved %s", slices(inst));
        param(inst, "undo", "1");
        CHECK(strcmp(slices(inst), "3:10-1380,1380-2500,2500-44000") == 0, "undo delete puts the point back, keeping the move %s", slices(inst));
        param(inst, "delete", "0");                            /* trims 10-1380 off the start */
        param(inst, "nudge", "0 0 20");                        /* the new start to 1400 */
        param(inst, "undo", "1");
        CHECK(strcmp(slices(inst), "3:10-1400,1400-2500,2500-44000") == 0, "undo Pad 1 delete: trim back, the moved start a chop point %s", slices(inst));
        param(inst, "redo", "1");
        CHECK(strcmp(slices(inst), "2:1400-2500,2500-44000") == 0, "redo Pad 1 delete trims from where it is %s", slices(inst));
        param(inst, "undo", "1");
        param(inst, "delete", "1");                            /* the point at 1400 */
        param(inst, "nudge", "0 0 2390");                      /* Pad 1 now 2400-2500: no room for 1400 */
        CHECK(strcmp(slices(inst), "2:2400-2500,2500-44000") == 0, "squeezed %s", slices(inst));
        int depth = field(inst, F_UNDO_DEPTH);
        param(inst, "undo", "1");
        CHECK(strcmp(slices(inst), "2:2400-2500,2500-44000") == 0 && field(inst, F_UNDO_DEPTH) == depth - 1,
              "an undo with no room left is dropped %s", slices(inst));
        param(inst, "nudge", "0 0 -2400");
        param(inst, "undo", "1");                              /* the step under it: the chop now at 2500 */
        CHECK(strcmp(slices(inst), "1:0-44000") == 0, "the step under it still applies %s", slices(inst));
        api->destroy_instance(inst);
        inst = keep;
    }

    /* ---- Transpose +12 plays at double speed ---- */
    /* (on Pad 2, slice 64-44000: Pad 1's 64 frames lie inside Move's end fade) */
    param(inst, "transpose", "12");
    until_silent(inst);
    note(inst, 69);
    api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
    CHECK(out[2] == ramp(66, 0) && out[4] == ramp(68, 0), "transpose +12 reads every other frame (%d %d %d, want %d %d %d; %s)", out[0], out[2], out[4], ramp(64,0), ramp(66,0), ramp(68,0), slices(inst));

    /* ---- Transpose clamps to +-48, Move's range; +48 reads every 16th frame ---- */
    param(inst, "transpose", "99");
    until_silent(inst);
    note(inst, 69);
    api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
    CHECK(out[2] == ramp(80, 0) && out[4] == ramp(96, 0), "transpose +48 reads every 16th frame (%d %d, want %d %d)", out[2], out[4], ramp(80,0), ramp(96,0));
    char tr[128];
    int t4 = 0;
    get(inst, "settings", tr, sizeof tr);
    sscanf(tr, "%*d %*d %*d %d", &t4);
    CHECK(t4 == 48, "transpose clamped to +48 and reported: %s", tr);
    param(inst, "transpose", "-99");
    get(inst, "settings", tr, sizeof tr);
    sscanf(tr, "%*d %*d %*d %d", &t4);
    CHECK(t4 == -48, "transpose clamped to -48: %s", tr);
    param(inst, "transpose", "0");

    /* ---- Detune: cents on top of transpose, clamped to +-50 ---- */
    param(inst, "detune", "999");           /* clamps to +50: ratio 2^(50/1200) */
    until_silent(inst);
    note(inst, 69);
    api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
    CHECK(abs(out[80] - 316) <= 1, "detune +50 cents reads 40 frames as 41.17 (%d, want ~316)", out[80]);
    char det[128];
    get(inst, "settings", det, sizeof det);
    int d6 = 0;
    sscanf(det, "%*d %*d %*d %*d %*d %d", &d6);
    CHECK(d6 == 50, "detune clamped and reported: %s", det);
    param(inst, "detune", "-50");
    until_silent(inst);
    note(inst, 69);
    api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
    CHECK(abs(out[80] - 309) <= 1, "detune -50 cents reads 40 frames as 38.86 (%d, want ~309)", out[80]);
    param(inst, "detune", "0");

    /* ---- Envelope: attack ramps, hold/decay end the voice ---- */
    param(inst, "nudge", "0 1 20000");      /* Pad 1 = 0-20064 */
    param(inst, "attack_us", "10000");      /* 441 frames */
    until_silent(inst);
    note(inst, 68);
    api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
    CHECK(out[0] == 0 && abs(out[200] - ramp(100, 0) * 100 / 441) <= 1, "attack ramps from 0 (%d)", out[200]);
    param(inst, "attack_us", "0");
    param(inst, "hold_us", "10000");
    param(inst, "decay_us", "10000");
    note(inst, 68);
    render(inst, 8);                        /* 1024 frames > 441 + 441 */
    CHECK(field(inst, F_PLAYING) == -1, "voice ends after hold + decay");
    {   /* Move's Decay (Set 35): a straight line in dB, -84 dB at its end */
        live_chopper_t *q = (live_chopper_t *)inst;
        double keep = q->env_clock; int d0 = q->attack_frames + q->hold_frames;
        q->env_clock = d0 + q->decay_frames / 2;
        float half = env_gain(q);
        q->env_clock = d0 + q->decay_frames - 1;
        float last = env_gain(q);
        q->env_clock = keep;
        CHECK(fabsf(20.0f * log10f(half) + 42.0f) < 0.2f && fabsf(20.0f * log10f(last) + 84.0f) < 0.3f,
              "Decay falls in dB: %.2f dB halfway, %.2f dB at the end", 20.0f * log10f(half), 20.0f * log10f(last));
    }
    param(inst, "hold_us", "-1");

    /* ---- Gated (A-S-R): plays while held, Decay is the release ---- */
    char set[128];
    get(inst, "settings", set, sizeof set);
    CHECK(strcmp(set, "0 -1 10000 0 0 0 0 0 1 220000 0 0 0 1 0.100000001 5") == 0, "one-shot by default: %s", set);
    note(inst, 68); render(inst, 2);
    note_off(inst, 68); render(inst, 20);
    CHECK(field(inst, F_PLAYING) == 0, "one-shot ignores the pad being let go");
    param(inst, "gate", "1");               /* pad already let go: release now */
    render(inst, 5);
    CHECK(field(inst, F_PLAYING) == -1, "switching to gated after letting go releases");
    get(inst, "settings", set, sizeof set);
    CHECK(strcmp(set, "0 -1 10000 0 1 0 0 0 1 220000 0 0 0 1 0.100000001 5") == 0, "gated reported: %s", set);
    param(inst, "hold_us", "10000");        /* Hold does nothing when gated */
    note(inst, 68); render(inst, 20);       /* 2560 frames > hold + decay */
    CHECK(field(inst, F_PLAYING) == 0, "gated sustains while held, ignoring Hold");
    note_off(inst, 69);
    render(inst, 5);
    CHECK(field(inst, F_PLAYING) == 0, "letting go of another pad doesn't release");
    note(inst, 70); render(inst, 2);        /* blue pad (2 slices so far): chop while held */
    CHECK(field(inst, F_PLAYING) == 1, "chop while held carries on into Pad 2");
    note_off(inst, 70); render(inst, 2);
    CHECK(field(inst, F_PLAYING) == 1, "letting go of the blue pad keeps the gate");
    CHECK(((live_chopper_t *)inst)->release_pos < 0, "letting go of the blue pad doesn't release");
    api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
    int before = abs(out[254]);
    note_off(inst, 68);
    api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
    CHECK(abs(out[254]) < before, "release fades (%d -> %d)", before, abs(out[254]));
    render(inst, 4);                        /* 441-frame release */
    CHECK(field(inst, F_PLAYING) == -1, "voice ends after the release");
    note(inst, 68); render(inst, 2);
    uint8_t off0[3] = { 0x90, 68, 0 };      /* note-on velocity 0 = note-off */
    api->on_midi(inst, off0, 3, MOVE_MIDI_SOURCE_INTERNAL);
    render(inst, 5);
    CHECK(field(inst, F_PLAYING) == -1, "velocity-0 note-on releases too");
    param(inst, "delete", "1");             /* undo the chop */
    param(inst, "gate", "0");
    param(inst, "hold_us", "-1");

    /* ---- Envelope Mode switched mid-voice: the level carries on ---- */
    {
        live_chopper_t *lc = (live_chopper_t *)inst;
        param(inst, "attack_us", "100");    /* Hold Inf then sits under the peak (4 / 4.41) */
        note(inst, 68); render(inst, 2);
        note_off(inst, 68);
        float held = env_gain(lc);
        param(inst, "gate", "1");           /* let go already: release from here, not the peak */
        CHECK(lc->release_pos == 0 && fabsf(lc->release_gain - held) < 1e-6f,
              "Trigger -> Gate releases from the level the voice had (%f, was %f)", lc->release_gain, held);
        render(inst, 1);
        float releasing = env_gain(lc);
        param(inst, "gate", "0");           /* back to Trigger mid-release */
        CHECK(env_gain(lc) == releasing && releasing < 0.5f * held,
              "Gate -> Trigger mid-release keeps releasing (%f, was %f)", env_gain(lc), releasing);
        render(inst, 1);
        CHECK(env_gain(lc) < releasing, "and keeps falling (%f)", env_gain(lc));
        render(inst, 4);                    /* past the 441-frame release */
        CHECK(field(inst, F_PLAYING) == -1, "and ends");
        param(inst, "attack_us", "0");
    }

    /* ---- Resume support: ui_state round-trips, stop silences ---- */
    get(inst, "ui_state", set, sizeof set);
    CHECK(set[0] == 0, "ui_state starts empty");
    param(inst, "ui_state", "1 1 3.5 2.0");
    get(inst, "ui_state", set, sizeof set);
    CHECK(strcmp(set, "1 1 3.5 2.0") == 0, "ui_state kept: %s", set);
    char longv[300];
    memset(longv, 'x', sizeof longv - 1); longv[sizeof longv - 1] = 0;
    param(inst, "ui_state", longv);
    get(inst, "ui_state", set, sizeof set);
    CHECK(strlen(set) == sizeof set - 1, "long ui_state truncated safely");
    note(inst, 68); render(inst, 2);
    param(inst, "stop", "1");
    CHECK(field(inst, F_PLAYING) == -1, "stop ends the voice");
    render(inst, 2);

    /* ---- Choke fades the old voice instead of cutting it ---- */
    note(inst, 68); render(inst, 4);
    note(inst, 69);
    api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
    CHECK(out[0] != ramp(20064, 0), "choke mixes in a fading tail");
    api->destroy_instance(inst);

    /* ---- 24-bit stereo 48 kHz ---- */
    inst = load("build/t24.wav");
    get(inst, "status", st, sizeof st);
    CHECK(strncmp(st, "ready 4800 48000", 16) == 0, "24-bit stereo status %s", st);
    note(inst, 68);
    api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
    CHECK(out[0] == ramp(0, 0) && out[1] == ramp(0, 1), "24-bit stereo decodes L/R (%d %d)", out[0], out[1]);

    /* ---- Slice export copies source frames as they are ---- */
    render(inst, 10); note(inst, 69);       /* chop: Pad 1 | Pad 2 */
    int cut = field(inst, 10);              /* end of Pad 1 */
    CHECK(strncmp(slices(inst), "2:0-", 4) == 0, "export setup %s", slices(inst));
    mkdir("build/exp", 0755);
    remove("build/exp/t24 01.wav"); remove("build/exp/t24 02.wav");
    get(inst, "export_result", st, sizeof st);
    CHECK(strcmp(st, "0 0 0") == 0, "no export yet: %s", st);
    param(inst, "crush_hz", "4000");        /* slices leave the crush out */
    param(inst, "export_slices", "build/exp/t24");
    param(inst, "crush_hz", "0");
    for (int t = 0; t < 400; t++) {
        get(inst, "export_result", st, sizeof st);
        if (strcmp(st, "1 1 2") == 0) break;
        usleep(5000);
    }
    CHECK(strcmp(st, "1 1 2") == 0, "export finished with 2 slices: %s", st);
    long src_len = 0, len1 = 0, len2 = 0;
    uint8_t *src = read_file("build/t24.wav", &src_len);
    uint8_t *w1 = read_file("build/exp/t24 01.wav", &len1);
    uint8_t *w2 = read_file("build/exp/t24 02.wav", &len2);
    int ba = 6;                             /* 24-bit stereo */
    CHECK(w1 && len1 == 44 + (long)cut * ba, "slice 1 size %ld (cut %d)", len1, cut);
    CHECK(w2 && len2 == 44 + (long)(4800 - cut) * ba, "slice 2 size %ld", len2);
    if (src && w1 && w2 && len1 > 44 && len2 > 44) {
        CHECK(memcmp(w1, src, 4) == 0 && memcmp(w1 + 8, src + 8, 28) == 0, "slice 1 keeps the fmt chunk");
        CHECK(rd_u32(w1 + 4) == (uint32_t)(len1 - 8) && rd_u32(w1 + 40) == (uint32_t)(len1 - 44), "slice 1 sizes in header");
        CHECK(memcmp(w1 + 44, src + 44, (size_t)(len1 - 44)) == 0, "slice 1 audio is the source's first frames");
        CHECK(memcmp(w2 + 44, src + 44 + (long)cut * ba, (size_t)(len2 - 44)) == 0, "slice 2 audio follows on");
    }
    free(src); free(w1); free(w2);
    param(inst, "export_slices", "build/no-such-dir/t24");
    for (int t = 0; t < 400; t++) {
        get(inst, "export_result", st, sizeof st);
        if (strncmp(st, "2 2", 3) == 0) break;
        usleep(5000);
    }
    CHECK(strcmp(st, "2 2 0") == 0, "export to a missing folder writes nothing: %s", st);
    api->destroy_instance(inst);

    /* ---- Gain: applied to playback, ramped, in the settings ---- */
    {
        write_sine("build/g16.wav", 20000, 1, 16, 1, 0.25);
        inst = load("build/g16.wav");
        note(inst, 68); render(inst, 1);                    /* past the first block */
        api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
        int16_t ref[MOVE_FRAMES_PER_BLOCK * 2];
        memcpy(ref, out, sizeof ref);
        until_silent(inst);
        param(inst, "gain_db10", "60");                     /* +6.0 dB = x1.995 */
        note(inst, 68); render(inst, 1);
        api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
        int worst = 0;
        for (int i = 0; i < MOVE_FRAMES_PER_BLOCK * 2; i++) {
            int e = abs(out[i] - (int)lrint(ref[i] * pow(10, 0.3)));
            if (e > worst) worst = e;
        }
        CHECK(worst <= 2, "+6 dB scales playback (worst error %d)", worst);
        char set[128];
        int g7 = 0;
        get(inst, "settings", set, sizeof set);
        sscanf(set, "%*d %*d %*d %*d %*d %*d %d", &g7);
        CHECK(g7 == 60, "gain is settings field 7: %s", set);

        /* A change mid-note ramps over one block, never past either end */
        param(inst, "gain_db10", "0");
        api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
        int over = 0;
        for (int i = 0; i < MOVE_FRAMES_PER_BLOCK; i++) {
            /* this block reads the frames after ref's block; bound by |sample| * 2 */
            if (abs(out[i * 2]) > 2 * 8192 + 2) over++;
        }
        CHECK(over == 0, "gain ramp stays within range (%d over)", over);
        api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
        int16_t want = (int16_t)lrint(0.25 * 32768 * sin((3 * MOVE_FRAMES_PER_BLOCK + 10) * 0.05));
        CHECK(abs(out[20] - want) <= 1, "after the ramp gain is unity (%d, want %d)", out[20], want);

        param(inst, "gain_db10", "-1000");                  /* clamps to -70 dB, Move's floor */
        get(inst, "settings", set, sizeof set);
        sscanf(set, "%*d %*d %*d %*d %*d %*d %d", &g7);
        CHECK(g7 == -700, "gain clamps at -70 dB: %s", set);
        render(inst, 1);
        api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
        int peak = 0;
        for (int i = 0; i < MOVE_FRAMES_PER_BLOCK * 2; i++) if (abs(out[i]) > peak) peak = abs(out[i]);
        CHECK(peak <= 3, "-70 dB is all but silent (peak %d of 8192)", peak);
        param(inst, "gain_db10", "999");
        get(inst, "settings", set, sizeof set);
        sscanf(set, "%*d %*d %*d %*d %*d %*d %d", &g7);
        CHECK(g7 == 240, "gain clamps at +24 dB: %s", set);
        param(inst, "gain_db10", "0");
        api->destroy_instance(inst);
    }

    /* ---- Level and envelope: Move's (NOTES "Move's dry level and end fade", Set 55) ---- */
    {
        FILE *f = fopen("build/dc16.wav", "wb");           /* 16000 for 1 s, mono */
        int n = 44100;
        fwrite("RIFF", 1, 4, f); wr32(f, 36 + n * 2); fwrite("WAVE", 1, 4, f);
        fwrite("fmt ", 1, 4, f); wr32(f, 16); wr16(f, 1); wr16(f, 1);
        wr32(f, 44100); wr32(f, 88200); wr16(f, 2); wr16(f, 16);
        fwrite("data", 1, 4, f); wr32(f, n * 2);
        for (int i = 0; i < n; i++) wr16(f, 16000);
        fclose(f);
        static int16_t v[88320];
        const double P = 16000.0 * PEAK_LEVEL;
        {   /* a fresh instance starts at Move's minimum Attack, as the export writes it */
            void *fresh = api->create_instance(".", NULL);
            char st0[128];
            get(fresh, "settings", st0, sizeof st0);
            CHECK(atoi(st0) == 100, "default Attack is 0.1 ms: %s", st0);
            api->destroy_instance(fresh);
        }
        inst = load("build/dc16.wav");
        param(inst, "level_ref", "move");                   /* the default, as chop mode plays */

        /* 0.1 ms = 4.41 frames: n / 4.41 of the peak, stopping at 4 / 4.41 */
        param(inst, "attack_us", "100");
        capture(inst, v, 2048);
        int bad = 0;
        for (int i = 0; i <= 4; i++) if (abs(v[i] - (int)lrint(P * i / 4.41)) > 1) bad++;
        CHECK(bad == 0 && abs(v[5] - (int)lrint(P * 4 / 4.41)) <= 1 && abs(v[2000] - v[5]) <= 1,
              "0.1 ms: %d %d %d %d %d, then %d (want %.0f)", v[0], v[1], v[2], v[3], v[4], v[2000], P * 4 / 4.41);
        CHECK(abs(v[2000] - 13544) <= 1, "0.1 ms under Hold Inf plays at 0.8465 (%d of 16000)", v[2000]);
        param(inst, "attack_us", "700");                    /* 30.87 frames: stops at 30 / 30.87 */
        capture(inst, v, 2048);
        CHECK(abs(v[2000] - (int)lrint(P * 30 / 30.87)) <= 1, "0.7 ms stops under 0.5 ms (%d, want %.0f)",
              v[2000], P * 30 / 30.87);
        param(inst, "attack_us", "20000");                  /* 882 frames: reaches the peak */
        capture(inst, v, 2048);
        CHECK(abs(v[441] - (int)lrint(P * 441 / 882)) <= 1 && abs(v[2000] - (int)lrint(P)) <= 1,
              "20 ms reaches the peak (%d, want %.0f)", v[2000], P);

        /* A finite Hold climbs in a line to the peak; the Decay starts there */
        param(inst, "attack_us", "100");
        param(inst, "hold_us", "100000");                   /* 4410 frames */
        param(inst, "decay_us", "60000000");
        capture(inst, v, 8192);
        double l = 4 / 4.41, mid = P * (l + (1 - l) * 2205 / 4410.0);
        CHECK(abs(v[4 + 2205] - (int)lrint(mid)) <= 1 && abs(v[4 + 4410] - (int)lrint(P)) <= 1,
              "Hold climbs: %d halfway (want %.0f), %d at its end (want %.0f)", v[4 + 2205], mid, v[4 + 4410], P);
        param(inst, "hold_us", "-1");
        param(inst, "decay_us", "50000");

        /* Gated: the peak right after the Attack */
        param(inst, "gate", "1");
        capture(inst, v, 1024);
        CHECK(abs(v[4] - (int)lrint(P * 4 / 4.41)) <= 1 && abs(v[5] - (int)lrint(P)) <= 1 && abs(v[900] - (int)lrint(P)) <= 1,
              "gated: %d on frame 4, %d after (want %.0f)", v[4], v[900], P);
        param(inst, "gate", "0");
        note_off(inst, 68);
        until_silent(inst);

        /* The tools' unity: the Attack's dry level at 0 st is 1, the ramp n / 4 */
        param(inst, "level_ref", "dry");
        capture(inst, v, 2048);
        bad = 0;
        for (int i = 0; i <= 4; i++) if (abs(v[i] - 4000 * i) > 1) bad++;
        CHECK(bad == 0 && abs(v[2000] - 16000) <= 1, "level_ref dry: %d %d %d %d %d, then %d",
              v[0], v[1], v[2], v[3], v[4], v[2000]);

        /* The end fade (Sets 55, 56): from 441 frames before the end, falling as
         * over 441 x r; at +12 the voice stops halfway down */
        param(inst, "attack_us", "0");
        capture(inst, v, 44160);
        double u = 221 / 441.0, g = 1 - 2 * (1 - u) * (1 - u);
        CHECK(v[44099] == 0 && abs(v[44099 - 221] - (int)lrint(16000 * g)) <= 1 && v[44099 - 441] == 16000,
              "end fade at 0 st: %d at its middle (want %.0f), %d on the last frame", v[44099 - 221], 16000 * g, v[44099]);
        param(inst, "transpose", "12");
        capture(inst, v, 22080);
        u = (44099 - 2 * 21829) / 2.0 / 882 + 0.5; g = 1 - 2 * (1 - u) * (1 - u);       /* 0.875 */
        double u2 = (44099 - 2 * 22049) / 2.0 / 882 + 0.5, g2 = 2 * u2 * u2;              /* ~0.5 */
        CHECK(abs(v[21829] - (int)lrint(16000 * g)) <= 2 && abs(v[22049] - (int)lrint(16000 * g2)) <= 2
              && abs(v[21600] - 16000) <= 2 && v[22055] == 0,
              "end fade at +12: %d (want %.0f), %d on the last frame (want %.0f), then 0 (%d)",
              v[21829], 16000 * g, v[22049], 16000 * g2, v[22055]);
        param(inst, "transpose", "-12");                     /* reaches 0 220.5 frames early */
        capture(inst, v, 88320);
        u = (44099 - 0.5 * 87900) / 0.5 / 220.5 - 1.0; g = 2 * u * u;                  /* 0.247 */
        CHECK(abs(v[87700] - 16000) <= 2 && abs(v[87900] - (int)lrint(16000 * g)) <= 2 && v[87990] == 0,
              "end fade at -12: %d (want %.0f), 0 from 220.5 frames before the end (%d)",
              v[87900], 16000 * g, v[87990]);
        param(inst, "transpose", "0");
        api->destroy_instance(inst);
    }

    /* ---- Crush: Move's 8-Bit (NOTES "8-Bit", Set 49) ---- */
    {
        inst = load("build/t16.wav");          /* frame i = 3i */
        char set[128];
        int crush = -1;
        static double rin[1024], rold[1024], rnew[1024];
        for (int i = 0; i < 1024; i++) rin[i] = ramp(i, 0);
        note(inst, 68);
        api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
        int16_t ref[MOVE_FRAMES_PER_BLOCK * 2];
        memcpy(ref, out, sizeof ref);
        until_silent(inst);
        param(inst, "crush_hz", "0");
        note(inst, 68);
        api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
        CHECK(memcmp(out, ref, sizeof ref) == 0, "crush 0 is off: playback unchanged");

        /* Move's levels: Set 49's ramp, its plateaus / 0.84649 */
        CHECK(fabsf(alaw8(-16000.0f) + 15840.0f) <= 2.0f, "8 bits of A-law: -16000 holds at -15841 as on Move (%.1f)", alaw8(-16000.0f));
        CHECK(fabsf(alaw8(-15500.0f) + 15178.0f) <= 2.0f, "and -15500 at -15178 (%.1f)", alaw8(-15500.0f));
        CHECK(fabsf(alaw8(-15500.0f) / alaw8(-16000.0f) - 0.958140f) < 1e-4f, "a step is 0.958140 of the one above (%.6f)",
              alaw8(-15500.0f) / alaw8(-16000.0f));
        CHECK(alaw8(15.9f) == 0.0f && fabsf(alaw8(16.0f) - 15.99f) < 0.05f && fabsf(alaw8(-48.0f) + 47.97f) < 0.05f,
              "near 0 the steps are 16 apart, truncated toward 0 (%.2f %.2f %.2f)", alaw8(15.9f), alaw8(16.0f), alaw8(-48.0f));
        CHECK(fabsf(alaw8(40000.0f) - 32768.0f) < 0.5f, "full scale is the top code (%.1f)", alaw8(40000.0f));

        param(inst, "crush_hz", "4410");       /* a new value every 10 frames */
        get(inst, "settings", set, sizeof set);
        sscanf(set, "%*d %*d %*d %*d %*d %*d %*d %d", &crush);
        CHECK(crush == 4410, "crush is settings field 8: %s", set);
        until_silent(inst);
        note(inst, 68);
        api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
        ref_crush(rin, 1024, 4410, 1, 5, rold);
        int bad = 0;
        for (int i = 0; i < MOVE_FRAMES_PER_BLOCK; i++) if (fabs(out[i * 2] - rold[i]) > 2) bad++;
        CHECK(bad == 0, "4410 Hz is Move's 8-Bit frame by frame (%d wrong, out[15] = %d vs %.1f)", bad, out[30], rold[15]);

        /* A choke: the new voice holds from its first frame, and the old one
         * fades out as the tail, its hold and low-pass going on from frame 384. */
        render(inst, 2);
        note(inst, 68);
        api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
        ref_crush(rin, 1024, 4410, 1, 5, rnew);
        bad = 0;
        for (int i = 0; i < MOVE_FRAMES_PER_BLOCK; i++) {
            double tail = i < DECLICK_FRAMES ? rold[384 + i] * (DECLICK_FRAMES - i) / DECLICK_FRAMES : 0;
            if (fabs(out[i * 2] - (rnew[i] + tail)) > 2) bad++;
        }
        CHECK(bad == 0, "a choke restarts the hold, and the tail is crushed too (%d wrong)", bad);

        /* 1 kHz: a new value from the first frame after each 44.1 (Set 49
         * pad 5), at +12 after each 22.05 (pad 14: the hold follows the pitch) */
        for (int tr = 0; tr <= 12; tr += 12) {
            char v[8];
            snprintf(v, sizeof v, "%d", tr);
            param(inst, "transpose", v);
            param(inst, "crush_hz", "1000");
            param(inst, "stop", "1");
            until_silent(inst);
            note(inst, 68);
            int16_t buf[4 * MOVE_FRAMES_PER_BLOCK];
            for (int b = 0; b < 4; b++) {
                api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
                for (int i = 0; i < MOVE_FRAMES_PER_BLOCK; i++) buf[b * MOVE_FRAMES_PER_BLOCK + i] = out[i * 2];
            }
            int jumps = 0, wrong = 0, last = -10, k = 1, r = tr ? 2 : 1;
            for (int f = 1; f < 4 * MOVE_FRAMES_PER_BLOCK; f++) {
                if (abs(buf[f] - buf[f - 1]) > 20 && f - last > 5) {
                    if (f != k * 44100 / (1000 * r) + 1) wrong++;
                    jumps++;
                    k++;
                    last = f;
                }
            }
            for (int i = 0; i < 1024; i++) rin[i] = ramp(i * r, 0);
            ref_crush(rin, 512, 1000, r, 5, rnew);
            int off = 0;
            for (int f = 0; f < 4 * MOVE_FRAMES_PER_BLOCK; f++) if (fabs(buf[f] - rnew[f]) > 2) off++;
            CHECK(wrong == 0 && jumps == (4 * MOVE_FRAMES_PER_BLOCK - 1) * r / 44 && off == 0,
                  "1 kHz at %+d st holds from the frame after each %.2f (%d of %d wrong, %d off the model)",
                  tr, 44.1 / r, wrong, jumps, off);
        }
        param(inst, "transpose", "0");
        for (int i = 0; i < 1024; i++) rin[i] = ramp(i, 0);

        /* The rate isn't rounded (Move's knob values aren't whole): 1000.6 Hz
         * holds 44.074 frames, so its 10th value comes a frame before 1 kHz's. */
        param(inst, "crush_hz", "1000.6");
        get(inst, "settings", set, sizeof set);
        sscanf(set, "%*d %*d %*d %*d %*d %*d %*d %d", &crush);
        param(inst, "stop", "1");
        until_silent(inst);
        note(inst, 68);
        render(inst, 3);
        api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
        ref_crush(rin, 512, 1000.6, 1, 5, rnew);
        bad = 0;
        for (int i = 0; i < MOVE_FRAMES_PER_BLOCK; i++) if (fabs(out[i * 2] - rnew[384 + i]) > 2) bad++;
        CHECK(bad == 0 && crush == 1001, "a fractional rate plays as given, shown rounded (%d wrong, %s)", bad, set);

        param(inst, "crush_hz", "5");
        get(inst, "settings", set, sizeof set);
        sscanf(set, "%*d %*d %*d %*d %*d %*d %*d %d", &crush);
        CHECK(crush == 1000, "crush clamps up to 1 kHz: %s", set);
        param(inst, "crush_hz", "99999");
        get(inst, "settings", set, sizeof set);
        sscanf(set, "%*d %*d %*d %*d %*d %*d %*d %d", &crush);
        CHECK(crush == 30000, "crush clamps down to 30 kHz: %s", set);
        param(inst, "crush_hz", "-5");
        get(inst, "settings", set, sizeof set);
        sscanf(set, "%*d %*d %*d %*d %*d %*d %*d %d", &crush);
        CHECK(crush == 0, "a negative crush is off: %s", set);
        api->destroy_instance(inst);

        /* The Decay's low-pass on a 1 kHz tone at 30 kHz (Set 49 pads 10-15) */
        write_tone("build/c1k.wav", 44100, 1000, 0.5);
        write_tone("build/c500.wav", 44100, 500, 0.5);
        inst = load("build/c1k.wav");
        double dry = note_rms(inst, 4410, 8820);
        param(inst, "effect", "4");
        param(inst, "crush_hz", "30000");
        param(inst, "crush_decay", "5");
        double off = note_rms(inst, 4410, 8820);
        CHECK(20 * log10(off / dry) < -0.1 && 20 * log10(off / dry) > -0.35,
              "8-Bit with Decay Off: 1 kHz about 0.2 dB down, the cut's truncation (%.2f dB)", 20 * log10(off / dry));
        param(inst, "crush_decay", "0.01");
        double shut = note_rms(inst, 4410, 8820);
        CHECK(fabs(20 * log10(shut / off) + 21.7) < 1, "Decay 10 ms: 1 kHz down 21.7 dB from 0.1 s, as on Move (%.1f dB)",
              20 * log10(shut / off));
        param(inst, "crush_decay", "1");
        double at03 = note_rms(inst, 13230, 13671);
        CHECK(20 * log10(at03 / off) < -0.3 && 20 * log10(at03 / off) > -3,
              "Decay 1 s: 1 kHz about 1 dB down at 0.3 s (cutoff ~2.7 kHz on Move; %.2f dB)", 20 * log10(at03 / off));
        api->destroy_instance(inst);
        inst = load("build/c500.wav");          /* +12: 1 kHz again, at the same time */
        param(inst, "transpose", "12");
        param(inst, "effect", "4");
        param(inst, "crush_hz", "30000");
        param(inst, "crush_decay", "1");
        double tr12 = note_rms(inst, 13230, 13671);
        CHECK(fabs(20 * log10(tr12 / at03)) < 0.3, "the Decay doesn't follow Transpose (Set 49 pad 15; %.2f dB apart)",
              20 * log10(tr12 / at03));
        api->destroy_instance(inst);
    }

    /* ---- Effects: the drum sampler's playback effects, as Move's ---- */
    {
        inst = load("build/t16.wav");          /* frame i = 3i */
        char set[256];
        int eff = -1;
        float fa = 0, fb = 0, cd = 0;
#define FX_SETTINGS() do { get(inst, "settings", set, sizeof set); \
        sscanf(set, "%*d %*d %*d %*d %*d %*d %*d %*d %*d %*d %*d %*d %d %f %f %f", &eff, &fa, &fb, &cd); } while (0)
        FX_SETTINGS();
        CHECK(eff == FX_STRETCH && fa == 1.0f && fabsf(fb - 0.1f) < 1e-6f && cd == 5.0f,
              "default: Stretch at 1.0, 8-Bit Decay Off: %s", set);
        int16_t ref[MOVE_FRAMES_PER_BLOCK * 2];
        note(inst, 68);
        api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
        memcpy(ref, out, sizeof ref);
        until_silent(inst);

        /* Plays pad 1's first block with the effect set, into out. */
#define FX_PLAY(e, v) do { param(inst, "stop", "1"); until_silent(inst); param(inst, "effect", e); \
        param(inst, "fx", v); note(inst, 68); api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK); } while (0)
        FX_PLAY("0", "1 0.3");
        CHECK(memcmp(out, ref, sizeof ref) == 0, "Stretch at Factor 1.00 plays dry");
        FX_PLAY("0", "20 0.3");                /* grain 1 starts as the dry read */
        int worst = 0;
        for (int i = 0; i < MOVE_FRAMES_PER_BLOCK * 2; i++)
            if (abs(out[i] - ref[i]) > worst) worst = abs(out[i] - ref[i]);
        CHECK(worst <= 2, "Stretch starts as the slice does (off by up to %d)", worst);
        FX_PLAY("1", "0.5 0.01");
        CHECK(memcmp(out, ref, sizeof ref) == 0, "Loop plays from the slice's start, as on Move (Set 52)");
        for (const char *e = "2345678"; *e; e++) {
            char v[2] = { *e, 0 };
            FX_PLAY(v, "0 1000");
            CHECK(memcmp(out, ref, sizeof ref) == 0, "effect %s at amount 0 plays dry", v);
        }

        param(inst, "effect", "3");
        FX_SETTINGS();
        CHECK(eff == FX_PUNCH && fa == 0.0f && fabsf(fb - 0.12016f) < 1e-6f, "a new effect starts at Move's defaults: %s", set);
        param(inst, "fx", "5 -1");
        FX_SETTINGS();
        CHECK(fa == 1.0f && fabsf(fb - 0.06f) < 1e-6f, "fx clamps to the effect's ranges: %s", set);
        param(inst, "effect", "99");
        FX_SETTINGS();
        CHECK(eff == FX_NOISE, "effect clamps to Noise: %s", set);

        /* Punch: Move's gain curve (docs/NOTES.md, "Punch"), frame by frame
         * against the model in double for 320 ms, and at three points
         * against Move's own measurements (Sets 29 and 30). */
        int bad = 0;
        for (int pass = 0; pass < 2; pass++) {
            const double amt = pass ? 1.0 : 0.25, rel = 1.0, mk = 1.0 + amt * amt * amt;
            const double len = (rel * 1000 - 35.65 * pow(rel * 1000, -0.308)) * 44.1;
            const double nn = 3.975 + 0.555 * log(rel), k = 1 - exp(-1000 / (10.434 * 44100));
            double s0 = 0, s1 = 0, at2ms = 0, at300ms = 0;
            int wrong = 0;
            FX_PLAY("3", pass ? "1 1" : "0.25 1");
            for (int t = 0; t < 320 * 441 / 10; t++) {
                if (t && t % MOVE_FRAMES_PER_BLOCK == 0) api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
                double x = t / len, u = 1 - amt * (x >= 1 ? 0 : 1 - pow(x, nn));
                s0 += k * (log(u > 0.15 ? u : 0.15) - s0);
                s1 += k * (s0 - s1);
                double dry = ramp(t, 0), want = dry * mk * exp(s1), got = out[(t % MOVE_FRAMES_PER_BLOCK) * 2];
                if (fabs(got - want) > 1.5 + 0.002 * fabs(want)) wrong++;
                if (t == 88) at2ms = got / dry / mk;
                if (t == 13230) at300ms = got / dry / mk;
            }
            bad += wrong;
            CHECK(wrong == 0, "Punch %.0f%% follows its model (%d frames wrong)", amt * 100, wrong);
            CHECK(at2ms > 0.944 && at2ms < 1.001, "Punch %.0f%% keeps the transient within 0.5 dB of the makeup (%.3f at 2 ms)",
                  amt * 100, at2ms);
            CHECK(fabs(at300ms - (pass ? 0.15 : 0.75)) < 0.01, "Punch %.0f%% ducks to %s of the makeup (%.3f at 300 ms)",
                  amt * 100, pass ? "the 0.15 floor" : "1 - Amount", at300ms);
        }
        /* Ring Mod: Move's multiplier (docs/NOTES.md, "Ring Mod"), frame
         * by frame for 200 ms against the model in double: (1 + b/4) x
         * (1 - b x depth x |parabolic sine|), b = Amount^2, the depth
         * falling 30 dB over the global Decay + 50 ms. */
        const struct { double amt, hz, dec; const char *v, *us; } rm[] = {
            { 1.0, 1000, 0.1, "1 1000", "100000" }, { 0.5, 5, 0.01, "0.5 5", "10000" },
            { 0.25, 5000, 1.0, "0.25 5000", "1000000" },
        };
        for (int i = 0; i < 3; i++) {
            int wrong = 0;
            double peak = 0;
            param(inst, "decay_us", rm[i].us);
            FX_PLAY("6", rm[i].v);
            for (int t = 0; t < 200 * 441 / 10; t++) {
                if (t && t % MOVE_FRAMES_PER_BLOCK == 0) api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
                double ph = fmod(rm[i].hz * t / 44100.0, 1.0);
                double c = ph < 0.5 ? 16 * ph * (0.5 - ph) : 16 * (ph - 0.5) * (1 - ph);
                double b = rm[i].amt * rm[i].amt, d = pow(10, -1.5 * t / 44100.0 / (rm[i].dec + 0.05));
                double want = ramp(t, 0) * (1 + b / 4) * (1 - b * d * c), got = out[(t % MOVE_FRAMES_PER_BLOCK) * 2];
                if (want > 32767) want = 32767;            /* 1.25 x the ramp's top clips */
                if (fabs(got - want) > 1.5 + 0.002 * fabs(want)) wrong++;
                if (ramp(t, 0) > 1000 && got / ramp(t, 0) > peak) peak = got / ramp(t, 0);
            }
            CHECK(wrong == 0 && fabs(peak - (1 + rm[i].amt * rm[i].amt / 4)) < 0.01,
                  "Ring Mod %s, Decay %g s follows its model (%d frames wrong, peak %.3f x dry)",
                  rm[i].v, rm[i].dec, wrong, peak);
        }
        /* Sub Osc: Move's tone (docs/NOTES.md, "Sub Osc and Noise"), frame
         * by frame for 1.5 s, the note less the same note dry, against the
         * model in double: 10^(-3.5 (1 - Amount)) x a resonator's impulse
         * response, w e^(-at) sin(wd t) / wd (a = 2 pi / Decay; past
         * critical damping w e^(-at) sinh(bt) / b), from half a frame before
         * the frame after the note on, through an 11 Hz high-pass; on past
         * the 1 s slice's end. */
        const struct { double amt, hz, dec; const char *v, *us; } so[] = {
            { 1.0, 30, 1.0, "1 30", "1000000" }, { 0.85, 60, 0.1, "0.85 60", "100000" },
            { 0.6, 120, 0.3, "0.6 120", "300000" }, { 1.0, 30, 0.01, "1 30", "10000" },
        };
        for (int i = 0; i < 4; i++) {
            param(inst, "decay_us", so[i].us);
            char dry[16];
            snprintf(dry, sizeof dry, "0 %g", so[i].hz);
            fx_pair(inst, "7", dry, so[i].v, FX_RUN_BLOCKS);
            const double g = pow(10, -3.5 * (1 - so[i].amt)) * SUB_OSC_LEVEL, al = 2 * M_PI / (so[i].dec * 44100);
            const double w = 2 * M_PI * so[i].hz / 44100, wd = sqrt(fabs(w * w - al * al)), hk = tan(M_PI * 11 / 44100);
            double x1 = 0, y1 = 0;
            int wrong = 0, checked = 0, after = 0;
            for (int t = 0; t < FX_RUN_BLOCKS * MOVE_FRAMES_PER_BLOCK; t++) {
                double x = !t ? 0 : g * w / wd * exp(-al * (t - 0.5)) * (w > al ? sin(wd * (t - 0.5)) : sinh(wd * (t - 0.5)));
                double y = (x - x1) / (1 + hk) - (hk - 1) / (1 + hk) * y1;
                x1 = x; y1 = y;
                if (fabs(fx_a_buf[t * 2] + y) > 32000) continue;       /* clipped */
                double got = fx_b_buf[t * 2] - fx_a_buf[t * 2];
                checked++;
                if (fabs(got - y) > 2 + 0.002 * fabs(y)) wrong++;
                if (t > 44200 && fabs(y) > 2 && fabs(got - y) <= 2 + 0.002 * fabs(y)) after++;
            }
            CHECK(wrong == 0 && checked > 40000, "Sub Osc %s, Decay %g s follows its model (%d of %d frames wrong)",
                  so[i].v, so[i].dec, wrong, checked);
            if (i == 0) CHECK(after > 1000, "Sub Osc sounds on past its slice (%d frames)", after);
        }
        param(inst, "decay_us", "50000");
        /* A new note fades the last tone out; "stop" does too */
        fx_record(inst, "7", "1 60", fx_b_buf, 2);
        note(inst, 68);
        render(inst, 2);
        CHECK(lc_sub_on(inst) && !((live_chopper_t *)inst)->sub_tail.on, "a new note's tone replaces the last within a block");
        param(inst, "stop", "1");
        render(inst, 1);
        CHECK(!lc_sub_on(inst), "stop fades the tone out");
        int differ;
        /* Pitch Env: Move's bend (docs/NOTES.md, "Pitch Env"), frame by
         * frame for 40 ms against the model in double: Amount x 48
         * semitones, falling to 1/1000 at Decay, one frame in on the first
         * frame. The test sound is a ramp of 3 a frame, so each frame shows
         * where it was read. */
        const struct { double amt, dec; const char *v; } pe[] = {
            { 1.0, 0.0502, "1 0.0502" }, { -1.0, 0.3, "-1 0.3" }, { 0.5, 0.005, "0.5 0.005" },
        };
        for (int i = 0; i < 3; i++) {
            int wrong = 0;
            double pos = 0;
            FX_PLAY("2", pe[i].v);
            for (int t = 0; t < 40 * 441 / 10; t++) {
                if (t && t % MOVE_FRAMES_PER_BLOCK == 0) api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
                double got = out[(t % MOVE_FRAMES_PER_BLOCK) * 2];
                if (fabs(got - 3 * pos) > 1.5 + 0.001 * 3 * pos) wrong++;
                double r = pow(2, pe[i].amt * 4 * exp(-log(1000) * (t + 1) / (pe[i].dec * 44100)));
                pos += r;
            }
            CHECK(wrong == 0, "Pitch Env %s follows its model (%d frames wrong)", pe[i].v, wrong);
        }
        FX_PLAY("5", "1 4500");                /* FM: wobbles the rate */
        differ = 0;
        for (int i = 0; i < MOVE_FRAMES_PER_BLOCK; i++) if (out[i * 2] != ref[i * 2]) differ++;
        CHECK(differ > MOVE_FRAMES_PER_BLOCK / 2, "FM bends the playback (%d differ)", differ);

        /* 8-Bit: the rate is crush_hz; Decay Off leaves the crush alone */
        param(inst, "crush_hz", "30000");
        FX_PLAY("4", "0 0");
        render(inst, 5);                        /* the 7th block: Decay's low-pass well closed */
        int16_t crushed[MOVE_FRAMES_PER_BLOCK * 2];
        memcpy(crushed, out, sizeof crushed);
        param(inst, "crush_decay", "0.01");
        FX_SETTINGS();
        CHECK(fabsf(cd - 0.01f) < 1e-6f, "8-Bit Decay is the last settings field: %s", set);
        until_silent(inst);
        note(inst, 68); render(inst, 6);
        CHECK(out[254] < crushed[254] && out[254] > crushed[254] / 2, "8-Bit Decay closes a low-pass (lags the crushed steps): %d vs %d", out[254], crushed[254]);
        param(inst, "crush_decay", "99");
        FX_SETTINGS();
        CHECK(cd == 5.0f, "8-Bit Decay clamps to Off: %s", set);
        until_silent(inst);
        note(inst, 68); render(inst, 6);
        CHECK(memcmp(out, crushed, sizeof crushed) == 0, "8-Bit Decay Off: just the crush");
        param(inst, "crush_hz", "0");

        /* A choke hands the effect to the tail: Ring Mod's sine runs on in it */
        param(inst, "effect", "6"); param(inst, "fx", "1 5000");
        note(inst, 68); render(inst, 3); note(inst, 68); render(inst, 3);
        until_silent(inst);
        api->destroy_instance(inst);
#undef FX_PLAY
#undef FX_SETTINGS
    }

    /* ---- Noise: Move's (docs/NOTES.md, "Sub Osc and Noise"). It's random,
     * so these check its levels on a steady sine, the note less its dry
     * run, its decay over Decay + 50 ms divided out. ---- */
    {
        write_tone("build/t441q.wav", 44100, 441.0, 0.25);   /* 1 s, peak 8192 */
        write_tone("build/t441qq.wav", 44100, 441.0, 0.0625);
        inst = load("build/t441q.wav");
        param(inst, "decay_us", "1000000");
        const double peak = 0.25 * 32767;
        double r100 = noise_rms(inst, "1 1000", 4410, 39690, 1.0);
        CHECK(fabs(r100 / peak - 0.568) < 0.04, "Noise at 100 %%, 1 kHz: 0.568 of the sine's peak (%.3f)", r100 / peak);
        int16_t first[MOVE_FRAMES_PER_BLOCK * 2];
        memcpy(first, fx_b_buf, sizeof first);
        noise_rms(inst, "1 1000", 0, MOVE_FRAMES_PER_BLOCK, 1.0);
        CHECK(memcmp(first, fx_b_buf, sizeof first) != 0, "Noise is new on every note");
        const struct { const char *v; double want_db; } nl[] = {
            { "0.25 1000", -36.5 }, { "0.5 1000", -21.5 }, { "0.75 1000", -10.7 },   /* Set 42 and 41 */
            { "0.05 1000", -63.3 }, { "0.15 1000", -49.8 }, { "0.3 1000", -29.8 }, { "0.4 1000", -25.5 },   /* Set 45 */
            { "1 180", 20 * log10(214.4 / 489.0) }, { "1 15000", 20 * log10(353.5 / 489.0) },   /* Set 41 */
        };
        for (int i = 0; i < 9; i++) {
            double db = 20 * log10(noise_rms(inst, nl[i].v, 4410, 39690, 1.0) / r100);
            CHECK(fabs(db - nl[i].want_db) < (i < 7 ? 0.6 : 1.0), "Noise %s: %.1f dB under 1 kHz at 100 %% (Move %.1f)",
                  nl[i].v, db, nl[i].want_db);
        }
        param(inst, "decay_us", "100000");
        double early = noise_rms(inst, "1 1000", 441, 2646, 0.1), late = noise_rms(inst, "1 1000", 4851, 7056, 0.1);
        CHECK(fabs(20 * log10(late / early)) < 1.0, "Noise falls 20 dB over Decay + 50 ms (%.2f dB off at 110-160 ms)",
              20 * log10(late / early));
        api->destroy_instance(inst);
        inst = load("build/t441qq.wav");
        param(inst, "decay_us", "1000000");
        double db = 20 * log10(noise_rms(inst, "1 1000", 4410, 39690, 1.0) / r100);
        CHECK(fabs(db + 12.04) < 0.6, "Noise follows the sound's level: a sine 12 dB down, its noise %.1f dB", db);
        api->destroy_instance(inst);
    }

    /* ---- Following Transpose (Set 47): the envelope's times and the
     * effects' frequencies follow the pitch; the release and the effects'
     * decays don't; FM's swing isn't scaled by it ---- */
    {
        inst = load("build/t16.wav");          /* frame i = 3i */
        live_chopper_t *q = (live_chopper_t *)inst;
        param(inst, "transpose", "12");
        param(inst, "attack_us", "10000");      /* 441 frames, 220.5 at +12 */
        until_silent(inst);
        note(inst, 68);
        api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
        CHECK(abs(out[200] - ramp(200, 0) * 200 / 441) <= 1, "Attack follows +12: frame 100 at 200/441 (%d, want %d)",
              out[200], ramp(200, 0) * 200 / 441);
        param(inst, "attack_us", "0");
        param(inst, "hold_us", "10000");
        param(inst, "decay_us", "10000");       /* 441 + 441 frames, 441 at +12 */
        until_silent(inst);
        note(inst, 68); render(inst, 3);
        int mid = field(inst, F_PLAYING);
        render(inst, 1);
        CHECK(mid != -1 && field(inst, F_PLAYING) == -1, "Hold + Decay follow +12: over by 441 frames (%d, %d)",
              mid, field(inst, F_PLAYING));
        param(inst, "transpose", "0");
        param(inst, "detune", "50");
        until_silent(inst);
        note(inst, 68); render(inst, 1);
        CHECK(fabs(q->env_clock - MOVE_FRAMES_PER_BLOCK * pow(2.0, 50 / 1200.0)) < 1e-9,
              "Detune counts: %.4f envelope frames in a block", q->env_clock);
        param(inst, "detune", "0");
        param(inst, "transpose", "12");
        param(inst, "gate", "1");               /* the release is 441 frames at any pitch */
        until_silent(inst);
        note(inst, 68); render(inst, 2);
        note_off(inst, 68); render(inst, 3);
        mid = field(inst, F_PLAYING);
        render(inst, 1);
        CHECK(mid != -1 && field(inst, F_PLAYING) == -1, "the Gate release doesn't follow +12 (%d, %d)",
              mid, field(inst, F_PLAYING));
        param(inst, "gate", "0");
        param(inst, "hold_us", "-1");
        param(inst, "decay_us", "300000");

        /* FM: 10 Hz at +12 is 20 Hz's swing over 2, the decay unchanged */
        fx_state_t xa, xb;
        memset(&xa, 0, sizeof xa); memset(&xb, 0, sizeof xb);
        param(inst, "effect", "5");
        double worst = 0;
        for (int t = 0; t < 20000; t++) {
            param(inst, "transpose", "12"); param(inst, "fx", "0.25 10");
            double ra = fx_rate(q, &xa, t);
            param(inst, "transpose", "0"); param(inst, "fx", "0.25 20");
            double rb = fx_rate(q, &xb, t);
            if (fabs(2.0 * (ra - 1.0) - (rb - 1.0)) > worst) worst = fabs(2.0 * (ra - 1.0) - (rb - 1.0));
        }
        CHECK(worst < 1e-6, "FM follows +12 in Freq, not in its swing or decay (off by %g)", worst);
        /* Ring Mod: 20 Hz at +12 multiplies as 40 Hz does */
        memset(&xa, 0, sizeof xa); memset(&xb, 0, sizeof xb);
        param(inst, "effect", "6");
        worst = 0;
        for (int t = 0; t < 20000; t++) {
            float la = 1, ra_ = 1, lb = 1, rb_ = 1;
            param(inst, "transpose", "12"); param(inst, "fx", "0.5 20");
            fx_frame(q, &xa, t, &la, &ra_);
            param(inst, "transpose", "0"); param(inst, "fx", "0.5 40");
            fx_frame(q, &xb, t, &lb, &rb_);
            if (fabs(la - lb) > worst) worst = fabs(la - lb);
        }
        CHECK(worst < 1e-6, "Ring Mod follows +12 in Freq, not in its decay (off by %g)", worst);
        /* Noise: Color follows, also when Transpose turns after the Color */
        param(inst, "effect", "8"); param(inst, "transpose", "0"); param(inst, "fx", "1 2000");
        float b0 = q->noise_b0, a1 = q->noise_a1, a2 = q->noise_a2;
        param(inst, "fx", "1 1000"); param(inst, "transpose", "12");
        CHECK(q->noise_b0 == b0 && q->noise_a1 == a1 && q->noise_a2 == a2, "Noise's Color follows +12");
        param(inst, "fx", "1 15000");
        CHECK(isfinite(q->noise_b0) && q->noise_a1 > -2.0f && q->noise_a1 < 2.0f,
              "Noise's Color at 30 kHz stays under Nyquist (a1 %f)", q->noise_a1);
        param(inst, "transpose", "0");
        api->destroy_instance(inst);

        /* Sub Osc: 60 Hz at +12 is the 120 Hz tone, its decay unchanged */
        write_sine("build/silent.wav", 44100, 1, 16, 1, 0.0);
        int16_t sub_a[MOVE_FRAMES_PER_BLOCK * 2 * 40], sub_b[MOVE_FRAMES_PER_BLOCK * 2 * 40];
        for (int k = 0; k < 2; k++) {
            inst = load("build/silent.wav");
            param(inst, "decay_us", "300000");
            param(inst, "effect", "7");
            param(inst, "transpose", k ? "0" : "12");
            param(inst, "fx", k ? "1 120" : "1 60");
            note(inst, 68);
            for (int b = 0; b < 40; b++) {
                api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
                memcpy((k ? sub_b : sub_a) + b * MOVE_FRAMES_PER_BLOCK * 2, out, sizeof out);
            }
            api->destroy_instance(inst);
        }
        int peak = 0;
        for (int i = 0; i < MOVE_FRAMES_PER_BLOCK * 2 * 40; i++) if (abs(sub_a[i]) > peak) peak = abs(sub_a[i]);
        CHECK(peak > 10000 && memcmp(sub_a, sub_b, sizeof sub_a) == 0,
              "Sub Osc follows +12 in Freq, not in its decay (peak %d)", peak);
    }

    /* ---- Stretch, frame by frame: Move's grains (Sets 52, 54) ---- */
    {
        /* A 1 s ramp: each output frame shows the frame read, times the
         * grain's fade and the end fade. Under Transpose a grain is
         * floor(Grain x 44100 x pitch) source frames, so ceil of that /
         * pitch output frames, and its fades count in source frames. */
        write_wav("build/sramp.wav", 44100, 1, 44100, 16);
        inst = load("build/sramp.wav");
        static int16_t got[90000];
        struct { const char *fx; double factor, grain; int tr, check_n; } cases[] = {
            { "2 0.1", 2.0, 0.1, 0, 88200 },        /* 4410-frame grains, playhead 2205 a grain */
            { "20 0.005", 20.0, 0.005, 0, 670 },    /* 220 frames, the fade out from 220.5 */
            { "2.6 0.005017", 2.6, 0.005017, 3, 4000 },   /* 221.25 x 1.189 = 263.1: 263 source, 222 output */
            { "5.5 0.06916", 5.5, 0.06916, -12, 9200 },   /* 3049.96 x 0.5: 1524 source, 3048 output */
        };
        for (int c = 0; c < 4; c++) {
            char tr[8];
            snprintf(tr, sizeof tr, "%d", cases[c].tr);
            param(inst, "stop", "1"); until_silent(inst);
            param(inst, "transpose", tr);
            param(inst, "effect", "0"); param(inst, "fx", cases[c].fx);
            note(inst, 68);
            int n = 0;
            while (n + MOVE_FRAMES_PER_BLOCK <= (int)(sizeof got / sizeof got[0])) {
                api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
                for (int i = 0; i < MOVE_FRAMES_PER_BLOCK; i++) got[n + i] = out[i * 2];
                n += MOVE_FRAMES_PER_BLOCK;
                if (field(inst, F_PLAYING) < 0) break;
            }
            double rr = pow(2.0, cases[c].tr / 12.0);
            float gf = (float)cases[c].grain * 44100.0f;
            int H = (int)ceil(floor(gf * rr) / rr - 1e-9), worst = 0, at = -1;
            for (int t = 0; t < cases[c].check_n && t < n; t++) {
                int k = t / H, j = t % H;
                double pos = (double)k * H * rr / cases[c].factor + j * rr;
                double w = (gf * rr - 1.0 - j * rr) / 44.1;
                if (k > 0 && j * rr / 44.1 < w) w = j * rr / 44.1;
                w = w > 1.0 ? 1.0 : w < 0.0 ? 0.0 : w;
                double u = (44099.0 - pos) / 441.0;
                double e = u <= 0.0 ? 0.0 : u >= 1.0 ? 1.0 : u < 0.5 ? 2 * u * u : 1 - 2 * (1 - u) * (1 - u);
                double i0 = floor(pos), fr = pos - i0;
                double v = ramp((int)i0, 0) + (ramp((int)i0 + 1, 0) - ramp((int)i0, 0)) * fr;
                int want = (int)lrint(v * w * e);
                if (abs(got[t] - want) > worst) { worst = abs(got[t] - want); at = t; }
            }
            CHECK(worst <= 1, "Stretch %s at %+d st: Move's grains frame by frame (H %d, worst %d at %d)",
                  cases[c].fx, cases[c].tr, H, worst, at);
        }
        param(inst, "transpose", "0");
        /* Factor 2, 100 ms: grain 1 reaches 0 at both ends; the voice's
         * first grain starts at full level; 20 grains, then the end. */
        param(inst, "stop", "1"); until_silent(inst);
        param(inst, "fx", "2 0.1");
        note(inst, 68);
        int n = 0;
        while (field(inst, F_PLAYING) >= 0 && n < 90000) {
            api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
            for (int i = 0; i < MOVE_FRAMES_PER_BLOCK && n + i < 90000; i++) got[n + i] = out[i * 2];
            n += MOVE_FRAMES_PER_BLOCK;
        }
        CHECK(got[0] == ramp(0, 0) && got[1] == ramp(1, 0) && got[4409] == 0 && got[4410] == 0
              && got[4410 + 22] == (int)lrint(ramp(2205 + 22, 0) * 22 / 44.1),
              "Stretch grains: full start, 0 at a boundary (%d %d %d %d)", got[1], got[4409], got[4410], got[4432]);
        CHECK(n >= 88200 && n < 88200 + 2 * MOVE_FRAMES_PER_BLOCK,
              "Stretch 2.00 ends when the playhead reaches the slice's end: %d frames", n);
        /* Move's end fade (Set 52 pad 7): 0.4073 of the read 200 frames from the end. */
        int t200 = 19 * 4410 + (44100 - 200 - 19 * 2205);
        CHECK(abs(got[t200] - (int)lrint(ramp(44100 - 200, 0) * 0.40733)) <= 2,
              "Stretch's end fade: %d at 200 frames from the end, want %d", got[t200],
              (int)lrint(ramp(44100 - 200, 0) * 0.40733));
        /* A stretch turned off mid-voice plays on from the grain's read. */
        param(inst, "stop", "1"); until_silent(inst);
        note(inst, 68); render(inst, 50);                    /* 6400 frames: grain 1, read 2205 + 1990 */
        param(inst, "fx", "1 0.1");
        api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
        CHECK(out[0] == ramp(2205 + 1990, 0) && out[2] == ramp(2205 + 1991, 0),
              "Stretch off mid-voice plays on from the grain's read (%d, want %d)", out[0], ramp(4195, 0));
        param(inst, "stop", "1"); until_silent(inst);
        api->destroy_instance(inst);
    }

    /* ---- Stretch and Loop: they change how the slice is read ---- */
    {
        write_tone("build/t441.wav", 44100, 441.0, 0.5);   /* 1 s, 100 frames a cycle */
        inst = load("build/t441.wav");
        live_chopper_t *lc = (live_chopper_t *)inst;
        int dry_x, x;
        int dry = play_count(inst, 2000, &dry_x);
        CHECK(dry >= 344 && dry <= 346 && dry_x >= 440 && dry_x <= 442, "dry: %d blocks, %d cycles", dry, dry_x);

        param(inst, "effect", "0"); param(inst, "fx", "2 0.1");
        int n = play_count(inst, 2000, &x);
        CHECK(abs(n - 2 * dry) <= 3, "Stretch 2.00 plays twice as long: %d blocks vs %d", n, dry);
        CHECK(fabs((double)x / n - (double)dry_x / dry) < 0.05 * dry_x / dry,
              "Stretch keeps the pitch: %d cycles in %d blocks", x, n);
        param(inst, "fx", "20 0.005");
        n = play_count(inst, 8000, &x);
        CHECK(abs(n - 20 * dry) <= 20, "Stretch 20.00, 5 ms grains: %d blocks", n);
        param(inst, "fx", "20 0.3");
        n = play_count(inst, 8000, &x);
        /* On Move the voice ends when the playhead (661.5 frames a grain)
         * reaches the end: 67 grains of 13230, the last 20 reading partly
         * past the end, into silence. */
        int sounded = 0;
        for (int k = 0; k < 67; k++) {
            double p = k * 661.5;
            sounded += (int)(44100 - p < 13230 ? 44100 - p : 13230);
        }
        CHECK(abs(n - 67 * 13230 / MOVE_FRAMES_PER_BLOCK) <= 3, "Stretch 20.00, 300 ms grains: %d blocks", n);
        CHECK(fabs(x - sounded * 441.0 / 44100) < 0.02 * x,
              "Stretch 20.00 keeps the pitch: %d cycles over %d frames read", x, sounded);
        param(inst, "fx", "3 0.05");            /* a choke hands the grains to the tail */
        note(inst, 68); render(inst, 50); note(inst, 68);
        CHECK(lc->tail_active && lc->tail_fx.grain_pos > 0.0, "a choked stretch fades out as a tail");
        param(inst, "stop", "1"); render(inst, 2);

        /* Loop: hold is Inf by default, so it repeats until stopped */
        param(inst, "effect", "1"); param(inst, "fx", "0 0.1");
        note(inst, 68);
        static int16_t loop_out[3 * 4410 + MOVE_FRAMES_PER_BLOCK];
        for (int f = 0; f < 3 * 4410; f += MOVE_FRAMES_PER_BLOCK) {
            api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
            for (int i = 0; i < MOVE_FRAMES_PER_BLOCK; i++) loop_out[f + i] = out[i * 2];
        }
        CHECK(memcmp(loop_out + 4411 + 400, loop_out + 2 * 4411 + 400, 4000 * sizeof(int16_t)) == 0,
              "Loop repeats the first 100 ms exactly, every 4411 frames");
        render(inst, 600);
        CHECK(field(inst, F_PLAYING) == 0 && lc->play_pos >= 0 && lc->play_pos < 4410,
              "Loop plays on past the slice's end, inside the loop (at %.1f)", lc->play_pos);

        param(inst, "fx", "0.5 0.1");           /* moves the loop live: plays on into it */
        render(inst, 250);
        CHECK(lc->play_pos >= 22050 && lc->play_pos < 22050 + 4410,
              "Offset 50%% loops from the middle (at %.1f)", lc->play_pos);
        param(inst, "fx", "1 0.5");
        render(inst, 400);
        CHECK(field(inst, F_PLAYING) == 0 && lc->play_pos >= 44100 && lc->play_pos <= 44100 + 22050
              && max_abs() == 0, "Offset 100%% loops the silence past the end, playing on (at %.1f)", lc->play_pos);

        /* A loop of 44.32 cycles: the wrap dips instead of clicking */
        param(inst, "stop", "1"); render(inst, 2);
        param(inst, "fx", "0 0.1005");
        note(inst, 68);
        int worst = 0;
        for (int b = 0; b < 200; b++) {
            api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
            if (max_step() > worst) worst = max_step();
        }
        CHECK(worst < 1400, "no click at the wrap: steps up to %d", worst);
        param(inst, "fx", "0 0.0005");          /* clamps to 10 ms */
        CHECK(fabsf(lc->fx_b - 0.01f) < 1e-6f, "Loop Length clamps to 10 ms: %f", lc->fx_b);

        /* Chop mid-loop: the new slice is the playhead's, and loops from its start */
        param(inst, "stop", "1"); render(inst, 2);
        param(inst, "fx", "0 0.1");
        note(inst, 68); render(inst, 20);       /* the first pass, at 2560 */
        note(inst, 69);
        CHECK(strcmp(slices(inst), "2:0-2560,2560-44100") == 0 && lc->play_start == 2560,
              "chop mid-loop: %s, start %d", slices(inst), lc->play_start);
        render(inst, 200);
        CHECK(field(inst, F_PLAYING) == 1 && lc->play_pos >= 2560 && lc->play_pos < 2560 + 4410,
              "and it loops in the new slice (at %.1f)", lc->play_pos);
        param(inst, "nudge", "1 0 100");        /* the playing slice's start moves */
        CHECK(lc->play_start == 2660, "a nudge moves the loop's slice start: %d", lc->play_start);
        param(inst, "stop", "1"); render(inst, 2);
        param(inst, "undo", "1");

        /* Move's wrap (Set 52), on t16 (frame i = 3i mod 30000): every frame
         * up to the loop's end is read (Offset 25 %, 100 ms: 11025 to 15435),
         * then the read goes back to the start while the old one plays on,
         * crossfading linearly over 9 ms (396.9 frames) of source time. */
        api->destroy_instance(inst);
        inst = load("build/t16.wav");
        lc = (live_chopper_t *)inst;
        static int16_t lp[70000];
#define LOOP_RUN(n) do { note(inst, 68); \
        for (int f = 0; f < (n); f += MOVE_FRAMES_PER_BLOCK) { api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK); \
            for (int i = 0; i < MOVE_FRAMES_PER_BLOCK; i++) lp[f + i] = out[i * 2]; } \
        param(inst, "stop", "1"); render(inst, 2); } while (0)
        param(inst, "effect", "1"); param(inst, "fx", "0.25 0.1");
        LOOP_RUN(25000);
        int wrap_bad = 0;
        for (int k = 0; k < 500; k++) {
            double a = k / 396.9 > 1.0 ? 1.0 : k / 396.9;
            double want = a * ramp(11025 + k, 0) + (1.0 - a) * ramp(15436 + k, 0);
            if (fabs(lp[15436 + k] - want) > 1.0) wrap_bad++;
        }
        CHECK(lp[15435] == ramp(15435, 0) && wrap_bad == 0,
              "Loop reads its end frame, then crossfades 9 ms into its start (%d frames off)", wrap_bad);
        CHECK(memcmp(lp + 15436 + 400, lp + 15436 + 4411 + 400, 3000 * sizeof(int16_t)) == 0,
              "Loop's period is Length + 1 frame, 4411 (Set 52: 13231 at 300 ms)");
        param(inst, "transpose", "12");
        LOOP_RUN(25000);
        CHECK(memcmp(lp + 10000, lp + 10000 + 2206, 3000 * sizeof(int16_t)) == 0,
              "+12: Length follows the pitch, 2206 output frames (Set 52 pad 15: 6616 at 300 ms)");
        param(inst, "transpose", "0");
        /* Past the slice's end a loop reads silence, from 2 frames before it,
         * and wraps out of it (Set 52 pad 16: Offset 90 %, 500 ms). */
        param(inst, "fx", "0.9 0.5");
        LOOP_RUN(64000);
        int quiet = 1;
        for (int i = 44099; i < 61740; i++) quiet &= lp[i] == 0;
        CHECK(lp[44098] == ramp(44098, 0) && quiet && lp[61741 + 500] != 0,
              "past the end: silent from frame 44099 until the wrap, then the loop again (%d, %d)",
              lp[44098], lp[61741 + 500]);
        api->destroy_instance(inst);
        inst = load("build/t441.wav");
        lc = (live_chopper_t *)inst;
        param(inst, "effect", "1"); param(inst, "fx", "0 0.1");

        /* The envelope still ends a loop */
        param(inst, "hold_us", "100000"); param(inst, "decay_us", "10000");
        n = play_count(inst, 2000, &x);
        CHECK(n >= 37 && n <= 39, "Trigger: Loop stops after Hold and Decay (%d blocks)", n);
        param(inst, "gate", "1");
        note(inst, 68); render(inst, 400);
        CHECK(field(inst, F_PLAYING) == 0, "Gate: Loop plays while held");
        note_off(inst, 68); render(inst, 5);
        CHECK(field(inst, F_PLAYING) == -1, "Gate: Loop stops after the release");
        api->destroy_instance(inst);
    }

    /* ---- Filter: LP12 / LP24 / HP24 / Peak after the crush ---- */
    {
        /* The default (Low-Pass 24 fully open) and any low-pass at 22 kHz
         * play bit-identical to no filter, at any resonance. */
        inst = load("build/t16.wav");
        note(inst, 68);
        render(inst, 3);
        api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
        int16_t ref[MOVE_FRAMES_PER_BLOCK * 2];
        memcpy(ref, out, sizeof ref);
        param(inst, "stop", "1");
        render(inst, 2);
        param(inst, "filter_res", "900");
        note(inst, 68);
        render(inst, 3);
        api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
        CHECK(memcmp(out, ref, sizeof ref) == 0, "LP24 at 22 kHz, resonance 0.9: bypassed, bit-identical");
        param(inst, "stop", "1");
        render(inst, 2);
        param(inst, "filter_type", "0");
        note(inst, 68);
        render(inst, 3);
        api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
        CHECK(memcmp(out, ref, sizeof ref) == 0, "LP12 at 22 kHz: bypassed, bit-identical");

        /* Settings fields 9-12, and the params clamp to Move's ranges */
        char set[128];
        int ft = -1, fh = -1, fr = -1, fp = -1;
        param(inst, "filter_type", "9");
        param(inst, "filter_hz10", "5");
        param(inst, "filter_res", "5000");
        param(inst, "filter_peak_db10", "500");
        get(inst, "settings", set, sizeof set);
        sscanf(set, "%*d %*d %*d %*d %*d %*d %*d %*d %d %d %d %d", &ft, &fh, &fr, &fp);
        CHECK(ft == 3 && fh == 300 && fr == 900 && fp == 120, "filter clamps high, settings fields 9-12: %s", set);
        param(inst, "filter_type", "-1");
        param(inst, "filter_hz10", "999999");
        param(inst, "filter_res", "-3");
        param(inst, "filter_peak_db10", "-500");
        get(inst, "settings", set, sizeof set);
        sscanf(set, "%*d %*d %*d %*d %*d %*d %*d %*d %d %d %d %d", &ft, &fh, &fr, &fp);
        CHECK(ft == 0 && fh == 220000 && fr == 0 && fp == -120, "filter clamps low: %s", set);

        /* Resonance 0.9 on a near full-scale sawtooth, the cutoff jumping
         * across the range every block: the state stays finite and bounded. */
        live_chopper_t *lc = (live_chopper_t *)inst;
        param(inst, "filter_res", "900");
        param(inst, "gain_db10", "240");
        int blown = 0;
        for (int type = FILTER_LP12; type <= FILTER_PEAK; type++) {
            char v[8];
            snprintf(v, sizeof v, "%d", type);
            param(inst, "filter_type", v);
            param(inst, "filter_peak_db10", "120");
            note(inst, 68);
            for (int b = 0; b < 100; b++) {
                param(inst, "filter_hz10", b % 2 ? "300" : "200000");
                render(inst, 1);
                for (int s = 0; s < 2; s++) {
                    for (int c = 0; c < 2; c++) {
                        float a = lc->filter.ic1[s][c], z = lc->filter.ic2[s][c];
                        if (!isfinite(a) || !isfinite(z) || fabsf(a) > 1e7f || fabsf(z) > 1e7f) blown++;
                    }
                }
            }
        }
        CHECK(blown == 0, "resonance 0.9 under a fast sweep stays finite and bounded (%d bad)", blown);
        param(inst, "gain_db10", "0");

        /* Peak ignores the resonance */
        param(inst, "stop", "1");
        render(inst, 2);
        param(inst, "filter_type", "3");
        param(inst, "filter_hz10", "10000");
        param(inst, "filter_peak_db10", "60");
        param(inst, "filter_res", "0");
        render(inst, 1);
        note(inst, 68);
        render(inst, 3);
        api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
        memcpy(ref, out, sizeof ref);
        param(inst, "stop", "1");
        render(inst, 2);
        param(inst, "filter_res", "900");
        render(inst, 1);
        note(inst, 68);
        render(inst, 3);
        api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
        CHECK(memcmp(out, ref, sizeof ref) == 0, "Peak's output doesn't change with resonance");
        api->destroy_instance(inst);

        /* Responses, against the bypassed default */
        write_tone("build/f50.wav", 88200, 50, 0.5);
        write_tone("build/f100.wav", 88200, 100, 0.5);
        write_tone("build/f1k.wav", 88200, 1000, 0.5);
        write_tone("build/f5k.wav", 88200, 5000, 0.5);
        write_tone("build/f1kq.wav", 88200, 1000, 0.1);     /* room for a 12 dB boost */
        double db;
        db = filter_db("build/f5k.wav", FILTER_LP12, 5000, 0, 0);
        CHECK(db <= -20, "LP12 at 500 Hz cuts 5 kHz by 20 dB or more (%.1f dB)", db);
        db = filter_db("build/f100.wav", FILTER_LP12, 5000, 0, 0);
        CHECK(fabs(db) <= 1, "LP12 at 500 Hz passes 100 Hz within 1 dB (%.1f dB)", db);
        db = filter_db("build/f5k.wav", FILTER_LP24, 5000, 0, 0);
        CHECK(db <= -40, "LP24 at 500 Hz cuts 5 kHz by 40 dB or more (%.1f dB)", db);
        db = filter_db("build/f100.wav", FILTER_LP24, 5000, 0, 0);
        CHECK(fabs(db) <= 1, "LP24 at 500 Hz passes 100 Hz within 1 dB (%.1f dB)", db);
        db = filter_db("build/f100.wav", FILTER_HP24, 5000, 0, 0);
        CHECK(db <= -30, "HP24 at 500 Hz cuts 100 Hz by 30 dB or more (%.1f dB)", db);
        db = filter_db("build/f5k.wav", FILTER_HP24, 5000, 0, 0);
        CHECK(fabs(db) <= 1, "HP24 at 500 Hz passes 5 kHz within 1 dB (%.1f dB)", db);
        db = filter_db("build/f1kq.wav", FILTER_PEAK, 10000, 0, 120);
        CHECK(fabs(db - 12) <= 0.5, "Peak +12 dB at 1 kHz boosts 1 kHz by 12 dB (%.1f dB)", db);
        db = filter_db("build/f1k.wav", FILTER_PEAK, 10000, 0, -120);
        CHECK(fabs(db + 12) <= 0.5, "Peak -12 dB at 1 kHz cuts 1 kHz by 12 dB (%.1f dB)", db);
        db = filter_db("build/f50.wav", FILTER_PEAK, 10000, 0, 120);
        CHECK(fabs(db) <= 1, "Peak at 1 kHz leaves 50 Hz within 1 dB (%.1f dB)", db);
        db = filter_db("build/f1kq.wav", FILTER_LP12, 10000, 900, 0);
        CHECK(db >= 12, "resonance 0.9 peaks at the cutoff (%.1f dB)", db);

        /* Move's filter (Sets 57-58), at the cutoff: Resonance 0 is
         * critically damped, -6 dB a stage; the resonance's Q is
         * 0.5 + 2 r / (1 - r); a 24 dB type's second stage is damped
         * 1 + k / 2; Peak is a Q 0.6 bell, wider for a boost than a cut
         * an octave off. Values from the bilinear model. */
        write_tone("build/f1kqq.wav", 88200, 1000, 0.02);   /* room for +25 dB */
        write_tone("build/f2kq.wav", 88200, 2000, 0.1);
        struct { const char *path; int type, hz10, res, pk; double want; const char *what; } mv[] = {
            { "build/f1k.wav",   FILTER_LP12, 10000,   0,    0,  -6.02, "LP12, Resonance 0" },
            { "build/f1k.wav",   FILTER_LP24, 10000,   0,    0, -12.04, "LP24, Resonance 0" },
            { "build/f1k.wav",   FILTER_HP24, 10000,   0,    0, -12.04, "HP24, Resonance 0" },
            { "build/f1kq.wav",  FILTER_LP12, 10000, 500,    0,   7.96, "LP12, Resonance 0.5 (Q 2.5)" },
            { "build/f1kqq.wav", FILTER_LP24, 10000, 900,    0,  25.11, "LP24, Resonance 0.9" },
            { "build/f1kqq.wav", FILTER_HP24, 10000, 900,    0,  25.11, "HP24, Resonance 0.9" },
            { "build/f2kq.wav",  FILTER_PEAK, 10000,   0,  120,   9.61, "Peak +12 dB, an octave up" },
            { "build/f2kq.wav",  FILTER_PEAK, 10000,   0, -120,  -3.13, "Peak -12 dB, an octave up" },
        };
        for (int i = 0; i < (int)(sizeof mv / sizeof mv[0]); i++) {
            db = filter_db(mv[i].path, mv[i].type, mv[i].hz10, mv[i].res, mv[i].pk);
            CHECK(fabs(db - mv[i].want) <= 0.1, "Move's filter: %s at 1 kHz, %.2f dB (want %.2f)",
                  mv[i].what, db, mv[i].want);
        }

        /* Crush, then filter: a low-pass smooths the crushed steps. */
        write_tone("build/f200.wav", 88200, 200, 0.5);
        inst = load("build/f200.wav");
        param(inst, "crush_hz", "1000");
        filtered_rms(inst, FILTER_LP24, FILTER_HZ10_MAX, 0, 0);
        int crushed = max_step();
        filtered_rms(inst, FILTER_LP12, 10000, 0, 0);
        int smoothed = max_step();
        CHECK(crushed > 1000 && smoothed * 4 < crushed, "a low-pass after the crush smooths its steps (%d -> %d)",
              crushed, smoothed);
        api->destroy_instance(inst);

        /* A choke hands the filter state to the tail, so it carries on
         * instead of restarting from silence (a jump). */
        inst = load("build/f50.wav");
        param(inst, "filter_type", "0");
        param(inst, "filter_hz10", "5000");
        render(inst, 1);
        note(inst, 68);
        render(inst, 4);
        api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
        int last = out[(MOVE_FRAMES_PER_BLOCK - 1) * 2];
        note(inst, 68);
        api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
        CHECK(abs(last) > 8000 && abs(out[0] - last) < 400, "a choke tail keeps the filter state (%d -> %d)",
              last, out[0]);
        api->destroy_instance(inst);
    }

    /* ---- normalize_gain: the gain that puts the peak at 0 dBFS ---- */
    {
        struct { const char *path; int ch, bits, fmt; double amp; } cases[] = {
            { "build/n16.wav", 1, 16, 1, 0.25 },
            { "build/n24.wav", 2, 24, 1, 0.25 },
            { "build/nf32.wav", 2, 32, 3, 0.25 },
            { "build/nf32hot.wav", 1, 32, 3, 2.0 },     /* float above full scale */
        };
        for (int k = 0; k < 4; k++) {
            write_sine(cases[k].path, 20000, cases[k].ch, cases[k].bits, cases[k].fmt, cases[k].amp);
            double peak = file_peak(cases[k].path, cases[k].fmt, cases[k].bits);
            double full = cases[k].fmt == 3 ? 1.0 : 1.0 - 1.0 / (1 << (cases[k].bits - 1));
            double exact = 200 * log10(full / peak);
            inst = load(cases[k].path);
            char g[32];
            get(inst, "normalize_gain", g, sizeof g);
            int got = atoi(g);
            CHECK(got <= exact + 1e-6 && got > exact - 1, "%s: normalize_gain %s, exact %.2f (rounded down)", cases[k].path, g, exact);
            api->destroy_instance(inst);
        }
        FILE *nf = fopen("build/nneg.wav", "wb");          /* -32768 is full scale */
        fwrite("RIFF", 1, 4, nf); wr32(nf, 36 + 4); fwrite("WAVE", 1, 4, nf);
        fwrite("fmt ", 1, 4, nf); wr32(nf, 16); wr16(nf, 1); wr16(nf, 1);
        wr32(nf, 44100); wr32(nf, 88200); wr16(nf, 2); wr16(nf, 16);
        fwrite("data", 1, 4, nf); wr32(nf, 4); wr16(nf, -32768); wr16(nf, 100);
        fclose(nf);
        inst = load("build/nneg.wav");
        char g[32];
        get(inst, "normalize_gain", g, sizeof g);
        CHECK(strcmp(g, "-1") == 0, "-32768 peak: normalize_gain %s (just under 0 dB)", g);
        api->destroy_instance(inst);
        write_sine("build/nsilent.wav", 1000, 1, 16, 1, 0.0);
        inst = load("build/nsilent.wav");
        get(inst, "normalize_gain", g, sizeof g);
        CHECK(strcmp(g, "silent") == 0, "silent file: normalize_gain %s", g);
        api->destroy_instance(inst);
    }

    /* ---- Slice export applies the gain ---- */
    {
        mkdir("build/gexp", 0755);
        struct { const char *src; int ch, bits, fmt; } cases[] = {
            { "build/n24.wav", 2, 24, 1 },
            { "build/nf32.wav", 2, 32, 3 },
        };
        for (int k = 0; k < 2; k++) {
            int bits = cases[k].bits, fmt = cases[k].fmt;
            inst = load(cases[k].src);
            remove("build/gexp/g 01.wav");
            param(inst, "gain_db10", "130");                /* +13 dB: 0.25 -> 1.12, clips in PCM */
            char st[64];
            get(inst, "export_result", st, sizeof st);
            param(inst, "export_slices", "build/gexp/g");
            for (int t = 0; t < 400; t++) {
                get(inst, "export_result", st, sizeof st);
                if (strcmp(st, "1 1 1") == 0) break;
                usleep(5000);
            }
            CHECK(strcmp(st, "1 1 1") == 0, "%s: gained export done: %s", cases[k].src, st);
            long sl = 0, dl = 0;
            uint8_t *sb = read_file(cases[k].src, &sl), *db = read_file("build/gexp/g 01.wav", &dl);
            CHECK(sb && db && sl == dl && memcmp(sb + 8, db + 8, 36) == 0, "%s: same format and length", cases[k].src);
            if (sb && db && sl == dl) {
                double g = pow(10, 0.65), worst = 0, lsb = fmt == 3 ? 1e-6 : 1.0 / (1 << (bits - 1));
                int clipped = 0;
                for (long i = 44; i + bits / 8 <= sl; i += bits / 8) {
                    double want = read_native(sb + i, fmt, bits) * g, got = read_native(db + i, fmt, bits);
                    if (fmt == 1 && fabs(want) >= 1.0 - lsb) { clipped++; continue; }
                    double e = fabs(got - want);
                    if (e > worst) worst = e;
                }
                CHECK(worst <= lsb, "%s: slice samples scaled by +13 dB (worst %g)", cases[k].src, worst);
                if (fmt == 1) CHECK(clipped > 0, "%s: 0.25 x 4.47 clips in PCM (%d clipped)", cases[k].src, clipped);
            }
            free(sb); free(db);
            param(inst, "gain_db10", "-700");
            remove("build/gexp/s 01.wav");
            param(inst, "export_slices", "build/gexp/s");
            for (int t = 0; t < 400; t++) {
                get(inst, "export_result", st, sizeof st);
                if (strcmp(st, "2 2 1") == 0) break;
                usleep(5000);
            }
            db = read_file("build/gexp/s 01.wav", &dl);
            double low = 0;
            for (long i = 44; db && i + bits / 8 <= dl; i += bits / 8) low = fmax(low, fabs(read_native(db + i, fmt, bits)));
            double lsb = fmt == 3 ? 1e-9 : 1.0 / (1 << (bits - 1));
            CHECK(db && dl == sl && fabs(low - 0.25 * pow(10, -3.5)) <= lsb, "%s: -70 dB export peaks at %g", cases[k].src, low);
            free(db);
            api->destroy_instance(inst);
        }
    }

    /* ---- Channels: rewrite as 1 channel (mean, left or right) in place ---- */
    {
        struct { const char *path; int bits, fmt; } fmts[] = {
            { "build/c16.wav", 16, 1 }, { "build/c24.wav", 24, 1 }, { "build/cf32.wav", 32, 3 },
        };
        const char *modes[] = { "mono", "left", "right" };
        for (int k = 0; k < 3; k++) {
            for (int m = 0; m < 3; m++) {
                const char *path = fmts[k].path;
                int bits = fmts[k].bits, fmt = fmts[k].fmt, bps = bits / 8;
                write_sine(path, 20000, 2, bits, fmt, 0.5);  /* L = sin(x), R = sin(x + 1) */
                chmod(path, 0640);
                long ol = 0;
                uint8_t *ob = read_file(path, &ol);
                inst = load(path);
                note(inst, 68); render(inst, 40); note(inst, 69);     /* chop: 2 slices */
                char before[128];
                snprintf(before, sizeof before, "%s", slices(inst));
                int depth = field(inst, F_UNDO_DEPTH);
                note(inst, 68); render(inst, 2);                      /* playing through the swap */
                int status = convert(inst, modes[m]);
                CHECK(status == CONV_OK, "%s %s: converted (status %d)", path, modes[m], status);
                long nl = 0;
                uint8_t *nb = read_file(path, &nl);
                CHECK(nb && nl == 44 + 20000L * bps, "%s %s: 1-channel size %ld", path, modes[m], nl);
                if (ob && nb && nl == 44 + 20000L * bps) {
                    CHECK(rd_u16(nb + 22) == 1 && rd_u16(nb + 32) == bps && rd_u32(nb + 28) == 44100u * (uint32_t)bps &&
                          rd_u32(nb + 40) == 20000u * (uint32_t)bps && rd_u32(nb + 4) == (uint32_t)(nl - 8),
                          "%s %s: header says 1 channel", path, modes[m]);
                    CHECK(rd_u16(nb + 20) == fmt && rd_u16(nb + 34) == bits && rd_u32(nb + 24) == 44100, "%s %s: format kept", path, modes[m]);
                    double worst = 0, lsb = fmt == 3 ? 1e-6 : 1.0 / (1 << (bits - 1));
                    for (long i = 0; i < 20000; i++) {
                        double l = read_native(ob + 44 + i * 2 * bps, fmt, bits);
                        double r = read_native(ob + 44 + i * 2 * bps + bps, fmt, bits);
                        double want = m == 0 ? (l + r) / 2 : m == 1 ? l : r;
                        double e = fabs(read_native(nb + 44 + i * bps, fmt, bits) - want);
                        if (e > worst) worst = e;
                    }
                    CHECK(worst <= lsb, "%s %s: samples are the %s (worst error %g)", path, modes[m], modes[m], worst);
                }
                free(ob); free(nb);
                struct stat st;
                CHECK(stat(path, &st) == 0 && (st.st_mode & 0777) == 0640, "%s %s: permissions kept", path, modes[m]);
                char tmp[600], ch[16];
                snprintf(tmp, sizeof tmp, "%s.convert-tmp", path);
                CHECK(!exists(tmp), "%s %s: no temp file left", path, modes[m]);
                CHECK(strcmp(before, slices(inst)) == 0, "%s %s: slices kept (%s -> %s)", path, modes[m], before, slices(inst));
                CHECK(field(inst, F_UNDO_DEPTH) == depth, "%s %s: undo history kept", path, modes[m]);
                CHECK(field(inst, F_PLAYING) == 0, "%s %s: the voice keeps playing", path, modes[m]);
                get(inst, "channels", ch, sizeof ch);
                CHECK(strcmp(ch, "1") == 0, "%s %s: now 1 channel (%s)", path, modes[m], ch);
                if (k == 0) {
                    /* Both outputs now play the one channel */
                    until_silent(inst);
                    note(inst, 68);
                    api->render_block(inst, out, MOVE_FRAMES_PER_BLOCK);
                    double x = 20 * 0.05, l = 0.5 * sin(x), r = 0.5 * sin(x + 1);
                    int16_t want = (int16_t)lrint(32768 * (m == 0 ? (l + r) / 2 : m == 1 ? l : r));
                    CHECK(out[40] == out[41] && abs(out[40] - want) <= 1, "%s: playback is the %s on both sides (%d %d, want %d)", path, modes[m], out[40], out[41], want);
                }
                /* Already 1 channel: nothing written */
                struct stat st2;
                stat(path, &st);
                CHECK(convert(inst, "left") == CONV_ALREADY_MONO, "%s %s: then already mono", path, modes[m]);
                CHECK(stat(path, &st2) == 0 && st2.st_ino == st.st_ino, "%s %s: mono file left alone", path, modes[m]);
                api->destroy_instance(inst);
            }
        }

        /* WAVE_FORMAT_EXTENSIBLE stereo: the copy says centre */
        FILE *ef = fopen("build/cext.wav", "wb");
        int frames = 1000, data = frames * 4;
        fwrite("RIFF", 1, 4, ef); wr32(ef, 4 + 8 + 40 + 8 + data); fwrite("WAVE", 1, 4, ef);
        fwrite("fmt ", 1, 4, ef); wr32(ef, 40); wr16(ef, 0xFFFE); wr16(ef, 2);
        wr32(ef, 44100); wr32(ef, 44100 * 4); wr16(ef, 4); wr16(ef, 16);
        wr16(ef, 22); wr16(ef, 16); wr32(ef, 0x3);                 /* cbSize, valid bits, FL|FR */
        wr16(ef, 1); wr16(ef, 0); wr32(ef, 0x00100000); wr32(ef, 0xAA000080); wr32(ef, 0x719B3800); /* PCM GUID */
        fwrite("data", 1, 4, ef); wr32(ef, data);
        for (int i = 0; i < frames; i++) { wr16(ef, 1000); wr16(ef, 3000); }
        fclose(ef);
        inst = load("build/cext.wav");
        CHECK(convert(inst, "mono") == CONV_OK, "extensible stereo converts");
        long el = 0;
        uint8_t *eb = read_file("build/cext.wav", &el);
        CHECK(eb && el == 12 + 8 + 40 + 8 + frames * 2 && rd_u16(eb + 20) == 0xFFFE && rd_u16(eb + 22) == 1 &&
              rd_u16(eb + 32) == 2 && rd_u32(eb + 40) == 0x4 && (int16_t)rd_u16(eb + 68) == 2000,
              "extensible: 1 channel, centre mask, mean sample (%ld bytes)", el);
        free(eb);
        api->destroy_instance(inst);

        /* A mono source is left alone */
        write_sine("build/cmono.wav", 1000, 1, 16, 1, 0.5);
        inst = load("build/cmono.wav");
        char ch[16];
        get(inst, "channels", ch, sizeof ch);
        CHECK(strcmp(ch, "1") == 0, "mono file reports 1 channel (%s)", ch);
        CHECK(convert(inst, "mono") == CONV_ALREADY_MONO, "mono source: already mono");
        api->destroy_instance(inst);

        /* Can't write next to it: the original is left as it was */
        if (geteuid() != 0) {
            mkdir("build/cro", 0755);
            write_sine("build/cro/q.wav", 2000, 2, 16, 1, 0.5);
            inst = load("build/cro/q.wav");
            chmod("build/cro", 0555);
            CHECK(convert(inst, "left") == CONV_FAILED, "unwritable folder fails");
            long ql = 0;
            free(read_file("build/cro/q.wav", &ql));
            CHECK(ql == 44 + 2000 * 4, "failed convert leaves the stereo original (%ld bytes)", ql);
            get(inst, "channels", ch, sizeof ch);
            CHECK(strcmp(ch, "2") == 0, "failed convert keeps playing stereo");
            chmod("build/cro", 0755);
            api->destroy_instance(inst);
        }

        /* No "loading" while the converted copy waits to be swapped in */
        {
            write_sine("build/cst.wav", 4000, 2, 16, 1, 0.5);
            inst = load("build/cst.wav");
            note(inst, 68); render(inst, 20); note(inst, 69);
            param(inst, "convert_channels", "mono");
            live_chopper_t *lc = inst;
            for (int t = 0; t < 400 && !atomic_load(&lc->incoming); t++) usleep(5000);
            char st[64];
            get(inst, "status", st, sizeof st);
            CHECK(atomic_load(&lc->incoming) && strncmp(st, "ready", 5) == 0, "status while the copy waits: %s", st);
            render(inst, 1);
            get(inst, "status", st, sizeof st);
            CHECK(strncmp(st, "ready", 5) == 0, "status after the swap: %s", st);
            api->destroy_instance(inst);
        }

        /* A conversion of a file that was replaced meanwhile is dropped */
        {
            write_sine("build/csa.wav", 2000, 2, 16, 1, 0.5);
            write_sine("build/csb.wav", 2000, 2, 16, 1, 0.3);
            inst = load("build/csa.wav");
            live_chopper_t *lc = inst;
            param(inst, "file_path", "build/csb.wav");
            for (int t = 0; t < 400 && !atomic_load(&lc->incoming); t++) usleep(5000);
            param(inst, "convert_channels", "mono");      /* still of A: B isn't taken yet */
            for (int t = 0; t < 400 && atomic_load(&lc->conv_done_seq) != 1; t++) { render(inst, 1); usleep(5000); }
            render(inst, 4);
            char ch[16], st[64];
            get(inst, "channels", ch, sizeof ch);
            get(inst, "status", st, sizeof st);
            CHECK(lc->current && strcmp(lc->current->path, "build/csb.wav") == 0 && strcmp(ch, "2") == 0 &&
                  strncmp(st, "ready 2000", 10) == 0,
                  "stale conversion dropped: playing %s, %s channels, %s", lc->current ? lc->current->path : "-", ch, st);
            long al = 0;
            uint8_t *ab = read_file("build/csa.wav", &al);
            CHECK(ab && al == 44 + 2000 * 2 && rd_u16(ab + 22) == 1, "stale conversion still rewrote A (%ld bytes)", al);
            free(ab);
            api->destroy_instance(inst);
        }

        /* The converted file won't load: the original and the audio stay */
        {
            write_sine("build/clf.wav", 2000, 2, 16, 1, 0.5);
            long ol = 0, nl = 0;
            uint8_t *ob = read_file("build/clf.wav", &ol);
            inst = load("build/clf.wav");
            test_fail_convert_load = 1;
            CHECK(convert(inst, "mono") == CONV_FAILED, "load failure reports failed");
            test_fail_convert_load = 0;
            uint8_t *nb = read_file("build/clf.wav", &nl);
            CHECK(ob && nb && nl == ol && memcmp(ob, nb, (size_t)ol) == 0, "load failure leaves the original");
            CHECK(!exists("build/clf.wav.convert-tmp"), "load failure leaves no temp file");
            char ch[16];
            get(inst, "channels", ch, sizeof ch);
            CHECK(strcmp(ch, "2") == 0, "load failure keeps playing stereo (%s)", ch);
            free(ob); free(nb);
            api->destroy_instance(inst);
        }

        /* Data chunk longer than the file: converts the frames that are there */
        {
            write_sine("build/ctr.wav", 3000, 2, 16, 1, 0.5);
            FILE *tf = fopen("build/ctr.wav", "r+b");
            fseek(tf, 4, SEEK_SET); wr32(tf, 36 + 3000 * 4 + 4000);
            fseek(tf, 40, SEEK_SET); wr32(tf, 3000 * 4 + 4000);
            fclose(tf);
            inst = load("build/ctr.wav");
            note(inst, 68); render(inst, 20); note(inst, 69);
            char before[128];
            snprintf(before, sizeof before, "%s", slices(inst));
            CHECK(convert(inst, "left") == CONV_OK, "truncated file converts");
            long tl = 0;
            uint8_t *tb = read_file("build/ctr.wav", &tl);
            CHECK(tb && tl == 44 + 3000 * 2 && rd_u32(tb + 40) == 3000 * 2 && rd_u32(tb + 4) == (uint32_t)(tl - 8),
                  "truncated: 3000 frames written, header fixed (%ld bytes)", tl);
            CHECK(strcmp(before, slices(inst)) == 0, "truncated: slices kept (%s -> %s)", before, slices(inst));
            free(tb);
            api->destroy_instance(inst);
        }

        /* Other chunks are kept, per-channel ones dropped */
        {
            int frames = 500;
            FILE *cf = fopen("build/cchunks.wav", "wb");
            fwrite("RIFF", 1, 4, cf); wr32(cf, 4 + 24 + 16 + 32 + 8 + frames * 4 + 36); fwrite("WAVE", 1, 4, cf);
            fwrite("fmt ", 1, 4, cf); wr32(cf, 16); wr16(cf, 1); wr16(cf, 2);
            wr32(cf, 44100); wr32(cf, 44100 * 4); wr16(cf, 4); wr16(cf, 16);
            fwrite("LIST", 1, 4, cf); wr32(cf, 7); fwrite("INFOabc", 1, 7, cf); fputc(0, cf);  /* odd: padded */
            fwrite("PEAK", 1, 4, cf); wr32(cf, 24); for (int i = 0; i < 24; i++) fputc(i, cf);
            fwrite("data", 1, 4, cf); wr32(cf, frames * 4);
            for (int i = 0; i < frames; i++) { wr16(cf, 1000); wr16(cf, 3000); }
            fwrite("cue ", 1, 4, cf); wr32(cf, 28); for (int i = 0; i < 28; i++) fputc(100 + i, cf);
            fclose(cf);
            inst = load("build/cchunks.wav");
            CHECK(convert(inst, "mono") == CONV_OK, "file with extra chunks converts");
            long cl = 0;
            uint8_t *cb = read_file("build/cchunks.wav", &cl);
            long want = 12 + 24 + 16 + 8 + frames * 2 + 36;
            int ok = cb && cl == want && rd_u32(cb + 4) == (uint32_t)(cl - 8) &&
                     memcmp(cb + 36, "LIST", 4) == 0 && rd_u32(cb + 40) == 7 && memcmp(cb + 44, "INFOabc", 7) == 0 &&
                     memcmp(cb + 52, "data", 4) == 0 && rd_u32(cb + 56) == (uint32_t)frames * 2 &&
                     (int16_t)rd_u16(cb + 60) == 2000 && memcmp(cb + 60 + frames * 2, "cue ", 4) == 0 &&
                     rd_u32(cb + 64 + frames * 2) == 28 && cb[68 + frames * 2] == 100 && cb[cl - 1] == 127;
            CHECK(ok, "chunks: LIST and cue kept, PEAK dropped (%ld bytes, want %ld)", cl, want);
            free(cb);
            char ch[16];
            get(inst, "channels", ch, sizeof ch);
            CHECK(strcmp(ch, "1") == 0, "chunks: playing the 1-channel copy (%s)", ch);
            api->destroy_instance(inst);
        }

        /* A symlink stays a link; its target is converted */
        {
            write_sine("build/ctarget.wav", 1000, 2, 16, 1, 0.5);
            remove("build/clink.wav");
            CHECK(symlink("ctarget.wav", "build/clink.wav") == 0, "make symlink");
            inst = load("build/clink.wav");
            CHECK(convert(inst, "right") == CONV_OK, "symlinked sample converts");
            struct stat lst;
            CHECK(lstat("build/clink.wav", &lst) == 0 && S_ISLNK(lst.st_mode), "symlink still a link");
            long sl = 0;
            uint8_t *sb = read_file("build/ctarget.wav", &sl);
            CHECK(sb && sl == 44 + 1000 * 2 && rd_u16(sb + 22) == 1, "symlink target converted (%ld bytes)", sl);
            CHECK(!exists("build/ctarget.wav.convert-tmp") && !exists("build/clink.wav.convert-tmp"), "symlink: no temp file left");
            char fp[600];
            get(inst, "file_path", fp, sizeof fp);
            CHECK(strcmp(fp, "build/clink.wav") == 0 && strcmp(((live_chopper_t *)inst)->current->path, "build/clink.wav") == 0,
                  "symlink: still playing the link's path (%s)", fp);
            free(sb);
            api->destroy_instance(inst);
        }

        /* Hard links: refused, nothing written */
        {
            write_sine("build/chard.wav", 1000, 2, 16, 1, 0.5);
            remove("build/chard2.wav");
            CHECK(link("build/chard.wav", "build/chard2.wav") == 0, "make hard link");
            struct stat h1, h2;
            stat("build/chard.wav", &h1);
            inst = load("build/chard.wav");
            CHECK(convert(inst, "mono") == CONV_LINKED, "hard-linked sample refused");
            long hl = 0;
            free(read_file("build/chard2.wav", &hl));
            CHECK(stat("build/chard.wav", &h2) == 0 && h2.st_ino == h1.st_ino && h2.st_nlink == 2 && hl == 44 + 1000 * 4,
                  "hard links left alone (%ld bytes)", hl);
            CHECK(!exists("build/chard.wav.convert-tmp"), "hard link: no temp file left");
            char ch[16];
            get(inst, "channels", ch, sizeof ch);
            CHECK(strcmp(ch, "2") == 0, "hard link: still stereo (%s)", ch);
            api->destroy_instance(inst);
        }
    }

    /* ---- Bad file ---- */
    FILE *f = fopen("build/bad.wav", "wb"); fputs("not a wav", f); fclose(f);
    inst = load("build/bad.wav");
    get(inst, "status", st, sizeof st);
    char err[64];
    get(inst, "error", err, sizeof err);
    CHECK(strncmp(st, "error", 5) == 0 && strcmp(err, "Not a WAV file") == 0, "bad file: %s / %s", st, err);
    api->destroy_instance(inst);

    printf(failures ? "%d FAILED\n" : "all checks passed\n", failures);
    return failures ? 1 : 0;
}
