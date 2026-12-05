/* hd_pack.h - the HD art pack, downloaded from the pack repository's latest GitHub release.
 *
 * The release holds manifest.json (the parts: file, bytes, sha256, platform all|pc|mobile) and one stored
 * ZIP per part. hdpack_check reads the manifest on a worker thread and compares it with what the hdtex
 * folder already has (<dir>/.pack_state: "name sha256" per installed part); hdpack_download then fetches
 * the missing or changed parts (resumed after a broken connection), checks each one's SHA-256 and
 * extracts it into the folder. No network or no manifest: the game simply starts with what it has. */
#pragma once
#include <string>

enum HdPackPhase {
    HDP_IDLE,         /* nothing asked yet */
    HDP_CHECKING,     /* reading the manifest */
    HDP_CURRENT,      /* the folder has every part of the latest pack */
    HDP_OFFER,        /* parts to download: hdpack_need_bytes; hdpack_has_pack says if it's an update */
    HDP_DOWNLOADING,  /* hdpack_progress */
    HDP_DONE,         /* downloaded and extracted */
    HDP_FAILED,       /* the download failed (hdpack_error) */
    HDP_OFFLINE       /* no manifest (no network, no release): play with what is there */
};

/* the pack's release files. pack-v2 (v1.4 on): the maps in WebP pieces, which builds before v1.4 cannot read, so they keep
   the release marked latest (pack-v1, PNG) and this build asks for its own tag */
#define HDPACK_URL "https://github.com/TheOmega-hash/xmen2-hd-pack/releases/download/pack-v2/"

void hdpack_check(const std::string &dir);   /* starts the check (once); dir = the hdtex folder */
int hdpack_phase(void);                      /* HdPackPhase */
long long hdpack_need_bytes(void);           /* the parts to download, in bytes */
bool hdpack_has_pack(void);                  /* the folder already has art (the offer is an update) */
void hdpack_download(void);                  /* HDP_OFFER or HDP_FAILED -> HDP_DOWNLOADING */
void hdpack_cancel(void);                    /* stops after the current read; the parts done stay */
float hdpack_progress(void);                 /* 0..1 of hdpack_need_bytes */
const char *hdpack_error(void);
void hdpack_skip(void);                      /* the player said no: forget the offer (this start) */

/* the game itself: this build's version, and the newest release on GitHub (asked by hdpack_check's thread) */
#define XMEN2_REMASTER_VERSION "1.4"
#define XMEN2_RELEASES_API "https://api.github.com/repos/TheOmega-hash/X-Men-2-Remastered/releases/latest"
const char *hdpack_app_update(void);         /* the newer release's tag ("v1.2"), or null when this one is current */
const char *hdpack_app_url(void);            /* its page */
void hdpack_app_dismiss(void);               /* "later": not again this start */
