#ifndef YM_SERVICES_YM_UNCENSORED_H
#define YM_SERVICES_YM_UNCENSORED_H

#include <stddef.h>
#include "app/track.h"
#include "services/ym_api_types.h"
#include "services/download_settings.h"

/* Lifecycle:
 * - ym_uncensored_init(): call on startup after fs_init() (loads config/lyudskoe.cfg
 *   and indexes cached or bundled assets/uncensored_db.tsv into a compact RAM table).
 * - ym_uncensored_maybe_start_sync(): safe to call periodically once network is ready;
 *   spawns a single low-priority background refresh if cache is older than 6 hours.
 * - ym_uncensored_shutdown(): cooperative stop & cleanup on app exit. */
void ym_uncensored_init(void);
void ym_uncensored_shutdown(void);
void ym_uncensored_maybe_start_sync(void);

/* Settings persisted in config/lyudskoe.cfg:
 *   uncensored=1
 *   api_url=http://192.168.1.73:8765   (optional; empty = autonomous PSP mode) */
int  ym_uncensored_enabled(void);
void ym_uncensored_set_enabled(int enabled);
int  ym_uncensored_has_api_server(void);
int  ym_uncensored_catalog_count(void);
int  ym_uncensored_browsable_count(void);

/* Fast in-RAM O(log N) lookup (microseconds, zero disk I/O). */
int  ym_uncensored_has_track(const char *track_id);

/* Copy a contiguous page of track IDs from the in-RAM uncensored catalog.
 * Returns number of TrackRefs written (0..max_count). */
int  ym_uncensored_copy_page(int offset, TrackRef *out_refs, int max_count);

/* Copy up to max_count randomly sampled unique track IDs from the catalog. */
int  ym_uncensored_copy_random(TrackRef *out_refs, int max_count, unsigned int seed);

/* Reads prioritized mirror URLs for track_id from the active catalog TSV.
 * Mirrors are ordered: FLAC > jsDelivr/GitHub FkCensorData > FckCensorData > other.
 * Synthesizes cdn.jsdelivr.net fallback for raw.githubusercontent.com entries.
 * Returns count of URLs placed in out_urls[0..max_urls-1]. */
int  ym_uncensored_get_mirrors(const char *track_id,
                               char out_urls[][1024],
                               int max_urls);

/* Optional remote lyudskoe-api mode (when api_url is configured in config/lyudskoe.cfg).
 * Calls <api_url>/v1/track/<track_id>/stream?quality=<q>&uncensored=<0|1>
 * Returns YM_OK on success, YM_ERR_NOT_FOUND when api_url is unset or track missing. */
YmStatus ym_uncensored_resolve_api(const char *track_id,
                                   const char *oauth_token,
                                   DownloadSettings settings,
                                   YmDownloadVariant *out);

#endif /* YM_SERVICES_YM_UNCENSORED_H */
