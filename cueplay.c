/*
 * cueplay - minimal BIN/CUE disc image reader
 *
 * Features:
 *   - Custom CUE sheet parser (no libcue dependency)
 *   - Audio track playback via miniaudio
 *   - ISO 9660 directory listing for data tracks
 *
 * Build: make
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <signal.h>
#include <ctype.h>

#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"

/* ── Constants ──────────────────────────────────────────────────────── */

#define SECTOR_SIZE     2352
#define DATA_OFFSET     16      /* sync(12) + header(4) */
#define DATA_PAYLOAD    2048    /* user data per Mode1 sector */
#define MAX_TRACKS      99
#define MAX_PATH_LEN    1024
#define ISO_PVD_SECTOR  16      /* Primary Volume Descriptor */
#define MAX_DIR_ENTRIES 512

/* ── CUE sheet types ────────────────────────────────────────────────── */

typedef enum { TRACK_MODE1, TRACK_AUDIO } track_mode_t;

typedef struct {
    int          number;
    track_mode_t mode;
    uint32_t     start_lba;   /* from INDEX 01 */
} cue_track_t;

typedef struct {
    char        bin_path[MAX_PATH_LEN];
    cue_track_t tracks[MAX_TRACKS];
    int         num_tracks;
    uint32_t    total_sectors; /* derived from BIN file size */
} cue_sheet_t;

/* ── Globals for signal handling ────────────────────────────────────── */

static volatile sig_atomic_t g_quit = 0;

static void sigint_handler(int sig)
{
    (void)sig;
    g_quit = 1;
}

/* ── Helpers ────────────────────────────────────────────────────────── */

static uint64_t bin_offset(uint32_t lba)
{
    return (uint64_t)lba * SECTOR_SIZE;
}

/* MSF (mm:ss:ff) to LBA */
static uint32_t msf_to_lba(int m, int s, int f)
{
    return (uint32_t)((m * 60 + s) * 75 + f);
}

static void lba_to_msf(uint32_t lba, int *m, int *s, int *f)
{
    *f = (int)(lba % 75);
    lba /= 75;
    *s = (int)(lba % 60);
    *m = (int)(lba / 60);
}

/* Strip leading/trailing whitespace in-place, return pointer into buf */
static char *strip(char *buf)
{
    while (*buf && isspace((unsigned char)*buf)) buf++;
    char *end = buf + strlen(buf);
    while (end > buf && isspace((unsigned char)end[-1])) *--end = '\0';
    return buf;
}

/* Read a little-endian uint32 from a byte buffer */
static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0]
         | (uint32_t)p[1] << 8
         | (uint32_t)p[2] << 16
         | (uint32_t)p[3] << 24;
}

/* ── CUE sheet parser ──────────────────────────────────────────────── */

/*
 * Parses a minimal CUE sheet. Supports:
 *   FILE "name" BINARY
 *   TRACK nn MODE1/2352
 *   TRACK nn AUDIO
 *   INDEX 01 mm:ss:ff
 *
 * Only INDEX 01 is used (start of track data).
 */
static int cue_parse(const char *cue_path, cue_sheet_t *sheet)
{
    FILE *fp = fopen(cue_path, "r");
    if (!fp) {
        fprintf(stderr, "error: cannot open CUE file: %s\n", cue_path);
        return -1;
    }

    memset(sheet, 0, sizeof(*sheet));

    /* Derive the directory prefix from the CUE path */
    char dir[MAX_PATH_LEN] = "";
    const char *last_sep = strrchr(cue_path, '/');
#ifdef _WIN32
    const char *last_bsep = strrchr(cue_path, '\\');
    if (last_bsep && (!last_sep || last_bsep > last_sep))
        last_sep = last_bsep;
#endif
    if (last_sep) {
        size_t dlen = (size_t)(last_sep - cue_path + 1);
        if (dlen >= sizeof(dir)) dlen = sizeof(dir) - 1;
        memcpy(dir, cue_path, dlen);
        dir[dlen] = '\0';
    }

    char line[512];
    int cur_track = -1;

    while (fgets(line, sizeof(line), fp)) {
        char *p = strip(line);
        if (*p == '\0') continue;

        if (strncasecmp(p, "FILE", 4) == 0 && isspace((unsigned char)p[4])) {
            /* FILE "filename" BINARY */
            char *q = strchr(p, '"');
            if (q) {
                q++;
                char *e = strchr(q, '"');
                if (e) {
                    *e = '\0';
                    snprintf(sheet->bin_path, sizeof(sheet->bin_path),
                             "%s%s", dir, q);
                }
            } else {
                /* FILE without quotes: take second token */
                char *tok = p + 5;
                while (*tok && isspace((unsigned char)*tok)) tok++;
                char *end = tok;
                while (*end && !isspace((unsigned char)*end)) end++;
                *end = '\0';
                snprintf(sheet->bin_path, sizeof(sheet->bin_path),
                         "%s%s", dir, tok);
            }
        } else if (strncasecmp(p, "TRACK", 5) == 0 && isspace((unsigned char)p[5])) {
            /* TRACK nn MODE1/2352 | AUDIO */
            int tnum = 0;
            char mode_str[32] = "";
            if (sscanf(p + 6, "%d %31s", &tnum, mode_str) == 2) {
                if (sheet->num_tracks >= MAX_TRACKS) {
                    fprintf(stderr, "error: too many tracks\n");
                    fclose(fp);
                    return -1;
                }
                cur_track = sheet->num_tracks;
                sheet->tracks[cur_track].number = tnum;
                if (strncasecmp(mode_str, "MODE", 4) == 0)
                    sheet->tracks[cur_track].mode = TRACK_MODE1;
                else
                    sheet->tracks[cur_track].mode = TRACK_AUDIO;
                sheet->num_tracks++;
            }
        } else if (strncasecmp(p, "INDEX", 5) == 0 && isspace((unsigned char)p[5])) {
            /* INDEX nn mm:ss:ff — we only care about INDEX 01 */
            int idx = 0, mm = 0, ss = 0, ff = 0;
            if (sscanf(p + 6, "%d %d:%d:%d", &idx, &mm, &ss, &ff) == 4) {
                if (idx == 1 && cur_track >= 0) {
                    sheet->tracks[cur_track].start_lba = msf_to_lba(mm, ss, ff);
                }
            }
        }
        /* REM, PREGAP, POSTGAP, etc. are silently ignored */
    }

    fclose(fp);

    if (sheet->bin_path[0] == '\0') {
        fprintf(stderr, "error: no FILE directive found in CUE sheet\n");
        return -1;
    }
    if (sheet->num_tracks == 0) {
        fprintf(stderr, "error: no tracks found in CUE sheet\n");
        return -1;
    }

    /* Determine total sectors from BIN file size */
    FILE *bin = fopen(sheet->bin_path, "rb");
    if (!bin) {
        fprintf(stderr, "error: cannot open BIN file: %s\n", sheet->bin_path);
        return -1;
    }
    fseek(bin, 0, SEEK_END);
    long sz = ftell(bin);
    fclose(bin);
    if (sz <= 0) {
        fprintf(stderr, "error: BIN file is empty\n");
        return -1;
    }
    sheet->total_sectors = (uint32_t)(sz / SECTOR_SIZE);

    return 0;
}

/* Get the end LBA for a track (start of next track, or total_sectors) */
static uint32_t track_end_lba(const cue_sheet_t *sheet, int idx)
{
    if (idx + 1 < sheet->num_tracks)
        return sheet->tracks[idx + 1].start_lba;
    return sheet->total_sectors;
}

/* ── Track listing ──────────────────────────────────────────────────── */

static void list_tracks(const cue_sheet_t *sheet)
{
    for (int i = 0; i < sheet->num_tracks; i++) {
        const cue_track_t *t = &sheet->tracks[i];
        uint32_t end = track_end_lba(sheet, i);
        int sm, ss, sf, em, es, ef;
        lba_to_msf(t->start_lba, &sm, &ss, &sf);
        lba_to_msf(end, &em, &es, &ef);

        printf("Track %02d [%-5s] %02d:%02d:%02d - %02d:%02d:%02d\n",
               t->number,
               t->mode == TRACK_AUDIO ? "AUDIO" : "DATA",
               sm, ss, sf, em, es, ef);
    }
}

/* ── ISO 9660 directory walker ──────────────────────────────────────── */

/*
 * Read a single 2048-byte logical sector from a data track in the BIN.
 * `track_lba` is the absolute LBA where the track starts.
 * `sector` is the logical sector number relative to the track.
 */
static int iso_read_sector(FILE *bin, uint32_t track_lba, uint32_t sector,
                           uint8_t *buf)
{
    uint64_t off = bin_offset(track_lba + sector) + DATA_OFFSET;
    if (fseek(bin, (long)off, SEEK_SET) != 0) return -1;
    if (fread(buf, 1, DATA_PAYLOAD, bin) != DATA_PAYLOAD) return -1;
    return 0;
}

/* A collected directory entry for tree-style output */
typedef struct {
    char     name[256];
    uint32_t extent;
    uint32_t size;
    int      is_dir;
} dir_entry_t;

static void iso_print_dir(FILE *bin, uint32_t track_lba,
                           uint32_t dir_lba, uint32_t dir_size,
                           const char *prefix)
{
    uint8_t sector_buf[DATA_PAYLOAD];
    uint32_t bytes_read = 0;
    uint32_t cur_sector = dir_lba;

    /* First pass: collect entries */
    dir_entry_t entries[MAX_DIR_ENTRIES];
    int num_entries = 0;

    while (bytes_read < dir_size) {
        if (iso_read_sector(bin, track_lba, cur_sector, sector_buf) != 0) {
            fprintf(stderr, "error: failed to read ISO sector %u\n", cur_sector);
            return;
        }

        uint32_t pos = 0;
        while (pos < DATA_PAYLOAD && bytes_read < dir_size) {
            uint8_t rec_len = sector_buf[pos];
            if (rec_len == 0) {
                bytes_read += DATA_PAYLOAD - pos;
                break;
            }

            uint8_t name_len = sector_buf[pos + 32];
            uint8_t flags    = sector_buf[pos + 25];
            uint32_t extent  = read_le32(&sector_buf[pos + 2]);
            uint32_t size    = read_le32(&sector_buf[pos + 10]);

            /* Skip . and .. entries */
            int is_dot    = (name_len == 1 && sector_buf[pos + 33] == 0x00);
            int is_dotdot = (name_len == 1 && sector_buf[pos + 33] == 0x01);

            if (!is_dot && !is_dotdot && name_len > 0
                && num_entries < MAX_DIR_ENTRIES) {
                dir_entry_t *e = &entries[num_entries];
                memcpy(e->name, &sector_buf[pos + 33], name_len);
                e->name[name_len] = '\0';

                /* Strip version number (;1) */
                char *semi = strchr(e->name, ';');
                if (semi) *semi = '\0';
                /* Strip trailing dot */
                size_t nlen = strlen(e->name);
                if (nlen > 0 && e->name[nlen - 1] == '.')
                    e->name[nlen - 1] = '\0';

                e->extent = extent;
                e->size   = size;
                e->is_dir = (flags & 0x02) != 0;
                num_entries++;
            }

            pos += rec_len;
            bytes_read += rec_len;
        }

        cur_sector++;
    }

    /* Second pass: print with tree connectors */
    for (int i = 0; i < num_entries; i++) {
        const dir_entry_t *e = &entries[i];
        int is_last = (i == num_entries - 1);
        const char *connector = is_last ? "\xe2\x94\x94\xe2\x94\x80\xe2\x94\x80 "   /* └── */
                                        : "\xe2\x94\x9c\xe2\x94\x80\xe2\x94\x80 ";  /* ├── */

        if (e->is_dir) {
            printf("%s%s%s/\n", prefix, connector, e->name);
            /* Build child prefix */
            char child_prefix[MAX_PATH_LEN];
            const char *ext = is_last ? "    "
                                      : "\xe2\x94\x82   ";  /* │    */
            snprintf(child_prefix, sizeof(child_prefix), "%s%s", prefix, ext);
            iso_print_dir(bin, track_lba, e->extent, e->size, child_prefix);
        } else {
            printf("%s%s%s  (%u bytes)\n", prefix, connector, e->name, e->size);
        }
    }
}

static int iso_list(const char *bin_path, uint32_t track_lba)
{
    FILE *bin = fopen(bin_path, "rb");
    if (!bin) {
        fprintf(stderr, "error: cannot open BIN file: %s\n", bin_path);
        return -1;
    }

    /* Read Primary Volume Descriptor at sector 16 */
    uint8_t pvd[DATA_PAYLOAD];
    if (iso_read_sector(bin, track_lba, ISO_PVD_SECTOR, pvd) != 0) {
        fprintf(stderr, "error: failed to read PVD\n");
        fclose(bin);
        return -1;
    }

    /* Verify PVD signature */
    if (pvd[0] != 0x01 || memcmp(&pvd[1], "CD001", 5) != 0) {
        fprintf(stderr, "error: not a valid ISO 9660 image (bad PVD signature)\n");
        fclose(bin);
        return -1;
    }

    /* Root directory record is at offset 156, 34 bytes */
    uint32_t root_extent = read_le32(&pvd[156 + 2]);
    uint32_t root_size   = read_le32(&pvd[156 + 10]);

    printf("/\n");
    iso_print_dir(bin, track_lba, root_extent, root_size, "");

    fclose(bin);
    return 0;
}

/* ── Audio playback ─────────────────────────────────────────────────── */

typedef struct {
    FILE     *bin;
    uint64_t  start_byte;
    uint64_t  end_byte;
    uint64_t  cur_byte;
} audio_ctx_t;

static void audio_callback(ma_device *device, void *output,
                            const void *input, ma_uint32 frame_count)
{
    (void)input;
    audio_ctx_t *ctx = (audio_ctx_t *)device->pUserData;

    uint32_t bytes_wanted = frame_count * 4; /* 16-bit stereo = 4 bytes/frame */

    if (ctx->cur_byte >= ctx->end_byte) {
        memset(output, 0, bytes_wanted);
        return;
    }

    uint8_t *out = (uint8_t *)output;
    uint32_t total_written = 0;

    /* Audio sectors are 2352 bytes of raw PCM — read contiguously */
    uint64_t avail = ctx->end_byte - ctx->cur_byte;
    uint64_t to_read = bytes_wanted;
    if (to_read > avail) to_read = avail;

    if (fseek(ctx->bin, (long)ctx->cur_byte, SEEK_SET) != 0) {
        memset(output, 0, bytes_wanted);
        return;
    }
    size_t got = fread(out, 1, (size_t)to_read, ctx->bin);
    total_written = (uint32_t)got;
    ctx->cur_byte += got;

    /* Silence any remainder */
    if (total_written < bytes_wanted)
        memset(out + total_written, 0, bytes_wanted - total_written);
}

static int audio_play(const cue_sheet_t *sheet, int track_idx)
{
    const cue_track_t *t = &sheet->tracks[track_idx];
    uint32_t end_lba = track_end_lba(sheet, track_idx);
    uint32_t num_sectors = end_lba - t->start_lba;

    /* Duration in seconds (75 sectors per second for CD audio) */
    double duration = (double)num_sectors / 75.0;
    int dm = (int)(duration / 60.0);
    int ds = (int)(duration) % 60;

    int sm, ss, sf, em, es, ef;
    lba_to_msf(t->start_lba, &sm, &ss, &sf);
    lba_to_msf(end_lba, &em, &es, &ef);

    printf("Track %02d [AUDIO] %02d:%02d:%02d - %02d:%02d:%02d  (%d:%02d)\n",
           t->number, sm, ss, sf, em, es, ef, dm, ds);

    FILE *bin = fopen(sheet->bin_path, "rb");
    if (!bin) {
        fprintf(stderr, "error: cannot open BIN file: %s\n", sheet->bin_path);
        return -1;
    }

    audio_ctx_t ctx;
    ctx.bin        = bin;
    ctx.start_byte = bin_offset(t->start_lba);
    ctx.end_byte   = bin_offset(end_lba);
    ctx.cur_byte   = ctx.start_byte;

    ma_device_config config = ma_device_config_init(ma_device_type_playback);
    config.playback.format   = ma_format_s16;
    config.playback.channels = 2;
    config.sampleRate        = 44100;
    config.dataCallback      = audio_callback;
    config.pUserData         = &ctx;

    ma_device device;
    if (ma_device_init(NULL, &config, &device) != MA_SUCCESS) {
        fprintf(stderr, "error: failed to initialize audio device\n");
        fclose(bin);
        return -1;
    }

    signal(SIGINT, sigint_handler);

    printf("Playing... (Ctrl+C to stop)\n");
    fflush(stdout);

    if (ma_device_start(&device) != MA_SUCCESS) {
        fprintf(stderr, "error: failed to start audio device\n");
        ma_device_uninit(&device);
        fclose(bin);
        return -1;
    }

    while (!g_quit && ctx.cur_byte < ctx.end_byte) {
        ma_sleep(100);
    }

    ma_device_uninit(&device);
    fclose(bin);

    if (g_quit)
        printf("\nStopped.\n");
    else
        printf("Done.\n");

    return 0;
}

/* ── Usage ──────────────────────────────────────────────────────────── */

static void usage(const char *progname)
{
    fprintf(stderr,
        "Usage: %s <file.cue> [track]\n"
        "\n"
        "  No track number:  list all tracks\n"
        "  With track number:\n"
        "    AUDIO track  →  play audio via speakers\n"
        "    DATA  track  →  list ISO 9660 filesystem\n",
        progname);
}

/* ── Main ───────────────────────────────────────────────────────────── */

int main(int argc, char *argv[])
{
    if (argc < 2 || strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0) {
        usage(argv[0]);
        return argc < 2 ? 1 : 0;
    }

    const char *cue_path = argv[1];
    cue_sheet_t sheet;

    if (cue_parse(cue_path, &sheet) != 0)
        return 1;

    if (argc == 2) {
        list_tracks(&sheet);
        return 0;
    }

    /* Track number specified */
    int track_num = atoi(argv[2]);
    int track_idx = -1;

    for (int i = 0; i < sheet.num_tracks; i++) {
        if (sheet.tracks[i].number == track_num) {
            track_idx = i;
            break;
        }
    }

    if (track_idx < 0) {
        fprintf(stderr, "error: track %d not found\n", track_num);
        return 1;
    }

    if (sheet.tracks[track_idx].mode == TRACK_AUDIO) {
        return audio_play(&sheet, track_idx);
    } else {
        return iso_list(sheet.bin_path, sheet.tracks[track_idx].start_lba);
    }
}
