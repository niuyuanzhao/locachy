#include "extdisplay-encode.h"
#include "extdisplay-decode.h"
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { WIDTH = 320, HEIGHT = 240, STRIDE = WIDTH + 16, FPS = 30, FRAMES = 5, FORCED = 3 };
static const struct extdisplay_encode_cfg fixture = {
    .codec = EXTDISPLAY_CODEC_H264, .width = WIDTH, .height = HEIGHT, .fps = FPS, .software_only = 1,
};

static uint32_t sample(int x, int y, int frame)
{
    static const uint32_t quadrants[] = { 0xb02020, 0x20b020, 0x2020b0, 0xb0b020 };
    int bar = 16 + frame * 62;
    if (x >= bar && x < bar + 24 && y >= 100 && y < 120) return 0xf0f0f0;
    return quadrants[2 * (y >= HEIGHT / 2) + (x >= WIDTH / 2)] +
           (uint32_t)(x * 20 / WIDTH + y * 20 / HEIGHT) * 0x010101u;
}

static int pixels_match(uint32_t actual, uint32_t expected)
{
    /* Quantization and RGB/YUV conversion may change each channel slightly. */
    for (int shift = 0; shift < 24; shift += 8) {
        int delta = (int)((actual >> shift) & 255) - (int)((expected >> shift) & 255);
        if (abs(delta) > 28) return 0;
    }
    return 1;
}

static int picture_matches(const uint32_t *rgb, int frame)
{
    for (int y = HEIGHT / 4; y < HEIGHT; y += HEIGHT / 2)
        for (int x = WIDTH / 4; x < WIDTH; x += WIDTH / 2)
            if (!pixels_match(rgb[y * WIDTH + x], sample(x, y, frame))) return 0;
    /* Check both the current position and the vacated positions: a stale
     * decoded picture can match every quadrant but not the moving bar. */
    for (int i = 0; i < FRAMES; i++) {
        int x = 28 + i * 62, y = 110;
        if (!pixels_match(rgb[y * WIDTH + x], sample(x, y, frame))) return 0;
    }
    return 1;
}

static uint64_t nal_types(const uint8_t *data, size_t len, int hevc)
{
    uint64_t types = 0;
    for (size_t i = 0; i + 4 < len; i++) {
        if (memcmp(data + i, "\0\0\0\1", 4)) continue;
        unsigned type = hevc ? (data[i + 4] >> 1) & 63u : data[i + 4] & 31u;
        types |= UINT64_C(1) << type;
        i += 3;
    }
    return types;
}

static int round_trip(enum extdisplay_codec codec)
{
    static uint32_t input[HEIGHT * STRIDE], decoded[HEIGHT * WIDTH];
    struct extdisplay_encode_cfg cfg = fixture;
    cfg.codec = codec;
    int hevc = codec == EXTDISPLAY_CODEC_HEVC;
    const char *name = hevc ? "HEVC" : "H.264";
    const uint64_t headers = hevc ? UINT64_C(7) << 32 : UINT64_C(3) << 7;
    const uint64_t idr = hevc ? UINT64_C(3) << 19 : UINT64_C(1) << 5;
    const uint64_t irap = hevc ? UINT64_C(63) << 16 : idr;
    const uint64_t inter = hevc ? UINT64_C(0x3ff) : UINT64_C(1) << 1;
    struct extdisplay_encoder *enc = NULL;
    struct extdisplay_decoder *dec = NULL;
    char err[256];
    const char *why = err;
    int frame = -1;
    int backend = extdisplay_encode_open(&cfg, &enc, err, sizeof err);
    if (backend < 0) goto done;
    if (backend != EXTDISPLAY_ENC_SW) {
        why = "expected the software encoder";
        goto done;
    }
    if (strcmp(extdisplay_enc_names[backend], "software")) {
        why = "the software encoder has another name";
        goto done;
    }
    dec = extdisplay_decoder_open(codec, WIDTH, HEIGHT);
    if (!dec) {
        snprintf(err, sizeof err, "cannot open the receiver decoder: %s", strerror(errno));
        goto done;
    }
    for (frame = 0; frame < FRAMES; frame++) {
        for (int y = 0; y < HEIGHT; y++)
            for (int x = 0; x < WIDTH; x++)
                input[y * STRIDE + x] = sample(x, y, frame);
        const uint8_t *au;
        size_t len;
        if (extdisplay_encode_frame(enc, input, STRIDE, frame == FORCED, &au, &len) != 1) {
            why = "encode did not immediately produce an access unit";
            goto done;
        }
        if (extdisplay_annex_b(au, len) < 0) {
            why = "violates the four-byte Annex-B invariant";
            goto done;
        }
        uint64_t types = nal_types(au, len, hevc);
        if (frame == 0 || frame == FORCED) {
            if ((types & headers) != headers || !(types & idr)) {
                why = "missing IDR or inline parameter sets";
                goto done;
            }
        } else if ((types & irap) || !(types & inter)) {
            why = "expected a non-key video slice";
            goto done;
        }
        uint32_t width, height;
        if (extdisplay_decoder_step(dec, au, len) != 1 || extdisplay_decoder_size(dec, &width, &height) != 1 ||
            width != WIDTH || height != HEIGHT || extdisplay_decoder_render(dec, decoded) != 0) {
            why = "receiver could not decode and render a 320x240 picture";
            goto done;
        }
        if (!picture_matches(decoded, frame)) {
            why = "decoded colors or moving bar do not match";
            goto done;
        }
    }
    why = NULL;
done:
    extdisplay_decoder_close(dec);
    extdisplay_encode_close(enc);
    if (why) {
        if (frame >= 0) fprintf(stderr, "FAIL %s round-trip (frame %d): %s\n", name, frame, why);
        else fprintf(stderr, "FAIL %s round-trip: %s\n", name, why);
        return 1;
    }
    printf("PASS %s round-trip (five frames, exact dimensions, matching colors and motion)\n", name);
    return 0;
}

static int input_guards(void)
{
    static const struct extdisplay_encode_cfg invalid[] = {
        { .codec = EXTDISPLAY_CODEC_H264, .width = 0, .height = HEIGHT, .fps = FPS, .software_only = 1 },
        { .codec = EXTDISPLAY_CODEC_H264, .width = WIDTH, .height = 0, .fps = FPS, .software_only = 1 },
        { .codec = EXTDISPLAY_CODEC_H264, .width = EXTDISPLAY_DIM_MAX + 2, .height = HEIGHT, .fps = FPS, .software_only = 1 },
        { .codec = EXTDISPLAY_CODEC_H264, .width = 63, .height = HEIGHT, .fps = FPS, .software_only = 1 },
        { .codec = EXTDISPLAY_CODEC_H264, .width = 65, .height = HEIGHT, .fps = FPS, .software_only = 1 },
        { .codec = EXTDISPLAY_CODEC_H264, .width = WIDTH, .height = HEIGHT, .fps = 0, .software_only = 1 },
        { .codec = EXTDISPLAY_CODEC_H264, .width = WIDTH, .height = HEIGHT, .fps = EXTDISPLAY_FPS_MAX + 1, .software_only = 1 },
        { .codec = (enum extdisplay_codec)999, .width = WIDTH, .height = HEIGHT, .fps = FPS, .software_only = 1 },
        /* Above level 5.2: a picture of too many blocks, and too many blocks a second. */
        { .codec = EXTDISPLAY_CODEC_H264, .width = 5120, .height = 2880, .fps = FPS, .software_only = 1 },
        { .codec = EXTDISPLAY_CODEC_H264, .width = 3840, .height = 2160, .fps = 120, .software_only = 1 },
    };
    char err[256];
    struct extdisplay_encoder *enc = NULL;
    for (size_t i = 0; i < sizeof invalid / sizeof invalid[0]; i++) {
        if (extdisplay_encode_open(&invalid[i], &enc, err, sizeof err) != -1 || enc || !err[0]) {
            fprintf(stderr, "FAIL invalid input guards: configuration %zu was not rejected with a reason\n", i);
            extdisplay_encode_close(enc);
            return 1;
        }
    }
    if (extdisplay_encode_open(NULL, &enc, err, sizeof err) != -1 || enc || !err[0] ||
        extdisplay_encode_open(&fixture, NULL, err, sizeof err) != -1 || !err[0]) {
        fprintf(stderr, "FAIL invalid input guards: missing configuration or output was accepted\n");
        extdisplay_encode_close(enc);
        return 1;
    }
    if (extdisplay_encode_open(&fixture, &enc, err, sizeof err) < 0) {
        fprintf(stderr, "FAIL invalid input guards: cannot open encoder: %s\n", err);
        return 1;
    }
    static const uint32_t picture[HEIGHT * STRIDE];
    const uint8_t *au = (const uint8_t *)picture;
    size_t len = 1;
    int good = extdisplay_encode_frame(NULL, picture, STRIDE, 0, &au, &len) == -1 && !au && !len &&
        extdisplay_encode_frame(enc, NULL, STRIDE, 0, &au, &len) == -1 &&
        extdisplay_encode_frame(enc, picture, WIDTH - 1, 0, &au, &len) == -1 &&
        extdisplay_encode_frame(enc, picture, INT_MAX, 0, &au, &len) == -1 &&
        extdisplay_encode_frame(enc, picture, STRIDE, 0, NULL, &len) == -1 &&
        extdisplay_encode_frame(enc, picture, STRIDE, 0, &au, NULL) == -1;
    extdisplay_encode_close(enc);
    if (!good) {
        fprintf(stderr, "FAIL invalid input guards: missing frame argument or invalid stride was accepted\n");
        return 1;
    }
    puts("PASS invalid input guards");
    return 0;
}

/* What is asked for, what a codec can carry of it, and its bit rate. */
static int limits(void)
{
    static const struct { enum extdisplay_codec codec; uint32_t ask[3], fit[3], kbps; } cases[] = {
        { EXTDISPLAY_CODEC_H264, { 1920, 1080, 60 }, { 1920, 1080, 60 }, 35000 },
        { EXTDISPLAY_CODEC_HEVC, { 1920, 1080, 60 }, { 1920, 1080, 60 }, 26250 },
        { EXTDISPLAY_CODEC_HEVC, { 1920, 1080, 240 }, { 1920, 1080, 240 }, 52500 }, /* four times the rate, twice the bits */
        { EXTDISPLAY_CODEC_H264, { 3840, 2160, 60 }, { 3840, 2160, 60 }, 140000 },
        { EXTDISPLAY_CODEC_H264, { 3840, 2160, 120 }, { 3840, 2160, 64 }, 0 }, /* 2073600 blocks a second */
        { EXTDISPLAY_CODEC_H264, { 4096, 2304, 60 }, { 4096, 2304, 56 }, 0 },  /* 36864 blocks, the whole of level 5.2 */
        { EXTDISPLAY_CODEC_HEVC, { 5120, 2880, 120 }, { 5120, 2880, 120 }, 200000 },
        { EXTDISPLAY_CODEC_HEVC, { 8192, 4320, 240 }, { 8192, 4320, 120 }, 200000 },
        { EXTDISPLAY_CODEC_HEVC, { 641, 481, 1000 }, { 640, 480, EXTDISPLAY_FPS_MAX }, 0 },
        { EXTDISPLAY_CODEC_HEVC, { 1, 1, 1 }, { EXTDISPLAY_DIM_MIN, EXTDISPLAY_DIM_MIN, 1 }, 4000 },
    };
    int failed = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        struct extdisplay_encode_cfg cfg = { .codec = cases[i].codec, .width = cases[i].ask[0], .height = cases[i].ask[1],
                                             .fps = cases[i].ask[2] };
        extdisplay_encode_fit(&cfg);
        uint32_t kbps = extdisplay_encode_kbps(&cfg);
        if (cfg.width == cases[i].fit[0] && cfg.height == cases[i].fit[1] && cfg.fps == cases[i].fit[2] &&
            (!cases[i].kbps || kbps == cases[i].kbps)) continue;
        fprintf(stderr, "FAIL codec limits: case %zu became %ux%u at %u, %u kb/s\n", i, cfg.width, cfg.height, cfg.fps, kbps);
        failed = 1;
    }
    /* What does not fit is made smaller in its own proportions, and by no more than it has to. */
    static const uint32_t large[][2] = { { 5120, 2880 }, { 8192, 8192 }, { 3000, 8192 }, { UINT32_MAX, UINT32_MAX } };
    for (size_t i = 0; i < sizeof large / sizeof large[0]; i++) {
        struct extdisplay_encode_cfg cfg = { .codec = EXTDISPLAY_CODEC_H264, .width = large[i][0], .height = large[i][1], .fps = 60 };
        double w = large[i][0] > EXTDISPLAY_DIM_MAX ? EXTDISPLAY_DIM_MAX : large[i][0];
        double h = large[i][1] > EXTDISPLAY_DIM_MAX ? EXTDISPLAY_DIM_MAX : large[i][1];
        extdisplay_encode_fit(&cfg);
        uint32_t blocks = (cfg.width + 15) / 16 * ((cfg.height + 15) / 16);
        double skew = cfg.width / w - cfg.height / h;
        if (blocks <= 36864 && blocks >= 36864 * 97 / 100 && skew < 0.002 && skew > -0.002 &&
            !(cfg.width & 1) && !(cfg.height & 1)) continue;
        fprintf(stderr, "FAIL codec limits: %ux%u became %ux%u\n", large[i][0], large[i][1], cfg.width, cfg.height);
        failed = 1;
    }
    if (!failed) puts("PASS codec limits: size, then rate, by each codec's level; the bit rate by size, rate and codec");
    return failed;
}

int main(void)
{
    int failed = round_trip(EXTDISPLAY_CODEC_H264);
    failed |= round_trip(EXTDISPLAY_CODEC_HEVC);
    if (!failed) {
        puts("PASS four-byte Annex-B invariant (all H.264 and HEVC access units)");
        puts("PASS forced IDR with inline parameter sets (H.264 SPS/PPS; HEVC VPS/SPS/PPS)");
    }
    failed |= input_guards();
    failed |= limits();
    return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
