/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "pmaddons.h"
#include "pmaudio.h"
#include "pmvideo.h"
#include "pmmeta.h"
#include "pmtransport.h"
#include "pmjson.h"

#include <gmodule.h>
#include <string.h>
#ifdef __APPLE__
#include <sys/xattr.h>
#endif

/* A provider as registered: module NULL for a built-in one. */
typedef struct
{
  const PmPadProvider *pad;
  const PmElementProvider *element;
  gchar *module;
} Candidate;

static GMutex lock;
static gint ready;
static GPtrArray *candidates;
/* Chosen: one per pad domain (index as pm_pad_domain_name), and the
 * element providers in order. */
/* One for an exclusive domain; for a collecting one, all. */
static GPtrArray *chosen_pad[PM_PAD_DOMAINS];
static GPtrArray *chosen_elements;
/* The module being loaded, for its providers' entries. */
static gchar *loading;
static gchar *installed_dir;

static void
candidate_free (Candidate * c)
{
  g_free (c->module);
  g_free (c);
}

static const gchar *
candidate_name (const Candidate * c)
{
  return c->pad ? c->pad->name : c->element->name;
}

static const gchar *
candidate_domain (const Candidate * c)
{
  return c->pad ? c->pad->domain : c->element->domain;
}

static guint
candidate_version (const Candidate * c)
{
  return c->pad ? c->pad->version : c->element->version;
}

static const gchar *
candidate_replaces (const Candidate * c)
{
  return c->pad ? c->pad->replaces : c->element->replaces;
}

static void
add_pad_provider (const PmPadProvider * p)
{
  Candidate *c;

  /* Every field up to take, which version 1 of the header has. */
  if (p == NULL || p->size < G_STRUCT_OFFSET (PmPadProvider, take) +
      sizeof (p->take) || p->name == NULL || pm_pad_domain (p->domain) ==
      NULL || !p->start || !p->stop || !p->buffer || !p->describe ||
      !p->take) {
    g_printerr ("pipeline-monitor: add-on %s: a pad provider was refused "
        "(unknown domain or a function missing)\n", loading ? loading :
        "built in");
    return;
  }
  c = g_new0 (Candidate, 1);
  c->pad = p;
  c->module = g_strdup (loading);
  g_ptr_array_add (candidates, c);
}

static void
add_element_provider (const PmElementProvider * p)
{
  Candidate *c;

  if (p == NULL || p->size < G_STRUCT_OFFSET (PmElementProvider, read) +
      sizeof (p->read) || p->name == NULL ||
      pm_element_domain (p->domain) == NULL || !p->matches || !p->read) {
    g_printerr ("pipeline-monitor: add-on %s: an element provider was "
        "refused (unknown domain or a function missing)\n", loading ?
        loading : "built in");
    return;
  }
  c = g_new0 (Candidate, 1);
  c->element = p;
  c->module = g_strdup (loading);
  g_ptr_array_add (candidates, c);
}

static gchar *
version_text (guint v)
{
  return g_strdup_printf ("%u.%u.%u", v / 1000000, v / 1000 % 1000,
      v % 1000);
}

/* Downloaded files on macOS are marked; loading an unsigned one makes the
 * system ask the user and hold the program meanwhile. */
static gboolean
quarantined (const gchar * path)
{
#ifdef __APPLE__
  return getxattr (path, "com.apple.quarantine", NULL, 0, 0, 0) >= 0;
#else
  return FALSE;
#endif
}

static void
load_module (const gchar * path)
{
  gchar *base = g_path_get_basename (path);
  guint before = candidates->len, i;
  const PmAddonInfo *info = NULL;
  PmAddonInfoFunc get_info;
  GModule *module;
  GString *names;

  if (quarantined (path)) {
    g_printerr ("pipeline-monitor: add-on %s not loaded: macOS marks it as "
        "downloaded; if you trust it, run: xattr -d com.apple.quarantine "
        "%s\n", base, path);
    g_free (base);
    return;
  }
  module = g_module_open (path, G_MODULE_BIND_LOCAL);
  if (module == NULL) {
    g_printerr ("pipeline-monitor: add-on %s not loaded: %s\n", base,
        g_module_error ());
    g_free (base);
    return;
  }
  if (g_module_symbol (module, PM_ADDON_INFO, (gpointer *) & get_info) &&
      get_info != NULL)
    info = get_info ();
  if (info == NULL || info->size < sizeof (PmAddonInfo)) {
    g_printerr ("pipeline-monitor: add-on %s not loaded: not an add-on "
        "module (no " PM_ADDON_INFO ")\n", base);
  } else if (info->api_version != PM_ADDON_API_VERSION) {
    g_printerr ("pipeline-monitor: add-on %s not loaded: built for add-on "
        "API version %u, this is %d\n", base, info->api_version,
        PM_ADDON_API_VERSION);
    info = NULL;
  } else {
    loading = g_strdup_printf ("%s %s", info->name ? info->name : base,
        info->version ? info->version : "");
    g_strchomp (loading);
    for (i = 0; info->pad_providers && info->pad_providers[i]; i++)
      add_pad_provider (info->pad_providers[i]);
    for (i = 0; info->element_providers && info->element_providers[i]; i++)
      add_element_provider (info->element_providers[i]);
    names = g_string_new (NULL);
    for (i = before; i < candidates->len; i++)
      g_string_append_printf (names, "%s%s", names->len ? ", " : "",
          candidate_name (g_ptr_array_index (candidates, i)));
    g_printerr ("pipeline-monitor: add-on %s (%s): %s\n", loading, base,
        names->len ? names->str : "no providers");
    g_string_free (names, TRUE);
    g_clear_pointer (&loading, g_free);
  }
  if (info != NULL)
    /* Kept open: its providers live in it. */
    g_module_make_resident (module);
  else
    g_module_close (module);
  g_free (base);
}

/* A shared library's name on this system. */
static gboolean
is_library (const gchar * name)
{
#ifdef G_OS_WIN32
  return g_str_has_suffix (name, ".dll");
#elif defined (__APPLE__)
  return g_str_has_suffix (name, ".dylib") || g_str_has_suffix (name, ".so");
#else
  return g_str_has_suffix (name, ".so");
#endif
}

static void
load_dir (const gchar * dir)
{
  GDir *d = g_dir_open (dir, 0, NULL);
  GPtrArray *files = g_ptr_array_new_with_free_func (g_free);
  const gchar *name;
  guint i;

  while (d != NULL && (name = g_dir_read_name (d)) != NULL)
    if (is_library (name))
      g_ptr_array_add (files, g_build_filename (dir, name, NULL));
  if (d != NULL)
    g_dir_close (d);
  /* The same order every time. */
  g_ptr_array_sort (files, (GCompareFunc) g_strcmp0);
  for (i = 0; i < files->len; i++)
    load_module (g_ptr_array_index (files, i));
  g_ptr_array_unref (files);
}

static gboolean
preferred (const Candidate * c, const gchar * const *prefer)
{
  return prefer != NULL && g_strv_contains (prefer, candidate_name (c));
}

/* Of each name the highest version; what another names in replaces goes,
 * unless the user chose it. */
static gboolean
still_in (const Candidate * c, GPtrArray * all, const gchar * const *prefer)
{
  guint i;

  for (i = 0; i < all->len; i++) {
    const Candidate *o = g_ptr_array_index (all, i);

    if (o == c)
      continue;
    if (g_strcmp0 (candidate_name (o), candidate_name (c)) == 0 &&
        (candidate_version (o) > candidate_version (c) ||
            (candidate_version (o) == candidate_version (c) && o < c)))
      return FALSE;
    if (g_strcmp0 (candidate_replaces (o), candidate_name (c)) == 0 &&
        !preferred (c, prefer))
      return FALSE;
  }
  return TRUE;
}

/* Modules before built-ins, then by name. */
static gint
by_rank (gconstpointer a, gconstpointer b)
{
  const Candidate *x = *(const Candidate * const *) a;
  const Candidate *y = *(const Candidate * const *) b;

  if ((x->module == NULL) != (y->module == NULL))
    return x->module == NULL ? 1 : -1;
  return g_strcmp0 (candidate_name (x), candidate_name (y));
}

static gboolean
pad_chosen (const Candidate * c)
{
  guint k;

  for (k = 0; k < PM_PAD_DOMAINS; k++)
    if (chosen_pad[k] && g_ptr_array_find (chosen_pad[k], c, NULL))
      return TRUE;
  return FALSE;
}

static void
choose (const gchar * const *prefer, gboolean say)
{
  GPtrArray *left = g_ptr_array_new ();
  guint i, k;

  for (i = 0; i < candidates->len; i++)
    if (still_in (g_ptr_array_index (candidates, i), candidates, prefer))
      g_ptr_array_add (left, g_ptr_array_index (candidates, i));
  g_ptr_array_sort (left, by_rank);

  for (k = 0; k < PM_PAD_DOMAINS; k++) {
    const gchar *domain = pm_pad_domain_name (k);
    GPtrArray *these = g_ptr_array_new ();
    const Candidate *pick = NULL;

    for (i = 0; i < left->len; i++) {
      const Candidate *c = g_ptr_array_index (left, i);

      if (c->pad && g_strcmp0 (c->pad->domain, domain) == 0)
        g_ptr_array_add (these, (gpointer) c);
    }
    g_clear_pointer (&chosen_pad[k], g_ptr_array_unref);
    if (pm_pad_domain (domain)->collecting) {
      chosen_pad[k] = these;
      continue;
    }
    for (i = 0; i < these->len && pick == NULL; i++)
      if (preferred (g_ptr_array_index (these, i), prefer))
        pick = g_ptr_array_index (these, i);
    if (pick == NULL && these->len > 0) {
      pick = g_ptr_array_index (these, 0);
      if (these->len > 1)
        g_printerr ("pipeline-monitor: %s: %u providers, using %s; choose "
            "with addons=NAME\n", domain, these->len, candidate_name (pick));
    }
    g_ptr_array_set_size (these, 0);
    if (pick != NULL)
      g_ptr_array_add (these, (gpointer) pick);
    chosen_pad[k] = these;
  }

  g_ptr_array_set_size (chosen_elements, 0);
  for (i = 0; i < left->len; i++) {
    const Candidate *c = g_ptr_array_index (left, i);

    if (c->element)
      g_ptr_array_add (chosen_elements, (gpointer) c);
  }

  /* What a module changed: said when there are modules. */
  if (say) {
    for (i = 0; i < left->len; i++) {
      const Candidate *c = g_ptr_array_index (left, i);
      gchar *v;

      if (c->module == NULL || (c->pad && !pad_chosen (c)))
        continue;
      v = version_text (candidate_version (c));
      g_printerr ("pipeline-monitor: %s: %s %s (add-on %s%s%s)\n",
          candidate_domain (c), candidate_name (c), v, c->module,
          candidate_replaces (c) ? ", replaces " : "",
          candidate_replaces (c) ? candidate_replaces (c) : "");
      g_free (v);
    }
  }
  g_ptr_array_unref (left);
}

static void
register_builtins (void)
{
  add_pad_provider (pm_levels_stereo_provider ());
  add_pad_provider (pm_picture_provider ());
  add_pad_provider (pm_metadata_provider ());
  add_pad_provider (pm_metadata_stream_provider ());
  add_element_provider (pm_srt_provider ());
  add_element_provider (pm_rtp_provider ());
  add_element_provider (pm_webrtc_provider ());
}

static void
setup (gboolean modules, const gchar * const *dirs,
    const gchar * const *prefer)
{
  guint before, i;

  candidates = g_ptr_array_new_with_free_func ((GDestroyNotify)
      candidate_free);
  chosen_elements = g_ptr_array_new ();
  register_builtins ();
  before = candidates->len;
  for (i = 0; modules && dirs && dirs[i]; i++)
    if (*dirs[i])
      load_dir (dirs[i]);
  choose (prefer, candidates->len > before);
  g_atomic_int_set (&ready, TRUE);
}

void
pm_addons_set_installed_dir (const gchar * dir)
{
  g_mutex_lock (&lock);
  g_free (installed_dir);
  installed_dir = g_strdup (dir);
  g_mutex_unlock (&lock);
}

void
pm_addons_load (gboolean modules, const gchar * const *prefer)
{
  const gchar *env = g_getenv ("PM_ADDONS_PATH");
  gchar **extra = env ? g_strsplit (env, G_SEARCHPATH_SEPARATOR_S, -1) :
      NULL;
  GPtrArray *dirs = g_ptr_array_new ();
  guint i;

  g_mutex_lock (&lock);
  if (!ready) {
    if (installed_dir != NULL)
      g_ptr_array_add (dirs, installed_dir);
#ifdef PM_ADDONS_DIR
    else
      g_ptr_array_add (dirs, (gpointer) PM_ADDONS_DIR);
#endif
    for (i = 0; extra && extra[i]; i++)
      g_ptr_array_add (dirs, extra[i]);
    g_ptr_array_add (dirs, NULL);
    setup (modules, (const gchar * const *) dirs->pdata, prefer);
  }
  g_mutex_unlock (&lock);
  g_ptr_array_unref (dirs);
  g_strfreev (extra);
}

/* Called for every buffer: no lock once set up. */
static void
ensure (void)
{
  if (g_atomic_int_get (&ready))
    return;
  g_mutex_lock (&lock);
  if (!ready)
    setup (FALSE, NULL, NULL);
  g_mutex_unlock (&lock);
}

/* A collecting domain with several providers: one that runs them all
 * and merges what they take. start has no state to tell the domain, so
 * one per domain. */
typedef struct
{
  guint k, n;
  const PmPadProvider **providers;
  gpointer states[];
} Combined;

static gpointer
combined_start (guint k, GstCaps * caps, gchar ** reason)
{
  GPtrArray *list = chosen_pad[k];
  Combined *c = g_malloc0 (sizeof (Combined) + list->len * sizeof (gpointer));
  guint i;

  c->k = k;
  c->n = list->len;
  c->providers = g_new (const PmPadProvider *, list->len);
  for (i = 0; i < list->len; i++) {
    c->providers[i] = ((const Candidate *) g_ptr_array_index (list,
            i))->pad;
    c->states[i] = c->providers[i]->start (caps, NULL);
  }
  if (reason)
    *reason = NULL;
  return c;
}

static void
combined_stop (gpointer state)
{
  Combined *c = state;
  guint i;

  for (i = 0; i < c->n; i++)
    if (c->states[i])
      c->providers[i]->stop (c->states[i]);
  g_free (c->providers);
  g_free (c);
}

static void
combined_buffer (gpointer state, GstBuffer * buffer, GstClockTime arrival,
    gboolean last_of_list)
{
  Combined *c = state;
  guint i;

  for (i = 0; i < c->n; i++)
    if (c->states[i])
      c->providers[i]->buffer (c->states[i], buffer, arrival, last_of_list);
}

/* Collecting domains have no format. */
static gpointer
combined_describe (gpointer state)
{
  return NULL;
}

static gpointer
combined_take (gpointer state, GstClockTime now)
{
  Combined *c = state;
  gpointer *taken = g_new0 (gpointer, c->n), merged = NULL;
  guint i, any = 0;

  for (i = 0; i < c->n; i++)
    if (c->states[i] && (taken[i] = c->providers[i]->take (c->states[i],
                now)) != NULL)
      any++;
  if (any > 0)
    merged = pm_pad_domain (pm_pad_domain_name (c->k))->merge (taken, c->n);
  g_free (taken);
  return merged;
}

#define COMBINED(k) \
static gpointer combined_start_##k (GstCaps * caps, gchar ** reason) \
{ return combined_start (k, caps, reason); }
COMBINED (0)
COMBINED (1)
COMBINED (2)
G_STATIC_ASSERT (PM_PAD_DOMAINS == 3);

static const PmPadProvider *
combined (guint k)
{
  static gpointer (*starts[PM_PAD_DOMAINS]) (GstCaps *, gchar **) = {
    combined_start_0, combined_start_1, combined_start_2
  };
  static PmPadProvider providers[PM_PAD_DOMAINS];

  if (providers[k].start == NULL) {
    providers[k].size = sizeof (PmPadProvider);
    providers[k].name = "combined";
    providers[k].domain = pm_pad_domain_name (k);
    providers[k].stop = combined_stop;
    providers[k].buffer = combined_buffer;
    providers[k].describe = combined_describe;
    providers[k].take = combined_take;
    providers[k].start = starts[k];
  }
  return &providers[k];
}

static const PmPadProvider *
chosen_provider (guint k)
{
  GPtrArray *list = chosen_pad[k];

  if (list == NULL || list->len == 0)
    return NULL;
  if (list->len == 1)
    return ((const Candidate *) g_ptr_array_index (list, 0))->pad;
  return combined (k);
}

const PmPadProvider *
pm_addons_pad_provider (const gchar * domain)
{
  guint k;

  ensure ();
  for (k = 0; k < PM_PAD_DOMAINS; k++)
    if (g_strcmp0 (pm_pad_domain_name (k), domain) == 0)
      return chosen_provider (k);
  return NULL;
}

const PmElementProvider *
pm_addons_element_provider (guint index)
{
  ensure ();
  return index < chosen_elements->len ?
      ((const Candidate *) g_ptr_array_index (chosen_elements,
          index))->element : NULL;
}

static void
append_entry (GString * json, const Candidate * c)
{
  gchar *v = version_text (candidate_version (c));

  g_string_append_c (json, '{');
  pm_json_append_member_string (json, "provider", candidate_name (c));
  pm_json_append_member_string (json, "version", v);
  pm_json_append_member_string (json, "module", c->module);
  pm_json_close (json, '}');
  g_free (v);
}

gchar *
pm_addons_json (void)
{
  GString *json = g_string_new ("{");
  guint i, k;

  ensure ();
  for (k = 0; k < PM_PAD_DOMAINS; k++) {
    GPtrArray *list = chosen_pad[k];
    gboolean many = pm_pad_domain (pm_pad_domain_name (k))->collecting;

    if (list == NULL || list->len == 0)
      continue;
    g_string_append_printf (json, "%s\"%s\":%s", json->len > 1 ? "," : "",
        pm_pad_domain_name (k), many ? "[" : "");
    for (i = 0; i < list->len; i++) {
      if (i > 0)
        g_string_append_c (json, ',');
      append_entry (json, g_ptr_array_index (list, i));
    }
    if (many)
      g_string_append_c (json, ']');
  }
  /* An element domain: the first provider in use for it. */
  for (i = 0; i < chosen_elements->len; i++) {
    const Candidate *c = g_ptr_array_index (chosen_elements, i);
    gchar *key = g_strdup_printf ("\"%s\":", c->element->domain);

    if (strstr (json->str, key) == NULL) {
      g_string_append_printf (json, "%s%s", json->len > 1 ? "," : "", key);
      append_entry (json, c);
    }
    g_free (key);
  }
  g_string_append_c (json, '}');
  return g_string_free (json, FALSE);
}

void
pm_addons_reset_for_tests (const gchar * dir, const gchar * const *prefer)
{
  const gchar *dirs[] = { dir, NULL };

  g_mutex_lock (&lock);
  if (ready) {
    g_ptr_array_unref (candidates);
    g_ptr_array_unref (chosen_elements);
    for (guint k = 0; k < PM_PAD_DOMAINS; k++)
      g_clear_pointer (&chosen_pad[k], g_ptr_array_unref);
    ready = FALSE;
  }
  setup (dir != NULL, dirs, prefer);
  g_mutex_unlock (&lock);
}
