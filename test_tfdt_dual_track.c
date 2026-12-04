/*
 * Regression test: per-track fragment timeline in fragmentation mode with
 * interleaved audio+video input (30 fps video, 48 kHz audio).
 *
 * Each track must keep its own continuous decode-time base: a fragment's
 * tfdt must equal the sum of the durations of all previous fragments of
 * the SAME track, no matter how the fragments of the two tracks
 * interleave in the file. Before the tfdt box was written, players had
 * to infer fragment decode times and typically derived audio fragment
 * timestamps from the global fragment count, so audio fragment heads
 * jumped with the number of interleaved video fragments and short
 * silence gaps appeared at fragment boundaries.
 *
 * Muxes a fixed recorder-style interleaved stream (one video frame, then
 * every audio frame that falls due), then scans the produced moof boxes
 * and verifies, per track: tfdt[n+1] == tfdt[n] + duration[n], every
 * trun carries exactly one sample, and the per-track sample counts and
 * total durations match the input.
 *
 * Build: cc -O2 test_tfdt_dual_track.c -o test_tfdt_dual_track
 * Run:   ./test_tfdt_dual_track
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define MINIMP4_IMPLEMENTATION
#include "minimp4.h"

#define VIDEO_FRAMES   300   /* 10 s at 30 fps */
#define VIDEO_TIMESCALE 90000
#define VIDEO_DURATION  3000 /* 90000/30 */
#define AUDIO_TIMESCALE 48000
#define AUDIO_DURATION  1024 /* AAC frame */

static unsigned char *g_buf;
static size_t g_size, g_cap;

static int write_callback(int64_t offset, const void *buffer, size_t size, void *token)
{
    (void)token;
    if ((size_t)offset + size > g_cap)
    {
        unsigned char *p;
        g_cap = ((size_t)offset + size) * 2;
        p = (unsigned char *)realloc(g_buf, g_cap);
        if (!p)
            exit(1);
        g_buf = p;
    }
    memcpy(g_buf + offset, buffer, size);
    if ((size_t)offset + size > g_size)
        g_size = (size_t)offset + size;
    return 0;
}

static unsigned rd32(const unsigned char *p)
{
    return ((unsigned)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
}

static unsigned long long rd64(const unsigned char *p)
{
    return ((unsigned long long)rd32(p) << 32) | rd32(p + 4);
}

typedef struct
{
    unsigned track_id;
    unsigned long long tfdt;
    unsigned sample_count;
    unsigned duration;      /* trun sample_duration, or tfhd default for audio */
    int have_tfdt;
    int have_duration;
} moof_info_t;

/* Locate tfhd/tfdt/trun inside one moof box and extract the timing info. */
static int parse_moof(const unsigned char *moof, size_t size, moof_info_t *mi)
{
    size_t pos = 8; /* skip moof header */
    memset(mi, 0, sizeof(*mi));
    while (pos + 8 <= size)
    {
        unsigned box_size = rd32(moof + pos);
        unsigned box_type = rd32(moof + pos + 4);
        if (box_size < 8 || pos + box_size > size)
            return 0;
        if (box_type == 0x74726166) /* traf */
        {
            size_t tpos = pos + 8;
            while (tpos + 8 <= pos + box_size)
            {
                unsigned tsize = rd32(moof + tpos);
                unsigned ttype = rd32(moof + tpos + 4);
                if (tsize < 8 || tpos + tsize > pos + box_size)
                    return 0;
                if (ttype == 0x74666864) /* tfhd */
                {
                    unsigned flags = rd32(moof + tpos + 8) & 0xffffff;
                    const unsigned char *f = moof + tpos + 12;
                    mi->track_id = rd32(f); f += 4;
                    if (flags & 0x01) f += 8; /* base_data_offset */
                    if (flags & 0x02) f += 4; /* sample_description_index */
                    if (flags & 0x08)         /* default_sample_duration */
                    {
                        mi->duration = rd32(f);
                        mi->have_duration = 1;
                        f += 4;
                    }
                }
                else if (ttype == 0x74666474) /* tfdt */
                {
                    if (moof[tpos + 8] == 1 && tsize >= 20)
                        mi->tfdt = rd64(moof + tpos + 12);
                    else if (tsize >= 16)
                        mi->tfdt = rd32(moof + tpos + 12);
                    mi->have_tfdt = 1;
                }
                else if (ttype == 0x7472756e) /* trun */
                {
                    unsigned flags = rd32(moof + tpos + 8) & 0xffffff;
                    const unsigned char *f = moof + tpos + 12;
                    mi->sample_count = rd32(f); f += 4;
                    if (flags & 0x001) f += 4; /* data_offset */
                    if (flags & 0x004) f += 4; /* first_sample_flags */
                    if (flags & 0x100)         /* sample_duration_present */
                    {
                        mi->duration = rd32(f);
                        mi->have_duration = 1;
                    }
                }
                tpos += tsize;
            }
        }
        pos += box_size;
    }
    return mi->have_tfdt && mi->have_duration && mi->sample_count != 0;
}

int main(void)
{
    MP4E_mux_t *mux;
    MP4E_track_t tr;
    unsigned char vframe[64];
    unsigned char aframe[16];
    unsigned char sps[] = {0x67, 0x42, 0xc0, 0x0a, 0xd9, 0x05, 0x87, 0xe5, 0xc0, 0x44,
                           0x00, 0x00, 0x03, 0x00, 0x04, 0x00, 0x00, 0x03, 0x00, 0xf0,
                           0x3c, 0x50, 0xa6, 0x44};
    unsigned char pps[] = {0x68, 0xce, 0x3c, 0x80};
    unsigned char dsi[] = {0x11, 0x90}; /* AAC-LC, 48 kHz, mono */
    unsigned i, audio_frames = 0;
    uint64_t vts = 0, ats = 0; /* clocks in 90 kHz, for interleaving only */
    int failed = 0;

    memset(vframe, 0, sizeof(vframe));
    vframe[3] = 1;   /* AnnexB start code */
    vframe[4] = 0x41;
    memset(aframe, 0x55, sizeof(aframe));

    mux = MP4E_open(1 /*sequential*/, 1 /*fragmented*/, NULL, write_callback);

    memset(&tr, 0, sizeof(tr));
    tr.track_media_kind       = e_video;
    tr.object_type_indication = MP4_OBJECT_TYPE_AVC;
    tr.time_scale             = VIDEO_TIMESCALE;
    tr.u.v.width              = 64;
    tr.u.v.height             = 64;
    {
        int vtrack = MP4E_add_track(mux, &tr);
        if (vtrack < 0)
        {
            printf("FAIL: MP4E_add_track video\n");
            return 1;
        }
        MP4E_set_sps(mux, vtrack, sps, sizeof(sps));
        MP4E_set_pps(mux, vtrack, pps, sizeof(pps));
    }

    memset(&tr, 0, sizeof(tr));
    tr.track_media_kind       = e_audio;
    tr.object_type_indication = MP4_OBJECT_TYPE_AUDIO_ISO_IEC_14496_3;
    tr.time_scale             = AUDIO_TIMESCALE;
    tr.language[0]            = 'u';
    tr.language[1]            = 'n';
    tr.language[2]            = 'd';
    tr.u.a.channelcount       = 1;
    tr.u.a.samplerate_hz      = AUDIO_TIMESCALE;
    if (MP4E_add_track(mux, &tr) < 0)
    {
        printf("FAIL: MP4E_add_track audio\n");
        return 1;
    }
    MP4E_set_dsi(mux, 1, dsi, sizeof(dsi));

    /* Fixed recorder-style interleave: one video frame, then every audio
     * frame that falls due before the next video frame. */
    for (i = 0; i < VIDEO_FRAMES; i++)
    {
        if (MP4E_put_sample(mux, 0, vframe, sizeof(vframe), VIDEO_DURATION,
                            (i % 300 == 0) ? MP4E_SAMPLE_RANDOM_ACCESS
                                           : MP4E_SAMPLE_DEFAULT) != MP4E_STATUS_OK)
        {
            printf("FAIL: video MP4E_put_sample at %u\n", i);
            return 1;
        }
        vts += VIDEO_DURATION;
        while (ats < vts)
        {
            if (MP4E_put_sample(mux, 1, aframe, sizeof(aframe), AUDIO_DURATION,
                                MP4E_SAMPLE_RANDOM_ACCESS) != MP4E_STATUS_OK)
            {
                printf("FAIL: audio MP4E_put_sample at %u\n", audio_frames);
                return 1;
            }
            audio_frames++;
            ats = (uint64_t)audio_frames * AUDIO_DURATION * VIDEO_TIMESCALE / AUDIO_TIMESCALE;
        }
    }
    MP4E_close(mux);

    /* Scan the moof boxes and verify both per-track timelines. */
    {
        size_t pos = 0;
        unsigned long long expected[2] = {0, 0}; /* next tfdt per track */
        unsigned count[2] = {0, 0};              /* fragments per track */
        unsigned n_moof = 0;
        while (pos + 8 <= g_size)
        {
            unsigned box_size = rd32(g_buf + pos);
            unsigned box_type = rd32(g_buf + pos + 4);
            moof_info_t mi;
            if (box_size < 8 || pos + box_size > g_size)
                break;
            if (box_type == 0x6d6f6f66) /* moof */
            {
                unsigned t;
                if (!parse_moof(g_buf + pos, box_size, &mi))
                {
                    printf("FAIL: moof %u: missing tfdt/duration/sample_count\n", n_moof);
                    failed = 1;
                    break;
                }
                if (mi.track_id < 1 || mi.track_id > 2)
                {
                    printf("FAIL: moof %u: bad track_ID %u\n", n_moof, mi.track_id);
                    failed = 1;
                    break;
                }
                t = mi.track_id - 1;
                if (mi.sample_count != 1)
                {
                    printf("FAIL: moof %u (track %u): sample_count %u != 1\n",
                           n_moof, mi.track_id, mi.sample_count);
                    failed = 1;
                }
                if (mi.duration != (t == 0 ? VIDEO_DURATION : AUDIO_DURATION))
                {
                    printf("FAIL: moof %u (track %u): duration %u != %u\n",
                           n_moof, mi.track_id, mi.duration,
                           t == 0 ? VIDEO_DURATION : AUDIO_DURATION);
                    failed = 1;
                }
                if (mi.tfdt != expected[t])
                {
                    printf("FAIL: moof %u (track %u): tfdt %llu, expected %llu (gap %lld)\n",
                           n_moof, mi.track_id, mi.tfdt, expected[t],
                           (long long)mi.tfdt - (long long)expected[t]);
                    failed = 1;
                }
                expected[t] = mi.tfdt + mi.duration;
                count[t]++;
                n_moof++;
            }
            pos += box_size;
        }

        if (!failed)
        {
            if (count[0] != VIDEO_FRAMES)
            {
                printf("FAIL: %u video fragments, expected %u\n", count[0], VIDEO_FRAMES);
                failed = 1;
            }
            if (count[1] != audio_frames)
            {
                printf("FAIL: %u audio fragments, expected %u\n", count[1], audio_frames);
                failed = 1;
            }
            if (n_moof != VIDEO_FRAMES + audio_frames)
            {
                printf("FAIL: %u moof boxes, expected %u\n", n_moof, VIDEO_FRAMES + audio_frames);
                failed = 1;
            }
            if (expected[0] != (unsigned long long)VIDEO_FRAMES * VIDEO_DURATION)
            {
                printf("FAIL: video timeline end %llu != %llu\n", expected[0],
                       (unsigned long long)VIDEO_FRAMES * VIDEO_DURATION);
                failed = 1;
            }
            if (expected[1] != (unsigned long long)audio_frames * AUDIO_DURATION)
            {
                printf("FAIL: audio timeline end %llu != %llu\n", expected[1],
                       (unsigned long long)audio_frames * AUDIO_DURATION);
                failed = 1;
            }
            /* Audio must cover the video timeline: no trailing silence. */
            if ((uint64_t)expected[1] * VIDEO_TIMESCALE + AUDIO_DURATION * VIDEO_TIMESCALE <
                (uint64_t)expected[0] * AUDIO_TIMESCALE)
            {
                printf("FAIL: audio timeline ends early: %llu audio ticks vs %llu video ticks\n",
                       expected[1], expected[0]);
                failed = 1;
            }
        }
        if (!failed)
            printf("PASS: %u video + %u audio fragments, gapless per-track timelines "
                   "0..%llu (90 kHz) and 0..%llu (48 kHz)\n",
                   count[0], count[1], expected[0], expected[1]);
    }

    free(g_buf);
    return failed;
}
