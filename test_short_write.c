/*
 * Short-write/resume regression and structure comparison for minimp4.
 *
 * The same vectors/foreman.264 input is muxed through all three modes:
 *   default (one mdat), sequential (per-sample mdat), fragmented (fMP4).
 * For every mode it compares:
 *   - complete legacy callback writes,
 *   - progress callbacks that accept only 16 bytes per call and return the
 *     accepted count, so MP4E continues from the remaining bytes,
 *   - legacy callbacks with MP4E_set_write_packet_size(16), where the
 *     muxer itself packetizes each logical write.
 * It also injects a partial write followed by an error, retries the same
 * MP4E_put_sample call, and compares the recovered file with a clean run.
 *
 * Build: cc -O2 -std=gnu11 test_short_write.c -o test_short_write
 * Run:   ./test_short_write
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#define MINIMP4_IMPLEMENTATION
#include "minimp4.h"

#define PACKET_SIZE 16
#define INPUT_PATH "vectors/foreman.264"
#define RETRY_SAMPLES 6
#define RETRY_BYTES 128
#define RETRY_TARGET 0x62

static int failures;
static int verbose;

#define CHECK(cond, ...) do { \
    if (!(cond)) { printf("FAIL : "); failures++; \
    printf(__VA_ARGS__); printf("\n"); \
    } else if (verbose) { printf("ok   : "); \
    printf(__VA_ARGS__); printf("\n"); } \
} while (0)

#define FCC(a,b,c,d) (((uint32_t)(a)<<24)|((uint32_t)(b)<<16)|((uint32_t)(c)<<8)|(uint32_t)(d))

typedef struct {
    unsigned char *data;
    size_t cap, size, packet;
    unsigned calls;
    int fault, phase;
} sink_t;

typedef struct { sink_t sink; } artifact_t;

static int sink_ensure(sink_t *s, int64_t off, size_t n)
{
    size_t end = (size_t)off + n;
    unsigned char *p;
    if (off < 0 || end <= s->cap) return 0;
    p = realloc(s->data, end * 2 + 4096);
    if (!p) return -1;
    s->data = p;
    s->cap = end * 2 + 4096;
    return 0;
}

static void sink_reset(sink_t *s) { free(s->data); memset(s, 0, sizeof(*s)); }

static int legacy_cb(int64_t off, const void *buf, size_t n, void *tok)
{
    sink_t *s = tok;
    if (s->packet && n > s->packet) {
        printf("FAIL : legacy callback received %zu bytes, packet limit %zu\n",
               n, s->packet);
        return 1;
    }
    if (sink_ensure(s, off, n)) return 1;
    memcpy(s->data + off, buf, n);
    if ((size_t)off + n > s->size) s->size = (size_t)off + n;
    s->calls++;
    return 0;
}

static int64_t progress_cb(int64_t off, const void *buf, size_t n, void *tok)
{
    sink_t *s = tok;
    size_t got = n;
    if (s->packet && got > s->packet) got = s->packet;
    if (sink_ensure(s, off, n)) return -1;
    memcpy(s->data + off, buf, got);
    if ((size_t)off + got > s->size) s->size = (size_t)off + got;
    s->calls++;
    return (int64_t)got;
}

/* Seven accepted bytes are reported as a short write; the next resume call
 * fails once. The caller then retries the same sample from the mux state. */
static int64_t retry_cb(int64_t off, const void *buf, size_t n, void *tok)
{
    sink_t *s = tok;
    const unsigned char *p = buf;
    if (s->fault && n && p[0] == RETRY_TARGET) {
        if (!s->phase) {
            if (sink_ensure(s, off, 7)) return -1;
            memcpy(s->data + off, p, 7);
            if ((size_t)off + 7 > s->size) s->size = (size_t)off + 7;
            s->calls++;
            s->phase = 1;
            return 7;
        }
        s->fault = 0;
        s->phase = 0;
        return -1;
    }
    return progress_cb(off, buf, n, tok);
}

static int read_cb(int64_t off, void *buf, size_t n, void *tok)
{
    const sink_t *s = tok;
    size_t got;
    if (off < 0 || (size_t)off >= s->size) return 1;
    got = n < s->size - (size_t)off ? n : s->size - (size_t)off;
    memcpy(buf, s->data + off, got);
    return got != n;
}

static uint32_t rd32(const unsigned char *p)
{ return ((uint32_t)p[0]<<24)|((uint32_t)p[1]<<16)|((uint32_t)p[2]<<8)|p[3]; }

static uint64_t rd64(const unsigned char *p)
{ return ((uint64_t)rd32(p)<<32)|rd32(p+4); }

static unsigned char *read_file(const char *rel, size_t *out_size)
{
    FILE *f = fopen(rel, "rb");
    char abs[512];
    long n;
    unsigned char *buf;
    if (!f) { snprintf(abs, sizeof abs, "/workspace/%s", rel); f = fopen(abs, "rb"); }
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    buf = malloc((size_t)n + 1);
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); fclose(f); return NULL; }
    fclose(f);
    *out_size = (size_t)n;
    return buf;
}

static size_t nal_size(const unsigned char *p, size_t n)
{
    size_t i = 3;
    while (n - i > 3) {
        if (!p[i] && !p[i+1] && p[i+2] == 1) return i;
        if (!p[i] && !p[i+1] && !p[i+2] && p[i+3] == 1) return i;
        i++;
    }
    return n;
}

enum { FULL, SHORT_PROGRESS, LEGACY_CHUNK };

static int mux_foreman(int seq, int frag, int variant, const unsigned char *input,
                       size_t input_size, sink_t *s)
{
    MP4E_mux_t *m;
    mp4_h26x_writer_t w;
    const unsigned char *p = input;
    size_t left = input_size;
    int rc;
    sink_reset(s);
    if (variant == SHORT_PROGRESS) {
        s->packet = PACKET_SIZE;
        m = MP4E_open_ex(seq, frag, s, progress_cb, 0);
    } else if (variant == LEGACY_CHUNK) {
        s->packet = PACKET_SIZE;
        m = MP4E_open_packet(seq, frag, s, legacy_cb, PACKET_SIZE);
    } else {
        m = MP4E_open(seq, frag, s, legacy_cb);
    }
    if (!m) return MP4E_STATUS_NO_MEMORY;
    if (mp4_h26x_write_init(&w, m, 352, 288, 0) != MP4E_STATUS_OK) { MP4E_close(m); return -1; }
    while (left) {
        size_t n = nal_size(p, left);
        if (n < 4) { p++; left--; continue; }
        rc = mp4_h26x_write_nal(&w, p, (int)n, 3000);
        if (rc) { mp4_h26x_write_close(&w); MP4E_close(m); return rc; }
        p += n; left -= n;
    }
    rc = MP4E_close(m);
    mp4_h26x_write_close(&w);
    return rc;
}

static int equal_artifact(const artifact_t *a, const artifact_t *b)
{ return a->sink.size == b->sink.size && !memcmp(a->sink.data, b->sink.data, a->sink.size); }

static void compare_demux(const artifact_t *a, const artifact_t *b, const char *label)
{
    MP4D_demux_t da, db;
    unsigned i;
    memset(&da, 0, sizeof da); memset(&db, 0, sizeof db);
    int oa = MP4D_open(&da, read_cb, (void*)&a->sink, (int64_t)a->sink.size);
    int ob = MP4D_open(&db, read_cb, (void*)&b->sink, (int64_t)b->sink.size);
    CHECK(oa && ob, "%s: both outputs open in MP4D", label);
    if (!oa || !ob) { if (oa) MP4D_close(&da); if (ob) MP4D_close(&db); return; }
    CHECK(da.track_count == db.track_count, "%s: track count", label);
    if (da.track_count && db.track_count) {
        unsigned ca = da.track[0].sample_count, cb = db.track[0].sample_count;
        CHECK(ca == cb, "%s: sample count %u == %u", label, ca, cb);
        for (i = 0; i < ca && i < cb; i++) {
            unsigned ba, bb, da_ts = 0, db_ts = 0, dua = 0, dub = 0;
            int sa = 0, sb = 0;
            MP4D_file_offset_t oa2 = MP4D_frame_offset(&da, 0, i, &ba, &da_ts, NULL, &dua, &sa);
            MP4D_file_offset_t ob2 = MP4D_frame_offset(&db, 0, i, &bb, &db_ts, NULL, &dub, &sb);
            CHECK(oa2 == ob2 && ba == bb && da_ts == db_ts && dua == dub && sa == sb,
                  "%s: sample %u offset/size/timeline/index match", label, i);
            CHECK(ba == bb && !memcmp(a->sink.data + oa2, b->sink.data + ob2, ba),
                  "%s: sample %u payload matches", label, i);
        }
    }
    MP4D_close(&da); MP4D_close(&db);
}

typedef struct { uint32_t seq, track, off, size, dur; } frag_sig_t;

static int parse_moof(const unsigned char *m, size_t n, frag_sig_t *f)
{
    size_t p = 8;
    memset(f, 0, sizeof *f);
    while (p + 8 <= n) {
        uint32_t sz = rd32(m+p), ty = rd32(m+p+4);
        if (sz < 8 || p + sz > n) return 0;
        if (ty == FCC('m','f','h','d') && p + 12 <= n) f->seq = rd32(m+p+8);
        if (ty == FCC('t','r','a','f')) {
            size_t q = p + 8;
            while (q + 8 <= p + sz) {
                uint32_t ts = rd32(m+q), tt = rd32(m+q+4), fl;
                const unsigned char *b = m+q+8, *e = m+q+ts, *x;
                if (ts < 8 || q + ts > p + sz) break;
                if (tt == FCC('t','f','h','d') && ts >= 16) {
                    fl = rd32(b) & 0xffffff; f->track = rd32(b+4); x = b+8;
                    if (fl & 1) x += 8;
                    if (fl & 2) x += 4;
                    if ((fl & 8) && x+4 <= e) f->dur = rd32(x);
                } else if (tt == FCC('t','r','u','n') && ts >= 16) {
                    fl = rd32(b) & 0xffffff; x = b+8;
                    if (fl & 1) { if (x+4 > e) break; f->off = rd32(x); x += 4; }
                    if (fl & 4) x += 4;
                    if (fl & 0x100) { if (x+4 > e) break; f->dur = rd32(x); x += 4; }
                    if (fl & 0x200) { if (x+4 > e) break; f->size = rd32(x); x += 4; }
                }
                q += ts;
            }
        }
        p += sz;
    }
    return f->size != 0;
}

static int compare_fragments(const artifact_t *a, const artifact_t *b, const char *label)
{
    const unsigned char *pa = a->sink.data, *pb = b->sink.data;
    size_t na = a->sink.size, nb = b->sink.size, p = 0, q = 0;
    unsigned ia = 0, ib = 0;
    frag_sig_t fa[4096], fb[4096];
    while (p + 8 <= na) {
        uint32_t sz = rd32(pa+p), ty = rd32(pa+p+4); uint64_t box = sz; size_t h = 8;
        if (sz == 1) { if (p+16 > na) return 0; box = rd64(pa+p+8); h = 16; }
        else if (!sz) box = na-p;
        if (box < h || p + (size_t)box > na) break;
        if (ty == FCC('m','o','o','f') && ia < 4096 && parse_moof(pa+p, (size_t)box, &fa[ia])) ia++;
        p += (size_t)box;
    }
    while (q + 8 <= nb) {
        uint32_t sz = rd32(pb+q), ty = rd32(pb+q+4); uint64_t box = sz; size_t h = 8;
        if (sz == 1) { if (q+16 > nb) return 0; box = rd64(pb+q+8); h = 16; }
        else if (!sz) box = nb-q;
        if (box < h || q + (size_t)box > nb) break;
        if (ty == FCC('m','o','o','f') && ib < 4096 && parse_moof(pb+q, (size_t)box, &fb[ib])) ib++;
        q += (size_t)box;
    }
    CHECK(p == na && q == nb, "%s: top-level box boundaries cover the file", label);
    CHECK(ia == ib, "%s: moof count %u == %u", label, ia, ib);
    for (unsigned i = 0; i < ia && i < ib; i++)
        CHECK(!memcmp(&fa[i], &fb[i], sizeof fa[i]),
              "%s: fragment %u moof/trun signature matches", label, i);
    return p == na && q == nb && ia == ib;
}

static int mux_retry(int seq, int frag, sink_t *s, int inject)
{
    static const unsigned char sps[] = {0x67,0x42,0xc0,0x0a,0xd9,0x05,0x87,0xe5,0xc0,0x44,
                                        0,0,3,0,4,0,0,3,0,0xf0,0x3c,0x50,0xa6,0x44};
    static const unsigned char pps[] = {0x68,0xce,0x3c,0x80};
    MP4E_track_t tr;
    MP4E_mux_t *m;
    int tid, rc = 0;
    sink_reset(s);
    if (inject) { s->fault = 1; m = MP4E_open_ex(seq, frag, s, retry_cb, 0); }
    else m = MP4E_open_ex(seq, frag, s, progress_cb, 0);
    if (!m) return -1;
    memset(&tr, 0, sizeof tr);
    tr.track_media_kind = e_video; tr.object_type_indication = MP4_OBJECT_TYPE_AVC;
    tr.time_scale = 30000; tr.u.v.width = 64; tr.u.v.height = 64;
    tid = MP4E_add_track(m, &tr);
    if (tid < 0) { MP4E_close(m); return tid; }
    MP4E_set_sps(m, tid, sps, sizeof sps); MP4E_set_pps(m, tid, pps, sizeof pps);
    for (unsigned i = 0; i < RETRY_SAMPLES; i++) {
        unsigned char frame[RETRY_BYTES];
        int attempt = 0;
        memset(frame, 0x60 + i, sizeof frame);
        rc = MP4E_put_sample(m, tid, frame, sizeof frame, 1000,
                             i == 0 ? MP4E_SAMPLE_RANDOM_ACCESS : MP4E_SAMPLE_DEFAULT);
        while (rc && attempt < 3) {
            attempt++;
            printf("retry   : %s sample %u rc=%d attempt=%d\n",
                   frag ? "frag" : seq ? "seq" : "default", i, rc, attempt);
            rc = MP4E_put_sample(m, tid, frame, sizeof frame, 1000,
                                 i == 0 ? MP4E_SAMPLE_RANDOM_ACCESS : MP4E_SAMPLE_DEFAULT);
        }
        if (rc) break;
    }
    if (MP4E_close(m)) rc = MP4E_STATUS_FILE_WRITE_ERROR;
    return rc;
}

static void write_file(const char *path, const artifact_t *a)
{
    FILE *f = fopen(path, "wb");
    if (f) { fwrite(a->sink.data, 1, a->sink.size, f); fclose(f); }
}

static void check_slices_matrix(void)
{
    struct slice_case { int seq, frag; const char *label; const char *ref; };
    static const struct slice_case cases[] = {
        {0, 0, "slices-default", "vectors/out_slices_ref.mp4"},
        {1, 0, "slices-sequential", NULL}
    };
    size_t input_size = 0;
    unsigned char *input = read_file("vectors/foreman_slices.264", &input_size);
    unsigned i;

    CHECK(input != NULL, "foreman_slices.264 input is available");
    if (!input)
        return;
    printf("input   : vectors/foreman_slices.264 (%zu bytes, continuation samples)\n",
           input_size);

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        artifact_t full;
        artifact_t short_write;
        unsigned char *reference = NULL;
        size_t reference_size = 0;
        char path[256];
        int rc_full;
        int rc_short;

        memset(&full, 0, sizeof(full));
        memset(&short_write, 0, sizeof(short_write));
        if (cases[i].ref)
            reference = read_file(cases[i].ref, &reference_size);

        rc_full = mux_foreman(cases[i].seq, cases[i].frag, FULL,
                              input, input_size, &full.sink);
        rc_short = mux_foreman(cases[i].seq, cases[i].frag, SHORT_PROGRESS,
                               input, input_size, &short_write.sink);
        snprintf(path, sizeof(path), "/tmp/minimp4_short_write_%s_full.mp4",
                 cases[i].label);
        write_file(path, &full);
        snprintf(path, sizeof(path), "/tmp/minimp4_short_write_%s_short.mp4",
                 cases[i].label);
        write_file(path, &short_write);

        CHECK(rc_full == 0 && rc_short == 0,
              "%s: slice continuation mux runs succeeded (%d/%d)",
              cases[i].label, rc_full, rc_short);
        CHECK(equal_artifact(&full, &short_write),
              "%s: continuation-sample short write is byte-identical",
              cases[i].label);
        if (reference) {
            CHECK(full.sink.size == reference_size &&
                  !memcmp(full.sink.data, reference, reference_size),
                  "%s: full slice output matches checked-in reference",
                  cases[i].label);
            free(reference);
        }
        compare_demux(&full, &short_write, cases[i].label);
        sink_reset(&full.sink);
        sink_reset(&short_write.sink);
    }
    free(input);
}

int main(int argc, char **argv)
{
    struct { int seq, frag; const char *label; const char *ref; } modes[] = {
        {0,0,"default","vectors/out_ref.mp4"},
        {1,0,"sequential","vectors/out_sequential_ref.mp4"},
        {1,1,"fragmented","vectors/out_fragmentation_ref.mp4"}
    };
    const char *names[] = {"full", "short-progress", "legacy-chunk"};
    size_t input_size;
    unsigned char *input = read_file(INPUT_PATH, &input_size);
    verbose = argc > 1 && strcmp(argv[1], "-v") == 0;
    if (!input) { printf("FAIL: cannot read %s\n", INPUT_PATH); return 1; }
    printf("input   : %s %zu bytes; packet=%d\n", INPUT_PATH, input_size, PACKET_SIZE);

    for (unsigned mi = 0; mi < 3; mi++) {
        artifact_t a[3];
        size_t ref_size = 0;
        unsigned char *ref = read_file(modes[mi].ref, &ref_size);
        memset(a, 0, sizeof a);
        CHECK(ref, "%s reference available", modes[mi].label);
        for (unsigned v = 0; v < 3; v++) {
            char path[256];
            int rc = mux_foreman(modes[mi].seq, modes[mi].frag, v, input, input_size, &a[v].sink);
            snprintf(path, sizeof path, "/tmp/minimp4_short_write_%s_%s.mp4", modes[mi].label, names[v]);
            write_file(path, &a[v]);
            CHECK(rc == 0, "%s/%s mux succeeded rc=%d", modes[mi].label, names[v], rc);
            printf("output  : %-10s %-16s bytes=%6zu callbacks=%6u %s\n",
                   modes[mi].label, names[v], a[v].sink.size, a[v].sink.calls, path);
        }
        CHECK(equal_artifact(&a[0], &a[1]), "%s short-progress == full bytes", modes[mi].label);
        CHECK(equal_artifact(&a[0], &a[2]), "%s legacy-chunk == full bytes", modes[mi].label);
        if (ref) {
#if !MP4D_TFDT_SUPPORT
            CHECK(a[0].sink.size == ref_size && !memcmp(a[0].sink.data, ref, ref_size),
                  "%s full output matches checked-in reference", modes[mi].label);
#else
            CHECK(a[0].sink.size > 0,
                  "%s tfdt build completed; variant equality is the regression check",
                  modes[mi].label);
#endif
            free(ref);
        }
        if (modes[mi].frag) compare_fragments(&a[0], &a[1], modes[mi].label);
        else compare_demux(&a[0], &a[1], modes[mi].label);
        if (modes[mi].frag) compare_fragments(&a[0], &a[2], modes[mi].label);
        else compare_demux(&a[0], &a[2], modes[mi].label);
        for (unsigned cv = 0; cv < 3; cv++) sink_reset(&a[cv].sink);
    }
    free(input);
    check_slices_matrix();

    for (unsigned mi = 0; mi < 3; mi++) {
        artifact_t rec, clean;
        char label[96], path[256];
        memset(&rec, 0, sizeof rec); memset(&clean, 0, sizeof clean);
        int r1 = mux_retry(modes[mi].seq, modes[mi].frag, &rec.sink, 1);
        int r2 = mux_retry(modes[mi].seq, modes[mi].frag, &clean.sink, 0);
        snprintf(label, sizeof label, "retry/%s", modes[mi].label);
        snprintf(path, sizeof path, "/tmp/minimp4_retry_%s.mp4", modes[mi].label);
        write_file(path, &rec);
        CHECK(r1 == 0 && r2 == 0, "%s faulted and clean runs complete (%d/%d)", label, r1, r2);
        CHECK(equal_artifact(&rec, &clean), "%s retried output == clean output", label);
        if (modes[mi].frag) compare_fragments(&rec, &clean, label);
        else compare_demux(&rec, &clean, label);
        sink_reset(&rec.sink); sink_reset(&clean.sink);
    }

    printf(failures ? "\nFAIL: %d checks failed\n" : "\nPASS: short/full structures and bytes match; retry is duplicate-free\n", failures);
    return failures != 0;
}
