#ifndef YM_SERVICES_YM_LYRICS_H
#define YM_SERVICES_YM_LYRICS_H

#include <stddef.h>
#include "app/track.h"

#define YM_LYRICS_MAX_LINES 256
#define YM_LYRICS_TEXT_POOL 20480

typedef enum YmLyricsStatus {
    YM_LYRICS_IDLE = 0,
    YM_LYRICS_LOADING,
    YM_LYRICS_READY,
    YM_LYRICS_NOT_FOUND,
    YM_LYRICS_ERROR
} YmLyricsStatus;

typedef struct YmLyricsLine {
    int time_ms;        /* >= 0 for synced LRC, -1 for plain text */
    unsigned short off; /* byte offset into text_pool */
    unsigned short len; /* byte length (UTF-8, excluding NUL) */
} YmLyricsLine;

typedef struct YmLyricsSnapshot {
    YmLyricsStatus status;
    char track_id[TRACK_ID_SIZE];
    char source[16]; /* "yandex", "lrclib", "cache" */
    int is_synced;
    int line_count;
    YmLyricsLine lines[YM_LYRICS_MAX_LINES];
    char text_pool[YM_LYRICS_TEXT_POOL];
} YmLyricsSnapshot;

/* Lifecycle: init after fs_init(); quiesce during ui_screens_shutdown(). */
void ym_lyrics_init(void);
int  ym_lyrics_quiesce(void);
void ym_lyrics_shutdown(void);

/* Persistent mode (config/lyrics.cfg):
 *   0 = off, 1 = on (toggle with X on Now Playing, default), 2 = always shown */
typedef enum YmLyricsMode {
    YM_LYRICS_MODE_OFF = 0,
    YM_LYRICS_MODE_ON,
    YM_LYRICS_MODE_ALWAYS,
    YM_LYRICS_MODE_COUNT
} YmLyricsMode;

int  ym_lyrics_enabled(void);
void ym_lyrics_set_enabled(int enabled);
int  ym_lyrics_get_mode(void);
void ym_lyrics_set_mode(int mode);
void ym_lyrics_cycle_mode(int dir);

/* Request async lyrics load for track (checks MS cache first, then Yandex/LRCLIB).
 * Safe to call repeatedly from UI update(); deduplicates by track_id. */
void ym_lyrics_request(const TrackEntry *track);

/* Cancel active fetch and clear in-RAM lyrics state. */
void ym_lyrics_clear(void);

/* Fast lock-protected status query (no copy). */
YmLyricsStatus ym_lyrics_get_status(const char *track_id, int *out_synced);

/* Copy full lyrics snapshot into caller-provided buffer (returns 1 if track_id matches). */
int ym_lyrics_get_snapshot(const char *track_id, YmLyricsSnapshot *out);

#endif /* YM_SERVICES_YM_LYRICS_H */
