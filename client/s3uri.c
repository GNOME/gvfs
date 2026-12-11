/* GIO - GLib Input, Output and Streaming Library
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General
 * Public License along with this library; if not, write to the
 * Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA 02110-1301, USA.
 */

#include <config.h>
#include <stdlib.h>
#include <string.h>

#include <gio/gio.h>
#include <gvfsurimapper.h>
#include <gvfsuriutils.h>

typedef struct _GVfsUriMapperS3 GVfsUriMapperS3;
typedef struct _GVfsUriMapperS3Class GVfsUriMapperS3Class;

struct _GVfsUriMapperS3
{
  GVfsUriMapper parent;
};

struct _GVfsUriMapperS3Class
{
  GVfsUriMapperClass parent_class;
};

GType g_vfs_uri_mapper_s3_get_type (void);
void  g_vfs_uri_mapper_s3_register (GIOModule *module);

G_DEFINE_AUTOPTR_CLEANUP_FUNC (GDecodedUri, g_vfs_decoded_uri_free)

G_DEFINE_DYNAMIC_TYPE (GVfsUriMapperS3, g_vfs_uri_mapper_s3, G_VFS_TYPE_URI_MAPPER)

static void
g_vfs_uri_mapper_s3_init (GVfsUriMapperS3 *mapper)
{
}

static const char * const *
s3_get_handled_schemes (GVfsUriMapper *mapper)
{
  static const char *schemes[] = { "s3", NULL };

  return schemes;
}

static GMountSpec *
s3_from_uri (GVfsUriMapper *mapper,
             const char    *uri_str,
             char         **path)
{
  g_autoptr (GDecodedUri) uri = NULL;
  g_autoptr (GHashTable) params = NULL;
  g_autoptr (GError) error = NULL;
  GMountSpec *spec;
  const char *region = NULL;

  uri = g_vfs_decode_uri (uri_str);
  if (uri == NULL)
    return NULL;

  if (uri->query != NULL)
    {
      GHashTableIter iter;
      gpointer name;
      gpointer value;
      const char *p;

      params = g_uri_parse_params (uri->query, -1, "&", G_URI_PARAMS_NONE, &error);
      if (params == NULL)
        return NULL;

      g_hash_table_iter_init (&iter, params);
      while (g_hash_table_iter_next (&iter, &name, &value))
        if (g_strcmp0 (name, "region") != 0)
          return NULL;

      region = g_hash_table_lookup (params, "region");
      if (region == NULL || region[0] == '\0')
        return NULL;

      for (p = region; *p != '\0'; p++)
        if (!g_ascii_isalnum (*p) && *p != '-')
          return NULL;
    }

  spec = g_mount_spec_new ("s3");
  if (uri->host != NULL)
    {
      g_autofree char *host = g_ascii_strdown (uri->host, -1);

      g_mount_spec_set (spec, "host", host);
    }
  if (uri->userinfo != NULL && uri->userinfo[0] != '\0')
    g_mount_spec_set (spec, "user", uri->userinfo);
  if (uri->port != -1)
    {
      g_autofree char *port = g_strdup_printf ("%d", uri->port);

      g_mount_spec_set (spec, "port", port);
    }
  if (region != NULL)
    g_mount_spec_set (spec, "region", region);

  *path = uri->path && uri->path[0] ? g_steal_pointer (&uri->path) : g_strdup ("/");
  return spec;
}

static const char * const *
s3_get_handled_mount_types (GVfsUriMapper *mapper)
{
  static const char *types[] = { "s3", NULL };

  return types;
}

static char *
s3_to_uri (GVfsUriMapper *mapper,
           GMountSpec    *spec,
           const char    *path,
           gboolean       allow_utf8)
{
  g_autoptr (GDecodedUri) uri = g_new0 (GDecodedUri, 1);
  const char *port = g_mount_spec_get (spec, "port");
  const char *region = g_mount_spec_get (spec, "region");

  uri->scheme = g_strdup ("s3");
  uri->host = g_strdup (g_mount_spec_get (spec, "host"));
  uri->userinfo = g_strdup (g_mount_spec_get (spec, "user"));
  uri->port = port ? atoi (port) : -1;
  uri->path = g_strdup (path);
  if (region != NULL)
    uri->query = g_strdup_printf ("region=%s", region);

  return g_vfs_encode_uri (uri, allow_utf8);
}

static const char *
s3_to_uri_scheme (GVfsUriMapper *mapper,
                  GMountSpec    *spec)
{
  return g_strcmp0 (g_mount_spec_get (spec, "type"), "s3") == 0 ? "s3" : NULL;
}

static void
g_vfs_uri_mapper_s3_class_finalize (GVfsUriMapperS3Class *klass)
{
}

static void
g_vfs_uri_mapper_s3_class_init (GVfsUriMapperS3Class *klass)
{
  GVfsUriMapperClass *mapper_class = G_VFS_URI_MAPPER_CLASS (klass);

  mapper_class->get_handled_schemes = s3_get_handled_schemes;
  mapper_class->from_uri = s3_from_uri;
  mapper_class->get_handled_mount_types = s3_get_handled_mount_types;
  mapper_class->to_uri = s3_to_uri;
  mapper_class->to_uri_scheme = s3_to_uri_scheme;
}

void
g_vfs_uri_mapper_s3_register (GIOModule *module)
{
  g_vfs_uri_mapper_s3_register_type (G_TYPE_MODULE (module));
}
