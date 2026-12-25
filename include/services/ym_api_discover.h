#ifndef YM_SERVICES_YM_API_DISCOVER_H
#define YM_SERVICES_YM_API_DISCOVER_H

#include "app/artist.h"
#include "app/playlist.h"
#include "app/track.h"
#include "services/ym_api_types.h"

#define YM_DISCOVER_PERSONAL_MAX 12
#define YM_DISCOVER_CHART_MAX    100
#define YM_DISCOVER_RELEASES_MAX 32
#define YM_DISCOVER_PLAYLISTS_MAX 24
#define YM_DISCOVER_STATIONS_MAX 12

typedef struct YmDiscoverStation {
    char seed[64];
    char name[96];
} YmDiscoverStation;

/* Fetch personal playlists, preview new releases, and preview editorial playlists
 * from GET /landing3?blocks=personalplaylists,new-releases,new-playlists.
 * Any output pointer may be NULL. Returns 0 on success, -1 on failure. */
int ym_api_discover_landing(YmApiContext *ctx,
                            PlaylistEntry *out_personal, int max_personal, int *out_personal_n,
                            ArtistAlbumEntry *out_releases, int max_releases, int *out_releases_n,
                            PlaylistEntry *out_playlists, int max_playlists, int *out_playlists_n);

/* Fetch full Top-100 chart tracks from GET /landing3/chart.
 * Also publishes parsed tracks into track_meta_store for instant playback.
 * Returns count (0..max_tracks) or -1 on error. */
int ym_api_discover_chart(YmApiContext *ctx,
                          TrackEntry *out_tracks,
                          int *out_positions,
                          int max_tracks);

/* Fetch extended new releases (GET /landing3/new-releases + POST /albums).
 * Returns count (0..max_albums) or -1 on error. */
int ym_api_discover_new_releases(YmApiContext *ctx,
                                 ArtistAlbumEntry *out_albums,
                                 int max_albums);

/* Fetch extended editorial playlists (GET /landing3/new-playlists + POST /playlists/list).
 * Returns count (0..max_playlists) or -1 on error. */
int ym_api_discover_new_playlists(YmApiContext *ctx,
                                  PlaylistEntry *out_playlists,
                                  int max_playlists);

/* Fetch personalized Rotor stations from GET /rotor/stations/dashboard.
 * Returns count (0..max_stations) or -1 on error. */
int ym_api_discover_stations(YmApiContext *ctx,
                             YmDiscoverStation *out_stations,
                             int max_stations);

#endif /* YM_SERVICES_YM_API_DISCOVER_H */
