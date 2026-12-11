/* GIO - GLib Input, Output and Streaming Library
 *
 * S3 backend for Amazon S3 and S3-compatible object storage (MinIO, Ceph,
 * Garage, ...). Uses path-style addressing and AWS Signature Version 4.
 *
 * Mount URIs look like s3://ACCESS_KEY_ID@host[:port]/bucket/key. The secret
 * access key is asked for (and can be saved in the keyring). TLS is always
 * tried first; plain HTTP is only used after explicit confirmation.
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

#include <errno.h>
#include <string.h>
#include <unistd.h>

#include <glib/gstdio.h>
#include <glib/gi18n.h>
#include <gio/gio.h>
#include <libsoup/soup.h>
#include <libxml/parser.h>
#include <libxml/xmlwriter.h>

#include "gvfsbackends3.h"
#include "gvfskeyring.h"
#include "gvfsjobmount.h"
#include "gvfsjobopenforread.h"
#include "gvfsjobread.h"
#include "gvfsjobseekread.h"
#include "gvfsjobcloseread.h"
#include "gvfsjobopenforwrite.h"
#include "gvfsjobwrite.h"
#include "gvfsjobclosewrite.h"
#include "gvfsjobqueryinfo.h"
#include "gvfsjobqueryfsinfo.h"
#include "gvfsjobenumerate.h"
#include "gvfsjobdelete.h"
#include "gvfsjobmakedirectory.h"
#include "gvfsjobcopy.h"
#include "gvfsjobmove.h"
#include "gvfsjobsetdisplayname.h"
#include "gvfsdaemonutils.h"
#include "gvfsutils.h"

#define DEFAULT_REGION "us-east-1"
#define READ_CHUNK_SIZE (256 * 1024)
/* Larger uploads and server-side copies use multipart. S3 allows at most
 * 5 GiB in a single PUT or CopyObject request. */
#define MULTIPART_THRESHOLD ((goffset) 64 * 1024 * 1024)
#define UPLOAD_PART_SIZE    ((goffset) 64 * 1024 * 1024)
#define COPY_PART_SIZE      ((goffset) 1024 * 1024 * 1024)
#define COPY_SINGLE_LIMIT   ((goffset) 5 * 1024 * 1024 * 1024)

struct _GVfsBackendS3
{
  GVfsBackend  parent_instance;

  char        *host;
  guint        port;
  gboolean     use_tls;
  char        *user;
  char        *password;
  char        *region;
  SoupSession *session;
};

G_DEFINE_TYPE (GVfsBackendS3, g_vfs_backend_s3, G_VFS_TYPE_BACKEND)

/* ------------------------------------------------------------------------- */
/* XML helpers */

static xmlDoc *
xml_parse (GBytes *bytes)
{
  gsize len;
  const char *data = g_bytes_get_data (bytes, &len);

  if (data == NULL || len == 0)
    return NULL;

  return xmlReadMemory (data, (int) len, NULL, NULL,
                        XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING);
}

static void
xml_buffer_free (xmlBuffer *buffer)
{
  xmlBufferFree (buffer);
}

static void
xml_text_writer_free (xmlTextWriter *writer)
{
  xmlFreeTextWriter (writer);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (xmlBuffer, xml_buffer_free)
G_DEFINE_AUTOPTR_CLEANUP_FUNC (xmlTextWriter, xml_text_writer_free)

static GBytes *
s3_build_multipart_completion_xml (GPtrArray *etags,
                                   GError   **error)
{
  g_autoptr (xmlBuffer) buffer = xmlBufferCreate ();
  g_autoptr (xmlTextWriter) writer = NULL;
  guint i;

  if (buffer == NULL)
    goto fail;

  writer = xmlNewTextWriterMemory (buffer, 0);
  if (writer == NULL)
    goto fail;

  if (xmlTextWriterStartElement (writer, BAD_CAST "CompleteMultipartUpload") < 0)
    goto fail;

  for (i = 0; i < etags->len; i++)
    {
      g_autofree char *number = g_strdup_printf ("%u", i + 1);
      const char *etag = g_ptr_array_index (etags, i);

      if (xmlTextWriterStartElement (writer, BAD_CAST "Part") < 0 ||
          xmlTextWriterWriteElement (writer, BAD_CAST "PartNumber",
                                     BAD_CAST number) < 0 ||
          xmlTextWriterWriteElement (writer, BAD_CAST "ETag", BAD_CAST etag) < 0 ||
          xmlTextWriterEndElement (writer) < 0)
        goto fail;
    }

  if (xmlTextWriterEndElement (writer) < 0 || xmlTextWriterFlush (writer) < 0)
    goto fail;

  return g_bytes_new (xmlBufferContent (buffer), xmlBufferLength (buffer));

fail:
  g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                       _("Failed to create S3 XML request"));
  return NULL;
}

static GBytes *
s3_build_create_bucket_xml (const char *region,
                            GError    **error)
{
  g_autoptr (xmlBuffer) buffer = xmlBufferCreate ();
  g_autoptr (xmlTextWriter) writer = NULL;

  if (buffer == NULL)
    goto fail;

  writer = xmlNewTextWriterMemory (buffer, 0);
  if (writer == NULL)
    goto fail;

  if (xmlTextWriterStartElementNS (writer, NULL,
                                   BAD_CAST "CreateBucketConfiguration",
                                   BAD_CAST "http://s3.amazonaws.com/doc/2006-03-01/") < 0 ||
      xmlTextWriterWriteElement (writer, BAD_CAST "LocationConstraint",
                                 BAD_CAST region) < 0 ||
      xmlTextWriterEndElement (writer) < 0 ||
      xmlTextWriterFlush (writer) < 0)
    goto fail;

  return g_bytes_new (xmlBufferContent (buffer), xmlBufferLength (buffer));

fail:
  g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                       _("Failed to create S3 XML request"));
  return NULL;
}

static xmlNode *
xml_child (xmlNode *parent, const char *name)
{
  xmlNode *n;

  for (n = parent ? parent->children : NULL; n != NULL; n = n->next)
    if (n->type == XML_ELEMENT_NODE && strcmp ((const char *) n->name, name) == 0)
      return n;

  return NULL;
}

static char *
xml_node_text (xmlNode *node)
{
  xmlChar *content;
  char *res;

  if (node == NULL)
    return NULL;

  content = xmlNodeGetContent (node);
  res = g_strdup ((const char *) content);
  xmlFree (content);
  return res;
}

static char *
xml_child_text (xmlNode *parent, const char *name)
{
  return xml_node_text (xml_child (parent, name));
}

/* ------------------------------------------------------------------------- */
/* Signing */

static void
hmac_sha256 (const guint8 *key, gsize key_len, const char *data, guint8 out[32])
{
  gsize len = 32;
  GHmac *hmac = g_hmac_new (G_CHECKSUM_SHA256, key, key_len);

  g_hmac_update (hmac, (const guchar *) data, -1);
  g_hmac_get_digest (hmac, out, &len);
  g_hmac_unref (hmac);
}

static char *
sign_string (const char *secret,
             const char *date,
             const char *region,
             const char *string_to_sign)
{
  guint8 k_date[32], k_region[32], k_service[32], k_signing[32], sig[32];
  char *k_secret = g_strconcat ("AWS4", secret, NULL);
  g_autoptr (GString) hex = g_string_new (NULL);
  int i;

  hmac_sha256 ((const guint8 *) k_secret, strlen (k_secret), date, k_date);
  hmac_sha256 (k_date, 32, region, k_region);
  hmac_sha256 (k_region, 32, "s3", k_service);
  hmac_sha256 (k_service, 32, "aws4_request", k_signing);
  hmac_sha256 (k_signing, 32, string_to_sign, sig);

  for (i = 0; i < 32; i++)
    g_string_append_printf (hex, "%02x", sig[i]);

  gvfs_free_password (k_secret);
  explicit_bzero (k_date, sizeof (k_date));
  explicit_bzero (k_region, sizeof (k_region));
  explicit_bzero (k_service, sizeof (k_service));
  explicit_bzero (k_signing, sizeof (k_signing));
  explicit_bzero (sig, sizeof (sig));

  return g_string_free (g_steal_pointer (&hex), FALSE);
}

static char *
escape_path (const char *s)
{
  return g_uri_escape_string (s, "/", FALSE);
}

/* ------------------------------------------------------------------------- */
/* Requests */

typedef struct
{
  guint       status;
  GBytes     *body;
  char       *error_code;
  goffset     content_length;
  GDateTime  *last_modified;
  char       *etag;
  char       *region;
} S3Reply;

static void
s3_reply_clear (S3Reply *reply)
{
  g_clear_pointer (&reply->body, g_bytes_unref);
  g_clear_pointer (&reply->last_modified, g_date_time_unref);
  g_clear_pointer (&reply->error_code, g_free);
  g_clear_pointer (&reply->etag, g_free);
  g_clear_pointer (&reply->region, g_free);
}

G_DEFINE_AUTO_CLEANUP_CLEAR_FUNC (S3Reply, s3_reply_clear)

static char *
strip_etag (const char *etag)
{
  gsize len;

  if (etag == NULL)
    return NULL;

  len = strlen (etag);
  if (len >= 2 && etag[0] == '"' && etag[len - 1] == '"')
    return g_strndup (etag + 1, len - 2);

  return g_strdup (etag);
}

static void
s3_set_error (GError **error, S3Reply *reply, const char *reason)
{
  GIOErrorEnum code;
  g_autofree char *message = NULL;
  xmlDoc *doc = xml_parse (reply->body);

  if (doc != NULL)
    {
      xmlNode *root = xmlDocGetRootElement (doc);

      reply->error_code = xml_child_text (root, "Code");
      message = xml_child_text (root, "Message");
      if (reply->region == NULL)
        reply->region = xml_child_text (root, "Region");
      xmlFreeDoc (doc);
    }

  if (g_strcmp0 (reply->error_code, "BucketNotEmpty") == 0)
    code = G_IO_ERROR_NOT_EMPTY;
  else if (g_strcmp0 (reply->error_code, "BucketAlreadyExists") == 0 ||
           g_strcmp0 (reply->error_code, "BucketAlreadyOwnedByYou") == 0)
    code = G_IO_ERROR_EXISTS;
  else if (g_strcmp0 (reply->error_code, "EntityTooLarge") == 0)
    code = G_IO_ERROR_NO_SPACE;
  else
    switch (reply->status)
      {
      case SOUP_STATUS_NOT_FOUND:
        code = G_IO_ERROR_NOT_FOUND;
        break;
      case SOUP_STATUS_UNAUTHORIZED:
      case SOUP_STATUS_FORBIDDEN:
        code = G_IO_ERROR_PERMISSION_DENIED;
        break;
      case SOUP_STATUS_REQUEST_TIMEOUT:
      case SOUP_STATUS_GATEWAY_TIMEOUT:
        code = G_IO_ERROR_TIMED_OUT;
        break;
      case SOUP_STATUS_NOT_IMPLEMENTED:
        code = G_IO_ERROR_NOT_SUPPORTED;
        break;
      case SOUP_STATUS_INSUFFICIENT_STORAGE:
        code = G_IO_ERROR_NO_SPACE;
        break;
      default:
        code = G_IO_ERROR_FAILED;
      }

  g_set_error (error, G_IO_ERROR, code, _("S3 error: %s"),
               message ? message : reason);
}

/* Sends a signed request. Returns TRUE on a 2xx reply. On HTTP errors, FALSE
 * is returned with @error set and @reply still filled in (status, error_code).
 * @query must hold name/value pairs, sorted by name. With @copy_source set,
 * @range is sent as the source range of a part copy. */
static gboolean
s3_request_once (GVfsBackendS3     *s3,
            const char        *method,
            const char        *bucket,
            const char        *key,
            const char *const *query,
            const char        *copy_source,
            const char        *range,
            GBytes            *body,
            S3Reply           *reply,
            GError           **error)
{
  g_autoptr (GString) path = g_string_new ("/");
  g_autoptr (GString) canonical_query = g_string_new (NULL);
  g_autoptr (GDateTime) now = NULL;
  g_autoptr (SoupMessage) msg = NULL;
  SoupMessageHeaders *req_headers, *res_headers;
  g_autoptr (GBytes) res_body = NULL;
  g_autoptr (GBytes) empty = NULL;
  g_autofree char *url = NULL;
  g_autofree char *host_header = NULL;
  g_autofree char *amz_date = NULL;
  g_autofree char *date = NULL;
  g_autofree char *payload_hash = NULL;
  g_autofree char *scope = NULL;
  g_autofree char *signed_headers = NULL;
  g_autofree char *canonical_headers = NULL;
  g_autofree char *canonical_request = NULL;
  g_autofree char *request_hash = NULL;
  g_autofree char *string_to_sign = NULL;
  g_autofree char *signature = NULL;
  g_autofree char *auth = NULL;
  GBytes *request_body = body;
  const char *value;
  guint default_port = s3->use_tls ? 443 : 80;
  int i;

  memset (reply, 0, sizeof (*reply));

  if (bucket != NULL)
    {
      g_autofree char *escaped_bucket = escape_path (bucket);

      g_string_append (path, escaped_bucket);
      if (key != NULL)
        {
          g_autofree char *escaped_key = escape_path (key);

          g_string_append_printf (path, "/%s", escaped_key);
        }
    }

  for (i = 0; query != NULL && query[i] != NULL; i += 2)
    {
      g_autofree char *k = g_uri_escape_string (query[i], NULL, FALSE);
      g_autofree char *v = g_uri_escape_string (query[i + 1], NULL, FALSE);

      g_string_append_printf (canonical_query, "%s%s=%s",
                              i > 0 ? "&" : "", k, v);
    }

  {
    g_autofree char *host = strchr (s3->host, ':') != NULL
                            ? g_strdup_printf ("[%s]", s3->host)
                            : g_strdup (s3->host);

    if (s3->port != default_port)
      host_header = g_strdup_printf ("%s:%u", host, s3->port);
    else
      host_header = g_strdup (host);
  }

  url = g_strdup_printf ("%s://%s%s%s%s", s3->use_tls ? "https" : "http",
                         host_header, path->str,
                         canonical_query->len ? "?" : "", canonical_query->str);

  if (request_body == NULL)
    request_body = empty = g_bytes_new_static ("", 0);
  payload_hash = g_compute_checksum_for_bytes (G_CHECKSUM_SHA256, request_body);

  now = g_date_time_new_now_utc ();
  amz_date = g_date_time_format (now, "%Y%m%dT%H%M%SZ");
  date = g_date_time_format (now, "%Y%m%d");

  scope = g_strdup_printf ("%s/%s/s3/aws4_request", date, s3->region);

  if (copy_source != NULL && range != NULL)
    {
      signed_headers = g_strdup ("host;x-amz-content-sha256;x-amz-copy-source;x-amz-copy-source-range;x-amz-date");
      canonical_headers = g_strdup_printf ("host:%s\nx-amz-content-sha256:%s\n"
                                           "x-amz-copy-source:%s\nx-amz-copy-source-range:%s\n"
                                           "x-amz-date:%s\n",
                                           host_header, payload_hash, copy_source, range, amz_date);
    }
  else if (copy_source != NULL)
    {
      signed_headers = g_strdup ("host;x-amz-content-sha256;x-amz-copy-source;x-amz-date");
      canonical_headers = g_strdup_printf ("host:%s\nx-amz-content-sha256:%s\n"
                                           "x-amz-copy-source:%s\nx-amz-date:%s\n",
                                           host_header, payload_hash, copy_source, amz_date);
    }
  else
    {
      signed_headers = g_strdup ("host;x-amz-content-sha256;x-amz-date");
      canonical_headers = g_strdup_printf ("host:%s\nx-amz-content-sha256:%s\nx-amz-date:%s\n",
                                           host_header, payload_hash, amz_date);
    }

  canonical_request = g_strdup_printf ("%s\n%s\n%s\n%s\n%s\n%s", method, path->str,
                                       canonical_query->str, canonical_headers,
                                       signed_headers, payload_hash);
  request_hash = g_compute_checksum_for_string (G_CHECKSUM_SHA256, canonical_request, -1);
  string_to_sign = g_strdup_printf ("AWS4-HMAC-SHA256\n%s\n%s\n%s", amz_date, scope, request_hash);
  signature = sign_string (s3->password, date, s3->region, string_to_sign);
  auth = g_strdup_printf ("AWS4-HMAC-SHA256 Credential=%s/%s, SignedHeaders=%s, Signature=%s",
                          s3->user, scope, signed_headers, signature);

  msg = soup_message_new (method, url);
  if (msg == NULL)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, _("Invalid mount spec"));
      return FALSE;
    }

  req_headers = soup_message_get_request_headers (msg);
  soup_message_headers_replace (req_headers, "x-amz-date", amz_date);
  soup_message_headers_replace (req_headers, "x-amz-content-sha256", payload_hash);
  if (copy_source != NULL)
    soup_message_headers_replace (req_headers, "x-amz-copy-source", copy_source);
  if (range != NULL)
    soup_message_headers_replace (req_headers,
                                  copy_source != NULL ? "x-amz-copy-source-range" : "Range",
                                  range);
  soup_message_headers_replace (req_headers, "Authorization", auth);
  if (g_bytes_get_size (request_body) > 0 || g_strcmp0 (method, "PUT") == 0)
    soup_message_set_request_body_from_bytes (msg, NULL, request_body);

  res_body = soup_session_send_and_read (s3->session, msg, NULL, error);
  if (res_body == NULL)
    return FALSE;

  res_headers = soup_message_get_response_headers (msg);
  reply->status = soup_message_get_status (msg);
  reply->body = g_steal_pointer (&res_body);
  reply->content_length = soup_message_headers_get_content_length (res_headers);
  value = soup_message_headers_get_one (res_headers, "Last-Modified");
  if (value != NULL)
    reply->last_modified = soup_date_time_new_from_http_string (value);
  reply->etag = strip_etag (soup_message_headers_get_one (res_headers, "ETag"));
  value = soup_message_headers_get_one (res_headers, "x-amz-bucket-region");
  if (value != NULL)
    reply->region = g_strdup (value);

  if (!SOUP_STATUS_IS_SUCCESSFUL (reply->status))
    s3_set_error (error, reply, soup_message_get_reason_phrase (msg));

  return (error == NULL || *error == NULL) && SOUP_STATUS_IS_SUCCESSFUL (reply->status);
}

/* Like s3_request_once(), but follows the bucket to another region (as
 * reported by the server) once. */
static gboolean
s3_request (GVfsBackendS3     *s3,
            const char        *method,
            const char        *bucket,
            const char        *key,
            const char *const *query,
            const char        *copy_source,
            const char        *range,
            GBytes            *body,
            S3Reply           *reply,
            GError           **error)
{
  GError *local_error = NULL;
  gboolean ok;

  ok = s3_request_once (s3, method, bucket, key, query, copy_source, range, body,
                        reply, &local_error);
  if (!ok && bucket != NULL && reply->region != NULL &&
      reply->region[0] != '\0' && g_strcmp0 (reply->region, s3->region) != 0 &&
      (reply->status == SOUP_STATUS_MOVED_PERMANENTLY ||
       reply->status == SOUP_STATUS_BAD_REQUEST ||
       reply->status == SOUP_STATUS_FORBIDDEN))
    {
      g_free (s3->region);
      s3->region = g_strdup (reply->region);
      s3_reply_clear (reply);
      g_clear_error (&local_error);
      ok = s3_request_once (s3, method, bucket, key, query, copy_source, range, body,
                            reply, &local_error);
    }

  if (local_error != NULL)
    g_propagate_error (error, local_error);
  return ok;
}

/* S3 can report a failure inside a 200 reply */
static gboolean
s3_reply_check_error_body (S3Reply *reply, GError **error)
{
  xmlDoc *doc = xml_parse (reply->body);
  gboolean failed = FALSE;

  if (doc != NULL)
    {
      xmlNode *root = xmlDocGetRootElement (doc);

      if (root != NULL && strcmp ((const char *) root->name, "Error") == 0)
        {
          reply->status = SOUP_STATUS_INTERNAL_SERVER_ERROR;
          s3_set_error (error, reply, "Request failed");
          failed = TRUE;
        }
      xmlFreeDoc (doc);
    }

  return !failed;
}

static void
s3_abort_multipart (GVfsBackendS3 *s3,
                    const char    *bucket,
                    const char    *key,
                    const char    *upload_id)
{
  const char *query[] = { "uploadId", upload_id, NULL };
  g_auto (S3Reply) reply = { 0 };

  if (!s3_request (s3, "DELETE", bucket, key, query, NULL, NULL, NULL, &reply, NULL))
    g_debug ("Failed to abort multipart upload %s", upload_id);
}

/* Uploads @body, or copies @copy_source (@size bytes), in parts. */
static gboolean
s3_multipart (GVfsBackendS3 *s3,
              const char    *bucket,
              const char    *key,
              GBytes        *body,
              const char    *copy_source,
              goffset        size,
              char         **etag_out,
              GError       **error)
{
  const char *init_query[] = { "uploads", "", NULL };
  goffset part_size = body ? UPLOAD_PART_SIZE : COPY_PART_SIZE;
  g_autoptr (GPtrArray) etags = g_ptr_array_new_with_free_func (g_free);
  g_autofree char *upload_id = NULL;
  g_auto (S3Reply) reply = { 0 };
  xmlDoc *doc;
  goffset offset;

  if (!s3_request (s3, "POST", bucket, key, init_query, NULL, NULL, NULL, &reply, error))
    return FALSE;
  doc = xml_parse (reply.body);
  if (doc != NULL)
    {
      upload_id = xml_child_text (xmlDocGetRootElement (doc), "UploadId");
      xmlFreeDoc (doc);
    }
  s3_reply_clear (&reply);
  if (upload_id == NULL)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                           _("S3 error: no upload ID received"));
      return FALSE;
    }

  for (offset = 0; offset < size; offset += part_size)
    {
      goffset len = MIN (part_size, size - offset);
      g_autofree char *number = g_strdup_printf ("%u", etags->len + 1);
      const char *query[] = { "partNumber", number, "uploadId", upload_id, NULL };
      g_autoptr (GBytes) slice = NULL;
      g_autofree char *range = NULL;
      g_autofree char *etag = NULL;
      gboolean part_ok;

      if (body != NULL)
        slice = g_bytes_new_from_bytes (body, offset, len);
      else
        range = g_strdup_printf ("bytes=%" G_GINT64_FORMAT "-%" G_GINT64_FORMAT,
                                 offset, offset + len - 1);

      part_ok = s3_request (s3, "PUT", bucket, key, query, copy_source, range, slice,
                            &reply, error);
      if (part_ok && body == NULL)
        part_ok = s3_reply_check_error_body (&reply, error);
      if (part_ok)
        {
          if (body != NULL)
            etag = g_strdup (reply.etag);
          else if ((doc = xml_parse (reply.body)) != NULL)
            {
              g_autofree char *tmp = xml_child_text (xmlDocGetRootElement (doc), "ETag");

              etag = strip_etag (tmp);
              xmlFreeDoc (doc);
            }
          if (etag == NULL)
            {
              g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                                   _("S3 error: no part ETag received"));
              part_ok = FALSE;
            }
        }

      s3_reply_clear (&reply);
      if (!part_ok)
        {
          s3_abort_multipart (s3, bucket, key, upload_id);
          return FALSE;
        }
      g_ptr_array_add (etags, g_steal_pointer (&etag));
    }

  {
    const char *query[] = { "uploadId", upload_id, NULL };
    g_autoptr (GBytes) xml_body = s3_build_multipart_completion_xml (etags, error);
    gboolean ok;

    if (xml_body == NULL)
      {
        s3_abort_multipart (s3, bucket, key, upload_id);
        return FALSE;
      }

    ok = s3_request (s3, "POST", bucket, key, query, NULL, NULL, xml_body, &reply, error);
    if (ok)
      ok = s3_reply_check_error_body (&reply, error);
    if (ok && etag_out != NULL)
      {
        doc = xml_parse (reply.body);
        if (doc != NULL)
          {
            g_autofree char *tmp = xml_child_text (xmlDocGetRootElement (doc), "ETag");

            *etag_out = strip_etag (tmp);
            xmlFreeDoc (doc);
          }
      }

    if (!ok)
      s3_abort_multipart (s3, bucket, key, upload_id);
    return ok;
  }
}

/* ------------------------------------------------------------------------- */
/* Paths, stat and listing */

/* Splits "/bucket/some/key" into bucket and key. Both are NULL for the root,
 * and key is NULL for a bucket. */
static void
split_path (const char *filename, char **bucket, char **key)
{
  const char *p = filename;
  const char *slash;
  gsize len;

  *bucket = NULL;
  *key = NULL;

  while (*p == '/')
    p++;
  if (*p == '\0')
    return;

  slash = strchr (p, '/');
  if (slash == NULL)
    {
      *bucket = g_strdup (p);
      return;
    }

  *bucket = g_strndup (p, slash - p);
  p = slash + 1;
  while (*p == '/')
    p++;
  len = strlen (p);
  while (len > 0 && p[len - 1] == '/')
    len--;
  if (len > 0)
    *key = g_strndup (p, len);
}

typedef struct
{
  gboolean   is_dir;
  goffset    size;
  GDateTime *mtime;
  char      *etag;
} S3Stat;

static void
s3_stat_clear (S3Stat *st)
{
  g_clear_pointer (&st->mtime, g_date_time_unref);
  g_clear_pointer (&st->etag, g_free);
}

G_DEFINE_AUTO_CLEANUP_CLEAR_FUNC (S3Stat, s3_stat_clear)

typedef struct
{
  char      *name;      /* full key, or bucket name */
  gboolean   is_dir;
  goffset    size;
  GDateTime *mtime;
  char      *etag;
} S3Entry;

static void
s3_entry_free (S3Entry *e)
{
  g_free (e->name);
  g_free (e->etag);
  g_clear_pointer (&e->mtime, g_date_time_unref);
  g_free (e);
}

static GPtrArray *
s3_list_buckets (GVfsBackendS3 *s3, char **error_code, GError **error)
{
  g_auto (S3Reply) reply = { 0 };
  GPtrArray *entries;
  xmlDoc *doc;
  xmlNode *buckets, *n;

  if (!s3_request (s3, "GET", NULL, NULL, NULL, NULL, NULL, NULL, &reply, error))
    {
      if (error_code != NULL)
        *error_code = g_steal_pointer (&reply.error_code);
      return NULL;
    }

  entries = g_ptr_array_new_with_free_func ((GDestroyNotify) s3_entry_free);
  doc = xml_parse (reply.body);
  buckets = doc ? xml_child (xmlDocGetRootElement (doc), "Buckets") : NULL;
  for (n = buckets ? buckets->children : NULL; n != NULL; n = n->next)
    {
      S3Entry *e;
      g_autofree char *created = NULL;

      if (n->type != XML_ELEMENT_NODE || strcmp ((const char *) n->name, "Bucket") != 0)
        continue;

      e = g_new0 (S3Entry, 1);
      e->name = xml_child_text (n, "Name");
      e->is_dir = TRUE;
      created = xml_child_text (n, "CreationDate");
      if (created != NULL)
        e->mtime = g_date_time_new_from_iso8601 (created, NULL);

      if (e->name == NULL || e->name[0] == '\0')
        s3_entry_free (e);
      else
        g_ptr_array_add (entries, e);
    }

  if (doc != NULL)
    xmlFreeDoc (doc);
  return entries;
}

/* Lists the entries below @prefix ("" or ending in '/'). Returned names are
 * full keys; directories end in '/'. A @max_keys of 0 means no limit. */
static GPtrArray *
s3_list_objects_full (GVfsBackendS3 *s3,
                      const char    *bucket,
                      const char    *prefix,
                      int            max_keys,
                      gboolean       recursive,
                      GError       **error)
{
  g_autoptr (GPtrArray) entries = g_ptr_array_new_with_free_func ((GDestroyNotify) s3_entry_free);
  g_autofree char *token = NULL;
  gboolean truncated;

  do
    {
      const char *query[12];
      g_autofree char *max_str = NULL;
      g_auto (S3Reply) reply = { 0 };
      xmlDoc *doc;
      xmlNode *root, *n;
      int q = 0;

      /* Must stay sorted by name */
      if (token != NULL)
        {
          query[q++] = "continuation-token";
          query[q++] = token;
        }
      if (!recursive)
        {
          query[q++] = "delimiter";
          query[q++] = "/";
        }
      query[q++] = "list-type";
      query[q++] = "2";
      if (max_keys > 0)
        {
          max_str = g_strdup_printf ("%d", max_keys);
          query[q++] = "max-keys";
          query[q++] = max_str;
        }
      if (prefix[0] != '\0')
        {
          query[q++] = "prefix";
          query[q++] = prefix;
        }
      query[q] = NULL;

      if (!s3_request (s3, "GET", bucket, NULL, query, NULL, NULL, NULL, &reply, error))
        return NULL;
      g_clear_pointer (&token, g_free);

      doc = xml_parse (reply.body);
      root = doc ? xmlDocGetRootElement (doc) : NULL;
      for (n = root ? root->children : NULL; n != NULL; n = n->next)
        {
          S3Entry *e;

          if (n->type != XML_ELEMENT_NODE)
            continue;

          if (strcmp ((const char *) n->name, "Contents") == 0)
            {
              e = g_new0 (S3Entry, 1);
              e->name = xml_child_text (n, "Key");
              g_autofree char *size = xml_child_text (n, "Size");
              g_autofree char *last_modified = xml_child_text (n, "LastModified");
              g_autofree char *etag = xml_child_text (n, "ETag");

              e->size = size ? g_ascii_strtoll (size, NULL, 10) : 0;
              if (last_modified != NULL)
                e->mtime = g_date_time_new_from_iso8601 (last_modified, NULL);
              e->etag = strip_etag (etag);
              e->is_dir = e->name != NULL && g_str_has_suffix (e->name, "/");
            }
          else if (strcmp ((const char *) n->name, "CommonPrefixes") == 0)
            {
              e = g_new0 (S3Entry, 1);
              e->name = xml_child_text (n, "Prefix");
              e->is_dir = TRUE;
            }
          else
            continue;

          if (e->name == NULL)
            s3_entry_free (e);
          else
            g_ptr_array_add (entries, e);
        }

      g_autofree char *is_truncated = root ? xml_child_text (root, "IsTruncated") : NULL;

      truncated = g_strcmp0 (is_truncated, "true") == 0;
      if (truncated)
        token = root ? xml_child_text (root, "NextContinuationToken") : NULL;
      if (token == NULL)
        truncated = FALSE;

      if (doc != NULL)
        xmlFreeDoc (doc);
      s3_reply_clear (&reply);

      if (max_keys > 0)
        break;
    }
  while (truncated);

  return g_steal_pointer (&entries);
}

static GPtrArray *
s3_list_objects (GVfsBackendS3 *s3,
                 const char    *bucket,
                 const char    *prefix,
                 int            max_keys,
                 GError       **error)
{
  return s3_list_objects_full (s3, bucket, prefix, max_keys, FALSE, error);
}

static gboolean
s3_stat (GVfsBackendS3 *s3,
         const char    *bucket,
         const char    *key,
         S3Stat        *st,
         GError       **error)
{
  g_auto (S3Reply) reply = { 0 };
  g_autoptr (GError) local_error = NULL;

  memset (st, 0, sizeof (*st));

  if (bucket == NULL)
    {
      st->is_dir = TRUE;
      return TRUE;
    }

  if (s3_request (s3, "HEAD", bucket, key, NULL, NULL, NULL, NULL, &reply, &local_error))
    {
      st->is_dir = key == NULL;
      st->size = reply.content_length;
      st->mtime = reply.last_modified ? g_date_time_ref (reply.last_modified) : NULL;
      st->etag = g_strdup (reply.etag);
      return TRUE;
    }

  if (reply.status == SOUP_STATUS_NOT_FOUND && key != NULL)
    {
      /* Not an object, but it can still be a directory (a common prefix) */
      g_autofree char *prefix = g_strconcat (key, "/", NULL);
      g_autoptr (GPtrArray) entries = NULL;

      g_clear_error (&local_error);
      s3_reply_clear (&reply);
      entries = s3_list_objects (s3, bucket, prefix, 1, &local_error);
      if (entries != NULL)
        {
          gboolean found = entries->len > 0;

          if (found)
            {
              st->is_dir = TRUE;
              return TRUE;
            }
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, _("File doesn’t exist"));
          return FALSE;
        }
    }
  g_propagate_error (error, g_steal_pointer (&local_error));
  return FALSE;
}

static char *
basename_of (const char *name)
{
  gsize len = strlen (name);
  const char *slash;

  while (len > 0 && name[len - 1] == '/')
    len--;
  slash = g_strrstr_len (name, len, "/");

  return g_strndup (slash ? slash + 1 : name, len - (slash ? slash + 1 - name : 0));
}

static void
fill_info (GFileInfo  *info,
           const char *name,
           gboolean    is_dir,
           goffset     size,
           GDateTime  *mtime,
           const char *etag)
{
  g_autofree char *display = g_utf8_make_valid (name, -1);

  g_file_info_set_name (info, name);
  g_file_info_set_display_name (info, display);

  g_file_info_set_file_type (info, is_dir ? G_FILE_TYPE_DIRECTORY : G_FILE_TYPE_REGULAR);
  if (is_dir)
    {
      g_file_info_set_content_type (info, "inode/directory");
    }
  else
    {
      g_autofree char *content_type = g_content_type_guess (name, NULL, 0, NULL);

      g_file_info_set_content_type (info, content_type);
      g_file_info_set_size (info, size);
    }

  if (mtime != NULL)
    g_file_info_set_modification_date_time (info, mtime);
  if (etag != NULL)
    g_file_info_set_attribute_string (info, G_FILE_ATTRIBUTE_ETAG_VALUE, etag);

  g_file_info_set_attribute_boolean (info, G_FILE_ATTRIBUTE_ACCESS_CAN_READ, TRUE);
  g_file_info_set_attribute_boolean (info, G_FILE_ATTRIBUTE_ACCESS_CAN_WRITE, TRUE);
  g_file_info_set_attribute_boolean (info, G_FILE_ATTRIBUTE_ACCESS_CAN_DELETE, TRUE);
  g_file_info_set_attribute_boolean (info, G_FILE_ATTRIBUTE_ACCESS_CAN_RENAME, TRUE);
  g_file_info_set_attribute_boolean (info, G_FILE_ATTRIBUTE_ACCESS_CAN_TRASH, FALSE);
}

/* ------------------------------------------------------------------------- */
/* Mounting */

static char *
region_from_host (const char *host)
{
  char *region = NULL;

  if (g_str_has_suffix (host, ".amazonaws.com"))
    {
      char **parts = g_strsplit (host, ".", -1);
      guint n = g_strv_length (parts);

      if (n >= 4 && g_str_has_prefix (parts[0], "s3"))
        {
          const char *r = parts[1];

          if (g_strcmp0 (r, "dualstack") == 0 && n >= 5)
            r = parts[2];
          if (g_strcmp0 (r, "amazonaws") != 0 && g_strcmp0 (r, "dualstack") != 0)
            region = g_strdup (r);
        }
      g_strfreev (parts);
    }

  return region ? region : g_strdup (DEFAULT_REGION);
}

static void
do_mount (GVfsBackend  *backend,
          GVfsJobMount *job,
          GMountSpec   *mount_spec,
          GMountSource *mount_source,
          gboolean      is_automount)
{
  GVfsBackendS3 *s3 = G_VFS_BACKEND_S3 (backend);
  const char *host = g_mount_spec_get (mount_spec, "host");
  const char *user = g_mount_spec_get (mount_spec, "user");
  const char *port_str = g_mount_spec_get (mount_spec, "port");
  const char *query = g_mount_spec_get (mount_spec, "query");
  const char *region_override = g_mount_spec_get (mount_spec, "region");
  gboolean user_specified = user != NULL;
  gboolean port_specified = port_str != NULL;
  gboolean keyring = g_vfs_keyring_is_available ();
  gboolean have_password = FALSE;
  gboolean offered_plain = FALSE;
  GPasswordSave pw_save = G_PASSWORD_SAVE_NEVER;
  GMountSpec *real_spec;
  g_autofree char *display_name = NULL;
  int tries;

  if (host == NULL || host[0] == '\0')
    {
      g_vfs_job_failed (G_VFS_JOB (job), G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                        _("Invalid mount spec"));
      return;
    }

  s3->host = g_strdup (host);
  s3->user = g_strdup (user);
  s3->port = port_str ? (guint) g_ascii_strtoull (port_str, NULL, 10) : 0;
  if (s3->port == 0)
    s3->port = 443;
  s3->use_tls = TRUE;

  if (query != NULL)
    {
      g_vfs_job_failed (G_VFS_JOB (job), G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                        _("Unsupported S3 mount option"));
      return;
    }

  if (region_override != NULL)
    for (const char *p = region_override; *p != '\0'; p++)
      if (!g_ascii_isalnum (*p) && *p != '-')
        {
          g_vfs_job_failed (G_VFS_JOB (job), G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            _("Invalid S3 region"));
          return;
        }

  s3->region = region_override ? g_strdup (region_override) : region_from_host (host);

  if (keyring && user != NULL)
    {
      char *password = NULL;

      if (g_vfs_keyring_lookup_password (user, host, NULL, "s3", NULL, "sigv4",
                                         s3->port, NULL, NULL, &password))
        {
          s3->password = password;
          have_password = TRUE;
        }
    }

  for (tries = 0; tries < 4; tries++)
    {
      g_autoptr (GError) error = NULL;
      g_autoptr (GPtrArray) buckets = NULL;
      g_autofree char *error_code = NULL;

      if (!have_password)
        {
          GAskPasswordFlags flags = G_ASK_PASSWORD_NEED_PASSWORD;
          gboolean aborted = FALSE;
          g_autofree char *prompt = NULL;
          char *new_password = NULL;
          g_autofree char *new_user = NULL;

          if (s3->user == NULL)
            flags |= G_ASK_PASSWORD_NEED_USERNAME;
          if (keyring)
            flags |= G_ASK_PASSWORD_SAVING_SUPPORTED;

          prompt = g_strdup_printf (_("Authentication Required\nEnter the access key ID and secret access key for “%s”:"),
                                    host);
          if (!g_mount_source_ask_password (mount_source, prompt, s3->user, NULL, flags,
                                            &aborted, &new_password, &new_user,
                                            NULL, NULL, &pw_save) || aborted)
            {
              gvfs_free_password (new_password);
              g_vfs_job_failed (G_VFS_JOB (job), G_IO_ERROR, G_IO_ERROR_FAILED_HANDLED,
                                _("Password dialog cancelled"));
              return;
            }

          if (new_user != NULL && new_user[0] != '\0')
            {
              g_free (s3->user);
              s3->user = g_steal_pointer (&new_user);
            }
          gvfs_free_password (s3->password);
          s3->password = g_steal_pointer (&new_password);
          have_password = TRUE;
        }

      if (s3->user == NULL || s3->password == NULL)
        {
          have_password = FALSE;
          continue;
        }

      buckets = s3_list_buckets (s3, &error_code, &error);
      if (buckets != NULL)
        goto mounted;

      if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED))
        {
          /* Credentials limited to a single bucket may not be allowed to
           * list all of them, but they are valid. */
          gboolean valid = g_strcmp0 (error_code, "AccessDenied") == 0;

          g_clear_error (&error);
          if (valid)
            goto mounted;
          have_password = FALSE;
          continue;
        }

      /* The server may speak plain HTTP; never downgrade without asking. */
      if (s3->use_tls && !offered_plain &&
          (g_error_matches (error, G_TLS_ERROR, G_TLS_ERROR_NOT_TLS) ||
           g_error_matches (error, G_TLS_ERROR, G_TLS_ERROR_MISC)))
        {
          const char *choices[] = { _("Cancel"), _("Connect without encryption"), NULL };
          gboolean aborted = FALSE;
          gint choice = 0;
          g_autofree char *question = NULL;

          offered_plain = TRUE;
          question = g_strdup_printf (_("Secure connection to “%s” failed.\nYour access key and files would be sent unencrypted if you continue."),
                                      host);
          if (g_mount_source_ask_question (mount_source, question, choices,
                                           &aborted, &choice) &&
              !aborted && choice == 1)
            {
              g_clear_error (&error);
              s3->use_tls = FALSE;
              if (!port_specified)
                s3->port = 80;
              continue;
            }
          g_vfs_job_failed_from_error (G_VFS_JOB (job), error);
          return;
        }

      g_vfs_job_failed_from_error (G_VFS_JOB (job), error);
      return;
    }

  g_vfs_job_failed (G_VFS_JOB (job), G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                    _("Invalid access key ID or secret access key"));
  return;

mounted:
  if (keyring && pw_save != G_PASSWORD_SAVE_NEVER)
    g_vfs_keyring_save_password (s3->user, host, NULL, "s3", NULL, "sigv4",
                                 s3->port, s3->password, pw_save);

  real_spec = g_mount_spec_new ("s3");
  if (user_specified)
    g_mount_spec_set (real_spec, "user", s3->user);
  g_mount_spec_set (real_spec, "host", host);
  if (port_str != NULL)
    g_mount_spec_set (real_spec, "port", port_str);
  g_mount_spec_set (real_spec, "region", s3->region);
  g_vfs_backend_set_mount_spec (backend, real_spec);
  g_mount_spec_unref (real_spec);

  if (user_specified)
    /* Translators: This is the display name of an S3 mount: access key ID on host */
    display_name = g_strdup_printf (_("%s on %s"), s3->user, host);
  else
    display_name = g_strdup (host);
  g_vfs_backend_set_display_name (backend, display_name);

  g_vfs_backend_set_icon_name (backend, "folder-remote");
  g_vfs_backend_set_symbolic_icon_name (backend, "folder-remote-symbolic");

  g_vfs_job_succeeded (G_VFS_JOB (job));
}

/* ------------------------------------------------------------------------- */
/* Reading */

typedef struct
{
  char    *bucket;
  char    *key;
  goffset  size;
  goffset  pos;
  GBytes  *cache;
  goffset  cache_start;
} ReadHandle;

static void
read_handle_free (ReadHandle *h)
{
  g_free (h->bucket);
  g_free (h->key);
  g_clear_pointer (&h->cache, g_bytes_unref);
  g_free (h);
}

static void
do_open_for_read (GVfsBackend        *backend,
                  GVfsJobOpenForRead *job,
                  const char         *filename)
{
  GVfsBackendS3 *s3 = G_VFS_BACKEND_S3 (backend);
  g_autofree char *bucket = NULL;
  g_autofree char *key = NULL;
  g_autoptr (GError) error = NULL;
  g_auto (S3Stat) st = { 0 };

  split_path (filename, &bucket, &key);

  if (key == NULL)
    {
      g_vfs_job_failed_literal (G_VFS_JOB (job), G_IO_ERROR, G_IO_ERROR_IS_DIRECTORY,
                                _("File is a directory"));
    }
  else if (!s3_stat (s3, bucket, key, &st, &error))
    {
      g_vfs_job_failed_from_error (G_VFS_JOB (job), error);
    }
  else
    {
      if (st.is_dir)
        {
          g_vfs_job_failed_literal (G_VFS_JOB (job), G_IO_ERROR, G_IO_ERROR_IS_DIRECTORY,
                                    _("File is a directory"));
        }
      else
        {
          ReadHandle *h = g_new0 (ReadHandle, 1);

          h->bucket = g_steal_pointer (&bucket);
          h->key = g_steal_pointer (&key);
          h->size = st.size;
          g_vfs_job_open_for_read_set_can_seek (job, TRUE);
          g_vfs_job_open_for_read_set_handle (job, h);
          g_vfs_job_succeeded (G_VFS_JOB (job));
        }
    }
}

static void
do_read (GVfsBackend       *backend,
         GVfsJobRead       *job,
         GVfsBackendHandle  handle,
         char              *buffer,
         gsize              bytes_requested)
{
  GVfsBackendS3 *s3 = G_VFS_BACKEND_S3 (backend);
  ReadHandle *h = handle;
  gsize cache_len = 0;
  gsize avail, n;
  const char *data;

  if (h->pos >= h->size)
    {
      g_vfs_job_read_set_size (job, 0);
      g_vfs_job_succeeded (G_VFS_JOB (job));
      return;
    }

  if (h->cache != NULL)
    g_bytes_get_data (h->cache, &cache_len);

  if (h->cache == NULL || h->pos < h->cache_start ||
      h->pos >= h->cache_start + (goffset) cache_len)
    {
      goffset want = MAX ((goffset) bytes_requested, READ_CHUNK_SIZE);
      goffset end = MIN (h->pos + want, h->size) - 1;
      g_autofree char *range = g_strdup_printf ("bytes=%" G_GINT64_FORMAT "-%" G_GINT64_FORMAT,
                                                h->pos, end);
      g_auto (S3Reply) reply = { 0 };
      g_autoptr (GError) error = NULL;

      g_clear_pointer (&h->cache, g_bytes_unref);
      if (!s3_request (s3, "GET", h->bucket, h->key, NULL, NULL, range, NULL, &reply, &error))
        {
          g_vfs_job_failed_from_error (G_VFS_JOB (job), error);
          return;
        }

      h->cache = g_steal_pointer (&reply.body);
      /* A server ignoring Range replies 200 with the whole object */
      h->cache_start = reply.status == SOUP_STATUS_PARTIAL_CONTENT ? h->pos : 0;

      g_bytes_get_data (h->cache, &cache_len);
      if (h->pos < h->cache_start || h->pos >= h->cache_start + (goffset) cache_len)
        {
          g_vfs_job_read_set_size (job, 0);
          g_vfs_job_succeeded (G_VFS_JOB (job));
          return;
        }
    }

  data = g_bytes_get_data (h->cache, NULL);
  avail = cache_len - (h->pos - h->cache_start);
  n = MIN (avail, bytes_requested);
  memcpy (buffer, data + (h->pos - h->cache_start), n);
  h->pos += n;

  g_vfs_job_read_set_size (job, n);
  g_vfs_job_succeeded (G_VFS_JOB (job));
}

static void
do_seek_on_read (GVfsBackend       *backend,
                 GVfsJobSeekRead   *job,
                 GVfsBackendHandle  handle,
                 goffset            offset,
                 GSeekType          type)
{
  ReadHandle *h = handle;
  goffset new_pos;

  switch (type)
    {
    case G_SEEK_SET:
      new_pos = offset;
      break;
    case G_SEEK_CUR:
      new_pos = h->pos + offset;
      break;
    case G_SEEK_END:
      new_pos = h->size + offset;
      break;
    default:
      new_pos = -1;
    }

  if (new_pos < 0)
    {
      g_vfs_job_failed_literal (G_VFS_JOB (job), G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                                _("Invalid seek request"));
      return;
    }

  h->pos = new_pos;
  g_vfs_job_seek_read_set_offset (job, new_pos);
  g_vfs_job_succeeded (G_VFS_JOB (job));
}

static void
do_close_read (GVfsBackend       *backend,
               GVfsJobCloseRead  *job,
               GVfsBackendHandle  handle)
{
  read_handle_free (handle);
  g_vfs_job_succeeded (G_VFS_JOB (job));
}

/* ------------------------------------------------------------------------- */
/* Writing: data is spooled to a temporary file and uploaded on close */

typedef struct
{
  char *bucket;
  char *key;
  char *tmp_path;
  int   fd;
} WriteHandle;

static void
write_handle_free (WriteHandle *h)
{
  if (h->fd >= 0)
    close (h->fd);
  if (h->tmp_path != NULL)
    {
      g_unlink (h->tmp_path);
      g_free (h->tmp_path);
    }
  g_free (h->bucket);
  g_free (h->key);
  g_free (h);
}

static void
open_for_write (GVfsBackend         *backend,
                GVfsJobOpenForWrite *job,
                const char          *filename,
                const char          *etag,
                gboolean             must_not_exist,
                gboolean             make_backup)
{
  GVfsBackendS3 *s3 = G_VFS_BACKEND_S3 (backend);
  g_autofree char *bucket = NULL;
  g_autofree char *key = NULL;
  g_autoptr (GError) error = NULL;
  g_auto (S3Stat) st = { 0 };
  gboolean exists;
  WriteHandle *h;

  split_path (filename, &bucket, &key);

  if (key == NULL)
    {
      g_vfs_job_failed_literal (G_VFS_JOB (job), G_IO_ERROR, G_IO_ERROR_IS_DIRECTORY,
                                _("File is a directory"));
      return;
    }

  if (make_backup)
    {
      g_vfs_job_failed_literal (G_VFS_JOB (job), G_IO_ERROR, G_IO_ERROR_CANT_CREATE_BACKUP,
                                _("Backups not supported"));
      return;
    }

  exists = s3_stat (s3, bucket, key, &st, &error);
  if (!exists && !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
    {
      g_vfs_job_failed_from_error (G_VFS_JOB (job), error);
      return;
    }
  g_clear_error (&error);

  if (exists)
    {
      GIOErrorEnum code = 0;
      const char *msg = NULL;

      if (st.is_dir)
        {
          code = G_IO_ERROR_IS_DIRECTORY;
          msg = _("File is a directory");
        }
      else if (must_not_exist)
        {
          code = G_IO_ERROR_EXISTS;
          msg = _("Target file already exists");
        }
      else if (etag != NULL && g_strcmp0 (etag, st.etag) != 0)
        {
          code = G_IO_ERROR_WRONG_ETAG;
          msg = _("The file was externally modified");
        }
      if (msg != NULL)
        {
          g_vfs_job_failed_literal (G_VFS_JOB (job), G_IO_ERROR, code, msg);
          return;
        }
    }
  else if (etag != NULL)
    {
      g_vfs_job_failed_literal (G_VFS_JOB (job), G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                                _("File doesn’t exist"));
      return;
    }

  h = g_new0 (WriteHandle, 1);
  h->fd = g_file_open_tmp (NULL, &h->tmp_path, &error);
  if (h->fd < 0)
    {
      g_vfs_job_failed_from_error (G_VFS_JOB (job), error);
      write_handle_free (h);
      return;
    }
  h->bucket = g_steal_pointer (&bucket);
  h->key = g_steal_pointer (&key);

  g_vfs_job_open_for_write_set_can_seek (job, FALSE);
  g_vfs_job_open_for_write_set_can_truncate (job, FALSE);
  g_vfs_job_open_for_write_set_handle (job, h);
  g_vfs_job_succeeded (G_VFS_JOB (job));
}

static void
do_create (GVfsBackend         *backend,
           GVfsJobOpenForWrite *job,
           const char          *filename,
           GFileCreateFlags     flags)
{
  open_for_write (backend, job, filename, NULL, TRUE, FALSE);
}

static void
do_replace (GVfsBackend         *backend,
            GVfsJobOpenForWrite *job,
            const char          *filename,
            const char          *etag,
            gboolean             make_backup,
            GFileCreateFlags     flags)
{
  open_for_write (backend, job, filename, etag, FALSE, make_backup);
}

static void
do_write (GVfsBackend       *backend,
          GVfsJobWrite      *job,
          GVfsBackendHandle  handle,
          char              *buffer,
          gsize              buffer_size)
{
  WriteHandle *h = handle;
  gssize res;

  do
    res = write (h->fd, buffer, buffer_size);
  while (res < 0 && errno == EINTR);

  if (res < 0)
    {
      g_vfs_job_failed_from_errno (G_VFS_JOB (job), errno);
      return;
    }

  g_vfs_job_write_set_written_size (job, res);
  g_vfs_job_succeeded (G_VFS_JOB (job));
}

static void
do_close_write (GVfsBackend       *backend,
                GVfsJobCloseWrite *job,
                GVfsBackendHandle  handle)
{
  GVfsBackendS3 *s3 = G_VFS_BACKEND_S3 (backend);
  WriteHandle *h = handle;
  GMappedFile *mapped;
  GBytes *body;
  g_auto (S3Reply) reply = { 0 };
  GError *error = NULL;

  mapped = g_mapped_file_new_from_fd (h->fd, FALSE, &error);
  if (mapped == NULL)
    {
      g_vfs_job_failed_from_error (G_VFS_JOB (job), error);
      g_error_free (error);
      write_handle_free (h);
      return;
    }

  body = g_mapped_file_get_bytes (mapped);
  g_mapped_file_unref (mapped);

  if (g_bytes_get_size (body) > MULTIPART_THRESHOLD)
    {
      g_autofree char *etag = NULL;

      if (s3_multipart (s3, h->bucket, h->key, body, NULL, g_bytes_get_size (body),
                        &etag, &error))
        {
          if (etag != NULL)
            g_vfs_job_close_write_set_etag (job, etag);
          g_vfs_job_succeeded (G_VFS_JOB (job));
        }
      else
        {
          g_vfs_job_failed_from_error (G_VFS_JOB (job), error);
          g_error_free (error);
        }
    }
  else
    {
      if (s3_request (s3, "PUT", h->bucket, h->key, NULL, NULL, NULL, body, &reply, &error))
        {
          if (reply.etag != NULL)
            g_vfs_job_close_write_set_etag (job, reply.etag);
          g_vfs_job_succeeded (G_VFS_JOB (job));
        }
      else
        {
          g_vfs_job_failed_from_error (G_VFS_JOB (job), error);
          g_error_free (error);
        }
    }

  g_bytes_unref (body);
  write_handle_free (h);
}

/* ------------------------------------------------------------------------- */
/* Metadata and enumeration */

static void
do_query_info (GVfsBackend           *backend,
               GVfsJobQueryInfo      *job,
               const char            *filename,
               GFileQueryInfoFlags    flags,
               GFileInfo             *info,
               GFileAttributeMatcher *matcher)
{
  GVfsBackendS3 *s3 = G_VFS_BACKEND_S3 (backend);
  g_autofree char *bucket = NULL;
  g_autofree char *key = NULL;
  g_autofree char *name = NULL;
  g_autoptr (GError) error = NULL;
  g_auto (S3Stat) st = { 0 };

  split_path (filename, &bucket, &key);

  if (s3_stat (s3, bucket, key, &st, &error))
    {
      name = bucket ? basename_of (key ? key : bucket) : g_strdup ("/");
      fill_info (info, name, st.is_dir, st.size, st.mtime, st.etag);
      g_vfs_job_succeeded (G_VFS_JOB (job));
    }
  else
    {
      g_vfs_job_failed_from_error (G_VFS_JOB (job), error);
    }
}

static void
do_query_fs_info (GVfsBackend           *backend,
                  GVfsJobQueryFsInfo    *job,
                  const char            *filename,
                  GFileInfo             *info,
                  GFileAttributeMatcher *matcher)
{
  g_file_info_set_attribute_string (info, G_FILE_ATTRIBUTE_FILESYSTEM_TYPE, "s3");
  g_file_info_set_attribute_boolean (info, G_FILE_ATTRIBUTE_FILESYSTEM_READONLY, FALSE);
  g_file_info_set_attribute_uint32 (info, G_FILE_ATTRIBUTE_FILESYSTEM_USE_PREVIEW,
                                    G_FILESYSTEM_PREVIEW_TYPE_IF_LOCAL);
  g_vfs_job_succeeded (G_VFS_JOB (job));
}

static void
do_enumerate (GVfsBackend           *backend,
              GVfsJobEnumerate      *job,
              const char            *filename,
              GFileAttributeMatcher *matcher,
              GFileQueryInfoFlags    flags)
{
  GVfsBackendS3 *s3 = G_VFS_BACKEND_S3 (backend);
  g_autofree char *bucket = NULL;
  g_autofree char *key = NULL;
  g_autofree char *prefix = NULL;
  g_autoptr (GPtrArray) entries = NULL;
  g_autoptr (GError) error = NULL;
  g_autolist (GFileInfo) infos = NULL;
  g_auto (S3Stat) st = { 0 };
  guint i;

  split_path (filename, &bucket, &key);

  if (!s3_stat (s3, bucket, key, &st, &error))
    {
      g_vfs_job_failed_from_error (G_VFS_JOB (job), error);
      return;
    }
  if (!st.is_dir)
    {
      g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_NOT_DIRECTORY,
                           _("The file is not a directory"));
      g_vfs_job_failed_from_error (G_VFS_JOB (job), error);
      return;
    }
  if (bucket == NULL)
    entries = s3_list_buckets (s3, NULL, &error);
  else
    {
      prefix = key ? g_strconcat (key, "/", NULL) : g_strdup ("");
      entries = s3_list_objects (s3, bucket, prefix, 0, &error);
    }
  if (entries == NULL)
    {
      g_vfs_job_failed_from_error (G_VFS_JOB (job), error);
      return;
    }

  for (i = 0; i < entries->len; i++)
    {
      S3Entry *e = g_ptr_array_index (entries, i);
      const char *rel = e->name;
      GFileInfo *info;
      g_autofree char *name = NULL;

      if (prefix != NULL)
        rel += strlen (prefix);
      name = basename_of (rel);
      /* The directory marker object has an empty relative name */
      if (name[0] == '\0')
        continue;

      info = g_file_info_new ();
      fill_info (info, name, e->is_dir, e->size, e->mtime, e->etag);
      infos = g_list_prepend (infos, info);
    }

  infos = g_list_reverse (infos);
  g_vfs_job_succeeded (G_VFS_JOB (job));
  g_vfs_job_enumerate_add_infos (job, infos);
  g_vfs_job_enumerate_done (job);
}

/* ------------------------------------------------------------------------- */
/* Modifications */

static void
do_delete (GVfsBackend   *backend,
           GVfsJobDelete *job,
           const char    *filename)
{
  GVfsBackendS3 *s3 = G_VFS_BACKEND_S3 (backend);
  g_autofree char *bucket = NULL;
  g_autofree char *key = NULL;
  g_autofree char *marker = NULL;
  g_autoptr (GError) error = NULL;
  g_auto (S3Stat) st = { 0 };
  g_auto (S3Reply) reply = { 0 };

  split_path (filename, &bucket, &key);

  if (bucket == NULL)
    {
      g_vfs_job_failed_literal (G_VFS_JOB (job), G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                                _("Operation not supported"));
      return;
    }

  if (!s3_stat (s3, bucket, key, &st, &error))
    goto fail;

  if (st.is_dir && key != NULL)
    {
      GPtrArray *entries;
      guint i;

      marker = g_strconcat (key, "/", NULL);
      entries = s3_list_objects (s3, bucket, marker, 2, &error);
      if (entries == NULL)
        goto fail;
      /* Only the directory marker object itself may remain */
      for (i = 0; i < entries->len; i++)
        if (g_strcmp0 (((S3Entry *) entries->pdata[i])->name, marker) != 0)
          {
            g_ptr_array_unref (entries);
            g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_NOT_EMPTY,
                                 _("Directory not empty"));
            goto fail;
          }
      g_ptr_array_unref (entries);
    }
  if (!s3_request (s3, "DELETE", bucket, marker ? marker : key, NULL, NULL, NULL, NULL,
                   &reply, &error))
    goto fail;
  g_vfs_job_succeeded (G_VFS_JOB (job));
  return;

fail:
  g_vfs_job_failed_from_error (G_VFS_JOB (job), error);
}

static void
do_make_directory (GVfsBackend          *backend,
                   GVfsJobMakeDirectory *job,
                   const char           *filename)
{
  GVfsBackendS3 *s3 = G_VFS_BACKEND_S3 (backend);
  g_autofree char *bucket = NULL;
  g_autofree char *key = NULL;
  g_autofree char *marker = NULL;
  g_autoptr (GBytes) body = NULL;
  g_autoptr (GError) error = NULL;
  g_auto (S3Stat) st = { 0 };
  g_auto (S3Reply) reply = { 0 };

  split_path (filename, &bucket, &key);

  if (bucket == NULL)
    {
      g_vfs_job_failed_literal (G_VFS_JOB (job), G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                                _("Operation not supported"));
      return;
    }

  if (s3_stat (s3, bucket, key, &st, &error))
    {
      g_vfs_job_failed_literal (G_VFS_JOB (job), G_IO_ERROR, G_IO_ERROR_EXISTS,
                                _("Target file already exists"));
      return;
    }
  if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
    goto fail;
  g_clear_error (&error);

  if (key != NULL)
    marker = g_strconcat (key, "/", NULL);
  else if (g_strcmp0 (s3->region, DEFAULT_REGION) != 0)
    body = s3_build_create_bucket_xml (s3->region, &error);

  if (error != NULL)
    goto fail;

  if (!s3_request (s3, "PUT", bucket, marker, NULL, NULL, NULL, body, &reply, &error))
    goto fail;
  g_vfs_job_succeeded (G_VFS_JOB (job));
  return;

fail:
  g_vfs_job_failed_from_error (G_VFS_JOB (job), error);
}

/* Server-side copy of a single object */
static gboolean
s3_copy_object (GVfsBackendS3 *s3,
                const char    *src_bucket,
                const char    *src_key,
                const char    *dst_bucket,
                const char    *dst_key,
                goffset        size,
                GError       **error)
{
  g_autofree char *esc_bucket = escape_path (src_bucket);
  g_autofree char *esc_key = escape_path (src_key);
  g_autofree char *copy_source = g_strdup_printf ("/%s/%s", esc_bucket, esc_key);
  gboolean ok;

  if (size > COPY_SINGLE_LIMIT)
    ok = s3_multipart (s3, dst_bucket, dst_key, NULL, copy_source, size, NULL, error);
  else
    {
      g_auto (S3Reply) reply = { 0 };

      ok = s3_request (s3, "PUT", dst_bucket, dst_key, NULL, copy_source, NULL, NULL,
                       &reply, error);
      if (ok)
        ok = s3_reply_check_error_body (&reply, error);
    }

  return ok;
}

static gboolean
s3_delete_object (GVfsBackendS3 *s3,
                  const char    *bucket,
                  const char    *key,
                  GError       **error)
{
  g_auto (S3Reply) reply = { 0 };
  gboolean ok = s3_request (s3, "DELETE", bucket, key, NULL, NULL, NULL, NULL, &reply, error);

  return ok;
}

/* Copies (or moves) a directory: every object below the source prefix is
 * copied server-side. Sources are deleted only once all copies succeeded. */
static gboolean
s3_copy_directory (GVfsBackendS3         *s3,
                   const char            *src_bucket,
                   const char            *src_key,
                   const char            *dst_bucket,
                   const char            *dst_key,
                   gboolean               move,
                   GFileProgressCallback  progress_callback,
                   gpointer               progress_callback_data,
                   GError               **error)
{
  g_autofree char *src_prefix = g_strconcat (src_key, "/", NULL);
  g_autofree char *dst_prefix = g_strconcat (dst_key, "/", NULL);
  g_autoptr (GPtrArray) entries = NULL;
  goffset total = 0, done = 0;
  guint i;

  entries = s3_list_objects_full (s3, src_bucket, src_prefix, 0, TRUE, error);
  if (entries == NULL)
    return FALSE;

  for (i = 0; i < entries->len; i++)
    total += ((S3Entry *) entries->pdata[i])->size;

  /* Create the destination marker, so empty and virtual directories exist */
  {
    g_auto (S3Reply) reply = { 0 };
    gboolean ok;

    ok = s3_request (s3, "PUT", dst_bucket, dst_prefix, NULL, NULL, NULL, NULL, &reply, error);
    if (!ok)
      return FALSE;
  }

  for (i = 0; i < entries->len; i++)
    {
      S3Entry *e = g_ptr_array_index (entries, i);
      g_autofree char *new_key = NULL;

      if (g_strcmp0 (e->name, src_prefix) == 0)
        continue;

      new_key = g_strconcat (dst_prefix, e->name + strlen (src_prefix), NULL);
      gboolean ok = s3_copy_object (s3, src_bucket, e->name, dst_bucket, new_key, e->size, error);
      if (!ok)
        return FALSE;

      done += e->size;
      if (progress_callback != NULL)
        progress_callback (done, total, progress_callback_data);
    }

  if (move)
    {
      for (i = 0; i < entries->len; i++)
        if (!s3_delete_object (s3, src_bucket, ((S3Entry *) entries->pdata[i])->name, error))
          return FALSE;
      /* The marker may not exist when the directory was only a prefix; a
       * missing one is not an error. */
      s3_delete_object (s3, src_bucket, src_prefix, NULL);
    }

  return TRUE;
}

static void
copy_or_move (GVfsBackend           *backend,
              GVfsJob               *job,
              const char            *source,
              const char            *destination,
              GFileCopyFlags         flags,
              gboolean               move,
              GFileProgressCallback  progress_callback,
              gpointer               progress_callback_data)
{
  GVfsBackendS3 *s3 = G_VFS_BACKEND_S3 (backend);
  g_autofree char *src_bucket = NULL;
  g_autofree char *src_key = NULL;
  g_autofree char *dst_bucket = NULL;
  g_autofree char *dst_key = NULL;
  g_auto (S3Stat) src_st = { 0 };
  g_auto (S3Stat) dst_st = { 0 };
  g_autoptr (GError) error = NULL;
  gboolean ok;

  split_path (source, &src_bucket, &src_key);
  split_path (destination, &dst_bucket, &dst_key);

  if (src_key == NULL || dst_key == NULL)
    {
      g_vfs_job_failed_literal (job, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                                _("Operation not supported"));
      return;
    }

  if (!s3_stat (s3, src_bucket, src_key, &src_st, &error))
    {
      g_vfs_job_failed_from_error (job, error);
      return;
    }

  if (s3_stat (s3, dst_bucket, dst_key, &dst_st, &error))
    {
      if (!(flags & G_FILE_COPY_OVERWRITE))
        g_vfs_job_failed_literal (job, G_IO_ERROR, G_IO_ERROR_EXISTS,
                                  _("Target file already exists"));
      else if (dst_st.is_dir && src_st.is_dir)
        g_vfs_job_failed_literal (job, G_IO_ERROR, G_IO_ERROR_WOULD_MERGE,
                                  _("Can’t copy directory over directory"));
      else if (dst_st.is_dir)
        g_vfs_job_failed_literal (job, G_IO_ERROR, G_IO_ERROR_IS_DIRECTORY,
                                  _("File is a directory"));
      else if (src_st.is_dir)
        g_vfs_job_failed_literal (job, G_IO_ERROR, G_IO_ERROR_NOT_DIRECTORY,
                                  _("Can’t copy directory over file"));
      else
        goto do_copy;
      return;
    }
  if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
    {
      g_vfs_job_failed_from_error (job, error);
      return;
    }
  g_clear_error (&error);

do_copy:
  if (src_st.is_dir)
    {
      /* Copying a directory into itself would never terminate */
      if (g_strcmp0 (src_bucket, dst_bucket) == 0 &&
          (g_strcmp0 (src_key, dst_key) == 0 ||
           (g_str_has_prefix (dst_key, src_key) && dst_key[strlen (src_key)] == '/')))
        {
          g_vfs_job_failed_literal (job, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                                    _("Can’t copy directory into itself"));
          return;
        }

      ok = s3_copy_directory (s3, src_bucket, src_key, dst_bucket, dst_key, move,
                              progress_callback, progress_callback_data, &error);
    }
  else
    {
      ok = s3_copy_object (s3, src_bucket, src_key, dst_bucket, dst_key, src_st.size, &error);
      if (ok && move)
        ok = s3_delete_object (s3, src_bucket, src_key, &error);
      if (ok && progress_callback != NULL)
        progress_callback (src_st.size, src_st.size, progress_callback_data);
    }
  if (!ok)
    {
      g_vfs_job_failed_from_error (job, error);
      return;
    }

  g_vfs_job_succeeded (job);
  return;
}

static void
do_copy (GVfsBackend           *backend,
         GVfsJobCopy           *job,
         const char            *source,
         const char            *destination,
         GFileCopyFlags         flags,
         GFileProgressCallback  progress_callback,
         gpointer               progress_callback_data)
{
  copy_or_move (backend, G_VFS_JOB (job), source, destination, flags, FALSE,
                progress_callback, progress_callback_data);
}

static void
do_move (GVfsBackend           *backend,
         GVfsJobMove           *job,
         const char            *source,
         const char            *destination,
         GFileCopyFlags         flags,
         GFileProgressCallback  progress_callback,
         gpointer               progress_callback_data)
{
  copy_or_move (backend, G_VFS_JOB (job), source, destination, flags, TRUE,
                progress_callback, progress_callback_data);
}

static void
do_set_display_name (GVfsBackend           *backend,
                     GVfsJobSetDisplayName *job,
                     const char            *filename,
                     const char            *display_name)
{
  g_autofree char *bucket = NULL;
  g_autofree char *key = NULL;
  g_autofree char *new_path = NULL;
  const char *slash;

  split_path (filename, &bucket, &key);

  if (key == NULL || strchr (display_name, '/') != NULL)
    {
      g_vfs_job_failed_literal (G_VFS_JOB (job), G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                                _("Operation not supported"));
      return;
    }

  slash = strrchr (key, '/');
  if (slash != NULL)
    {
      g_autofree char *parent = g_strndup (key, slash - key);

      new_path = g_strdup_printf ("/%s/%s/%s", bucket, parent, display_name);
    }
  else
    new_path = g_strdup_printf ("/%s/%s", bucket, display_name);

  g_vfs_job_set_display_name_set_new_path (job, new_path);
  copy_or_move (backend, G_VFS_JOB (job), filename, new_path, 0, TRUE, NULL, NULL);
}

/* ------------------------------------------------------------------------- */

static void
g_vfs_backend_s3_finalize (GObject *object)
{
  GVfsBackendS3 *s3 = G_VFS_BACKEND_S3 (object);

  g_free (s3->host);
  g_free (s3->user);
  g_free (s3->region);
  if (s3->password != NULL)
    gvfs_free_password (s3->password);
  g_clear_object (&s3->session);

  G_OBJECT_CLASS (g_vfs_backend_s3_parent_class)->finalize (object);
}

static void
g_vfs_backend_s3_init (GVfsBackendS3 *s3)
{
  s3->session = soup_session_new_with_options ("user-agent", "gvfs/" VERSION, NULL);
  soup_session_set_timeout (s3->session, 0);
}

static void
g_vfs_backend_s3_class_init (GVfsBackendS3Class *klass)
{
  GObjectClass *gobject_class = G_OBJECT_CLASS (klass);
  GVfsBackendClass *backend_class = G_VFS_BACKEND_CLASS (klass);

  gobject_class->finalize = g_vfs_backend_s3_finalize;

  backend_class->mount          = do_mount;
  backend_class->open_for_read  = do_open_for_read;
  backend_class->read           = do_read;
  backend_class->seek_on_read   = do_seek_on_read;
  backend_class->close_read     = do_close_read;
  backend_class->create         = do_create;
  backend_class->replace        = do_replace;
  backend_class->write          = do_write;
  backend_class->close_write    = do_close_write;
  backend_class->query_info     = do_query_info;
  backend_class->query_fs_info  = do_query_fs_info;
  backend_class->enumerate      = do_enumerate;
  backend_class->delete         = do_delete;
  backend_class->make_directory = do_make_directory;
  backend_class->copy           = do_copy;
  backend_class->move           = do_move;
  backend_class->set_display_name = do_set_display_name;
}
