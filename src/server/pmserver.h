/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef __PM_SERVER_H__
#define __PM_SERVER_H__

#include "pmmodel.h"

G_BEGIN_DECLS

typedef struct _PmServer PmServer;

PmServer *pm_server_new (PmModel * model, guint port, const gchar * ui_dir,
    GError ** error);

/* Who may connect. address: where to listen (NULL or a loopback address:
 * this machine only, as pm_server_new). Elsewhere every request needs a
 * token: token (NULL or "": a random one), or none if no_token.
 * show_secrets: secrets in the live page as they are (never in
 * recordings). */
typedef struct
{
  const gchar *address;
  const gchar *token;
  gboolean no_token;
  gboolean show_secrets;
} PmAccess;

PmServer *pm_server_new_full (PmModel * model, guint port,
    const gchar * ui_dir, const PmAccess * access, GError ** error);
/* Beyond this machine: the token every request needs (NULL: none). */
const gchar *pm_server_get_token (PmServer * server);
gboolean pm_server_is_remote (PmServer * server);
/* Listening on all addresses: the link with the machine's name (the url
 * has its address), or NULL. */
const gchar *pm_server_get_name_url (PmServer * server);
/* The address in the url when it is reachable from the internet, or NULL. */
const gchar *pm_server_get_public_address (PmServer * server);
/* Whether an IP address is reachable from the internet (not private,
 * local, link-local, shared or unique local). */
gboolean pm_server_address_is_public (const gchar * address);
void pm_server_free (PmServer * server);

const gchar *pm_server_get_url (PmServer * server);
void pm_server_notify (PmServer * server);
void pm_server_wait_for_page (PmServer * server);
void pm_server_flush (PmServer * server, gboolean bye);
void pm_server_hold_findings (PmServer * server);
void pm_server_release_findings (PmServer * server);

/* Where recordings go and how big they may get; record: start at once. */
typedef struct
{
  const gchar *dir;
  guint64 file_max, total_max;
  gboolean record;
  /* record=problems: keep the last last_us in memory, save them around a
   * problem, at most problems_max times and problems_size bytes a run. */
  gboolean problems;
  gint64 last_us;
  guint problems_max;
  guint64 problems_size;
  /* Watched pads' pictures too (big: about 58 KB a second each). */
  gboolean pictures;
} PmRecordOptions;

#define PM_RECORD_LAST_US (30 * G_USEC_PER_SEC)
#define PM_RECORD_PROBLEMS_MAX 20
#define PM_RECORD_PROBLEMS_SIZE (200 * 1024 * 1024)

#define PM_RECORD_FILE_MAX (100 * 1024 * 1024)
#define PM_RECORD_TOTAL_MAX (1024 * 1024 * 1024)

/* pin=: pads (paths) the page pins when they appear; told in hello. */
void pm_server_set_pins (PmServer * server, const gchar * const *paths);
/* A source quiet this long after sending is "stalled" (0: off). */
void pm_server_set_stalled_after (PmServer * server, gint ms);
/* A picture frozen or black, sound silent this long (ms; 0: off). */
void pm_server_set_checks (PmServer * server, gint frozen_ms, gint black_ms,
    gint silence_ms);
/* sync-test: audio this much later or earlier is a problem (ns). */
void pm_server_set_sync_tolerance (PmServer * server, gint64 late,
    gint64 early);
/* Problems not to report (see pm_findings_set_ignore). */
gchar *pm_server_set_ignore (PmServer * server, const gchar * spec);
void pm_server_set_recordings (PmServer * server,
    const PmRecordOptions * options);
void pm_server_set_viewer (PmServer * server, const gchar * opened);

G_END_DECLS

#endif /* __PM_SERVER_H__ */
