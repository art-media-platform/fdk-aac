/*
 * ampaac host tests: the codec driven through its FMOD description against fake_fmod's memory files.
 * Usage: ampaac_test <fixtures dir>
 */
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "fake_fmod.h"
#include "ampaac.h"

F_EXPORT FMOD_CODEC_DESCRIPTION* F_CALL AMPAAC_GetCodecDescription(void);

static int failures;
static int checks;

#define CHECK(cond, ...)                                                   \
    do {                                                                   \
        checks++;                                                          \
        if (!(cond)) {                                                     \
            failures++;                                                    \
            printf("  FAIL %s:%d: ", __FILE__, __LINE__);                  \
            printf(__VA_ARGS__);                                           \
            printf("\n");                                                  \
        }                                                                  \
    } while (0)

typedef struct blob {
    unsigned char* data;
    unsigned int   size;
} blob;

typedef struct decoded {
    int          rate;
    int          channels;
    unsigned int frames;
    unsigned int declaredLength;   /* waveformat.lengthpcm at open */
    unsigned int tagAtOpenMs;      /* AMP_AAC_LENGTH_TAG after open, 0 if none */
    unsigned int tagAtEndMs;       /* ... after EOF */
    int          rateTags;         /* "Sample Rate Change" tags raised */
    char         profiles[128];    /* AMP_AAC_PROFILE_TAG values sent, '>' between */
    unsigned int bitrateBps;       /* last AMP_AAC_BITRATE_TAG value, 0 if none */
    short*       pcm;
} decoded;

typedef struct fixture {
    const char* name;
    int         rate;
    int         channels;
    int         mp4;       /* M4A: exact length, priming trimmed to the source's first sample */
    int         moovEnd;   /* moov follows mdat: cutting the file's end cuts moov */
    const char* profile;   /* AMP_AAC_PROFILE_TAG */
    unsigned int bps;     /* AMP_AAC_BITRATE_TAG at the end: payload bytes over their exact duration */
} fixture;

static const fixture fixtures[] = {
    { "adts_lc_44k_stereo.aac",   44100, 2, 0, 0, "AAC-LC",   51596 },
    { "adts_lc_22k_mono.aac",     22050, 1, 0, 0, "AAC-LC",   20194 },
    { "adts_he_48k_stereo.aac",   48000, 2, 0, 0, "HE-AAC",   30614 },
    { "adts_hev2_48k_stereo.aac", 48000, 2, 0, 0, "HE-AACv2", 22839 },
    { "m4a_lc_44k_stereo.m4a",    44100, 2, 1, 0, "AAC-LC",   51596 },
    { "m4a_he_48k_stereo.m4a",    48000, 2, 1, 0, "HE-AAC",   30614 },
    { "m4a_hev2_48k_stereo.m4a",  48000, 2, 1, 0, "HE-AACv2", 22839 },
    { "m4a_lc_44k_moovend.m4a",   44100, 2, 1, 1, "AAC-LC",   51596 },   /* moov after mdat */
    { "m4a_lc_44k_elst.m4a",      44100, 2, 1, 0, "AAC-LC",   51596 },   /* gapless from elst, no iTunSMPB */
};

static const char* fixtureDir;

static blob load(const char* name) {
    blob  out = { NULL, 0 };
    char  path[1024];
    FILE* file;
    long  size;

    snprintf(path, sizeof(path), "%s/%s", fixtureDir, name);
    file = fopen(path, "rb");
    if (!file) {
        printf("  cannot open %s\n", path);
        exit(2);
    }
    fseek(file, 0, SEEK_END);
    size = ftell(file);
    fseek(file, 0, SEEK_SET);
    out.data = (unsigned char*)malloc((size_t)size + 1);
    out.size = (unsigned int)fread(out.data, 1, (size_t)size, file);
    fclose(file);
    return out;
}

static FMOD_CODEC_DESCRIPTION* codec(void) {
    return AMPAAC_GetCodecDescription();
}

static FMOD_RESULT open_file(fake_file* file, FMOD_MODE mode) {
    return codec()->open(&file->state, FMOD_CREATESTREAM | mode, NULL);
}

static void close_file(fake_file* file) {
    codec()->close(&file->state);
}

/* Reads until EOF in `chunk`-frame requests; out->pcm holds every frame. */
static FMOD_RESULT read_all(fake_file* file, unsigned int chunk, decoded* out) {
    unsigned int cap = 1 << 16;
    int          channels = file->state.waveformat->channels;

    out->rate     = file->state.waveformat->frequency;
    out->channels = channels;
    out->frames   = 0;
    out->pcm      = (short*)malloc((size_t)cap * channels * sizeof(short));
    for (;;) {
        unsigned int got = 0;
        FMOD_RESULT  res;

        if (out->frames + chunk > cap) {
            cap *= 2;
            out->pcm = (short*)realloc(out->pcm, (size_t)cap * channels * sizeof(short));
        }
        res = codec()->read(&file->state, out->pcm + (size_t)out->frames * channels, chunk, &got);
        out->frames += got;
        if (res == FMOD_ERR_FILE_EOF) {
            return FMOD_OK;
        }
        if (res != FMOD_OK) {
            return res;
        }
        if (got == 0) {
            return FMOD_ERR_INTERNAL;   /* FMOD_OK with nothing would spin FMOD's stream thread */
        }
    }
}

static FMOD_RESULT decode_blob(const unsigned char* data, unsigned int size, unsigned int chunk, decoded* out) {
    fake_file   file;
    FMOD_RESULT res;

    memset(out, 0, sizeof(*out));
    fake_file_init(&file, data, size);
    res = open_file(&file, 0);
    if (res != FMOD_OK) {
        return res;
    }
    out->declaredLength = file.state.waveformat->lengthpcm;
    out->tagAtOpenMs    = file.lengthTags ? file.lengthTagMs : 0;
    res = read_all(&file, chunk, out);
    out->tagAtEndMs     = file.lengthTags ? file.lengthTagMs : 0;
    out->rateTags       = file.sampleRateTags;
    memcpy(out->profiles, file.profiles, sizeof(out->profiles));
    out->bitrateBps     = file.bitrateBps;
    close_file(&file);
    return res;
}

/* RMS of one channel over frames [from, from + count). */
static double channel_rms(const decoded* d, int channel, unsigned int from, unsigned int count) {
    double       sum = 0;
    unsigned int i;

    for (i = from; i < from + count && i < d->frames; i++) {
        double v = d->pcm[(size_t)i * d->channels + channel];
        sum += v * v;
    }
    return count ? sqrt(sum / count) : 0;
}

static unsigned int frames_to_ms(unsigned int frames, int rate) {
    return rate > 0 ? (unsigned int)((unsigned long long)frames * 1000u / (unsigned int)rate) : AMPAAC_UNKNOWN;
}

/* Frequency of one channel from positive-going zero crossings over [from, from + count). */
static double tone_hz(const decoded* d, int channel, unsigned int from, unsigned int count) {
    unsigned int crossings = 0;
    unsigned int n;

    if (from + count > d->frames) {
        return 0;
    }
    for (n = from + 1; n < from + count; n++) {
        short prev = d->pcm[(size_t)(n - 1) * d->channels + channel];
        short cur  = d->pcm[(size_t)n * d->channels + channel];
        if (prev < 0 && cur >= 0) {
            crossings++;
        }
    }
    return (double)crossings * d->rate / count;
}

static double rms(const short* pcm, unsigned int samples) {
    double       sum = 0;
    unsigned int n;
    for (n = 0; n < samples; n++) {
        sum += (double)pcm[n] * pcm[n];
    }
    return samples ? sqrt(sum / samples) : 0;
}

static void check_tones(const decoded* d, const char* what) {
    unsigned int from  = (unsigned int)d->rate;          /* 1.0 s .. 2.0 s */
    unsigned int count = (unsigned int)d->rate;
    double       left  = tone_hz(d, 0, from, count);

    CHECK(fabs(left - 440) < 440 * 0.015, "%s: left tone %.1f Hz, want 440", what, left);
    if (d->channels == 2) {
        double right = tone_hz(d, 1, from, count);
        CHECK(fabs(right - 660) < 660 * 0.015, "%s: right tone %.1f Hz, want 660", what, right);
    }
}

/* Largest sample difference between a post-seek decode (from `target`) and the continuous decode, over
   [from, from + frames) past the target. */
static double seek_divergence(const decoded* whole, const decoded* tail, unsigned int target, unsigned int from, unsigned int frames) {
    double       worst = 0;
    unsigned int n;

    for (n = from * (unsigned int)whole->channels;
         n < (from + frames) * (unsigned int)whole->channels && n < tail->frames * (unsigned int)whole->channels; n++) {
        double diff = fabs((double)tail->pcm[n] - whole->pcm[(size_t)target * whole->channels + n]);
        if (diff > worst) {
            worst = diff;
        }
    }
    return worst;
}

typedef enum seek_setup {
    SEEK_FRESH   = 0,   /* before anything decoded: the header walk */
    SEEK_PLAYING = 1,   /* after decoding past the target, not to EOF: a warm decoder */
    SEEK_AFTER_EOF = 2  /* after the drain: the decoder is re-primed */
} seek_setup;

/* Opens, decodes per `setup`, seeks to target and decodes to EOF. */
static FMOD_RESULT seek_and_decode(const blob* src, seek_setup setup, unsigned int target, decoded* tail, fake_file* file) {
    FMOD_RESULT res;

    fake_file_init(file, src->data, src->size);
    res = open_file(file, 0);
    if (res != FMOD_OK) {
        memset(tail, 0, sizeof(*tail));
        return res;
    }
    codec()->setposition(&file->state, 0, 0, FMOD_TIMEUNIT_PCM);   /* FMOD rewinds right after open */
    if (setup == SEEK_AFTER_EOF) {
        read_all(file, 4096, tail);
        free(tail->pcm);
    } else if (setup == SEEK_PLAYING) {
        static short scratch[4096 * AMPAAC_MAX_CHANNELS];
        unsigned int played = 0;
        while (played < target + (unsigned int)file->state.waveformat->frequency / 2) {
            unsigned int got = 0;
            if (codec()->read(&file->state, scratch, 4096, &got) != FMOD_OK || got == 0) {
                break;
            }
            played += got;
        }
    }
    res = codec()->setposition(&file->state, 0, target, FMOD_TIMEUNIT_PCM);
    if (res == FMOD_OK) {
        res = read_all(file, 4096, tail);
    }
    close_file(file);
    return res;
}

static void test_fixture(const fixture* fx) {
    blob         src = load(fx->name);
    decoded      whole;
    fake_file    file;
    FMOD_RESULT  res;
    unsigned int want = (unsigned int)(3.0 * fx->rate);

    printf("%s\n", fx->name);

    res = decode_blob(src.data, src.size, 4096, &whole);
    CHECK(res == FMOD_OK, "decode: result %d", res);
    CHECK(whole.rate == fx->rate, "rate %d, want %d", whole.rate, fx->rate);
    CHECK(whole.channels == fx->channels, "channels %d, want %d", whole.channels, fx->channels);
    CHECK(strcmp(whole.profiles, fx->profile) == 0, "profile tags %s, want %s once", whole.profiles, fx->profile);
    CHECK(whole.bitrateBps == fx->bps, "bitrate tag %u bps, want %u", whole.bitrateBps, fx->bps);
    check_tones(&whole, "whole");

    if (fx->mp4) {
        /* M4A: exact length declared to FMOD; priming and padding trimmed (alignment: test_alignment). */
        CHECK(whole.frames == want, "decoded %u frames, want exactly 3.0 s (%u)", whole.frames, want);
        CHECK(whole.declaredLength == want, "declared length %u, want %u", whole.declaredLength, want);
    } else {
        /* ADTS declares no length: its length travels as a tag. The open's walk reaches these short files' end, so the
           tag at open is already the decoded length. */
        CHECK(whole.frames >= want && whole.frames <= want + want / 10,
              "decoded %u frames, want 3.0 s (%u) plus encoder priming and padding", whole.frames, want);
        CHECK(whole.declaredLength == AMPAAC_UNKNOWN, "declared length %u, want unknown", whole.declaredLength);
        CHECK(whole.tagAtOpenMs == frames_to_ms(whole.frames, whole.rate), "length tag at open %u ms, want the walked %u ms",
              whole.tagAtOpenMs, frames_to_ms(whole.frames, whole.rate));
    }
    CHECK(whole.tagAtEndMs == frames_to_ms(whole.frames, whole.rate),
          "length tag at EOF %u ms, want exact %u ms", whole.tagAtEndMs, frames_to_ms(whole.frames, whole.rate));

    /* FMOD_ACCURATETIME: M4A declares its exact length; ADTS walks the stream at open and tags the count. */
    fake_file_init(&file, src.data, src.size);
    res = open_file(&file, FMOD_ACCURATETIME);
    CHECK(res == FMOD_OK && file.state.waveformat->lengthpcm == (fx->mp4 ? whole.frames : AMPAAC_UNKNOWN)
              && file.lengthTagMs == frames_to_ms(whole.frames, whole.rate),
          "ACCURATETIME declared length %u, length tag %u ms (want %u frames)", res == FMOD_OK ? file.state.waveformat->lengthpcm : 0,
          file.lengthTagMs, whole.frames);
    if (res == FMOD_OK) {
        close_file(&file);
    }

    /* Trailing tags (an APE footer, then ID3v1) follow the last frame: the length tag stays exact at EOF and in
       the ACCURATETIME walk. */
    if (!fx->mp4) {
        unsigned char* tagged = (unsigned char*)malloc(src.size + 160);
        decoded        trailed;

        memcpy(tagged, src.data, src.size);
        memset(tagged + src.size, 0, 160);
        memcpy(tagged + src.size, "APETAGEX", 8);
        memcpy(tagged + src.size + 32, "TAG", 3);
        res = decode_blob(tagged, src.size + 160, 4096, &trailed);
        CHECK(res == FMOD_OK && trailed.frames == whole.frames && trailed.tagAtEndMs == frames_to_ms(whole.frames, whole.rate),
              "trailing tags: %d, %u frames, length tag %u ms (want %u frames, %u ms)", res, trailed.frames,
              trailed.tagAtEndMs, whole.frames, frames_to_ms(whole.frames, whole.rate));
        free(trailed.pcm);
        fake_file_init(&file, tagged, src.size + 160);
        res = open_file(&file, FMOD_ACCURATETIME);
        CHECK(res == FMOD_OK && file.state.waveformat->lengthpcm == AMPAAC_UNKNOWN
                  && file.lengthTagMs == frames_to_ms(whole.frames, whole.rate),
              "ACCURATETIME with trailing tags: declared %u, length tag %u ms (want %u frames)",
              res == FMOD_OK ? file.state.waveformat->lengthpcm : 0, file.lengthTagMs, whole.frames);
        if (res == FMOD_OK) {
            close_file(&file);
        }
        free(tagged);
    }

    /* Trickling reads decode bit-identically. */
    {
        decoded trickle;
        fake_file_init(&file, src.data, src.size);
        file.maxChunk = 97;
        res = open_file(&file, 0);
        CHECK(res == FMOD_OK, "trickle open %d", res);
        if (res == FMOD_OK) {
            read_all(&file, 1000, &trickle);
            close_file(&file);
            CHECK(trickle.frames == whole.frames
                  && memcmp(trickle.pcm, whole.pcm, (size_t)whole.frames * whole.channels * sizeof(short)) == 0,
                  "trickled decode differs (%u vs %u frames)", trickle.frames, whole.frames);
            free(trickle.pcm);
        }
    }

    /* Rewind right after open (FMOD does this): nothing is skipped. */
    {
        decoded again;
        fake_file_init(&file, src.data, src.size);
        open_file(&file, 0);
        res = codec()->setposition(&file.state, 0, 0, FMOD_TIMEUNIT_PCM);
        CHECK(res == FMOD_OK, "setposition(0) %d", res);
        read_all(&file, 4096, &again);
        CHECK(again.frames == whole.frames
              && memcmp(again.pcm, whole.pcm, (size_t)whole.frames * whole.channels * sizeof(short)) == 0,
              "decode after setposition(0) differs (%u vs %u frames)", again.frames, whole.frames);
        free(again.pcm);
        close_file(&file);
    }

    /* Exact seeks land on the continuous decode's sample positions. A warm decoder (seek while playing):
       LC is bit-exact, SBR/PS leave a few LSB of fixed-point residue after the pre-roll. A decoder that
       knows only the opening frames' SBR/PS headers (seek before decoding; seek after EOF, where the drain
       idled SBR and the decoder is re-primed) renders parametric stereo slightly differently until the
       stream's next header (~0.8 s in these fixtures), then converges. A dormant SBR (the AACDEC_INTR
       failure) shows as thousands of LSB. */
    {
        static const char* const names[] = { "fresh (open index)", "while playing", "after EOF" };
        unsigned int target = (unsigned int)(1.3 * fx->rate);
        int          setup;

        for (setup = SEEK_FRESH; setup <= SEEK_AFTER_EOF; setup++) {
            decoded tail;
            double  early;
            double  later;

            res = seek_and_decode(&src, (seek_setup)setup, target, &tail, &file);
            CHECK(res == FMOD_OK && tail.frames == whole.frames - target, "seek (%s) %d, %u frames, want %u",
                  names[setup], res, tail.frames, whole.frames - target);
            if (res != FMOD_OK) {
                continue;
            }
            early = seek_divergence(&whole, &tail, target, 0, 4096);
            later = seek_divergence(&whole, &tail, target, (unsigned int)fx->rate, 4096);
            printf("  exact seek (%s): max |diff| %.0f, %.0f after 1 s\n", names[setup], early, later);
            if (setup == SEEK_PLAYING) {
                CHECK(early <= 4, "exact seek (%s) diverges from the continuous decode (max |diff| %.0f)", names[setup], early);
            } else {
                CHECK(early <= 2048, "exact seek (%s) starts with dormant SBR/PS (max |diff| %.0f)", names[setup], early);
            }
            CHECK(later <= 4, "exact seek (%s) has not converged 1 s on (max |diff| %.0f)", names[setup], later);
            free(tail.pcm);
        }
    }

    /* No walk budget: the seek lands by the mean frame size; audio continues near the target. */
    {
        decoded      tail;
        unsigned int target = (unsigned int)(2.5 * fx->rate);
        unsigned int saved = ampaac_hop_budget_ms;

        ampaac_hop_budget_ms = 0;
        res = seek_and_decode(&src, SEEK_FRESH, target, &tail, &file);
        ampaac_hop_budget_ms = saved;
        CHECK(res == FMOD_OK, "estimated seek %d", res);
        CHECK(tail.frames + 3 * 2048 > whole.frames - target && tail.frames < whole.frames - target + 3 * 2048,
              "after estimated seek %u frames, want about %u", tail.frames, whole.frames - target);
        CHECK(tail.frames > 2048 && rms(tail.pcm, 2048 * tail.channels) > 2000, "silence after estimated seek");
        free(tail.pcm);
    }

    /* Without a source size, only M4A knows its length at open. */
    {
        decoded live;
        fake_file_init(&file, src.data, src.size);
        file.sizeUnknown = 1;
        res = open_file(&file, 0);
        CHECK(res == FMOD_OK, "unknown-size open %d", res);
        if (res == FMOD_OK) {
            if (fx->mp4) {
                CHECK(file.state.waveformat->lengthpcm == want, "unknown-size M4A: declared %u, want %u",
                      file.state.waveformat->lengthpcm, want);
            } else {
                CHECK(file.state.waveformat->lengthpcm == AMPAAC_UNKNOWN && file.lengthTags == 0,
                      "unknown-size: declared %u, %d length tags", file.state.waveformat->lengthpcm, file.lengthTags);
            }
            read_all(&file, 4096, &live);
            CHECK(live.frames == whole.frames, "unknown-size decoded %u, want %u", live.frames, whole.frames);
            free(live.pcm);
            close_file(&file);
        }
    }

    /* ICY cut: the capture starts mid-frame (ADTS only). */
    if (!fx->mp4) {
        unsigned int   junk = 700;
        unsigned char* cut = (unsigned char*)malloc(src.size + junk);
        decoded        icy;
        unsigned int   n;
        unsigned int   seed = 12345;

        for (n = 0; n < junk; n++) {
            seed = (unsigned int)(((unsigned long long)seed * 1103515245u + 12345u) & 0xFFFFFFFFu);
            cut[n] = (unsigned char)(seed >> 16);
        }
        memcpy(cut + junk, src.data, src.size);
        res = decode_blob(cut, src.size + junk, 4096, &icy);
        CHECK(res == FMOD_OK && icy.frames == whole.frames, "junk-prefixed decode %d, %u frames (want %u)", res, icy.frames, whole.frames);
        free(icy.pcm);

        /* ID3v2 ahead of the frames. */
        memset(cut, 0, junk);
        memcpy(cut, "ID3\x04\x00\x00\x00\x00\x05\x32", 10);   /* synchsafe 0x2B2 = 690 bytes of tag body */
        res = decode_blob(cut, src.size + junk, 4096, &icy);
        CHECK(res == FMOD_OK && icy.frames == whole.frames, "ID3-prefixed decode %d, %u frames (want %u)", res, icy.frames, whole.frames);
        free(icy.pcm);

        /* Tags between joined copies (ID3v2, ID3v1, ID3v2): the frame ahead of each tag decodes. */
        {
            unsigned char* joined = (unsigned char*)malloc(4 * src.size + 3 * junk);
            unsigned int   at = 0;

            for (n = 0; n < 4; n++) {
                memcpy(joined + at, src.data, src.size);
                at += src.size;
                if (n == 1) {
                    memset(joined + at, 0, 128);
                    memcpy(joined + at, "TAG", 3);
                    at += 128;
                } else if (n < 3) {
                    memcpy(joined + at, cut, junk);
                    at += junk;
                }
            }
            res = decode_blob(joined, at, 4096, &icy);
            CHECK(res == FMOD_OK && icy.frames == 4 * whole.frames, "tag-joined decode %d, %u frames (want %u)", res, icy.frames,
                  4 * whole.frames);
            free(icy.pcm);
            free(joined);
        }
        free(cut);
    }

    /* Truncated mid-frame and corrupted in the middle: decode completes. */
    {
        unsigned char* bad = (unsigned char*)malloc(src.size);
        decoded        damaged;

        res = decode_blob(src.data, src.size - 333, 4096, &damaged);
        if (fx->moovEnd) {
            CHECK(res == FMOD_ERR_FORMAT, "truncated moov: open %d, want FMOD_ERR_FORMAT", res);
        } else {
            CHECK(res == FMOD_OK && damaged.frames <= whole.frames && damaged.frames > whole.frames / 2,
                  "truncated decode %d, %u frames", res, damaged.frames);
            free(damaged.pcm);
        }

        memcpy(bad, src.data, src.size);
        memset(bad + src.size / 2, 0, 200);
        res = decode_blob(bad, src.size, 4096, &damaged);
        CHECK(res == FMOD_OK && damaged.frames + 8 * 2048 > whole.frames && damaged.frames <= whole.frames + 8 * 2048,
              "corrupted decode %d, %u frames (clean %u)", res, damaged.frames, whole.frames);
        /* Concealment runs at the core rate under implicit SBR: it must not read as a rate change. */
        CHECK(damaged.rateTags == 0, "corrupted decode raised %d Sample Rate Change tags", damaged.rateTags);
        free(damaged.pcm);
        free(bad);
    }

    CHECK(fake_live_allocations() == 0, "%ld allocations leaked", fake_live_allocations());
    free(whole.pcm);
    free(src.data);
}

/* The analytic chirp make_fixtures.py encodes: left 200 Hz → 4 kHz, right 4 kHz → 200 Hz over 1.5 s. */
static double chirp_ideal(int n, int rate, int rising) {
    const double seconds = 1.5;
    const double low = 200.0;
    const double high = 4000.0;
    double       t = (double)n / rate;
    double       f0 = rising ? low : high;
    double       f1 = rising ? high : low;
    return sin(6.283185307179586 * (f0 * t + (f1 - f0) / (2 * seconds) * t * t));
}

static double chirp_correlation(const decoded* d, int lag) {
    double sum = 0;
    int    n;
    for (n = d->rate / 5; n < (int)(1.2 * d->rate) && n < (int)d->frames; n += 2) {
        int m = n + lag;
        if (m < 0) {
            continue;
        }
        sum += d->pcm[(size_t)n * 2] * chirp_ideal(m, d->rate, 1) + d->pcm[(size_t)n * 2 + 1] * chirp_ideal(m, d->rate, 0);
    }
    return sum;
}

/* The lag at which decoded[n] best matches source[n + lag] (coarse, then fine). */
static int chirp_lag(const decoded* d) {
    int    lag;
    int    best = 0;
    double bestSum = -1e300;
    int    center;

    for (lag = -4500; lag <= 4500; lag += 4) {
        double sum = chirp_correlation(d, lag);
        if (sum > bestSum) {
            bestSum = sum;
            best    = lag;
        }
    }
    center = best;
    for (lag = center - 4; lag <= center + 4; lag++) {
        double sum = chirp_correlation(d, lag);
        if (sum > bestSum) {
            bestSum = sum;
            best    = lag;
        }
    }
    return best;
}

/*
 * Output lines up with the encoder's input: fdk's own delay (outputDelay) is trimmed with the container's
 * priming, and drained back at the end. M4A lands on the source sample for sample; ADTS carries no
 * priming information, so it sits exactly the encoder's 2112-sample priming late (Apple's decoder does
 * the same).
 */
static void test_alignment(void) {
    static const struct { const char* name; int rate; int lag; } cases[] = {
        { "chirp_lc_44k.m4a", 44100, 0 },
        { "chirp_he_48k.m4a", 48000, 0 },
        { "chirp_lc_44k.aac", 44100, -2112 },
    };
    unsigned int i;

    printf("alignment\n");
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        blob        src = load(cases[i].name);
        decoded     d;
        FMOD_RESULT res = decode_blob(src.data, src.size, 4096, &d);
        int         lag;

        CHECK(res == FMOD_OK && d.channels == 2, "%s: decode %d", cases[i].name, res);
        if (res == FMOD_OK && d.channels == 2) {
            lag = chirp_lag(&d);
            printf("  %s: output[n] = source[n %+d]\n", cases[i].name, lag);
            CHECK(lag == cases[i].lag, "%s: output sits at source[n %+d], want %+d", cases[i].name, lag, cases[i].lag);
            if (cases[i].lag == 0) {
                /* The drain restored the tail: the last 50 ms still carries the chirp. */
                unsigned int want = (unsigned int)(1.5 * cases[i].rate);
                unsigned int tail = (unsigned int)cases[i].rate / 20;
                CHECK(d.frames == want, "%s: decoded %u frames, want %u", cases[i].name, d.frames, want);
                CHECK(d.frames >= tail && rms(d.pcm + (size_t)(d.frames - tail) * 2, tail * 2) > 4000,
                      "%s: the last 50 ms is near-silent (drain lost)", cases[i].name);
            }
            free(d.pcm);
        }
        free(src.data);
    }
    CHECK(fake_live_allocations() == 0, "alignment: %ld allocations leaked", fake_live_allocations());
}

/*
 * Stack depth. fdk-aac keeps its scratch on the stack (libSYS genericStds.h C_ALLOC_SCRATCH_START):
 * CAacDecoder_DecodeFrame alone is a 35.9 KB frame (clang -O2, arm64), and a full decode peaks near
 * 50 KB. FMOD runs codec reads on its STREAM thread (96 KiB by default) and opens on NONBLOCKING
 * (112 KiB), under 2x headroom; the AMP client raises both to 192 KiB (FMOD.Thread.SetAttributes before
 * the first System). Each fixture's open, rewind, header-walk seek and decode run on a painted stack;
 * the high-water mark must leave 3x headroom under 192 KiB.
 */
#define STACK_SIZE  (256u * 1024u)
#define STACK_LIMIT (64u * 1024u)

typedef struct stack_job {
    blob        src;
    FMOD_RESULT res;
} stack_job;

static void* stack_job_run(void* arg) {
    stack_job* job = (stack_job*)arg;
    fake_file  file;
    decoded    out;

    fake_file_init(&file, job->src.data, job->src.size);
    job->res = open_file(&file, 0);
    if (job->res == FMOD_OK) {
        codec()->setposition(&file.state, 0, 0, FMOD_TIMEUNIT_PCM);
        codec()->setposition(&file.state, 0, (unsigned int)file.state.waveformat->frequency, FMOD_TIMEUNIT_PCM);
        job->res = read_all(&file, 4096, &out);
        free(out.pcm);
        close_file(&file);
    }
    return NULL;
}

static unsigned int peak_stack(stack_job* job) {
    unsigned char* stack = NULL;
    pthread_attr_t attr;
    pthread_t      thread;
    unsigned int   untouched = 0;

    if (posix_memalign((void**)&stack, 16384, STACK_SIZE) != 0) {
        return STACK_SIZE;
    }
    memset(stack, 0xA5, STACK_SIZE);
    pthread_attr_init(&attr);
    pthread_attr_setstack(&attr, stack, STACK_SIZE);
    pthread_create(&thread, &attr, stack_job_run, job);
    pthread_join(thread, NULL);
    pthread_attr_destroy(&attr);
    while (untouched < STACK_SIZE && stack[untouched] == 0xA5) {
        untouched++;   /* the stack grows down: the painted floor survives */
    }
    free(stack);
    return STACK_SIZE - untouched;
}

static void test_stack_depth(void) {
    /* The multichannel fixtures run fdk's channel mapping and downmix paths the stereo ones do not. */
    static const char* const multichannel[] = { "adts_lc_44k_3ch.aac", "adts_lc_44k_5ch_then_stereo.aac" };
    unsigned int             stereo = sizeof(fixtures) / sizeof(fixtures[0]);
    unsigned int             i;
    unsigned int             worst = 0;

    printf("stack depth\n");
    for (i = 0; i < stereo + sizeof(multichannel) / sizeof(multichannel[0]); i++) {
        const char*  name = i < stereo ? fixtures[i].name : multichannel[i - stereo];
        stack_job    job;
        unsigned int used;

        job.src = load(name);
        job.res = FMOD_OK;
        used    = peak_stack(&job);
        CHECK(job.res == FMOD_OK, "%s: decode on the painted stack %d", name, job.res);
        if (used > worst) {
            worst = used;
        }
        printf("  %-32s %6u bytes\n", name, used);
        free(job.src.data);
    }
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
    worst = 0;   /* ASan frames are several times larger; the budget applies to release builds */
#endif
#endif
    CHECK(worst <= STACK_LIMIT, "peak stack %u bytes, want at most %u (3x headroom under 192 KiB)", worst, STACK_LIMIT);
}

static void expect_format_error(const char* what, const unsigned char* data, unsigned int size) {
    fake_file   file;
    FMOD_RESULT res;

    fake_file_init(&file, data, size);
    res = open_file(&file, 0);
    CHECK(res == FMOD_ERR_FORMAT, "%s: open %d, want FMOD_ERR_FORMAT", what, res);
    if (res == FMOD_OK) {
        close_file(&file);
    }
    CHECK(fake_live_allocations() == 0, "%s: %ld allocations leaked", what, fake_live_allocations());
}

static unsigned char* repeat_blob(const blob* src, unsigned int copies, unsigned int* size);

static void test_rejects(void) {
    static unsigned char buf[65536];
    unsigned int         n;
    unsigned int         seed = 99;
    fake_file            file;
    FMOD_RESULT          res;

    printf("rejects\n");

    /* MPEG-1 Layer III, 128 kbps, 44.1 kHz: 417-byte frames. */
    memset(buf, 0, sizeof(buf));
    for (n = 0; n + 417 <= 20 * 417; n += 417) {
        buf[n] = 0xFF; buf[n + 1] = 0xFB; buf[n + 2] = 0x90; buf[n + 3] = 0x64;
    }
    expect_format_error("mp3", buf, 20 * 417);

    memset(buf, 0, sizeof(buf));
    memcpy(buf, "RIFF\x24\x00\x01\x00WAVEfmt ", 16);
    expect_format_error("wav", buf, 4096);
    memcpy(buf, "OggS", 4);
    expect_format_error("ogg", buf, 4096);
    memcpy(buf, "\x00\x00\x00\x20" "ftypM4A ", 12);
    expect_format_error("ftyp without moov", buf, 4096);

    /* A foreign magic ahead of real ADTS frames: the resync would skip these bytes and open the stream, so
       only the magic check rejects them (formats FMOD tries after ampaac, or level with it: FLAC, AIFF). */
    {
        static const struct { const char* name; const char* magic; unsigned int size; } tagged[] = {
            { "flac magic + adts", "fLaC", 4 },
            { "aiff magic + adts", "FORM\x00\x00\x51\x00" "AIFF", 12 },
            { "ogg magic + adts",  "OggS", 4 },
            { "wav magic + adts",  "RIFF\x24\x00\x01\x00" "WAVE", 12 },
        };
        blob           adts = load("adts_lc_44k_stereo.aac");
        unsigned char* data = (unsigned char*)malloc(adts.size + 12);
        unsigned int   t;

        for (t = 0; t < sizeof(tagged) / sizeof(tagged[0]); t++) {
            memcpy(data, tagged[t].magic, tagged[t].size);
            memcpy(data + tagged[t].size, adts.data, adts.size);
            expect_format_error(tagged[t].name, data, adts.size + tagged[t].size);
        }
        free(data);
        free(adts.data);
    }

    for (n = 0; n < sizeof(buf); n++) {
        seed = (unsigned int)(((unsigned long long)seed * 1103515245u + 12345u) & 0xFFFFFFFFu);
        buf[n] = (unsigned char)(seed >> 16);
    }
    expect_format_error("random", buf, sizeof(buf));
    expect_format_error("empty", buf, 0);
    expect_format_error("tiny", buf, 5);

    /* MP4: the walk for moov stops after AMPAAC_BOX_LIMIT top-level boxes. 60 free boxes ahead of moov
       open (their bytes shift the chunk offsets, patched); 100 answer FMOD_ERR_FORMAT. */
    {
        blob         m4a = load("m4a_lc_44k_stereo.m4a");
        unsigned int counts[] = { 60, 100 };
        unsigned int c;

        for (c = 0; c < 2; c++) {
            unsigned int   ftyp = ((unsigned int)m4a.data[0] << 24) | ((unsigned int)m4a.data[1] << 16)
                                | ((unsigned int)m4a.data[2] << 8) | m4a.data[3];
            unsigned int   extra = counts[c] * 8;
            unsigned char* data = (unsigned char*)malloc(m4a.size + extra);
            unsigned int   i;
            FMOD_RESULT    want = c == 0 ? FMOD_OK : FMOD_ERR_FORMAT;

            memcpy(data, m4a.data, ftyp);
            for (i = 0; i < counts[c]; i++) {
                memcpy(data + ftyp + i * 8, "\0\0\0\x08" "free", 8);
            }
            memcpy(data + ftyp + extra, m4a.data + ftyp, m4a.size - ftyp);
            for (i = 0; i + 16 <= m4a.size + extra; i++) {
                if (memcmp(data + i, "stco", 4) == 0) {
                    unsigned int n = ((unsigned int)data[i + 8] << 24) | ((unsigned int)data[i + 9] << 16)
                                   | ((unsigned int)data[i + 10] << 8) | data[i + 11];
                    unsigned int e;
                    for (e = 0; e < n && i + 16 + e * 4 <= m4a.size + extra; e++) {
                        unsigned char* p = data + i + 12 + e * 4;
                        unsigned int   v = (((unsigned int)p[0] << 24) | ((unsigned int)p[1] << 16)
                                          | ((unsigned int)p[2] << 8) | p[3]) + extra;
                        p[0] = (unsigned char)(v >> 24);
                        p[1] = (unsigned char)(v >> 16);
                        p[2] = (unsigned char)(v >> 8);
                        p[3] = (unsigned char)v;
                    }
                    break;
                }
            }
            fake_file_init(&file, data, m4a.size + extra);
            res = open_file(&file, 0);
            CHECK(res == want, "%u free boxes ahead of moov: open %d, want %d", counts[c], res, want);
            if (res == FMOD_OK) {
                close_file(&file);
            }
            CHECK(fake_live_allocations() == 0, "free boxes: %ld allocations leaked", fake_live_allocations());
            free(data);
        }
        free(m4a.data);
    }

    /* Before the data shows ftyp or an ADTS chain, a network failure ends the open as it is (FMOD's next codec
       would wait on the same transport); any other file error answers FMOD_ERR_FORMAT, so FMOD's own codecs
       still get their turn. Reads come in 64-byte pieces, so a fault at 128 lands inside the ADTS probe window,
       before the first chain completes. */
    {
        static const struct { FMOD_RESULT fault; unsigned int at; FMOD_RESULT want; const char* what; } cases[] = {
            { FMOD_ERR_NET_SOCKET_ERROR,  0,   FMOD_ERR_NET_SOCKET_ERROR,  "socket error at 0" },
            { FMOD_ERR_HTTP_SERVER_ERROR, 0,   FMOD_ERR_HTTP_SERVER_ERROR, "server error at 0" },
            { FMOD_ERR_FILE_BAD,          0,   FMOD_ERR_FORMAT,            "file error at 0" },
            { FMOD_ERR_NET_SOCKET_ERROR,  128, FMOD_ERR_NET_SOCKET_ERROR,  "socket error in the ADTS probe" },
            { FMOD_ERR_FILE_COULDNOTSEEK, 128, FMOD_ERR_FORMAT,            "refused seek in the ADTS probe" },
        };
        blob adts = load("adts_lc_44k_stereo.aac");
        for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
            fake_file_init(&file, adts.data, adts.size);
            file.maxChunk  = 64;
            file.failAtPos = cases[c].fault;
            file.failPos   = cases[c].at;
            res = open_file(&file, 0);
            CHECK(res == cases[c].want, "%s before any AAC evidence: open %d, want %d", cases[c].what, res, cases[c].want);
            CHECK(fake_live_allocations() == 0, "%s: %ld allocations leaked", cases[c].what, fake_live_allocations());
        }
        free(adts.data);
    }

    /* After ftyp it is a load failure: the moov read at the end of the file fails. */
    {
        blob m4a = load("m4a_lc_44k_moovend.m4a");
        fake_file_init(&file, m4a.data, m4a.size);
        file.failAtPos = FMOD_ERR_NET_SOCKET_ERROR;
        file.failPos   = 8192;
        res = open_file(&file, 0);
        CHECK(res == FMOD_ERR_NET_SOCKET_ERROR, "socket error in the moov read: %d, want FMOD_ERR_NET_SOCKET_ERROR", res);
        CHECK(fake_live_allocations() == 0, "moov socket error: %ld allocations leaked", fake_live_allocations());
        free(m4a.data);
    }

    /* Mid-stream, reads return the error after the frames before it, not an end of stream. The fault sits past the
       open's 128 KiB header walk, which would otherwise meet it and end the open. */
    {
        blob           adts = load("adts_lc_44k_stereo.aac");
        unsigned int   size;
        unsigned char* data = repeat_blob(&adts, 10, &size);   /* 206,920 B */
        decoded        out;
        fake_file_init(&file, data, size);
        file.failAtPos = FMOD_ERR_NET_SOCKET_ERROR;
        file.failPos   = 160 * 1024;
        res = open_file(&file, 0);
        CHECK(res == FMOD_OK, "mid-stream fault: open %d", res);
        if (res == FMOD_OK) {
            res = read_all(&file, 4096, &out);
            CHECK(res == FMOD_ERR_NET_SOCKET_ERROR && out.frames > 0,
                  "mid-stream socket error: %d after %u frames, want FMOD_ERR_NET_SOCKET_ERROR after some", res, out.frames);
            free(out.pcm);
            close_file(&file);
        }
        CHECK(fake_live_allocations() == 0, "mid-stream fault: %ld allocations leaked", fake_live_allocations());
        free(data);
        free(adts.data);
    }
}

/* A long ADTS stream (the LC fixture's frames repeated past the index's 4096 anchors x 8 frames): the index
   halves itself as the walk fills it, and seeks through it still land exactly. */
static void test_long_adts(void) {
    blob           src = load("adts_lc_44k_stereo.aac");
    unsigned int   copies = 260;   /* 132 frames each: 34,320 frames, ~13 min */
    unsigned int   size = src.size * copies;
    unsigned char* data = (unsigned char*)malloc(size);
    decoded        whole;
    fake_file      file;
    FMOD_RESULT    res;
    unsigned int   n;

    printf("long adts\n");
    for (n = 0; n < copies; n++) {
        memcpy(data + (size_t)n * src.size, src.data, src.size);
    }
    res = decode_blob(data, size, 1 << 16, &whole);
    CHECK(res == FMOD_OK && whole.frames > 34000u * 1024u, "long decode %d, %u frames", res, whole.frames);

    fake_file_init(&file, data, size);
    res = open_file(&file, FMOD_ACCURATETIME);
    CHECK(res == FMOD_OK && file.state.waveformat->lengthpcm == AMPAAC_UNKNOWN
              && file.lengthTagMs == frames_to_ms(whole.frames, whole.rate),
          "long ACCURATETIME: declared %u, length tag %u ms (want %u frames)",
          res == FMOD_OK ? file.state.waveformat->lengthpcm : 0, file.lengthTagMs, whole.frames);
    if (res == FMOD_OK) {
        ampaac_codec* aac = (ampaac_codec*)file.state.plugindata;
        unsigned int  targets[] = { whole.frames - 44100 * 3, whole.frames / 2 + 777, 1024 * 1000 + 5 };
        unsigned int  t;

        CHECK(aac->indexStride > 8, "index stride %u: the walk never filled the index", aac->indexStride);
        for (t = 0; t < sizeof(targets) / sizeof(targets[0]); t++) {
            unsigned int got = 0;
            short        pcm[4096 * 2];
            unsigned int count;
            double       diff = 0;
            unsigned int i;

            res = codec()->setposition(&file.state, 0, targets[t], FMOD_TIMEUNIT_PCM);
            CHECK(res == FMOD_OK, "long seek %u: %d", targets[t], res);
            res = codec()->read(&file.state, pcm, 4096, &got);
            count = got < whole.frames - targets[t] ? got : whole.frames - targets[t];
            for (i = 0; i < count * 2; i++) {
                double d = fabs((double)pcm[i] - whole.pcm[(size_t)targets[t] * 2 + i]);
                diff = d > diff ? d : diff;
            }
            CHECK(res == FMOD_OK && count > 0 && diff <= 1, "long seek to %u: max |diff| %.0f over %u frames",
                  targets[t], diff, count);
        }
        close_file(&file);
    }
    free(whole.pcm);
    free(data);
    free(src.data);
    CHECK(fake_live_allocations() == 0, "long adts: %ld allocations leaked", fake_live_allocations());
}

/* fdk's mixer pins output to 1, 2, 6 or 8 channels: 3 channels extend to 6 (3/0/2.1, the new channels zero),
   and a stream whose layout changes mid-way keeps FMOD's format and reaches its end. */
static void test_channels(void) {
    static const struct { const char* name; unsigned int seconds; int parts[2]; } cases[] = {
        { "adts_lc_44k_3ch.aac",             1, { 3, 0 } },
        { "adts_lc_44k_5ch_then_stereo.aac", 2, { 5, 2 } },
    };
    unsigned int i;

    printf("channels\n");
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        blob         src = load(cases[i].name);
        decoded      out;
        unsigned int want = cases[i].seconds * 44100;
        FMOD_RESULT  res = decode_blob(src.data, src.size, 4096, &out);

        CHECK(res == FMOD_OK && out.channels == 6 && out.frames >= want && out.frames <= want + want / 10,
              "%s: %d, %d channels, %u frames (want 6 channels, %u frames plus priming)", cases[i].name, res,
              out.channels, out.frames, want);
        if (res == FMOD_OK && out.channels == 6) {
            unsigned int p;
            for (p = 0; p < 2 && cases[i].parts[p]; p++) {
                /* The middle of each 1 s part; WAV order FL FR FC LFE BL BR. */
                unsigned int from = p * 44100 + 11025;
                int          c;
                for (c = 0; c < 6; c++) {
                    int    carries = cases[i].parts[p] == 2 ? c < 2 : cases[i].parts[p] == 3 ? c < 3 : c != 3;
                    double level = channel_rms(&out, c, from, 22050);
                    CHECK(carries ? level > 1000 : level < 1, "%s part %u: channel %d rms %.1f (%s)", cases[i].name, p,
                          c, level, carries ? "want signal" : "want silence");
                }
            }
            free(out.pcm);
        }
        free(src.data);
    }
    CHECK(fake_live_allocations() == 0, "channels: %ld allocations leaked", fake_live_allocations());
}

static unsigned char* repeat_blob(const blob* src, unsigned int copies, unsigned int* size) {
    unsigned char* data = (unsigned char*)malloc((size_t)src->size * copies);
    unsigned int   n;

    for (n = 0; n < copies; n++) {
        memcpy(data + (size_t)n * src->size, src->data, src->size);
    }
    *size = src->size * copies;
    return data;
}

/* Zeroes the payload of ADTS frames [first, last), headers kept: the decoder conceals them. */
static void zero_adts_payloads(unsigned char* data, unsigned int size, unsigned int first, unsigned int last) {
    unsigned int       at = 0;
    unsigned int       frame = 0;
    ampaac_adts_header hdr;

    while (at + 7 <= size && ampaac_adts_parse(data + at, size - at, &hdr) && at + hdr.frameLength <= size) {
        if (frame >= first && frame < last) {
            memset(data + at + hdr.headerLength, 0, hdr.frameLength - hdr.headerLength);
        }
        at += hdr.frameLength;
        frame++;
    }
}

static double max_diff(const short* a, const short* b, size_t samples) {
    double diff = 0;
    size_t i;

    for (i = 0; i < samples; i++) {
        double d = fabs((double)a[i] - b[i]);
        diff = d > diff ? d : diff;
    }
    return diff;
}

/* Reads `frames` frames at the current position into pcm (channels interleaved); returns the count read. */
static unsigned int read_frames(fake_file* file, short* pcm, unsigned int frames) {
    unsigned int total = 0;
    int          channels = file->state.waveformat->channels;

    while (total < frames) {
        unsigned int got = 0;
        FMOD_RESULT  res = codec()->read(&file->state, pcm + (size_t)total * channels, frames - total, &got);
        total += got;
        if (res != FMOD_OK || got == 0) {
            break;
        }
    }
    return total;
}

/* Seeks to PCM position `pcm` and reads to EOF; out->frames counts the frames read. */
static FMOD_RESULT seek_drain(fake_file* file, unsigned int pcm, decoded* out) {
    FMOD_RESULT res = codec()->setposition(&file->state, 0, pcm, FMOD_TIMEUNIT_PCM);

    if (res == FMOD_OK) {
        res = read_all(file, 4096, out);
        free(out->pcm);
    }
    return res;
}

/* One failed read (a transient 503) is retried at once: the decode matches a clean one. A timeout is not
   retried: its error stands. */
static void test_retry(void) {
    static const char* names[] = { "adts_lc_44k_stereo.aac", "m4a_lc_44k_stereo.m4a" };
    fake_file          file;
    FMOD_RESULT        res;
    unsigned int       i;

    printf("retry\n");
    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        blob           src = load(names[i]);
        int            adts = i == 0;
        unsigned int   size = src.size;
        /* An ADTS open walks its first 128 KiB of frame headers: ten copies put the fault past that walk, in playback. */
        unsigned char* data = adts ? repeat_blob(&src, 10, &size) : src.data;
        unsigned int   failPos = adts ? 160 * 1024 : src.size / 2;
        decoded        clean;
        decoded        faulted;

        res = decode_blob(data, size, 4096, &clean);
        CHECK(res == FMOD_OK, "%s: clean decode %d", names[i], res);

        fake_file_init(&file, data, size);
        file.failAtPos = FMOD_ERR_HTTP_SERVER_ERROR;
        file.failPos   = failPos;
        file.failTimes = 1;
        res = open_file(&file, 0);
        CHECK(res == FMOD_OK, "%s: transient fault open %d", names[i], res);
        if (res == FMOD_OK) {
            res = read_all(&file, 4096, &faulted);
            CHECK(res == FMOD_OK && file.failed == 1 && faulted.frames == clean.frames
                      && memcmp(faulted.pcm, clean.pcm, (size_t)clean.frames * clean.channels * sizeof(short)) == 0,
                  "%s: after one 503, %d with %u frames (clean %u), %u failures", names[i], res, faulted.frames,
                  clean.frames, file.failed);
            free(faulted.pcm);
            close_file(&file);
        }

        fake_file_init(&file, data, size);
        file.failAtPos = FMOD_ERR_NET_SOCKET_ERROR;
        file.failPos   = failPos;
        file.failTimes = 1;
        res = open_file(&file, 0);
        CHECK(res == FMOD_OK, "%s: timeout case open %d", names[i], res);
        if (res == FMOD_OK) {
            res = read_all(&file, 4096, &faulted);
            CHECK(res == FMOD_ERR_NET_SOCKET_ERROR, "%s: a timeout retried: %d, want FMOD_ERR_NET_SOCKET_ERROR", names[i], res);
            free(faulted.pcm);
            close_file(&file);
        }
        free(clean.pcm);
        if (adts) {
            free(data);
        }
        free(src.data);
    }

    CHECK(fake_live_allocations() == 0, "retry: %ld allocations leaked", fake_live_allocations());
}

/* Damage a stream conceals through, and the limits that end one without taking the end for its length. */
static void test_limits(void) {
    fake_file   file;
    FMOD_RESULT res;

    printf("limits\n");
    /* 12 s of damaged frames (past the 10 s concealment limit) in a 60 s ADTS stream: with a size, the stream
       conceals through and decodes what follows; without one (a live source), the limit ends it, and that
       end is not taken for the stream's real length: a later seek past it still plays. */
    {
        blob           src = load("adts_lc_44k_stereo.aac");
        unsigned int   size;
        unsigned char* data = repeat_blob(&src, 20, &size);   /* 132 frames (3 s) per copy */
        decoded        clean;
        decoded        damaged;

        res = decode_blob(data, size, 4096, &clean);
        zero_adts_payloads(data, size, 264, 264 + 517);       /* 6-18 s */

        res = decode_blob(data, size, 4096, &damaged);
        CHECK(res == FMOD_OK && damaged.frames + 8 * 1024 >= clean.frames && damaged.frames <= clean.frames + 8 * 1024,
              "damaged ADTS with a size: %d, %u frames (clean %u)", res, damaged.frames, clean.frames);
        if (res == FMOD_OK && damaged.frames > 25 * 44100) {
            double level = channel_rms(&damaged, 0, 21 * 44100, 44100);
            CHECK(level > 1000, "damaged ADTS with a size: rms %.1f at 21 s, want the stream decoded past the damage", level);
        }
        if (res == FMOD_OK) {
            free(damaged.pcm);
        }

        fake_file_init(&file, data, size);
        file.sizeUnknown = 1;
        res = open_file(&file, 0);
        CHECK(res == FMOD_OK, "damaged ADTS without a size: open %d", res);
        if (res == FMOD_OK) {
            short        pcm[4096 * 2];
            unsigned int got;
            decoded      one;

            res = read_all(&file, 4096, &damaged);
            CHECK(res == FMOD_OK && damaged.frames < 18 * 44100 && damaged.frames > 15 * 44100,
                  "damaged ADTS without a size: %d, %u frames, want an end ~10 s into the damage at 6 s", res,
                  damaged.frames);
            free(damaged.pcm);
            res = codec()->setposition(&file.state, 0, 40 * 44100, FMOD_TIMEUNIT_PCM);
            got = read_frames(&file, pcm, 4096);
            memset(&one, 0, sizeof(one));
            one.pcm      = pcm;
            one.channels = 2;
            one.frames   = got;
            CHECK(res == FMOD_OK && got == 4096 && channel_rms(&one, 0, 0, got) > 1000,
                  "seek to 40 s after the limit ended the stream: %d, %u frames, rms %.1f", res, got,
                  got ? channel_rms(&one, 0, 0, got) : 0.0);
            close_file(&file);
        }
        free(clean.pcm);
        free(data);
        free(src.data);
    }

    /* An M4A conceals through damaged access units and decodes what follows (its table bounds it; the limit
       does not apply), to its exact length. */
    {
        blob           src = load("m4a_lc_44k_stereo.m4a");
        unsigned char* data = (unsigned char*)malloc(src.size);
        decoded        clean;
        decoded        damaged;

        memcpy(data, src.data, src.size);
        res = decode_blob(src.data, src.size, 4096, &clean);
        fake_file_init(&file, src.data, src.size);
        if (res == FMOD_OK && open_file(&file, 0) == FMOD_OK) {
            ampaac_codec* aac = (ampaac_codec*)file.state.plugindata;
            unsigned int  au;

            for (au = 43; au < 86 && au < aac->mp4.samples; au++) {   /* 1-2 s */
                unsigned int len = aac->mp4.sizes ? ((unsigned int)aac->mp4.sizes[au * 4] << 24 | (unsigned int)aac->mp4.sizes[au * 4 + 1] << 16
                                                     | (unsigned int)aac->mp4.sizes[au * 4 + 2] << 8 | aac->mp4.sizes[au * 4 + 3])
                                                  : aac->mp4.uniform;
                memset(data + aac->mp4.offsets[au], 0, len);
            }
            close_file(&file);
            ampaac_conceal_limit_ms = 200;
            res = decode_blob(data, src.size, 4096, &damaged);
            ampaac_conceal_limit_ms = AMPAAC_CONCEAL_LIMIT_MS;
            CHECK(res == FMOD_OK && damaged.frames == clean.frames, "damaged M4A: %d, %u frames (clean %u)", res,
                  damaged.frames, clean.frames);
            if (res == FMOD_OK && damaged.frames > (unsigned int)(2.6 * 44100)) {
                double level = channel_rms(&damaged, 0, (unsigned int)(2.2 * 44100), 44100 / 4);
                CHECK(level > 1000, "damaged M4A: rms %.1f at 2.2 s, want the stream decoded past the damage", level);
            }
            if (res == FMOD_OK) {
                free(damaged.pcm);
            }
            free(clean.pcm);
        }
        free(data);
        free(src.data);
    }
    CHECK(fake_live_allocations() == 0, "limits: %ld allocations leaked", fake_live_allocations());
}

/* A seek to the start after a mid-stream rate change plays the start as the first decode did: no frame of
   the opening format is dropped as a start-up transient. */
static void test_rate_restart(void) {
    static const struct { const char* first; const char* second; } cases[] = {
        { "adts_lc_44k_stereo.aac", "adts_lc_22k_mono.aac" },
        { "adts_he_48k_stereo.aac", "adts_lc_44k_stereo.aac" },
    };
    unsigned int i;

    printf("rate restart\n");
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        blob           a = load(cases[i].first);
        blob           b = load(cases[i].second);
        unsigned int   size = a.size + b.size;
        unsigned char* data = (unsigned char*)malloc(size);
        decoded        whole;
        fake_file      file;
        FMOD_RESULT    res;
        int            pass;

        memcpy(data, a.data, a.size);
        memcpy(data + a.size, b.data, b.size);
        res = decode_blob(data, size, 4096, &whole);
        CHECK(res == FMOD_OK && whole.rateTags >= 1, "%s + %s: %d, %d rate tags", cases[i].first, cases[i].second, res,
              whole.rateTags);
        /* pass 0: seek back while playing past the change; pass 1: after the end of the stream */
        for (pass = 0; pass < 2 && res == FMOD_OK; pass++) {
            short*       pcm = (short*)malloc(8192 * 2 * sizeof(short));
            unsigned int got;

            fake_file_init(&file, data, size);
            if (open_file(&file, 0) != FMOD_OK) {
                free(pcm);
                break;
            }
            if (pass == 0) {
                short*       skip = (short*)malloc((size_t)whole.frames * 2 * sizeof(short));
                unsigned int past = read_frames(&file, skip, whole.frames - 4096);
                (void)past;
                free(skip);
            } else {
                decoded rest;
                read_all(&file, 4096, &rest);
                free(rest.pcm);
            }
            res = codec()->setposition(&file.state, 0, 0, FMOD_TIMEUNIT_PCM);
            got = read_frames(&file, pcm, 8192);
            CHECK(res == FMOD_OK && got == 8192 && file.lastSampleRate == whole.rate && max_diff(pcm, whole.pcm, (size_t)got * 2) == 0,
                  "%s + %s: seek to 0 %s: %d, %u frames, %.0f Hz (want %d), max |diff| %.0f against the first decode", cases[i].first,
                  cases[i].second, pass ? "after the end" : "while playing", res, got, file.lastSampleRate, whole.rate,
                  got ? max_diff(pcm, whole.pcm, (size_t)got * 2) : -1.0);
            close_file(&file);
            free(pcm);
        }
        if (whole.pcm) {
            free(whole.pcm);
        }
        free(data);
        free(a.data);
        free(b.data);
    }
    CHECK(fake_live_allocations() == 0, "rate restart: %ld allocations leaked", fake_live_allocations());
}

/* The profile tag follows a change at a new rate and at the same one (LC at 48 kHz, then implicit SBR on a
   24 kHz core), and a restart before the change: one send at open and one per change. */
static void test_profile_change(void) {
    /* adts_lc_44k_silence.aac's frame with sampling frequency index 3 (48 kHz) */
    static const unsigned char silent48[] = { 0xFF, 0xF9, 0x4C, 0xA0, 0x01, 0xA0, 0x00, 0x21, 0x00, 0x03, 0x40, 0x68, 0x1C };
    blob           lc = load("adts_lc_44k_stereo.aac");
    blob           he = load("adts_he_48k_stereo.aac");
    /* silent frames ahead of two HE copies, and the tag at open once the walk stops at the change */
    static const unsigned int silent[3] = { 0, 89, 64 };
    static const unsigned int openMs[3] = { 4899, 7722, 6464 };
    static const char* const  names[3] = { "LC 44.1 kHz + HE 48 kHz", "89 LC 48 kHz + HE 48 kHz", "64 LC 48 kHz + HE 48 kHz" };
    blob                      cases[3];
    unsigned int              i;
    unsigned int              n;

    printf("profile change\n");
    cases[0].size = lc.size + he.size;
    cases[0].data = (unsigned char*)malloc(cases[0].size);
    memcpy(cases[0].data, lc.data, lc.size);
    memcpy(cases[0].data + lc.size, he.data, he.size);
    for (i = 1; i < 3; i++) {
        cases[i].size = silent[i] * sizeof(silent48) + 2 * he.size;
        cases[i].data = (unsigned char*)malloc(cases[i].size);
        for (n = 0; n < silent[i]; n++) {
            memcpy(cases[i].data + n * sizeof(silent48), silent48, sizeof(silent48));
        }
        memcpy(cases[i].data + silent[i] * sizeof(silent48), he.data, he.size);
        memcpy(cases[i].data + silent[i] * sizeof(silent48) + he.size, he.data, he.size);
    }
    for (i = 0; i < 3; i++) {
        const char*  what = names[i];
        fake_file    file;
        decoded      pass;
        FMOD_RESULT  res;
        unsigned int bps = 0;

        fake_file_init(&file, cases[i].data, cases[i].size);
        res = open_file(&file, FMOD_ACCURATETIME);
        if (res == FMOD_OK) {
            CHECK(file.lengthTagMs == openMs[i], "%s at open: %u ms, want %u", what, file.lengthTagMs, openMs[i]);
            res = read_all(&file, 4096, &pass);
            free(pass.pcm);
            CHECK(res == FMOD_OK && strcmp(file.profiles, "AAC-LC>HE-AAC") == 0, "%s: %d, profile tags %s", what, res,
                  file.profiles);
            CHECK(res != FMOD_OK || file.lengthTagMs == frames_to_ms(pass.frames, pass.rate), "%s: length tag %u ms, want %u",
                  what, file.lengthTagMs, frames_to_ms(pass.frames, pass.rate));
            bps = file.bitrateBps;
            res = seek_drain(&file, 0, &pass);
            CHECK(res != FMOD_OK || file.lengthTagMs == frames_to_ms(pass.frames, pass.rate),
                  "%s: replay length tag %u ms, want %u", what, file.lengthTagMs, frames_to_ms(pass.frames, pass.rate));
            close_file(&file);
        }
        CHECK(res == FMOD_OK && strcmp(file.profiles, "AAC-LC>HE-AAC>AAC-LC>HE-AAC") == 0,
              "%s: replayed from 0 after the end: %d, profile tags %s", what, res, file.profiles);
        /* the replay counts each frame again and the drain's re-priming none: the mean stands */
        CHECK(bps > 0 && file.bitrateBps == bps, "%s: bitrate %u bps, then %u after the replay", what, bps, file.bitrateBps);
        free(cases[i].data);
    }

    /* LC, then HE-AACv2: the change's first frame shows SBR before PS, and no HE-AAC label goes out between them. */
    {
        blob      v2 = load("adts_hev2_48k_stereo.aac");
        blob      joined;
        decoded   pass;
        fake_file file;

        joined.size = lc.size + v2.size;
        joined.data = (unsigned char*)malloc(joined.size);
        memcpy(joined.data, lc.data, lc.size);
        memcpy(joined.data + lc.size, v2.data, v2.size);
        fake_file_init(&file, joined.data, joined.size);
        if (open_file(&file, 0) == FMOD_OK) {
            FMOD_RESULT res = read_all(&file, 4096, &pass);

            free(pass.pcm);
            CHECK(res == FMOD_OK && strcmp(file.profiles, "AAC-LC>HE-AACv2") == 0, "LC then HE-AACv2: %d, profile tags %s", res,
                  file.profiles);
            close_file(&file);
        }
        free(joined.data);
        free(v2.data);
    }

    /* A seek after open's restart, before any read, keeps every frame at the new rate: only a decoder restarted
       clean at the first frame has a start-up transient. */
    {
        blob           quiet = load("adts_lc_44k_silence.aac");
        unsigned int   size = quiet.size + 132 * sizeof(silent48);
        unsigned char* data = (unsigned char*)malloc(size);
        decoded        whole;
        decoded        pass;
        fake_file      file;
        FMOD_RESULT    res;

        memcpy(data, quiet.data, quiet.size);
        for (n = 0; n < 132; n++) {
            memcpy(data + quiet.size + n * sizeof(silent48), silent48, sizeof(silent48));
        }
        res = decode_blob(data, size, 4096, &whole);
        fake_file_init(&file, data, size);
        if (res == FMOD_OK && open_file(&file, 0) == FMOD_OK) {
            res = seek_drain(&file, 176400, &pass);
            CHECK(res == FMOD_OK && pass.frames == whole.frames - 176400 && file.lengthTagMs == whole.tagAtEndMs,
                  "LC 44.1 then 48 kHz, a seek before any read: %d, %u frames left (want %u), length tag %u ms (want %u)",
                  res, pass.frames, whole.frames - 176400, file.lengthTagMs, whole.tagAtEndMs);
            close_file(&file);
        }
        free(whole.pcm);
        free(data);
        free(quiet.data);
    }
    free(lc.data);
    free(he.data);
    CHECK(fake_live_allocations() == 0, "profile change: %ld allocations leaked", fake_live_allocations());
}

/* Bytes of the first `frames` ADTS frames of data. */
static unsigned int adts_prefix(const unsigned char* data, unsigned int size, unsigned int frames) {
    unsigned int       at = 0;
    ampaac_adts_header hdr;

    for (; frames > 0 && at + 7 <= size && ampaac_adts_parse(data + at, size - at, &hdr); frames--) {
        at += hdr.frameLength;
    }
    return at;
}

/* ADTS frames are timed exactly: 160 stereo frames then 96 silent ones carry 24,148 payload bytes over 262,144
   samples at 44.1 kHz (32,498.99 bps); the tag after them reads 32,499 (whole microseconds per frame: 32,500). */
static void test_bitrate_ticks(void) {
    blob           stereo = load("adts_lc_44k_stereo.aac");
    blob           silence = load("adts_lc_44k_silence.aac");
    unsigned int   twice;
    unsigned char* two = repeat_blob(&stereo, 2, &twice);
    unsigned int   head = adts_prefix(two, twice, 160);
    unsigned int   quiet = adts_prefix(silence.data, silence.size, 1);
    unsigned int   block = head + 96 * quiet;
    unsigned char* data = (unsigned char*)malloc((size_t)block * 3);
    short*         pcm = (short*)malloc((size_t)300 * 1024 * 2 * sizeof(short));
    fake_file      file;
    unsigned int   at = 0;
    unsigned int   i;

    printf("bitrate ticks\n");
    for (i = 0; i < 3 * 97; i++) {
        unsigned int len = i % 97 ? quiet : head;
        memcpy(data + at, i % 97 ? silence.data : two, len);
        at += len;
    }
    fake_file_init(&file, data, block * 3);
    file.sizeUnknown = 1;
    if (open_file(&file, 0) == FMOD_OK) {
        read_frames(&file, pcm, 300 * 1024);
        close_file(&file);
    }
    CHECK(file.bitrateBps == 32499, "bitrate after 256 frames %u bps, want 32499", file.bitrateBps);
    free(pcm);
    free(data);
    free(two);
    free(stereo.data);
    free(silence.data);
    CHECK(fake_live_allocations() == 0, "bitrate ticks: %ld allocations leaked", fake_live_allocations());
}

/* The periodic bitrate check counts handouts across a seek: 128 frames, a seek to 0 and the same 128 again send
   one tag at the 256th, 37,842 payload bytes over 262,144 samples at 44.1 kHz (50,929 bps). Without a walk
   budget the open estimates the length from its probe, so the seek's re-estimate sends a length tag. */
static void test_bitrate_across_seek(void) {
    blob           src = load("adts_lc_44k_stereo.aac");
    unsigned int   size;
    unsigned char* data = repeat_blob(&src, 40, &size);
    short*         pcm = (short*)malloc((size_t)128 * 1024 * 2 * sizeof(short));
    unsigned int   saved = ampaac_hop_budget_ms;
    fake_file      file;

    printf("bitrate across a seek\n");
    ampaac_hop_budget_ms = 0;
    fake_file_init(&file, data, size);
    if (open_file(&file, 0) == FMOD_OK) {
        unsigned int frames = 128 * 1024 - ((ampaac_codec*)file.state.plugindata)->leadPcm;
        unsigned int first = read_frames(&file, pcm, frames);
        int          lengthTags = file.lengthTags;
        FMOD_RESULT  res = codec()->setposition(&file.state, 0, 0, FMOD_TIMEUNIT_PCM);

        CHECK(first == frames && res == FMOD_OK && file.lengthTags == lengthTags + 1 && file.bitrateTags == 0,
              "%u frames, seek to 0: %d, length tags %d then %d, %d bitrate tags", first, res, lengthTags, file.lengthTags,
              file.bitrateTags);
        CHECK(read_frames(&file, pcm, frames) == frames, "short read after the seek");
        close_file(&file);
    }
    ampaac_hop_budget_ms = saved;
    CHECK(file.bitrateTags == 1 && file.bitrateBps == 50929, "%d bitrate tags, last %u bps, want one of 50929",
          file.bitrateTags, file.bitrateBps);
    free(pcm);
    free(data);
    free(src.data);
    CHECK(fake_live_allocations() == 0, "bitrate across a seek: %ld allocations leaked", fake_live_allocations());
}

/* ADTS seeks: a target within 256 KiB of the last known frame is walked to and lands exactly; a farther one
   is estimated at once, without reading the bytes between (a netstream would wait on each). */
static void test_far_seek(void) {
    blob           src = load("adts_lc_44k_stereo.aac");
    unsigned int   size;
    unsigned char* data = repeat_blob(&src, 40, &size);   /* 120 s, 6.9 KB/s: 256 KiB is 38 s of it */
    decoded        whole;
    fake_file      file;
    FMOD_RESULT    res;
    short          pcm[4096 * 2];

    printf("far seek\n");
    res = decode_blob(data, size, 4096, &whole);
    CHECK(res == FMOD_OK && whole.frames > 119 * 44100, "120 s ADTS: %d, %u frames", res, whole.frames);

    fake_file_init(&file, data, size);
    if (res == FMOD_OK && open_file(&file, 0) == FMOD_OK) {
        unsigned int reads;
        unsigned int seeks;
        unsigned int got;
        unsigned int near = 12 * 44100;   /* ~80 KB ahead */
        unsigned int far = 100 * 44100;   /* ~610 KB past the 12 s the near seek walked to */
        decoded      one;

        read_frames(&file, pcm, 4096);
        res = codec()->setposition(&file.state, 0, near, FMOD_TIMEUNIT_PCM);
        got = read_frames(&file, pcm, 4096);
        CHECK(res == FMOD_OK && got == 4096 && max_diff(pcm, whole.pcm + (size_t)near * 2, (size_t)got * 2) <= 1,
              "near seek to 12 s: %d, %u frames, max |diff| %.0f", res, got,
              got ? max_diff(pcm, whole.pcm + (size_t)near * 2, (size_t)got * 2) : -1.0);

        {
            /* Past the open's 128 KiB index (~19 s) and ~76 KB inside the 256 KiB walk: the seek walks frame headers. */
            ampaac_codec* aac = (ampaac_codec*)file.state.plugindata;
            unsigned int  indexed = aac->indexLen;
            unsigned int  mid = 30 * 44100;

            seeks = file.seeks;
            res   = codec()->setposition(&file.state, 0, mid, FMOD_TIMEUNIT_PCM);
            got   = read_frames(&file, pcm, 4096);
            CHECK(res == FMOD_OK && got == 4096 && max_diff(pcm, whole.pcm + (size_t)mid * 2, (size_t)got * 2) <= 1
                      && file.seeks == seeks && aac->indexLen > indexed,
                  "walked seek to 30 s: %d, %u frames, max |diff| %.0f, %u source seeks, index %u -> %u", res, got,
                  got ? max_diff(pcm, whole.pcm + (size_t)mid * 2, (size_t)got * 2) : -1.0, file.seeks - seeks, indexed,
                  aac->indexLen);
        }

        reads = file.reads;
        seeks = file.seeks;
        res   = codec()->setposition(&file.state, 0, far, FMOD_TIMEUNIT_PCM);
        CHECK(res == FMOD_OK && file.reads - reads <= 8 && file.seeks > seeks,
              "far seek to 100 s: %d after %u reads and %u source seeks, want the bytes between skipped", res,
              file.reads - reads, file.seeks - seeks);
        got = read_frames(&file, pcm, 4096);
        memset(&one, 0, sizeof(one));
        one.pcm      = pcm;
        one.channels = 2;
        one.frames   = got;
        CHECK(got == 4096 && channel_rms(&one, 0, 0, got) > 1000, "far seek to 100 s: %u frames, rms %.1f", got,
              got ? channel_rms(&one, 0, 0, got) : 0.0);
        close_file(&file);
    }
    if (whole.pcm) {
        free(whole.pcm);
    }
    free(data);

    /* 60 s of LC 44.1 kHz, then HE 48 kHz: an estimated seek to 60 s plays into HE, then a seek back to 35 s walks
       the LC headers at the opening frame size. */
    {
        blob           he = load("adts_he_48k_stereo.aac");
        unsigned int   lcSize;
        unsigned int   heSize;
        unsigned char* lc = repeat_blob(&src, 20, &lcSize);
        unsigned char* tail = repeat_blob(&he, 10, &heSize);
        unsigned int   back = 35 * 44100;
        unsigned int   got = 0;

        data = (unsigned char*)malloc(lcSize + heSize);
        memcpy(data, lc, lcSize);
        memcpy(data + lcSize, tail, heSize);
        res = decode_blob(data, lcSize + heSize, 4096, &whole);
        fake_file_init(&file, data, lcSize + heSize);
        if (res == FMOD_OK && open_file(&file, 0) == FMOD_OK) {
            unsigned int n;

            res = codec()->setposition(&file.state, 0, 60 * 44100, FMOD_TIMEUNIT_PCM);
            for (n = 0; n < 50; n++) {
                read_frames(&file, pcm, 4096);
            }
            if (res == FMOD_OK) {
                res = codec()->setposition(&file.state, 0, back, FMOD_TIMEUNIT_PCM);
            }
            got = read_frames(&file, pcm, 4096);
            close_file(&file);
        }
        CHECK(res == FMOD_OK && got == 4096 && max_diff(pcm, whole.pcm + (size_t)back * 2, (size_t)got * 2) <= 1,
              "LC then HE: seek back to 35 s after HE played: %d, %u frames, max |diff| %.0f", res, got,
              got ? max_diff(pcm, whole.pcm + (size_t)back * 2, (size_t)got * 2) : -1.0);
        free(whole.pcm);
        free(data);
        free(lc);
        free(tail);
        free(he.data);
    }
    free(src.data);
    CHECK(fake_live_allocations() == 0, "far seek: %ld allocations leaked", fake_live_allocations());
}

/* A long ADTS stream that opens quietly (VBR: 4 s of 13-byte silence frames, then 120 s of ~157-byte tone frames,
   with 3 junk bytes past the open's walk): the length estimate at open comes from the first 128 KiB the open
   walks, not the probe's 16 KB, whose frames are mostly silence and put the length at about 2.5x. */
static void test_length_estimate(void) {
    blob           silence = load("adts_lc_44k_silence.aac");
    blob           tone = load("adts_lc_44k_stereo.aac");
    unsigned int   size = silence.size * 2 + tone.size * 40 + 3;
    unsigned char* data = (unsigned char*)malloc(size);
    unsigned int   at = 0;
    unsigned int   n;
    decoded        whole;
    decoded        pass;
    fake_file      file;
    FMOD_RESULT    res;
    FMOD_RESULT    replay;
    unsigned int   farMs;

    printf("length estimate\n");
    memset(&pass, 0, sizeof(pass));
    for (n = 0; n < 2; n++, at += silence.size) {
        memcpy(data + at, silence.data, silence.size);
    }
    for (n = 0; n < 40; n++, at += tone.size) {
        if (n == 10) {
            memcpy(data + at, "abc", 3);
            at += 3;
        }
        memcpy(data + at, tone.data, tone.size);
    }
    res = decode_blob(data, size, 4096, &whole);
    CHECK(res == FMOD_OK && whole.frames > 120 * 44100, "quiet-opening ADTS: %d, %u frames", res, whole.frames);
    fake_file_init(&file, data, size);
    if (res == FMOD_OK && open_file(&file, 0) == FMOD_OK) {
        long long truth = frames_to_ms(whole.frames, 44100);
        CHECK(file.state.waveformat->lengthpcm == AMPAAC_UNKNOWN, "quiet-opening ADTS: declared %u, want unknown",
              file.state.waveformat->lengthpcm);
        CHECK(file.lengthTags > 0 && 4 * llabs((long long)file.lengthTagMs - truth) < truth,
              "quiet-opening ADTS: length tag at open %u ms, decoded %lld ms (want within 25 %%)", file.lengthTagMs,
              truth);
        /* A far seek's end leaves an estimate; a replay from 0 to the end, resyncing past the junk, replaces it
           with the decoded total. */
        replay = seek_drain(&file, 100 * 44100, &pass);
        farMs  = file.lengthTagMs;
        if (replay == FMOD_OK) {
            replay = seek_drain(&file, 0, &pass);
        }
        CHECK(replay == FMOD_OK && file.lengthTagMs == frames_to_ms(pass.frames, pass.rate),
              "quiet-opening ADTS: far seek, then a replay from 0: %d, length tag %u ms, then %u (want %u)", replay, farMs,
              file.lengthTagMs, frames_to_ms(pass.frames, pass.rate));
        close_file(&file);
    }
    if (res == FMOD_OK) {
        free(whole.pcm);
    }
    free(data);

    /* 20,000 frames of two raw blocks (the silence payload twice): past the 128 KiB walk, each frame holds 2048 samples. */
    size = 20000 * 19;
    data = (unsigned char*)malloc(size);
    for (at = 0; at < size; at += 19) {
        memcpy(data + at, "\xFF\xF9\x50\xA0\x02\x60\x01", 7);
        memcpy(data + at + 7, silence.data + 7, 6);
        memcpy(data + at + 13, silence.data + 7, 6);
    }
    fake_file_init(&file, data, size);
    res = open_file(&file, 0);
    if (res == FMOD_OK) {
        ampaac_codec*             aac    = (ampaac_codec*)file.state.plugindata;
        unsigned int              tagMs  = file.lengthTagMs;
        unsigned int              walked = aac->indexLen;
        const ampaac_index_entry* first  = &aac->index[walked];   /* the decode's first anchor past the walk */
        long long                 truth;

        res   = read_all(&file, 1 << 16, &whole);
        truth = frames_to_ms(whole.frames, 44100);
        CHECK(100 * llabs((long long)tagMs - truth) < truth,
              "two-block ADTS: length tag at open %u ms, decoded %lld ms (want within 1 %%)", tagMs, truth);
        CHECK(aac->indexLen > walked && first->offset % 19 == 0 && first->pcm == first->offset / 19 * 2048,
              "two-block ADTS: first decoded anchor at byte %u, PCM %u (want 2048 samples per 19 bytes)",
              aac->indexLen > walked ? first->offset : 0, aac->indexLen > walked ? first->pcm : 0);
        close_file(&file);
        free(whole.pcm);
    }
    CHECK(res == FMOD_OK && whole.frames == 20000 * 2048, "two-block ADTS: %d, %u frames (want 2048 per frame)", res,
          whole.frames);
    free(data);
    free(silence.data);
    free(tone.data);
    CHECK(fake_live_allocations() == 0, "length estimate: %ld allocations leaked", fake_live_allocations());
}

/* Writes the low `count` bits of value, most significant first, at bit `*at` of a zeroed buffer. */
static void put_bits(unsigned char* buf, unsigned int* at, unsigned long long value, unsigned int count) {
    for (; count > 0; count--, (*at)++) {
        buf[*at / 8] |= (unsigned char)((value >> (count - 1) & 1) << (7 - *at % 8));
    }
}

/* Writes an unprotected AAC-LC 44.1 kHz stereo ADTS frame (VBR fullness) of `blocks` raw blocks into zeroed data. Each
   block is the stereo silence CPE (43 bits) padded with zero-payload fill elements to its share of the frame. */
static void put_silent_frame(unsigned char* data, unsigned int frameBytes, unsigned int blocks) {
    unsigned int body = frameBytes - 7;
    unsigned int at = 0;
    unsigned int b;

    put_bits(data, &at, 0xFFF950A0ull >> 2, 30);
    put_bits(data, &at, (unsigned long long)frameBytes << 13 | 0x7FFu << 2 | (blocks - 1), 26);
    for (b = 0; b < blocks; b++) {
        unsigned int share = body / blocks + (b >= blocks - body % blocks);
        unsigned int end = at + 8 * share;
        unsigned int fills = 1;
        unsigned int payload;
        unsigned int f;

        while ((8 * share - 46 - 15 * fills) / 8 > 269 * fills) {
            fills++;
        }
        payload = (8 * share - 46 - 15 * fills) / 8;
        put_bits(data, &at, 0x21000340681Cull >> 5, 43);
        for (f = 0; f < fills; f++) {   /* ID_FIL, count 15, escape: payload bytes - 14 */
            unsigned int len = payload / fills + (f >= fills - payload % fills);
            put_bits(data, &at, 6u << 12 | 15u << 8 | (len - 14), 15);
            at += 8 * len;
        }
        put_bits(data, &at, 7, 3);   /* ID_END */
        at = end;
    }
}

/* Four ADTS frames of 3 or 4 raw blocks near 4 KiB: the opening probe must reach the third header. */
static void test_large_multiblock(void) {
    static const struct { unsigned int blocks; unsigned int frameBytes; } cases[] = {
        { 3, 4090 }, { 3, 4091 }, { 3, 4093 }, { 4, 4103 },
    };
    static unsigned char data[4 * 4103];
    unsigned int         c;

    printf("large multi-block ADTS\n");
    for (c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        unsigned int blocks = cases[c].blocks;
        unsigned int n;
        decoded      out;
        FMOD_RESULT  res;

        memset(data, 0, sizeof(data));
        for (n = 0; n < 4; n++) {
            put_silent_frame(data + n * cases[c].frameBytes, cases[c].frameBytes, blocks);
        }
        res = decode_blob(data, 4 * cases[c].frameBytes, 4096, &out);
        CHECK(res == FMOD_OK && out.frames == 4 * blocks * 1024, "%u-byte ADTS frames of %u blocks: %d, %u frames (want %u)",
              cases[c].frameBytes, blocks, res, out.frames, 4 * blocks * 1024);
        free(out.pcm);
    }
    CHECK(fake_live_allocations() == 0, "large multi-block ADTS: %ld allocations leaked", fake_live_allocations());
}

/* 100 groups of one 4,103-byte frame of four 1,024-byte blocks and four 1,031-byte frames of one (822,700 bytes,
   819,200 samples: 18,575 ms at 44.1 kHz). Frames hold different block counts, so the length estimate prices bytes
   per block, at open and after 256 handouts, wherever the four-block frame falls in a group. */
static void test_mixed_blocks(void) {
    static unsigned char data[100 * (4103 + 4 * 1031)];
    short*               pcm = (short*)malloc((size_t)450000 * 2 * sizeof(short));
    unsigned int         four;

    printf("mixed-block ADTS\n");
    for (four = 0; four < 2; four++) {
        unsigned int at = 0;
        fake_file    file;
        FMOD_RESULT  res;

        memset(data, 0, sizeof(data));
        while (at < sizeof(data)) {
            unsigned int n;
            for (n = 0; n < 5; n++) {
                put_silent_frame(data + at, n == four ? 4103 : 1031, n == four ? 4 : 1);
                at += n == four ? 4103 : 1031;
            }
        }
        fake_file_init(&file, data, sizeof(data));
        res = open_file(&file, 0);
        if (res == FMOD_OK) {
            unsigned int openMs = file.lengthTagMs;
            unsigned int got = read_frames(&file, pcm, 450000);

            CHECK(openMs == 18575 && got == 450000 && file.lengthTagMs == 18575,
                  "four-block frame at %u of 5: length tag at open %u ms, after %u samples %u ms (want 18575)", four + 1,
                  openMs, got, file.lengthTagMs);
            close_file(&file);
        }
        CHECK(res == FMOD_OK, "four-block frame at %u of 5: open %d", four + 1, res);
    }
    free(pcm);
    CHECK(fake_live_allocations() == 0, "mixed-block ADTS: %ld allocations leaked", fake_live_allocations());
}

/* Finds `len` bytes of `needle` in data, or NULL. */
static unsigned char* find_bytes(unsigned char* data, unsigned int size, const char* needle, unsigned int len) {
    unsigned int i;

    for (i = 0; i + len <= size; i++) {
        if (memcmp(data + i, needle, len) == 0) {
            return data + i;
        }
    }
    return NULL;
}

static void put_be32(unsigned char* into, unsigned int value) {
    into[0] = (unsigned char)(value >> 24);
    into[1] = (unsigned char)(value >> 16);
    into[2] = (unsigned char)(value >> 8);
    into[3] = (unsigned char)value;
}

/* Exercise the container before decoder probing can hide an invalid table as an AAC decode failure. */
static void expect_mp4_error(const char* what, const blob* src) {
    fake_file     file;
    ampaac_codec* aac = (ampaac_codec*)calloc(1, sizeof(*aac));
    FMOD_RESULT   res;

    fake_file_init(&file, src->data, src->size);
    ampaac_reader_init(&aac->reader, &file.state);
    res = ampaac_mp4_open(aac);
    CHECK(res == FMOD_ERR_FORMAT, "%s: container open %d, want FMOD_ERR_FORMAT", what, res);
    ampaac_mp4_close(aac);
    free(aac);
    CHECK(fake_live_allocations() == 0, "%s: %ld allocations leaked", what, fake_live_allocations());
}

static void test_mp4_tables(void) {
    static const struct { const char* box; unsigned int offset; unsigned int value; const char* what; } cases[] = {
        { "stsd", 8,  2, "multiple sample descriptions" },
        { "stsc", 12, 2, "first chunk is not one" },
        { "stsc", 16, 21, "chunk mapping omits samples" },
        { "stsc", 20, 2, "chunk uses another sample description" },
    };
    blob src = load("m4a_lc_44k_stereo.m4a");
    blob changed = { (unsigned char*)malloc(src.size), src.size };
    unsigned char* table;
    unsigned int i;

    printf("mp4 tables\n");
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        memcpy(changed.data, src.data, src.size);
        table = find_bytes(changed.data, changed.size, cases[i].box, 4);
        CHECK(table != NULL, "%s: fixture table missing", cases[i].what);
        if (table) {
            put_be32(table + cases[i].offset, cases[i].value);
            expect_mp4_error(cases[i].what, &changed);
        }
    }

    memcpy(changed.data, src.data, src.size);
    table = find_bytes(changed.data, changed.size, "esds", 4);
    CHECK(table != NULL, "fixture esds missing");
    if (table) {
        table[12] |= 0x80;   /* all four descriptor-length bytes continue */
        expect_mp4_error("unterminated descriptor length", &changed);
    }

    memcpy(changed.data, src.data, src.size);
    table = find_bytes(changed.data, changed.size, "stco", 4);
    CHECK(table != NULL, "fixture stco missing");
    if (table) {
        memcpy(table, "co64", 4);
        put_be32(table + 8, 1);
        unsigned char* mapping = find_bytes(changed.data, changed.size, "stsc", 4);
        unsigned char* sizes = find_bytes(changed.data, changed.size, "stsz", 4);
        memcpy(mapping + 16, sizes + 12, 4);   /* one chunk holds every sample */
        memset(table + 12, 0xFF, 8);
        table[19] = 0xFE;   /* UINT64_MAX - 1: adding the first AU's size must not wrap */
        expect_mp4_error("co64 offset overflow", &changed);
    }

    /* The fixture's stts has room for two stss entries. Timing is learned from the decoder. */
    for (i = 0; i < 4; i++) {
        memcpy(changed.data, src.data, src.size);
        table = find_bytes(changed.data, changed.size, "stts", 4);
        CHECK(table != NULL, "fixture stts missing");
        if (table) {
            memcpy(table, "stss", 4);
            put_be32(table + 8, i == 3 ? 5 : 2);
            put_be32(table + 12, i == 0 ? 0 : 2);
            put_be32(table + 16, i == 1 ? 1 : 1000);
            expect_mp4_error(i == 0 ? "zero sync sample" : i == 1 ? "unordered sync samples"
                             : i == 2 ? "sync sample past end" : "truncated sync table", &changed);
        }
    }
    /* A valid two-run mapping, then a duplicate first_chunk; reuse the existing boxes' space. */
    {
        fake_file file;
        FMOD_RESULT res;
        unsigned char* offsets;
        unsigned char* mapping;

        memcpy(changed.data, src.data, src.size);
        offsets = find_bytes(changed.data, changed.size, "stsc", 4);
        mapping = find_bytes(changed.data, changed.size, "stco", 4);
        CHECK(offsets && mapping, "fixture chunk tables missing");
        if (offsets && mapping) {
            memcpy(offsets, "stco", 4);
            put_be32(offsets + 8, 2);
            memcpy(offsets + 12, mapping + 12, 4);
            memcpy(offsets + 16, mapping + 24, 4);   /* AU 66 starts at the original fourth chunk */
            memcpy(mapping, "stsc", 4);
            put_be32(mapping + 8, 2);
            put_be32(mapping + 12, 1);
            put_be32(mapping + 16, 66);
            put_be32(mapping + 20, 1);
            put_be32(mapping + 24, 2);
            put_be32(mapping + 28, 66);
            put_be32(mapping + 32, 1);
            fake_file_init(&file, changed.data, changed.size);
            res = open_file(&file, 0);
            CHECK(res == FMOD_OK, "valid two-run mapping: open %d", res);
            if (res == FMOD_OK) {
                decoded out;
                res = read_all(&file, 4096, &out);
                CHECK(res == FMOD_OK && out.frames == 3u * 44100u, "two-run mapping: %d, %u frames", res, out.frames);
                check_tones(&out, "two-run mapping");
                free(out.pcm);
                close_file(&file);
            }
            put_be32(mapping + 24, 1);
            expect_mp4_error("duplicate chunk run", &changed);
        }
    }
    /* No sync entries means USAC must rebuild from the start, rather than choose a non-sync AU. */
    {
        ampaac_codec* aac = (ampaac_codec*)calloc(1, sizeof(*aac));
        unsigned char sync[8] = { 0, 0, 0, 1, 0, 0, 0, 20 };
        aac->frameSize = 1024;
        aac->mp4.samples = 132;
        aac->mp4.usac = 1;
        aac->mp4.sync = sync;
        CHECK(ampaac_mp4_seek(aac, 50u * 1024u) == FMOD_OK && aac->mp4.next == 0,
              "empty sync table: seek chose AU %u", aac->mp4.next);
        aac->mp4.syncCount = 2;
        CHECK(ampaac_mp4_seek(aac, 50u * 1024u) == FMOD_OK && aac->mp4.next == 19,
              "USAC sync seek chose AU %u, want 19", aac->mp4.next);
        free(aac);
    }
    free(changed.data);
    free(src.data);
    CHECK(fake_live_allocations() == 0, "mp4 tables: %ld allocations leaked", fake_live_allocations());
}

/* A transport fault inside the open walk, the seek walk's byte cap, a rate change inside
   a short ADTS, a 64-bit M4A trim field, the reader across a 4 GiB wrap, ACCURATETIME without a size, and a fault
   inside an ID3v2 tag. */
static void test_stream_boundaries(void) {
    fake_file   file;
    FMOD_RESULT res;

    printf("stream boundaries\n");

    /* A transport fault inside the open's header walk ends the open as it is. The walk passes the reader's 16 KiB
       window, so the rewind after it reaches FMOD, and must not erase the fault. */
    {
        blob           adts = load("adts_lc_44k_stereo.aac");
        unsigned int   size;
        unsigned char* data = repeat_blob(&adts, 2, &size);   /* 41,384 B */

        fake_file_init(&file, data, size);
        file.failAtPos = FMOD_ERR_NET_SOCKET_ERROR;
        file.failPos   = 20480;
        file.failTimes = 1;
        res = open_file(&file, 0);
        CHECK(res == FMOD_ERR_NET_SOCKET_ERROR, "socket error inside the open walk: open %d, want FMOD_ERR_NET_SOCKET_ERROR",
              res);
        if (res == FMOD_OK) {
            close_file(&file);
        }
        free(data);
        free(adts.data);
    }

    /* The seek walk stops after AMPAAC_READ_THROUGH bytes whatever the mean frame size predicted: 232 s of 13-byte
       silence frames make the mean low, and a seek to 300 s would otherwise walk ~470 KB of tone frames. */
    {
        blob           silence = load("adts_lc_44k_silence.aac");
        blob           tone = load("adts_lc_44k_stereo.aac");
        unsigned int   quietSize;
        unsigned int   loudSize;
        unsigned char* quiet = repeat_blob(&silence, 116, &quietSize);
        unsigned char* loud = repeat_blob(&tone, 40, &loudSize);
        unsigned char* data = (unsigned char*)malloc(quietSize + loudSize);

        memcpy(data, quiet, quietSize);
        memcpy(data + quietSize, loud, loudSize);
        fake_file_init(&file, data, quietSize + loudSize);
        res = open_file(&file, 0);
        CHECK(res == FMOD_OK, "quiet then loud ADTS: open %d", res);
        if (res == FMOD_OK) {
            unsigned int reads = file.reads;
            unsigned int seeks = file.seeks;

            res = codec()->setposition(&file.state, 0, 300 * 44100, FMOD_TIMEUNIT_PCM);
            CHECK(res == FMOD_OK && file.reads - reads <= 80,
                  "seek to 300 s past a quiet opening: %d after %u reads and %u source seeks, want at most 80 reads", res,
                  file.reads - reads, file.seeks - seeks);
            close_file(&file);
        }
        free(data);
        free(quiet);
        free(loud);
        free(silence.data);
        free(tone.data);
    }

    /* A short ADTS whose frame size changes declares no length, whether its headers show the change (HE-AAC 48 kHz,
       then LC 44.1 kHz) or not (implicit SBR on a 24 kHz core, after LC at 24 kHz and before it): sized, it decodes
       and tags what the unsized control decodes. */
    {
        static const char* const names[] = { "HE 48 kHz + LC 44.1 kHz", "LC 24 kHz + HE 48 kHz", "HE 48 kHz + LC 24 kHz" };
        blob           he = load("adts_he_48k_stereo.aac");
        blob           lc = load("adts_lc_44k_stereo.aac");
        blob           silence = load("adts_lc_44k_silence.aac");
        unsigned int   quiet = adts_prefix(silence.data, silence.size, 1);
        unsigned int   i;

        for (i = 0; i < 3; i++) {
            unsigned int   size = i == 0 ? he.size + lc.size : 89 * quiet + 2 * he.size;
            unsigned char* data = (unsigned char*)calloc(size + 160, 1);   /* 160 zero bytes past it: a trailer */
            unsigned int   n;
            decoded        sized;
            decoded        control;
            decoded        pass;
            FMOD_RESULT    controlRes = FMOD_ERR_INTERNAL;

            memset(&control, 0, sizeof(control));
            memset(&pass, 0, sizeof(pass));
            if (i == 0) {
                memcpy(data, he.data, he.size);
                memcpy(data + he.size, lc.data, lc.size);
            } else {
                unsigned char* core = data + (i == 1 ? 0 : 2 * he.size);
                unsigned char* pair = data + (i == 1 ? 89 * quiet : 0);

                for (n = 0; n < 89; n++) {
                    memcpy(core + n * quiet, silence.data, quiet);
                    core[n * quiet + 2] = 0x58;   /* sampling frequency index 6: 24 kHz, the HE fixture's core rate */
                }
                memcpy(pair, he.data, he.size);
                memcpy(pair + he.size, he.data, he.size);
            }
            res = decode_blob(data, size, 4096, &sized);
            fake_file_init(&file, data, size);
            file.sizeUnknown = 1;
            if (open_file(&file, 0) == FMOD_OK) {
                controlRes = read_all(&file, 4096, &control);
                close_file(&file);
            }
            CHECK(res == FMOD_OK && controlRes == FMOD_OK && sized.declaredLength == AMPAAC_UNKNOWN
                      && sized.frames == control.frames && sized.tagAtEndMs == frames_to_ms(control.frames, control.rate),
                  "%s ADTS: %d, declared %u, %u frames, length tag %u ms; unsized %d, %u frames (%u ms)", names[i], res,
                  sized.declaredLength, sized.frames, sized.tagAtEndMs, controlRes, control.frames,
                  frames_to_ms(control.frames, control.rate));

            /* LC then implicit HE: a full replay after a partial decode and a seek counts the length; a later seek's
               header walk, to the end or to a trailer, leaves a decoded length standing. */
            fake_file_init(&file, data, size);
            if (i == 1 && open_file(&file, 0) == FMOD_OK) {
                short*       head = (short*)malloc((size_t)355000 * 2 * sizeof(short));
                unsigned int partial = read_frames(&file, head, 355000);
                FMOD_RESULT  step = seek_drain(&file, 192000, &pass);
                unsigned int firstMs = file.lengthTagMs;
                unsigned int left = pass.frames;

                if (step == FMOD_OK) {
                    step = seek_drain(&file, 0, &pass);
                }
                CHECK(partial == 355000 && left == pass.frames - 192000 && step == FMOD_OK
                          && file.lengthTagMs == frames_to_ms(pass.frames, pass.rate),
                      "%s ADTS: decode into HE, seek back to 192000 (%u frames left, want %u), replay from 0: %d, length tag "
                      "%u ms, then %u (want %u)", names[i], left, pass.frames - 192000, step, firstMs, file.lengthTagMs,
                      frames_to_ms(pass.frames, pass.rate));
                free(head);
                close_file(&file);
            }
            /* A second crossing of the switch keeps the decoded positions; a first one after a jump past it keeps only
               the origin, and a replay from 0 re-indexes: either way a seek past the switch lands exactly. */
            for (n = 0; i == 1 && n < 2; n++) {
                fake_file_init(&file, data, size);
                if (open_file(&file, 0) == FMOD_OK) {
                    static const unsigned int target[2] = { 342144, 200000 };
                    short*                    head = (short*)malloc((size_t)355000 * 2 * sizeof(short));
                    FMOD_RESULT               step;
                    unsigned int              got;

                    read_frames(&file, head, n == 0 ? 355000 : 35000);
                    step = codec()->setposition(&file.state, 0, n == 0 ? 0 : 192000, FMOD_TIMEUNIT_PCM);
                    read_frames(&file, head, n == 0 ? 110000 : 12000);
                    if (step == FMOD_OK && n == 1) {
                        step = seek_drain(&file, 0, &pass);
                    }
                    if (step == FMOD_OK) {
                        step = codec()->setposition(&file.state, 0, target[n], FMOD_TIMEUNIT_PCM);
                    }
                    got = read_frames(&file, head, 4096);
                    CHECK(step == FMOD_OK && got == 4096 && max_diff(head, sized.pcm + (size_t)target[n] * 2, (size_t)got * 2) <= 1,
                          "%s ADTS: %s, then a seek to %u: %d, %u frames, max |diff| %.0f", names[i],
                          n == 0 ? "decode into HE, replay into HE" : "jump into HE, replay from 0", target[n], step, got,
                          got ? max_diff(head, sized.pcm + (size_t)target[n] * 2, (size_t)got * 2) : -1.0);
                    free(head);
                    close_file(&file);
                }
            }
            for (n = 0; i == 1 && n <= 160; n += 160) {
                fake_file_init(&file, data, size + n);
                if (open_file(&file, 0) == FMOD_OK) {
                    FMOD_RESULT  step = read_all(&file, 4096, &pass);
                    unsigned int decodedMs = file.lengthTagMs;
                    unsigned int total = pass.frames;
                    int          rate = pass.rate;

                    free(pass.pcm);
                    if (step == FMOD_OK) {
                        step = seek_drain(&file, 342144, &pass);
                    }
                    CHECK(step == FMOD_OK && decodedMs == frames_to_ms(total, rate) && file.lengthTagMs == decodedMs
                              && pass.frames == total - 342144,
                          "%s ADTS + %u-byte trailer: full decode %u ms (%u frames), then a seek to 342144: %d, %u frames left "
                          "(want %u), length tag %u ms",
                          names[i], n, decodedMs, total, step, pass.frames, total - 342144, file.lengthTagMs);
                    close_file(&file);
                }
            }
            free(sized.pcm);
            free(control.pcm);
            free(data);
        }
        free(he.data);
        free(lc.data);
        free(silence.data);
    }

    /* A 64-bit iTunSMPB sample count past UINT64_MAX / rate reads as absent (the length the file declares with a
       zero count), not as a product that wrapped to a few samples. */
    {
        blob           m4a = load("m4a_lc_44k_stereo.m4a");
        unsigned char* field = find_bytes(m4a.data, m4a.size, "00000000000204CC", 16);

        CHECK(field != NULL, "m4a_lc_44k_stereo.m4a: iTunSMPB sample count not found");
        if (field) {
            unsigned int origin = AMPAAC_UNKNOWN;
            unsigned int absurd = 0;

            fake_file_init(&file, m4a.data, m4a.size);
            if (open_file(&file, 0) == FMOD_OK) {
                origin = file.state.waveformat->lengthpcm;
                close_file(&file);
            }
            memcpy(field, "00017C6F8C751F1B", 16);   /* ceil(2^64 / 44100) + 3 */
            fake_file_init(&file, m4a.data, m4a.size);
            if (open_file(&file, 0) == FMOD_OK) {
                absurd = file.state.waveformat->lengthpcm;
                close_file(&file);
            }
            /* Read as absent, the count leaves the priming trim and plays the decoded tail (under 2 frames of
               padding); wrapped, it declared 3 samples. */
            CHECK(origin == 132300 && absurd >= origin && absurd <= origin + 2048,
                  "iTunSMPB count past 2^64 / rate: declared %u, want %u..%u (read as absent, not wrapped)", absurd,
                  origin, origin + 2048);
        }
        free(m4a.data);
    }

    /* An unsized stream's reader offsets wrap past 4 GiB: peeks and read-throughs across the wrap return the source's
       bytes in order, with no source seek. */
    {
        static unsigned char pattern[4093];
        ampaac_reader        rd;
        unsigned int         i;
        unsigned int         off = 0;
        int                  wrong = 0;

        for (i = 0; i < sizeof(pattern); i++) {
            pattern[i] = (unsigned char)(i * 7 + 3);
        }
        fake_file_init(&file, pattern, sizeof(pattern));
        file.sizeUnknown = 1;
        file.cyclic      = 1;
        ampaac_reader_init(&rd, &file.state);
        rd.bufStart = rd.pos = 0xFFFF0000u;   /* as if ~4 GiB had been read */
        while (off < 262144 && !wrong) {
            const unsigned char* p;
            unsigned int         step = 700 + (off * 13) % 20000;   /* inside the window, and past it */
            unsigned int         got = ampaac_reader_peek(&rd, 512, &p);

            if (got < 512) {
                wrong = 1;
                break;
            }
            for (i = 0; i < got; i++) {
                if (p[i] != pattern[(off + i) % sizeof(pattern)]) {
                    wrong = 1;
                    break;
                }
            }
            ampaac_reader_skip(&rd, step);
            off += step;
        }
        CHECK(!wrong && file.seeks == 0 && rd.fault == FMOD_OK,
              "reader across the 4 GiB wrap: %s at +%u, %u source seeks, %u reads, fault %d",
              wrong ? "wrong bytes" : "bytes in order", off, file.seeks, file.reads, rd.fault);
    }

    /* FMOD_ACCURATETIME on a stream without a size does not walk it (a live stream never ends): the length stays
       unknown. */
    {
        blob adts = load("adts_lc_44k_stereo.aac");

        fake_file_init(&file, adts.data, adts.size);
        file.sizeUnknown = 1;
        res = open_file(&file, FMOD_ACCURATETIME);
        CHECK(res == FMOD_OK && file.state.waveformat->lengthpcm == AMPAAC_UNKNOWN,
              "ACCURATETIME without a size: %d, declared %u, want unknown", res,
              res == FMOD_OK ? file.state.waveformat->lengthpcm : 0);
        if (res == FMOD_OK) {
            close_file(&file);
        }
        free(adts.data);
    }

    /* A network fault while reading through an ID3v2 tag answers FORMAT: FMOD's MPEG codec skips the tag with a new
       request, so it would not wait on this transport. A fault at the first byte past the last tag passes through:
       that codec would request the same bytes. */
    {
        static unsigned char buf[100000 + 20 * 417];
        unsigned int         tagBody = 100000 - 10;
        unsigned int         n;

        memset(buf, 0, sizeof(buf));
        memcpy(buf, "ID3\x04\x00\x00", 6);
        buf[6] = (unsigned char)((tagBody >> 21) & 0x7F);
        buf[7] = (unsigned char)((tagBody >> 14) & 0x7F);
        buf[8] = (unsigned char)((tagBody >> 7) & 0x7F);
        buf[9] = (unsigned char)(tagBody & 0x7F);
        for (n = 100000; n + 417 <= sizeof(buf); n += 417) {   /* MPEG-1 Layer III, as in test_rejects */
            buf[n] = 0xFF; buf[n + 1] = 0xFB; buf[n + 2] = 0x90; buf[n + 3] = 0x64;
        }
        fake_file_init(&file, buf, sizeof(buf));
        file.failAtPos = FMOD_ERR_NET_SOCKET_ERROR;
        file.failPos   = 50000;
        res = open_file(&file, 0);
        CHECK(res == FMOD_ERR_FORMAT, "socket error inside a 100 KB ID3v2 tag: open %d, want FMOD_ERR_FORMAT", res);
        if (res == FMOD_OK) {
            close_file(&file);
        }
        fake_file_init(&file, buf, sizeof(buf));
        file.failAtPos = FMOD_ERR_NET_SOCKET_ERROR;
        file.failPos   = 100000;
        res = open_file(&file, 0);
        CHECK(res == FMOD_ERR_NET_SOCKET_ERROR,
              "socket error at the first byte past a 100 KB ID3v2 tag: open %d, want FMOD_ERR_NET_SOCKET_ERROR", res);
        if (res == FMOD_OK) {
            close_file(&file);
        }
    }

    CHECK(fake_live_allocations() == 0, "stream boundaries: %ld allocations leaked", fake_live_allocations());
}

/* The lead stops the walk before the PCM limit. The length tag saturates there. */
static void test_pcm_range(void) {
    blob         one      = load("adts_lc_44k_silence.aac");
    unsigned int frameLen = ((one.data[3] & 3u) << 11) | ((unsigned int)one.data[4] << 3) | (one.data[5] >> 5);
    unsigned int counts[2] = { 4194303u, 4194304u };
    unsigned int c;

    for (c = 0; c < 2; c++) {
        unsigned int   size = counts[c] * frameLen;
        unsigned char* big  = (unsigned char*)malloc(size);
        fake_file      file;
        FMOD_RESULT    res;
        unsigned int   i;

        for (i = 0; i < counts[c]; i++) {
            memcpy(big + (size_t)i * frameLen, one.data, frameLen);
        }
        fake_file_init(&file, big, size);
        res = open_file(&file, FMOD_ACCURATETIME);
        CHECK(res == FMOD_OK, "ACCURATETIME over %u LC frames: open %d", counts[c], res);
        if (res == FMOD_OK) {
            ampaac_codec* aac = (ampaac_codec*)file.state.plugindata;
            unsigned int  wantMs = frames_to_ms(c == 0 ? 0xFFFFFC00u : AMPAAC_UNKNOWN - 1, 44100);

            CHECK(file.state.waveformat->lengthpcm == AMPAAC_UNKNOWN && !aac->lengthFinal && file.lengthTagMs == wantMs,
                  "ACCURATETIME over %u LC frames: declared %u, final %d, length tag %u ms (want unknown, not final, %u ms)",
                  counts[c], file.state.waveformat->lengthpcm, aac->lengthFinal, file.lengthTagMs, wantMs);
            if (c == 1) {
                /* A decode's anchor on the final frame: a backward seek still lands on the opening anchor. */
                aac->index[aac->indexLen - 1].offset = (counts[c] - 1) * frameLen;
                aac->index[aac->indexLen - 1].pcm    = (counts[c] - 1) * aac->pcmPerFrame;
                res = codec()->setposition(&file.state, 0, 44100, FMOD_TIMEUNIT_PCM);
                CHECK(res == FMOD_OK && aac->reader.pos == aac->index[0].offset && aac->fromStart,
                      "anchor at PCM 0xFFFFFC00, seek to 44100: %d, at byte %u, from start %d (want byte %u, from start)",
                      res, aac->reader.pos, aac->fromStart, aac->index[0].offset);
            }
            close_file(&file);
        }
        free(big);
    }
    free(one.data);
    CHECK(fake_live_allocations() == 0, "PCM range: %ld allocations leaked", fake_live_allocations());
}

/* A decode loop that never ends must fail the run, not hang it. */
static void on_watchdog(int sig) {
    static const char msg[] = "  FAIL watchdog: the tests ran past 600 s (a loop that does not end)\n";
    (void)sig;
    if (write(STDOUT_FILENO, msg, sizeof(msg) - 1) < 0) {
        _exit(4);
    }
    _exit(3);
}

int main(int argc, char** argv) {
    unsigned int i;

    if (argc < 2) {
        fprintf(stderr, "usage: ampaac_test <fixtures dir>\n");
        return 2;
    }
    fixtureDir = argv[1];
    setvbuf(stdout, NULL, _IOLBF, 0);   /* the last section printed names a hang */
    signal(SIGALRM, on_watchdog);
    alarm(600);

    for (i = 0; i < sizeof(fixtures) / sizeof(fixtures[0]); i++) {
        test_fixture(&fixtures[i]);
    }
    test_alignment();
    test_stack_depth();
    test_rejects();
    test_channels();
    test_long_adts();
    test_retry();
    test_limits();
    test_rate_restart();
    test_profile_change();
    test_bitrate_ticks();
    test_bitrate_across_seek();
    test_far_seek();
    test_length_estimate();
    test_large_multiblock();
    test_mixed_blocks();
    test_mp4_tables();
    test_stream_boundaries();
    test_pcm_range();

    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
