/*
 * as_wav.c - WAV files and raw streams, little-endian whatever the host, and SHA-256.
 *
 * Writing: 24-bit PCM (rounded to nearest, clipped to the 24-bit range, no dither: the same
 * bytes every time), 32-bit IEEE float (WAVE_FORMAT_IEEE_FLOAT with a fact chunk) or raw
 * interleaved f32le. Reading: PCM 8/16/24/32-bit, float 32/64-bit, plain or
 * WAVE_FORMAT_EXTENSIBLE, every chunk length checked against the file.
 *
 * MIT License. See LICENSE.
 */
#include "as_internal.h"

/* the longest WAV read: 2^28 frames (93 minutes at 48 kHz), so that every index of the
 * analysis (2n, 4n oversampled) stays within 31 bits, also where long has 32 */
#define WAV_MAX_FRAMES (1L << 28)
#define WAV_MAX_BYTES ((size_t)2000 << 20)

static void le16(uint8_t *p, unsigned v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}
static void le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}
static uint32_t rd16(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

static uint32_t f32bits(float f) {
    union { float f; uint32_t u; } u;
    u.f = f;
    return u.u;
}
static float bitsf32(uint32_t v) {
    union { float f; uint32_t u; } u;
    u.u = v;
    return u.f;
}

AS_COLD const char *as_format_name(int fmt) {
    switch (fmt) {
    case AS_FMT_WAV24: return "wav24";
    case AS_FMT_WAV32F: return "wav32";
    case AS_FMT_RAW_F32: return "raw-f32";
    default: return "?";
    }
}
AS_COLD int as_format_find(const char *name) {
    if (!name) return -1;
    if (!strcmp(name, "wav24")) return AS_FMT_WAV24;
    if (!strcmp(name, "wav32")) return AS_FMT_WAV32F;
    if (!strcmp(name, "raw-f32")) return AS_FMT_RAW_F32;
    return -1;
}

AS_COLD size_t as_encoded_size(long frames, int fmt) {
    size_t n = (size_t)(frames > 0 ? frames : 0);
    switch (fmt) {
    case AS_FMT_WAV24: return 44 + n * 6;
    case AS_FMT_WAV32F: return 58 + n * 8;
    case AS_FMT_RAW_F32: return n * 8;
    default: return 0;
    }
}

static int32_t to24(float x) {
    double v = (double)x * 8388608.0;
    if (v != v) v = 0; /* NaN */
    if (v > 8388607.0) v = 8388607.0;
    if (v < -8388608.0) v = -8388608.0;
    return (int32_t)as_lround(v);
}

size_t as_encode(const float *lr, long frames, int rate, int fmt, uint8_t *out) {
    size_t n = (size_t)frames, i, total = as_encoded_size(frames, fmt);
    uint8_t *p = out;
    if (!lr || !out || frames < 0 || rate <= 0 || total == 0) return 0;
    if (fmt == AS_FMT_WAV24) {
        memcpy(p, "RIFF", 4);
        le32(p + 4, (uint32_t)(total - 8));
        memcpy(p + 8, "WAVEfmt ", 8);
        le32(p + 16, 16);
        le16(p + 20, 1);
        le16(p + 22, 2);
        le32(p + 24, (uint32_t)rate);
        le32(p + 28, (uint32_t)rate * 6);
        le16(p + 32, 6);
        le16(p + 34, 24);
        memcpy(p + 36, "data", 4);
        le32(p + 40, (uint32_t)(n * 6));
        p += 44;
        AS_NOUNROLL for (i = 0; i < 2 * n; i++) {
            int32_t v = to24(lr[i]);
            p[0] = (uint8_t)v;
            p[1] = (uint8_t)(v >> 8);
            p[2] = (uint8_t)(v >> 16);
            p += 3;
        }
    } else if (fmt == AS_FMT_WAV32F) {
        memcpy(p, "RIFF", 4);
        le32(p + 4, (uint32_t)(total - 8));
        memcpy(p + 8, "WAVEfmt ", 8);
        le32(p + 16, 18);
        le16(p + 20, 3);
        le16(p + 22, 2);
        le32(p + 24, (uint32_t)rate);
        le32(p + 28, (uint32_t)rate * 8);
        le16(p + 32, 8);
        le16(p + 34, 32);
        le16(p + 36, 0);
        memcpy(p + 38, "fact", 4);
        le32(p + 42, 4);
        le32(p + 46, (uint32_t)n);
        memcpy(p + 50, "data", 4);
        le32(p + 54, (uint32_t)(n * 8));
        p += 58;
        AS_NOUNROLL for (i = 0; i < 2 * n; i++, p += 4) le32(p, f32bits(lr[i]));
    } else {
        AS_NOUNROLL for (i = 0; i < 2 * n; i++, p += 4) le32(p, f32bits(lr[i]));
    }
    return total;
}

AS_COLD int as_write_audio(const char *path, const float *lr, long frames, int rate, int fmt) {
    size_t total = as_encoded_size(frames, fmt), w;
    uint8_t *buf;
    FILE *f;
    int to_stdout = path && !strcmp(path, "-");
    if (!path || !total) return AS_ERR_ARG;
    buf = (uint8_t *)malloc(total);
    if (!buf) return AS_ERR_NOMEM;
    if (as_encode(lr, frames, rate, fmt, buf) != total) {
        free(buf);
        return AS_ERR_ARG;
    }
    f = to_stdout ? as_os_stdout_binary() : as_os_fopen(path, "wb");
    if (!f) {
        free(buf);
        return AS_ERR_IO;
    }
    w = fwrite(buf, 1, total, f);
    free(buf);
    if (to_stdout) {
        if (fflush(f) || w != total) return AS_ERR_IO;
        return AS_OK;
    }
    if (fclose(f) || w != total) return AS_ERR_IO;
    return AS_OK;
}

int as_decode_wav(const uint8_t *d, size_t n, float **out, long *frames, int *rate) {
    size_t pos = 12, data_off = 0, data_len = 0;
    unsigned tag = 0, ch = 0, bits = 0, align = 0;
    uint32_t sr = 0;
    int have_fmt = 0;
    long nf, i;
    float *lr;
    *out = NULL;
    if (n < 12 || memcmp(d, "RIFF", 4) || memcmp(d + 8, "WAVE", 4)) return AS_ERR_FORMAT;
    while (pos + 8 <= n) {
        uint32_t len = rd32(d + pos + 4);
        size_t body = pos + 8;
        if ((size_t)len > n - body) {
            if (!memcmp(d + pos, "data", 4)) len = (uint32_t)(n - body); /* a truncated data chunk: read what is there */
            else return AS_ERR_FORMAT;
        }
        if (!memcmp(d + pos, "fmt ", 4)) {
            if (len < 16) return AS_ERR_FORMAT;
            tag = rd16(d + body);
            ch = rd16(d + body + 2);
            sr = rd32(d + body + 4);
            align = rd16(d + body + 12);
            bits = rd16(d + body + 14);
            if (tag == 0xFFFE && len >= 26) tag = rd16(d + body + 24); /* the sub-format's first two bytes */
            have_fmt = 1;
        } else if (!memcmp(d + pos, "data", 4)) {
            data_off = body;
            data_len = len;
            break;
        }
        pos = body + len + (len & 1u);
    }
    if (!have_fmt || !data_off || ch < 1 || ch > 64 || sr < 1000 || sr > 768000) return AS_ERR_FORMAT;
    if (!((tag == 1 && (bits == 8 || bits == 16 || bits == 24 || bits == 32)) || (tag == 3 && (bits == 32 || bits == 64))))
        return AS_ERR_FORMAT;
    if (align != ch * (bits / 8)) return AS_ERR_FORMAT;
    if (data_len / align > (size_t)WAV_MAX_FRAMES) return AS_ERR_ARG; /* too long */
    nf = (long)(data_len / align);
    if (nf <= 0) return AS_ERR_FORMAT;
    lr = (float *)malloc(sizeof(float) * (size_t)nf * 2);
    if (!lr) return AS_ERR_NOMEM;
    AS_NOUNROLL for (i = 0; i < nf; i++) {
        unsigned c;
        AS_NOUNROLL for (c = 0; c < 2; c++) {
            unsigned src = c < ch ? c : 0;
            const uint8_t *p = d + data_off + (size_t)i * align + src * (bits / 8);
            double v;
            if (tag == 3 && bits == 32) v = bitsf32(rd32(p));
            else if (tag == 3) {
                union { double d; uint64_t u; } u;
                u.u = (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
                v = u.d;
            } else if (bits == 8) v = ((int)p[0] - 128) / 128.0;
            else if (bits == 16) v = (int16_t)rd16(p) / 32768.0;
            else if (bits == 24) {
                int32_t x = (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16));
                if (x & 0x800000) x -= 0x1000000;
                v = x / 8388608.0;
            } else v = (int32_t)rd32(p) / 2147483648.0;
            if (v != v) v = 0;
            lr[(size_t)2 * (size_t)i + c] = (float)v;
        }
    }
    *out = lr;
    *frames = nf;
    *rate = (int)sr;
    return AS_OK;
}

AS_COLD int as_read_wav(const char *path, float **lr, long *frames, int *rate) {
    char *buf;
    size_t n;
    int err;
    *lr = NULL;
    if ((err = as_os_read_file(path, WAV_MAX_BYTES, &buf, &n))) return err == AS_ERR_ARG ? AS_ERR_FORMAT : err;
    err = as_decode_wav((const uint8_t *)buf, n, lr, frames, rate);
    free(buf);
    return err;
}

/* ------------------------------------------------------------------ SHA-256 (FIPS 180-4) */

typedef struct sha { uint32_t h[8]; uint8_t buf[64]; uint64_t len; size_t fill; } sha;
static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
    0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
    0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
    0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
static void sha_block(sha *s, const uint8_t *p) {
    uint32_t w[64], a, b, c, d, e, f, g, h;
    int i;
    AS_NOUNROLL for (i = 0; i < 16; i++) w[i] = ((uint32_t)p[4 * i] << 24) | ((uint32_t)p[4 * i + 1] << 16) | ((uint32_t)p[4 * i + 2] << 8) | p[4 * i + 3];
    AS_NOUNROLL for (i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
    AS_NOUNROLL for (i = 0; i < 64; i++) {
        uint32_t t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
        uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g, g = f, f = e, e = d + t1, d = c, c = b, b = a, a = t1 + t2;
    }
    s->h[0] += a, s->h[1] += b, s->h[2] += c, s->h[3] += d, s->h[4] += e, s->h[5] += f, s->h[6] += g, s->h[7] += h;
}

void as_sha256(const void *data, size_t n, uint8_t out[32]) {
    static const uint32_t H0[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    sha s;
    const uint8_t *p = (const uint8_t *)data;
    uint8_t tail[128];
    size_t rem, i, tl;
    memcpy(s.h, H0, sizeof H0);
    AS_NOUNROLL for (i = 0; i + 64 <= n; i += 64) sha_block(&s, p + i);
    rem = n - i;
    memset(tail, 0, sizeof tail);
    if (rem) memcpy(tail, p + i, rem);
    tail[rem] = 0x80;
    tl = rem + 1 + 8 <= 64 ? 64 : 128;
    {
        uint64_t bits = (uint64_t)n * 8;
        int k;
        AS_NOUNROLL for (k = 0; k < 8; k++) tail[tl - 1 - k] = (uint8_t)(bits >> (8 * k));
    }
    sha_block(&s, tail);
    if (tl == 128) sha_block(&s, tail + 64);
    AS_NOUNROLL for (i = 0; i < 8; i++) {
        out[4 * i] = (uint8_t)(s.h[i] >> 24);
        out[4 * i + 1] = (uint8_t)(s.h[i] >> 16);
        out[4 * i + 2] = (uint8_t)(s.h[i] >> 8);
        out[4 * i + 3] = (uint8_t)s.h[i];
    }
}

AS_COLD void as_sha256_hex(const void *data, size_t n, char out[65]) {
    static const char hx[] = "0123456789abcdef";
    uint8_t d[32];
    int i;
    as_sha256(data, n, d);
    AS_NOUNROLL for (i = 0; i < 32; i++) {
        out[2 * i] = hx[d[i] >> 4];
        out[2 * i + 1] = hx[d[i] & 15];
    }
    out[64] = 0;
}
