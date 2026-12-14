/*
 * as_cli.c - acuens-synth, the headless audio factory.
 *
 *   acuens-synth list
 *   acuens-synth render <preset|file.asynth> -o <out.wav|-> [--ui none|otp|beam|entropy|ui|custom]
 *                [--format wav24|wav32|raw-f32] [--lufs -12.8] [--tp -1.36] [--diagnostic]
 *                [--verify-sync] [--threads N]
 *   acuens-synth render-pack <out_dir> [--ui otp] [--threads N]
 *   acuens-synth analyze <in.wav> [--json]
 *   acuens-synth score <preset>
 *   acuens-synth bench [--threads N] [--runs N]
 *   acuens-synth --version | --help
 *
 * Exit status: 0 success, 1 error, 2 usage, 3 a verification failed.
 *
 * MIT License. See LICENSE.
 */
#include "as_os.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "acuens_synth.h"

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#endif

#if defined(_WIN32)
#define AS_PLATFORM "windows"
#elif defined(__APPLE__)
#define AS_PLATFORM "macos"
#elif defined(__linux__)
#define AS_PLATFORM "linux"
#else
#define AS_PLATFORM "unknown"
#endif
#if defined(__x86_64__) || defined(_M_X64)
#define AS_ARCH "x86_64"
#elif defined(__aarch64__) || defined(_M_ARM64)
#define AS_ARCH "arm64"
#else
#define AS_ARCH "other"
#endif

AS_COLD static void usage(FILE *f) {
    fprintf(f,
            "acuens-synth %s - procedural music and UI sounds, rendered to a broadcast master\n"
            "\n"
            "usage:\n"
            "  acuens-synth list                               the nine built-in originals\n"
            "  acuens-synth render <preset|file.asynth> -o <out.wav|->\n"
            "        [--ui none|otp|beam|entropy|ui|custom]    UI cues mixed in (default: the score's)\n"
            "        [--format wav24|wav32|raw-f32]            24-bit PCM (default), 32-bit float, raw f32le\n"
            "        [--lufs -12.8] [--tp -1.36]               loudness target and true-peak ceiling\n"
            "        [--diagnostic] [--verify-sync] [--threads N]\n"
            "  acuens-synth render-pack <out_dir> [--ui otp]   all nine: BGM WAV + UI mix WAV + manifest.json\n"
            "  acuens-synth analyze <in.wav | -> [--json]      LUFS, true peak, 6 bands, length\n"
            "  acuens-synth score <preset>                     a preset as .asynth text\n"
            "  acuens-synth bench [--threads N] [--runs N]     render speed\n"
            "  acuens-synth --version | --help\n"
            "\n"
            "-o - with --format raw-f32 writes 48 kHz stereo f32le to stdout, e.g.\n"
            "  acuens-synth render A1 -o - --format raw-f32 | ffmpeg -f f32le -ar 48000 -ac 2 -i - out.flac\n",
            AS_VERSION);
}

static as_executor g_exec;
static as_os_pool g_pool;
static int g_threads = 0;

AS_COLD static as_score *load_score(const char *name, char *label, size_t cap) {
    int i = as_preset_find(name);
    char err[256];
    if (i >= 0) {
        const as_preset *p = as_preset_get(i);
        snprintf(label, cap, "%s %s", p->code, p->title);
        return as_score_preset(i);
    }
    {
        char *text;
        size_t len;
        as_score *s;
        int rc = as_os_read_file(name, 1u << 20, &text, &len);
        if (rc == AS_ERR_FORMAT) {
            fprintf(stderr, "acuens-synth: %s is larger than 1 MiB\n", name);
            return NULL;
        }
        if (rc) {
            fprintf(stderr, "acuens-synth: '%s' is neither a preset (acuens-synth list) nor a readable file\n", name);
            return NULL;
        }
        s = as_score_parse(text, len, err, sizeof err);
        free(text);
        if (!s) {
            fprintf(stderr, "acuens-synth: %s: %s\n", name, err);
            return NULL;
        }
        {
            as_score_info info;
            as_score_get_info(s, &info);
            snprintf(label, cap, "%s", info.title);
        }
        return s;
    }
}

AS_COLD static int parse_double(const char *s, double *out) {
    char *end;
    *out = strtod(s, &end);
    return (end == s || *end) ? -1 : 0;
}

/* ------------------------------------------------------------------ list, score */

AS_COLD static int cmd_list(void) {
    int i;
    printf("code  file                  voice         key               title / sound / suits\n");
    for (i = 0; i < as_preset_count(); i++) {
        const as_preset *p = as_preset_get(i);
        printf("%-5s %-21s %-13s %-17s %s\n      %s · %s\n", p->code, p->stem, p->voice, p->key, p->title, p->subtitle, p->best_for);
    }
    printf("\nAll nine: 120.000 BPM, 23.200 s, 48 kHz stereo, mastered to -12.8 LUFS (true peak <= -1.36 dBTP).\n"
           "UI cue packs (--ui): otp, beam, entropy, ui; or custom (the cue lines of a .asynth score).\n");
    return 0;
}

AS_COLD static int cmd_score(int argc, char **argv) {
    as_score *s;
    char label[128], *buf;
    size_t n;
    if (argc < 3) {
        usage(stderr);
        return 2;
    }
    if (!(s = load_score(argv[2], label, sizeof label))) return 1;
    n = as_score_write(s, NULL, 0);
    buf = (char *)malloc(n + 1);
    if (!buf) {
        as_score_free(s);
        return 1;
    }
    as_score_write(s, buf, n + 1);
#if defined(_WIN32)
    _setmode(_fileno(stdout), _O_BINARY); /* the text as written: LF line ends */
#endif
    fwrite(buf, 1, n, stdout);
    free(buf);
    as_score_free(s);
    return 0;
}

/* ------------------------------------------------------------------ render */

AS_COLD static void print_sync(const as_sync_report *r, FILE *f) {
    fprintf(f, "  sync: %d beat points, max lag %d samples (min correlation %.3f); events on grid: %s", r->beats, r->beat_max_lag,
            r->beat_min_corr, r->events_on_grid ? "yes" : "NO");
    if (r->keys) fprintf(f, "; %d keystrokes, max lag %d samples (min correlation %.3f)", r->keys, r->key_max_lag, r->key_min_corr);
    fprintf(f, "\n");
}

AS_COLD static int sync_ok(const as_sync_report *r) {
    return r->events_on_grid && r->beat_max_lag <= 2 && (!r->keys || r->key_max_lag <= 2);
}

AS_COLD static int cmd_render(int argc, char **argv) {
    const char *in = NULL, *out = NULL;
    int i, fmt = AS_FMT_WAV24, diag = 0, verify = 0, rc;
    as_render_opts o;
    as_result res;
    as_score *s;
    as_score_info info;
    char label[128];
    double t0;
    const as_master_out *m;
    as_render_opts_init(&o);
    for (i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "--ui") && i + 1 < argc) {
            if ((o.ui = as_ui_find(argv[++i])) < 0) {
                fprintf(stderr, "acuens-synth: --ui none|otp|beam|entropy|ui|custom\n");
                return 2;
            }
        } else if (!strcmp(argv[i], "--format") && i + 1 < argc) {
            if ((fmt = as_format_find(argv[++i])) < 0) {
                fprintf(stderr, "acuens-synth: --format wav24|wav32|raw-f32\n");
                return 2;
            }
        } else if (!strcmp(argv[i], "--lufs") && i + 1 < argc) {
            if (parse_double(argv[++i], &o.target_lufs) || o.target_lufs < -40 || o.target_lufs > -5) {
                fprintf(stderr, "acuens-synth: --lufs between -40 and -5\n");
                return 2;
            }
            o.set_targets |= 1;
        } else if (!strcmp(argv[i], "--tp") && i + 1 < argc) {
            if (parse_double(argv[++i], &o.max_tp) || o.max_tp < -12 || o.max_tp > -0.1) {
                fprintf(stderr, "acuens-synth: --tp between -12 and -0.1\n");
                return 2;
            }
            o.set_targets |= 2;
        } else if (!strcmp(argv[i], "--diagnostic")) diag = 1;
        else if (!strcmp(argv[i], "--verify-sync")) verify = 1;
        else if (!strcmp(argv[i], "--threads") && i + 1 < argc) g_threads = atoi(argv[++i]);
        else if (argv[i][0] == '-' && argv[i][1]) {
            fprintf(stderr, "acuens-synth: unknown option %s\n", argv[i]);
            return 2;
        } else if (!in) in = argv[i];
        else {
            fprintf(stderr, "acuens-synth: one score at a time\n");
            return 2;
        }
    }
    if (!in || !out) {
        usage(stderr);
        return 2;
    }
    if (!strcmp(out, "-") && fmt != AS_FMT_RAW_F32 && fmt != AS_FMT_WAV24 && fmt != AS_FMT_WAV32F) return 2;
    if (!(s = load_score(in, label, sizeof label))) return 1;
    as_score_get_info(s, &info);
    if (o.set_targets) {
        if (!(o.set_targets & 1)) o.target_lufs = info.target_lufs;
        if (!(o.set_targets & 2)) o.max_tp = info.max_tp;
        o.set_targets = 1;
    }
    if (o.ui < 0) o.ui = info.ui;
    if (o.ui == AS_UI_CUSTOM && !info.cues) {
        fprintf(stderr, "acuens-synth: --ui custom needs a score with cue lines\n");
        as_score_free(s);
        return 2;
    }
    o.want_ui_mix = o.ui != AS_UI_NONE;
    o.verify_sync = verify;
    o.levels = diag;
    as_os_executor(&g_exec, &g_pool, g_threads);
    o.exec = &g_exec;
    t0 = as_os_time();
    rc = as_render(s, &o, &res);
    if (rc) {
        fprintf(stderr, "acuens-synth: render failed: %s\n", as_strerror(rc));
        as_score_free(s);
        return 1;
    }
    t0 = as_os_time() - t0;
    m = (o.want_ui_mix && res.ui.pcm) ? &res.ui : &res.bgm;
    rc = as_write_audio(out, m->pcm, m->frames, AS_RATE, fmt);
    if (rc) {
        fprintf(stderr, "acuens-synth: cannot write %s\n", out);
        as_result_free(&res);
        as_score_free(s);
        return 1;
    }
    fprintf(stderr, "%s%s: %.3f s, %.2f LUFS, %.2f dBTP, sample peak %.4f, final gain %+.2f dB, limiter %.2f dB; %.3f s (%.0fx realtime) -> %s (%s)\n",
            label, o.want_ui_mix ? " + UI" : "", (double)m->frames / AS_RATE, m->lufs, m->true_peak, m->sample_peak, m->gain_db,
            m->limiter_db, t0, ((double)m->frames / AS_RATE) / (t0 > 0 ? t0 : 1e-9), out, as_format_name(fmt));
    if (o.want_ui_mix) fprintf(stderr, "  UI cues: %s\n", as_ui_name(o.ui));
    if (diag) {
        static const char *sec[6] = {"act 1", "act 2", "act 3", "sting", "tail", "all"};
        size_t nb = as_encoded_size(m->frames, fmt);
        uint8_t *enc = (uint8_t *)malloc(nb);
        int k, q;
        fprintf(stderr, "  stems (dB RMS)  %8s %8s %8s %8s %8s %8s\n", sec[0], sec[1], sec[2], sec[3], sec[4], sec[5]);
        for (k = 0; k < AS_STEM_COUNT; k++) {
            fprintf(stderr, "  %-14s", as_stem_name(k));
            for (q = 0; q < 6; q++) fprintf(stderr, " %8.1f", res.stem_db[k][q]);
            fprintf(stderr, "\n");
        }
        fprintf(stderr, "  timings: synthesis %.1f ms, rooms and mix %.1f ms, master %.1f ms, total %.1f ms (%d threads)\n", res.ms_synth,
                res.ms_reverb, res.ms_master, res.ms_total, g_threads > 0 ? g_threads : as_os_cpus());
        if (enc && as_encode(m->pcm, m->frames, AS_RATE, fmt, enc) == nb) {
            char hex[65];
            as_sha256_hex(enc, nb, hex);
            fprintf(stderr, "  sha256 (%s bytes): %s\n", as_format_name(fmt), hex);
            as_sha256_hex(m->pcm, sizeof(float) * (size_t)m->frames * 2, hex);
            fprintf(stderr, "  sha256 (float samples, host order): %s\n", hex);
        }
        free(enc);
    }
    rc = 0;
    if (verify) {
        print_sync(&res.sync, stderr);
        if (!sync_ok(&res.sync)) {
            fprintf(stderr, "acuens-synth: sync verification FAILED (gate: <= 2 samples, every event on the grid)\n");
            rc = 3;
        } else {
            fprintf(stderr, "  sync verification: PASS (<= 2 samples)\n");
        }
    }
    as_result_free(&res);
    as_score_free(s);
    return rc;
}

/* ------------------------------------------------------------------ render-pack */

AS_COLD static void json_str(FILE *f, const char *s) {
    fputc('"', f);
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') fprintf(f, "\\%c", c);
        else if (c < 0x20) fprintf(f, "\\u%04x", c);
        else fputc(c, f);
    }
    fputc('"', f);
}

AS_COLD static int write_wav_file(const char *path, const as_master_out *m, char hex[65], size_t *bytes) {
    size_t nb = as_encoded_size(m->frames, AS_FMT_WAV24);
    uint8_t *enc = (uint8_t *)malloc(nb);
    int rc;
    if (!enc) return AS_ERR_NOMEM;
    as_encode(m->pcm, m->frames, AS_RATE, AS_FMT_WAV24, enc);
    as_sha256_hex(enc, nb, hex);
    *bytes = nb;
    rc = as_os_write_file(path, enc, nb);
    free(enc);
    return rc;
}

AS_COLD static void json_master(FILE *f, const char *file, size_t bytes, const char *hex, const as_master_out *m, const double *bands) {
    int b;
    fprintf(f, "{\"file\": ");
    json_str(f, file);
    fprintf(f, ", \"bytes\": %lu, \"sha256\": \"%s\", \"lufs\": %.2f, \"true_peak_dbtp\": %.2f, \"sample_peak\": %.4f, "
               "\"final_gain_db\": %.2f, \"limiter_db\": %.2f, \"bands\": [",
            (unsigned long)bytes, hex, m->lufs, m->true_peak, m->sample_peak, m->gain_db, m->limiter_db);
    for (b = 0; b < AS_BANDS; b++) fprintf(f, "%s%.4f", b ? ", " : "", bands[b]);
    fprintf(f, "]}");
}

AS_COLD static int cmd_pack(int argc, char **argv) {
    const char *dir = NULL;
    int ui = AS_UI_OTP, i, failed = 0;
    char path[1024], bgmdir[1024], uidir[1024];
    FILE *mf;
    double t_all = as_os_time();
    for (i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--ui") && i + 1 < argc) {
            if ((ui = as_ui_find(argv[++i])) < 0 || ui == AS_UI_CUSTOM) {
                fprintf(stderr, "acuens-synth: --ui none|otp|beam|entropy|ui\n");
                return 2;
            }
        } else if (!strcmp(argv[i], "--threads") && i + 1 < argc) g_threads = atoi(argv[++i]);
        else if (argv[i][0] == '-') {
            fprintf(stderr, "acuens-synth: unknown option %s\n", argv[i]);
            return 2;
        } else dir = argv[i];
    }
    if (!dir) {
        usage(stderr);
        return 2;
    }
    snprintf(bgmdir, sizeof bgmdir, "%s/BGM_WAV", dir);
    snprintf(uidir, sizeof uidir, "%s/UI_WAV", dir);
    if (as_os_mkdir(dir) || as_os_mkdir(bgmdir) || (ui != AS_UI_NONE && as_os_mkdir(uidir))) {
        fprintf(stderr, "acuens-synth: cannot create %s\n", dir);
        return 1;
    }
    snprintf(path, sizeof path, "%s/manifest.json", dir);
    if (!(mf = as_os_fopen(path, "wb"))) {
        fprintf(stderr, "acuens-synth: cannot write %s\n", path);
        return 1;
    }
    as_os_executor(&g_exec, &g_pool, g_threads);
    fprintf(mf, "{\n  \"name\": \"acuens-synth\",\n  \"version\": \"%s\",\n  \"sample_rate\": %d,\n  \"format\": \"wav24\",\n"
                "  \"ui\": \"%s\",\n  \"tracks\": [\n",
            AS_VERSION, AS_RATE, as_ui_name(ui));
    for (i = 0; i < as_preset_count(); i++) {
        const as_preset *p = as_preset_get(i);
        as_score *s = as_score_preset(i);
        as_render_opts o;
        as_result res;
        as_analysis a1, a2;
        char hex1[65], hex2[65], f1[1100], f2[1100], rel1[256], rel2[256];
        size_t b1 = 0, b2 = 0;
        double t0 = as_os_time();
        int rc;
        as_render_opts_init(&o);
        o.ui = ui;
        o.want_ui_mix = ui != AS_UI_NONE;
        o.verify_sync = 1;
        o.exec = &g_exec;
        rc = s ? as_render(s, &o, &res) : AS_ERR_NOMEM;
        as_score_free(s);
        if (rc) {
            fprintf(stderr, "acuens-synth: %s failed: %s\n", p->code, as_strerror(rc));
            failed = 1;
            break;
        }
        t0 = as_os_time() - t0;
        snprintf(rel1, sizeof rel1, "BGM_WAV/%s.wav", p->stem);
        snprintf(f1, sizeof f1, "%s/%s", dir, rel1);
        if (write_wav_file(f1, &res.bgm, hex1, &b1)) failed = 1;
        as_analyze(res.bgm.pcm, res.bgm.frames, AS_RATE, &a1);
        if (res.ui.pcm) {
            snprintf(rel2, sizeof rel2, "UI_WAV/%s_%s.wav", p->stem, as_ui_name(ui));
            snprintf(f2, sizeof f2, "%s/%s", dir, rel2);
            if (write_wav_file(f2, &res.ui, hex2, &b2)) failed = 1;
            as_analyze(res.ui.pcm, res.ui.frames, AS_RATE, &a2);
        }
        fprintf(mf, "    {\"code\": ");
        json_str(mf, p->code);
        fprintf(mf, ", \"stem\": ");
        json_str(mf, p->stem);
        fprintf(mf, ", \"title\": ");
        json_str(mf, p->title);
        fprintf(mf, ", \"subtitle\": ");
        json_str(mf, p->subtitle);
        fprintf(mf, ", \"best_for\": ");
        json_str(mf, p->best_for);
        fprintf(mf, ", \"voice\": ");
        json_str(mf, p->voice);
        fprintf(mf, ", \"key\": ");
        json_str(mf, p->key);
        fprintf(mf, ", \"seconds\": %.3f, \"render_ms\": %.1f,\n      \"bgm\": ", (double)res.frames / AS_RATE, t0 * 1000);
        json_master(mf, rel1, b1, hex1, &res.bgm, a1.bands);
        if (res.ui.pcm) {
            fprintf(mf, ",\n      \"ui_mix\": ");
            json_master(mf, rel2, b2, hex2, &res.ui, a2.bands);
        }
        fprintf(mf, ",\n      \"sync\": {\"beats\": %d, \"beat_max_lag_samples\": %d, \"keys\": %d, \"key_max_lag_samples\": %d, "
                    "\"events_on_grid\": %s, \"pass\": %s}}%s\n",
                res.sync.beats, res.sync.beat_max_lag, res.sync.keys, res.sync.key_max_lag, res.sync.events_on_grid ? "true" : "false",
                sync_ok(&res.sync) ? "true" : "false", i + 1 < as_preset_count() ? "," : "");
        fprintf(stderr, "%s %-20s BGM %6.2f LUFS %6.2f dBTP | UI %6.2f LUFS %6.2f dBTP | lag %d/%d smp | %.2f s\n", p->code, p->title,
                res.bgm.lufs, res.bgm.true_peak, res.ui.pcm ? res.ui.lufs : 0, res.ui.pcm ? res.ui.true_peak : 0, res.sync.beat_max_lag,
                res.sync.key_max_lag, t0);
        if (!sync_ok(&res.sync)) failed = 1;
        as_result_free(&res);
    }
    fprintf(mf, "  ],\n  \"seconds_total\": %.2f\n}\n", as_os_time() - t_all);
    if (fclose(mf)) failed = 1;
    fprintf(stderr, "render-pack: %s in %.2f s -> %s\n", failed ? "FAILED" : "9 tracks", as_os_time() - t_all, dir);
    return failed ? 1 : 0;
}

/* ------------------------------------------------------------------ analyze */

AS_COLD static int cmd_analyze(int argc, char **argv) {
    float *lr;
    long frames;
    int rate, rc, json = 0, i, b;
    const char *path = NULL;
    as_analysis a;
    char *data;
    size_t len;
    for (i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--json")) json = 1;
        else if (argv[i][0] == '-' && argv[i][1]) { /* "-" alone: standard input */
            fprintf(stderr, "acuens-synth: analyze: unknown option %s\n", argv[i]);
            return 2;
        } else if (!path) path = argv[i];
        else {
            fprintf(stderr, "acuens-synth: analyze: one file at a time (%s)\n", argv[i]);
            return 2;
        }
    }
    if (!path) {
        usage(stderr);
        return 2;
    }
    /* a buffer of the file's size (2000 MiB at most), never of the limit */
    rc = as_os_read_file(path, (size_t)2000 << 20, &data, &len);
    if (rc) {
        fprintf(stderr, "acuens-synth: cannot read %s%s\n", path, rc == AS_ERR_ARG ? " (larger than 2000 MiB)" : "");
        return 1;
    }
    rc = as_decode_wav((const uint8_t *)data, len, &lr, &frames, &rate);
    free(data);
    if (rc) {
        fprintf(stderr, "acuens-synth: %s: not a WAV the analyzer reads (%s)\n", path, as_strerror(rc));
        return 1;
    }
    rc = as_analyze(lr, frames, rate, &a);
    free(lr);
    if (rc) {
        fprintf(stderr, "acuens-synth: %s: %s\n", path, as_strerror(rc));
        return 1;
    }
    if (json) {
        printf("{\"file\": ");
        json_str(stdout, path);
        printf(", \"seconds\": %.6f, \"frames\": %ld, \"rate\": %d, \"lufs\": %.3f, \"true_peak_dbtp\": %.3f, \"sample_peak\": %.6f, \"bands\": [",
               a.seconds, a.frames, a.rate, a.lufs, a.true_peak, a.sample_peak);
        for (b = 0; b < AS_BANDS; b++) printf("%s%.5f", b ? ", " : "", a.bands[b]);
        printf("]}\n");
    } else {
        printf("%s\n  length      %.3f s (%ld frames at %d Hz)\n  loudness    %.2f LUFS (integrated, BS.1770-4)\n"
               "  true peak   %.2f dBTP (4x oversampled)\n  sample peak %.4f\n  bands      ",
               path, a.seconds, a.frames, a.rate, a.lufs, a.true_peak, a.sample_peak);
        for (b = 0; b < AS_BANDS; b++)
            printf(" %g-%g Hz %.1f%%%s", as_band_edges[b], as_band_edges[b + 1], 100 * a.bands[b], b + 1 < AS_BANDS ? " |" : "\n");
    }
    return 0;
}

/* ------------------------------------------------------------------ bench */

AS_COLD static int cmp_d(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

AS_COLD static double time_render(int preset, const as_executor *ex, int ui, as_result *keep) {
    as_score *s = as_score_preset(preset);
    as_render_opts o;
    as_result r;
    double t;
    as_render_opts_init(&o);
    o.exec = ex;
    o.ui = ui;
    o.want_ui_mix = ui != AS_UI_NONE;
    t = as_os_time();
    if (!s || as_render(s, &o, &r)) {
        as_score_free(s);
        return -1;
    }
    t = as_os_time() - t;
    if (keep) *keep = r;
    else as_result_free(&r);
    as_score_free(s);
    return t;
}

AS_COLD static int cmd_bench(int argc, char **argv) {
    int runs = 5, i, ok = 1;
    double times[32], single, med, total = 0, secs = 23.2;
    as_result r;
    for (i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--threads") && i + 1 < argc) g_threads = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--runs") && i + 1 < argc) runs = atoi(argv[++i]);
        else {
            fprintf(stderr, "acuens-synth: bench: unknown option %s\n", argv[i]);
            return 2;
        }
    }
    if (runs < 1) runs = 1;
    if (runs > 32) runs = 32;
    as_os_executor(&g_exec, &g_pool, g_threads);
    printf("acuens-synth %s bench on %s-%s, %d threads\n", AS_VERSION, AS_PLATFORM, AS_ARCH, g_threads > 0 ? g_threads : as_os_cpus());
    time_render(0, &g_exec, AS_UI_NONE, NULL); /* warm up */
    for (i = 0; i < runs; i++) times[i] = time_render(0, &g_exec, AS_UI_NONE, i == runs - 1 ? &r : NULL);
    qsort(times, (size_t)runs, sizeof(double), cmp_d);
    med = times[runs / 2];
    if (med < 0) {
        fprintf(stderr, "acuens-synth: render failed\n");
        return 1;
    }
    printf("A1 Obsidian Core, a %.3f s broadcast master (synthesis, 3 FFT rooms, master, BS.1770 loudness and true peak):\n"
           "  %.3f s median of %d (min %.3f s) = %.0fx realtime [synthesis %.0f ms, rooms and mix %.0f ms, master %.0f ms]\n",
           secs, med, runs, times[0], secs / med, r.ms_synth, r.ms_reverb, r.ms_master);
    as_result_free(&r);
    single = time_render(0, NULL, AS_UI_NONE, NULL);
    printf("  one thread: %.3f s = %.0fx realtime\n", single, secs / single);
    printf("the nine tracks, BGM and otp UI masters each:\n");
    for (i = 0; i < as_preset_count(); i++) {
        double t = time_render(i, &g_exec, AS_UI_OTP, NULL);
        const as_preset *p = as_preset_get(i);
        if (t < 0) return 1;
        total += t;
        printf("  %s %-18s %.3f s  %4.0fx realtime\n", p->code, p->title, t, secs / t);
    }
    printf("  all nine: %.2f s for %.1f s of audio (%.0fx realtime)\n", total, 9 * secs, 9 * secs / total);
    ok = med < 0.50;
    printf("gate: one master < 0.50 s (target < 0.25 s): %s (%.3f s)\n", ok ? "PASS" : "FAIL", med);
    return ok ? 0 : 3;
}

/* ------------------------------------------------------------------ main */

AS_COLD static int real_main(int argc, char **argv) {
    as_set_clock(as_os_time);
    as_os_heap(1); /* renders, then exits */
    if (argc < 2 || !strcmp(argv[1], "--help") || !strcmp(argv[1], "-h") || !strcmp(argv[1], "help")) {
        usage(argc < 2 ? stderr : stdout);
        return argc < 2 ? 2 : 0;
    }
    if (!strcmp(argv[1], "--version")) {
        printf("acuens-synth %s (%s-%s)\n", AS_VERSION, AS_PLATFORM, AS_ARCH);
        return 0;
    }
    if (!strcmp(argv[1], "list")) return cmd_list();
    if (!strcmp(argv[1], "render")) return cmd_render(argc, argv);
    if (!strcmp(argv[1], "render-pack")) return cmd_pack(argc, argv);
    if (!strcmp(argv[1], "analyze")) return cmd_analyze(argc, argv);
    if (!strcmp(argv[1], "score")) return cmd_score(argc, argv);
    if (!strcmp(argv[1], "bench")) return cmd_bench(argc, argv);
    fprintf(stderr, "acuens-synth: unknown command %s\n", argv[1]);
    usage(stderr);
    return 2;
}

#if defined(_WIN32)
/* UTF-8 arguments and console output on Windows (built with -municode) */
AS_COLD int wmain(int argc, wchar_t **wargv) {
    char **argv = (char **)calloc((size_t)argc + 1, sizeof(char *));
    int i, rc;
    if (!argv) return 1;
    SetConsoleOutputCP(CP_UTF8);
    for (i = 0; i < argc; i++) {
        int n = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, NULL, 0, NULL, NULL);
        argv[i] = (char *)malloc(n > 0 ? (size_t)n : 1);
        if (!argv[i]) return 1;
        if (n <= 0 || !WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, argv[i], n, NULL, NULL)) argv[i][0] = 0;
    }
    rc = real_main(argc, argv);
    for (i = 0; i < argc; i++) free(argv[i]);
    free(argv);
    return rc;
}
#else
AS_COLD int main(int argc, char **argv) { return real_main(argc, argv); }
#endif
