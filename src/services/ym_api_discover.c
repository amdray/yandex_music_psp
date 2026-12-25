/* Yandex Music Discover / Landing / Chart / New Releases / Editorial Playlists / Rotor Dashboard API. */
#include "services/ym_api_discover.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cjson/cJSON.h>

#include "core/json.h"
#include "core/logger.h"
#include "services/net_http.h"
#include "services/track_meta_store.h"
#include "services/ym_api_track_parse.h"

static void disc_copy_str(const cJSON *node, char *dst, size_t dst_size)
{
    if (!dst || dst_size == 0) return;
    dst[0] = '\0';
    if (cJSON_IsString(node) && node->valuestring) {
        snprintf(dst, dst_size, "%s", node->valuestring);
    }
}

static int disc_int(const cJSON *node, int fallback)
{
    if (cJSON_IsNumber(node)) return node->valueint;
    if (cJSON_IsString(node) && node->valuestring) return atoi(node->valuestring);
    return fallback;
}

static void disc_strip_https(char *uri)
{
    if (!uri) return;
    if (strncmp(uri, "https://", 8) == 0) {
        memmove(uri, uri + 8, strlen(uri + 8) + 1);
    } else if (strncmp(uri, "http://", 7) == 0) {
        memmove(uri, uri + 7, strlen(uri + 7) + 1);
    }
}

static void disc_parse_playlist_obj(const cJSON *obj, PlaylistEntry *out)
{
    const cJSON *cover;
    const cJSON *items_uri;
    const cJSON *owner;

    memset(out, 0, sizeof(*out));
    if (!cJSON_IsObject(obj)) return;

    disc_copy_str(cJSON_GetObjectItemCaseSensitive(obj, "title"),
                  out->title, sizeof(out->title));
    out->track_count = disc_int(cJSON_GetObjectItemCaseSensitive(obj, "trackCount"), -1);
    out->playlist_id = disc_int(cJSON_GetObjectItemCaseSensitive(obj, "kind"), 0);
    out->owner_uid = disc_int(cJSON_GetObjectItemCaseSensitive(obj, "uid"), 0);
    out->revision = disc_int(cJSON_GetObjectItemCaseSensitive(obj, "revision"), 0);
    disc_copy_str(cJSON_GetObjectItemCaseSensitive(obj, "playlistUuid"),
                  out->uuid, sizeof(out->uuid));

    /* Cover: cover.uri, cover.itemsUri[0], or ogImage */
    cover = cJSON_GetObjectItemCaseSensitive(obj, "cover");
    if (cJSON_IsObject(cover)) {
        disc_copy_str(cJSON_GetObjectItemCaseSensitive(cover, "uri"),
                      out->cover_uri, sizeof(out->cover_uri));
        if (!out->cover_uri[0]) {
            items_uri = cJSON_GetObjectItemCaseSensitive(cover, "itemsUri");
            if (cJSON_IsArray(items_uri) && cJSON_GetArraySize(items_uri) > 0) {
                disc_copy_str(cJSON_GetArrayItem(items_uri, 0),
                              out->cover_uri, sizeof(out->cover_uri));
            }
        }
    }
    if (!out->cover_uri[0]) {
        disc_copy_str(cJSON_GetObjectItemCaseSensitive(obj, "ogImage"),
                      out->cover_uri, sizeof(out->cover_uri));
    }
    disc_strip_https(out->cover_uri);

    owner = cJSON_GetObjectItemCaseSensitive(obj, "owner");
    if (cJSON_IsObject(owner)) {
        if (out->owner_uid == 0) {
            out->owner_uid = disc_int(cJSON_GetObjectItemCaseSensitive(owner, "uid"), 0);
        }
        disc_copy_str(cJSON_GetObjectItemCaseSensitive(owner, "name"),
                      out->owner_name, sizeof(out->owner_name));
    }
    if (!out->owner_name[0]) {
        disc_copy_str(cJSON_GetObjectItemCaseSensitive(obj, "description"),
                      out->owner_name, sizeof(out->owner_name));
    }
    if (!out->uuid[0] && out->owner_uid != 0 && out->playlist_id != 0) {
        snprintf(out->uuid, sizeof(out->uuid), "%d:%d",
                 out->owner_uid, out->playlist_id);
    }
}

static void disc_parse_album_obj(const cJSON *obj, ArtistAlbumEntry *out)
{
    const cJSON *artists;
    const cJSON *first_artist;

    memset(out, 0, sizeof(*out));
    if (!cJSON_IsObject(obj)) return;

    out->album_id = disc_int(cJSON_GetObjectItemCaseSensitive(obj, "id"), 0);
    disc_copy_str(cJSON_GetObjectItemCaseSensitive(obj, "title"),
                  out->title, sizeof(out->title));
    out->year = disc_int(cJSON_GetObjectItemCaseSensitive(obj, "year"), 0);
    out->track_count = disc_int(cJSON_GetObjectItemCaseSensitive(obj, "trackCount"), 0);
    disc_copy_str(cJSON_GetObjectItemCaseSensitive(obj, "coverUri"),
                  out->cover_uri, sizeof(out->cover_uri));
    if (!out->cover_uri[0]) {
        disc_copy_str(cJSON_GetObjectItemCaseSensitive(obj, "ogImage"),
                      out->cover_uri, sizeof(out->cover_uri));
    }
    disc_strip_https(out->cover_uri);

    /* Store primary artist name inside version slot so UI can show Artist · Year. */
    artists = cJSON_GetObjectItemCaseSensitive(obj, "artists");
    if (cJSON_IsArray(artists) && cJSON_GetArraySize(artists) > 0) {
        first_artist = cJSON_GetArrayItem(artists, 0);
        if (cJSON_IsObject(first_artist)) {
            disc_copy_str(cJSON_GetObjectItemCaseSensitive(first_artist, "name"),
                          out->version, sizeof(out->version));
        }
    }
}

static int disc_get_json(YmApiContext *ctx, const char *url, cJSON **out_root)
{
    NetHttpResponse resp;
    int rc;

    if (!ctx || !ctx->oauth_token || !url || !out_root) return -1;
    *out_root = NULL;
    memset(&resp, 0, sizeof(resp));
    rc = http_request(&(HttpRequest){
        .method = HTTP_GET,
        .url = url,
        .token = ctx->oauth_token,
        .initial_buffer = HTTP_TLS_BUFFER_MEDIUM,
    }, &resp);
    if (rc != 0 || resp.status_code != 200 || !resp.body || resp.body_size <= 0) {
        logLine("ym_discover: GET failed rc=%d status=%d url=%.64s\n",
                rc, resp.status_code, url);
        net_http_response_free(&resp);
        return -1;
    }
    *out_root = ym_json_parse_len(resp.body, (size_t)resp.body_size, NULL);
    net_http_response_free(&resp);
    return *out_root ? 0 : -1;
}

static int disc_post_form_json(YmApiContext *ctx, const char *url,
                               const char *body, cJSON **out_root)
{
    NetHttpResponse resp;
    int rc;

    if (!ctx || !ctx->oauth_token || !url || !body || !out_root) return -1;
    *out_root = NULL;
    memset(&resp, 0, sizeof(resp));
    rc = http_request(&(HttpRequest){
        .method = HTTP_POST,
        .url = url,
        .token = ctx->oauth_token,
        .content_type = "application/x-www-form-urlencoded",
        .payload = body,
        .payload_size = -1,
        .initial_buffer = HTTP_TLS_BUFFER_MEDIUM,
    }, &resp);
    if (rc != 0 || resp.status_code != 200 || !resp.body || resp.body_size <= 0) {
        logLine("ym_discover: POST failed rc=%d status=%d url=%.64s\n",
                rc, resp.status_code, url);
        net_http_response_free(&resp);
        return -1;
    }
    *out_root = ym_json_parse_len(resp.body, (size_t)resp.body_size, NULL);
    net_http_response_free(&resp);
    return *out_root ? 0 : -1;
}

int ym_api_discover_landing(YmApiContext *ctx,
                            PlaylistEntry *out_personal, int max_personal, int *out_personal_n,
                            ArtistAlbumEntry *out_releases, int max_releases, int *out_releases_n,
                            PlaylistEntry *out_playlists, int max_playlists, int *out_playlists_n)
{
    cJSON *root = NULL;
    cJSON *res;
    cJSON *blocks;
    int bcount, bi;
    int pn = 0, rn = 0, pln = 0;

    if (out_personal_n) *out_personal_n = 0;
    if (out_releases_n) *out_releases_n = 0;
    if (out_playlists_n) *out_playlists_n = 0;

    if (disc_get_json(ctx,
                      "https://api.music.yandex.net/landing3"
                      "?blocks=personalplaylists,new-releases,new-playlists",
                      &root) != 0) {
        return -1;
    }

    res = cJSON_GetObjectItemCaseSensitive(root, "result");
    blocks = cJSON_IsObject(res) ? cJSON_GetObjectItemCaseSensitive(res, "blocks") : NULL;
    if (!cJSON_IsArray(blocks)) {
        cJSON_Delete(root);
        return -1;
    }

    bcount = cJSON_GetArraySize(blocks);
    for (bi = 0; bi < bcount; bi++) {
        cJSON *blk = cJSON_GetArrayItem(blocks, bi);
        cJSON *btype = cJSON_IsObject(blk) ? cJSON_GetObjectItemCaseSensitive(blk, "type") : NULL;
        cJSON *ents = cJSON_IsObject(blk) ? cJSON_GetObjectItemCaseSensitive(blk, "entities") : NULL;
        int ecount, ei;
        if (!cJSON_IsString(btype) || !btype->valuestring || !cJSON_IsArray(ents)) continue;
        ecount = cJSON_GetArraySize(ents);

        if (strcmp(btype->valuestring, "personal-playlists") == 0 && out_personal) {
            for (ei = 0; ei < ecount && pn < max_personal; ei++) {
                cJSON *ent = cJSON_GetArrayItem(ents, ei);
                cJSON *d1 = cJSON_IsObject(ent) ? cJSON_GetObjectItemCaseSensitive(ent, "data") : NULL;
                cJSON *d2 = cJSON_IsObject(d1) ? cJSON_GetObjectItemCaseSensitive(d1, "data") : NULL;
                const cJSON *pl_obj = cJSON_IsObject(d2) ? d2 : d1;
                PlaylistEntry pe;
                disc_parse_playlist_obj(pl_obj, &pe);
                if (pe.title[0] && pe.playlist_id > 0) {
                    out_personal[pn++] = pe;
                }
            }
        } else if (strcmp(btype->valuestring, "new-releases") == 0 && out_releases) {
            for (ei = 0; ei < ecount && rn < max_releases; ei++) {
                cJSON *ent = cJSON_GetArrayItem(ents, ei);
                cJSON *d1 = cJSON_IsObject(ent) ? cJSON_GetObjectItemCaseSensitive(ent, "data") : NULL;
                ArtistAlbumEntry ae;
                disc_parse_album_obj(d1, &ae);
                if (ae.album_id > 0 && ae.title[0]) {
                    out_releases[rn++] = ae;
                }
            }
        } else if (strcmp(btype->valuestring, "new-playlists") == 0 && out_playlists) {
            for (ei = 0; ei < ecount && pln < max_playlists; ei++) {
                cJSON *ent = cJSON_GetArrayItem(ents, ei);
                cJSON *d1 = cJSON_IsObject(ent) ? cJSON_GetObjectItemCaseSensitive(ent, "data") : NULL;
                PlaylistEntry pe;
                disc_parse_playlist_obj(d1, &pe);
                if (pe.title[0] && pe.playlist_id > 0) {
                    out_playlists[pln++] = pe;
                }
            }
        }
    }

    cJSON_Delete(root);
    if (out_personal_n) *out_personal_n = pn;
    if (out_releases_n) *out_releases_n = rn;
    if (out_playlists_n) *out_playlists_n = pln;
    logLine("ym_discover: landing personal=%d releases=%d playlists=%d\n", pn, rn, pln);
    return 0;
}

int ym_api_discover_chart(YmApiContext *ctx,
                          TrackEntry *out_tracks,
                          int *out_positions,
                          int max_tracks)
{
    cJSON *root = NULL;
    cJSON *res;
    cJSON *chart;
    cJSON *tracks;
    int tcount, ti;
    int out_n = 0;

    if (!out_tracks || max_tracks <= 0) return -1;
    if (disc_get_json(ctx, "https://api.music.yandex.net/landing3/chart", &root) != 0) {
        return -1;
    }

    res = cJSON_GetObjectItemCaseSensitive(root, "result");
    chart = cJSON_IsObject(res) ? cJSON_GetObjectItemCaseSensitive(res, "chart") : NULL;
    tracks = cJSON_IsObject(chart) ? cJSON_GetObjectItemCaseSensitive(chart, "tracks") : NULL;
    if (!cJSON_IsArray(tracks)) {
        cJSON_Delete(root);
        return -1;
    }

    tcount = cJSON_GetArraySize(tracks);
    for (ti = 0; ti < tcount && out_n < max_tracks; ti++) {
        cJSON *item = cJSON_GetArrayItem(tracks, ti);
        cJSON *t_obj = cJSON_IsObject(item) ? cJSON_GetObjectItemCaseSensitive(item, "track") : NULL;
        cJSON *c_obj = cJSON_IsObject(item) ? cJSON_GetObjectItemCaseSensitive(item, "chart") : NULL;
        TrackEntry entry;
        if (!cJSON_IsObject(t_obj)) continue;
        if (ym_api_parse_track_from_object(t_obj, &entry) != YM_TRACK_PARSE_OK) continue;
        {
            TrackRef ref;
            memset(&ref, 0, sizeof(ref));
            snprintf(ref.id, sizeof(ref.id), "%s", entry.id);
            ref.album_id = entry.album_id;
            track_meta_store_put(&ref, &entry, 0);
        }
        out_tracks[out_n] = entry;
        if (out_positions) {
            int pos = cJSON_IsObject(c_obj)
                          ? disc_int(cJSON_GetObjectItemCaseSensitive(c_obj, "position"), out_n + 1)
                          : (out_n + 1);
            out_positions[out_n] = pos;
        }
        out_n++;
    }

    cJSON_Delete(root);
    logLine("ym_discover: chart tracks=%d\n", out_n);
    return out_n;
}

int ym_api_discover_new_releases(YmApiContext *ctx,
                                 ArtistAlbumEntry *out_albums,
                                 int max_albums)
{
    cJSON *root = NULL;
    cJSON *res;
    cJSON *ids;
    char body[1024];
    int used = 0;
    int id_count, i;
    int out_n = 0;

    if (!out_albums || max_albums <= 0) return -1;
    if (disc_get_json(ctx, "https://api.music.yandex.net/landing3/new-releases", &root) != 0) {
        return -1;
    }

    res = cJSON_GetObjectItemCaseSensitive(root, "result");
    ids = cJSON_IsObject(res) ? cJSON_GetObjectItemCaseSensitive(res, "newReleases") : NULL;
    if (!cJSON_IsArray(ids) || cJSON_GetArraySize(ids) == 0) {
        cJSON_Delete(root);
        return -1;
    }

    used = snprintf(body, sizeof(body), "album-ids=");
    id_count = cJSON_GetArraySize(ids);
    if (id_count > max_albums) id_count = max_albums;
    for (i = 0; i < id_count; i++) {
        int aid = disc_int(cJSON_GetArrayItem(ids, i), 0);
        if (aid <= 0) continue;
        if (used + 16 >= (int)sizeof(body)) break;
        used += snprintf(body + used, sizeof(body) - (size_t)used,
                         "%s%d", (used > 10) ? "," : "", aid);
    }
    cJSON_Delete(root);
    root = NULL;

    if (used <= 10) return -1;

    if (disc_post_form_json(ctx, "https://api.music.yandex.net/albums", body, &root) != 0) {
        return -1;
    }
    res = cJSON_GetObjectItemCaseSensitive(root, "result");
    if (cJSON_IsArray(res)) {
        int n = cJSON_GetArraySize(res);
        for (i = 0; i < n && out_n < max_albums; i++) {
            ArtistAlbumEntry ae;
            disc_parse_album_obj(cJSON_GetArrayItem(res, i), &ae);
            if (ae.album_id > 0 && ae.title[0]) {
                out_albums[out_n++] = ae;
            }
        }
    }
    cJSON_Delete(root);
    logLine("ym_discover: new_releases=%d\n", out_n);
    return out_n;
}

int ym_api_discover_new_playlists(YmApiContext *ctx,
                                  PlaylistEntry *out_playlists,
                                  int max_playlists)
{
    cJSON *root = NULL;
    cJSON *res;
    cJSON *items;
    char body[1024];
    int used = 0;
    int icount, i;
    int out_n = 0;

    if (!out_playlists || max_playlists <= 0) return -1;
    if (disc_get_json(ctx, "https://api.music.yandex.net/landing3/new-playlists", &root) != 0) {
        return -1;
    }

    res = cJSON_GetObjectItemCaseSensitive(root, "result");
    items = cJSON_IsObject(res) ? cJSON_GetObjectItemCaseSensitive(res, "newPlaylists") : NULL;
    if (!cJSON_IsArray(items) || cJSON_GetArraySize(items) == 0) {
        cJSON_Delete(root);
        return -1;
    }

    used = snprintf(body, sizeof(body), "playlistIds=");
    icount = cJSON_GetArraySize(items);
    if (icount > max_playlists) icount = max_playlists;
    for (i = 0; i < icount; i++) {
        cJSON *it = cJSON_GetArrayItem(items, i);
        int uid = cJSON_IsObject(it) ? disc_int(cJSON_GetObjectItemCaseSensitive(it, "uid"), 0) : 0;
        int kind = cJSON_IsObject(it) ? disc_int(cJSON_GetObjectItemCaseSensitive(it, "kind"), 0) : 0;
        if (uid <= 0 || kind <= 0) continue;
        if (used + 32 >= (int)sizeof(body)) break;
        used += snprintf(body + used, sizeof(body) - (size_t)used,
                         "%s%d:%d", (used > 12) ? "," : "", uid, kind);
    }
    cJSON_Delete(root);
    root = NULL;

    if (used <= 12) return -1;

    if (disc_post_form_json(ctx, "https://api.music.yandex.net/playlists/list", body, &root) != 0) {
        return -1;
    }
    res = cJSON_GetObjectItemCaseSensitive(root, "result");
    if (cJSON_IsArray(res)) {
        int n = cJSON_GetArraySize(res);
        for (i = 0; i < n && out_n < max_playlists; i++) {
            PlaylistEntry pe;
            disc_parse_playlist_obj(cJSON_GetArrayItem(res, i), &pe);
            if (pe.title[0] && pe.playlist_id > 0) {
                out_playlists[out_n++] = pe;
            }
        }
    }
    cJSON_Delete(root);
    logLine("ym_discover: new_playlists=%d\n", out_n);
    return out_n;
}

int ym_api_discover_stations(YmApiContext *ctx,
                             YmDiscoverStation *out_stations,
                             int max_stations)
{
    cJSON *root = NULL;
    cJSON *res;
    cJSON *arr;
    int n, i;
    int out_n = 0;

    if (!out_stations || max_stations <= 0) return -1;
    if (disc_get_json(ctx, "https://api.music.yandex.net/rotor/stations/dashboard", &root) != 0) {
        return -1;
    }

    res = cJSON_GetObjectItemCaseSensitive(root, "result");
    arr = cJSON_IsObject(res) ? cJSON_GetObjectItemCaseSensitive(res, "stations") : NULL;
    if (!cJSON_IsArray(arr)) {
        cJSON_Delete(root);
        return -1;
    }

    n = cJSON_GetArraySize(arr);
    for (i = 0; i < n && out_n < max_stations; i++) {
        cJSON *item = cJSON_GetArrayItem(arr, i);
        cJSON *st = cJSON_IsObject(item) ? cJSON_GetObjectItemCaseSensitive(item, "station") : NULL;
        cJSON *id_obj = cJSON_IsObject(st) ? cJSON_GetObjectItemCaseSensitive(st, "id") : NULL;
        cJSON *type_n = cJSON_IsObject(id_obj) ? cJSON_GetObjectItemCaseSensitive(id_obj, "type") : NULL;
        cJSON *tag_n = cJSON_IsObject(id_obj) ? cJSON_GetObjectItemCaseSensitive(id_obj, "tag") : NULL;
        cJSON *name_n = cJSON_IsObject(st) ? cJSON_GetObjectItemCaseSensitive(st, "name") : NULL;

        if (!cJSON_IsString(type_n) || !type_n->valuestring || !type_n->valuestring[0]) continue;
        if (!cJSON_IsString(tag_n) || !tag_n->valuestring || !tag_n->valuestring[0]) continue;
        if (!cJSON_IsString(name_n) || !name_n->valuestring || !name_n->valuestring[0]) continue;

        snprintf(out_stations[out_n].seed, sizeof(out_stations[out_n].seed),
                 "%s:%s", type_n->valuestring, tag_n->valuestring);
        snprintf(out_stations[out_n].name, sizeof(out_stations[out_n].name),
                 "%s", name_n->valuestring);
        out_n++;
    }

    cJSON_Delete(root);
    logLine("ym_discover: stations=%d\n", out_n);
    return out_n;
}
